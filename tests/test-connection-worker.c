/* test-connection-worker.c
 *
 * Copyright 2026 Zach Podbielniak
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
 * The API that keeps a caller's thread off the database entirely:
 * buffered queries, transactions sent from the worker, caller code run on
 * the worker, and SQLite URIs so several connections share one in-memory
 * database.
 *
 * Most tests run three times: on a SQLite file, on a private SQLite
 * ":memory:" database, and on PostgreSQL when ORM_TEST_URL names one
 * (skipped otherwise).  SQL in those tests carries no parameters, because
 * the placeholder syntax differs between the backends.
 *
 * Several tests hold the worker with a "gate": a run_async() function
 * that blocks until the test lets it go.  That makes "still queued" and
 * "the worker is busy" states the test can rely on rather than race for,
 * and it is how "reading a buffered result never waits for the worker"
 * is shown: the worker is held while the result is read.
 */

#include <glib.h>
#include <glib-object.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <unistd.h>

#include "test-fixtures.h"

#define WORKER_TIMEOUT_SECONDS (30)

typedef enum
{
    BACKEND_SQLITE_FILE,
    BACKEND_SQLITE_MEMORY,
    BACKEND_POSTGRES
} Backend;

static const Backend backend_file = BACKEND_SQLITE_FILE;
static const Backend backend_memory = BACKEND_SQLITE_MEMORY;
static const Backend backend_postgres = BACKEND_POSTGRES;

/*
 * Holds a connection's worker: wait_started() returns once the worker is
 * inside the gate, and release() lets it out.
 */
typedef struct
{
    GMutex   lock;
    GCond    cond;
    gboolean started;
    gboolean released;
} Gate;

typedef struct
{
    Backend        backend;
    gchar         *dir;          /* SQLite file backend only */
    gchar         *url;
    gchar         *table;
    OrmEngine     *engine;
    OrmConnection *connection;
    GMainLoop     *loop;
    GThread       *main_thread;
    guint          timeout_id;
    gboolean       timed_out;

    /* Answers the callbacks leave for the test body */
    GAsyncResult  *results[8];
    guint          n_results;
    guint          wanted;
} Fixture;

/* ------------------------------------------------------------------ */
/* Plumbing                                                           */
/* ------------------------------------------------------------------ */

static void
gate_init (Gate *gate)
{
    g_mutex_init (&gate->lock);
    g_cond_init (&gate->cond);
    gate->started = FALSE;
    gate->released = FALSE;
}

static void
gate_clear (Gate *gate)
{
    g_mutex_clear (&gate->lock);
    g_cond_clear (&gate->cond);
}

static gboolean
gate_func (OrmConnection  *connection,
           gpointer        user_data,
           GCancellable   *cancellable,
           GError        **error)
{
    Gate *gate = (Gate *) user_data;

    g_mutex_lock (&gate->lock);
    gate->started = TRUE;
    g_cond_broadcast (&gate->cond);
    while (!gate->released)
        g_cond_wait (&gate->cond, &gate->lock);
    g_mutex_unlock (&gate->lock);

    return TRUE;
}

static void
gate_wait_started (Gate *gate)
{
    gint64 deadline;

    deadline = g_get_monotonic_time () + WORKER_TIMEOUT_SECONDS * G_TIME_SPAN_SECOND;

    g_mutex_lock (&gate->lock);
    while (!gate->started)
        g_assert_true (g_cond_wait_until (&gate->cond, &gate->lock, deadline));
    g_mutex_unlock (&gate->lock);
}

static void
gate_release (Gate *gate)
{
    g_mutex_lock (&gate->lock);
    gate->released = TRUE;
    g_cond_broadcast (&gate->cond);
    g_mutex_unlock (&gate->lock);
}

/*
 * Opens @url, or skips the test (returning NULL) when the backend is not
 * available in this run.
 */
static gchar *
backend_url (Backend   backend,
             gchar   **dir)
{
    const gchar *env;

    *dir = NULL;

    switch (backend)
    {
    case BACKEND_SQLITE_FILE:
        *dir = g_dir_make_tmp ("orm-worker-XXXXXX", NULL);
        g_assert_nonnull (*dir);
        return g_strdup_printf ("sqlite://%s/test.db", *dir);
    case BACKEND_SQLITE_MEMORY:
        return g_strdup ("sqlite:///:memory:");
    case BACKEND_POSTGRES:
    default:
        env = g_getenv ("ORM_TEST_URL");
        if (env == NULL || !g_str_has_prefix (env, "postgres"))
            return NULL;
        return g_strdup (env);
    }
}

static void
fixture_exec (Fixture     *fixture,
              const gchar *sql)
{
    g_autoptr(GError) error = NULL;

    g_assert_true (orm_connection_execute (fixture->connection, sql, &error));
    g_assert_no_error (error);
}

static void
fixture_setup (Fixture       *fixture,
               gconstpointer  data)
{
    g_autoptr(GError)  error = NULL;
    g_autofree gchar  *sql = NULL;

    memset (fixture, 0, sizeof (*fixture));
    fixture->backend = *(const Backend *) data;
    fixture->url = backend_url (fixture->backend, &fixture->dir);
    fixture->loop = g_main_loop_new (NULL, FALSE);
    fixture->main_thread = g_thread_self ();

    if (fixture->url == NULL)
        return;

    fixture->engine = orm_engine_new (fixture->url, &error);
    g_assert_no_error (error);
    fixture->connection = orm_engine_connect (fixture->engine, &error);
    g_assert_no_error (error);

    /* Unique per process, so parallel PostgreSQL runs do not collide */
    fixture->table = g_strdup_printf ("worker_t%d", (gint) getpid ());

    sql = g_strdup_printf ("DROP TABLE IF EXISTS %s", fixture->table);
    fixture_exec (fixture, sql);
    g_clear_pointer (&sql, g_free);

    sql = g_strdup_printf ("CREATE TABLE %s (id INTEGER PRIMARY KEY, label TEXT)",
                           fixture->table);
    fixture_exec (fixture, sql);
    g_clear_pointer (&sql, g_free);

    sql = g_strdup_printf ("INSERT INTO %s (id, label) VALUES "
                           "(1, 'one'), (2, 'two'), (3, 'three')",
                           fixture->table);
    fixture_exec (fixture, sql);
}

