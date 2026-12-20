/* test-engine.c
 *
 * Copyright 2025 Zach Pobiel
 *
 * This file is part of orm-glib.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <unistd.h>
#include <glib-object.h>

#define ORM_INSIDE
#include "orm.h"
#undef ORM_INSIDE

#include "test-fixtures.h"

/* ============================================================================
 * OrmEngine Tests
 * ============================================================================ */

static void
test_engine_new_sqlite_memory (void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmEngine) engine = orm_engine_new ("sqlite:///:memory:", &error);

    g_assert_no_error (error);
    g_assert_nonnull (engine);
    g_assert_true (ORM_IS_ENGINE (engine));
}

static void
test_engine_new_sqlite_file (void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = g_build_filename (g_get_tmp_dir (), "test.db", NULL);
    g_autofree gchar *url = g_strdup_printf ("sqlite:///%s", path);

    g_autoptr(OrmEngine) engine = orm_engine_new (url, &error);

    g_assert_no_error (error);
    g_assert_nonnull (engine);

    /* Clean up test file */
    g_unlink (path);
}

/*
 * A caller that checks a database path itself (opens it O_NOFOLLOW,
 * compares its identity) and then hands it to orm-glib leaves a window in
 * which a link can be swapped in before SQLite opens it.  NOFOLLOW makes
 * the open itself refuse the link (VENTURE #594); without it the link is
 * followed, which is the old behaviour and must stay the default.
 */
static void
test_engine_open_nofollow (void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *real = NULL;
    g_autofree gchar *link = NULL;
    g_autofree gchar *real_url = NULL;
    g_autofree gchar *link_url = NULL;
    g_autoptr(OrmEngine) follow = NULL;
    g_autoptr(OrmEngine) nofollow = NULL;
    g_autoptr(OrmEngine) direct = NULL;
    g_autoptr(OrmConnection) conn = NULL;

    dir = g_dir_make_tmp ("orm-nofollow-XXXXXX", &error);
    g_assert_no_error (error);
    real = g_build_filename (dir, "store.db", NULL);
    link = g_build_filename (dir, "link.db", NULL);
    g_assert_true (g_file_set_contents (real, "", 0, &error));
    g_assert_no_error (error);
    g_assert_cmpint (symlink (real, link), ==, 0);
    real_url = g_strdup_printf ("sqlite:///%s", real);
    link_url = g_strdup_printf ("sqlite:///%s", link);

    /* The default still follows the link. */
    follow = orm_engine_new (link_url, &error);
    g_assert_no_error (error);
    g_assert_cmpint (orm_engine_get_open_flags (follow), ==, ORM_OPEN_FLAGS_NONE);
    conn = orm_engine_connect (follow, &error);
    g_assert_no_error (error);
    g_assert_nonnull (conn);
    g_clear_object (&conn);

    /* With NOFOLLOW the same path is refused. */
    nofollow = orm_engine_new (link_url, &error);
    g_assert_no_error (error);
    g_assert_true (orm_engine_set_open_flags (nofollow, ORM_OPEN_FLAGS_NOFOLLOW, &error));
    g_assert_no_error (error);
    g_assert_cmpint (orm_engine_get_open_flags (nofollow), ==, ORM_OPEN_FLAGS_NOFOLLOW);
    conn = orm_engine_connect (nofollow, &error);
    g_assert_null (conn);
    g_assert_nonnull (error);
    g_clear_error (&error);

    /* The real file opens fine with NOFOLLOW. */
    direct = orm_engine_new (real_url, &error);
    g_assert_no_error (error);
    g_assert_true (orm_engine_set_open_flags (direct, ORM_OPEN_FLAGS_NOFOLLOW, &error));
    conn = orm_engine_connect (direct, &error);
    g_assert_no_error (error);
    g_assert_nonnull (conn);
    g_clear_object (&conn);

    /* An unknown bit is refused rather than silently ignored. */
    g_assert_false (orm_engine_set_open_flags (direct, (OrmOpenFlags)(1 << 7), &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_NOT_SUPPORTED);
    g_clear_error (&error);

    g_unlink (link);
    g_unlink (real);
    g_rmdir (dir);
}

/*
 * VENTURE #816: orm_engine_new_sqlite() gave a relative path a third
 * slash, which the URL parser reads as the root, so "rel-store.db"
 * opened /rel-store.db -- a refusal for most users and a database in the
 * wrong place for root.  It must stay relative to the working directory.
 */
static void
test_engine_new_sqlite_relative (void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmEngine) engine = NULL;
    g_autoptr(OrmEngine) absolute = NULL;
    g_autoptr(OrmConnection) conn = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *old_cwd = NULL;
    g_autofree gchar *expected = NULL;
    g_autofree gchar *abs_path = NULL;

    dir = g_dir_make_tmp ("orm-relative-XXXXXX", &error);
    g_assert_no_error (error);
    old_cwd = g_get_current_dir ();
    g_assert_cmpint (g_chdir (dir), ==, 0);

    engine = orm_engine_new_sqlite ("rel-store.db", &error);
    g_assert_no_error (error);
    g_assert_cmpstr (orm_engine_get_url (engine), ==, "sqlite://rel-store.db");
    conn = orm_engine_connect (engine, &error);
    g_assert_no_error (error);
    g_assert_nonnull (conn);
    g_assert_true (orm_connection_execute (conn, "CREATE TABLE t (x)", &error));
    g_assert_no_error (error);
    g_clear_object (&conn);

    g_assert_cmpint (g_chdir (old_cwd), ==, 0);
    expected = g_build_filename (dir, "rel-store.db", NULL);
    g_assert_true (g_file_test (expected, G_FILE_TEST_IS_REGULAR));

    /* An absolute path is still absolute. */
    abs_path = g_build_filename (dir, "abs-store.db", NULL);
    absolute = orm_engine_new_sqlite (abs_path, &error);
    g_assert_no_error (error);
    conn = orm_engine_connect (absolute, &error);
    g_assert_no_error (error);
    g_assert_nonnull (conn);
    g_clear_object (&conn);
    g_assert_true (g_file_test (abs_path, G_FILE_TEST_IS_REGULAR));

    g_unlink (expected);
    g_unlink (abs_path);
    g_rmdir (dir);
}

