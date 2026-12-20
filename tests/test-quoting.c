/* test-quoting.c
 *
 * Copyright 2025 Zach Podbielniak
 *
 * This file is part of orm-glib.
 *
 * orm-glib is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * orm-glib is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with orm-glib.  If not, see <https://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * Identifier and string quoting.
 *
 * A table or column name is not always something the programmer typed:
 * a schema browser reads names out of a catalog, and a migration reads
 * them out of a file. If quoting does not escape the quote character
 * itself, a name containing one closes its own quoting and everything
 * after it is parsed as SQL -- so `x" ; DROP TABLE users --` is not a
 * name, it is a statement.
 *
 * These tests exist because the identifier path did not escape while the
 * string-literal path always did.
 */

#include <glib.h>
#include <glib-object.h>

#define ORM_INSIDE
#include "orm.h"
#undef ORM_INSIDE

/*
 * Asserts that @quoted is @raw wrapped in @qc with every internal @qc
 * doubled -- i.e. that unwrapping it yields exactly @raw again.
 */
static void
assert_round_trips (const gchar *quoted,
                    const gchar *raw,
                    gchar        qc)
{
    GString     *unwrapped;
    const gchar *p;
    gsize        len;

    g_assert_nonnull (quoted);
    len = strlen (quoted);

    g_assert_cmpint (len, >=, 2);
    g_assert_cmpint (quoted[0], ==, qc);
    g_assert_cmpint (quoted[len - 1], ==, qc);

    unwrapped = g_string_new (NULL);

    for (p = quoted + 1; p < quoted + len - 1; p++)
    {
        if (*p == qc)
        {
            /* Must be a doubled pair, never a lone quote. */
            g_assert_cmpint (*(p + 1), ==, qc);
            p++;
        }
        g_string_append_c (unwrapped, *p);
    }

    g_assert_cmpstr (unwrapped->str, ==, raw);
    g_string_free (unwrapped, TRUE);
}

static void
test_quoting_identifier_plain (void)
{
    g_autoptr(GObject) obj = NULL;
    OrmDialect        *dialect;
    g_autofree gchar  *quoted = NULL;

    dialect = orm_dialect_for_type (ORM_DIALECT_SQLITE);
    obj = G_OBJECT (dialect);

    quoted = orm_dialect_quote_identifier (dialect, "users");
    g_assert_cmpstr (quoted, ==, "\"users\"");
}

/*
 * The injection case.  Before the quote character was doubled, this
 * produced "x";DROP TABLE users;--" -- a closed identifier followed by
 * live SQL.
 */
static void
test_quoting_identifier_embedded_quote (void)
{
    g_autoptr(GObject) obj = NULL;
    OrmDialect        *dialect;
    g_autofree gchar  *quoted = NULL;
    const gchar       *hostile = "x\";DROP TABLE users;--";

    dialect = orm_dialect_for_type (ORM_DIALECT_SQLITE);
    obj = G_OBJECT (dialect);

    quoted = orm_dialect_quote_identifier (dialect, hostile);

    /*
     * The round-trip check is the real assertion: it walks the quoted
     * form and fails on any quote character that is not part of a
     * doubled pair, which is exactly the condition that would let the
     * payload out.
     */
    assert_round_trips (quoted, hostile, '"');
}

static void
test_quoting_identifier_only_quotes (void)
{
    g_autoptr(GObject) obj = NULL;
    OrmDialect        *dialect;
    g_autofree gchar  *quoted = NULL;

    dialect = orm_dialect_for_type (ORM_DIALECT_SQLITE);
    obj = G_OBJECT (dialect);

    quoted = orm_dialect_quote_identifier (dialect, "\"\"");
    assert_round_trips (quoted, "\"\"", '"');
}

static void
test_quoting_identifier_empty (void)
{
    g_autoptr(GObject) obj = NULL;
    OrmDialect        *dialect;
    g_autofree gchar  *quoted = NULL;

    dialect = orm_dialect_for_type (ORM_DIALECT_SQLITE);
    obj = G_OBJECT (dialect);

    quoted = orm_dialect_quote_identifier (dialect, "");
    g_assert_cmpstr (quoted, ==, "\"\"");
}

#ifdef ORM_ENABLE_MYSQL
/*
 * MySQL quotes with backticks and overrides the default implementation,
 * so it needs its own escaping and its own test.
 */
