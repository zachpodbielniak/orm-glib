/* test-query.c
 *
 * Copyright 2025 Zach Pobiel
 *
 * This file is part of orm-glib.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <glib.h>
#include <glib-object.h>

#define ORM_INSIDE
#include "orm.h"
#undef ORM_INSIDE

#include "test-fixtures.h"
#include "test-model.h"

/* Helper to set up users for query tests */
static void
setup_users_for_query (TestDbFixture *fixture)
{
    test_create_users_table (fixture->connection, NULL);
    test_insert_sample_users (fixture->connection, NULL);

    g_autoptr(OrmMapper) mapper = orm_mapper_new_from_serializable (TEST_TYPE_USER);
    orm_session_register_mapper (fixture->session, mapper);
}

/* ============================================================================
 * OrmQuery Basic Tests
 * ============================================================================ */

static void
test_query_new (TestDbFixture *fixture,
                gconstpointer  user_data)
{
    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);

    g_assert_nonnull (query);
    g_assert_true (ORM_IS_QUERY (query));
}

static void
test_query_get_sql (TestDbFixture *fixture,
                    gconstpointer  user_data)
{
    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);
    g_autofree gchar *sql = orm_query_get_sql (query);

    g_assert_nonnull (sql);
    g_assert_nonnull (strstr (sql, "SELECT"));
    g_assert_nonnull (strstr (sql, "FROM"));
}

/*
 * VENTURE #903: OrmQuery wrote "?" for every dialect, which libpq
 * rejects.  Its values are numbered $1..$n on PostgreSQL in the order
 * they are bound.
 */
static void
test_query_compile_postgres (TestDbFixture *fixture,
                             gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmQuery) query = NULL;
    g_autoptr(OrmValue) name = orm_value_new_string ("Alice");
    g_autoptr(OrmValue) active = orm_value_new_boolean (TRUE);
    g_autofree gchar *sql = NULL;
    GList *params = NULL;

    (void) user_data;

    setup_users_for_query (fixture);

    query = orm_session_query (fixture->session, TEST_TYPE_USER);
    orm_query_filter_by (query, "name", name);
    orm_query_filter (query, "email", ORM_OP_IS_NOT_NULL, NULL);
    orm_query_filter_by (query, "active", active);

    sql = orm_query_compile (query, ORM_DIALECT_POSTGRES, &params, &error);
    g_assert_no_error (error);
    g_assert_cmpstr (sql, ==,
                     "SELECT * FROM \"test_user\" WHERE \"name\" = $1 AND "
                     "\"email\" IS NOT NULL AND \"active\" = $2");
    g_assert_cmpuint (g_list_length (params), ==, 2);
    g_assert_cmpstr (orm_value_get_string (params->data), ==, "Alice");
    g_list_free_full (g_steal_pointer (&params), (GDestroyNotify) orm_value_free);
    g_clear_pointer (&sql, g_free);

    /* The session's own dialect (SQLite here) keeps "?" */
    sql = orm_query_get_sql (query);
    g_assert_nonnull (strstr (sql, "\"name\" = ? AND"));
    g_assert_null (strchr (sql, '$'));
}

/*
 * VENTURE #911 item 1: OrmQuery wrote every name as "%s" -- not
 * escaped, and a string literal on MySQL.  Names are quoted for the
 * dialect with the quote character doubled inside them.
 */
static void
test_query_compile_quoting (TestDbFixture *fixture,
                            gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmQuery) query = NULL;
    g_autoptr(OrmValue) name = orm_value_new_string ("Alice");
    g_autofree gchar *mysql = NULL;
    g_autofree gchar *hostile = NULL;
    GList *params = NULL;

    (void) user_data;

    setup_users_for_query (fixture);

    query = orm_session_query (fixture->session, TEST_TYPE_USER);
    orm_query_filter_by (query, "name", name);
    orm_query_order_by (query, "id", ORM_SORT_DESC);

    mysql = orm_query_compile (query, ORM_DIALECT_MYSQL, &params, &error);
    g_assert_no_error (error);
    g_assert_cmpstr (mysql, ==,
                     "SELECT * FROM `test_user` WHERE `name` = ? ORDER BY `id` DESC");
    g_list_free_full (g_steal_pointer (&params), (GDestroyNotify) orm_value_free);

    /* A name that is not a mapped property is used as written: quoted */
    orm_query_filter (query, "x\" OR 1=1 --", ORM_OP_EQ, name);
    hostile = orm_query_compile (query, ORM_DIALECT_SQLITE, &params, &error);
    g_assert_no_error (error);
    g_assert_nonnull (strstr (hostile, "AND \"x\"\" OR 1=1 --\" = ?"));
    g_list_free_full (g_steal_pointer (&params), (GDestroyNotify) orm_value_free);
}

