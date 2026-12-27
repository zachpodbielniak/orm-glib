/* orm-transaction.c
 *
 * Copyright 2025 Zach Pobiel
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

#include "orm-transaction.h"
#include "orm-engine-private.h"
#include "orm-connection.h"
#include "../core/orm-error.h"
#include "../core/orm-quote-private.h"
#include "orm-engine.h"
#include "../dialect/orm-dialect.h"

/*
 * OrmTransaction - Database transaction management.
 *
 * Handles BEGIN, COMMIT, ROLLBACK, and SAVEPOINT operations.
 */

struct _OrmTransaction
{
    GObject parent_instance;

    OrmConnection *connection;  /* Weak reference */
    gboolean       is_active;   /* Atomic: the worker sets it */

    /* The connection's transaction epoch when BEGIN ran */
    gint           epoch;
};

G_DEFINE_TYPE (OrmTransaction, orm_transaction, G_TYPE_OBJECT)

/*
 * Whether this transaction is still the one open on its connection.
 *
 * A pooled connection that is handed back with a transaction open has
 * that transaction rolled back by the pool, and may then be lent to
 * somebody else.  The OrmTransaction for it can outlive all of that, and
 * left alone it would run COMMIT or ROLLBACK -- or, on finalize, an
 * automatic ROLLBACK -- against the next borrower's work.  The epoch the
 * connection bumps on that rollback is how it notices.
 *
 * Returns: %TRUE if the transaction may still act on its connection
 */
static gboolean
orm_transaction_is_current (OrmTransaction *self)
{
    if (self->connection == NULL)
        return FALSE;

    return orm_connection_get_transaction_epoch (self->connection) == self->epoch;
}

/*
 * The guard every operation runs before touching the connection: a stale
 * transaction is marked inactive and fails with an error saying why.
 */
static gboolean
orm_transaction_check_current (OrmTransaction  *self,
                               GError         **error)
{
    if (orm_transaction_is_current (self))
        return TRUE;

    g_atomic_int_set (&self->is_active, FALSE);
    g_set_error (error, ORM_ERROR, ORM_ERROR_TRANSACTION_FAILED,
                 "Transaction is no longer open: its connection was "
                 "closed or returned to a pool, which rolled it back");
    return FALSE;
}

static void
orm_transaction_finalize (GObject *object)
{
    OrmTransaction *self = ORM_TRANSACTION (object);

    /*
     * Auto-rollback if not committed -- unless the connection has moved on
     * to another borrower, in which case it is not ours to roll back.
     */
    if (g_atomic_int_get (&self->is_active) && orm_transaction_is_current (self))
    {
        g_warning ("Transaction destroyed without commit/rollback, rolling back");
        orm_transaction_rollback (self, NULL);
    }

    G_OBJECT_CLASS (orm_transaction_parent_class)->finalize (object);
}

static void
orm_transaction_class_init (OrmTransactionClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);
    object_class->finalize = orm_transaction_finalize;
}

static void
orm_transaction_init (OrmTransaction *self)
{
    self->connection = NULL;
    g_atomic_int_set (&self->is_active, FALSE);
}

/**
 * orm_transaction_new:
 * @connection: The connection to create the transaction on
 * @error: Return location for error
 *
 * Creates a new transaction by executing BEGIN.
 *
 * Returns: (transfer full) (nullable): A new #OrmTransaction, or %NULL on error
 */
OrmTransaction *
orm_transaction_new (OrmConnection  *connection,
                     GError        **error)
{
    OrmTransaction *self;

    g_return_val_if_fail (ORM_IS_CONNECTION (connection), NULL);
    g_return_val_if_fail (orm_connection_is_open (connection), NULL);
    g_return_val_if_fail (!orm_connection_in_transaction (connection), NULL);
    g_return_val_if_fail (error == NULL || *error == NULL, NULL);

    /* Begin the transaction */
    if (!orm_connection_execute (connection, "BEGIN", error))
    {
        return NULL;
    }

    self = g_object_new (ORM_TYPE_TRANSACTION, NULL);
    self->connection = connection;  /* Weak reference */
    g_atomic_int_set (&self->is_active, TRUE);
    self->epoch = orm_connection_get_transaction_epoch (connection);

    orm_connection_set_in_transaction (connection, TRUE);

    return self;
}

