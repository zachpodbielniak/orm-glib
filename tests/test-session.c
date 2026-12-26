/* test-session.c
 *
 * Copyright 2025 Zach Pobiel
 *
 * This file is part of orm-glib.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <glib.h>
#include <glib-object.h>
#include <glib/gstdio.h>
#include <string.h>

#define ORM_INSIDE
#include "orm.h"
#undef ORM_INSIDE

#include "test-fixtures.h"
#include "test-model.h"

/* ============================================================================
 * OrmSession Basic Tests
 * ============================================================================ */

static void
test_session_new (TestDbFixture *fixture,
                  gconstpointer  user_data)
{
    (void) user_data;

    g_assert_nonnull (fixture->session);
    g_assert_true (ORM_IS_SESSION (fixture->session));
}

static void
test_session_get_connection (TestDbFixture *fixture,
                             gconstpointer  user_data)
{
    (void) user_data;

    OrmConnection *conn = orm_session_get_connection (fixture->session);
    g_assert_nonnull (conn);
    g_assert_true (conn == fixture->connection);
}

static void
test_session_register_mapper (TestDbFixture *fixture,
                              gconstpointer  user_data)
{
    (void) user_data;

    g_autoptr(OrmMapper) mapper = orm_mapper_new_from_serializable (TEST_TYPE_USER);
    orm_session_register_mapper (fixture->session, mapper);

    OrmMapper *found = orm_session_get_mapper (fixture->session, TEST_TYPE_USER);
    g_assert_nonnull (found);
}

static void
test_session_get_mapper_unregistered (TestDbFixture *fixture,
                                      gconstpointer  user_data)
{
    (void) user_data;

    OrmMapper *found = orm_session_get_mapper (fixture->session, TEST_TYPE_POST);
    g_assert_null (found);
}

/* ============================================================================
 * OrmSession Add/Delete Tests
 * ============================================================================ */

static void
test_session_add (TestDbFixture *fixture,
                  gconstpointer  user_data)
{
    (void) user_data;

    g_autoptr(TestUser) user = test_user_new_with_values ("Alice", "alice@example.com");

    orm_session_add (fixture->session, G_OBJECT (user));

    OrmObjectState state = orm_session_get_object_state (fixture->session, G_OBJECT (user));
    g_assert_cmpint (state, ==, ORM_OBJECT_PENDING);
}

static void
test_session_add_all (TestDbFixture *fixture,
                      gconstpointer  user_data)
{
    (void) user_data;

    g_autoptr(TestUser) user1 = test_user_new_with_values ("Alice", "alice@example.com");
    g_autoptr(TestUser) user2 = test_user_new_with_values ("Bob", "bob@example.com");

    GList *users = NULL;
    users = g_list_append (users, user1);
    users = g_list_append (users, user2);

    orm_session_add_all (fixture->session, users);

    g_assert_cmpint (orm_session_get_object_state (fixture->session, G_OBJECT (user1)),
                     ==, ORM_OBJECT_PENDING);
    g_assert_cmpint (orm_session_get_object_state (fixture->session, G_OBJECT (user2)),
                     ==, ORM_OBJECT_PENDING);

    g_list_free (users);
}

static void
test_session_delete (TestDbFixture *fixture,
                     gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    /* Create table and insert user */
    test_create_users_table (fixture->connection, NULL);
    test_insert_sample_users (fixture->connection, NULL);

    /* Register mapper */
    g_autoptr(OrmMapper) mapper = orm_mapper_new_from_serializable (TEST_TYPE_USER);
    orm_session_register_mapper (fixture->session, mapper);

    /* Get a user from database */
    g_autoptr(OrmValue) pk = orm_value_new_integer (1);
    GObject *user = orm_session_get (fixture->session, TEST_TYPE_USER, pk, &error);

    if (user != NULL)
    {
        orm_session_delete (fixture->session, user);

        OrmObjectState state = orm_session_get_object_state (fixture->session, user);
        g_assert_cmpint (state, ==, ORM_OBJECT_DELETED);

        g_object_unref (user);
    }
}

/*
 * VENTURE #900: deleting an object the session never held, and then
 * dropping the only reference to it, must not leave the session with a
 * dangling pointer.  The deleted set used to store a bare pointer, so
 * the weak pointer below went NULL at the unref and the commit read
 * freed memory (ASan: SEGV in g_type_check_instance_cast from flush).
 */
static void
test_session_delete_unheld_object (TestDbFixture *fixture,
                                   gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmResult) result = NULL;
    TestUser *user;
    gpointer watch;
    OrmValue *count;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);
    test_insert_sample_users (fixture->connection, NULL);

    /* Built by hand with its key: the session has never seen it, and no
     * mapper for the type is registered yet */
    user = test_user_new ();
    test_user_set_id (user, 1);
    watch = user;
    g_object_add_weak_pointer (G_OBJECT (user), &watch);

    orm_session_delete (fixture->session, G_OBJECT (user));
    g_object_unref (user);

    /* The session keeps it alive until the DELETE is written */
    g_assert_nonnull (watch);
    g_assert_cmpint (orm_session_get_object_state (fixture->session, watch),
                     ==, ORM_OBJECT_DELETED);

    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);
    g_assert_false (orm_session_is_dirty (fixture->session));

    /* ...and lets go of it once it has */
    g_assert_null (watch);

    result = orm_connection_query (fixture->connection,
                                   "SELECT COUNT(*) FROM test_user WHERE id = 1",
                                   &error);
    g_assert_no_error (error);
    count = orm_result_get_scalar (result);
    g_assert_cmpint (orm_value_get_integer (count), ==, 0);
    orm_value_free (count);
}

/*
 * A delete with no key names no row.  flush() used to drop it silently
 * and report success.
 */
static void
test_session_delete_without_key (TestDbFixture *fixture,
                                 gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmMapper) mapper = NULL;
    g_autoptr(TestUser) user = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);

    /* A mapper with no primary key property */
    mapper = orm_mapper_new (TEST_TYPE_USER, "test_user");
    orm_session_register_mapper (fixture->session, mapper);

    user = test_user_new ();
    orm_session_delete (fixture->session, G_OBJECT (user));

    g_assert_false (orm_session_commit (fixture->session, &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_MAPPER_ERROR);
}

static void
test_session_expunge (TestDbFixture *fixture,
                      gconstpointer  user_data)
{
    (void) user_data;

    g_autoptr(TestUser) user = test_user_new_with_values ("Alice", "alice@example.com");

    orm_session_add (fixture->session, G_OBJECT (user));
    g_assert_cmpint (orm_session_get_object_state (fixture->session, G_OBJECT (user)),
                     ==, ORM_OBJECT_PENDING);

    orm_session_expunge (fixture->session, G_OBJECT (user));
    /* After expunge, object is no longer tracked by session - returns TRANSIENT */
    /* Note: A proper DETACHED state would require tracking previously-attached objects */
    g_assert_cmpint (orm_session_get_object_state (fixture->session, G_OBJECT (user)),
                     ==, ORM_OBJECT_TRANSIENT);
}

/* ============================================================================
 * UPDATE (VENTURE #901)
 *
 * A change to a persistent object used to be dropped: the dirty set was
 * never filled, orm_session_get_object_state() never said DIRTY, and
 * commit returned TRUE with the row unchanged.
 * ============================================================================ */