/*
 * Counts this process's descriptors open on @path.
 */
static guint
count_fds_on (const gchar *path)
{
    g_autoptr(GDir) fds = NULL;
    const gchar *name;
    guint count = 0;

    fds = g_dir_open ("/proc/self/fd", 0, NULL);
    if (fds == NULL)
        return 0;

    while ((name = g_dir_read_name (fds)) != NULL)
    {
        g_autofree gchar *link = g_build_filename ("/proc/self/fd", name, NULL);
        g_autofree gchar *target = g_file_read_link (link, NULL);

        if (target != NULL && g_strcmp0 (target, path) == 0)
            count++;
    }

    return count;
}

/*
 * VENTURE #831 item 7: closing a connection while a result still holds
 * a statement made sqlite3_close() answer SQLITE_BUSY, which was
 * ignored -- the pointer was dropped and the handle, its descriptor and
 * its locks stayed open for the life of the process.  The database must
 * be closed once the last statement is finalized.
 */
static void
test_engine_close_with_open_result (void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmEngine) engine = NULL;
    g_autoptr(OrmConnection) conn = NULL;
    g_autoptr(OrmResult) result = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;

    if (!g_file_test ("/proc/self/fd", G_FILE_TEST_IS_DIR))
    {
        g_test_skip ("needs /proc/self/fd");
        return;
    }

    dir = g_dir_make_tmp ("orm-close-XXXXXX", &error);
    g_assert_no_error (error);
    path = g_build_filename (dir, "store.db", NULL);
    engine = orm_engine_new_sqlite (path, &error);
    g_assert_no_error (error);
    conn = orm_engine_connect (engine, &error);
    g_assert_no_error (error);
    g_assert_true (orm_connection_execute (
        conn, "CREATE TABLE t (x); INSERT INTO t VALUES (1), (2), (3)", &error));
    g_assert_no_error (error);

    /* A result part-way through its rows holds a live statement. */
    result = orm_connection_query (conn, "SELECT x FROM t", &error);
    g_assert_no_error (error);
    g_assert_true (orm_result_next (result));
    g_assert_cmpuint (count_fds_on (path), >, 0);

    orm_connection_close (conn);
    g_clear_object (&conn);
    g_clear_object (&result);
    g_clear_object (&engine);

    g_assert_cmpuint (count_fds_on (path), ==, 0);

    g_unlink (path);
    g_rmdir (dir);
}

static void
test_engine_get_dialect (void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmEngine) engine = orm_engine_new ("sqlite:///:memory:", &error);

    g_assert_no_error (error);

    OrmDialect *dialect = orm_engine_get_dialect (engine);
    g_assert_nonnull (dialect);
    g_assert_true (ORM_IS_DIALECT (dialect));
}