/**
 * orm_transaction_commit:
 * @self: An #OrmTransaction
 * @error: Return location for error
 *
 * Commits the transaction.
 *
 * If a statement in it had failed, PostgreSQL can only roll it back: that
 * is reported as %ORM_ERROR_TRANSACTION_FAILED, not as success.
 *
 * Returns: %TRUE on success
 */
gboolean
orm_transaction_commit (OrmTransaction  *self,
                        GError         **error)
{
    g_return_val_if_fail (ORM_IS_TRANSACTION (self), FALSE);
    g_return_val_if_fail (g_atomic_int_get (&self->is_active), FALSE);
    g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

    if (!orm_transaction_check_current (self, error))
        return FALSE;

    if (!orm_connection_execute (self->connection, "COMMIT", error))
    {
        /* The transaction ended with its session, one way or the other:
         * there is nothing left here to roll back. */
        if (!orm_connection_is_alive (self->connection))
        {
            g_atomic_int_set (&self->is_active, FALSE);
            orm_connection_set_in_transaction (self->connection, FALSE);
        }
        return FALSE;
    }

    g_atomic_int_set (&self->is_active, FALSE);
    orm_connection_set_in_transaction (self->connection, FALSE);

    return TRUE;
}

/**
 * orm_transaction_rollback:
 * @self: An #OrmTransaction
 * @error: Return location for error
 *
 * Rolls back the transaction.
 *
 * Returns: %TRUE on success
 */
gboolean
orm_transaction_rollback (OrmTransaction  *self,
                          GError         **error)
{
    g_return_val_if_fail (ORM_IS_TRANSACTION (self), FALSE);
    g_return_val_if_fail (g_atomic_int_get (&self->is_active), FALSE);

    if (!orm_transaction_check_current (self, error))
        return FALSE;

    if (!orm_connection_execute (self->connection, "ROLLBACK", error))
    {
        /* Even on error, mark as inactive */
        g_atomic_int_set (&self->is_active, FALSE);
        orm_connection_set_in_transaction (self->connection, FALSE);
        return FALSE;
    }

    g_atomic_int_set (&self->is_active, FALSE);
    orm_connection_set_in_transaction (self->connection, FALSE);

    return TRUE;
}

/*
 * Builds "<verb> <quoted name>" for a savepoint statement.  The name used
 * to be pasted between double quotes with a printf, so a name holding a
 * double quote closed its own quoting and the rest ran as SQL -- and the
 * SQLite driver executes a string with sqlite3_exec(), which runs every
 * statement in it (VENTURE #813).  The engine's dialect quotes and
 * escapes it, which also gives MySQL its backticks: a double-quoted name
 * there is a string literal and the statement was refused.
 */
static gchar *
orm_transaction_savepoint_sql (OrmTransaction *self,
                               const gchar    *verb,
                               const gchar    *name)
{
    OrmEngine *engine;
    OrmDialect *dialect;
    g_autofree gchar *quoted = NULL;

    engine = orm_connection_get_engine (self->connection);
    dialect = engine != NULL ? orm_engine_get_dialect (engine) : NULL;
    if (dialect != NULL)
        quoted = orm_dialect_quote_identifier (dialect, name);
    else
        quoted = orm_sql_quote_identifier (name, ORM_DIALECT_SQLITE);

    return g_strdup_printf ("%s %s", verb, quoted);
}

/**
 * orm_transaction_savepoint:
 * @self: An #OrmTransaction
 * @name: Savepoint name
 * @error: Return location for error
 *
 * Creates a savepoint within the transaction.
 *
 * Returns: %TRUE on success
 */
gboolean
orm_transaction_savepoint (OrmTransaction  *self,
                           const gchar     *name,
                           GError         **error)
{
    g_autofree gchar *sql = NULL;

    g_return_val_if_fail (ORM_IS_TRANSACTION (self), FALSE);
    g_return_val_if_fail (g_atomic_int_get (&self->is_active), FALSE);
    g_return_val_if_fail (name != NULL, FALSE);
    g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

    if (!orm_transaction_check_current (self, error))
        return FALSE;

    sql = orm_transaction_savepoint_sql (self, "SAVEPOINT", name);

    return orm_connection_execute (self->connection, sql, error);
}

/**
 * orm_transaction_release_savepoint:
 * @self: An #OrmTransaction
 * @name: Savepoint name
 * @error: Return location for error
 *
 * Releases (commits) a savepoint.
 *
 * Returns: %TRUE on success
 */
