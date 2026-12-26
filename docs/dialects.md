# Database Dialects

orm-glib supports multiple database backends through its dialect system. Each dialect handles database-specific SQL generation and type mapping.

## Supported Databases

| Database | Dialect Class | Build Flag | Required Library |
|----------|---------------|------------|------------------|
| SQLite | OrmSqliteDialect | ENABLE_SQLITE=1 (default) | sqlite3 |
| PostgreSQL | OrmPostgresDialect | ENABLE_POSTGRES=1 | libpq |
| MySQL/MariaDB | OrmMysqlDialect | ENABLE_MYSQL=1 | mysqlclient |

## Building with Specific Dialects

```bash
# SQLite only (default)
make

# SQLite + PostgreSQL
make ENABLE_POSTGRES=1

# SQLite + MySQL
make ENABLE_MYSQL=1

# All dialects
make ENABLE_POSTGRES=1 ENABLE_MYSQL=1
```

## Identifier quoting

Every name the library writes into SQL -- tables, columns, aliases,
index and constraint names from the statement builders and the DDL
compilers, and savepoint names -- is quoted for the dialect (double
quotes; backticks on MySQL) with the quote character doubled inside
it, so a name holding one is just an odd name.  Before 0.3.3 those
paths wrapped the name without escaping, and a name containing the
quote character closed its own quoting and the rest ran as SQL.

## Bound parameters

The statement builders (`OrmSelect`, `OrmInsert`, `OrmUpdate`,
`OrmDelete`), `OrmQuery` (see `orm_query_compile()`) and `OrmSession`
bind every value and write the placeholder the backend expects: `?` on
SQLite and MySQL, and `$1`, `$2`, ... on PostgreSQL, numbered by the
value's position in the `params` list -- which the builders fill in the
order the SQL text is written, across the select list, joins, `WHERE`,
`HAVING`, `SET` and `VALUES`.  Up to 0.3.3 every builder wrote `?`,
which libpq rejects, so no parameterised statement the library built
could run on PostgreSQL.  `OrmQuery` and `OrmSession` write for the
dialect of the session's connection.

On PostgreSQL, which has no per-connection last insert id, the session
reads a generated primary key back with `INSERT ... RETURNING`; SQLite
and MySQL use the connection's last insert id.  A primary key the caller
set (one the mapper does not mark auto-increment) is never overwritten.

## String literals

Prefer bound parameters: pass a `GList **params` to the `*_compile()`
functions and the value never becomes SQL text.  When `params` is
`NULL` the builders write each `OrmLiteral` inline, and
`orm_dialect_quote_string()` does the same for text you assemble
yourself.  Both write the literal for the dialect: a single quote is
doubled everywhere, and on MySQL a backslash is doubled too, because
MySQL's default `sql_mode` reads a backslash in a literal as an escape.
Up to 0.3.3 MySQL got quote-doubling only, so `\' OR 1=1 -- `
compiled to `'\'' OR 1=1 -- '`: the backslash escaped one quote, the
other closed the literal, and the rest ran as SQL.  Under
`NO_BACKSLASH_ESCAPES` a doubled backslash is stored as two -- wrong
data, never SQL -- which is one more reason to bind.  PostgreSQL is
assumed to run with `standard_conforming_strings` on (its default since
9.1), where a backslash is an ordinary character, as it always is in
SQLite.

## Connection URLs

### SQLite

```
sqlite:///path/to/database.db
sqlite://relative/database.db
sqlite:///:memory:
sqlite:///file:/name?vfs=memdb
sqlite:///file:name?mode=memory&cache=shared
```

Everything after `sqlite://` is the path as written: a third slash is
the root of an absolute path, and with two slashes the path is relative
to the working directory when the connection opens.
`orm_engine_new_sqlite()` builds exactly that, so
`orm_engine_new_sqlite ("app.db", ...)` opens `./app.db` -- before 0.3.3
it opened `/app.db`.

A path starting with `file:` is a SQLite URI (connections open with
`SQLITE_OPEN_URI`); the two URI forms above name an in-memory database
that every connection opening the same name shares. See
[off-main-thread.org](off-main-thread.org).

