/* test-reconnect.c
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
 * A session the server ended, and the one put in its place.
 *
 * pg_terminate_backend() from a second connection does to one session what
 * a restart does to all of them.  Set ORM_TEST_URL to a PostgreSQL URL to
 * run those cases; without it they are skipped.
 */

#include <glib.h>
#include "../src/orm.h"

typedef struct
{
    OrmEngine     *engine;
    OrmConnection *connection;
    OrmConnection *other;
} Fixture;

static void
fixture_setup (Fixture       *f,
               gconstpointer  data)
{
    g_autoptr(GError)  error = NULL;
    const gchar       *url = g_getenv ("ORM_TEST_URL");

    if (url == NULL || !g_str_has_prefix (url, "postgres"))
        return;

    f->engine = orm_engine_new (url, &error);
    g_assert_no_error (error);
    f->connection = orm_engine_connect (f->engine, &error);
    g_assert_no_error (error);
    f->other = orm_engine_connect (f->engine, &error);
    g_assert_no_error (error);
    g_assert_true (orm_connection_execute (f->other,
        "DROP TABLE IF EXISTS reconnect_t; CREATE TABLE reconnect_t (id INTEGER)", &error));
    g_assert_no_error (error);
}

static void
fixture_teardown (Fixture       *f,
                  gconstpointer  data)
{
    if (f->other != NULL)
        orm_connection_execute (f->other, "DROP TABLE IF EXISTS reconnect_t", NULL);
    g_clear_object (&f->connection);
    g_clear_object (&f->other);
    g_clear_object (&f->engine);
}

static gint64
number (OrmConnection *connection,
        const gchar   *sql)
{
    g_autoptr(GError)    error = NULL;
    g_autoptr(OrmResult) result = orm_connection_query (connection, sql, &error);

    g_assert_no_error (error);
    g_assert_true (orm_result_next (result));
    return orm_row_get_integer (orm_result_get_row (result), 0);
}

/* Ends @f->connection's session from outside and waits until it is gone. */
static void
cut (Fixture *f)
{
    gint64             pid = number (f->connection, "SELECT pg_backend_pid()");
    g_autofree gchar  *kill = g_strdup_printf ("SELECT CASE WHEN pg_terminate_backend(%"
                                               G_GINT64_FORMAT ", 5000) THEN 1 ELSE 0 END", pid);

    g_assert_cmpint (number (f->other, kill), ==, 1);
}

static void
test_idle_is_seen (Fixture       *f,
                   gconstpointer  data)
{
    g_autoptr(GError)    error = NULL;
    g_autoptr(OrmResult) kept = NULL;
    gint64               before;

    if (f->engine == NULL)
    {
        g_test_skip ("ORM_TEST_URL is not a PostgreSQL URL");
        return;
    }

    g_assert_true (orm_connection_is_alive (f->connection));
    kept = orm_connection_query (f->connection, "SELECT 7", &error);
    g_assert_no_error (error);
    g_assert_true (orm_result_buffer (kept, &error));
    before = number (f->connection, "SELECT pg_backend_pid()");

    cut (f);
    g_assert_false (orm_connection_is_alive (f->connection));
    g_assert_false (orm_connection_is_alive (f->connection));

    g_assert_true (orm_connection_reconnect (f->connection, &error));
    g_assert_no_error (error);
    g_assert_true (orm_connection_is_alive (f->connection));
    g_assert_cmpint (orm_connection_get_state (f->connection), ==, ORM_CONNECTION_IDLE);
    g_assert_cmpint (number (f->connection, "SELECT pg_backend_pid()"), !=, before);

    /* A result already in memory needs no session. */
    g_assert_true (orm_result_next (kept));
    g_assert_cmpint (orm_row_get_integer (orm_result_get_row (kept), 0), ==, 7);
}

