/* orm-session.c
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

#include "orm-session.h"
#include "orm-session-private.h"
#include "orm-query.h"
#include "../engine/orm-engine-private.h"
#include "../core/orm-quote-private.h"
#include "../sql/orm-binary-expression.h"
#include "../sql/orm-column-element.h"
#include "../sql/orm-delete.h"
#include "../sql/orm-insert.h"
#include "../sql/orm-literal.h"
#include "../sql/orm-select.h"
#include "../sql/orm-update.h"
#include "../engine/orm-transaction.h"
#include "../engine/orm-result.h"
#include "../engine/orm-row.h"
#include "../core/orm-error.h"

/*
 * GType registration for OrmObjectState.
 * Registered here rather than in core/orm-enums.c because the enum is
 * declared in this module's header, and core must not include orm/.
 */
GType
orm_object_state_get_type (void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter (&g_define_type_id__volatile))
    {
        static const GEnumValue values[] = {
            { ORM_OBJECT_TRANSIENT, "ORM_OBJECT_TRANSIENT", "transient" },
            { ORM_OBJECT_PENDING, "ORM_OBJECT_PENDING", "pending" },
            { ORM_OBJECT_PERSISTENT, "ORM_OBJECT_PERSISTENT", "persistent" },
            { ORM_OBJECT_DIRTY, "ORM_OBJECT_DIRTY", "dirty" },
            { ORM_OBJECT_DELETED, "ORM_OBJECT_DELETED", "deleted" },
            { ORM_OBJECT_DETACHED, "ORM_OBJECT_DETACHED", "detached" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id;

        g_define_type_id = g_enum_register_static ("OrmObjectState", values);
        g_once_init_leave (&g_define_type_id__volatile, g_define_type_id);
    }

    return g_define_type_id__volatile;
}

/*
 * OrmSession - Unit of Work pattern implementation.
 *
 * Manages object state (new, dirty, deleted) and coordinates
 * persistence operations through the connection. Maintains an
 * identity map to ensure object uniqueness.
 */

struct _OrmSession
{
    GObject parent_instance;

    OrmConnection  *connection;
    OrmTransaction *transaction;
    OrmIdentityMap *identity_map;

    /* Registered mappers: GType -> OrmMapper */
    GHashTable     *mappers;

    /* Object state tracking */
    GHashTable     *pending;   /* New objects pending INSERT */
    GHashTable     *deleted;   /* Objects pending DELETE */
    GHashTable     *attached;  /* All attached objects */

    /*
     * The row as the session last read or wrote it, per persistent
     * object: object -> (column name -> OrmValue).  An object is dirty
     * when its properties no longer match its snapshot, and flush()
     * writes the columns that differ.  There used to be a "dirty" set
     * that nothing ever filled, so a change to a loaded object was
     * dropped and commit reported success (VENTURE #901); comparing
     * against what was read needs no cooperation from the object.
     */
    GHashTable     *snapshots;

    /*
     * How each object written in the open transaction stood before its
     * first write: object -> SessionUndo.  Rolling the transaction back
     * takes the rows away, and without this the session went on treating
     * them as saved.
     */
    GHashTable     *undo;

    gboolean        is_closed;
    gboolean        autoflush;
};

G_DEFINE_TYPE (OrmSession, orm_session, G_TYPE_OBJECT)

typedef struct
{
    gboolean    was_pending;    /* Added, with no row yet */
    gboolean    was_attached;
    GHashTable *snapshot;       /* Owned, NULL when it had none */
    gboolean    removed;        /* The transaction has deleted its row */
    gboolean    key_generated;  /* An INSERT wrote over its key... */
    OrmValue   *key;            /* ...which was this; owned, may be NULL */
} SessionUndo;

static void
session_undo_free (gpointer data)
{
    SessionUndo *undo = (SessionUndo *) data;

    g_clear_pointer (&undo->snapshot, g_hash_table_unref);
    g_clear_pointer (&undo->key, orm_value_free);
    g_free (undo);
}

/*
 * session_end_transaction:
 *
 * Rolls the session's own transaction back, if one is open, and drops
 * it.  What the objects become is the caller's business.
 */
static void
session_end_transaction (OrmSession *self)
{
    if (self->transaction != NULL && orm_transaction_is_active (self->transaction))
    {
        orm_transaction_rollback (self->transaction, NULL);
    }

    g_clear_object (&self->transaction);
}

static void
orm_session_finalize (GObject *object)
{
    OrmSession *self = ORM_SESSION (object);

    /*
     * Rollback any uncommitted changes.  Before the connection goes: a
     * transaction only borrows its connection.
     */
    session_end_transaction (self);

    g_clear_object (&self->connection);
    g_clear_pointer (&self->undo, g_hash_table_unref);
    g_clear_object (&self->identity_map);
    g_clear_pointer (&self->mappers, g_hash_table_unref);
    g_clear_pointer (&self->pending, g_hash_table_unref);
    g_clear_pointer (&self->snapshots, g_hash_table_unref);
    g_clear_pointer (&self->deleted, g_hash_table_unref);
    g_clear_pointer (&self->attached, g_hash_table_unref);

    G_OBJECT_CLASS (orm_session_parent_class)->finalize (object);
}

static void
orm_session_class_init (OrmSessionClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);
    object_class->finalize = orm_session_finalize;
}

static void
orm_session_init (OrmSession *self)
{
    self->connection = NULL;
    self->transaction = NULL;
    self->identity_map = orm_identity_map_new ();
    self->mappers = g_hash_table_new_full (g_direct_hash, g_direct_equal,
                                            NULL, g_object_unref);
    /*
     * Every state set owns a reference to the objects in it.  They used
     * to hold bare pointers on the theory that =attached= kept the
     * objects alive -- but only orm_session_add() attaches, so deleting
     * an object the session never held (a query result, one built by
     * hand with its key set) and dropping the caller's reference left a
     * dangling key that orm_session_flush() then dereferenced
     * (VENTURE #900).  The snapshot table owns its keys the same way.  A set is filled only through session_set_add(),
     * which takes the reference the key destroy function gives back.
     */
    self->pending = g_hash_table_new_full (g_direct_hash, g_direct_equal,
                                            g_object_unref, NULL);
    self->snapshots = g_hash_table_new_full (g_direct_hash, g_direct_equal,
                                              g_object_unref,
                                              (GDestroyNotify) g_hash_table_unref);
    self->undo = g_hash_table_new_full (g_direct_hash, g_direct_equal,
                                         g_object_unref, session_undo_free);
    self->deleted = g_hash_table_new_full (g_direct_hash, g_direct_equal,
                                            g_object_unref, NULL);
    self->attached = g_hash_table_new_full (g_direct_hash, g_direct_equal,
                                             NULL, g_object_unref);
    self->is_closed = FALSE;
    self->autoflush = TRUE;
}

/*
 * session_set_add:
 * @set: one of the session's state sets
 * @object: the object to put in it
 *
 * Adds @object to @set holding a reference of its own, unless it is
 * already there (the set already holds one then, and a second would
 * never be dropped).
 */
static void
session_set_add (GHashTable *set,
                 GObject    *object)
{
    if (g_hash_table_contains (set, object))
        return;

    g_hash_table_add (set, g_object_ref (object));
}

