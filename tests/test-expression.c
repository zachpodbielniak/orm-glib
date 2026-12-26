/* test-expression.c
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
 * OrmExpression Tests
 * ============================================================================ */

static void
test_expression_is_abstract (void)
{
    /* OrmExpression is abstract, we test its subclasses */
    g_assert_true (g_type_is_a (ORM_TYPE_LITERAL, ORM_TYPE_EXPRESSION));
    g_assert_true (g_type_is_a (ORM_TYPE_COLUMN_ELEMENT, ORM_TYPE_EXPRESSION));
    g_assert_true (g_type_is_a (ORM_TYPE_BINARY_EXPRESSION, ORM_TYPE_EXPRESSION));
}

/* ============================================================================
 * OrmLiteral Tests
 * ============================================================================ */

static void
test_literal_integer (void)
{
    OrmValue *value = orm_value_new_integer (42);
    g_autoptr(OrmLiteral) literal = orm_literal_new (value);  /* takes ownership */

    g_assert_nonnull (literal);
    g_assert_true (ORM_IS_LITERAL (literal));
    g_assert_true (ORM_IS_EXPRESSION (literal));

    OrmValue *result = orm_literal_get_value (literal);
    g_assert_cmpint (orm_value_get_integer (result), ==, 42);
}

static void
test_literal_string (void)
{
    OrmValue *value = orm_value_new_string ("hello");
    g_autoptr(OrmLiteral) literal = orm_literal_new (value);  /* takes ownership */

    OrmValue *result = orm_literal_get_value (literal);
    g_assert_cmpstr (orm_value_get_string (result), ==, "hello");
}

static void
test_literal_null (void)
{
    OrmValue *value = orm_value_new_null ();
    g_autoptr(OrmLiteral) literal = orm_literal_new (value);  /* takes ownership */

    OrmValue *result = orm_literal_get_value (literal);
    g_assert_true (orm_value_is_null (result));
}

static void
test_literal_compile (void)
{
    OrmValue *value = orm_value_new_integer (42);
    g_autoptr(OrmLiteral) literal = orm_literal_new (value);  /* takes ownership */
    GList *params = NULL;

    g_autofree gchar *sql = orm_expression_compile (ORM_EXPRESSION (literal),
                                                     ORM_DIALECT_SQLITE,
                                                     &params);

    g_assert_nonnull (sql);
    /* Literal should compile to a placeholder or the value itself */
    g_assert_true (g_strcmp0 (sql, "?") == 0 || g_strcmp0 (sql, "42") == 0);

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

/* An inline float keeps every digit; "%g" kept six (VENTURE #1001) */
static void
test_literal_float_inline (void)
{
    static const gdouble numbers[] = { 1234567.89, 0.1, 1.0 / 3.0, -2.5e-300, 1e22 };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (numbers); i++)
    {
        g_autoptr(OrmLiteral) literal = NULL;
        g_autofree gchar *sql = NULL;

        literal = orm_literal_new (orm_value_new_float (numbers[i]));
        sql = orm_expression_compile (ORM_EXPRESSION (literal),
                                      ORM_DIALECT_SQLITE, NULL);
        g_assert_true (g_ascii_strtod (sql, NULL) == numbers[i]);
        if (i == 0)
            g_assert_cmpstr (sql, ==, "1234567.89");
    }
}

/* ============================================================================
 * OrmColumnElement Tests
 * ============================================================================ */

static void
test_column_element_new (void)
{
    g_autoptr(OrmColumnElement) col = orm_column_element_new_with_table ("users", "id");

    g_assert_nonnull (col);
    g_assert_true (ORM_IS_COLUMN_ELEMENT (col));
    g_assert_true (ORM_IS_EXPRESSION (col));
}

static void
test_column_element_table_and_name (void)
{
    g_autoptr(OrmColumnElement) col = orm_column_element_new_with_table ("users", "id");

    g_assert_cmpstr (orm_column_element_get_table (col), ==, "users");
    g_assert_cmpstr (orm_column_element_get_name (col), ==, "id");
}