/* The name column of row @id, read straight from the database */
static gchar *
read_name (OrmConnection *conn,
           gint64         id)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmResult) result = NULL;
    g_autofree gchar *sql = NULL;
    OrmValue *value;
    gchar *name;

    sql = g_strdup_printf ("SELECT name FROM test_user WHERE id = %" G_GINT64_FORMAT, id);
    result = orm_connection_query (conn, sql, &error);
    g_assert_no_error (error);
    value = orm_result_get_scalar (result);
    if (value == NULL)
        return NULL;
    name = g_strdup (orm_value_get_string (value));
    orm_value_free (value);
    return name;
}

static gint64
count_users (OrmConnection *conn)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmResult) result = NULL;
    OrmValue *value;
    gint64 n;

    result = orm_connection_query (conn, "SELECT COUNT(*) FROM test_user", &error);
    g_assert_no_error (error);
    value = orm_result_get_scalar (result);
    n = orm_value_get_integer (value);
    orm_value_free (value);
    return n;
}

static void
test_session_update_after_get (TestDbFixture *fixture,
                               gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmValue) pk = orm_value_new_integer (2);
    g_autoptr(GObject) user = NULL;
    g_autofree gchar *name = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);
    test_insert_sample_users (fixture->connection, NULL);

    user = orm_session_get (fixture->session, TEST_TYPE_USER, pk, &error);
    g_assert_no_error (error);
    g_assert_nonnull (user);
    g_assert_cmpint (orm_session_get_object_state (fixture->session, user),
                     ==, ORM_OBJECT_PERSISTENT);
    g_assert_false (orm_session_is_dirty (fixture->session));

    test_user_set_name (TEST_USER (user), "Robert");
    g_assert_cmpint (orm_session_get_object_state (fixture->session, user),
                     ==, ORM_OBJECT_DIRTY);
    g_assert_true (orm_session_is_dirty (fixture->session));

    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);

    name = read_name (fixture->connection, 2);
    g_assert_cmpstr (name, ==, "Robert");
    g_assert_cmpint (orm_session_get_object_state (fixture->session, user),
                     ==, ORM_OBJECT_PERSISTENT);
    g_assert_false (orm_session_is_dirty (fixture->session));
    g_assert_cmpint (count_users (fixture->connection), ==, 3);
}

static void
test_session_update_query_result (TestDbFixture *fixture,
                                  gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmQuery) query = NULL;
    g_autoptr(OrmValue) who = orm_value_new_string ("Charlie");
    g_autoptr(GObject) user = NULL;
    g_autoptr(GObject) again = NULL;
    g_autofree gchar *name = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);
    test_insert_sample_users (fixture->connection, NULL);

    query = orm_session_query (fixture->session, TEST_TYPE_USER);
    orm_query_filter_by (query, "name", who);
    user = orm_query_first (query, &error);
    g_assert_no_error (error);
    g_assert_nonnull (user);

    test_user_set_email (TEST_USER (user), "chuck@example.com");
    g_assert_cmpint (orm_session_get_object_state (fixture->session, user),
                     ==, ORM_OBJECT_DIRTY);

    /* The same row through the session is the same object */
    again = orm_query_first (query, &error);
    g_assert_no_error (error);
    g_assert_true (again == user);

    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);

    {
        g_autoptr(OrmResult) result = NULL;
        OrmValue *email;

        result = orm_connection_query (fixture->connection,
                                       "SELECT email FROM test_user WHERE name = 'Charlie'",
                                       &error);
        g_assert_no_error (error);
        email = orm_result_get_scalar (result);
        g_assert_cmpstr (orm_value_get_string (email), ==, "chuck@example.com");
        orm_value_free (email);
    }

    /* Only the changed column was written */
    name = read_name (fixture->connection, test_user_get_id (TEST_USER (user)));
    g_assert_cmpstr (name, ==, "Charlie");
}

static void
test_session_update_after_insert (TestDbFixture *fixture,
                                  gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(TestUser) user = NULL;
    g_autofree gchar *name = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);

    user = test_user_new_with_values ("Dana", "dana@example.com");
    orm_session_add (fixture->session, G_OBJECT (user));
    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);
    g_assert_cmpint (orm_session_get_object_state (fixture->session, G_OBJECT (user)),
                     ==, ORM_OBJECT_PERSISTENT);

    test_user_set_name (user, "Dane");
    /* Adding a persistent object again schedules no second INSERT */
    orm_session_add (fixture->session, G_OBJECT (user));
    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);

    name = read_name (fixture->connection, test_user_get_id (user));
    g_assert_cmpstr (name, ==, "Dane");
    g_assert_cmpint (count_users (fixture->connection), ==, 1);
}

static void
test_session_update_row_gone (TestDbFixture *fixture,
                              gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmValue) pk = orm_value_new_integer (1);
    g_autoptr(GObject) user = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);
    test_insert_sample_users (fixture->connection, NULL);

    user = orm_session_get (fixture->session, TEST_TYPE_USER, pk, &error);
    g_assert_no_error (error);

    /* Deleted behind the session's back: the UPDATE matches nothing */
    g_assert_true (orm_connection_execute (fixture->connection,
                                           "DELETE FROM test_user WHERE id = 1",
                                           &error));
    test_user_set_name (TEST_USER (user), "Ghost");

    g_assert_false (orm_session_commit (fixture->session, &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_NOT_FOUND);
}

static void
test_session_rollback_restores (TestDbFixture *fixture,
                                gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmValue) pk = orm_value_new_integer (1);
    g_autoptr(GObject) user = NULL;
    g_autoptr(TestUser) fresh = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);
    test_insert_sample_users (fixture->connection, NULL);

    user = orm_session_get (fixture->session, TEST_TYPE_USER, pk, &error);
    g_assert_no_error (error);
    test_user_set_name (TEST_USER (user), "Changed");

    fresh = test_user_new_with_values ("Eve", "eve@example.com");
    orm_session_add (fixture->session, G_OBJECT (fresh));

    orm_session_rollback (fixture->session);

    g_assert_cmpstr (test_user_get_name (TEST_USER (user)), ==, "Alice");
    g_assert_cmpint (orm_session_get_object_state (fixture->session, user),
                     ==, ORM_OBJECT_PERSISTENT);
    g_assert_cmpint (orm_session_get_object_state (fixture->session, G_OBJECT (fresh)),
                     ==, ORM_OBJECT_TRANSIENT);
    g_assert_false (orm_session_is_dirty (fixture->session));

    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);
    g_assert_cmpint (count_users (fixture->connection), ==, 3);
}

/*
 * A row deleted behind the session leaves its object in the identity
 * map, and SQLite gives its rowid to the next INSERT.  The map kept a
 * pointer to a freed key for the second object (VENTURE #1001).
 */