gboolean
orm_transaction_release_savepoint (OrmTransaction  *self,
                                   const gchar     *name,
                                   GError         **error)
{
    g_autofree gchar *sql = NULL;

    g_return_val_if_fail (ORM_IS_TRANSACTION (self), FALSE);
    g_return_val_if_fail (g_atomic_int_get (&self->is_active), FALSE);
    g_return_val_if_fail (name != NULL, FALSE);
    g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

    if (!orm_transaction_check_current (self, error))
        return FALSE;

    sql = orm_transaction_savepoint_sql (self, "RELEASE SAVEPOINT", name);

    return orm_connection_execute (self->connection, sql, error);
}

/**
 * orm_transaction_rollback_to_savepoint:
 * @self: An #OrmTransaction
 * @name: Savepoint name
 * @error: Return location for error
 *
 * Rolls back to a savepoint.
 *
 * Returns: %TRUE on success
 */
gboolean
orm_transaction_rollback_to_savepoint (OrmTransaction  *self,
                                       const gchar     *name,
                                       GError         **error)
{
    g_autofree gchar *sql = NULL;

    g_return_val_if_fail (ORM_IS_TRANSACTION (self), FALSE);
    g_return_val_if_fail (g_atomic_int_get (&self->is_active), FALSE);
    g_return_val_if_fail (name != NULL, FALSE);
    g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

    if (!orm_transaction_check_current (self, error))
        return FALSE;

    sql = orm_transaction_savepoint_sql (self, "ROLLBACK TO SAVEPOINT", name);

    return orm_connection_execute (self->connection, sql, error);
}

/**
 * orm_transaction_is_active:
 * @self: An #OrmTransaction
 *
 * Checks if the transaction is still active.
 *
 * Returns: %TRUE if active
 */
gboolean
orm_transaction_is_active (OrmTransaction *self)
{
    g_return_val_if_fail (ORM_IS_TRANSACTION (self), FALSE);
    return g_atomic_int_get (&self->is_active) && orm_transaction_is_current (self);
}

/**
 * orm_transaction_get_connection:
 * @self: An #OrmTransaction
 *
 * Gets the connection this transaction is on.
 *
 * Returns: (transfer none): The connection
 */
OrmConnection *
orm_transaction_get_connection (OrmTransaction *self)
{
    g_return_val_if_fail (ORM_IS_TRANSACTION (self), NULL);
    return self->connection;
}

/* ------------------------------------------------------------------ */
/* Commit and rollback without blocking                               */
/* ------------------------------------------------------------------ */

/*
 * The worker half of both.  The synchronous forms do the work: on the
 * worker their orm_connection_execute() runs inline, and they keep the
 * transaction's and the connection's flags exactly as they always have.
 */
static void
orm_transaction_end_job (gpointer  data,
                         GTask    *task)
{
    OrmTransactionJob *job = (OrmTransactionJob *) data;
    OrmTransaction    *self = ORM_TRANSACTION (g_task_get_source_object (task));
    GError            *error = NULL;
    gboolean           ok;

    if (orm_transaction_job_cancelled (job, task))
        return;

    /*
     * A second commit or rollback queued behind the first finds the
     * transaction already over.  An error, not a critical: the caller
     * could not have known when it queued it.
     */
    if (!g_atomic_int_get (&self->is_active))
    {
        g_task_return_new_error (task, ORM_ERROR, ORM_ERROR_TRANSACTION_FAILED,
                                 "Transaction is no longer active");
        return;
    }

    if (g_task_get_source_tag (task) == orm_transaction_commit_async)
        ok = orm_transaction_commit (self, &error);
    else
        ok = orm_transaction_rollback (self, &error);

    if (ok)
        g_task_return_boolean (task, TRUE);
    else
        g_task_return_error (task, error);
}

/*
 * Queues the end of @self, tagged with @tag so the job knows which.
 */
static void
orm_transaction_end_async (OrmTransaction      *self,
                           gpointer             tag,
                           GCancellable        *cancellable,
                           GAsyncReadyCallback  callback,
                           gpointer             user_data)
{
    g_autoptr(GTask) task = NULL;

    /* No cancellable on the task itself: see orm_transaction_job_new() */
    task = g_task_new (self, NULL, callback, user_data);
    g_task_set_source_tag (task, tag);

    orm_connection_submit_async (self->connection, task, orm_transaction_end_job,
                                 orm_transaction_job_new (cancellable),
                                 orm_transaction_job_free);
}