/*
 * snapshot_take:
 * @mapper: the object's mapper
 * @object: the object
 *
 * Returns: (transfer full): column name -> #OrmValue for every mapped
 *   property, as @object holds it now
 */
static GHashTable *
snapshot_take (OrmMapper *mapper,
               GObject   *object)
{
    GHashTable *snapshot;
    GList *l;

    snapshot = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                      (GDestroyNotify) orm_value_free);

    for (l = orm_mapper_get_properties (mapper); l != NULL; l = l->next)
    {
        OrmProperty *prop = ORM_PROPERTY (l->data);
        OrmValue *value;

        value = orm_serializable_get_property_value (ORM_SERIALIZABLE (object),
                                                     orm_property_get_property_name (prop));
        if (value == NULL)
            value = orm_value_new_null ();

        g_hash_table_insert (snapshot,
                             g_strdup (orm_property_get_column_name (prop)),
                             value);
    }

    return snapshot;
}

/*
 * session_remember:
 *
 * Records @object's current state as what the database holds, which
 * makes it persistent and clean.  Called wherever a row has just been
 * read into an object or written from one.
 */
static void
session_remember (OrmSession *self,
                  GObject    *object,
                  OrmMapper  *mapper)
{
    g_hash_table_replace (self->snapshots, g_object_ref (object),
                          snapshot_take (mapper, object));
}

/*
 * session_modified_properties:
 *
 * Returns: (transfer container) (element-type OrmProperty) (nullable):
 *   the mapped properties whose value differs from the snapshot, in
 *   mapper order; %NULL when nothing changed or @object has no snapshot
 */
static GList *
session_modified_properties (OrmSession *self,
                             GObject    *object)
{
    GHashTable *snapshot;
    OrmMapper *mapper;
    GList *changed = NULL;
    GList *l;

    snapshot = g_hash_table_lookup (self->snapshots, object);
    mapper = orm_session_get_mapper (self, G_OBJECT_TYPE (object));
    if (snapshot == NULL || mapper == NULL)
        return NULL;

    for (l = orm_mapper_get_properties (mapper); l != NULL; l = l->next)
    {
        OrmProperty *prop = ORM_PROPERTY (l->data);
        g_autoptr(OrmValue) now = NULL;
        OrmValue *then;

        now = orm_serializable_get_property_value (ORM_SERIALIZABLE (object),
                                                   orm_property_get_property_name (prop));
        if (now == NULL)
            now = orm_value_new_null ();

        then = g_hash_table_lookup (snapshot, orm_property_get_column_name (prop));
        if (then == NULL || !orm_value_equal (now, then))
            changed = g_list_append (changed, prop);
    }

    return changed;
}

/*
 * session_object_is_modified:
 *
 * Returns: %TRUE when a persistent @object differs from its snapshot
 */
static gboolean
session_object_is_modified (OrmSession *self,
                            GObject    *object)
{
    GList *changed;

    changed = session_modified_properties (self, object);
    g_list_free (changed);

    return changed != NULL;
}

/*
 * session_object_key:
 *
 * Returns: (transfer full) (nullable): @object's primary key as the
 *   object holds it, or %NULL when the mapper has none or it is NULL
 */
static OrmValue *
session_object_key (OrmMapper *mapper,
                    GObject   *object)
{
    OrmProperty *pk_prop;
    OrmValue *pk;

    pk_prop = orm_mapper_get_primary_key_property (mapper);
    if (pk_prop == NULL)
        return NULL;

    pk = orm_serializable_get_property_value (ORM_SERIALIZABLE (object),
                                              orm_property_get_property_name (pk_prop));
    if (pk != NULL && orm_value_is_null (pk))
        g_clear_pointer (&pk, orm_value_free);

    return pk;
}

/*
 * session_ensure_transaction:
 *
 * Called before every statement flush() sends: the first one opens the
 * transaction that orm_session_commit() ends.  Nothing used to, so each
 * statement committed itself and a commit that failed half way left the
 * first half written (VENTURE #1001).
 *
 * On a connection that already has a transaction open the session's work
 * joins it, and whoever opened it ends it.
 */
static gboolean
session_ensure_transaction (OrmSession  *self,
                            GError     **error)
{
    if (self->transaction != NULL)
        return TRUE;

    if (orm_connection_has_open_transaction (self->connection))
        return TRUE;

    self->transaction = orm_connection_begin_transaction (self->connection, error);

    return self->transaction != NULL;
}

/*
 * session_undo_for:
 *
 * Returns: (transfer none) (nullable): the record of how @object stood
 *   before this transaction first wrote it, made now if there is none;
 *   %NULL when the transaction is not the session's to roll back
 */
static SessionUndo *
session_undo_for (OrmSession *self,
                  GObject    *object)
{
    SessionUndo *undo;
    GHashTable *snapshot;

    if (self->transaction == NULL)
        return NULL;

    undo = g_hash_table_lookup (self->undo, object);
    if (undo != NULL)
        return undo;

    undo = g_new0 (SessionUndo, 1);
    undo->was_pending = g_hash_table_contains (self->pending, object);
    undo->was_attached = g_hash_table_contains (self->attached, object);
    snapshot = g_hash_table_lookup (self->snapshots, object);
    if (snapshot != NULL)
        undo->snapshot = g_hash_table_ref (snapshot);

    g_hash_table_insert (self->undo, g_object_ref (object), undo);

    return undo;
}

/*
 * session_abandon_transaction:
 *
 * Rolls back, and puts every object the transaction wrote back where it
 * stood before: an inserted one is pending again, a deleted one marked
 * for deletion, an updated one dirty against the row the database still
 * has.  What the caller asked for is kept, so a commit that failed can be
 * put right and tried again; orm_session_rollback() goes on to forget it.
 */
static void
session_abandon_transaction (OrmSession *self)
{
    GHashTableIter iter;
    gpointer key;
    gpointer value;

    session_end_transaction (self);

    g_hash_table_iter_init (&iter, self->undo);
    while (g_hash_table_iter_next (&iter, &key, &value))
    {
        GObject *object = G_OBJECT (key);
        SessionUndo *undo = (SessionUndo *) value;
        OrmMapper *mapper = orm_session_get_mapper (self, G_OBJECT_TYPE (object));
        OrmProperty *pk_prop;
        gboolean unwanted;

        pk_prop = mapper != NULL ? orm_mapper_get_primary_key_property (mapper) : NULL;

        /* Deleted since, unless it was then added again */
        unwanted = g_hash_table_contains (self->deleted, object) ||
                   (undo->removed && !g_hash_table_contains (self->pending, object));

        /* The undo table holds the object while the others let go */
        g_hash_table_remove (self->pending, object);
        g_hash_table_remove (self->deleted, object);
        g_hash_table_remove (self->snapshots, object);
        g_hash_table_remove (self->attached, object);
        orm_identity_map_remove_object (self->identity_map, object);

        if (undo->key_generated && pk_prop != NULL)
        {
            g_autoptr(OrmValue) none = orm_value_new_null ();

            orm_serializable_set_property_value (ORM_SERIALIZABLE (object),
                                                 orm_property_get_property_name (pk_prop),
                                                 undo->key != NULL ? undo->key : none);
        }

        if (undo->was_pending)
        {
            /* Added and deleted again: there is nothing left to write */
            if (!unwanted)
            {
                session_set_add (self->pending, object);
                g_hash_table_insert (self->attached, object, g_object_ref (object));
            }
            continue;
        }

        if (undo->was_attached)
            g_hash_table_insert (self->attached, object, g_object_ref (object));

        if (undo->snapshot != NULL)
        {
            OrmValue *row_key = NULL;

            if (pk_prop != NULL)
                row_key = g_hash_table_lookup (undo->snapshot,
                                               orm_property_get_column_name (pk_prop));
            if (row_key != NULL && !orm_value_is_null (row_key))
                orm_identity_map_add (self->identity_map, G_OBJECT_TYPE (object),
                                      row_key, object);

            g_hash_table_replace (self->snapshots, g_object_ref (object),
                                  g_steal_pointer (&undo->snapshot));
        }

        if (unwanted)
            session_set_add (self->deleted, object);
    }

    g_hash_table_remove_all (self->undo);
}