static void
test_session_reused_key (TestDbFixture *fixture,
                         gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(TestUser) first = NULL;
    g_autoptr(TestUser) second = NULL;
    g_autoptr(OrmValue) pk = NULL;
    g_autoptr(GObject) found = NULL;

    (void) user_data;

    /* No AUTOINCREMENT, which would never give a rowid out twice */
    g_assert_true (orm_connection_execute (fixture->connection,
        "CREATE TABLE test_user (id INTEGER PRIMARY KEY, name TEXT NOT NULL,"
        " email TEXT UNIQUE, active INTEGER DEFAULT 1, created_at TEXT)",
        &error));
    g_assert_no_error (error);

    first = test_user_new_with_values ("First", "first@example.com");
    orm_session_add (fixture->session, G_OBJECT (first));
    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);

    g_assert_true (orm_session_execute (fixture->session,
                                        "DELETE FROM test_user", &error));
    g_assert_no_error (error);

    second = test_user_new_with_values ("Second", "second@example.com");
    orm_session_add (fixture->session, G_OBJECT (second));
    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);
    g_assert_cmpint (test_user_get_id (second), ==, test_user_get_id (first));

    /* The key names the object of the row that exists */
    pk = orm_value_new_integer (test_user_get_id (second));
    found = orm_session_get (fixture->session, TEST_TYPE_USER, pk, &error);
    g_assert_no_error (error);
    g_assert_true (found == G_OBJECT (second));
    g_clear_object (&found);

    /* Letting go of the stale one leaves the live one alone */
    orm_session_expunge (fixture->session, G_OBJECT (first));
    found = orm_session_get (fixture->session, TEST_TYPE_USER, pk, &error);
    g_assert_true (found == G_OBJECT (second));

    orm_session_expunge (fixture->session, G_OBJECT (second));
    g_assert_cmpint (orm_session_get_object_state (fixture->session, G_OBJECT (second)),
                     ==, ORM_OBJECT_TRANSIENT);
}

/* One object, one key; one key, one object */
static void
test_identity_map_replaces (void)
{
    g_autoptr(OrmIdentityMap) map = orm_identity_map_new ();
    g_autoptr(OrmValue) one = orm_value_new_integer (1);
    g_autoptr(OrmValue) two = orm_value_new_integer (2);
    g_autoptr(TestUser) a = test_user_new ();
    g_autoptr(TestUser) b = test_user_new ();

    orm_identity_map_add (map, TEST_TYPE_USER, one, G_OBJECT (a));
    orm_identity_map_add (map, TEST_TYPE_USER, one, G_OBJECT (a));
    g_assert_cmpuint (orm_identity_map_size (map), ==, 1);

    orm_identity_map_add (map, TEST_TYPE_USER, one, G_OBJECT (b));
    g_assert_cmpuint (orm_identity_map_size (map), ==, 1);
    g_assert_false (orm_identity_map_remove_object (map, G_OBJECT (a)));
    g_assert_true (orm_identity_map_get (map, TEST_TYPE_USER, one) == G_OBJECT (b));

    orm_identity_map_add (map, TEST_TYPE_USER, two, G_OBJECT (b));
    g_assert_cmpuint (orm_identity_map_size (map), ==, 1);
    g_assert_null (orm_identity_map_get (map, TEST_TYPE_USER, one));
    g_assert_true (orm_identity_map_remove_object (map, G_OBJECT (b)));
    g_assert_cmpuint (orm_identity_map_size (map), ==, 0);
}

/*
 * A database that cannot be read is not an empty one.  SQLite reports a
 * lock when the statement is stepped, and every reader took the failed
 * step for the end of the rows (VENTURE #1001).
 */
static void
test_session_locked_is_not_empty (void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmEngine) engine = NULL;
    g_autoptr(OrmConnection) conn = NULL;
    g_autoptr(OrmConnection) holder = NULL;
    g_autoptr(OrmSession) session = NULL;
    g_autoptr(OrmQuery) query = NULL;
    g_autoptr(OrmValue) pk = orm_value_new_integer (1);
    g_autoptr(OrmValue) absent = orm_value_new_integer (99);
    g_autoptr(GObject) held = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *url = NULL;

    dir = g_dir_make_tmp ("orm-session-XXXXXX", &error);
    g_assert_no_error (error);
    path = g_build_filename (dir, "test.db", NULL);
    url = g_strdup_printf ("sqlite://%s", path);

    engine = orm_engine_new (url, &error);
    g_assert_no_error (error);
    conn = orm_engine_connect (engine, &error);
    g_assert_no_error (error);
    holder = orm_engine_connect (engine, &error);
    g_assert_no_error (error);

    test_create_users_table (conn, NULL);
    test_insert_sample_users (conn, NULL);
    g_assert_true (orm_connection_execute (conn, "PRAGMA busy_timeout = 1", &error));

    session = orm_session_new_with_connection (conn);
    query = orm_session_query (session, TEST_TYPE_USER);
    g_assert_cmpint (orm_query_count (query, &error), ==, 3);
    held = orm_session_get (session, TEST_TYPE_USER, pk, &error);
    g_assert_nonnull (held);

    /* Absent is still absent, with no error */
    g_assert_null (orm_session_get (session, TEST_TYPE_USER, absent, &error));
    g_assert_no_error (error);

    g_assert_true (orm_connection_execute (holder, "BEGIN EXCLUSIVE", &error));
    g_assert_no_error (error);

    g_assert_null (orm_query_all (query, &error));
    g_assert_nonnull (error);
    g_clear_error (&error);

    g_assert_null (orm_query_first (query, &error));
    g_assert_nonnull (error);
    g_clear_error (&error);

    /* Its own error, not "no result found" written over it */
    g_assert_null (orm_query_one (query, &error));
    g_assert_nonnull (error);
    g_assert_false (g_error_matches (error, ORM_ERROR, ORM_ERROR_NOT_FOUND));
    g_clear_error (&error);

    g_assert_cmpint (orm_query_count (query, &error), ==, -1);
    g_assert_nonnull (error);
    g_clear_error (&error);

    g_assert_false (orm_query_exists (query, &error));
    g_assert_nonnull (error);
    g_clear_error (&error);

    g_assert_null (orm_session_get (session, TEST_TYPE_USER, absent, &error));
    g_assert_nonnull (error);
    g_clear_error (&error);

    g_assert_false (orm_session_refresh (session, held, &error));
    g_assert_nonnull (error);
    g_assert_false (g_error_matches (error, ORM_ERROR, ORM_ERROR_NOT_FOUND));
    g_clear_error (&error);

    /* The session is usable again once the lock is gone */
    g_assert_true (orm_connection_execute (holder, "ROLLBACK", &error));
    g_assert_cmpint (orm_query_count (query, &error), ==, 3);
    g_assert_no_error (error);

    orm_session_close (session);
    orm_connection_close (holder);
    g_unlink (path);
    g_rmdir (dir);
}

/* A read that fails after some rows returns no rows, not the first few */
static void
test_session_partial_read_fails (TestDbFixture *fixture,
                                 gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmQuery) query = NULL;

    (void) user_data;

    /* abs() of the smallest integer raises when that row is stepped to */
    g_assert_true (orm_connection_execute (fixture->connection,
        "CREATE VIEW test_user AS SELECT 1 AS id, 'a' AS name, 'a@x' AS email,"
        " 1 AS active, NULL AS created_at UNION ALL SELECT"
        " abs(-9223372036854775807 - 1), 'b', 'b@x', 1, NULL", &error));
    g_assert_no_error (error);

    query = orm_session_query (fixture->session, TEST_TYPE_USER);
    g_assert_null (orm_query_all (query, &error));
    g_assert_nonnull (error);
}