static void
test_engine_invalid_url (void)
{
    g_autoptr(GError) error = NULL;
    OrmEngine *engine = orm_engine_new ("invalid://url", &error);

    g_assert_error (error, ORM_ERROR, ORM_ERROR_INVALID_URL);
    g_assert_null (engine);
}

/* ============================================================================
 * OrmConnection Tests
 * ============================================================================ */

static void
test_connection_connect (TestDbFixture *fixture,
                         gconstpointer  user_data)
{
    (void) user_data;

    g_assert_nonnull (fixture->connection);
    g_assert_true (ORM_IS_CONNECTION (fixture->connection));
}

static void
test_connection_execute (TestDbFixture *fixture,
                         gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    gboolean result = orm_connection_execute (fixture->connection,
                                              "CREATE TABLE test (id INTEGER)",
                                              &error);

    g_assert_no_error (error);
    g_assert_true (result);
}

static void
test_connection_execute_invalid_sql (TestDbFixture *fixture,
                                     gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    gboolean result = orm_connection_execute (fixture->connection,
                                              "INVALID SQL STATEMENT",
                                              &error);

    /* ORM_ERROR_EXECUTE is used for SQL execution failures */
    g_assert_error (error, ORM_ERROR, ORM_ERROR_EXECUTE);
    g_assert_false (result);
}

static void
test_connection_query (TestDbFixture *fixture,
                       gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    /* Create and populate table */
    orm_connection_execute (fixture->connection,
                           "CREATE TABLE test (id INTEGER, name TEXT)",
                           NULL);
    orm_connection_execute (fixture->connection,
                           "INSERT INTO test VALUES (1, 'Alice'), (2, 'Bob')",
                           NULL);

    g_autoptr(OrmResult) result = orm_connection_query (fixture->connection,
                                                        "SELECT * FROM test",
                                                        &error);

    g_assert_no_error (error);
    g_assert_nonnull (result);
    g_assert_true (ORM_IS_RESULT (result));
}

static void
test_connection_query_with_params (TestDbFixture *fixture,
                                   gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    GList *params = NULL;

    (void) user_data;

    /* Create and populate table */
    orm_connection_execute (fixture->connection,
                           "CREATE TABLE test (id INTEGER, name TEXT)",
                           NULL);
    orm_connection_execute (fixture->connection,
                           "INSERT INTO test VALUES (1, 'Alice'), (2, 'Bob')",
                           NULL);

    params = g_list_append (params, orm_value_new_integer (1));

    g_autoptr(OrmResult) result = orm_connection_query_with_params (
        fixture->connection,
        "SELECT * FROM test WHERE id = ?",
        params,
        &error);

    g_assert_no_error (error);
    g_assert_nonnull (result);

    g_list_free_full (params, (GDestroyNotify) orm_value_free);
}

/* ============================================================================
 * OrmResult Tests
 * ============================================================================ */

static void
test_result_next (TestDbFixture *fixture,
                  gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    /* Create and populate table */
    orm_connection_execute (fixture->connection,
                           "CREATE TABLE test (id INTEGER, name TEXT)",
                           NULL);
    orm_connection_execute (fixture->connection,
                           "INSERT INTO test VALUES (1, 'Alice'), (2, 'Bob')",
                           NULL);

    g_autoptr(OrmResult) result = orm_connection_query (fixture->connection,
                                                        "SELECT * FROM test",
                                                        &error);

    gint count = 0;
    while (orm_result_next (result))
    {
        count++;
    }

    g_assert_cmpint (count, ==, 2);
}

static void
test_result_get_row (TestDbFixture *fixture,
                     gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    /* Create and populate table */
    orm_connection_execute (fixture->connection,
                           "CREATE TABLE test (id INTEGER, name TEXT)",
                           NULL);
    orm_connection_execute (fixture->connection,
                           "INSERT INTO test VALUES (1, 'Alice')",
                           NULL);

    g_autoptr(OrmResult) result = orm_connection_query (fixture->connection,
                                                        "SELECT * FROM test",
                                                        &error);

    g_assert_true (orm_result_next (result));

    OrmRow *row = orm_result_get_row (result);
    g_assert_nonnull (row);
    g_assert_true (ORM_IS_ROW (row));
}

static void
test_result_empty (TestDbFixture *fixture,
                   gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    orm_connection_execute (fixture->connection,
                           "CREATE TABLE test (id INTEGER)",
                           NULL);

    g_autoptr(OrmResult) result = orm_connection_query (fixture->connection,
                                                        "SELECT * FROM test",
                                                        &error);

    g_assert_false (orm_result_next (result));
}

/* ============================================================================
 * OrmRow Tests
 * ============================================================================ */