/*
 * orm_session_lookup_identity:
 *
 * Returns: (transfer none) (nullable): the session's object for the row
 *   with @primary_key, if it holds one
 */
GObject *
orm_session_lookup_identity (OrmSession *self,
                             GType       gtype,
                             OrmValue   *primary_key)
{
    g_return_val_if_fail (ORM_IS_SESSION (self), NULL);
    g_return_val_if_fail (primary_key != NULL, NULL);

    return orm_identity_map_get (self->identity_map, gtype, primary_key);
}

/*
 * orm_session_attach_loaded:
 * @primary_key: (nullable): the key @object was loaded under
 *
 * Takes an object just built from a row into the session: tracked in
 * the identity map, held in the attached set, and snapshotted so that a
 * later change to it is written by the next flush.
 */
void
orm_session_attach_loaded (OrmSession *self,
                           GObject    *object,
                           OrmValue   *primary_key)
{
    OrmMapper *mapper;

    g_return_if_fail (ORM_IS_SESSION (self));
    g_return_if_fail (ORM_IS_SERIALIZABLE (object));

    mapper = orm_session_get_mapper (self, G_OBJECT_TYPE (object));
    g_return_if_fail (mapper != NULL);

    if (primary_key != NULL)
        orm_identity_map_add (self->identity_map, G_OBJECT_TYPE (object),
                              primary_key, object);

    g_hash_table_insert (self->attached, object, g_object_ref (object));
    session_remember (self, object, mapper);
}

/**
 * orm_session_new:
 * @engine: The database engine
 *
 * Creates a new session for the given engine.
 * Opens a connection automatically.
 *
 * Returns: (transfer full): A new #OrmSession
 */
OrmSession *
orm_session_new (OrmEngine *engine)
{
    OrmSession *self;
    g_autoptr(GError) error = NULL;

    g_return_val_if_fail (ORM_IS_ENGINE (engine), NULL);

    self = g_object_new (ORM_TYPE_SESSION, NULL);
    self->connection = orm_engine_connect (engine, &error);

    if (self->connection == NULL)
    {
        g_warning ("Failed to create connection: %s",
                   error ? error->message : "unknown");
        g_object_unref (self);
        return NULL;
    }

    return self;
}

/**
 * orm_session_new_with_connection:
 * @connection: An existing connection
 *
 * Creates a new session using an existing connection.
 *
 * Returns: (transfer full): A new #OrmSession
 */
OrmSession *
orm_session_new_with_connection (OrmConnection *connection)
{
    OrmSession *self;

    g_return_val_if_fail (ORM_IS_CONNECTION (connection), NULL);

    self = g_object_new (ORM_TYPE_SESSION, NULL);
    self->connection = g_object_ref (connection);

    return self;
}

/**
 * orm_session_get_connection:
 * @self: An #OrmSession
 *
 * Gets the underlying connection.
 *
 * Returns: (transfer none): The connection
 */
OrmConnection *
orm_session_get_connection (OrmSession *self)
{
    g_return_val_if_fail (ORM_IS_SESSION (self), NULL);
    return self->connection;
}

/**
 * orm_session_register_mapper:
 * @self: An #OrmSession
 * @mapper: The mapper to register
 *
 * Registers a mapper with the session.
 * Required before working with objects of that type.
 */
void
orm_session_register_mapper (OrmSession *self,
                             OrmMapper  *mapper)
{
    GType gtype;

    g_return_if_fail (ORM_IS_SESSION (self));
    g_return_if_fail (ORM_IS_MAPPER (mapper));

    gtype = orm_mapper_get_gtype (mapper);
    g_hash_table_insert (self->mappers, GSIZE_TO_POINTER (gtype),
                         g_object_ref (mapper));
}

/**
 * orm_session_get_mapper:
 * @self: An #OrmSession
 * @gtype: The GType to look up
 *
 * Gets the mapper for a GType.
 *
 * Returns: (transfer none) (nullable): The mapper
 */
OrmMapper *
orm_session_get_mapper (OrmSession *self,
                        GType       gtype)
{
    g_return_val_if_fail (ORM_IS_SESSION (self), NULL);
    return g_hash_table_lookup (self->mappers, GSIZE_TO_POINTER (gtype));
}

/**
 * orm_session_add:
 * @self: An #OrmSession
 * @object: The object to add
 *
 * Adds a new object to the session (pending INSERT).
 * The object must implement OrmSerializable.
 */
void
orm_session_add (OrmSession *self,
                 GObject    *object)
{
    GType gtype;

    g_return_if_fail (ORM_IS_SESSION (self));
    g_return_if_fail (G_IS_OBJECT (object));
    g_return_if_fail (ORM_IS_SERIALIZABLE (object));
    g_return_if_fail (!self->is_closed);

    gtype = G_OBJECT_TYPE (object);

    /* Ensure we have a mapper */
    if (orm_session_get_mapper (self, gtype) == NULL)
    {
        /* Auto-register mapper from serializable */
        g_autoptr(OrmMapper) mapper = orm_mapper_new_from_serializable (gtype);
        orm_session_register_mapper (self, mapper);
    }

    /*
     * An object the session already has a row for is persistent: adding
     * it again must not schedule a second INSERT of the same row.  Its
     * changes are written by flush() as an UPDATE, and adding it back
     * after orm_session_delete() takes the delete back.
     */
    if (g_hash_table_contains (self->snapshots, object))
    {
        g_hash_table_remove (self->deleted, object);
        return;
    }

    /* Add to pending set */
    session_set_add (self->pending, object);

    /* Add to attached set (takes reference) */
    g_hash_table_insert (self->attached, object, g_object_ref (object));
}

/**
 * orm_session_add_all:
 * @self: An #OrmSession
 * @objects: (element-type GObject): List of objects to add
 *
 * Adds multiple objects to the session.
 */
void
orm_session_add_all (OrmSession *self,
                     GList      *objects)
{
    GList *l;

    g_return_if_fail (ORM_IS_SESSION (self));

    for (l = objects; l != NULL; l = l->next)
    {
        orm_session_add (self, G_OBJECT (l->data));
    }
}