static void
test_quoting_identifier_mysql_backtick (void)
{
    g_autoptr(GObject) obj = NULL;
    OrmDialect        *dialect;
    g_autofree gchar  *plain = NULL;
    g_autofree gchar  *hostile = NULL;

    dialect = orm_dialect_for_type (ORM_DIALECT_MYSQL);
    obj = G_OBJECT (dialect);

    plain = orm_dialect_quote_identifier (dialect, "users");
    g_assert_cmpstr (plain, ==, "`users`");

    hostile = orm_dialect_quote_identifier (dialect, "x`;DROP TABLE users;--");
    assert_round_trips (hostile, "x`;DROP TABLE users;--", '`');
}
#endif

/*
 * String literals were always escaped correctly; this keeps it that way.
 */
static void
test_quoting_string_embedded_quote (void)
{
    g_autoptr(GObject) obj = NULL;
    OrmDialect        *dialect;
    g_autofree gchar  *quoted = NULL;

    dialect = orm_dialect_for_type (ORM_DIALECT_SQLITE);
    obj = G_OBJECT (dialect);

    quoted = orm_dialect_quote_string (dialect, "O'Brien');DROP TABLE t;--");
    assert_round_trips (quoted, "O'Brien');DROP TABLE t;--", '\'');
}

/*
 * Reads one MySQL string literal at @sql the way MySQL does in its
 * default sql_mode (a backslash escapes the next character, '' is a
 * quote) and asserts it ends exactly at the end of @sql and spells
 * @raw.  A literal that ends early leaves the rest of @sql to run as
 * SQL, which is the injection.
 */
static void
assert_mysql_literal (const gchar *sql,
                      const gchar *raw)
{
    GString     *value;
    const gchar *p;

    g_assert_nonnull (sql);
    g_assert_cmpint (sql[0], ==, '\'');

    value = g_string_new (NULL);
    for (p = sql + 1; *p != '\0'; p++)
    {
        if (*p == '\\' && p[1] != '\0')
        {
            p++;
            g_string_append_c (value, *p);
        }
        else if (*p == '\'' && p[1] == '\'')
        {
            p++;
            g_string_append_c (value, '\'');
        }
        else if (*p == '\'')
        {
            break;
        }
        else
        {
            g_string_append_c (value, *p);
        }
    }

    /* The literal's closing quote is the last byte of the statement */
    g_assert_cmpint (*p, ==, '\'');
    g_assert_cmpint (p[1], ==, '\0');
    g_assert_cmpstr (value->str, ==, raw);
    g_string_free (value, TRUE);
}

/*
 * VENTURE #902: an inline string literal compiled for MySQL was escaped
 * by quote-doubling only, so a backslash before a quote ended it early:
 * WHERE `name` = '\'' OR 1=1 -- ' matched every row.
 */
static void
test_quoting_string_mysql_backslash (void)
{
    g_autoptr(OrmSelect) select = NULL;
    g_autoptr(OrmLiteral) literal = NULL;
    g_autofree gchar *sql = NULL;
    g_autofree gchar *lit_sql = NULL;
    g_autofree gchar *sqlite_sql = NULL;
    const gchar *hostile = "\\' OR 1=1 -- ";
    const gchar *where;

    select = orm_select_new ();
    orm_select_from (select, "t");
    orm_select_where (select, ORM_EXPRESSION (orm_binary_expression_new_compare (
        ORM_EXPRESSION (orm_column_element_new ("name")), ORM_OP_EQ,
        ORM_EXPRESSION (orm_literal_new_string (hostile)))));

    sql = orm_select_compile (select, ORM_DIALECT_MYSQL, NULL);
    g_assert_true (g_str_has_prefix (sql, "SELECT * FROM `t` WHERE `name` = "));
    where = sql + strlen ("SELECT * FROM `t` WHERE `name` = ");
    assert_mysql_literal (where, hostile);

    /* A lone trailing backslash cannot escape the closing quote either */
    literal = orm_literal_new_string ("tail\\");
    lit_sql = orm_expression_compile (ORM_EXPRESSION (literal),
                                      ORM_DIALECT_MYSQL, NULL);
    assert_mysql_literal (lit_sql, "tail\\");

    /* SQLite has no backslash escapes: the text is left as it is */
    sqlite_sql = orm_expression_compile (ORM_EXPRESSION (literal),
                                         ORM_DIALECT_SQLITE, NULL);
    g_assert_cmpstr (sqlite_sql, ==, "'tail\\'");
}

#ifdef ORM_ENABLE_MYSQL
/*
 * orm_dialect_quote_string() on the MySQL dialect inherited the same
 * quote-doubling-only default.
 */