/* ============================================================================
 * The session's transaction (VENTURE #1001)
 *
 * No statement ever opened one, so each committed itself: a commit that
 * failed half way left the first half written, and rollback had nothing
 * to roll back.
 * ============================================================================ */

static void
test_session_commit_is_atomic (TestDbFixture *fixture,
                               gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmValue) pk = orm_value_new_integer (1);
    g_autoptr(GObject) held = NULL;
    g_autoptr(TestUser) one = NULL;
    g_autoptr(TestUser) two = NULL;
    g_autofree gchar *name = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);
    test_insert_sample_users (fixture->connection, NULL);

    held = orm_session_get (fixture->session, TEST_TYPE_USER, pk, &error);
    g_assert_no_error (error);
    test_user_set_name (TEST_USER (held), "Renamed");

    /* The same address twice: whichever goes second is refused */
    one = test_user_new_with_values ("One", "same@example.com");
    two = test_user_new_with_values ("Two", "same@example.com");
    orm_session_add (fixture->session, G_OBJECT (one));
    orm_session_add (fixture->session, G_OBJECT (two));

    g_assert_false (orm_session_commit (fixture->session, &error));
    g_assert_nonnull (error);
    g_clear_error (&error);

    /* Nothing written, no transaction left holding a lock, nothing lost */
    g_assert_cmpint (count_users (fixture->connection), ==, 3);
    g_assert_false (orm_connection_in_transaction (fixture->connection));
    g_assert_cmpint (orm_session_get_object_state (fixture->session, G_OBJECT (one)),
                     ==, ORM_OBJECT_PENDING);
    g_assert_cmpint (orm_session_get_object_state (fixture->session, G_OBJECT (two)),
                     ==, ORM_OBJECT_PENDING);
    g_assert_cmpint (test_user_get_id (one), ==, 0);
    g_assert_cmpint (test_user_get_id (two), ==, 0);
    g_assert_cmpint (orm_session_get_object_state (fixture->session, held),
                     ==, ORM_OBJECT_DIRTY);

    /* Put right, the same commit goes through whole */
    test_user_set_email (two, "two@example.com");
    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);
    g_assert_cmpint (count_users (fixture->connection), ==, 5);
    g_assert_false (orm_connection_in_transaction (fixture->connection));
    g_assert_cmpint (test_user_get_id (one), !=, test_user_get_id (two));
    name = read_name (fixture->connection, 1);
    g_assert_cmpstr (name, ==, "Renamed");
    g_assert_false (orm_session_is_dirty (fixture->session));
}

/* The reported case: a failed commit, then rollback */
static void
test_session_rollback_after_failed_commit (TestDbFixture *fixture,
                                           gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(TestUser) one = NULL;
    g_autoptr(TestUser) two = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);
    one = test_user_new_with_values ("One", "same@example.com");
    two = test_user_new_with_values ("Two", "same@example.com");
    orm_session_add (fixture->session, G_OBJECT (one));
    orm_session_add (fixture->session, G_OBJECT (two));

    g_assert_false (orm_session_commit (fixture->session, &error));
    g_clear_error (&error);
    orm_session_rollback (fixture->session);

    g_assert_cmpint (count_users (fixture->connection), ==, 0);
    g_assert_false (orm_session_is_dirty (fixture->session));
    g_assert_cmpint (orm_session_get_object_state (fixture->session, G_OBJECT (one)),
                     ==, ORM_OBJECT_TRANSIENT);
}

/* An insert, an update and a delete, flushed, all come back */
static void
test_session_rollback_after_flush (TestDbFixture *fixture,
                                   gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmValue) first = orm_value_new_integer (1);
    g_autoptr(OrmValue) second = orm_value_new_integer (2);
    g_autoptr(GObject) changed = NULL;
    g_autoptr(GObject) removed = NULL;
    g_autoptr(GObject) again = NULL;
    g_autoptr(TestUser) fresh = NULL;
    g_autofree gchar *name = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);
    test_insert_sample_users (fixture->connection, NULL);

    changed = orm_session_get (fixture->session, TEST_TYPE_USER, first, &error);
    removed = orm_session_get (fixture->session, TEST_TYPE_USER, second, &error);
    g_assert_no_error (error);

    test_user_set_name (TEST_USER (changed), "Renamed");
    orm_session_delete (fixture->session, removed);
    fresh = test_user_new_with_values ("Eve", "eve@example.com");
    orm_session_add (fixture->session, G_OBJECT (fresh));

    g_assert_true (orm_session_flush (fixture->session, &error));
    g_assert_no_error (error);
    g_assert_true (orm_connection_in_transaction (fixture->connection));
    g_assert_cmpint (test_user_get_id (fresh), >, 0);

    orm_session_rollback (fixture->session);

    g_assert_false (orm_connection_in_transaction (fixture->connection));
    g_assert_cmpint (count_users (fixture->connection), ==, 3);
    name = read_name (fixture->connection, 1);
    g_assert_cmpstr (name, ==, "Alice");

    g_assert_cmpstr (test_user_get_name (TEST_USER (changed)), ==, "Alice");
    g_assert_cmpint (orm_session_get_object_state (fixture->session, changed),
                     ==, ORM_OBJECT_PERSISTENT);
    g_assert_cmpint (orm_session_get_object_state (fixture->session, removed),
                     ==, ORM_OBJECT_PERSISTENT);
    g_assert_cmpint (orm_session_get_object_state (fixture->session, G_OBJECT (fresh)),
                     ==, ORM_OBJECT_TRANSIENT);
    g_assert_cmpint (test_user_get_id (fresh), ==, 0);

    /* The identity map has the deleted object's row again */
    again = orm_session_get (fixture->session, TEST_TYPE_USER, second, &error);
    g_assert_true (again == removed);
}

/*
 * What was asked for since the first flush counts when a later one fails:
 * a delete stays a delete, and an object added and deleted is gone.
 */
static void
test_session_failed_flush_keeps_intent (TestDbFixture *fixture,
                                        gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmValue) pk = orm_value_new_integer (1);
    g_autoptr(GObject) removed = NULL;
    g_autoptr(TestUser) fleeting = NULL;
    g_autoptr(TestUser) bad = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);
    test_insert_sample_users (fixture->connection, NULL);

    removed = orm_session_get (fixture->session, TEST_TYPE_USER, pk, &error);
    orm_session_delete (fixture->session, removed);
    fleeting = test_user_new_with_values ("Fay", "fay@example.com");
    orm_session_add (fixture->session, G_OBJECT (fleeting));
    g_assert_true (orm_session_flush (fixture->session, &error));
    g_assert_no_error (error);

    orm_session_delete (fixture->session, G_OBJECT (fleeting));
    bad = test_user_new_with_values ("Bad", "bob@example.com");
    orm_session_add (fixture->session, G_OBJECT (bad));
    g_assert_false (orm_session_commit (fixture->session, &error));
    g_assert_nonnull (error);
    g_clear_error (&error);

    g_assert_cmpint (count_users (fixture->connection), ==, 3);
    g_assert_cmpint (orm_session_get_object_state (fixture->session, removed),
                     ==, ORM_OBJECT_DELETED);
    g_assert_cmpint (orm_session_get_object_state (fixture->session, G_OBJECT (fleeting)),
                     ==, ORM_OBJECT_TRANSIENT);

    test_user_set_email (bad, "good@example.com");
    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);
    /* Three, less the deleted one, and the corrected one */
    g_assert_cmpint (count_users (fixture->connection), ==, 3);
}