**Examples:**
```c
/* Absolute path */
orm_engine_new ("sqlite:///var/data/app.db", &error);

/* Relative path */
orm_engine_new ("sqlite://local.db", &error);

/* In-memory database */
orm_engine_new ("sqlite:///:memory:", &error);
```

Closing a connection while a result or row stream still holds a
statement closes the database when that statement is finalized
(`sqlite3_close_v2`).  Before 0.3.3 the close was refused with
`SQLITE_BUSY`, ignored, and the handle -- its descriptor and its locks
-- leaked for the life of the process.

Every SQLite connection is opened with `PRAGMA foreign_keys = ON` and a
5-second busy timeout: a statement that meets another connection's lock
waits up to 5 s for it instead of failing at once with "database is
locked" (SQLite's own default is not to wait). Change it per connection
with `PRAGMA busy_timeout = N` in milliseconds; 0 restores fail-fast.
The timeout is set before a SQLCipher key is applied, so the key's own
check (it reads the file) also waits for a lock another connection holds,
instead of failing as if the key were wrong.

#### Refusing a symbolic link (`ORM_OPEN_FLAGS_NOFOLLOW`)

```c
engine = orm_engine_new_sqlite ("/var/lib/app/store.db", &error);
if (!orm_engine_set_open_flags (engine, ORM_OPEN_FLAGS_NOFOLLOW, &error))
    return FALSE;
```

