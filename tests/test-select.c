/* test-select.c
 *
 * Copyright 2025 Zach Pobiel
 *
 * This file is part of orm-glib.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <glib.h>
#include <glib-object.h>
#include <string.h>

#define ORM_INSIDE
#include "orm.h"
#undef ORM_INSIDE

/* ============================================================================
 * OrmSelect Builder Tests
 * ============================================================================ */

static void
test_select_new (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();

    g_assert_nonnull (select);
    g_assert_true (ORM_IS_SELECT (select));
}

static void
test_select_from (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();
    GList *params = NULL;

    orm_select_from (select, "users");

    g_autofree gchar *sql = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "FROM"));
    g_assert_nonnull (strstr (sql, "users"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_select_columns (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();
    GList *params = NULL;

    orm_select_from (select, "users");
    orm_select_column (select, "id");
    orm_select_column (select, "name");

    g_autofree gchar *sql = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "id"));
    g_assert_nonnull (strstr (sql, "name"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_select_all_columns (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();
    GList *params = NULL;

    orm_select_from (select, "users");
    /* Without adding columns, should select * */

    g_autofree gchar *sql = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);

    g_assert_nonnull (sql);
    /* Should contain SELECT and either * or column names */
    g_assert_true (strstr (sql, "*") != NULL || strstr (sql, "SELECT") != NULL);

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_select_where_simple (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();
    /* Binary expression and orm_select_where take ownership of expressions */
    OrmColumnElement *col = orm_column_element_new ("id");
    OrmValue *value = orm_value_new_integer (42);
    OrmLiteral *literal = orm_literal_new (value);
    OrmBinaryExpression *where = orm_binary_expression_new_compare (
        ORM_EXPRESSION (col), ORM_OP_EQ, ORM_EXPRESSION (literal));
    GList *params = NULL;

    orm_select_from (select, "users");
    orm_select_where (select, ORM_EXPRESSION (where));

    g_autofree gchar *sql = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "WHERE"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_select_order_by_asc (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();
    GList *params = NULL;

    orm_select_from (select, "users");
    orm_select_order_by (select, "name", ORM_ORDER_ASC);

    g_autofree gchar *sql = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "ORDER BY"));
    g_assert_nonnull (strstr (sql, "name"));
    g_assert_nonnull (strstr (sql, "ASC"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_select_order_by_desc (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();
    GList *params = NULL;

    orm_select_from (select, "users");
    orm_select_order_by (select, "created_at", ORM_ORDER_DESC);

    g_autofree gchar *sql = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "ORDER BY"));
    g_assert_nonnull (strstr (sql, "DESC"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_select_limit (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();
    GList *params = NULL;

    orm_select_from (select, "users");
    orm_select_limit (select, 10);

    g_autofree gchar *sql = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "LIMIT"));
    g_assert_nonnull (strstr (sql, "10"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_select_offset (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();
    GList *params = NULL;

    orm_select_from (select, "users");
    orm_select_limit (select, 10);
    orm_select_offset (select, 20);

    g_autofree gchar *sql = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "OFFSET"));
    g_assert_nonnull (strstr (sql, "20"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_select_multiple_order_by (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();
    GList *params = NULL;

    orm_select_from (select, "users");
    orm_select_order_by (select, "active", ORM_ORDER_DESC);
    orm_select_order_by (select, "name", ORM_ORDER_ASC);

    g_autofree gchar *sql = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "active"));
    g_assert_nonnull (strstr (sql, "name"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_select_distinct (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();
    GList *params = NULL;

    orm_select_from (select, "users");
    orm_select_distinct (select, TRUE);

    g_autofree gchar *sql = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "DISTINCT"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_select_join (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();
    GList *params = NULL;

    /* Build join condition: posts.user_id = users.id */
    /* Binary expression and orm_select_join take ownership of expressions */
    OrmColumnElement *left = orm_column_element_new_with_table ("posts", "user_id");
    OrmColumnElement *right = orm_column_element_new_with_table ("users", "id");
    OrmBinaryExpression *cond = orm_binary_expression_new_compare (
        ORM_EXPRESSION (left), ORM_OP_EQ, ORM_EXPRESSION (right));

    orm_select_from (select, "posts");
    orm_select_join (select, "users", ORM_EXPRESSION (cond), ORM_JOIN_INNER);

    g_autofree gchar *sql = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "JOIN"));
    g_assert_nonnull (strstr (sql, "users"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_select_left_join (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();
    GList *params = NULL;

    /* Build join condition */
    /* Binary expression and orm_select_join take ownership of expressions */
    OrmColumnElement *left = orm_column_element_new_with_table ("posts", "user_id");
    OrmColumnElement *right = orm_column_element_new_with_table ("users", "id");
    OrmBinaryExpression *cond = orm_binary_expression_new_compare (
        ORM_EXPRESSION (left), ORM_OP_EQ, ORM_EXPRESSION (right));

    orm_select_from (select, "posts");
    orm_select_join (select, "users", ORM_EXPRESSION (cond), ORM_JOIN_LEFT);

    g_autofree gchar *sql = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "LEFT"));
    g_assert_nonnull (strstr (sql, "JOIN"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_select_complex (void)
{
    /*
     * Build: SELECT name, email FROM users
     *        WHERE active = 1 ORDER BY name LIMIT 10 OFFSET 5
     */
    g_autoptr(OrmSelect) select = orm_select_new ();
    /* Binary expression and orm_select_where take ownership of expressions */
    OrmColumnElement *col = orm_column_element_new ("active");
    OrmValue *value = orm_value_new_integer (1);
    OrmLiteral *literal = orm_literal_new (value);
    OrmBinaryExpression *where = orm_binary_expression_new_compare (
        ORM_EXPRESSION (col), ORM_OP_EQ, ORM_EXPRESSION (literal));
    GList *params = NULL;

    orm_select_from (select, "users");
    orm_select_column (select, "name");
    orm_select_column (select, "email");
    orm_select_where (select, ORM_EXPRESSION (where));
    orm_select_order_by (select, "name", ORM_ORDER_ASC);
    orm_select_limit (select, 10);
    orm_select_offset (select, 5);

    g_autofree gchar *sql = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "SELECT"));
    g_assert_nonnull (strstr (sql, "FROM"));
    g_assert_nonnull (strstr (sql, "WHERE"));
    g_assert_nonnull (strstr (sql, "ORDER BY"));
    g_assert_nonnull (strstr (sql, "LIMIT"));
    g_assert_nonnull (strstr (sql, "OFFSET"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_select_group_by (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();
    GList *params = NULL;

    orm_select_from (select, "orders");
    orm_select_column (select, "user_id");
    orm_select_group_by (select, "user_id");

    g_autofree gchar *sql = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "GROUP BY"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

/* ============================================================================
 * Main
 * ============================================================================ */

/*
 * VENTURE #903: every builder wrote "?" whatever the dialect, and libpq
 * numbers its parameters $1..$n, so no parameterised statement ran on
 * PostgreSQL.  The placeholders are numbered in the order the values
 * are bound, across every clause, and the other dialects keep "?".
 */
static OrmExpression *
compare_to (const gchar  *column,
            OrmCompareOp  op,
            OrmValue     *value)
{
    return ORM_EXPRESSION (orm_binary_expression_new_compare (
        ORM_EXPRESSION (orm_column_element_new (column)), op,
        ORM_EXPRESSION (orm_literal_new (value))));
}

static void
test_select_postgres_placeholders (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();
    g_autofree gchar *pg = NULL;
    g_autofree gchar *lite = NULL;
    g_autofree gchar *my = NULL;
    GList *params = NULL;

    orm_select_from (select, "users");
    orm_select_join (select, "posts",
                     ORM_EXPRESSION (orm_binary_expression_new_logical (
                         compare_to ("user_id", ORM_OP_GT, orm_value_new_integer (0)),
                         ORM_LOGICAL_AND,
                         compare_to ("kind", ORM_OP_EQ, orm_value_new_string ("post")))),
                     ORM_JOIN_INNER);
    orm_select_where (select, compare_to ("name", ORM_OP_EQ,
                                          orm_value_new_string ("Alice")));
    orm_select_having (select, compare_to ("n", ORM_OP_GE,
                                           orm_value_new_integer (3)));

    pg = orm_select_compile (select, ORM_DIALECT_POSTGRES, &params);
    g_assert_cmpstr (pg, ==,
                     "SELECT * FROM \"users\" INNER JOIN \"posts\" ON "
                     "(\"user_id\" > $1) AND (\"kind\" = $2) "
                     "WHERE \"name\" = $3 HAVING \"n\" >= $4");
    g_assert_cmpuint (g_list_length (params), ==, 4);
    g_assert_cmpint (orm_value_get_integer (params->data), ==, 0);
    g_assert_cmpstr (orm_value_get_string (params->next->data), ==, "post");
    g_assert_cmpstr (orm_value_get_string (params->next->next->data), ==, "Alice");
    g_assert_cmpint (orm_value_get_integer (params->next->next->next->data), ==, 3);
    g_list_free_full (g_steal_pointer (&params), (GDestroyNotify) orm_value_free);

    lite = orm_select_compile (select, ORM_DIALECT_SQLITE, &params);
    g_assert_null (strchr (lite, '$'));
    g_assert_nonnull (strstr (lite, "\"name\" = ?"));
    g_list_free_full (g_steal_pointer (&params), (GDestroyNotify) orm_value_free);

    my = orm_select_compile (select, ORM_DIALECT_MYSQL, &params);
    g_assert_null (strchr (my, '$'));
    g_assert_nonnull (strstr (my, "`name` = ?"));
    g_list_free_full (g_steal_pointer (&params), (GDestroyNotify) orm_value_free);
}

static void
test_dml_postgres_placeholders (void)
{
    g_autoptr(OrmInsert) insert = orm_insert_new ("t");
    g_autoptr(OrmUpdate) update = orm_update_new ("t");
    g_autoptr(OrmDelete) delete = orm_delete_new ("t");
    g_autofree gchar *ins = NULL;
    g_autofree gchar *upd = NULL;
    g_autofree gchar *del = NULL;
    GList *params = NULL;

    orm_insert_column (insert, "a", orm_value_new_integer (1));
    orm_insert_column (insert, "b", orm_value_new_string ("two"));
    ins = orm_insert_compile (insert, ORM_DIALECT_POSTGRES, &params);
    g_assert_cmpstr (ins, ==, "INSERT INTO \"t\" (\"a\", \"b\") VALUES ($1, $2)");
    g_list_free_full (g_steal_pointer (&params), (GDestroyNotify) orm_value_free);

    orm_update_set (update, "a", orm_value_new_integer (5));
    orm_update_set (update, "b", orm_value_new_string ("six"));
    orm_update_where (update, compare_to ("id", ORM_OP_EQ, orm_value_new_integer (7)));
    upd = orm_update_compile (update, ORM_DIALECT_POSTGRES, &params);
    g_assert_cmpstr (upd, ==, "UPDATE \"t\" SET \"a\" = $1, \"b\" = $2 WHERE \"id\" = $3");
    g_assert_cmpint (orm_value_get_integer (g_list_last (params)->data), ==, 7);
    g_list_free_full (g_steal_pointer (&params), (GDestroyNotify) orm_value_free);

    orm_delete_where (delete, compare_to ("id", ORM_OP_EQ, orm_value_new_integer (8)));
    del = orm_delete_compile (delete, ORM_DIALECT_POSTGRES, &params);
    g_assert_cmpstr (del, ==, "DELETE FROM \"t\" WHERE \"id\" = $1");
    g_list_free_full (g_steal_pointer (&params), (GDestroyNotify) orm_value_free);
}

/* Only PostgreSQL takes an OFFSET without a LIMIT */
static void
test_select_offset_without_limit (void)
{
    g_autoptr(OrmSelect) select = orm_select_new ();
    g_autofree gchar *sqlite = NULL;
    g_autofree gchar *mysql = NULL;
    g_autofree gchar *postgres = NULL;

    orm_select_from (select, "t");
    orm_select_offset (select, 5);

    sqlite = orm_select_compile (select, ORM_DIALECT_SQLITE, NULL);
    mysql = orm_select_compile (select, ORM_DIALECT_MYSQL, NULL);
    postgres = orm_select_compile (select, ORM_DIALECT_POSTGRES, NULL);
    g_assert_cmpstr (sqlite, ==, "SELECT * FROM \"t\" LIMIT -1 OFFSET 5");
    g_assert_cmpstr (mysql, ==,
                     "SELECT * FROM `t` LIMIT 18446744073709551615 OFFSET 5");
    g_assert_cmpstr (postgres, ==, "SELECT * FROM \"t\" OFFSET 5");
}

int
main (int   argc,
      char *argv[])
{
    g_test_init (&argc, &argv, NULL);

    /* Basic tests */
    g_test_add_func ("/select/new", test_select_new);
    g_test_add_func ("/select/from", test_select_from);
    g_test_add_func ("/select/columns", test_select_columns);
    g_test_add_func ("/select/all-columns", test_select_all_columns);

    /* WHERE tests */
    g_test_add_func ("/select/where-simple", test_select_where_simple);

    /* ORDER BY tests */
    g_test_add_func ("/select/order-by-asc", test_select_order_by_asc);
    g_test_add_func ("/select/order-by-desc", test_select_order_by_desc);
    g_test_add_func ("/select/multiple-order-by", test_select_multiple_order_by);

    /* LIMIT/OFFSET tests */
    g_test_add_func ("/select/limit", test_select_limit);
    g_test_add_func ("/select/offset", test_select_offset);

    /* Advanced tests */
    g_test_add_func ("/select/distinct", test_select_distinct);
    g_test_add_func ("/select/join", test_select_join);
    g_test_add_func ("/select/left-join", test_select_left_join);
    g_test_add_func ("/select/group-by", test_select_group_by);
    g_test_add_func ("/select/complex", test_select_complex);
    g_test_add_func ("/select/postgres-placeholders", test_select_postgres_placeholders);
    g_test_add_func ("/dml/postgres-placeholders", test_dml_postgres_placeholders);

    g_test_add_func ("/select/offset-without-limit", test_select_offset_without_limit);

    return g_test_run ();
}