static void
test_quoting_string_mysql_dialect_backslash (void)
{
    g_autoptr(GObject) obj = NULL;
    OrmDialect        *dialect;
    g_autofree gchar  *quoted = NULL;

    dialect = orm_dialect_for_type (ORM_DIALECT_MYSQL);
    obj = G_OBJECT (dialect);

    quoted = orm_dialect_quote_string (dialect, "\\' OR 1=1 -- ");
    assert_mysql_literal (quoted, "\\' OR 1=1 -- ");
}
#endif

/*
 * The end-to-end property: a table whose name contains a quote can be
 * created, written and read through quoted identifiers, and nothing in
 * the name is ever executed.
 */
static void
test_quoting_hostile_table_name_round_trip (void)
{
    g_autoptr(OrmEngine)     engine = NULL;
    g_autoptr(OrmConnection) connection = NULL;
    g_autoptr(GError)        error = NULL;
    g_autofree gchar        *quoted = NULL;
    g_autofree gchar        *create = NULL;
    g_autofree gchar        *insert = NULL;
    g_autofree gchar        *select = NULL;
    g_autoptr(OrmResult)     result = NULL;
    g_autoptr(OrmValue)      value = NULL;
    OrmDialect              *dialect;
    const gchar             *hostile = "ev\"il\";DROP TABLE canary;--";

    engine = orm_engine_new ("sqlite:///:memory:", &error);
    g_assert_no_error (error);

    connection = orm_engine_connect (engine, &error);
    g_assert_no_error (error);

    /* A table that must still be here at the end. */
    g_assert_true (orm_connection_execute (
        connection, "CREATE TABLE canary (id INTEGER)", &error));
    g_assert_no_error (error);

    dialect = orm_engine_get_dialect (engine);
    quoted = orm_dialect_quote_identifier (dialect, hostile);

    create = g_strdup_printf ("CREATE TABLE %s (n INTEGER)", quoted);
    g_assert_true (orm_connection_execute (connection, create, &error));
    g_assert_no_error (error);

    insert = g_strdup_printf ("INSERT INTO %s (n) VALUES (42)", quoted);
    g_assert_true (orm_connection_execute (connection, insert, &error));
    g_assert_no_error (error);

    select = g_strdup_printf ("SELECT n FROM %s", quoted);
    result = orm_connection_query (connection, select, &error);
    g_assert_no_error (error);
    value = orm_result_get_scalar (result);
    g_assert_cmpint (orm_value_get_integer (value), ==, 42);

    /* The payload in the name did not run. */
    g_clear_object (&result);
    result = orm_connection_query (connection, "SELECT COUNT(*) FROM canary", &error);
    g_assert_no_error (error);
    g_assert_nonnull (result);
}

#ifdef ORM_ENABLE_SQLITE
/*
 * Asserts the canary table is still there: whatever a hostile name
 * carried did not run.
 */
static void
assert_canary_alive (OrmConnection *connection)
{
    g_autoptr(GError)    error = NULL;
    g_autoptr(OrmResult) result = NULL;

    result = orm_connection_query (connection,
                                   "SELECT name FROM sqlite_master "
                                   "WHERE name = 'canary'", &error);
    g_assert_no_error (error);
    g_assert_nonnull (result);
    g_assert_true (orm_result_next (result));
}

/*
 * VENTURE #813: savepoint names were pasted between double quotes, and
 * the SQLite driver runs a parameterless statement with sqlite3_exec(),
 * which executes every statement in the string -- so this name dropped
 * the canary.  Quoted and escaped, it is just an odd savepoint name, and
 * all three savepoint calls accept it.
 */
static void
test_quoting_savepoint_hostile_name (void)
{
    g_autoptr(OrmEngine)      engine = NULL;
    g_autoptr(OrmConnection)  connection = NULL;
    g_autoptr(OrmTransaction) transaction = NULL;
    g_autoptr(GError)         error = NULL;
    const gchar              *hostile = "a\"; DROP TABLE canary; SAVEPOINT \"b";

    engine = orm_engine_new ("sqlite:///:memory:", &error);
    g_assert_no_error (error);
    connection = orm_engine_connect (engine, &error);
    g_assert_no_error (error);
    g_assert_true (orm_connection_execute (
        connection, "CREATE TABLE canary (id INTEGER)", &error));
    g_assert_no_error (error);

    transaction = orm_connection_begin_transaction (connection, &error);
    g_assert_no_error (error);

    g_assert_true (orm_transaction_savepoint (transaction, hostile, &error));
    g_assert_no_error (error);
    assert_canary_alive (connection);

    g_assert_true (orm_transaction_rollback_to_savepoint (transaction, hostile,
                                                          &error));
    g_assert_no_error (error);
    assert_canary_alive (connection);

    g_assert_true (orm_transaction_release_savepoint (transaction, hostile,
                                                      &error));
    g_assert_no_error (error);
    assert_canary_alive (connection);

    g_assert_true (orm_transaction_commit (transaction, &error));
    g_assert_no_error (error);
    assert_canary_alive (connection);
}