Every connection the engine opens afterwards passes
`SQLITE_OPEN_NOFOLLOW`, so opening fails when the database path is a
symbolic link instead of following it. A caller that checks the path
itself (opens it `O_NOFOLLOW`, compares the file's identity) needs this
to close the window between its check and SQLite's open, in which a
process of the same user could swap in a link. Notes:

- It covers the main database file only. SQLite does not apply it to the
  `-wal`, `-shm` or `-journal` files beside it; check those yourself.
- It needs SQLite 3.31 or newer. On an older SQLite (which would ignore
  the bit and follow the link) the connection is refused with
  `ORM_ERROR_NOT_SUPPORTED`, never opened through the link.
- Setting it on a PostgreSQL or MySQL engine fails with
  `ORM_ERROR_NOT_SUPPORTED`, as does an unknown flag bit.
- Connections already open, and idle ones in a pool, are unaffected; set
  the flags before the first connect.

### PostgreSQL

```
postgresql://[user[:password]@][host][:port]/database
postgres://[user[:password]@][host][:port]/database
```

**Examples:**
```c
/* Full connection string */
orm_engine_new ("postgresql://myuser:secret@localhost:5432/mydb", &error);

/* Using defaults (localhost:5432) */
orm_engine_new ("postgresql://myuser@/mydb", &error);

/* Unix socket connection */
orm_engine_new ("postgresql://myuser@/mydb?host=/var/run/postgresql", &error);
```

### MySQL/MariaDB

```
mysql://[user[:password]@][host][:port]/database
```

**Examples:**
```c
/* Full connection string */
orm_engine_new ("mysql://root:password@localhost:3306/mydb", &error);

/* Using defaults */
orm_engine_new ("mysql://root@localhost/mydb", &error);
```

## Type Mapping

### SQLite

| ORM Type | SQLite Type | Notes |
|----------|-------------|-------|
| OrmInteger | INTEGER | 64-bit signed integer |
| OrmString | TEXT | UTF-8 text |
| OrmText | TEXT | Same as OrmString |
| OrmBoolean | INTEGER | 0 = FALSE, 1 = TRUE |
| OrmFloat | REAL | 64-bit IEEE floating point |
| OrmDateTime | TEXT | ISO8601 format |
| OrmBlob | BLOB | Binary data |

**SQLite-specific notes:**
- SQLite uses dynamic typing; types are affinities
- Boolean values stored as 0/1 integers
- DateTime stored as ISO8601 text strings, with the offset of the `GDateTime`
- Foreign keys must be enabled per-connection:
  ```c
  orm_connection_execute (conn, "PRAGMA foreign_keys = ON", &error);
  ```

### PostgreSQL

| ORM Type | PostgreSQL Type | Notes |
|----------|-----------------|-------|
| OrmInteger | BIGINT | 64-bit signed integer |
| OrmString | VARCHAR(255) | Default length 255 |
| OrmText | TEXT | Unlimited text |
| OrmBoolean | BOOLEAN | Native boolean |
| OrmFloat | DOUBLE PRECISION | 64-bit floating point |
| OrmDateTime | TIMESTAMP | No timezone; stored in UTC |
| OrmBlob | BYTEA | Binary data |

**PostgreSQL-specific notes:**
- Native boolean type supported
- A TIMESTAMP keeps no zone, and PostgreSQL ignores one it is given, so the driver converts a `GDateTime` to UTC and reads the column as UTC
- BYTEA is decoded to the bytes, whatever `bytea_output` says
- RETURNING clause supported for INSERT
- Sequences used for auto-increment (SERIAL)
- Full transaction support with savepoints

### MySQL/MariaDB

| ORM Type | MySQL Type | Notes |
|----------|------------|-------|
| OrmInteger | BIGINT | 64-bit signed integer |
| OrmString | VARCHAR(255) | Default length 255 |
| OrmText | TEXT | Up to 65,535 bytes |
| OrmBoolean | TINYINT(1) | 0 = FALSE, 1 = TRUE |
| OrmFloat | DOUBLE | 64-bit floating point |
| OrmDateTime | DATETIME | No timezone; stored in UTC |
| OrmBlob | BLOB | Up to 65,535 bytes |

**MySQL-specific notes:**
- Boolean stored as TINYINT(1)
- A DATETIME takes no zone, so the driver converts a `GDateTime` to UTC and reads the column as UTC. What the server fills in by itself (`CURRENT_TIMESTAMP`, a TIMESTAMP column) is in the session's `time_zone`; set that to `+00:00` if you use both
- TEXT columns are read as strings and BLOB columns as bytes; the two are told apart by the column's character set
- AUTO_INCREMENT for primary keys
- InnoDB engine required for foreign keys
- LAST_INSERT_ID() for retrieving inserted ID

## Dialect-Specific Features

### OFFSET without LIMIT

Only PostgreSQL has it. `OrmSelect` and `OrmQuery` add the limit that means "all" elsewhere: `LIMIT -1` on SQLite and `LIMIT 18446744073709551615` on MySQL.

### RETURNING Clause

PostgreSQL supports RETURNING to get inserted/updated values:

```c
if (orm_dialect_supports_returning (dialect))
{
    /* INSERT INTO users (name) VALUES ('Alice') RETURNING id */
}
else
{
    /* INSERT then SELECT last_insert_rowid() / LAST_INSERT_ID() */
}
```

### Auto-increment Primary Keys

| Database | Syntax |
|----------|--------|
| SQLite | `INTEGER PRIMARY KEY` (implicit ROWID) |
| PostgreSQL | `SERIAL` or `BIGSERIAL` |
| MySQL | `BIGINT AUTO_INCREMENT` |

### DDL Differences

**CREATE TABLE:**

```sql
/* SQLite */
CREATE TABLE IF NOT EXISTS users (
    id INTEGER PRIMARY KEY,
    name TEXT NOT NULL,
    active INTEGER DEFAULT 1
);

/* PostgreSQL */
CREATE TABLE IF NOT EXISTS users (
    id BIGSERIAL PRIMARY KEY,
    name VARCHAR(255) NOT NULL,
    active BOOLEAN DEFAULT TRUE
);

/* MySQL */
CREATE TABLE IF NOT EXISTS users (
    id BIGINT AUTO_INCREMENT PRIMARY KEY,
    name VARCHAR(255) NOT NULL,
    active TINYINT(1) DEFAULT 1
) ENGINE=InnoDB;
```

## Foreign Key Actions

All dialects support foreign key constraint actions:

```c
typedef enum {
    ORM_FK_NO_ACTION,   /* Database default */
    ORM_FK_RESTRICT,    /* Prevent deletion */
    ORM_FK_CASCADE,     /* Delete/update related rows */
    ORM_FK_SET_NULL,    /* Set FK column to NULL */
    ORM_FK_SET_DEFAULT  /* Set FK column to default */
} OrmForeignKeyAction;
```

```c
OrmForeignKey *fk = orm_foreign_key_new ("fk_posts_author", "authors");
orm_foreign_key_add_column (fk, "author_id", "id");
orm_foreign_key_set_on_delete (fk, ORM_FK_CASCADE);
orm_foreign_key_set_on_update (fk, ORM_FK_SET_NULL);
```

**Note:** SQLite requires `PRAGMA foreign_keys = ON` to enforce foreign keys.

## Transaction Isolation

Isolation is set either for the whole session or for a single transaction:

```c
/* Session-wide: governs every transaction started afterwards. */
orm_connection_set_isolation_level (conn, ORM_ISOLATION_REPEATABLE_READ, &error);

/* One transaction only; the session default is untouched. */
tx = orm_connection_begin_transaction_with_isolation (
         conn, ORM_ISOLATION_SERIALIZABLE, &error);
```

`orm_connection_get_isolation_level()` reports the level the connection is
known to be using. It is tracked, not queried: it starts at the backend
default and follows each successful set, so a level changed by raw SQL
behind the library's back is not reflected.

| Level | SQLite | PostgreSQL | MySQL/MariaDB |
|-------|--------|------------|---------------|
| `READ_UNCOMMITTED` | `PRAGMA read_uncommitted = 1` | yes | yes |
| `READ_COMMITTED` | **`ORM_ERROR_NOT_SUPPORTED`** | yes (default) | yes |
| `REPEATABLE_READ` | **`ORM_ERROR_NOT_SUPPORTED`** | yes | yes (default) |
| `SERIALIZABLE` | yes (default; applied as a no-op) | yes | yes |

SQLite has no isolation-level statement. It is serializable natively, so
asking for `SERIALIZABLE` succeeds without touching the connection, and the
two middle levels fail rather than silently giving you something other than
what you asked for. A `begin_transaction_with_isolation` that cannot honour
the level opens no transaction at all.

The backends also disagree about ordering, which the implementation hides:
MySQL's `SET TRANSACTION` configures the *next* transaction and must
precede `BEGIN`, while PostgreSQL's must be the first statement *inside*
the transaction.

## Custom Dialects

To implement a custom dialect:

1. Implement `OrmDialect` interface
2. Implement `OrmTypeCompiler` for type mapping
3. Implement `OrmDdlCompiler` for DDL generation

```c
/* Example: Custom dialect header */
#define MY_TYPE_CUSTOM_DIALECT (my_custom_dialect_get_type ())
G_DECLARE_FINAL_TYPE (MyCustomDialect, my_custom_dialect, MY, CUSTOM_DIALECT, GObject)

/* Implement OrmDialect interface */
static void
my_custom_dialect_iface_init (OrmDialectInterface *iface)
{
    iface->get_name = my_custom_dialect_get_name;
    iface->get_driver = my_custom_dialect_get_driver;
    iface->supports_returning = my_custom_dialect_supports_returning;
    iface->get_type_compiler = my_custom_dialect_get_type_compiler;
    iface->get_ddl_compiler = my_custom_dialect_get_ddl_compiler;
}
```

## Testing with Different Databases

### SQLite (In-Memory)

Best for unit tests - fast and requires no setup:

```c
engine = orm_engine_new ("sqlite:///:memory:", &error);
```

### PostgreSQL (Docker)

```bash
docker run --name test-postgres -e POSTGRES_PASSWORD=test -p 5432:5432 -d postgres:15

# In tests
engine = orm_engine_new ("postgresql://postgres:test@localhost/postgres", &error);
```

### MySQL (Docker)

```bash
docker run --name test-mysql -e MYSQL_ROOT_PASSWORD=test -p 3306:3306 -d mysql:8

# In tests
engine = orm_engine_new ("mysql://root:test@localhost/mysql", &error);
```

## Performance Considerations

### SQLite
- Great for single-user, embedded applications
- Use WAL mode for better concurrency: `PRAGMA journal_mode=WAL`
- Consider connection pooling for web applications

### PostgreSQL
- Excellent for concurrent access
- Use prepared statements for repeated queries
- Connection pooling recommended (external: PgBouncer)

### MySQL
- Good balance of features and performance
- Use InnoDB for transactions and foreign keys
- Connection pooling recommended