static void
fixture_teardown (Fixture       *fixture,
                  gconstpointer  data)
{
    guint i;

    for (i = 0; i < G_N_ELEMENTS (fixture->results); i++)
        g_clear_object (&fixture->results[i]);

    if (fixture->connection != NULL &&
        orm_connection_is_open (fixture->connection) &&
        fixture->backend == BACKEND_POSTGRES)
    {
        g_autofree gchar *sql = g_strdup_printf ("DROP TABLE IF EXISTS %s",
                                                 fixture->table);

        orm_connection_execute (fixture->connection, sql, NULL);
    }

    g_clear_object (&fixture->connection);
    g_clear_object (&fixture->engine);
    g_clear_pointer (&fixture->loop, g_main_loop_unref);

    if (fixture->dir != NULL)
    {
        g_autofree gchar *db = g_build_filename (fixture->dir, "test.db", NULL);

        g_unlink (db);
        g_rmdir (fixture->dir);
    }

    g_clear_pointer (&fixture->dir, g_free);
    g_clear_pointer (&fixture->url, g_free);
    g_clear_pointer (&fixture->table, g_free);
}

/* TRUE, after marking the test skipped, when the backend is missing */
static gboolean
fixture_skipped (Fixture *fixture)
{
    if (fixture->url != NULL)
        return FALSE;

    g_test_skip ("needs ORM_TEST_URL=postgresql://...");
    return TRUE;
}

static gboolean
on_timeout (gpointer data)
{
    Fixture *fixture = (Fixture *) data;

    fixture->timeout_id = 0;
    fixture->timed_out = TRUE;
    g_main_loop_quit (fixture->loop);

    return G_SOURCE_REMOVE;
}

/*
 * Every callback lands here: keeps the result, checks it arrived on the
 * main thread, and stops the loop once the test has as many as it wants.
 */
static void
on_ready (GObject      *source,
          GAsyncResult *result,
          gpointer      user_data)
{
    Fixture *fixture = (Fixture *) user_data;

    g_assert_true (g_thread_self () == fixture->main_thread);
    g_assert_cmpuint (fixture->n_results, <, G_N_ELEMENTS (fixture->results));

    fixture->results[fixture->n_results++] = g_object_ref (result);

    if (fixture->n_results >= fixture->wanted)
        g_main_loop_quit (fixture->loop);
}

/* Runs the loop until @n callbacks in total have arrived */
static void
fixture_wait (Fixture *fixture,
              guint    n)
{
    fixture->wanted = n;
    if (fixture->n_results >= n)
        return;

    fixture->timed_out = FALSE;
    fixture->timeout_id = g_timeout_add_seconds (WORKER_TIMEOUT_SECONDS,
                                                 on_timeout, fixture);
    g_main_loop_run (fixture->loop);

    if (fixture->timeout_id != 0)
    {
        g_source_remove (fixture->timeout_id);
        fixture->timeout_id = 0;
    }

    g_assert_false (fixture->timed_out);
    g_assert_cmpuint (fixture->n_results, >=, n);
}

/* COUNT(*) of the fixture table, read synchronously */
static gint64
fixture_count (Fixture       *fixture,
               OrmConnection *connection)
{
    g_autofree gchar     *sql = NULL;
    g_autoptr(GError)     error = NULL;
    g_autoptr(OrmResult)  result = NULL;
    g_autoptr(OrmValue)   scalar = NULL;

    sql = g_strdup_printf ("SELECT CAST(COUNT(*) AS INTEGER) FROM %s", fixture->table);
    result = orm_connection_query (connection, sql, &error);
    g_assert_no_error (error);
    scalar = orm_result_get_scalar (result);
    g_assert_nonnull (scalar);

    return orm_value_get_integer (scalar);
}

/* Reads every label of a result, in order, joined by commas */
static gchar *
result_labels (OrmResult *result)
{
    GString *labels = g_string_new (NULL);

    while (orm_result_next (result))
    {
        if (labels->len > 0)
            g_string_append_c (labels, ',');
        g_string_append (labels, orm_row_get_string (orm_result_get_row (result), 1));
    }

    return g_string_free (labels, FALSE);
}

/* ------------------------------------------------------------------ */
/* 1. Buffered queries                                                */
/* ------------------------------------------------------------------ */

static gpointer
read_labels_thread (gpointer data)
{
    return result_labels (ORM_RESULT (data));
}

/*
 * The result comes back buffered, and is read -- on the main thread for
 * the column metadata and on another thread for the rows -- while the
 * worker is held.  A result that still needed the worker would hang
 * here, and the timeout below would fail the test.
 */
static void
test_buffered_reads_without_worker (Fixture       *fixture,
                                    gconstpointer  data)
{
    g_autoptr(OrmResult)  result = NULL;
    g_autoptr(GError)     error = NULL;
    g_autofree gchar     *sql = NULL;
    g_autofree gchar     *labels = NULL;
    GThread              *reader;
    Gate                  gate;

    if (fixture_skipped (fixture))
        return;

    gate_init (&gate);

    sql = g_strdup_printf ("SELECT id, label FROM %s ORDER BY id", fixture->table);
    orm_connection_query_buffered_async (fixture->connection, sql, NULL, NULL,
                                         on_ready, fixture);
    orm_connection_run_async (fixture->connection, gate_func, &gate, NULL, NULL,
                              on_ready, fixture);

    fixture_wait (fixture, 1);
    gate_wait_started (&gate);

    result = orm_connection_query_buffered_finish (fixture->connection,
                                                   fixture->results[0], &error);
    g_assert_no_error (error);
    g_assert_nonnull (result);
    g_assert_true (orm_result_is_buffered (result));

    /* The worker is inside the gate: nothing below may need it */
    g_assert_cmpint (orm_result_get_column_count (result), ==, 2);
    g_assert_cmpstr (orm_result_get_column_name (result, 1), ==, "label");

    reader = g_thread_new ("reader", read_labels_thread, result);
    labels = (gchar *) g_thread_join (reader);
    g_assert_cmpstr (labels, ==, "one,two,three");

    gate_release (&gate);
    fixture_wait (fixture, 2);
    g_assert_true (orm_connection_run_finish (fixture->connection,
                                              fixture->results[1], &error));
    g_assert_no_error (error);

    gate_clear (&gate);
}