/*
 * The same, run: a filter name that closes its own quoting used to
 * rewrite the WHERE clause (this one counted all three rows).  Quoted,
 * it is one odd name: a column that does not exist, which SQLite
 * either refuses or (its double-quoted-string compatibility) compares
 * as text -- matching nothing either way.
 */
static void
test_query_hostile_name_runs_as_name (TestDbFixture *fixture,
                                      gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmQuery) query = NULL;
    g_autoptr(OrmValue) nobody = orm_value_new_string ("nobody");

    (void) user_data;

    setup_users_for_query (fixture);

    query = orm_session_query (fixture->session, TEST_TYPE_USER);
    orm_query_filter (query, "name\" IS NOT NULL OR \"name", ORM_OP_EQ, nobody);

    g_assert_cmpint (orm_query_count (query, &error), <=, 0);
}

/*
 * VENTURE #911 item 2: IN rendered "col" IN ?, a syntax error on every
 * backend, and orm_query_delete() returned 0 whatever it deleted.
 */
static void
test_query_operators (TestDbFixture *fixture,
                      gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmQuery) in_query = NULL;
    g_autoptr(OrmQuery) ilike = NULL;
    g_autoptr(OrmValue) value = orm_value_new_string ("Alice");
    g_autoptr(OrmValue) pattern = orm_value_new_string ("ALI%");
    g_autofree gchar *pg = NULL;
    GList *found;

    (void) user_data;

    setup_users_for_query (fixture);

    /* One value cannot be a list: refused, not sent */
    in_query = orm_session_query (fixture->session, TEST_TYPE_USER);
    orm_query_filter (in_query, "name", ORM_OP_IN, value);
    found = orm_query_all (in_query, &error);
    g_assert_null (found);
    g_assert_error (error, ORM_ERROR, ORM_ERROR_NOT_SUPPORTED);
    g_clear_error (&error);
    g_assert_cmpint (orm_query_count (in_query, &error), ==, -1);
    g_assert_error (error, ORM_ERROR, ORM_ERROR_NOT_SUPPORTED);
    g_clear_error (&error);

    /* ILIKE is PostgreSQL's; elsewhere it is LOWER() LIKE LOWER() */
    ilike = orm_session_query (fixture->session, TEST_TYPE_USER);
    orm_query_filter (ilike, "name", ORM_OP_ILIKE, pattern);
    g_assert_cmpint (orm_query_count (ilike, &error), ==, 1);
    g_assert_no_error (error);
    pg = orm_query_compile (ilike, ORM_DIALECT_POSTGRES, NULL, &error);
    g_assert_no_error (error);
    g_assert_cmpstr (pg, ==, "SELECT * FROM \"test_user\" WHERE \"name\" ILIKE $1");
}

static void
test_query_delete_count (TestDbFixture *fixture,
                         gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmQuery) query = NULL;
    g_autoptr(OrmValue) active = orm_value_new_boolean (TRUE);

    (void) user_data;

    setup_users_for_query (fixture);

    query = orm_session_query (fixture->session, TEST_TYPE_USER);
    orm_query_filter_by (query, "active", active);
    g_assert_cmpint (orm_query_delete (query, &error), ==, 2);
    g_assert_no_error (error);
    g_assert_cmpint (orm_query_delete (query, &error), ==, 0);
    g_assert_no_error (error);
}

/* ============================================================================
 * OrmQuery Filter Tests
 * ============================================================================ */

static void
test_query_filter_eq (TestDbFixture *fixture,
                      gconstpointer  user_data)
{
    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);
    g_autoptr(OrmValue) value = orm_value_new_string ("Alice");

    orm_query_filter (query, "name", ORM_OP_EQ, value);

    g_autofree gchar *sql = orm_query_get_sql (query);
    g_assert_nonnull (strstr (sql, "WHERE"));
    g_assert_nonnull (strstr (sql, "name"));
}

static void
test_query_filter_by (TestDbFixture *fixture,
                      gconstpointer  user_data)
{
    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);
    g_autoptr(OrmValue) value = orm_value_new_boolean (TRUE);

    orm_query_filter_by (query, "active", value);

    g_autofree gchar *sql = orm_query_get_sql (query);
    g_assert_nonnull (strstr (sql, "WHERE"));
}