/**
 * orm_session_delete:
 * @self: An #OrmSession
 * @object: The object to delete
 *
 * Marks an object for deletion (pending DELETE).
 */
void
orm_session_delete (OrmSession *self,
                    GObject    *object)
{
    g_return_if_fail (ORM_IS_SESSION (self));
    g_return_if_fail (G_IS_OBJECT (object));
    g_return_if_fail (ORM_IS_SERIALIZABLE (object));
    g_return_if_fail (!self->is_closed);

    /*
     * An object the session has never seen may be of a type with no
     * mapper yet.  flush() skipped such an object and left it in the
     * deleted set for ever: never deleted, and the session dirty.
     */
    if (orm_session_get_mapper (self, G_OBJECT_TYPE (object)) == NULL)
    {
        g_autoptr(OrmMapper) mapper = NULL;

        mapper = orm_mapper_new_from_serializable (G_OBJECT_TYPE (object));
        orm_session_register_mapper (self, mapper);
    }

    /* If object was pending, just remove it */
    if (g_hash_table_contains (self->pending, object))
    {
        g_hash_table_remove (self->pending, object);
        g_hash_table_remove (self->attached, object);
        return;
    }

    /* Mark for deletion; the set keeps the object alive until flush */
    session_set_add (self->deleted, object);
}

/**
 * orm_session_expunge:
 * @self: An #OrmSession
 * @object: The object to remove
 *
 * Removes an object from the session without deleting from database.
 * The object becomes detached.
 */
void
orm_session_expunge (OrmSession *self,
                     GObject    *object)
{
    g_return_if_fail (ORM_IS_SESSION (self));
    g_return_if_fail (G_IS_OBJECT (object));

    g_hash_table_remove (self->pending, object);
    g_hash_table_remove (self->deleted, object);
    g_hash_table_remove (self->snapshots, object);
    g_hash_table_remove (self->attached, object);
    orm_identity_map_remove_object (self->identity_map, object);
    g_hash_table_remove (self->undo, object);
}

/**
 * orm_session_get_object_state:
 * @self: An #OrmSession
 * @object: The object to check
 *
 * Gets the state of an object in this session.
 *
 * Returns: The object state
 */
OrmObjectState
orm_session_get_object_state (OrmSession *self,
                              GObject    *object)
{
    g_return_val_if_fail (ORM_IS_SESSION (self), ORM_OBJECT_TRANSIENT);
    g_return_val_if_fail (G_IS_OBJECT (object), ORM_OBJECT_TRANSIENT);

    if (g_hash_table_contains (self->deleted, object))
    {
        return ORM_OBJECT_DELETED;
    }

    if (g_hash_table_contains (self->pending, object))
    {
        return ORM_OBJECT_PENDING;
    }

    if (g_hash_table_contains (self->attached, object))
    {
        return session_object_is_modified (self, object)
            ? ORM_OBJECT_DIRTY : ORM_OBJECT_PERSISTENT;
    }

    return ORM_OBJECT_TRANSIENT;
}

/**
 * orm_session_is_dirty:
 * @self: An #OrmSession
 *
 * Checks if the session has uncommitted changes, including any flushed
 * into a transaction of its own that is still open.
 *
 * Returns: %TRUE if there are uncommitted changes
 */
gboolean
orm_session_is_dirty (OrmSession *self)
{
    GHashTableIter iter;
    gpointer key;

    g_return_val_if_fail (ORM_IS_SESSION (self), FALSE);

    /* An open transaction holds what was flushed and not committed */
    if (self->transaction != NULL ||
        g_hash_table_size (self->pending) > 0 ||
        g_hash_table_size (self->deleted) > 0)
    {
        return TRUE;
    }

    /* A persistent object is dirty when it no longer matches its row */
    g_hash_table_iter_init (&iter, self->snapshots);
    while (g_hash_table_iter_next (&iter, &key, NULL))
    {
        if (session_object_is_modified (self, G_OBJECT (key)))
            return TRUE;
    }

    return FALSE;
}

/*
 * session_dialect:
 *
 * The dialect every statement the session builds is written for.  The
 * session wrote double-quoted names and "?" for every backend, which
 * PostgreSQL cannot bind (VENTURE #903) and MySQL reads as strings;
 * the statements now go through the sql/ builders for this dialect.
 */
static OrmDialectType
session_dialect (OrmSession *self)
{
    return orm_connection_get_dialect_type (self->connection);
}

/*
 * key_condition:
 *
 * Returns: (transfer full): "@column = @value" as an expression
 */
static OrmExpression *
key_condition (const gchar *column,
               OrmValue    *value)
{
    return ORM_EXPRESSION (orm_binary_expression_new_compare (
        ORM_EXPRESSION (orm_column_element_new (column)),
        ORM_OP_EQ,
        ORM_EXPRESSION (orm_literal_new (orm_value_copy (value)))));
}

/*
 * build_select_by_key_sql:
 *
 * Returns: (transfer full): SELECT * of the row whose @pk_prop is @pk
 */
static gchar *
build_select_by_key_sql (OrmSession  *self,
                         OrmMapper   *mapper,
                         OrmProperty *pk_prop,
                         OrmValue    *pk,
                         GList      **out_params)
{
    g_autoptr(OrmSelect) select = NULL;

    select = orm_select_new ();
    orm_select_from (select, orm_mapper_get_table_name (mapper));
    orm_select_where (select, key_condition (orm_property_get_column_name (pk_prop),
                                             pk));

    *out_params = NULL;
    return orm_select_compile (select, session_dialect (self), out_params);
}

/*
 * session_property_to_store:
 * @object: the object being written
 * @prop: one of its mapped properties
 *
 * The value to write for @prop.  A type that has no conversion serializes
 * to %NULL, which was written as SQL NULL: the save succeeded and the
 * value was gone.  That is an error now, unless the property holds
 * nothing.
 *
 * Returns: (transfer full) (nullable): the value, or %NULL with @error set
 */
static OrmValue *
session_property_to_store (GObject      *object,
                           OrmProperty  *prop,
                           GError      **error)
{
    const gchar     *name = orm_property_get_property_name (prop);
    OrmSerializable *serializable = ORM_SERIALIZABLE (object);
    OrmValue        *value;
    GParamSpec      *pspec;
    GValue           held = G_VALUE_INIT;
    gboolean         empty;

    value = orm_serializable_get_property_value (serializable, name);
    if (value != NULL)
        return value;

    pspec = orm_serializable_find_property (serializable, name);
    if (pspec == NULL)
        return orm_value_new_null ();

    g_value_init (&held, pspec->value_type);
    g_object_get_property (object, name, &held);
    empty = g_value_fits_pointer (&held) && g_value_peek_pointer (&held) == NULL;
    g_value_unset (&held);
    if (empty)
        return orm_value_new_null ();

    g_set_error (error, ORM_ERROR, ORM_ERROR_SERIALIZATION_FAILED,
                 "Cannot store property \"%s\" of a %s: a %s has no column "
                 "type; implement serialize_property for it, or leave it out "
                 "of list_properties",
                 name, G_OBJECT_TYPE_NAME (object),
                 g_type_name (pspec->value_type));
    return NULL;
}