/*
 * Deleted, flushed, added again and flushed: the object is wanted, and a
 * failure after that must not turn the first delete back on.
 */
static void
test_session_failed_flush_keeps_readded (TestDbFixture *fixture,
                                         gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmValue) pk = orm_value_new_integer (1);
    g_autoptr(GObject) back = NULL;
    g_autoptr(TestUser) bad = NULL;
    g_autofree gchar *name = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);
    test_insert_sample_users (fixture->connection, NULL);

    back = orm_session_get (fixture->session, TEST_TYPE_USER, pk, &error);
    orm_session_delete (fixture->session, back);
    g_assert_true (orm_session_flush (fixture->session, &error));
    test_user_set_name (TEST_USER (back), "Returned");
    orm_session_add (fixture->session, back);
    g_assert_true (orm_session_flush (fixture->session, &error));
    g_assert_no_error (error);
    g_assert_true (orm_session_is_dirty (fixture->session));

    bad = test_user_new_with_values ("Bad", "bob@example.com");
    orm_session_add (fixture->session, G_OBJECT (bad));
    g_assert_false (orm_session_commit (fixture->session, &error));
    g_assert_nonnull (error);
    g_clear_error (&error);

    /* Its row is still there under the first key, and it differs from it */
    g_assert_cmpint (orm_session_get_object_state (fixture->session, back),
                     ==, ORM_OBJECT_DIRTY);
    g_assert_cmpint (test_user_get_id (TEST_USER (back)), ==, 1);

    orm_session_expunge (fixture->session, G_OBJECT (bad));
    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);
    g_assert_false (orm_session_is_dirty (fixture->session));
    g_assert_cmpint (count_users (fixture->connection), ==, 3);
    name = read_name (fixture->connection, 1);
    g_assert_cmpstr (name, ==, "Returned");
}

/*
 * SQLite may roll a transaction back by itself.  What the session flushes
 * next must not commit statement by statement behind a failing COMMIT.
 */
static void
test_session_transaction_lost (TestDbFixture *fixture,
                               gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(TestUser) one = NULL;
    g_autoptr(TestUser) two = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);
    test_insert_sample_users (fixture->connection, NULL);

    one = test_user_new_with_values ("One", "one@example.com");
    orm_session_add (fixture->session, G_OBJECT (one));
    g_assert_true (orm_session_flush (fixture->session, &error));
    g_assert_no_error (error);

    /* Bob's address is taken */
    g_assert_false (orm_session_execute (fixture->session,
        "INSERT OR ROLLBACK INTO test_user (name, email) VALUES ('x', 'bob@example.com')",
        NULL));

    two = test_user_new_with_values ("Two", "two@example.com");
    orm_session_add (fixture->session, G_OBJECT (two));
    g_assert_false (orm_session_commit (fixture->session, &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_TRANSACTION_FAILED);
    g_clear_error (&error);
    g_assert_cmpint (count_users (fixture->connection), ==, 3);
    g_assert_false (orm_connection_in_transaction (fixture->connection));

    /* Both are pending, so the same commit now writes both, once */
    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);
    g_assert_cmpint (count_users (fixture->connection), ==, 5);
}

/* A flush without a commit is not kept by closing */
static void
test_session_close_drops_flushed (void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmEngine) engine = NULL;
    g_autoptr(OrmConnection) conn = NULL;
    g_autoptr(OrmConnection) reader = NULL;
    g_autoptr(OrmSession) session = NULL;
    g_autoptr(OrmSession) orphan = NULL;
    g_autoptr(TestUser) user = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *url = NULL;

    dir = g_dir_make_tmp ("orm-session-XXXXXX", &error);
    g_assert_no_error (error);
    path = g_build_filename (dir, "test.db", NULL);
    url = g_strdup_printf ("sqlite://%s", path);
    engine = orm_engine_new (url, &error);
    g_assert_no_error (error);
    conn = orm_engine_connect (engine, &error);
    reader = orm_engine_connect (engine, &error);
    g_assert_no_error (error);
    test_create_users_table (conn, NULL);

    session = orm_session_new_with_connection (conn);
    user = test_user_new_with_values ("Gil", "gil@example.com");
    orm_session_add (session, G_OBJECT (user));
    g_assert_true (orm_session_flush (session, &error));
    g_assert_no_error (error);
    orm_session_close (session);
    g_assert_cmpint (count_users (reader), ==, 0);
    /* Closing leaves the caller's object as it is */
    g_assert_cmpint (test_user_get_id (user), >, 0);

    /* Its connection closed first: the session has nothing left to undo */
    g_clear_object (&conn);
    conn = orm_engine_connect (engine, &error);
    g_assert_no_error (error);
    orphan = orm_session_new_with_connection (conn);
    test_user_set_id (user, 0);
    orm_session_add (orphan, G_OBJECT (user));
    g_assert_true (orm_session_flush (orphan, &error));
    g_assert_no_error (error);
    orm_connection_close (conn);
    g_clear_object (&conn);
    g_clear_object (&orphan);
    g_assert_cmpint (count_users (reader), ==, 0);

    orm_connection_close (reader);
    g_unlink (path);
    g_rmdir (dir);
}

/* The caller's transaction is the caller's to end, however it was begun */
static void
test_session_joins_open_transaction (TestDbFixture *fixture,
                                     gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmTransaction) transaction = NULL;
    g_autoptr(TestUser) one = NULL;
    g_autoptr(TestUser) two = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);

    transaction = orm_connection_begin_transaction (fixture->connection, &error);
    g_assert_no_error (error);
    one = test_user_new_with_values ("One", "one@example.com");
    orm_session_add (fixture->session, G_OBJECT (one));
    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);
    g_assert_true (orm_transaction_is_active (transaction));
    g_assert_true (orm_transaction_rollback (transaction, &error));
    g_assert_cmpint (count_users (fixture->connection), ==, 0);

    g_assert_true (orm_session_execute (fixture->session, "BEGIN", &error));
    two = test_user_new_with_values ("Two", "two@example.com");
    orm_session_add (fixture->session, G_OBJECT (two));
    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);
    g_assert_true (orm_session_execute (fixture->session, "COMMIT", &error));
    g_assert_no_error (error);
    g_assert_cmpint (count_users (fixture->connection), ==, 1);
}

/*
 * The whole session against a real server, when ORM_TEST_URL names a
 * PostgreSQL or MySQL database (skipped otherwise, so `make test` stays
 * hermetic).  Before VENTURE #903 no session statement could run on
 * PostgreSQL at all: every one was written with "?".
 */
