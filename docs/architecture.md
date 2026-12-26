# orm-glib Architecture

This document describes the internal architecture and design patterns used in orm-glib.

## Overview

orm-glib is organized into several layers, each with distinct responsibilities:

```
┌─────────────────────────────────────────────────────────────┐
│                      ORM Layer                              │
│  (OrmSession, OrmQuery, OrmMapper, OrmSerializable)         │
├─────────────────────────────────────────────────────────────┤
│                    SQL Expression Layer                     │
│  (OrmSelect, OrmInsert, OrmUpdate, OrmDelete, OrmExpression)│
├─────────────────────────────────────────────────────────────┤
│                      Schema Layer                           │
│  (OrmTable, OrmColumn, OrmForeignKey, OrmIndex, OrmMetadata)│
├─────────────────────────────────────────────────────────────┤
│                      Dialect Layer                          │
│  (OrmDialect, OrmTypeCompiler, OrmDdlCompiler)              │
├─────────────────────────────────────────────────────────────┤
│                      Engine Layer                           │
│  (OrmEngine, OrmConnection, OrmConnectionPool, OrmResult)   │
├─────────────────────────────────────────────────────────────┤
│                    Migration Layer                          │
│  (OrmMigration, OrmMigrator)                                │
├─────────────────────────────────────────────────────────────┤
│                      Core Layer                             │
│  (OrmValue, OrmError, OrmEnums, SQL Types)                  │
└─────────────────────────────────────────────────────────────┘
```

## Core Layer

### OrmValue

`OrmValue` is the fundamental value wrapper for database data. It provides a uniform interface for handling different SQL types.

```c
typedef enum {
    ORM_VALUE_TYPE_NULL,
    ORM_VALUE_TYPE_INTEGER,
    ORM_VALUE_TYPE_FLOAT,
    ORM_VALUE_TYPE_STRING,
    ORM_VALUE_TYPE_BOOLEAN,
    ORM_VALUE_TYPE_DATETIME,
    ORM_VALUE_TYPE_BLOB
} OrmValueType;
```

### SQL Types

The `src/types/` directory contains OrmSqlType subclasses that define how GLib types map to SQL column types:

| Class | GType | SQLite | PostgreSQL | MySQL |
|-------|-------|--------|------------|-------|
| OrmInteger | G_TYPE_INT64 | INTEGER | BIGINT | BIGINT |
| OrmString | G_TYPE_STRING | TEXT | VARCHAR | VARCHAR |
| OrmText | G_TYPE_STRING | TEXT | TEXT | TEXT |
| OrmBoolean | G_TYPE_BOOLEAN | INTEGER | BOOLEAN | TINYINT(1) |
| OrmFloat | G_TYPE_DOUBLE | REAL | DOUBLE | DOUBLE |
| OrmDateTime | G_TYPE_DATE_TIME | TEXT | TIMESTAMP | DATETIME |
| OrmBlob | G_TYPE_BYTES | BLOB | BYTEA | BLOB |

## Engine Layer

### OrmEngine

The entry point for database connections. Parses connection URLs and creates the appropriate dialect.

```c
OrmEngine *engine = orm_engine_new ("sqlite://app.db", &error);
OrmDialect *dialect = orm_engine_get_dialect (engine);
OrmConnection *conn = orm_engine_connect (engine, &error);
```

**Responsibilities:**
- Parse connection URL (driver, host, port, database, credentials)
- Instantiate the correct dialect
- Create connections

### OrmConnection

Wraps the native database connection handle and provides a uniform interface.

```c
gboolean orm_connection_execute (OrmConnection *conn, const gchar *sql, GError **error);
OrmResult *orm_connection_query (OrmConnection *conn, const gchar *sql, GError **error);
OrmTransaction *orm_connection_begin (OrmConnection *conn, GError **error);
```

### OrmConnectionPool

A bounded set of connections for one engine, lent one borrower at a time.
Each connection still runs one statement at a time on its own worker
thread; the pool is how an application gets several of them. Release
rolls back abandoned transactions and restores the default isolation
level; an idle reaper runs in the pool's `GMainContext`. See
[connection-pool.md](connection-pool.md).