/*
 * Build INSERT SQL for an object.
 *
 * Returns: (transfer full) (nullable): the SQL, or %NULL with @error set
 *   when a property cannot be stored
 */
static gchar *
build_insert_sql (OrmSession  *self,
                  GObject     *object,
                  OrmMapper   *mapper,
                  const gchar *returning,
                  GList      **out_params,
                  GError     **error)
{
    g_autoptr(OrmInsert) insert = NULL;
    GList *columns;
    GList *l;
    gboolean any = FALSE;

    *out_params = NULL;
    insert = orm_insert_new (orm_mapper_get_table_name (mapper));
    columns = orm_mapper_get_insert_columns (mapper);

    for (l = columns; l != NULL; l = l->next)
    {
        const gchar *col_name = l->data;
        OrmProperty *prop = orm_mapper_get_property_by_column (mapper, col_name);
        OrmValue *value;

        if (prop == NULL)
        {
            continue;
        }

        value = session_property_to_store (object, prop, error);
        if (value == NULL)
        {
            g_list_free_full (columns, g_free);
            return NULL;
        }

        orm_insert_column (insert, col_name, value);
        any = TRUE;
    }

    g_list_free_full (columns, g_free);

    /* Nothing but generated columns: let the database fill the row */
    if (!any)
    {
        g_autofree gchar *table = NULL;
        g_autofree gchar *column = NULL;

        table = orm_sql_quote_identifier (orm_mapper_get_table_name (mapper),
                                          session_dialect (self));
        if (session_dialect (self) == ORM_DIALECT_MYSQL)
            return g_strdup_printf ("INSERT INTO %s () VALUES ()", table);
        if (returning == NULL)
            return g_strdup_printf ("INSERT INTO %s DEFAULT VALUES", table);

        column = orm_sql_quote_identifier (returning, session_dialect (self));
        return g_strdup_printf ("INSERT INTO %s DEFAULT VALUES RETURNING %s",
                                table, column);
    }

    if (returning != NULL)
    {
        orm_insert_returning (insert, returning, NULL);
    }

    return orm_insert_compile (insert, session_dialect (self), out_params);
}

/*
 * Build DELETE SQL for an object.
 */
static gchar *
build_delete_sql (OrmSession *self,
                  GObject    *object,
                  OrmMapper  *mapper,
                  GList     **out_params)
{
    g_autoptr(OrmDelete) delete = NULL;
    g_autoptr(OrmValue) pk_value = NULL;
    OrmProperty *pk_prop;
    GHashTable *snapshot;
    OrmValue *key;

    pk_prop = orm_mapper_get_primary_key_property (mapper);
    if (pk_prop == NULL)
    {
        return NULL;
    }

    /*
     * The row is the one the session last saw, as for an UPDATE: a
     * changed key on a loaded object names a row that may not exist.
     */
    snapshot = g_hash_table_lookup (self->snapshots, object);
    key = snapshot != NULL
        ? g_hash_table_lookup (snapshot, orm_property_get_column_name (pk_prop))
        : NULL;
    if (key == NULL)
    {
        pk_value = orm_serializable_get_property_value (ORM_SERIALIZABLE (object),
                                                         orm_property_get_property_name (pk_prop));
        key = pk_value;
    }
    if (key == NULL || orm_value_is_null (key))
    {
        return NULL;
    }

    delete = orm_delete_new (orm_mapper_get_table_name (mapper));
    orm_delete_where (delete, key_condition (orm_property_get_column_name (pk_prop),
                                             key));

    *out_params = NULL;
    return orm_delete_compile (delete, session_dialect (self), out_params);
}

/*
 * build_update_sql:
 * @changed: (element-type OrmProperty): the properties to write
 *
 * Builds the UPDATE for @object's changed columns through #OrmUpdate,
 * so the statement is quoted and parameterised for the connection's
 * dialect.  The row is named by the key in the snapshot, not the one
 * on the object, so a changed primary key is written too.
 *
 * Returns: (transfer full) (nullable): the SQL, or %NULL when the
 *   mapper has no primary key or the snapshot's key is NULL
 */
static gchar *
build_update_sql (OrmSession *self,
                  GObject    *object,
                  OrmMapper  *mapper,
                  GList      *changed,
                  GList     **out_params,
                  GError     **error)
{
    g_autoptr(OrmUpdate) update = NULL;
    OrmProperty *pk_prop;
    GHashTable *snapshot;
    OrmValue *old_key;
    OrmExpression *where;
    GList *l;

    pk_prop = orm_mapper_get_primary_key_property (mapper);
    snapshot = g_hash_table_lookup (self->snapshots, object);
    old_key = pk_prop != NULL && snapshot != NULL
        ? g_hash_table_lookup (snapshot, orm_property_get_column_name (pk_prop))
        : NULL;
    if (old_key == NULL || orm_value_is_null (old_key))
    {
        g_set_error (error, ORM_ERROR, ORM_ERROR_MAPPER_ERROR,
                     "Cannot update a %s: it has no primary key",
                     G_OBJECT_TYPE_NAME (object));
        return NULL;
    }

    update = orm_update_new (orm_mapper_get_table_name (mapper));

    for (l = changed; l != NULL; l = l->next)
    {
        OrmProperty *prop = ORM_PROPERTY (l->data);
        OrmValue *value;

        value = session_property_to_store (object, prop, error);
        if (value == NULL)
            return NULL;

        orm_update_set (update, orm_property_get_column_name (prop), value);
    }

    where = key_condition (orm_property_get_column_name (pk_prop), old_key);
    orm_update_where (update, where);

    *out_params = NULL;
    return orm_update_compile (update, session_dialect (self), out_params);
}

/*
 * session_flush_updates:
 *
 * Writes every persistent object that differs from its snapshot, then
 * makes the written state its new snapshot.
 */
static gboolean
session_flush_updates (OrmSession  *self,
                       GError     **error)
{
    GList *objects;
    GList *l;
    gboolean ok = TRUE;

    /* The loop replaces snapshots, so it walks a copy of the keys */
    objects = g_hash_table_get_keys (self->snapshots);
    for (l = objects; l != NULL; l = l->next)
        g_object_ref (l->data);

    for (l = objects; l != NULL && ok; l = l->next)
    {
        GObject *object = G_OBJECT (l->data);
        GType gtype = G_OBJECT_TYPE (object);
        OrmMapper *mapper;
        GList *changed;
        GList *params = NULL;
        g_autofree gchar *sql = NULL;
        g_autoptr(OrmValue) new_key = NULL;

        /* A row about to be deleted is not worth updating first */
        if (g_hash_table_contains (self->deleted, object))
            continue;

        changed = session_modified_properties (self, object);
        if (changed == NULL)
            continue;

        mapper = orm_session_get_mapper (self, gtype);
        sql = build_update_sql (self, object, mapper, changed, &params, error);
        g_list_free (changed);

        if (sql == NULL)
        {
            ok = FALSE;
            break;
        }

        ok = session_ensure_transaction (self, error);
        if (ok)
        {
            session_undo_for (self, object);
            ok = orm_connection_execute_with_params (self->connection, sql,
                                                     params, error);
        }
        g_list_free_full (params, (GDestroyNotify) orm_value_free);
        if (!ok)
            break;

        /*
         * No row changed means the row is gone (deleted behind the
         * session's back); saying so beats reporting a write that did
         * not happen.  MySQL counts rows *changed* rather than matched,
         * so there zero is also what an identical concurrent write
         * gives, and is not evidence.
         */
        if (session_dialect (self) != ORM_DIALECT_MYSQL &&
            orm_connection_get_changes (self->connection) == 0)
        {
            g_set_error (error, ORM_ERROR, ORM_ERROR_NOT_FOUND,
                         "Cannot update a %s: its row no longer exists",
                         g_type_name (gtype));
            ok = FALSE;
            break;
        }

        /* A changed key moves the object in the identity map */
        orm_identity_map_remove_object (self->identity_map, object);
        new_key = session_object_key (mapper, object);
        if (new_key != NULL)
            orm_identity_map_add (self->identity_map, gtype, new_key, object);

        session_remember (self, object, mapper);
    }

    g_list_free_full (objects, g_object_unref);
    return ok;
}