/*
 * VENTURE #813: the six statement builders and the DDL compiler each
 * quoted names with their own printf and none doubled the quote
 * character.  Every name here closes its own quoting unless it is
 * escaped: the table, a column, the index and the primary-key
 * constraint are all hostile, and every statement the library builds
 * from them must run against exactly that table and leave the canary.
 */
static void
test_quoting_builders_hostile_names (void)
{
    g_autoptr(OrmEngine)        engine = NULL;
    g_autoptr(OrmConnection)    connection = NULL;
    g_autoptr(GError)           error = NULL;
    g_autoptr(OrmMetadata)      metadata = NULL;
    g_autoptr(OrmTable)         table = NULL;
    g_autoptr(OrmInteger)       int_type = NULL;
    g_autoptr(OrmColumn)        column = NULL;
    g_autoptr(OrmColumn)        other = NULL;
    g_autoptr(OrmPrimaryKey)    pk = NULL;
    g_autoptr(OrmIndex)         index = NULL;
    g_autoptr(OrmColumnElement) element = NULL;
    g_autoptr(OrmColumnElement) mysql_element = NULL;
    g_autoptr(OrmTableClause)   clause = NULL;
    g_autoptr(OrmInsert)        insert = NULL;
    g_autoptr(OrmUpdate)        update = NULL;
    g_autoptr(OrmSelect)        select = NULL;
    g_autoptr(OrmDelete)        delete = NULL;
    g_autoptr(OrmResult)        result = NULL;
    g_autoptr(OrmValue)         value = NULL;
    OrmDdlCompiler             *ddl;
    GList                      *params = NULL;
    g_autofree gchar           *sql = NULL;
    const gchar *t_name = "t\";DROP TABLE canary;--";
    const gchar *c_name = "c\" FROM sqlite_master; DROP TABLE canary; --";
    const gchar *o_name = "o\"\"";
    const gchar *i_name = "i\" ON canary (id); DROP TABLE canary; --";
    const gchar *k_name = "k\" PRIMARY KEY (x)); DROP TABLE canary; --";

    /* An expression on its own: the column element and table clause. */
    element = orm_column_element_new (c_name);
    sql = orm_expression_compile (ORM_EXPRESSION (element),
                                  ORM_DIALECT_SQLITE, NULL);
    assert_round_trips (sql, c_name, '"');
    g_clear_pointer (&sql, g_free);

    mysql_element = orm_column_element_new ("c`; DROP TABLE canary; --");
    sql = orm_expression_compile (ORM_EXPRESSION (mysql_element),
                                  ORM_DIALECT_MYSQL, NULL);
    assert_round_trips (sql, "c`; DROP TABLE canary; --", '`');
    g_clear_pointer (&sql, g_free);

    clause = orm_table_clause_new (t_name);
    sql = orm_expression_compile (ORM_EXPRESSION (clause),
                                  ORM_DIALECT_SQLITE, NULL);
    assert_round_trips (sql, t_name, '"');
    g_clear_pointer (&sql, g_free);

    engine = orm_engine_new ("sqlite:///:memory:", &error);
    g_assert_no_error (error);
    connection = orm_engine_connect (engine, &error);
    g_assert_no_error (error);
    g_assert_true (orm_connection_execute (
        connection, "CREATE TABLE canary (id INTEGER)", &error));
    g_assert_no_error (error);

    /* DDL: CREATE TABLE with a named composite key, then an index. */
    metadata = orm_metadata_new ();
    table = orm_table_new (t_name, metadata);
    int_type = orm_integer_new ();
    column = orm_column_new (c_name, ORM_SQL_TYPE (int_type));
    other = orm_column_new (o_name, ORM_SQL_TYPE (int_type));
    orm_table_add_column (table, column);
    orm_table_add_column (table, other);
    pk = orm_primary_key_new (k_name);
    orm_primary_key_add_column (pk, c_name);
    orm_primary_key_add_column (pk, o_name);
    orm_table_set_primary_key (table, pk);
    index = orm_index_new (i_name);
    orm_index_add_column (index, o_name);

    ddl = ORM_DDL_COMPILER (orm_dialect_get_ddl_compiler (
        orm_engine_get_dialect (engine)));
    sql = orm_ddl_compiler_compile_create_table (ddl, table, FALSE);
    g_assert_true (orm_connection_execute (connection, sql, &error));
    g_assert_no_error (error);
    g_clear_pointer (&sql, g_free);
    assert_canary_alive (connection);

    sql = orm_ddl_compiler_compile_create_index (ddl, index, table, FALSE);
    g_assert_true (orm_connection_execute (connection, sql, &error));
    g_assert_no_error (error);
    g_clear_pointer (&sql, g_free);
    assert_canary_alive (connection);

    /* INSERT, UPDATE, SELECT ... ORDER BY, DELETE. */
    insert = orm_insert_new (t_name);
    orm_insert_column (insert, c_name, orm_value_new_integer (1));
    orm_insert_column (insert, o_name, orm_value_new_integer (2));
    sql = orm_insert_compile (insert, ORM_DIALECT_SQLITE, &params);
    g_assert_true (orm_connection_execute_with_params (connection, sql,
                                                       params, &error));
    g_assert_no_error (error);
    g_list_free_full (g_steal_pointer (&params), (GDestroyNotify) orm_value_free);
    g_clear_pointer (&sql, g_free);

    update = orm_update_new (t_name);
    orm_update_set (update, o_name, orm_value_new_integer (7));
    sql = orm_update_compile (update, ORM_DIALECT_SQLITE, &params);
    g_assert_true (orm_connection_execute_with_params (connection, sql,
                                                       params, &error));
    g_assert_no_error (error);
    g_list_free_full (g_steal_pointer (&params), (GDestroyNotify) orm_value_free);
    g_clear_pointer (&sql, g_free);

    select = orm_select_new ();
    orm_select_from (select, t_name);
    orm_select_column (select, o_name);
    orm_select_order_by (select, c_name, ORM_ORDER_ASC);
    sql = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);
    result = orm_connection_query_with_params (connection, sql, params, &error);
    g_assert_no_error (error);
    g_list_free_full (g_steal_pointer (&params), (GDestroyNotify) orm_value_free);
    g_clear_pointer (&sql, g_free);
    value = orm_result_get_scalar (result);
    g_assert_nonnull (value);
    g_assert_cmpint (orm_value_get_integer (value), ==, 7);
    /* A result holds its statement; the DROPs below need it gone. */
    g_clear_object (&result);

    delete = orm_delete_new (t_name);
    sql = orm_delete_compile (delete, ORM_DIALECT_SQLITE, &params);
    g_assert_true (orm_connection_execute_with_params (connection, sql,
                                                       params, &error));
    g_assert_no_error (error);
    g_list_free_full (g_steal_pointer (&params), (GDestroyNotify) orm_value_free);
    g_clear_pointer (&sql, g_free);

    /* DROP INDEX and DROP TABLE. */
    sql = orm_ddl_compiler_compile_drop_index (ddl, index, table, FALSE);
    g_assert_true (orm_connection_execute (connection, sql, &error));
    g_assert_no_error (error);
    g_clear_pointer (&sql, g_free);
    sql = orm_ddl_compiler_compile_drop_table (ddl, table, FALSE, FALSE);
    g_assert_true (orm_connection_execute (connection, sql, &error));
    g_assert_no_error (error);
    g_clear_pointer (&sql, g_free);

    assert_canary_alive (connection);
}
#endif /* ORM_ENABLE_SQLITE */

