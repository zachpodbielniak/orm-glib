# Drivers

A **driver** is a database backend: everything orm-glib needs in order to
talk to one kind of database. Drivers are looked up by URL scheme, so
`postgresql://…` reaches the PostgreSQL driver without anything in the
engine, connection or result layers knowing PostgreSQL exists.

## Dialects and drivers are different things

This trips people up, because both are "the PostgreSQL bit".

| | Dialect | Driver |
|---|---|---|
| Answers | *How is this SQL spelled?* | *How do I talk to the server?* |
| Deals in | strings | sockets, statements, result sets |
| Interfaces | `OrmDialect`, `OrmTypeCompiler`, `OrmDdlCompiler` | `OrmDriver`, `OrmDriverConnection`, `OrmDriverResult` |
| Stateless? | yes | the driver is; connections are not |

A dialect quotes an identifier and knows whether the backend supports
`RETURNING`. A driver opens the connection, binds parameters, and hands
back rows. They are separate because SQL generation is testable without a
database and connection handling is not.

## The three classes

```
OrmDriver                 stateless factory, one instance per backend
 └── open()            →  OrmDriverConnection    one live connection
                           └── query()        →  OrmDriverResult   one cursor
```

**`OrmDriver`** — `get_name`, `get_schemes`, `get_dialect_type`,
`create_dialect`, `open`. Registered once and shared, so it must hold no
per-database state.

**`OrmDriverConnection`** — `close`, `execute`, `query`,
`get_last_insert_id`, `get_changes`, `set_isolation_level`, `interrupt`,
`in_transaction`.

`in_transaction` reports whether the backend has a transaction open,
however it was begun — `sqlite3_get_autocommit()`, `PQtransactionStatus()`,
or MySQL's `SERVER_STATUS_IN_TRANS`. A connection pool asks it on release
so that a `BEGIN` sent as raw SQL is rolled back too. The default says
`FALSE`, which a backend without the concept can leave alone.

**`OrmDriverResult`** — `get_column_count`, `get_column_name`,
`get_column_value_type`, `get_column_type_name`, `fetch_row`, `close`.

All three vtables carry reserved padding (`gpointer _reserved[8]`, of
which `OrmDriverConnectionClass` has spent one on `in_transaction`), so
methods can be added without breaking an out-of-tree driver's ABI.

### `fetch_row` returns NULL twice over

```c
row = orm_driver_result_fetch_row (result, &error);
if (row == NULL)
{
    if (error != NULL)
        /* the fetch failed */;
    else
        /* the results are exhausted */;
}
```

Callers **must** check `error` rather than treating every `NULL` as
end-of-results. Conflating the two makes a broken query look like an
empty table, which is the kind of bug that gets noticed only when the
data is already wrong.

### `interrupt` is the one method with a threading contract

It may be called from a thread other than the one running the query,
because that is the only moment at which cancelling is any use. Backends
whose cancel primitive is not safe that way must leave it unimplemented;
the base class default fails with `ORM_ERROR_NOT_SUPPORTED` and callers
fall back to abandoning the result.

| Backend | Primitive | Notes |
|---------|-----------|-------|
| SQLite | `sqlite3_interrupt()` | documented safe from another thread |
| PostgreSQL | `PQcancel()` | uses a `PGcancel` captured at connect |
| MySQL | — | no safe same-connection cancel; needs a second connection issuing `KILL QUERY` |

### `is_alive` must not wait

It is asked before a statement, so it reports what is already known: for
PostgreSQL, whether the server's farewell and the closed socket have arrived.
The default says `TRUE`. A driver that can lose its server also reports a
statement that failed with the session as `ORM_ERROR_CONNECTION`.

## Streaming

`ORM_QUERY_FLAGS_STREAMING` asks for rows incrementally. It is a request,
not a guarantee:

- **SQLite** always streams — a result *is* a statement being stepped.
- **PostgreSQL** and **MySQL** materialize the whole result client-side.

A streaming result holds its connection busy until drained or closed, so
the flag is opt-in rather than the default. If you want page semantics
instead, use SQL `LIMIT`/`OFFSET` on a normal query.