/*
 * session_write_changes:
 *
 * The statements behind orm_session_flush().  Stops at the first that
 * fails, with the session's sets describing what was written so far.
 */
static gboolean
session_write_changes (OrmSession  *self,
                       GError     **error)
{
    GHashTableIter iter;
    gpointer key;
    gboolean success = TRUE;

    /* Process pending INSERTs */
    g_hash_table_iter_init (&iter, self->pending);
    while (g_hash_table_iter_next (&iter, &key, NULL))
    {
        GObject *object = G_OBJECT (key);
        GType gtype = G_OBJECT_TYPE (object);
        OrmMapper *mapper = orm_session_get_mapper (self, gtype);
        OrmProperty *pk_prop;
        g_autofree gchar *sql = NULL;
        g_autoptr(OrmValue) generated = NULL;
        g_autoptr(OrmValue) object_key = NULL;
        SessionUndo *undo;
        GList *params = NULL;

        if (mapper == NULL)
        {
            g_set_error (error, ORM_ERROR, ORM_ERROR_MAPPER_ERROR,
                         "No mapper registered for type %s",
                         g_type_name (gtype));
            return FALSE;
        }

        if (!session_ensure_transaction (self, error))
        {
            return FALSE;
        }
        undo = session_undo_for (self, object);

        /*
         * A key the database generates has to be read back.  SQLite and
         * MySQL report it per connection; PostgreSQL has no such thing
         * (its driver answers 0), so there the INSERT says RETURNING and
         * the key comes back as the statement's result.  A key the
         * caller set is left alone: the last insert rowid is not it.
         */
        pk_prop = orm_mapper_get_primary_key_property (mapper);
        if (pk_prop != NULL && !orm_property_is_auto_increment (pk_prop))
        {
            pk_prop = NULL;
        }

        sql = build_insert_sql (self, object, mapper,
                                pk_prop != NULL && session_dialect (self) == ORM_DIALECT_POSTGRES
                                    ? orm_property_get_column_name (pk_prop) : NULL,
                                &params, error);
        if (sql == NULL)
        {
            return FALSE;
        }

        if (pk_prop != NULL && session_dialect (self) == ORM_DIALECT_POSTGRES)
        {
            g_autoptr(OrmResult) result = NULL;

            result = orm_connection_query_with_params (self->connection, sql,
                                                       params, error);
            success = result != NULL;
            if (success)
            {
                generated = orm_result_get_scalar (result);
                success = orm_result_check (result, error);
            }
        }
        else
        {
            success = orm_connection_execute_with_params (self->connection,
                                                           sql, params, error);
            if (success && pk_prop != NULL)
            {
                gint64 last_id = orm_connection_get_last_insert_rowid (self->connection);

                if (last_id > 0)
                {
                    generated = orm_value_new_integer (last_id);
                }
            }
        }
        g_list_free_full (params, (GDestroyNotify) orm_value_free);

        if (!success)
        {
            return FALSE;
        }

        if (generated != NULL && !orm_value_is_null (generated))
        {
            if (undo != NULL && !undo->key_generated)
            {
                undo->key_generated = TRUE;
                undo->key = session_object_key (mapper, object);
            }
            orm_serializable_set_property_value (ORM_SERIALIZABLE (object),
                                                  orm_property_get_property_name (pk_prop),
                                                  generated);
        }

        /* Add to identity map, under the key as the object now holds it */
        object_key = session_object_key (mapper, object);
        if (object_key != NULL)
        {
            orm_identity_map_add (self->identity_map, gtype, object_key, object);
        }

        /* Written: from here on a change to it is an UPDATE */
        session_remember (self, object, mapper);

        /* Deleted by an earlier flush and added again: it is wanted */
        if (undo != NULL)
        {
            undo->removed = FALSE;
        }

        g_hash_table_iter_remove (&iter);
    }

    /* Process UPDATEs */
    if (!session_flush_updates (self, error))
    {
        return FALSE;
    }

    /* Process DELETEs */
    g_hash_table_iter_init (&iter, self->deleted);
    while (g_hash_table_iter_next (&iter, &key, NULL))
    {
        GObject *object = G_OBJECT (key);
        GType gtype = G_OBJECT_TYPE (object);
        OrmMapper *mapper = orm_session_get_mapper (self, gtype);
        g_autofree gchar *sql = NULL;
        GList *params = NULL;

        if (mapper == NULL)
        {
            g_set_error (error, ORM_ERROR, ORM_ERROR_MAPPER_ERROR,
                         "No mapper registered for type %s",
                         g_type_name (gtype));
            return FALSE;
        }

        sql = build_delete_sql (self, object, mapper, &params);
        if (sql == NULL)
        {
            /* Without a key there is no row to name; say so, do not drop it */
            g_set_error (error, ORM_ERROR, ORM_ERROR_MAPPER_ERROR,
                         "Cannot delete a %s: it has no primary key",
                         g_type_name (gtype));
            return FALSE;
        }
        else
        {
            SessionUndo *undo = NULL;

            success = session_ensure_transaction (self, error);
            if (success)
            {
                undo = session_undo_for (self, object);
                success = orm_connection_execute_with_params (self->connection,
                                                               sql, params, error);
            }
            g_list_free_full (params, (GDestroyNotify) orm_value_free);

            if (!success)
            {
                return FALSE;
            }
            if (undo != NULL)
            {
                undo->removed = TRUE;
            }

            /* Remove from identity map */
            orm_identity_map_remove_object (self->identity_map, object);
        }

        /*
         * Detach before the set lets go: removing the iterator's entry
         * may drop the last reference, after which @object is only an
         * address.
         */
        g_hash_table_remove (self->snapshots, object);
        g_hash_table_remove (self->attached, object);
        g_hash_table_iter_remove (&iter);
    }

    return TRUE;
}