```c
OrmConnectionPool *pool = orm_connection_pool_new (engine, 8, &error);
OrmConnection *conn = orm_connection_pool_acquire (pool, NULL, &error);
/* ... */
orm_connection_pool_release (pool, conn);
```

### OrmTransaction

Manages transaction state (begin, commit, rollback).

```c
OrmTransaction *tx = orm_connection_begin (conn, &error);
/* ... operations ... */
orm_transaction_commit (tx, &error);
/* or: orm_transaction_rollback (tx, &error); */
```

### OrmResult / OrmRow

Query results are returned as `OrmResult`, which provides iteration over rows:

```c
OrmResult *result = orm_connection_query (conn, "SELECT * FROM users", &error);
OrmRow *row;
while ((row = orm_result_fetch_row (result)) != NULL)
{
    OrmValue *val = orm_row_get_value (row, "name");
    g_print ("Name: %s\n", orm_value_get_string (val));
    g_object_unref (row);
}
```

## Migration Layer

`OrmMigration` is a boxed value: either one SQL statement per direction or a
callback that receives the idle connection and dialect. `OrmMigrator` copies
the list, retains the connection, and runs steps only when
`orm_migrator_up()` / `orm_migrator_down()` are called. History lives in
`schema_migrations` with a SHA-256 checksum of the up text. See
[migrations.md](migrations.md).

## Dialect Layer

### OrmDialect Interface

Dialects encapsulate database-specific behavior:

```c
struct _OrmDialectInterface
{
    GTypeInterface g_iface;

    const gchar *   (*get_name)           (OrmDialect *dialect);
    const gchar *   (*get_driver)         (OrmDialect *dialect);
    gboolean        (*supports_returning) (OrmDialect *dialect);
    OrmTypeCompiler * (*get_type_compiler)  (OrmDialect *dialect);
    OrmDdlCompiler *  (*get_ddl_compiler)   (OrmDialect *dialect);
};
```

### OrmTypeCompiler

Converts OrmSqlType instances to SQL type strings:

```c
/* OrmInteger -> "INTEGER" (SQLite) or "BIGINT" (PostgreSQL) */
gchar *type_str = orm_type_compiler_compile (compiler, sql_type);
```

### OrmDdlCompiler

Generates DDL statements (CREATE TABLE, ALTER TABLE, etc.):

```c
gchar *sql = orm_ddl_compiler_compile_create_table (ddl, table, if_not_exists);
/* Result: CREATE TABLE IF NOT EXISTS users (...) */
```

## Schema Layer

### OrmTable

Represents a database table schema:

```c
OrmTable *table = orm_table_new ("users");
orm_table_add_column (table, column);
orm_table_set_primary_key (table, pk);
orm_table_add_foreign_key (table, fk);
orm_table_add_index (table, idx);
```

The primary key is the `OrmPrimaryKey` the table was given, or else every
column flagged with `orm_column_set_primary_key()`. CREATE TABLE writes it
once: beside the column when there is one, and as a constraint of the
table when there are several, or when a named key's column is not flagged.

### OrmColumn

Represents a table column:

```c
OrmColumn *col = orm_column_new ("email", ORM_TYPE_STRING);
orm_column_set_nullable (col, FALSE);
orm_column_set_unique (col, TRUE);
orm_column_set_default (col, "'unknown'");
```

### OrmForeignKey

Defines foreign key constraints:

```c
OrmForeignKey *fk = orm_foreign_key_new ("fk_posts_author", "authors");
orm_foreign_key_add_column (fk, "author_id", "id");
orm_foreign_key_set_on_delete (fk, ORM_FK_CASCADE);
orm_foreign_key_set_on_update (fk, ORM_FK_SET_NULL);
```

## SQL Expression Layer

### OrmExpression

Base class for SQL expressions. All SQL building blocks inherit from this.

### Statement Builders

- **OrmSelect**: SELECT queries with WHERE, ORDER BY, LIMIT, OFFSET
- **OrmInsert**: INSERT statements
- **OrmUpdate**: UPDATE statements with WHERE clause
- **OrmDelete**: DELETE statements with WHERE clause