static void
test_query_filter_multiple (TestDbFixture *fixture,
                            gconstpointer  user_data)
{
    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);
    g_autoptr(OrmValue) active = orm_value_new_boolean (TRUE);
    g_autoptr(OrmValue) name = orm_value_new_string ("Alice");

    orm_query_filter_by (query, "active", active);
    orm_query_filter_by (query, "name", name);

    g_autofree gchar *sql = orm_query_get_sql (query);
    g_assert_nonnull (strstr (sql, "AND"));
}

/* ============================================================================
 * OrmQuery Order Tests
 * ============================================================================ */

static void
test_query_order_by (TestDbFixture *fixture,
                     gconstpointer  user_data)
{
    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);

    orm_query_order_by (query, "name", ORM_SORT_ASC);

    g_autofree gchar *sql = orm_query_get_sql (query);
    g_assert_nonnull (strstr (sql, "ORDER BY"));
    g_assert_nonnull (strstr (sql, "ASC"));
}

static void
test_query_order_by_desc (TestDbFixture *fixture,
                          gconstpointer  user_data)
{
    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);

    orm_query_order_by (query, "created_at", ORM_SORT_DESC);

    g_autofree gchar *sql = orm_query_get_sql (query);
    g_assert_nonnull (strstr (sql, "ORDER BY"));
    g_assert_nonnull (strstr (sql, "DESC"));
}

/* ============================================================================
 * OrmQuery Limit/Offset Tests
 * ============================================================================ */

static void
test_query_limit (TestDbFixture *fixture,
                  gconstpointer  user_data)
{
    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);

    orm_query_limit (query, 10);

    g_autofree gchar *sql = orm_query_get_sql (query);
    g_assert_nonnull (strstr (sql, "LIMIT"));
    g_assert_nonnull (strstr (sql, "10"));
}

static void
test_query_offset (TestDbFixture *fixture,
                   gconstpointer  user_data)
{
    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);

    orm_query_limit (query, 10);
    orm_query_offset (query, 5);

    g_autofree gchar *sql = orm_query_get_sql (query);
    g_assert_nonnull (strstr (sql, "OFFSET"));
    g_assert_nonnull (strstr (sql, "5"));
}

/* ============================================================================
 * OrmQuery Execution Tests
 * ============================================================================ */

static void
test_query_all (TestDbFixture *fixture,
                gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);
    GList *results = orm_query_all (query, &error);

    g_assert_no_error (error);
    g_assert_nonnull (results);
    g_assert_cmpuint (g_list_length (results), ==, 3);  /* Alice, Bob, Charlie */

    g_list_free_full (results, g_object_unref);
}

static void
test_query_all_with_filter (TestDbFixture *fixture,
                            gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);
    g_autoptr(OrmValue) active = orm_value_new_integer (1);

    orm_query_filter_by (query, "active", active);

    GList *results = orm_query_all (query, &error);

    g_assert_no_error (error);
    g_assert_nonnull (results);
    g_assert_cmpuint (g_list_length (results), ==, 2);  /* Alice, Bob */

    g_list_free_full (results, g_object_unref);
}

static void
test_query_first (TestDbFixture *fixture,
                  gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);
    orm_query_order_by (query, "id", ORM_SORT_ASC);

    GObject *result = orm_query_first (query, &error);

    g_assert_no_error (error);
    g_assert_nonnull (result);
    g_assert_true (TEST_IS_USER (result));

    g_object_unref (result);
}

static void
test_query_first_empty (TestDbFixture *fixture,
                        gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);
    g_autoptr(OrmValue) name = orm_value_new_string ("Nonexistent");

    orm_query_filter_by (query, "name", name);

    GObject *result = orm_query_first (query, &error);

    g_assert_null (result);
}

static void
test_query_one (TestDbFixture *fixture,
                gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);
    g_autoptr(OrmValue) name = orm_value_new_string ("Alice");

    orm_query_filter_by (query, "name", name);

    GObject *result = orm_query_one (query, &error);

    g_assert_no_error (error);
    g_assert_nonnull (result);
    g_assert_cmpstr (test_user_get_name (TEST_USER (result)), ==, "Alice");

    g_object_unref (result);
}