/**
 * orm_session_flush:
 * @self: An #OrmSession
 * @error: Return location for error
 *
 * Flushes pending changes to the database without committing.
 * Executes INSERT, UPDATE, and DELETE statements.
 *
 * The first statement opens a transaction, which stays open until
 * orm_session_commit() or orm_session_rollback(); closing the session
 * rolls it back.  If the connection already has a transaction open, the
 * statements run in that one and ending it is left to whoever opened it.
 *
 * On failure the session's transaction is rolled back, including what
 * earlier flushes wrote in it, and every change is still pending in the
 * session: put right what was refused and flush or commit again, or call
 * orm_session_rollback() to drop them.  In a transaction the session
 * joined, nothing is rolled back.
 *
 * %ORM_ERROR_TRANSACTION_FAILED before anything is written means that the
 * session's transaction ended without it since the last flush: the
 * database rolled it back, or raw SQL ended it.  The changes are pending
 * again as after a rollback.
 *
 * Returns: %TRUE on success
 */
gboolean
orm_session_flush (OrmSession  *self,
                   GError     **error)
{
    g_return_val_if_fail (ORM_IS_SESSION (self), FALSE);
    g_return_val_if_fail (!self->is_closed, FALSE);

    /*
     * Ended from outside -- a pool took the connection back -- so what it
     * had written is gone and has to be written again.
     */
    if (self->transaction != NULL && !orm_transaction_is_active (self->transaction))
    {
        session_abandon_transaction (self);
    }

    /*
     * Ended under the session: SQLite rolls back by itself on a full disk
     * or an ON CONFLICT ROLLBACK, and raw SQL can do it too.  Every
     * statement sent now would commit itself while the COMMIT at the end
     * failed.  Not on MySQL, where DDL commits implicitly and a later
     * COMMIT is no error.
     */
    if (self->transaction != NULL &&
        session_dialect (self) != ORM_DIALECT_MYSQL &&
        !orm_connection_backend_in_transaction (self->connection))
    {
        session_abandon_transaction (self);
        g_set_error (error, ORM_ERROR, ORM_ERROR_TRANSACTION_FAILED,
                     "The session's transaction was ended outside the session");
        return FALSE;
    }

    if (!session_write_changes (self, error))
    {
        if (self->transaction != NULL)
        {
            session_abandon_transaction (self);
        }
        return FALSE;
    }

    return TRUE;
}

/**
 * orm_session_commit:
 * @self: An #OrmSession
 * @error: Return location for error
 *
 * Commits all pending changes to the database.
 * Calls flush() and then commits the transaction.
 *
 * All or nothing: when any statement or the COMMIT itself fails, none of
 * the changes are in the database and all of them are still pending in
 * the session, as for orm_session_flush().  A transaction the session
 * joined instead of opening is not committed here.
 *
 * Returns: %TRUE on success
 */
gboolean
orm_session_commit (OrmSession  *self,
                    GError     **error)
{
    g_return_val_if_fail (ORM_IS_SESSION (self), FALSE);
    g_return_val_if_fail (!self->is_closed, FALSE);

    /* Flush pending changes */
    if (!orm_session_flush (self, error))
    {
        return FALSE;
    }

    /* Nothing was written, or only into somebody else's transaction */
    if (self->transaction == NULL)
    {
        return TRUE;
    }

    if (!orm_transaction_commit (self->transaction, error))
    {
        session_abandon_transaction (self);
        return FALSE;
    }

    g_clear_object (&self->transaction);
    g_hash_table_remove_all (self->undo);

    return TRUE;
}

/**
 * orm_session_rollback:
 * @self: An #OrmSession
 *
 * Rolls back everything since the last commit, flushed or not: objects
 * added leave the session (one that was flushed gets the key it had
 * before back), deletions are forgotten, and every changed persistent
 * object gets the values of its row back.  Statements flushed into a
 * transaction the session joined are its owner's to roll back.
 */
void
orm_session_rollback (OrmSession *self)
{
    GHashTableIter iter;
    gpointer key;
    gpointer value;

    g_return_if_fail (ORM_IS_SESSION (self));

    /* What was flushed is unwritten first, and then dropped as pending */
    session_abandon_transaction (self);

    /*
     * An object that was only ever pending has no row: it leaves the
     * session altogether rather than staying attached as if it were
     * persistent.
     */
    g_hash_table_iter_init (&iter, self->pending);
    while (g_hash_table_iter_next (&iter, &key, NULL))
    {
        g_hash_table_remove (self->attached, key);
    }
    g_hash_table_remove_all (self->pending);
    g_hash_table_remove_all (self->deleted);

    /* Unwritten changes are undone from the row as last seen */
    g_hash_table_iter_init (&iter, self->snapshots);
    while (g_hash_table_iter_next (&iter, &key, &value))
    {
        OrmMapper *mapper = orm_session_get_mapper (self, G_OBJECT_TYPE (key));
        GList *l;

        if (mapper == NULL)
            continue;

        for (l = orm_mapper_get_properties (mapper); l != NULL; l = l->next)
        {
            OrmProperty *prop = ORM_PROPERTY (l->data);
            OrmValue *then;

            then = g_hash_table_lookup ((GHashTable *) value,
                                        orm_property_get_column_name (prop));
            if (then != NULL)
                orm_serializable_set_property_value (ORM_SERIALIZABLE (key),
                                                     orm_property_get_property_name (prop),
                                                     then);
        }
    }
}

/**
 * orm_session_refresh:
 * @self: An #OrmSession
 * @object: The object to refresh
 * @error: Return location for error
 *
 * Refreshes an object from the database.
 *
 * Returns: %TRUE on success
 */
gboolean
orm_session_refresh (OrmSession  *self,
                     GObject     *object,
                     GError     **error)
{
    GType gtype;
    OrmMapper *mapper;
    OrmProperty *pk_prop;
    OrmValue *pk_value;
    g_autofree gchar *sql = NULL;
    g_autoptr(OrmResult) result = NULL;
    OrmRow *row;
    GList *props;
    GList *l;

    g_return_val_if_fail (ORM_IS_SESSION (self), FALSE);
    g_return_val_if_fail (G_IS_OBJECT (object), FALSE);
    g_return_val_if_fail (ORM_IS_SERIALIZABLE (object), FALSE);

    gtype = G_OBJECT_TYPE (object);
    mapper = orm_session_get_mapper (self, gtype);
    if (mapper == NULL)
    {
        g_set_error (error, ORM_ERROR, ORM_ERROR_MAPPER_ERROR,
                     "No mapper registered for type %s", g_type_name (gtype));
        return FALSE;
    }

    pk_prop = orm_mapper_get_primary_key_property (mapper);
    if (pk_prop == NULL)
    {
        g_set_error (error, ORM_ERROR, ORM_ERROR_MAPPER_ERROR,
                     "No primary key defined for type %s", g_type_name (gtype));
        return FALSE;
    }

    pk_value = orm_serializable_get_property_value (ORM_SERIALIZABLE (object),
                                                     orm_property_get_property_name (pk_prop));
    if (pk_value == NULL)
    {
        pk_value = orm_value_new_null ();
    }

    {
        GList *params = NULL;

        sql = build_select_by_key_sql (self, mapper, pk_prop, pk_value, &params);
        result = orm_connection_query_with_params (self->connection, sql, params, error);
        g_list_free_full (params, (GDestroyNotify) orm_value_free);
    }
    orm_value_free (pk_value);

    if (result == NULL)
    {
        return FALSE;
    }

    if (!orm_result_next (result))
    {
        /* "Could not be read" is not "is not there" */
        if (!orm_result_check (result, error))
        {
            return FALSE;
        }

        g_set_error (error, ORM_ERROR, ORM_ERROR_NOT_FOUND,
                     "Object not found in database");
        return FALSE;
    }

    row = orm_result_get_row (result);
    props = orm_mapper_get_properties (mapper);

    for (l = props; l != NULL; l = l->next)
    {
        OrmProperty *prop = ORM_PROPERTY (l->data);
        const gchar *col_name = orm_property_get_column_name (prop);
        const gchar *prop_name = orm_property_get_property_name (prop);
        OrmValue *value = orm_row_get_value_by_name (row, col_name);

        if (value != NULL)
        {
            orm_serializable_set_property_value (ORM_SERIALIZABLE (object),
                                                  prop_name, value);
        }
    }

    /* What was just read is the row now; an attached object is clean */
    if (g_hash_table_contains (self->attached, object))
    {
        session_remember (self, object, mapper);
    }

    return TRUE;
}