static void
test_column_element_without_table (void)
{
    g_autoptr(OrmColumnElement) col = orm_column_element_new ("id");

    g_assert_null (orm_column_element_get_table (col));
    g_assert_cmpstr (orm_column_element_get_name (col), ==, "id");
}

static void
test_column_element_compile (void)
{
    g_autoptr(OrmColumnElement) col = orm_column_element_new_with_table ("users", "id");
    GList *params = NULL;

    g_autofree gchar *sql = orm_expression_compile (ORM_EXPRESSION (col),
                                                     ORM_DIALECT_SQLITE,
                                                     &params);

    g_assert_nonnull (sql);
    /* Should compile to "users"."id" or similar */
    g_assert_nonnull (strstr (sql, "id"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_column_element_compile_no_table (void)
{
    g_autoptr(OrmColumnElement) col = orm_column_element_new ("name");
    GList *params = NULL;

    g_autofree gchar *sql = orm_expression_compile (ORM_EXPRESSION (col),
                                                     ORM_DIALECT_SQLITE,
                                                     &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "name"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

/* ============================================================================
 * OrmBinaryExpression Tests
 * ============================================================================ */

static void
test_binary_expression_eq (void)
{
    /* Binary expression takes ownership of left and right expressions */
    OrmColumnElement *col = orm_column_element_new ("id");
    OrmValue *value = orm_value_new_integer (42);
    OrmLiteral *literal = orm_literal_new (value);

    g_autoptr(OrmBinaryExpression) expr = orm_binary_expression_new_compare (
        ORM_EXPRESSION (col),
        ORM_OP_EQ,
        ORM_EXPRESSION (literal));

    g_assert_nonnull (expr);
    g_assert_true (ORM_IS_BINARY_EXPRESSION (expr));
    g_assert_true (ORM_IS_EXPRESSION (expr));
}

static void
test_binary_expression_compile_eq (void)
{
    /* Binary expression takes ownership of left and right expressions */
    OrmColumnElement *col = orm_column_element_new ("id");
    OrmValue *value = orm_value_new_integer (42);
    OrmLiteral *literal = orm_literal_new (value);
    GList *params = NULL;

    g_autoptr(OrmBinaryExpression) expr = orm_binary_expression_new_compare (
        ORM_EXPRESSION (col),
        ORM_OP_EQ,
        ORM_EXPRESSION (literal));

    g_autofree gchar *sql = orm_expression_compile (ORM_EXPRESSION (expr),
                                                     ORM_DIALECT_SQLITE,
                                                     &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "="));
    g_assert_nonnull (strstr (sql, "id"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_binary_expression_compile_lt (void)
{
    /* Binary expression takes ownership of left and right expressions */
    OrmColumnElement *col = orm_column_element_new ("age");
    OrmValue *value = orm_value_new_integer (18);
    OrmLiteral *literal = orm_literal_new (value);
    GList *params = NULL;

    g_autoptr(OrmBinaryExpression) expr = orm_binary_expression_new_compare (
        ORM_EXPRESSION (col),
        ORM_OP_LT,
        ORM_EXPRESSION (literal));

    g_autofree gchar *sql = orm_expression_compile (ORM_EXPRESSION (expr),
                                                     ORM_DIALECT_SQLITE,
                                                     &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "<"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_binary_expression_compile_like (void)
{
    /* Binary expression takes ownership of left and right expressions */
    OrmColumnElement *col = orm_column_element_new ("name");
    OrmValue *value = orm_value_new_string ("%alice%");
    OrmLiteral *literal = orm_literal_new (value);
    GList *params = NULL;

    g_autoptr(OrmBinaryExpression) expr = orm_binary_expression_new_compare (
        ORM_EXPRESSION (col),
        ORM_OP_LIKE,
        ORM_EXPRESSION (literal));

    g_autofree gchar *sql = orm_expression_compile (ORM_EXPRESSION (expr),
                                                     ORM_DIALECT_SQLITE,
                                                     &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "LIKE"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_binary_expression_is_null (void)
{
    /* Binary expression takes ownership of left expression */
    OrmColumnElement *col = orm_column_element_new ("deleted_at");
    GList *params = NULL;

    g_autoptr(OrmBinaryExpression) expr = orm_binary_expression_new_compare (
        ORM_EXPRESSION (col),
        ORM_OP_IS_NULL,
        NULL);

    g_autofree gchar *sql = orm_expression_compile (ORM_EXPRESSION (expr),
                                                     ORM_DIALECT_SQLITE,
                                                     &params);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "IS NULL"));

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

static void
test_binary_expression_get_compare_op (void)
{
    /* Binary expression takes ownership of left and right expressions */
    OrmColumnElement *col = orm_column_element_new ("id");
    OrmValue *value = orm_value_new_integer (42);
    OrmLiteral *literal = orm_literal_new (value);

    g_autoptr(OrmBinaryExpression) expr = orm_binary_expression_new_compare (
        ORM_EXPRESSION (col),
        ORM_OP_GE,
        ORM_EXPRESSION (literal));

    g_assert_true (orm_binary_expression_is_comparison (expr));
    g_assert_cmpint (orm_binary_expression_get_compare_op (expr), ==, ORM_OP_GE);
}

/* ============================================================================
 * Expression Combination Tests
 * ============================================================================ */

static void
test_expression_and (void)
{
    /* Binary expressions take ownership of all their sub-expressions */
    OrmColumnElement *col1 = orm_column_element_new ("active");
    OrmValue *value1 = orm_value_new_boolean (TRUE);
    OrmLiteral *literal1 = orm_literal_new (value1);

    OrmColumnElement *col2 = orm_column_element_new ("age");
    OrmValue *value2 = orm_value_new_integer (18);
    OrmLiteral *literal2 = orm_literal_new (value2);

    OrmBinaryExpression *expr1 = orm_binary_expression_new_compare (
        ORM_EXPRESSION (col1), ORM_OP_EQ, ORM_EXPRESSION (literal1));
    OrmBinaryExpression *expr2 = orm_binary_expression_new_compare (
        ORM_EXPRESSION (col2), ORM_OP_GE, ORM_EXPRESSION (literal2));

    /* Combine with AND - takes ownership of expr1 and expr2 */
    g_autoptr(OrmBinaryExpression) combined = orm_binary_expression_new_logical (
        ORM_EXPRESSION (expr1), ORM_LOGICAL_AND, ORM_EXPRESSION (expr2));

    g_assert_nonnull (combined);
    g_assert_true (orm_binary_expression_is_logical (combined));
    g_assert_cmpint (orm_binary_expression_get_logical_op (combined), ==, ORM_LOGICAL_AND);
}

static void
test_expression_or (void)
{
    /* Binary expressions take ownership of all their sub-expressions */
    OrmColumnElement *col1 = orm_column_element_new ("status");
    OrmValue *value1 = orm_value_new_string ("active");
    OrmLiteral *literal1 = orm_literal_new (value1);

    OrmColumnElement *col2 = orm_column_element_new ("status");
    OrmValue *value2 = orm_value_new_string ("pending");
    OrmLiteral *literal2 = orm_literal_new (value2);

    OrmBinaryExpression *expr1 = orm_binary_expression_new_compare (
        ORM_EXPRESSION (col1), ORM_OP_EQ, ORM_EXPRESSION (literal1));
    OrmBinaryExpression *expr2 = orm_binary_expression_new_compare (
        ORM_EXPRESSION (col2), ORM_OP_EQ, ORM_EXPRESSION (literal2));

    /* Combine with OR - takes ownership of expr1 and expr2 */
    g_autoptr(OrmBinaryExpression) combined = orm_binary_expression_new_logical (
        ORM_EXPRESSION (expr1), ORM_LOGICAL_OR, ORM_EXPRESSION (expr2));

    g_assert_nonnull (combined);
    g_assert_true (orm_binary_expression_is_logical (combined));
    g_assert_cmpint (orm_binary_expression_get_logical_op (combined), ==, ORM_LOGICAL_OR);
}

static void
test_expression_not (void)
{
    /* Binary expressions take ownership of all their sub-expressions */
    OrmColumnElement *col = orm_column_element_new ("deleted");
    OrmValue *value = orm_value_new_boolean (TRUE);
    OrmLiteral *literal = orm_literal_new (value);

    OrmBinaryExpression *expr = orm_binary_expression_new_compare (
        ORM_EXPRESSION (col), ORM_OP_EQ, ORM_EXPRESSION (literal));

    /* Negate the expression - takes ownership of expr */
    g_autoptr(OrmBinaryExpression) negated = orm_binary_expression_new_not (
        ORM_EXPRESSION (expr));

    g_assert_nonnull (negated);
}

/* The NOT took over the caller's reference to the expression */
static void
test_expression_negate_keeps_operand (void)
{
    OrmExpression *column = ORM_EXPRESSION (orm_column_element_new ("active"));
    OrmExpression *literal = ORM_EXPRESSION (orm_literal_new_boolean (TRUE));
    OrmExpression *not_column = orm_expression_negate (column);
    OrmExpression *not_literal = orm_expression_negate (literal);
    g_autofree gchar *sql = NULL;
    g_autofree gchar *again = NULL;

    sql = orm_expression_compile (not_column, ORM_DIALECT_SQLITE, NULL);
    g_assert_cmpstr (sql, ==, "NOT (\"active\")");
    g_object_unref (not_column);
    g_object_unref (not_literal);

    again = orm_expression_compile (column, ORM_DIALECT_SQLITE, NULL);
    g_assert_cmpstr (again, ==, "\"active\"");
    g_assert_cmpuint (G_OBJECT (column)->ref_count, ==, 1);
    g_assert_cmpuint (G_OBJECT (literal)->ref_count, ==, 1);
    g_object_unref (column);
    g_object_unref (literal);
}

/* IN threw its values away and compiled to "IN (null)" */
static void
test_expression_in (void)
{
    g_autoptr(OrmColumnElement) column = orm_column_element_new ("id");
    g_autoptr(OrmExpression) in = NULL;
    g_autoptr(OrmExpression) not_in = NULL;
    g_autoptr(OrmExpression) none = NULL;
    g_autoptr(OrmExpression) not_none = NULL;
    g_autofree gchar *bound = NULL;
    g_autofree gchar *inline_sql = NULL;
    g_autofree gchar *none_sql = NULL;
    g_autofree gchar *not_none_sql = NULL;
    GList *values = NULL;
    GList *params = NULL;

    values = g_list_append (values, orm_literal_new_integer (3));
    values = g_list_append (values, orm_literal_new_string ("x"));
    in = orm_column_element_in (column, values);
    g_list_free_full (values, g_object_unref);
    not_in = orm_expression_negate (in);

    /* Each value is bound, numbered in the order of the text */
    bound = orm_expression_compile (in, ORM_DIALECT_POSTGRES, &params);
    g_assert_cmpstr (bound, ==, "\"id\" IN ($1, $2)");
    g_assert_cmpuint (g_list_length (params), ==, 2);
    g_assert_cmpint (orm_value_get_integer (params->data), ==, 3);
    g_assert_cmpstr (orm_value_get_string (params->next->data), ==, "x");
    g_list_free_full (params, (GDestroyNotify) orm_value_free);

    inline_sql = orm_expression_compile (not_in, ORM_DIALECT_SQLITE, NULL);
    g_assert_cmpstr (inline_sql, ==, "\"id\" NOT IN (3, 'x')");

    /* SQL has no empty list, but what one means is plain */
    none = orm_column_element_in (column, NULL);
    not_none = orm_expression_negate (none);
    none_sql = orm_expression_compile (none, ORM_DIALECT_MYSQL, NULL);
    not_none_sql = orm_expression_compile (not_none, ORM_DIALECT_MYSQL, NULL);
    g_assert_cmpstr (none_sql, ==, "1 = 0");
    g_assert_cmpstr (not_none_sql, ==, "1 = 1");
}

/* "= NULL" is true of no row */
static void
test_expression_null_comparison (void)
{
    g_autoptr(OrmColumnElement) column = orm_column_element_new ("parent");
    g_autoptr(OrmExpression) eq = NULL;
    g_autoptr(OrmExpression) ne = NULL;
    g_autofree gchar *eq_sql = NULL;
    g_autofree gchar *ne_sql = NULL;
    GList *params = NULL;

    eq = orm_column_element_eq (column, ORM_EXPRESSION (orm_literal_new_null ()));
    ne = orm_column_element_ne (column, ORM_EXPRESSION (orm_literal_new_null ()));
    eq_sql = orm_expression_compile (eq, ORM_DIALECT_SQLITE, &params);
    ne_sql = orm_expression_compile (ne, ORM_DIALECT_SQLITE, &params);
    g_assert_cmpstr (eq_sql, ==, "\"parent\" IS NULL");
    g_assert_cmpstr (ne_sql, ==, "\"parent\" IS NOT NULL");
    g_assert_null (params);
}

/* A literal written into the text is one its database reads */
static void
test_literal_datetime_dialects (void)
{
    g_autoptr(GTimeZone) zone = g_time_zone_new_offset (2 * 60 * 60);
    g_autoptr(GDateTime) datetime = g_date_time_new (zone, 2026, 1, 1, 1, 30, 5.0);
    g_autoptr(OrmLiteral) literal = orm_literal_new_datetime (datetime);
    g_autofree gchar *sqlite = NULL;
    g_autofree gchar *mysql = NULL;
    g_autofree gchar *postgres = NULL;

    sqlite = orm_expression_compile (ORM_EXPRESSION (literal), ORM_DIALECT_SQLITE, NULL);
    mysql = orm_expression_compile (ORM_EXPRESSION (literal), ORM_DIALECT_MYSQL, NULL);
    postgres = orm_expression_compile (ORM_EXPRESSION (literal), ORM_DIALECT_POSTGRES, NULL);
    g_assert_cmpstr (sqlite, ==, "'2026-01-01T01:30:05+02'");
    g_assert_cmpstr (mysql, ==, "'2025-12-31 23:30:05.000000'");
    g_assert_cmpstr (postgres, ==, "'2025-12-31T23:30:05Z'");
}

/* ============================================================================
 * Main
 * ============================================================================ */

int
main (int   argc,
      char *argv[])
{
    g_test_init (&argc, &argv, NULL);

    /* Expression base tests */
    g_test_add_func ("/expression/is-abstract", test_expression_is_abstract);

    /* Literal tests */
    g_test_add_func ("/expression/literal/integer", test_literal_integer);
    g_test_add_func ("/expression/literal/string", test_literal_string);
    g_test_add_func ("/expression/literal/null", test_literal_null);
    g_test_add_func ("/expression/literal/compile", test_literal_compile);
    g_test_add_func ("/expression/literal/float-inline", test_literal_float_inline);

    /* Column element tests */
    g_test_add_func ("/expression/column/new", test_column_element_new);
    g_test_add_func ("/expression/column/table-and-name", test_column_element_table_and_name);
    g_test_add_func ("/expression/column/without-table", test_column_element_without_table);
    g_test_add_func ("/expression/column/compile", test_column_element_compile);
    g_test_add_func ("/expression/column/compile-no-table", test_column_element_compile_no_table);

    /* Binary expression tests */
    g_test_add_func ("/expression/binary/eq", test_binary_expression_eq);
    g_test_add_func ("/expression/binary/compile-eq", test_binary_expression_compile_eq);
    g_test_add_func ("/expression/binary/compile-lt", test_binary_expression_compile_lt);
    g_test_add_func ("/expression/binary/compile-like", test_binary_expression_compile_like);
    g_test_add_func ("/expression/binary/is-null", test_binary_expression_is_null);
    g_test_add_func ("/expression/binary/get-compare-op", test_binary_expression_get_compare_op);

    /* Combination tests */
    g_test_add_func ("/expression/combination/and", test_expression_and);
    g_test_add_func ("/expression/combination/or", test_expression_or);
    g_test_add_func ("/expression/combination/not", test_expression_not);

    g_test_add_func ("/expression/negate-keeps-operand",
                     test_expression_negate_keeps_operand);
    g_test_add_func ("/expression/in", test_expression_in);
    g_test_add_func ("/expression/null-comparison", test_expression_null_comparison);
    g_test_add_func ("/expression/literal/datetime-dialects",
                     test_literal_datetime_dialects);

    return g_test_run ();
}