static void
test_query_one_multiple_results (TestDbFixture *fixture,
                                 gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);
    g_autoptr(OrmValue) active = orm_value_new_integer (1);

    orm_query_filter_by (query, "active", active);

    GObject *result = orm_query_one (query, &error);

    /* Should fail because there are multiple active users */
    g_assert_error (error, ORM_ERROR, ORM_ERROR_QUERY_FAILED);
    g_assert_null (result);
}

static void
test_query_count (TestDbFixture *fixture,
                  gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);
    gint64 count = orm_query_count (query, &error);

    g_assert_no_error (error);
    g_assert_cmpint (count, ==, 3);
}

static void
test_query_count_with_filter (TestDbFixture *fixture,
                              gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);
    g_autoptr(OrmValue) active = orm_value_new_integer (0);

    orm_query_filter_by (query, "active", active);

    gint64 count = orm_query_count (query, &error);

    g_assert_no_error (error);
    g_assert_cmpint (count, ==, 1);  /* Only Charlie is inactive */
}

static void
test_query_exists (TestDbFixture *fixture,
                   gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);
    g_autoptr(OrmValue) name = orm_value_new_string ("Alice");

    orm_query_filter_by (query, "name", name);

    gboolean exists = orm_query_exists (query, &error);

    g_assert_no_error (error);
    g_assert_true (exists);
}

static void
test_query_exists_not_found (TestDbFixture *fixture,
                             gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);
    g_autoptr(OrmValue) name = orm_value_new_string ("Nonexistent");

    orm_query_filter_by (query, "name", name);

    gboolean exists = orm_query_exists (query, &error);

    g_assert_no_error (error);
    g_assert_false (exists);
}

/* ============================================================================
 * OrmQuery Delete Tests
 * ============================================================================ */

static void
test_query_delete (TestDbFixture *fixture,
                   gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    setup_users_for_query (fixture);

    g_autoptr(OrmQuery) query = orm_session_query (fixture->session, TEST_TYPE_USER);
    g_autoptr(OrmValue) active = orm_value_new_integer (0);

    orm_query_filter_by (query, "active", active);

    gint64 deleted = orm_query_delete (query, &error);

    g_assert_no_error (error);
    g_assert_cmpint (deleted, >=, 0);

    /* Verify deletion */
    g_autoptr(OrmQuery) count_query = orm_session_query (fixture->session, TEST_TYPE_USER);
    gint64 count = orm_query_count (count_query, &error);
    g_assert_cmpint (count, ==, 2);  /* Only Alice and Bob remain */
}

/* An offset alone was a syntax error on SQLite */
static void
test_query_offset_without_limit (TestDbFixture *fixture,
                                 gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmQuery) query = NULL;
    GList *users;
    gint64 count;

    (void) user_data;

    setup_users_for_query (fixture);

    query = orm_session_query (fixture->session, TEST_TYPE_USER);
    count = orm_query_count (query, &error);
    g_assert_no_error (error);
    g_assert_cmpint (count, >, 1);

    orm_query_offset (query, 1);
    users = orm_query_all (query, &error);
    g_assert_no_error (error);
    g_assert_cmpint (g_list_length (users), ==, count - 1);
    g_list_free_full (users, g_object_unref);
}

/* A limit was dropped from the DELETE, which took every matching row */
static void
test_query_delete_refuses_limit (TestDbFixture *fixture,
                                 gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmQuery) limited = NULL;
    g_autoptr(OrmQuery) skipping = NULL;
    g_autoptr(OrmQuery) all = NULL;
    gint64 count;

    (void) user_data;

    setup_users_for_query (fixture);
    all = orm_session_query (fixture->session, TEST_TYPE_USER);
    count = orm_query_count (all, &error);
    g_assert_no_error (error);

    limited = orm_session_query (fixture->session, TEST_TYPE_USER);
    orm_query_limit (limited, 1);
    g_assert_cmpint (orm_query_delete (limited, &error), ==, -1);
    g_assert_error (error, ORM_ERROR, ORM_ERROR_NOT_SUPPORTED);
    g_clear_error (&error);

    skipping = orm_session_query (fixture->session, TEST_TYPE_USER);
    orm_query_offset (skipping, 1);
    g_assert_cmpint (orm_query_delete (skipping, &error), ==, -1);
    g_assert_error (error, ORM_ERROR, ORM_ERROR_NOT_SUPPORTED);
    g_clear_error (&error);

    /* Nothing went, and without either everything does */
    g_assert_cmpint (orm_query_count (all, &error), ==, count);
    g_assert_cmpint (orm_query_delete (all, &error), ==, count);
    g_assert_no_error (error);
}