```c
OrmSelect *select = orm_select_new ();
orm_select_add_column (select, "name");
orm_select_from (select, "users");
orm_select_where (select, where_expr);
orm_select_order_by (select, "name", FALSE);
orm_select_limit (select, 10);

gchar *sql = orm_select_compile (select, dialect);
/* Result: SELECT name FROM users WHERE ... ORDER BY name LIMIT 10 */
```

## ORM Layer

### OrmSerializable Interface

The key interface that GObjects implement to be persistable:

```c
struct _OrmSerializableInterface
{
    GTypeInterface g_iface;

    /* Serialize property to database value */
    OrmValue *    (*serialize_property)   (OrmSerializable *self,
                                           const gchar     *property_name,
                                           const GValue    *value,
                                           GParamSpec      *pspec);

    /* Deserialize database value to property */
    gboolean      (*deserialize_property) (OrmSerializable *self,
                                           const gchar     *property_name,
                                           GValue          *value,
                                           GParamSpec      *pspec,
                                           OrmValue        *db_value);

    /* Table metadata */
    const gchar * (*get_table_name)       (OrmSerializable *self);
    const gchar * (*get_primary_key)      (OrmSerializable *self);
};
```

### OrmMapper

Maps a GType to a database table. Automatically created from OrmSerializable types:

```c
OrmMapper *mapper = orm_mapper_new_from_serializable (MY_TYPE_USER);
OrmTable *table = orm_mapper_to_table (mapper);
```

The mapper inspects GObject properties and creates corresponding columns.

### OrmSession

Implements the Unit of Work pattern. Tracks object state and batches database operations:

```c
OrmSession *session = orm_session_new_with_connection (conn);
orm_session_register_mapper (session, mapper);

/* Track new object */
orm_session_add (session, obj);

/* Track deletion */
orm_session_delete (session, obj);

/* Change a loaded object: no call needed, the session sees it */
g_object_set (other, "name", "renamed", NULL);

/* Flush all changes to database */
orm_session_commit (session, &error);
```

**Object States:**
- **Transient**: Not associated with session
- **Pending**: Added to session, not yet committed
- **Persistent**: Committed to database, tracked by identity map
- **Dirty**: Persistent, and changed since it was last read or written
- **Deleted**: Marked for deletion, pending commit

Every object the session reads -- through `orm_session_get()` or an
`OrmQuery` -- or writes is snapshotted: the session keeps the row as it
last saw it.  An object is dirty when its mapped properties no longer
match that snapshot, and `orm_session_flush()` writes an `UPDATE` of the
changed columns only, naming the row by the key in the snapshot (so a
changed primary key is written too), built through `OrmUpdate` for the
connection's dialect.  Flush order is INSERTs, UPDATEs, DELETEs.  An
UPDATE that changes no row means the row was deleted behind the
session's back, and the flush fails with `ORM_ERROR_NOT_FOUND` (except
on MySQL, which counts rows changed rather than matched, so zero is not
evidence there).  `orm_session_add()` on an object that is already
persistent schedules nothing (and takes back an `orm_session_delete()`).

The session's statements run in one transaction.  The first one
`orm_session_flush()` sends opens it, `orm_session_commit()` ends it, and
closing the session without a commit rolls it back.  When a statement or
the COMMIT fails, the transaction is rolled back at once and every change
goes back to pending -- a generated key included -- so nothing is half
written, no lock is held, and the caller may put right what was refused
and commit again.  On a connection that already has a transaction open
(an `OrmTransaction`, or a `BEGIN` sent as SQL) the session joins it
instead: it neither commits nor rolls back what it did not open.  Do not
end the session's own transaction with raw SQL; if it has ended without
the session (SQLite rolls back by itself when the disk is full), the next
flush or commit writes nothing, fails with
`ORM_ERROR_TRANSACTION_FAILED` and has every change pending again.
`orm_session_is_dirty()` is `TRUE` until flushed changes are committed.