static void
test_buffered_error (Fixture       *fixture,
                     gconstpointer  data)
{
    g_autoptr(OrmResult) result = NULL;
    g_autoptr(GError)    error = NULL;

    if (fixture_skipped (fixture))
        return;

    orm_connection_query_buffered_async (fixture->connection,
                                         "SELECT * FROM no_such_table_here",
                                         NULL, NULL, on_ready, fixture);
    fixture_wait (fixture, 1);

    result = orm_connection_query_buffered_finish (fixture->connection,
                                                   fixture->results[0], &error);
    g_assert_null (result);
    g_assert_nonnull (error);

    /* The connection is still usable afterwards */
    g_assert_cmpint (fixture_count (fixture, fixture->connection), ==, 3);
}

/* A query cancelled while queued does not run */
static void
test_buffered_cancel_queued (Fixture       *fixture,
                             gconstpointer  data)
{
    g_autoptr(GCancellable) cancellable = g_cancellable_new ();
    g_autoptr(OrmResult)    result = NULL;
    g_autoptr(GError)       error = NULL;
    g_autofree gchar       *sql = NULL;
    Gate                    gate;

    if (fixture_skipped (fixture))
        return;

    gate_init (&gate);

    orm_connection_run_async (fixture->connection, gate_func, &gate, NULL, NULL,
                              on_ready, fixture);
    gate_wait_started (&gate);

    sql = g_strdup_printf ("DELETE FROM %s RETURNING id", fixture->table);
    orm_connection_query_buffered_async (fixture->connection, sql, NULL,
                                         cancellable, on_ready, fixture);
    g_cancellable_cancel (cancellable);
    gate_release (&gate);

    fixture_wait (fixture, 2);

    result = orm_connection_query_buffered_finish (fixture->connection,
                                                   fixture->results[1], &error);
    g_assert_null (result);
    g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

    /* Nothing was deleted */
    g_assert_cmpint (fixture_count (fixture, fixture->connection), ==, 3);

    gate_clear (&gate);
}

/* Parameters are copied before the call returns (SQLite placeholders) */
static void
test_buffered_params_copied (void)
{
    g_autoptr(OrmEngine)     engine = NULL;
    g_autoptr(OrmConnection) connection = NULL;
    g_autoptr(GMainLoop)     loop = g_main_loop_new (NULL, FALSE);
    g_autoptr(OrmResult)     result = NULL;
    g_autoptr(GError)        error = NULL;
    g_autoptr(OrmValue)      scalar = NULL;
    Fixture                  fixture;
    GList                   *params = NULL;

    engine = orm_engine_new ("sqlite:///:memory:", &error);
    g_assert_no_error (error);
    connection = orm_engine_connect (engine, &error);
    g_assert_no_error (error);

    memset (&fixture, 0, sizeof (fixture));
    fixture.loop = loop;
    fixture.main_thread = g_thread_self ();

    params = g_list_append (params, orm_value_new_integer (21));
    orm_connection_query_buffered_async (connection, "SELECT ? * 2", params,
                                         NULL, on_ready, &fixture);
    g_list_free_full (params, (GDestroyNotify) orm_value_free);

    fixture_wait (&fixture, 1);
    result = orm_connection_query_buffered_finish (connection, fixture.results[0],
                                                   &error);
    g_assert_no_error (error);
    scalar = orm_result_get_scalar (result);
    g_assert_cmpint (orm_value_get_integer (scalar), ==, 42);

    g_clear_object (&fixture.results[0]);
}