static void
test_session_live_backend (void)
{
    const gchar *url = g_getenv ("ORM_TEST_URL");
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmEngine) engine = NULL;
    g_autoptr(OrmConnection) conn = NULL;
    g_autoptr(OrmSession) session = NULL;
    g_autoptr(TestUser) user = NULL;
    g_autoptr(OrmQuery) query = NULL;
    g_autoptr(OrmValue) who = orm_value_new_string ("Live");
    g_autoptr(GObject) found = NULL;
    const gchar *ddl;
    gint64 id;

    if (url == NULL || g_str_has_prefix (url, "sqlite"))
    {
        g_test_skip ("needs ORM_TEST_URL=postgresql://... or mysql://...");
        return;
    }

    engine = orm_engine_new (url, &error);
    g_assert_no_error (error);
    conn = orm_engine_connect (engine, &error);
    g_assert_no_error (error);

    ddl = orm_engine_get_dialect_type (engine) == ORM_DIALECT_POSTGRES
        ? "CREATE TABLE test_user (id SERIAL PRIMARY KEY, name TEXT NOT NULL,"
          " email TEXT UNIQUE, active BOOLEAN DEFAULT TRUE, created_at TIMESTAMPTZ)"
        : "CREATE TABLE test_user (id INT AUTO_INCREMENT PRIMARY KEY,"
          " name VARCHAR(255) NOT NULL, email VARCHAR(255) UNIQUE,"
          " active BOOLEAN DEFAULT TRUE, created_at DATETIME)";
    g_assert_true (orm_connection_execute (conn, "DROP TABLE IF EXISTS test_user", &error));
    g_assert_true (orm_connection_execute (conn, ddl, &error));
    g_assert_no_error (error);

    session = orm_session_new_with_connection (conn);

    /* INSERT, with the generated key read back */
    user = test_user_new_with_values ("Live", "live@example.com");
    orm_session_add (session, G_OBJECT (user));
    g_assert_true (orm_session_commit (session, &error));
    g_assert_no_error (error);
    id = test_user_get_id (user);
    g_assert_cmpint (id, >, 0);

    /* SELECT through OrmQuery: the same object, from the identity map */
    query = orm_session_query (session, TEST_TYPE_USER);
    orm_query_filter_by (query, "name", who);
    g_assert_cmpint (orm_query_count (query, &error), ==, 1);
    g_assert_no_error (error);
    found = orm_query_first (query, &error);
    g_assert_no_error (error);
    g_assert_true (found == G_OBJECT (user));

    /* UPDATE, then refresh to read it back */
    test_user_set_email (user, "moved@example.com");
    g_assert_true (orm_session_commit (session, &error));
    g_assert_no_error (error);
    g_assert_true (orm_session_refresh (session, G_OBJECT (user), &error));
    g_assert_no_error (error);
    g_assert_cmpstr (test_user_get_email (user), ==, "moved@example.com");

    /* DELETE */
    orm_session_delete (session, G_OBJECT (user));
    g_assert_true (orm_session_commit (session, &error));
    g_assert_no_error (error);
    g_assert_cmpint (orm_query_count (query, &error), ==, 0);
    g_assert_no_error (error);

    g_assert_true (orm_connection_execute (conn, "DROP TABLE test_user", &error));
}

/* ============================================================================
 * OrmSession State Tests
 * ============================================================================ */

static void
test_session_is_dirty (TestDbFixture *fixture,
                       gconstpointer  user_data)
{
    (void) user_data;

    g_assert_false (orm_session_is_dirty (fixture->session));

    g_autoptr(TestUser) user = test_user_new_with_values ("Alice", "alice@example.com");
    orm_session_add (fixture->session, G_OBJECT (user));

    g_assert_true (orm_session_is_dirty (fixture->session));
}

static void
test_session_transient_object (TestDbFixture *fixture,
                               gconstpointer  user_data)
{
    (void) user_data;

    g_autoptr(TestUser) user = test_user_new ();

    /* Untracked object should be transient */
    OrmObjectState state = orm_session_get_object_state (fixture->session, G_OBJECT (user));
    g_assert_cmpint (state, ==, ORM_OBJECT_TRANSIENT);
}

/* ============================================================================
 * OrmSession Persistence Tests
 * ============================================================================ */

static void
test_session_flush (TestDbFixture *fixture,
                    gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);

    g_autoptr(OrmMapper) mapper = orm_mapper_new_from_serializable (TEST_TYPE_USER);
    orm_session_register_mapper (fixture->session, mapper);

    g_autoptr(TestUser) user = test_user_new_with_values ("Alice", "alice@example.com");
    orm_session_add (fixture->session, G_OBJECT (user));

    gboolean result = orm_session_flush (fixture->session, &error);

    g_assert_no_error (error);
    g_assert_true (result);
}

static void
test_session_commit (TestDbFixture *fixture,
                     gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);

    g_autoptr(OrmMapper) mapper = orm_mapper_new_from_serializable (TEST_TYPE_USER);
    orm_session_register_mapper (fixture->session, mapper);

    g_autoptr(TestUser) user = test_user_new_with_values ("Alice", "alice@example.com");
    orm_session_add (fixture->session, G_OBJECT (user));

    gboolean result = orm_session_commit (fixture->session, &error);

    g_assert_no_error (error);
    g_assert_true (result);
    g_assert_false (orm_session_is_dirty (fixture->session));
}

static void
test_session_rollback (TestDbFixture *fixture,
                       gconstpointer  user_data)
{
    (void) user_data;

    g_autoptr(TestUser) user = test_user_new_with_values ("Alice", "alice@example.com");
    orm_session_add (fixture->session, G_OBJECT (user));

    g_assert_true (orm_session_is_dirty (fixture->session));

    orm_session_rollback (fixture->session);

    g_assert_false (orm_session_is_dirty (fixture->session));
}

/* ============================================================================
 * OrmSession Get Tests
 * ============================================================================ */

static void
test_session_get (TestDbFixture *fixture,
                  gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);
    test_insert_sample_users (fixture->connection, NULL);

    g_autoptr(OrmMapper) mapper = orm_mapper_new_from_serializable (TEST_TYPE_USER);
    orm_session_register_mapper (fixture->session, mapper);

    g_autoptr(OrmValue) pk = orm_value_new_integer (1);
    GObject *user = orm_session_get (fixture->session, TEST_TYPE_USER, pk, &error);

    g_assert_no_error (error);
    g_assert_nonnull (user);
    g_assert_true (TEST_IS_USER (user));

    g_object_unref (user);
}

static void
test_session_get_not_found (TestDbFixture *fixture,
                            gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    test_create_users_table (fixture->connection, NULL);

    g_autoptr(OrmMapper) mapper = orm_mapper_new_from_serializable (TEST_TYPE_USER);
    orm_session_register_mapper (fixture->session, mapper);

    g_autoptr(OrmValue) pk = orm_value_new_integer (999);
    GObject *user = orm_session_get (fixture->session, TEST_TYPE_USER, pk, &error);

    g_assert_null (user);
}

/* ============================================================================
 * OrmSession Execute Tests
 * ============================================================================ */

static void
test_session_execute (TestDbFixture *fixture,
                      gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;

    (void) user_data;

    gboolean result = orm_session_execute (fixture->session,
                                           "CREATE TABLE test (id INTEGER)",
                                           &error);

    g_assert_no_error (error);
    g_assert_true (result);
}