## Things a backend says quietly

- **A PostgreSQL COMMIT can be a rollback.** After a statement in a
  transaction has failed, the server answers `COMMIT` with success and the
  command tag `ROLLBACK`. The driver reads the tag, so the commit fails
  with `ORM_ERROR_TRANSACTION_FAILED` rather than reporting saved work.
- **An empty blob is not NULL.** A `GBytes` of length zero has no data
  pointer, which the C APIs read as "no value"; the SQLite and MySQL
  drivers bind it as an empty value.

- **MySQL forgets what a statement changed.** Its client library resets
  the affected-row count with every command it sends, closing a prepared
  statement included. The driver keeps the count and the generated id
  when the statement finishes.
- **MySQL answers in parts.** A SELECT leaves rows, and a CALL a status
  after its rows, that must be read before the connection takes another
  command. The driver reads all of them, and hands back the first result
  set. A wrong number of parameters fails with `ORM_ERROR_BIND` and
  the statement does not run.

## Prepared statements

`ORM_QUERY_FLAGS_PREPARED`, which `orm_connection_query_prepared()` and
`orm_connection_query_prepared_async()` set, asks the backend to keep a
statement prepared on its connection. It is a request too:

- **PostgreSQL** prepares each distinct SQL text once per connection
  (`PQprepare`) and runs it with `PQexecPrepared` after that. The text
  is matched byte for byte, so build it from a fixed set of shapes and
  pass every value as a parameter. The server parses and plans a long
  statement less often. At most 64 texts are kept per connection;
  further texts run unprepared, which stops a caller that builds SQL
  from values from growing the cache without bound. A text that fails
  to prepare is not kept. A statement the server dropped (`DEALLOCATE`,
  `DISCARD ALL`, SQLSTATE 26000) is prepared again, once.
  Protocol-level prepared statements survive `ROLLBACK` and end when
  the connection closes. They also stay when a pooled connection is
  released, so the next borrower can reuse them; see
  [connection-pool.md](connection-pool.md).
- **Parameter types are fixed when the statement is first prepared.**
  `PQprepare` does not see the values, so the server decides the types
  from the SQL. Write a cast (`$1::int`) or target a typed column when
  the type is not already fixed. SQLite placeholders are `?`.
  PostgreSQL placeholders are `$1`, `$2`, and so on.
- **SQLite** and **MySQL** ignore the flag and run the query as usual.

The asynchronous form finishes with
`orm_connection_query_prepared_finish()`. Parameters passed to it are
copied before the call returns.

## Adding a backend

Out of tree, with no changes to orm-glib:

```c
/* 1. Subclass the three abstract classes. */
G_DECLARE_FINAL_TYPE (MyDriver, my_driver, MY, DRIVER, OrmDriver)

static const gchar * const *
my_driver_get_schemes (OrmDriver *driver)
{
    static const gchar * const schemes[] = { "mydb", NULL };
    return schemes;
}

static void
my_driver_class_init (MyDriverClass *klass)
{
    OrmDriverClass *driver_class = ORM_DRIVER_CLASS (klass);

    driver_class->get_name = my_driver_get_name;
    driver_class->get_schemes = my_driver_get_schemes;
    driver_class->get_dialect_type = my_driver_get_dialect_type;
    driver_class->create_dialect = my_driver_create_dialect;
    driver_class->open = my_driver_open;
}

/* 2. Register it. */
g_autoptr(MyDriver) driver = g_object_new (MY_TYPE_DRIVER, NULL);

if (!orm_driver_registry_register (orm_driver_registry_get_default (),
                                   ORM_DRIVER (driver), &error))
    g_warning ("%s", error->message);

/* 3. mydb:// URLs now work. */
engine = orm_engine_new ("mydb://host/database", &error);
```

`tests/test-driver.c` builds exactly this — a complete fake backend
driven through the registry — so if the extension point ever closes, that
test stops compiling.

### The limitation to know about