`orm_session_rollback()` undoes everything since the last commit, flushed
or not: added objects leave the session, deletions are forgotten, and
every changed persistent object gets the values of its row back.
`orm_session_close()` detaches everything without rewriting the caller's
objects.

The session holds its own reference to every object it tracks, in every
state, so the caller may drop theirs as soon as an object is added or
marked for deletion -- including an object the session has never loaded,
such as one built by hand with its primary key set.  The reference is
released when the change has been written (or rolled back, expunged or
the session closed).  Deleting an object whose mapper has no primary key
makes the flush fail with `ORM_ERROR_MAPPER_ERROR` rather than silently
skipping it.

### OrmIdentityMap

Ensures each database row maps to exactly one GObject instance:

```c
/* Internal to OrmSession */
GObject *obj = orm_identity_map_get (map, TYPE_USER, primary_key_value);
if (obj == NULL)
{
    obj = /* load from database */;
    orm_identity_map_add (map, obj, primary_key_value);
}
```

### OrmQuery

High-level query builder that works with GTypes:

```c
OrmQuery *query = orm_session_query (session, MY_TYPE_USER);

/* Equality filter */
OrmValue *val = orm_value_new_string ("alice@example.com");
orm_query_filter_by (query, "email", val);

/* Comparison filter */
OrmValue *age = orm_value_new_integer (18);
orm_query_filter (query, "age", ORM_OP_GTE, age);

/* Ordering and pagination */
orm_query_order_by (query, "created_at", TRUE);  /* DESC */
orm_query_limit (query, 20);
orm_query_offset (query, 40);

/*
 * A filter holds one value: ORM_OP_IN, ORM_OP_NOT_IN and ORM_OP_BETWEEN
 * are refused with ORM_ERROR_NOT_SUPPORTED when the query runs (build
 * an OrmSelect for those).  ORM_OP_ILIKE is LOWER(col) LIKE LOWER(?)
 * outside PostgreSQL.  Equality with a NULL value is written IS NULL.
 * orm_query_delete() returns the rows it deleted, and refuses a query
 * with a limit or an offset, which a DELETE cannot have.
 */

/* The SQL for any dialect, values bound ($n on PostgreSQL) */
gchar *sql = orm_query_compile (query, ORM_DIALECT_POSTGRES, &params, &error);

/* Execute */
GList *results = orm_query_all (query, &error);
GObject *first = orm_query_first (query, &error);
gint64 count = orm_query_count (query, &error);
```

A read that fails is never reported as absent data.  SQLite reports a
lock or an I/O error while the rows are stepped, after the query itself
succeeded, so `orm_query_all()`, `orm_query_count()` (-1),
`orm_session_get()` and `orm_session_refresh()` check for that and set
`error`; rows read before the failure are discarded.  An empty list or a
`NULL` object with no error set is the only "nothing there".

## Design Patterns

### Factory Pattern

`OrmEngine` acts as a factory for connections and selects the appropriate dialect based on the connection URL.

### Unit of Work

`OrmSession` tracks all changes to objects and commits them as a single transaction.

### Identity Map

Ensures object identity - the same database row always maps to the same GObject instance within a session.  An `OrmQuery` result for a row the session already holds is that object, as it stands (unwritten changes included); any other row becomes a new object attached to the session.

### Repository Pattern

`OrmQuery` provides a collection-like interface for querying entities.

### Strategy Pattern

Dialects implement strategy pattern - different SQL generation strategies for different databases.

## Thread Safety

orm-glib is **not thread-safe** by default. Each thread should have its own:
- `OrmSession` instance
- `OrmConnection` instance

The `OrmEngine` can be shared across threads for creating new connections.

## Memory Management

orm-glib uses GLib's reference counting. All returned objects should be unreferenced when done:

```c
g_autoptr(OrmSession) session = orm_session_new_with_connection (conn);
g_autoptr(OrmQuery) query = orm_session_query (session, MY_TYPE);
g_autoptr(GList) results = orm_query_all (query, &error);
/* ... use results ... */
g_list_free_full (results, g_object_unref);
```

Use `g_autoptr()` for automatic cleanup where possible.