/**
 * orm_session_get:
 * @self: An #OrmSession
 * @gtype: The GType of the object
 * @primary_key: The primary key value
 * @error: Return location for error
 *
 * Gets an object by primary key.
 * Returns from identity map if available, otherwise loads from database.
 *
 * Returns: (transfer full) (nullable): The object, or %NULL if not found
 *   or, with @error set, if it could not be read
 */
GObject *
orm_session_get (OrmSession  *self,
                 GType        gtype,
                 OrmValue    *primary_key,
                 GError     **error)
{
    GObject *object;
    OrmMapper *mapper;
    g_autofree gchar *sql = NULL;
    g_autoptr(OrmResult) result = NULL;
    OrmRow *row;
    GList *props;
    GList *l;
    OrmProperty *pk_prop;

    g_return_val_if_fail (ORM_IS_SESSION (self), NULL);
    g_return_val_if_fail (gtype != G_TYPE_NONE, NULL);
    g_return_val_if_fail (primary_key != NULL, NULL);

    /* Check identity map first */
    object = orm_identity_map_get (self->identity_map, gtype, primary_key);
    if (object != NULL)
    {
        return g_object_ref (object);
    }

    /* Get mapper */
    mapper = orm_session_get_mapper (self, gtype);
    if (mapper == NULL)
    {
        /* Try to auto-register */
        if (g_type_is_a (gtype, ORM_TYPE_SERIALIZABLE))
        {
            g_autoptr(OrmMapper) new_mapper = orm_mapper_new_from_serializable (gtype);
            orm_session_register_mapper (self, new_mapper);
            mapper = orm_session_get_mapper (self, gtype);
        }

        if (mapper == NULL)
        {
            g_set_error (error, ORM_ERROR, ORM_ERROR_MAPPER_ERROR,
                         "No mapper for type %s", g_type_name (gtype));
            return NULL;
        }
    }

    pk_prop = orm_mapper_get_primary_key_property (mapper);
    if (pk_prop == NULL)
    {
        g_set_error (error, ORM_ERROR, ORM_ERROR_MAPPER_ERROR,
                     "No primary key for type %s", g_type_name (gtype));
        return NULL;
    }

    /* Query database */
    {
        GList *params = NULL;

        sql = build_select_by_key_sql (self, mapper, pk_prop, primary_key, &params);
        result = orm_connection_query_with_params (self->connection, sql, params, error);
        g_list_free_full (params, (GDestroyNotify) orm_value_free);
    }
    if (result == NULL)
    {
        return NULL;
    }

    if (!orm_result_next (result))
    {
        /* Not found, unless the read failed, which sets @error */
        orm_result_check (result, error);
        return NULL;
    }

    /* Create new object */
    object = g_object_new (gtype, NULL);
    row = orm_result_get_row (result);
    props = orm_mapper_get_properties (mapper);

    for (l = props; l != NULL; l = l->next)
    {
        OrmProperty *prop = ORM_PROPERTY (l->data);
        const gchar *col_name = orm_property_get_column_name (prop);
        const gchar *prop_name = orm_property_get_property_name (prop);
        OrmValue *value = orm_row_get_value_by_name (row, col_name);

        if (value != NULL)
        {
            orm_serializable_set_property_value (ORM_SERIALIZABLE (object),
                                                  prop_name, value);
        }
    }

    /* Add to identity map and attached set, and snapshot the row */
    orm_session_attach_loaded (self, object, primary_key);

    return object;
}

/**
 * orm_session_query:
 * @self: An #OrmSession
 * @gtype: The GType to query
 *
 * Creates a query for the given type.
 *
 * Returns: (transfer full): A new #OrmQuery
 */
OrmQuery *
orm_session_query (OrmSession *self,
                   GType       gtype)
{
    g_return_val_if_fail (ORM_IS_SESSION (self), NULL);
    g_return_val_if_fail (gtype != G_TYPE_NONE, NULL);

    return orm_query_new (self, gtype);
}

/**
 * orm_session_execute:
 * @self: An #OrmSession
 * @sql: Raw SQL to execute
 * @error: Return location for error
 *
 * Executes raw SQL through the session.  It is part of the session's
 * transaction when a flush has left one open, and commits by itself
 * otherwise.  Do not end the session's transaction with it: COMMIT and
 * ROLLBACK are for a BEGIN that was sent the same way.
 *
 * Returns: %TRUE on success
 */
gboolean
orm_session_execute (OrmSession  *self,
                     const gchar *sql,
                     GError     **error)
{
    g_return_val_if_fail (ORM_IS_SESSION (self), FALSE);
    g_return_val_if_fail (sql != NULL, FALSE);
    g_return_val_if_fail (!self->is_closed, FALSE);

    return orm_connection_execute (self->connection, sql, error);
}

/**
 * orm_session_close:
 * @self: An #OrmSession
 *
 * Closes the session and releases resources.
 * Any uncommitted changes are rolled back.
 */
void
orm_session_close (OrmSession *self)
{
    g_return_if_fail (ORM_IS_SESSION (self));

    if (self->is_closed)
    {
        return;
    }

    /*
     * Forget the snapshots first: closing detaches the objects and
     * discards what was not written, but it does not rewrite the
     * caller's objects back to their rows the way rollback does.
     */
    session_end_transaction (self);
    g_hash_table_remove_all (self->undo);
    g_hash_table_remove_all (self->snapshots);

    /* Rollback any pending changes */
    orm_session_rollback (self);

    /* Clear identity map and attached objects */
    orm_identity_map_clear (self->identity_map);
    g_hash_table_remove_all (self->attached);

    /* Close connection if we own it */
    if (self->connection != NULL)
    {
        orm_connection_close (self->connection);
    }

    self->is_closed = TRUE;
}

/**
 * orm_session_is_closed:
 * @self: An #OrmSession
 *
 * Checks if the session is closed.
 *
 * Returns: %TRUE if closed
 */
gboolean
orm_session_is_closed (OrmSession *self)
{
    g_return_val_if_fail (ORM_IS_SESSION (self), TRUE);
    return self->is_closed;
}