static void
test_row_get_value_by_index (TestDbFixture *fixture,
                             gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    orm_connection_execute (fixture->connection,
                           "CREATE TABLE test (id INTEGER, name TEXT)",
                           NULL);
    orm_connection_execute (fixture->connection,
                           "INSERT INTO test VALUES (42, 'Alice')",
                           NULL);

    g_autoptr(OrmResult) result = orm_connection_query (fixture->connection,
                                                        "SELECT * FROM test",
                                                        &error);
    g_assert_true (orm_result_next (result));

    OrmRow *row = orm_result_get_row (result);

    OrmValue *id_val = orm_row_get_value (row, 0);
    g_assert_nonnull (id_val);
    g_assert_cmpint (orm_value_get_integer (id_val), ==, 42);

    OrmValue *name_val = orm_row_get_value (row, 1);
    g_assert_nonnull (name_val);
    g_assert_cmpstr (orm_value_get_string (name_val), ==, "Alice");
}

static void
test_row_get_value_by_name (TestDbFixture *fixture,
                            gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    orm_connection_execute (fixture->connection,
                           "CREATE TABLE test (id INTEGER, name TEXT)",
                           NULL);
    orm_connection_execute (fixture->connection,
                           "INSERT INTO test VALUES (42, 'Alice')",
                           NULL);

    g_autoptr(OrmResult) result = orm_connection_query (fixture->connection,
                                                        "SELECT * FROM test",
                                                        &error);
    g_assert_true (orm_result_next (result));

    OrmRow *row = orm_result_get_row (result);

    OrmValue *id_val = orm_row_get_value_by_name (row, "id");
    g_assert_nonnull (id_val);
    g_assert_cmpint (orm_value_get_integer (id_val), ==, 42);

    OrmValue *name_val = orm_row_get_value_by_name (row, "name");
    g_assert_nonnull (name_val);
    g_assert_cmpstr (orm_value_get_string (name_val), ==, "Alice");
}

static void
test_row_null_value (TestDbFixture *fixture,
                     gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    orm_connection_execute (fixture->connection,
                           "CREATE TABLE test (id INTEGER, name TEXT)",
                           NULL);
    orm_connection_execute (fixture->connection,
                           "INSERT INTO test VALUES (1, NULL)",
                           NULL);

    g_autoptr(OrmResult) result = orm_connection_query (fixture->connection,
                                                        "SELECT * FROM test",
                                                        &error);
    g_assert_true (orm_result_next (result));

    OrmRow *row = orm_result_get_row (result);

    OrmValue *name_val = orm_row_get_value_by_name (row, "name");
    g_assert_nonnull (name_val);
    g_assert_true (orm_value_is_null (name_val));
}

/* ============================================================================
 * Main
 * ============================================================================ */

int
main (int   argc,
      char *argv[])
{
    g_test_init (&argc, &argv, NULL);

    /* Engine tests */
    g_test_add_func ("/engine/new-sqlite-memory", test_engine_new_sqlite_memory);
    g_test_add_func ("/engine/new-sqlite-file", test_engine_new_sqlite_file);
    g_test_add_func ("/engine/open-nofollow", test_engine_open_nofollow);
    g_test_add_func ("/engine/new-sqlite-relative", test_engine_new_sqlite_relative);
    g_test_add_func ("/engine/close-with-open-result",
                     test_engine_close_with_open_result);
    g_test_add_func ("/engine/get-dialect", test_engine_get_dialect);
    g_test_add_func ("/engine/invalid-url", test_engine_invalid_url);

    /* Connection tests */
    TEST_ADD_FIXTURE ("/connection/connect", test_connection_connect);
    TEST_ADD_FIXTURE ("/connection/execute", test_connection_execute);
    TEST_ADD_FIXTURE ("/connection/execute-invalid-sql", test_connection_execute_invalid_sql);
    TEST_ADD_FIXTURE ("/connection/query", test_connection_query);
    TEST_ADD_FIXTURE ("/connection/query-with-params", test_connection_query_with_params);

    /* Result tests */
    TEST_ADD_FIXTURE ("/result/next", test_result_next);
    TEST_ADD_FIXTURE ("/result/get-row", test_result_get_row);
    TEST_ADD_FIXTURE ("/result/empty", test_result_empty);

    /* Row tests */
    TEST_ADD_FIXTURE ("/row/get-value-by-index", test_row_get_value_by_index);
    TEST_ADD_FIXTURE ("/row/get-value-by-name", test_row_get_value_by_name);
    TEST_ADD_FIXTURE ("/row/null-value", test_row_null_value);

    return g_test_run ();
}