static void
test_transaction_is_not_carried_over (Fixture       *f,
                                      gconstpointer  data)
{
    g_autoptr(GError)         error = NULL;
    g_autoptr(OrmTransaction) lost = NULL;
    g_autoptr(OrmTransaction) next = NULL;

    if (f->engine == NULL)
    {
        g_test_skip ("ORM_TEST_URL is not a PostgreSQL URL");
        return;
    }

    lost = orm_connection_begin_transaction (f->connection, &error);
    g_assert_no_error (error);
    g_assert_true (orm_connection_execute (f->connection, "INSERT INTO reconnect_t VALUES (1)", &error));
    cut (f);

    /* The failure says the session is gone, not that the SQL was wrong. */
    g_assert_false (orm_connection_execute (f->connection, "INSERT INTO reconnect_t VALUES (2)", &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_CONNECTION);
    g_clear_error (&error);
    g_assert_cmpint (orm_connection_get_state (f->connection), ==, ORM_CONNECTION_CLOSED);
    g_assert_false (orm_transaction_commit (lost, &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_CONNECTION);
    g_clear_error (&error);
    g_assert_false (orm_transaction_is_active (lost));

    g_assert_true (orm_connection_reconnect (f->connection, &error));
    g_assert_no_error (error);
    g_assert_false (orm_connection_in_transaction (f->connection));
    g_assert_cmpint (number (f->connection, "SELECT count(*) FROM reconnect_t"), ==, 0);

    next = orm_connection_begin_transaction (f->connection, &error);
    g_assert_no_error (error);
    g_assert_true (orm_connection_execute (f->connection, "INSERT INTO reconnect_t VALUES (3)", &error));
    g_assert_true (orm_transaction_commit (next, &error));
    g_assert_no_error (error);
    g_assert_cmpint (number (f->other, "SELECT count(*) FROM reconnect_t"), ==, 1);

    /* What the server refuses is still an error of the statement. */
    g_assert_false (orm_connection_execute (f->connection, "NOT SQL", &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_EXECUTE);
    g_assert_true (orm_connection_is_alive (f->connection));
}

static void
test_prepared_again (Fixture       *f,
                     gconstpointer  data)
{
    g_autoptr(GError)    error = NULL;
    g_autoptr(OrmResult) first = NULL;
    g_autoptr(OrmResult) second = NULL;

    if (f->engine == NULL)
    {
        g_test_skip ("ORM_TEST_URL is not a PostgreSQL URL");
        return;
    }

    first = orm_connection_query_prepared (f->connection, "SELECT 1", NULL, &error);
    g_assert_no_error (error);
    cut (f);
    g_assert_true (orm_connection_reconnect (f->connection, &error));
    second = orm_connection_query_prepared (f->connection, "SELECT 1", NULL, &error);
    g_assert_no_error (error);
    g_assert_nonnull (second);
}

/* A backend without a server is always there. */
static void
test_sqlite (void)
{
    g_autoptr(GError)        error = NULL;
    g_autoptr(OrmEngine)     engine = orm_engine_new ("sqlite:///:memory:", &error);
    g_autoptr(OrmConnection) connection = NULL;

    g_assert_no_error (error);
    connection = orm_engine_connect (engine, &error);
    g_assert_no_error (error);
    g_assert_true (orm_connection_is_alive (connection));
    g_assert_false (orm_connection_execute (connection, "NOT SQL", NULL));
    g_assert_true (orm_connection_is_alive (connection));
    orm_connection_close (connection);
    g_assert_false (orm_connection_is_alive (connection));
}

int
main (int    argc,
      char **argv)
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/reconnect/sqlite", test_sqlite);
    g_test_add ("/reconnect/idle-is-seen", Fixture, NULL, fixture_setup,
                test_idle_is_seen, fixture_teardown);
    g_test_add ("/reconnect/transaction-is-not-carried-over", Fixture, NULL, fixture_setup,
                test_transaction_is_not_carried_over, fixture_teardown);
    g_test_add ("/reconnect/prepared-again", Fixture, NULL, fixture_setup,
                test_prepared_again, fixture_teardown);

    return g_test_run ();
}