/* Equality with NULL found nothing, and so did inequality */
static void
test_query_filter_null (TestDbFixture *fixture,
                        gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmValue) null_value = orm_value_new_null ();
    g_autoptr(OrmQuery) all = NULL;
    g_autoptr(OrmQuery) without = NULL;
    g_autoptr(OrmQuery) with = NULL;
    g_autoptr(OrmQuery) none_given = NULL;
    gint64 count;

    (void) user_data;

    setup_users_for_query (fixture);
    g_assert_true (orm_connection_execute (fixture->connection,
                                           "UPDATE test_user SET email = NULL WHERE id = 1",
                                           &error));
    g_assert_no_error (error);

    all = orm_session_query (fixture->session, TEST_TYPE_USER);
    count = orm_query_count (all, &error);
    g_assert_no_error (error);

    without = orm_session_query (fixture->session, TEST_TYPE_USER);
    orm_query_filter_by (without, "email", null_value);
    g_assert_cmpint (orm_query_count (without, &error), ==, 1);
    g_assert_no_error (error);

    with = orm_session_query (fixture->session, TEST_TYPE_USER);
    orm_query_filter (with, "email", ORM_OP_NE, null_value);
    g_assert_cmpint (orm_query_count (with, &error), ==, count - 1);
    g_assert_no_error (error);

    none_given = orm_session_query (fixture->session, TEST_TYPE_USER);
    orm_query_filter_by (none_given, "email", NULL);
    g_assert_cmpint (orm_query_count (none_given, &error), ==, 1);
    g_assert_no_error (error);
}

/* ============================================================================
 * Main
 * ============================================================================ */

int
main (int   argc,
      char *argv[])
{
    g_test_init (&argc, &argv, NULL);

    /* Basic tests */
    TEST_ADD_FIXTURE ("/query/new", test_query_new);
    TEST_ADD_FIXTURE ("/query/get-sql", test_query_get_sql);
    TEST_ADD_FIXTURE ("/query/compile-postgres", test_query_compile_postgres);
    TEST_ADD_FIXTURE ("/query/compile-quoting", test_query_compile_quoting);
    TEST_ADD_FIXTURE ("/query/hostile-name-runs-as-name", test_query_hostile_name_runs_as_name);
    TEST_ADD_FIXTURE ("/query/operators", test_query_operators);
    TEST_ADD_FIXTURE ("/query/delete-count", test_query_delete_count);

    /* Filter tests */
    TEST_ADD_FIXTURE ("/query/filter-eq", test_query_filter_eq);
    TEST_ADD_FIXTURE ("/query/filter-by", test_query_filter_by);
    TEST_ADD_FIXTURE ("/query/filter-multiple", test_query_filter_multiple);

    /* Order tests */
    TEST_ADD_FIXTURE ("/query/order-by", test_query_order_by);
    TEST_ADD_FIXTURE ("/query/order-by-desc", test_query_order_by_desc);

    /* Limit/Offset tests */
    TEST_ADD_FIXTURE ("/query/limit", test_query_limit);
    TEST_ADD_FIXTURE ("/query/offset", test_query_offset);

    /* Execution tests */
    TEST_ADD_FIXTURE ("/query/all", test_query_all);
    TEST_ADD_FIXTURE ("/query/all-with-filter", test_query_all_with_filter);
    TEST_ADD_FIXTURE ("/query/first", test_query_first);
    TEST_ADD_FIXTURE ("/query/first-empty", test_query_first_empty);
    TEST_ADD_FIXTURE ("/query/one", test_query_one);
    TEST_ADD_FIXTURE ("/query/one-multiple-results", test_query_one_multiple_results);
    TEST_ADD_FIXTURE ("/query/count", test_query_count);
    TEST_ADD_FIXTURE ("/query/count-with-filter", test_query_count_with_filter);
    TEST_ADD_FIXTURE ("/query/exists", test_query_exists);
    TEST_ADD_FIXTURE ("/query/exists-not-found", test_query_exists_not_found);

    /* Delete tests */
    TEST_ADD_FIXTURE ("/query/delete", test_query_delete);

    TEST_ADD_FIXTURE ("/query/offset-without-limit", test_query_offset_without_limit);
    TEST_ADD_FIXTURE ("/query/delete-refuses-limit", test_query_delete_refuses_limit);
    TEST_ADD_FIXTURE ("/query/filter-null", test_query_filter_null);

    return g_test_run ();
}