/* ============================================================================
 * OrmSession Close Tests
 * ============================================================================ */

static void
test_session_close (void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmEngine) engine = orm_engine_new ("sqlite:///:memory:", &error);
    g_assert_no_error (error);

    OrmSession *session = orm_session_new (engine);
    g_assert_nonnull (session);
    g_assert_false (orm_session_is_closed (session));

    orm_session_close (session);
    g_assert_true (orm_session_is_closed (session));

    g_object_unref (session);
}

/* ============================================================================
 * Properties that are not plain numbers and strings
 * ============================================================================ */

#define TEST_TYPE_TASK (test_task_get_type ())
G_DECLARE_FINAL_TYPE (TestTask, test_task, TEST, TASK, GObject)

/* An enum, flags, and a type that no column holds */
struct _TestTask
{
    GObject parent_instance;

    gint64            id;
    OrmObjectState    state;
    GBindingFlags     flags;
    gchar           **tags;
};

enum
{
    TASK_PROP_0,
    TASK_PROP_ID,
    TASK_PROP_STATE,
    TASK_PROP_FLAGS,
    TASK_PROP_TAGS,
    TASK_N_PROPS
};

/* Whether the class stores its state as a word rather than leave it be */
static gboolean task_state_as_word = FALSE;

static OrmValue *
test_task_serialize_property (OrmSerializable *serializable,
                              const gchar     *property_name,
                              const GValue    *value,
                              GParamSpec      *pspec)
{
    (void) serializable;
    (void) pspec;

    if (task_state_as_word && g_str_equal (property_name, "state"))
        return orm_value_new_string (g_value_get_enum (value) == ORM_OBJECT_DIRTY
                                         ? "dirty" : "other");

    return NULL;
}

static gboolean
test_task_deserialize_property (OrmSerializable *serializable,
                                const gchar     *property_name,
                                GValue          *value,
                                GParamSpec      *pspec,
                                OrmValue        *db_value)
{
    (void) serializable;
    (void) pspec;

    if (task_state_as_word && g_str_equal (property_name, "state"))
    {
        g_value_set_enum (value,
                          g_strcmp0 (orm_value_get_string (db_value), "dirty") == 0
                              ? ORM_OBJECT_DIRTY : ORM_OBJECT_TRANSIENT);
        return TRUE;
    }

    return FALSE;
}

static const gchar *
test_task_get_table_name (OrmSerializable *serializable)
{
    (void) serializable;
    return "test_task";
}

static const gchar *
test_task_get_primary_key (OrmSerializable *serializable)
{
    (void) serializable;
    return "id";
}

static void
test_task_serializable_init (OrmSerializableInterface *iface)
{
    iface->get_table_name = test_task_get_table_name;
    iface->get_primary_key = test_task_get_primary_key;
    iface->serialize_property = test_task_serialize_property;
    iface->deserialize_property = test_task_deserialize_property;
}

G_DEFINE_FINAL_TYPE_WITH_CODE (TestTask, test_task, G_TYPE_OBJECT,
                               G_IMPLEMENT_INTERFACE (ORM_TYPE_SERIALIZABLE,
                                                      test_task_serializable_init))

static void
test_task_get_property (GObject    *object,
                        guint       prop_id,
                        GValue     *value,
                        GParamSpec *pspec)
{
    TestTask *self = TEST_TASK (object);

    switch (prop_id)
    {
    case TASK_PROP_ID:
        g_value_set_int64 (value, self->id);
        break;
    case TASK_PROP_STATE:
        g_value_set_enum (value, self->state);
        break;
    case TASK_PROP_FLAGS:
        g_value_set_flags (value, self->flags);
        break;
    case TASK_PROP_TAGS:
        g_value_set_boxed (value, self->tags);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
        break;
    }
}

static void
test_task_set_property (GObject      *object,
                        guint         prop_id,
                        const GValue *value,
                        GParamSpec   *pspec)
{
    TestTask *self = TEST_TASK (object);

    switch (prop_id)
    {
    case TASK_PROP_ID:
        self->id = g_value_get_int64 (value);
        break;
    case TASK_PROP_STATE:
        self->state = g_value_get_enum (value);
        break;
    case TASK_PROP_FLAGS:
        self->flags = g_value_get_flags (value);
        break;
    case TASK_PROP_TAGS:
        g_strfreev (self->tags);
        self->tags = g_value_dup_boxed (value);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
        break;
    }
}

static void
test_task_finalize (GObject *object)
{
    g_strfreev (TEST_TASK (object)->tags);

    G_OBJECT_CLASS (test_task_parent_class)->finalize (object);
}

static void
test_task_class_init (TestTaskClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);
    GParamFlags   flags = G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS;

    object_class->finalize = test_task_finalize;
    object_class->get_property = test_task_get_property;
    object_class->set_property = test_task_set_property;

    g_object_class_install_property (object_class, TASK_PROP_ID,
        g_param_spec_int64 ("id", NULL, NULL, 0, G_MAXINT64, 0, flags));
    g_object_class_install_property (object_class, TASK_PROP_STATE,
        g_param_spec_enum ("state", NULL, NULL, ORM_TYPE_OBJECT_STATE,
                           ORM_OBJECT_TRANSIENT, flags));
    g_object_class_install_property (object_class, TASK_PROP_FLAGS,
        g_param_spec_flags ("flags", NULL, NULL, G_TYPE_BINDING_FLAGS,
                            G_BINDING_DEFAULT, flags));
    g_object_class_install_property (object_class, TASK_PROP_TAGS,
        g_param_spec_boxed ("tags", NULL, NULL, G_TYPE_STRV, flags));
}

static void
test_task_init (TestTask *self)
{
    (void) self;
}

/* The table, with a column for each property, and its mapper */
static void
setup_tasks (TestDbFixture *fixture)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmMapper) mapper = NULL;

    g_assert_true (orm_connection_execute (fixture->connection,
                                           "CREATE TABLE test_task ("
                                           "id INTEGER PRIMARY KEY, state, flags, tags)",
                                           &error));
    g_assert_no_error (error);
    mapper = orm_mapper_new_from_serializable (TEST_TYPE_TASK);
    orm_session_register_mapper (fixture->session, mapper);
}

/* The state and flags of the only row, read around the session */
static void
check_task_row (TestDbFixture *fixture,
                const gchar   *expected)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmResult) result = NULL;

    result = orm_connection_query (fixture->connection,
                                   "SELECT state || '/' || flags FROM test_task",
                                   &error);
    g_assert_no_error (error);
    g_assert_true (orm_result_next (result));
    g_assert_cmpstr (orm_row_get_string (orm_result_get_row (result), 0), ==, expected);
}

/*
 * Saves, changes and loads a task.  Enums and flags were written as NULL.
 * With @user_data the class stores the state as a word, and what it does
 * not handle is still the default's to store.
 */