SQL *generation* still switches on the closed `OrmDialectType` enum in
`src/sql/` and `src/types/`. An out-of-tree driver therefore gets
pluggable I/O and introspection, but must borrow one of the three in-tree
dialects for SQL flavour via `create_dialect`. Routing those switches
through `OrmDialect` virtual methods would remove the restriction and is
a candidate for a later release.

## The registry

```c
OrmDriverRegistry *registry = orm_driver_registry_get_default ();

orm_driver_registry_lookup (registry, "postgresql");   /* by scheme */
orm_driver_registry_lookup_dialect (registry, ORM_DIALECT_MYSQL);
orm_driver_registry_list (registry);          /* one entry per driver */
orm_driver_registry_list_schemes (registry);  /* every scheme, sorted */
```

The default registry is built on first use and populated with whichever
backends were compiled in. Registration is **all-or-nothing**: a driver
claiming two schemes where one is taken registers neither, because a
driver reachable by some of its names and not others is a worse state
than a clean refusal.

It is a plain `GHashTable` keyed by scheme, not a `GIOExtensionPoint`.
Extension points are built around `GIOModule` dynamic loading with
priority-ordered "pick the best implementation" semantics; what is needed
here is exact keyed lookup of statically linked backends, where two
candidates for one scheme is a bug rather than a ranking problem.

## Encryption at rest (SQLCipher)

Build with `make ENABLE_SQLCIPHER=1` and the SQLite driver links against SQLCipher instead of plain SQLite. The two have the same API, so nothing else in the library changes. Fedora needs `sqlcipher-devel`, Debian/Ubuntu `libsqlcipher-dev`, and Arch `sqlcipher`.

```c
g_autoptr(OrmEngine) engine = orm_engine_new_sqlite ("/path/store.db", &error);

/* 32 random bytes, e.g. from a keyring; skips SQLCipher's KDF */
orm_engine_set_encryption_key (engine, key, ORM_ENGINE_ENCRYPTION_KEY_LEN, &error);
/* or: orm_engine_set_encryption_passphrase (engine, "passphrase", &error); */

conn = orm_engine_connect (engine, &error);
```

- The key is applied with `sqlite3_key()` before any other statement runs on the handle, `PRAGMA foreign_keys` included. A statement that touches the file before the key is set makes SQLCipher read the header as plaintext.
- SQLCipher never reports a wrong key itself. The driver therefore reads `sqlite_master` once at connect time, so a wrong key or a plaintext file fails in `orm_engine_connect()` with `ORM_ERROR_CONNECTION`, not in the first real query.
- `PRAGMA cipher_memory_security = ON` is set on every keyed connection.
- The engine keeps a private copy of the key and wipes it when the key is replaced, cleared or finalized. The key is never exposed as a property and never appears in the GIR.
- Builds without SQLCipher refuse to accept a key and return `ORM_ERROR_NOT_SUPPORTED`. A caller that asked for encryption never gets a plaintext file. `orm_engine_supports_encryption()` reports which kind of build this is.
- Raw keys must be exactly 32 bytes. Empty passphrases are refused.
- SQLCipher and plain SQLite export the same `sqlite3_*` symbols. If another library loads plain libsqlite3 first, the dynamic linker binds the open to it, and keying that handle would crash. Before keying, the driver checks `sqlite3_compileoption_used("HAS_CODEC")` on whichever library actually answered. If the codec is missing, it refuses with `ORM_ERROR_NOT_SUPPORTED`, so the program neither crashes nor runs unencrypted. Applications should link libsqlcipher ahead of libraries that pull in libsqlite3.

## Built-in drivers

| Driver | Schemes | Build flag | Library |
|--------|---------|------------|---------|
| sqlite | `sqlite`, `sqlite3` | `ENABLE_SQLITE=1` (default) | sqlite3 |
| postgres | `postgresql`, `postgres` | `ENABLE_POSTGRES=1` | libpq |
| mysql | `mysql`, `mariadb` | `ENABLE_MYSQL=1` | mysqlclient / mariadb-connector-c |

A backend that was not compiled in is simply absent from the registry, so
its URLs fail at parse time with a message naming the build flag —
rather than succeeding into a half-built connection.