/* orm_result_buffer() on a result read part-way, then twice, then closed */
static void
test_result_buffer_sync (Fixture       *fixture,
                         gconstpointer  data)
{
    g_autoptr(OrmResult)  result = NULL;
    g_autoptr(OrmResult)  closed = NULL;
    g_autoptr(GError)     error = NULL;
    g_autofree gchar     *sql = NULL;
    g_autofree gchar     *rest = NULL;

    if (fixture_skipped (fixture))
        return;

    sql = g_strdup_printf ("SELECT id, label FROM %s ORDER BY id", fixture->table);
    result = orm_connection_query (fixture->connection, sql, &error);
    g_assert_no_error (error);
    g_assert_false (orm_result_is_buffered (result));

    g_assert_true (orm_result_next (result));
    g_assert_true (orm_result_buffer (result, &error));
    g_assert_no_error (error);
    g_assert_true (orm_result_is_buffered (result));

    /* The current row stays; the rest are the remaining two */
    g_assert_cmpstr (orm_row_get_string (orm_result_get_row (result), 1), ==, "one");
    g_assert_true (orm_result_buffer (result, &error));
    g_assert_no_error (error);
    rest = result_labels (result);
    g_assert_cmpstr (rest, ==, "two,three");

    closed = orm_connection_query (fixture->connection, sql, &error);
    g_assert_no_error (error);
    orm_result_close (closed);
    g_assert_false (orm_result_buffer (closed, &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_INVALID_OPERATION);
}

/* ------------------------------------------------------------------ */
/* 2. Transactions sent from the worker                               */
/* ------------------------------------------------------------------ */

static OrmTransaction *
begin_async (Fixture *fixture,
             guint    index)
{
    OrmTransaction    *transaction;
    g_autoptr(GError)  error = NULL;

    orm_connection_begin_transaction_async (fixture->connection, NULL,
                                            on_ready, fixture);
    fixture_wait (fixture, index + 1);

    transaction = orm_connection_begin_transaction_finish (fixture->connection,
                                                           fixture->results[index],
                                                           &error);
    g_assert_no_error (error);
    g_assert_nonnull (transaction);

    return transaction;
}

static void
test_txn_commit (Fixture       *fixture,
                 gconstpointer  data)
{
    g_autoptr(OrmTransaction) transaction = NULL;
    g_autoptr(GError)         error = NULL;
    g_autofree gchar         *sql = NULL;

    if (fixture_skipped (fixture))
        return;

    transaction = begin_async (fixture, 0);
    g_assert_true (orm_transaction_is_active (transaction));
    g_assert_true (orm_connection_in_transaction (fixture->connection));

    sql = g_strdup_printf ("INSERT INTO %s (id, label) VALUES (4, 'four')",
                           fixture->table);
    orm_connection_execute_async (fixture->connection, sql, NULL, NULL,
                                  on_ready, fixture);
    orm_transaction_commit_async (transaction, NULL, on_ready, fixture);
    fixture_wait (fixture, 3);

    g_assert_true (orm_connection_execute_finish (fixture->connection,
                                                  fixture->results[1], &error));
    g_assert_no_error (error);
    g_assert_true (orm_transaction_commit_finish (transaction, fixture->results[2],
                                                  &error));
    g_assert_no_error (error);

    g_assert_false (orm_transaction_is_active (transaction));
    g_assert_false (orm_connection_in_transaction (fixture->connection));

    /* Committed: a second connection sees it, where there can be one */
    if (fixture->backend == BACKEND_SQLITE_MEMORY)
    {
        g_assert_cmpint (fixture_count (fixture, fixture->connection), ==, 4);
    }
    else
    {
        g_autoptr(OrmConnection) other = orm_engine_connect (fixture->engine, &error);

        g_assert_no_error (error);
        g_assert_cmpint (fixture_count (fixture, other), ==, 4);
    }
}

static void
test_txn_rollback (Fixture       *fixture,
                   gconstpointer  data)
{
    g_autoptr(OrmTransaction) transaction = NULL;
    g_autoptr(GError)         error = NULL;
    g_autofree gchar         *sql = NULL;

    if (fixture_skipped (fixture))
        return;

    transaction = begin_async (fixture, 0);

    sql = g_strdup_printf ("DELETE FROM %s", fixture->table);
    orm_connection_execute_async (fixture->connection, sql, NULL, NULL,
                                  on_ready, fixture);
    orm_transaction_rollback_async (transaction, NULL, on_ready, fixture);
    fixture_wait (fixture, 3);

    g_assert_true (orm_transaction_rollback_finish (transaction, fixture->results[2],
                                                    &error));
    g_assert_no_error (error);
    g_assert_false (orm_transaction_is_active (transaction));
    g_assert_false (orm_connection_in_transaction (fixture->connection));
    g_assert_cmpint (fixture_count (fixture, fixture->connection), ==, 3);
}

/* A BEGIN queued behind another finds a transaction open and says so */
static void
test_txn_begin_twice (Fixture       *fixture,
                      gconstpointer  data)
{
    g_autoptr(OrmTransaction) first = NULL;
    g_autoptr(OrmTransaction) second = NULL;
    g_autoptr(GError)         error = NULL;

    if (fixture_skipped (fixture))
        return;

    orm_connection_begin_transaction_async (fixture->connection, NULL,
                                            on_ready, fixture);
    orm_connection_begin_transaction_async (fixture->connection, NULL,
                                            on_ready, fixture);
    fixture_wait (fixture, 2);

    first = orm_connection_begin_transaction_finish (fixture->connection,
                                                     fixture->results[0], &error);
    g_assert_no_error (error);
    g_assert_nonnull (first);

    second = orm_connection_begin_transaction_finish (fixture->connection,
                                                      fixture->results[1], &error);
    g_assert_null (second);
    g_assert_error (error, ORM_ERROR, ORM_ERROR_TRANSACTION_FAILED);
    g_clear_error (&error);

    g_assert_true (orm_transaction_rollback (first, &error));
    g_assert_no_error (error);
}

/*
 * A second end queued after the first has finished -- the transaction is
 * already over -- is an ORM_ERROR_TRANSACTION_FAILED error, not a
 * critical: no g_test_expect_message() is armed, so a critical fails.
 */
static void
test_txn_end_after_end (Fixture       *fixture,
                        gconstpointer  data)
{
    g_autoptr(OrmTransaction) transaction = NULL;
    g_autoptr(GError)         error = NULL;

    if (fixture_skipped (fixture))
        return;

    transaction = begin_async (fixture, 0);

    orm_transaction_commit_async (transaction, NULL, on_ready, fixture);
    fixture_wait (fixture, 2);
    g_assert_true (orm_transaction_commit_finish (transaction, fixture->results[1],
                                                  &error));
    g_assert_no_error (error);
    g_assert_false (orm_transaction_is_active (transaction));

    /* Queued after the first COMMIT has finished */
    orm_transaction_commit_async (transaction, NULL, on_ready, fixture);
    fixture_wait (fixture, 3);
    g_assert_false (orm_transaction_commit_finish (transaction, fixture->results[2],
                                                   &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_TRANSACTION_FAILED);
    g_clear_error (&error);

    orm_transaction_rollback_async (transaction, NULL, on_ready, fixture);
    fixture_wait (fixture, 4);
    g_assert_false (orm_transaction_rollback_finish (transaction, fixture->results[3],
                                                     &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_TRANSACTION_FAILED);
    g_clear_error (&error);

    g_assert_false (orm_connection_in_transaction (fixture->connection));
}

/*
 * A commit cancelled while queued is not sent: the transaction stays
 * open, and a rollback after it works.  A commit queued behind that
 * rollback finds the transaction over.
 */
static void
test_txn_cancel_queued (Fixture       *fixture,
                        gconstpointer  data)
{
    g_autoptr(OrmTransaction) transaction = NULL;
    g_autoptr(GCancellable)   cancellable = g_cancellable_new ();
    g_autoptr(GError)         error = NULL;
    g_autofree gchar         *sql = NULL;
    Gate                      gate;

    if (fixture_skipped (fixture))
        return;

    gate_init (&gate);

    transaction = begin_async (fixture, 0);
    sql = g_strdup_printf ("DELETE FROM %s", fixture->table);
    fixture_exec (fixture, sql);

    orm_connection_run_async (fixture->connection, gate_func, &gate, NULL, NULL,
                              on_ready, fixture);
    gate_wait_started (&gate);

    orm_transaction_commit_async (transaction, cancellable, on_ready, fixture);
    g_cancellable_cancel (cancellable);
    orm_transaction_rollback_async (transaction, NULL, on_ready, fixture);
    orm_transaction_commit_async (transaction, NULL, on_ready, fixture);
    gate_release (&gate);

    /* begin, gate, cancelled commit, rollback, late commit */
    fixture_wait (fixture, 5);

    g_assert_false (orm_transaction_commit_finish (transaction, fixture->results[2],
                                                   &error));
    g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error (&error);

    g_assert_true (orm_transaction_rollback_finish (transaction, fixture->results[3],
                                                    &error));
    g_assert_no_error (error);

    g_assert_false (orm_transaction_commit_finish (transaction, fixture->results[4],
                                                   &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_TRANSACTION_FAILED);
    g_clear_error (&error);

    /* The DELETE was rolled back, not committed */
    g_assert_cmpint (fixture_count (fixture, fixture->connection), ==, 3);
    g_assert_false (orm_connection_in_transaction (fixture->connection));

    gate_clear (&gate);
}

/* ------------------------------------------------------------------ */
/* 3. Caller code on the worker                                       */
/* ------------------------------------------------------------------ */

typedef struct
{
    Fixture    *fixture;
    GThread    *thread;
    gint64      count_seen;
    OrmResult  *rows;           /* Buffered on the worker */
    gboolean   *freed;
} RunData;

static void
run_data_free (gpointer data)
{
    RunData *run = (RunData *) data;

    *run->freed = TRUE;
    g_clear_object (&run->rows);
    g_free (run);
}

/*
 * Uses the connection's synchronous API from the worker, which must run
 * inline rather than queue behind this very function.
 */
static gboolean
count_func (OrmConnection  *connection,
            gpointer        user_data,
            GCancellable   *cancellable,
            GError        **error)
{
    RunData          *run = (RunData *) user_data;
    g_autofree gchar *sql = NULL;

    run->thread = g_thread_self ();
    run->count_seen = fixture_count (run->fixture, connection);

    sql = g_strdup_printf ("SELECT id, label FROM %s ORDER BY id",
                           run->fixture->table);
    run->rows = orm_connection_query (connection, sql, error);
    if (run->rows == NULL)
        return FALSE;

    return orm_result_buffer (run->rows, error);
}

/*
 * Runs on the worker, in order between two statements, with its data
 * readable in the callback and freed only after it.
 */
static void
test_run_async_on_worker (Fixture       *fixture,
                          gconstpointer  data)
{
    g_autoptr(GError)  error = NULL;
    g_autofree gchar  *insert = NULL;
    g_autofree gchar  *labels = NULL;
    RunData           *run;
    gboolean           freed = FALSE;

    if (fixture_skipped (fixture))
        return;

    run = g_new0 (RunData, 1);
    run->fixture = fixture;
    run->freed = &freed;

    insert = g_strdup_printf ("INSERT INTO %s (id, label) VALUES (4, 'four')",
                              fixture->table);
    orm_connection_execute_async (fixture->connection, insert, NULL, NULL,
                                  on_ready, fixture);
    orm_connection_run_async (fixture->connection, count_func, run, run_data_free,
                              NULL, on_ready, fixture);
    g_clear_pointer (&insert, g_free);
    insert = g_strdup_printf ("INSERT INTO %s (id, label) VALUES (5, 'five')",
                              fixture->table);
    orm_connection_execute_async (fixture->connection, insert, NULL, NULL,
                                  on_ready, fixture);

    fixture_wait (fixture, 2);

    /* The callback for the run is in; its data is still alive */
    g_assert_true (orm_connection_run_finish (fixture->connection,
                                              fixture->results[1], &error));
    g_assert_no_error (error);
    g_assert_false (freed);
    g_assert_true (run->thread != fixture->main_thread);
    g_assert_cmpint (run->count_seen, ==, 4);
    g_assert_true (orm_result_is_buffered (run->rows));
    labels = result_labels (run->rows);
    g_assert_cmpstr (labels, ==, "one,two,three,four");

    fixture_wait (fixture, 3);

    /* Dropping the last reference to the result frees the data */
    g_clear_object (&fixture->results[1]);
    g_assert_true (freed);
    g_assert_cmpint (fixture_count (fixture, fixture->connection), ==, 5);
}

static gboolean
failing_func (OrmConnection  *connection,
              gpointer        user_data,
              GCancellable   *cancellable,
              GError        **error)
{
    g_set_error_literal (error, ORM_ERROR, ORM_ERROR_QUERY_FAILED, "made to fail");
    return FALSE;
}

static gboolean
silent_failing_func (OrmConnection  *connection,
                     gpointer        user_data,
                     GCancellable   *cancellable,
                     GError        **error)
{
    return FALSE;
}

static void
test_run_errors (Fixture       *fixture,
                 gconstpointer  data)
{
    g_autoptr(GError) error = NULL;

    if (fixture_skipped (fixture))
        return;

    orm_connection_run_async (fixture->connection, failing_func, NULL, NULL,
                              NULL, on_ready, fixture);
    orm_connection_run_async (fixture->connection, silent_failing_func, NULL,
                              NULL, NULL, on_ready, fixture);
    fixture_wait (fixture, 2);

    g_assert_false (orm_connection_run_finish (fixture->connection,
                                               fixture->results[0], &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_QUERY_FAILED);
    g_clear_error (&error);

    g_assert_false (orm_connection_run_finish (fixture->connection,
                                               fixture->results[1], &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_INVALID_OPERATION);
    g_clear_error (&error);

    /* Same through the synchronous form */
    g_assert_false (orm_connection_run (fixture->connection, failing_func, NULL,
                                        NULL, &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_QUERY_FAILED);
}

static gboolean
thread_func (OrmConnection  *connection,
             gpointer        user_data,
             GCancellable   *cancellable,
             GError        **error)
{
    *(GThread **) user_data = g_thread_self ();
    return TRUE;
}

/*
 * orm_connection_run() runs inline while the connection has no worker,
 * and on the worker once it has one; a cancelled cancellable stops it.
 */
static void
test_run_sync (Fixture       *fixture,
               gconstpointer  data)
{
    g_autoptr(GCancellable) cancellable = g_cancellable_new ();
    g_autoptr(GError)       error = NULL;
    GThread                *where = NULL;
    GThread                *worker = NULL;

    if (fixture_skipped (fixture))
        return;

    g_assert_true (orm_connection_run (fixture->connection, thread_func, &where,
                                       NULL, &error));
    g_assert_no_error (error);
    g_assert_true (where == g_thread_self ());

    /* Starts the worker, and learns which thread it is */
    orm_connection_run_async (fixture->connection, thread_func, &worker, NULL,
                              NULL, on_ready, fixture);
    fixture_wait (fixture, 1);
    g_assert_true (orm_connection_run_finish (fixture->connection,
                                              fixture->results[0], &error));
    g_assert_true (worker != g_thread_self ());

    where = NULL;
    g_assert_true (orm_connection_run (fixture->connection, thread_func, &where,
                                       NULL, &error));
    g_assert_true (where == worker);

    where = NULL;
    g_cancellable_cancel (cancellable);
    g_assert_false (orm_connection_run (fixture->connection, thread_func, &where,
                                        cancellable, &error));
    g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_assert_null (where);
}

/* A function cancelled while queued does not run */
static void
test_run_cancel_queued (Fixture       *fixture,
                        gconstpointer  data)
{
    g_autoptr(GCancellable) cancellable = g_cancellable_new ();
    g_autoptr(GError)       error = NULL;
    GThread                *where = NULL;
    Gate                    gate;

    if (fixture_skipped (fixture))
        return;

    gate_init (&gate);

    orm_connection_run_async (fixture->connection, gate_func, &gate, NULL, NULL,
                              on_ready, fixture);
    gate_wait_started (&gate);
    orm_connection_run_async (fixture->connection, thread_func, &where, NULL,
                              cancellable, on_ready, fixture);
    g_cancellable_cancel (cancellable);
    gate_release (&gate);

    fixture_wait (fixture, 2);
    g_assert_false (orm_connection_run_finish (fixture->connection,
                                               fixture->results[1], &error));
    g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_assert_null (where);

    gate_clear (&gate);
}

/*
 * A write slow enough to be cancelled in the middle of, that says when it
 * is about to start.
 */
typedef struct
{
    Gate         gate;
    const gchar *sql;
} SlowWrite;

static gboolean
slow_write_func (OrmConnection  *connection,
                 gpointer        user_data,
                 GCancellable   *cancellable,
                 GError        **error)
{
    SlowWrite *write = (SlowWrite *) user_data;

    g_mutex_lock (&write->gate.lock);
    write->gate.started = TRUE;
    g_cond_broadcast (&write->gate.cond);
    g_mutex_unlock (&write->gate.lock);

    return orm_connection_execute (connection, write->sql, error);
}

/*
 * Cancelling an operation that is still queued stops that one and nothing
 * else.  It interrupted whatever was running, so somebody else's INSERT
 * failed with "interrupted" (VENTURE #1001).
 */
static void
test_cancel_queued_spares_running (Fixture       *fixture,
                                   gconstpointer  data)
{
    g_autoptr(GCancellable) cancellable = g_cancellable_new ();
    g_autoptr(GError)       error = NULL;
    g_autoptr(OrmResult)    result = NULL;
    g_autoptr(OrmValue)     count = NULL;
    g_autofree gchar       *insert = NULL;
    g_autofree gchar       *select = NULL;
    SlowWrite               write;

    if (fixture_skipped (fixture))
        return;

    insert = g_strdup_printf ("INSERT INTO %s (id, label) "
                              "WITH RECURSIVE c(n) AS (SELECT 1 UNION ALL "
                              "SELECT n + 1 FROM c WHERE n < 2000000) "
                              "SELECT max(n), 'slow' FROM c", fixture->table);
    gate_init (&write.gate);
    write.sql = insert;

    orm_connection_run_async (fixture->connection, slow_write_func, &write, NULL,
                              NULL, on_ready, fixture);
    orm_connection_query_async (fixture->connection, "SELECT 1", NULL,
                                cancellable, on_ready, fixture);
    gate_wait_started (&write.gate);

    /* Into the statement; too early or too late would prove nothing, not fail */
    g_usleep (50 * 1000);
    g_cancellable_cancel (cancellable);

    fixture_wait (fixture, 2);

    g_assert_true (orm_connection_run_finish (fixture->connection,
                                              fixture->results[0], &error));
    g_assert_no_error (error);
    g_assert_null (orm_connection_query_finish (fixture->connection,
                                                fixture->results[1], &error));
    g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error (&error);

    select = g_strdup_printf ("SELECT COUNT(*) FROM %s", fixture->table);
    result = orm_connection_query (fixture->connection, select, &error);
    g_assert_no_error (error);
    count = orm_result_get_scalar (result);
    g_assert_cmpint (orm_value_get_integer (count), ==, 4);

    gate_clear (&write.gate);
}

/* How many of this process's threads are connection workers */
static guint
count_workers (void)
{
    g_autoptr(GDir)  dir = NULL;
    const gchar     *name;
    guint            n = 0;

    dir = g_dir_open ("/proc/self/task", 0, NULL);
    if (dir == NULL)
        return 0;

    while ((name = g_dir_read_name (dir)) != NULL)
    {
        g_autofree gchar *path = NULL;
        g_autofree gchar *comm = NULL;

        path = g_strdup_printf ("/proc/self/task/%s/comm", name);
        if (g_file_get_contents (path, &comm, NULL, NULL) &&
            g_str_has_prefix (comm, "orm-connection"))
            n++;
    }

    return n;
}

static void
on_unwatched_ready (GObject      *source,
                    GAsyncResult *result,
                    gpointer      user_data)
{
    g_main_loop_quit ((GMainLoop *) user_data);
}

/*
 * A connection whose last reference is dropped by its own worker ends that
 * worker.  Which thread is last is a race, so the test runs it many times;
 * any thread left behind stays for the life of the process (VENTURE #1002).
 */
static void
test_last_unref_on_worker (void)
{
    g_autoptr(GError)    error = NULL;
    g_autoptr(OrmEngine) engine = NULL;
    GMainLoop           *loop;
    gint64               deadline;
    guint                i;

    engine = orm_engine_new ("sqlite:///:memory:", &error);
    g_assert_no_error (error);
    loop = g_main_loop_new (NULL, FALSE);

    for (i = 0; i < 3000; i++)
    {
        OrmConnection *connection = orm_engine_connect (engine, &error);

        g_assert_no_error (error);
        orm_connection_execute_async (connection, "SELECT 1", NULL, NULL,
                                      on_unwatched_ready, loop);
        g_object_unref (connection);
        g_main_loop_run (loop);
    }

    /* The ones ending by themselves may still be on their way out */
    deadline = g_get_monotonic_time () + WORKER_TIMEOUT_SECONDS * G_TIME_SPAN_SECOND;
    while (count_workers () > 0 && g_get_monotonic_time () < deadline)
        g_usleep (10 * 1000);
    g_assert_cmpuint (count_workers (), ==, 0);

    g_main_loop_unref (loop);
}

/* ------------------------------------------------------------------ */
/* 4. SQLite URIs                                                     */
/* ------------------------------------------------------------------ */

static OrmConnection *
connect_url (const gchar  *url,
             OrmEngine   **engine)
{
    g_autoptr(GError)  error = NULL;
    OrmConnection     *connection;

    *engine = orm_engine_new (url, &error);
    g_assert_no_error (error);
    connection = orm_engine_connect (*engine, &error);
    g_assert_no_error (error);

    return connection;
}

/*
 * Fails unless @connection's main database is in memory.  Without
 * SQLITE_OPEN_URI a "file:..." name is opened as an ordinary file of that
 * literal name, and two connections on it share data just the same -- so
 * sharing alone proves nothing.  PRAGMA database_list reports an empty
 * file name only for an in-memory database.
 */
static void
assert_in_memory (OrmConnection *connection)
{
    g_autoptr(OrmResult) result = NULL;
    g_autoptr(GError)    error = NULL;
    gboolean             seen = FALSE;

    result = orm_connection_query (connection, "PRAGMA database_list", &error);
    g_assert_no_error (error);

    while (orm_result_next (result))
    {
        OrmRow      *row = orm_result_get_row (result);
        const gchar *file;

        if (g_strcmp0 (orm_row_get_string (row, 1), "main") != 0)
            continue;

        file = orm_row_get_string (row, 2);

        /*
         * SQLite 3.44+ reports an empty name for a memdb database; older
         * cores (SQLCipher 4.5 is SQLite 3.39) report the URI's path
         * ("/orm-memdb-...").  Either way the property that matters is
         * that nothing exists on disk under that name.
         */
        g_assert_true (file == NULL || *file == '\0' ||
                       !g_file_test (file, G_FILE_TEST_EXISTS));
        seen = TRUE;
    }

    g_assert_true (seen);
}

/*
 * Two connections opened on the same URI see one database: what one
 * writes, the other reads.  @second_path, when set, opens the second
 * through orm_engine_new_sqlite() instead of a URL.
 */
static void
check_shared (const gchar *url,
              const gchar *second_path)
{
    g_autoptr(OrmEngine)     engine_a = NULL;
    g_autoptr(OrmEngine)     engine_b = NULL;
    g_autoptr(OrmConnection) a = NULL;
    g_autoptr(OrmConnection) b = NULL;
    g_autoptr(OrmResult)     result = NULL;
    g_autoptr(OrmValue)      scalar = NULL;
    g_autoptr(GError)        error = NULL;

    a = connect_url (url, &engine_a);

    if (second_path != NULL)
    {
        engine_b = orm_engine_new_sqlite (second_path, &error);
        g_assert_no_error (error);
        b = orm_engine_connect (engine_b, &error);
        g_assert_no_error (error);
    }
    else
    {
        b = connect_url (url, &engine_b);
    }

    assert_in_memory (a);
    assert_in_memory (b);

    g_assert_true (orm_connection_execute (a, "CREATE TABLE shared (v INTEGER)",
                                           &error));
    g_assert_no_error (error);
    g_assert_true (orm_connection_execute (a, "INSERT INTO shared VALUES (7)",
                                           &error));
    g_assert_no_error (error);

    result = orm_connection_query (b, "SELECT v FROM shared", &error);
    g_assert_no_error (error);
    scalar = orm_result_get_scalar (result);
    g_assert_nonnull (scalar);
    g_assert_cmpint (orm_value_get_integer (scalar), ==, 7);
}

static void
test_uri_shared_cache_memory (void)
{
    g_autofree gchar *name = g_strdup_printf ("orm-shared-%d", (gint) getpid ());
    g_autofree gchar *url = NULL;
    g_autofree gchar *path = NULL;

    url = g_strdup_printf ("sqlite:///file:%s?mode=memory&cache=shared", name);
    path = g_strdup_printf ("file:%s?mode=memory&cache=shared", name);

    check_shared (url, path);
}

static void
test_uri_memdb (void)
{
    g_autofree gchar *url = NULL;

    url = g_strdup_printf ("sqlite:///file:/orm-memdb-%d?vfs=memdb", (gint) getpid ());

    check_shared (url, NULL);
}

/*
 * The shared database is read off the main thread: a buffered query on
 * one connection's worker while the other connection writes.
 */
static void
test_uri_memdb_across_workers (void)
{
    g_autofree gchar         *url = NULL;
    g_autoptr(OrmEngine)      engine_a = NULL;
    g_autoptr(OrmEngine)      engine_b = NULL;
    g_autoptr(OrmConnection)  a = NULL;
    g_autoptr(OrmConnection)  b = NULL;
    g_autoptr(GMainLoop)      loop = g_main_loop_new (NULL, FALSE);
    g_autoptr(OrmResult)      result = NULL;
    g_autoptr(OrmValue)       scalar = NULL;
    g_autoptr(GError)         error = NULL;
    Fixture                   fixture;

    url = g_strdup_printf ("sqlite:///file:/orm-memdb-w-%d?vfs=memdb", (gint) getpid ());
    a = connect_url (url, &engine_a);
    b = connect_url (url, &engine_b);

    memset (&fixture, 0, sizeof (fixture));
    fixture.loop = loop;
    fixture.main_thread = g_thread_self ();

    orm_connection_execute_async (a, "CREATE TABLE t (v INTEGER)", NULL, NULL,
                                  on_ready, &fixture);
    orm_connection_execute_async (a, "INSERT INTO t VALUES (1), (2), (3)", NULL,
                                  NULL, on_ready, &fixture);
    fixture_wait (&fixture, 2);
    g_assert_true (orm_connection_execute_finish (a, fixture.results[1], &error));
    g_assert_no_error (error);

    orm_connection_query_buffered_async (b, "SELECT SUM(v) FROM t", NULL, NULL,
                                         on_ready, &fixture);
    fixture_wait (&fixture, 3);
    result = orm_connection_query_buffered_finish (b, fixture.results[2], &error);
    g_assert_no_error (error);
    scalar = orm_result_get_scalar (result);
    g_assert_cmpint (orm_value_get_integer (scalar), ==, 6);

    g_clear_object (&fixture.results[0]);
    g_clear_object (&fixture.results[1]);
    g_clear_object (&fixture.results[2]);
}

/* ":memory:" is still private to each connection */
static void
test_uri_plain_memory_private (void)
{
    g_autoptr(OrmEngine)     engine = NULL;
    g_autoptr(OrmConnection) a = NULL;
    g_autoptr(OrmConnection) b = NULL;
    g_autoptr(OrmResult)     result = NULL;
    g_autoptr(GError)        error = NULL;

    a = connect_url ("sqlite:///:memory:", &engine);
    b = orm_engine_connect (engine, &error);
    g_assert_no_error (error);

    g_assert_true (orm_connection_execute (a, "CREATE TABLE mine (v INTEGER)",
                                           &error));
    g_assert_no_error (error);

    result = orm_connection_query (b, "SELECT v FROM mine", &error);
    g_assert_null (result);
    g_assert_nonnull (error);
}

/* ------------------------------------------------------------------ */

static void
add_backend_tests (const gchar   *name,
                   const Backend *backend)
{
    struct
    {
        const gchar *path;
        void (*func) (Fixture *, gconstpointer);
    } tests[] = {
        { "/worker/buffered/reads-without-worker", test_buffered_reads_without_worker },
        { "/worker/buffered/error", test_buffered_error },
        { "/worker/buffered/cancel-queued", test_buffered_cancel_queued },
        { "/worker/result/buffer-sync", test_result_buffer_sync },
        { "/worker/transaction/commit", test_txn_commit },
        { "/worker/transaction/rollback", test_txn_rollback },
        { "/worker/transaction/begin-twice", test_txn_begin_twice },
        { "/worker/transaction/end-after-end", test_txn_end_after_end },
        { "/worker/transaction/cancel-queued", test_txn_cancel_queued },
        { "/worker/run/async-on-worker", test_run_async_on_worker },
        { "/worker/run/errors", test_run_errors },
        { "/worker/run/sync", test_run_sync },
        { "/worker/run/cancel-queued", test_run_cancel_queued },
        { "/worker/run/cancel-queued-spares-running", test_cancel_queued_spares_running },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (tests); i++)
    {
        g_autofree gchar *path = g_strdup_printf ("%s/%s", tests[i].path, name);

        g_test_add (path, Fixture, backend, fixture_setup, tests[i].func,
                    fixture_teardown);
    }
}

int
main (int   argc,
      char *argv[])
{
    g_test_init (&argc, &argv, NULL);

    add_backend_tests ("sqlite-file", &backend_file);
    add_backend_tests ("sqlite-memory", &backend_memory);
    add_backend_tests ("postgres", &backend_postgres);

    g_test_add_func ("/worker/buffered/params-copied", test_buffered_params_copied);
    g_test_add_func ("/worker/last-unref-on-worker", test_last_unref_on_worker);
    g_test_add_func ("/worker/uri/shared-cache-memory", test_uri_shared_cache_memory);
    g_test_add_func ("/worker/uri/memdb", test_uri_memdb);
    g_test_add_func ("/worker/uri/memdb-across-workers", test_uri_memdb_across_workers);
    g_test_add_func ("/worker/uri/plain-memory-private", test_uri_plain_memory_private);

    return g_test_run ();
}