gint
main (gint    argc,
      gchar **argv)
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/quoting/identifier/plain", test_quoting_identifier_plain);
    g_test_add_func ("/quoting/identifier/embedded-quote",
                     test_quoting_identifier_embedded_quote);
    g_test_add_func ("/quoting/identifier/only-quotes",
                     test_quoting_identifier_only_quotes);
    g_test_add_func ("/quoting/identifier/empty", test_quoting_identifier_empty);
#ifdef ORM_ENABLE_MYSQL
    g_test_add_func ("/quoting/identifier/mysql-backtick",
                     test_quoting_identifier_mysql_backtick);
#endif
    g_test_add_func ("/quoting/string/mysql-backslash",
                     test_quoting_string_mysql_backslash);
#ifdef ORM_ENABLE_MYSQL
    g_test_add_func ("/quoting/string/mysql-dialect-backslash",
                     test_quoting_string_mysql_dialect_backslash);
#endif
    g_test_add_func ("/quoting/string/embedded-quote",
                     test_quoting_string_embedded_quote);
    g_test_add_func ("/quoting/hostile-table-name-round-trip",
                     test_quoting_hostile_table_name_round_trip);
#ifdef ORM_ENABLE_SQLITE
    g_test_add_func ("/quoting/savepoint/hostile-name",
                     test_quoting_savepoint_hostile_name);
    g_test_add_func ("/quoting/builders/hostile-names",
                     test_quoting_builders_hostile_names);
#endif

    return g_test_run ();
}