static void
test_session_enum_properties (TestDbFixture *fixture,
                              gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(TestTask) task = g_object_new (TEST_TYPE_TASK, NULL);
    g_autoptr(OrmValue) key = orm_value_new_integer (1);
    GObject *loaded;

    task_state_as_word = GPOINTER_TO_INT (user_data);
    setup_tasks (fixture);

    g_object_set (task, "id", (gint64) 1, "state", ORM_OBJECT_PENDING,
                  "flags", G_BINDING_BIDIRECTIONAL, NULL);
    orm_session_add (fixture->session, G_OBJECT (task));
    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);
    check_task_row (fixture, task_state_as_word ? "other/1" : "1/1");

    /* A change to one is seen, and written */
    g_object_set (task, "state", ORM_OBJECT_DIRTY,
                  "flags", G_BINDING_SYNC_CREATE, NULL);
    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);
    check_task_row (fixture, task_state_as_word ? "dirty/2" : "3/2");

    orm_session_expunge (fixture->session, G_OBJECT (task));
    loaded = orm_session_get (fixture->session, TEST_TYPE_TASK, key, &error);
    g_assert_no_error (error);
    g_assert_nonnull (loaded);
    g_assert_true (loaded != G_OBJECT (task));
    g_assert_cmpint (TEST_TASK (loaded)->state, ==, ORM_OBJECT_DIRTY);
    g_assert_cmpint (TEST_TASK (loaded)->flags, ==, G_BINDING_SYNC_CREATE);
    g_object_unref (loaded);

    task_state_as_word = FALSE;
}

/* What cannot be stored is said, where a NULL was written in its place */
static void
test_session_unstorable_property (TestDbFixture *fixture,
                                  gconstpointer  user_data)
{
    static const gchar *tags[] = { "one", NULL };
    g_autoptr(GError) error = NULL;
    g_autoptr(TestTask) task = g_object_new (TEST_TYPE_TASK, NULL);

    (void) user_data;

    setup_tasks (fixture);

    g_object_set (task, "id", (gint64) 1, "tags", tags, NULL);
    orm_session_add (fixture->session, G_OBJECT (task));
    g_assert_false (orm_session_commit (fixture->session, &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_SERIALIZATION_FAILED);
    g_assert_nonnull (strstr (error->message, "\"tags\""));
    g_clear_error (&error);
    orm_session_rollback (fixture->session);

    /* An empty one is a NULL, and no error */
    g_object_set (task, "tags", NULL, NULL);
    orm_session_add (fixture->session, G_OBJECT (task));
    g_assert_true (orm_session_commit (fixture->session, &error));
    g_assert_no_error (error);
}

/* The column a mapper gives an enum is a number's */
static void
test_mapper_enum_column_type (void)
{
    g_autoptr(OrmMapper) mapper = orm_mapper_new_from_serializable (TEST_TYPE_TASK);
    GList *l;
    guint found = 0;

    for (l = orm_mapper_get_properties (mapper); l != NULL; l = l->next)
    {
        OrmProperty *prop = ORM_PROPERTY (l->data);
        const gchar *name = orm_property_get_property_name (prop);

        if (!g_str_equal (name, "state") && !g_str_equal (name, "flags"))
            continue;

        g_assert_true (ORM_IS_INTEGER (orm_property_get_sql_type (prop)));
        found++;
    }

    g_assert_cmpuint (found, ==, 2);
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
    TEST_ADD_FIXTURE ("/session/new", test_session_new);
    TEST_ADD_FIXTURE ("/session/get-connection", test_session_get_connection);
    TEST_ADD_FIXTURE ("/session/register-mapper", test_session_register_mapper);
    TEST_ADD_FIXTURE ("/session/get-mapper-unregistered", test_session_get_mapper_unregistered);

    /* Add/Delete tests */
    TEST_ADD_FIXTURE ("/session/add", test_session_add);
    TEST_ADD_FIXTURE ("/session/add-all", test_session_add_all);
    TEST_ADD_FIXTURE ("/session/delete", test_session_delete);
    TEST_ADD_FIXTURE ("/session/delete-unheld-object", test_session_delete_unheld_object);
    TEST_ADD_FIXTURE ("/session/delete-without-key", test_session_delete_without_key);
    TEST_ADD_FIXTURE ("/session/expunge", test_session_expunge);

    /* State tests */
    TEST_ADD_FIXTURE ("/session/is-dirty", test_session_is_dirty);
    TEST_ADD_FIXTURE ("/session/transient-object", test_session_transient_object);

    /* Persistence tests */
    TEST_ADD_FIXTURE ("/session/flush", test_session_flush);
    TEST_ADD_FIXTURE ("/session/commit", test_session_commit);
    TEST_ADD_FIXTURE ("/session/rollback", test_session_rollback);

    /* Get tests */
    TEST_ADD_FIXTURE ("/session/get", test_session_get);
    TEST_ADD_FIXTURE ("/session/get-not-found", test_session_get_not_found);

    /* UPDATE tests */
    TEST_ADD_FIXTURE ("/session/update-after-get", test_session_update_after_get);
    TEST_ADD_FIXTURE ("/session/update-query-result", test_session_update_query_result);
    TEST_ADD_FIXTURE ("/session/update-after-insert", test_session_update_after_insert);
    TEST_ADD_FIXTURE ("/session/update-row-gone", test_session_update_row_gone);
    TEST_ADD_FIXTURE ("/session/rollback-restores", test_session_rollback_restores);

    /* Identity tests */
    TEST_ADD_FIXTURE ("/session/reused-key", test_session_reused_key);
    g_test_add_func ("/session/identity-map-replaces", test_identity_map_replaces);

    /* Read failures */
    g_test_add_func ("/session/locked-is-not-empty", test_session_locked_is_not_empty);
    TEST_ADD_FIXTURE ("/session/partial-read-fails", test_session_partial_read_fails);

    /* Transaction tests */
    TEST_ADD_FIXTURE ("/session/commit-is-atomic", test_session_commit_is_atomic);
    TEST_ADD_FIXTURE ("/session/rollback-after-failed-commit", test_session_rollback_after_failed_commit);
    TEST_ADD_FIXTURE ("/session/rollback-after-flush", test_session_rollback_after_flush);
    TEST_ADD_FIXTURE ("/session/failed-flush-keeps-intent", test_session_failed_flush_keeps_intent);
    TEST_ADD_FIXTURE ("/session/failed-flush-keeps-readded", test_session_failed_flush_keeps_readded);
    TEST_ADD_FIXTURE ("/session/transaction-lost", test_session_transaction_lost);
    g_test_add_func ("/session/close-drops-flushed", test_session_close_drops_flushed);
    TEST_ADD_FIXTURE ("/session/joins-open-transaction", test_session_joins_open_transaction);

    /* Execute tests */
    TEST_ADD_FIXTURE ("/session/execute", test_session_execute);

    /* Enum, flags and unsupported properties */
    TEST_ADD_FIXTURE ("/session/enum-properties", test_session_enum_properties);
    g_test_add ("/session/custom-serializer", TestDbFixture, GINT_TO_POINTER (TRUE),
                test_db_fixture_setup, test_session_enum_properties,
                test_db_fixture_teardown);
    TEST_ADD_FIXTURE ("/session/unstorable-property", test_session_unstorable_property);
    g_test_add_func ("/session/mapper-enum-column", test_mapper_enum_column_type);

    /* Close tests */
    g_test_add_func ("/session/close", test_session_close);

    /* Live backend (ORM_TEST_URL) */
    g_test_add_func ("/session/live-backend", test_session_live_backend);

    return g_test_run ();
}