/**
 * orm_transaction_commit_async:
 * @self: An #OrmTransaction
 * @cancellable: (nullable): A #GCancellable, checked only before COMMIT
 *   is sent
 * @callback: (scope async) (nullable) (closure user_data): Called when
 *   COMMIT has run
 * @user_data: (nullable): Data for @callback
 *
 * Sends COMMIT on the connection's worker thread, in order behind every
 * statement already queued there, and finishes with
 * orm_transaction_commit_finish().  The transaction's state follows
 * orm_transaction_commit(): it stays active if COMMIT fails.
 *
 * A transaction that is already over when COMMIT's turn comes -- committed
 * or rolled back by an earlier call, even one that finished before this
 * was queued -- is not an error on the caller's part: the operation fails
 * with %ORM_ERROR_TRANSACTION_FAILED.
 *
 * @cancellable stops a COMMIT that is still queued: the operation fails
 * with %G_IO_ERROR_CANCELLED and the transaction stays open, for the
 * caller to roll back.  A COMMIT that has been sent is never interrupted,
 * because nobody could then say whether it happened; its real outcome is
 * reported instead.
 */
void
orm_transaction_commit_async (OrmTransaction      *self,
                              GCancellable        *cancellable,
                              GAsyncReadyCallback  callback,
                              gpointer             user_data)
{
    g_return_if_fail (ORM_IS_TRANSACTION (self));
    g_return_if_fail (self->connection != NULL);
    g_return_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable));

    orm_transaction_end_async (self, orm_transaction_commit_async, cancellable,
                               callback, user_data);
}

/**
 * orm_transaction_commit_finish:
 * @self: An #OrmTransaction
 * @result: The #GAsyncResult
 * @error: Return location for error
 *
 * Finishes orm_transaction_commit_async().
 *
 * Returns: %TRUE if the transaction was committed
 */
gboolean
orm_transaction_commit_finish (OrmTransaction  *self,
                               GAsyncResult    *result,
                               GError         **error)
{
    g_return_val_if_fail (ORM_IS_TRANSACTION (self), FALSE);
    g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
    g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) ==
                          orm_transaction_commit_async, FALSE);

    return g_task_propagate_boolean (G_TASK (result), error);
}

/**
 * orm_transaction_rollback_async:
 * @self: An #OrmTransaction
 * @cancellable: (nullable): A #GCancellable, checked only before
 *   ROLLBACK is sent
 * @callback: (scope async) (nullable) (closure user_data): Called when
 *   ROLLBACK has run
 * @user_data: (nullable): Data for @callback
 *
 * Sends ROLLBACK on the connection's worker thread, in order behind every
 * statement already queued there, and finishes with
 * orm_transaction_rollback_finish().  As with orm_transaction_rollback(),
 * the transaction is over afterwards even if ROLLBACK failed.
 *
 * A transaction that is already over when ROLLBACK's turn comes fails the
 * operation with %ORM_ERROR_TRANSACTION_FAILED.
 *
 * @cancellable stops a ROLLBACK that is still queued (the transaction
 * stays open); one that has been sent runs to the end.
 */
void
orm_transaction_rollback_async (OrmTransaction      *self,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data)
{
    g_return_if_fail (ORM_IS_TRANSACTION (self));
    g_return_if_fail (self->connection != NULL);
    g_return_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable));

    orm_transaction_end_async (self, orm_transaction_rollback_async, cancellable,
                               callback, user_data);
}

/**
 * orm_transaction_rollback_finish:
 * @self: An #OrmTransaction
 * @result: The #GAsyncResult
 * @error: Return location for error
 *
 * Finishes orm_transaction_rollback_async().
 *
 * Returns: %TRUE if the transaction was rolled back
 */
gboolean
orm_transaction_rollback_finish (OrmTransaction  *self,
                                 GAsyncResult    *result,
                                 GError         **error)
{
    g_return_val_if_fail (ORM_IS_TRANSACTION (self), FALSE);
    g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
    g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) ==
                          orm_transaction_rollback_async, FALSE);

    return g_task_propagate_boolean (G_TASK (result), error);
}
