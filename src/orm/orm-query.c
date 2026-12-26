/* orm-query.c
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

#include "orm-query.h"
#include "orm-session.h"
#include "orm-session-private.h"
#include "orm-mapper.h"
#include "orm-serializable.h"
#include "../engine/orm-connection.h"
#include "../engine/orm-engine-private.h"
#include "../core/orm-quote-private.h"
#include "../engine/orm-result.h"
#include "../engine/orm-row.h"
#include "../core/orm-error.h"

/*
 * GType registration for OrmSortOrder.
 * Declared in this module's header, so it registers here (see the note
 * in orm-session.c).
 */
GType
orm_sort_order_get_type (void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter (&g_define_type_id__volatile))
    {
        static const GEnumValue values[] = {
            { ORM_SORT_ASC, "ORM_SORT_ASC", "asc" },
            { ORM_SORT_DESC, "ORM_SORT_DESC", "desc" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id;

        g_define_type_id = g_enum_register_static ("OrmSortOrder", values);
        g_once_init_leave (&g_define_type_id__volatile, g_define_type_id);
    }

    return g_define_type_id__volatile;
}

/*
 * OrmQuery - High-level ORM query builder.
 *
 * Provides a fluent interface for building queries that return
 * ORM objects through the session's identity map.
 */

/*
 * FilterClause - Represents a single filter condition.
 */
typedef struct
{
    gchar       *property_name;
    gchar       *column_name;
    OrmCompareOp  op;
    OrmValue    *value;
} FilterClause;

static FilterClause *
filter_clause_new (const gchar *property_name,
                   const gchar *column_name,
                   OrmCompareOp  op,
                   OrmValue    *value)
{
    FilterClause *clause = g_new (FilterClause, 1);
    clause->property_name = g_strdup (property_name);
    clause->column_name = g_strdup (column_name);
    clause->op = op;
    clause->value = value != NULL ? orm_value_copy (value) : NULL;
    return clause;
}

static void
filter_clause_free (FilterClause *clause)
{
    if (clause != NULL)
    {
        g_free (clause->property_name);
        g_free (clause->column_name);
        orm_value_free (clause->value);
        g_free (clause);
    }
}

/*
 * OrderClause - Represents an ORDER BY clause.
 */
typedef struct
{
    gchar        *column_name;
    OrmSortOrder  order;
} OrderClause;

static OrderClause *
order_clause_new (const gchar  *column_name,
                  OrmSortOrder  order)
{
    OrderClause *clause = g_new (OrderClause, 1);
    clause->column_name = g_strdup (column_name);
    clause->order = order;
    return clause;
}

static void
order_clause_free (OrderClause *clause)
{
    if (clause != NULL)
    {
        g_free (clause->column_name);
        g_free (clause);
    }
}

struct _OrmQuery
{
    GObject parent_instance;

    OrmSession *session;  /* Weak reference */
    GType       gtype;
    OrmMapper  *mapper;

    /* Query clauses */
    GList      *filters;      /* List of FilterClause */
    GList      *order_by;     /* List of OrderClause */
    gint        limit_value;
    gint        offset_value;
};

G_DEFINE_TYPE (OrmQuery, orm_query, G_TYPE_OBJECT)

static void
orm_query_finalize (GObject *object)
{
    OrmQuery *self = ORM_QUERY (object);

    g_list_free_full (self->filters, (GDestroyNotify) filter_clause_free);
    g_list_free_full (self->order_by, (GDestroyNotify) order_clause_free);

    G_OBJECT_CLASS (orm_query_parent_class)->finalize (object);
}

static void
orm_query_class_init (OrmQueryClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);
    object_class->finalize = orm_query_finalize;
}

static void
orm_query_init (OrmQuery *self)
{
    self->session = NULL;
    self->gtype = G_TYPE_NONE;
    self->mapper = NULL;
    self->filters = NULL;
    self->order_by = NULL;
    self->limit_value = -1;
    self->offset_value = 0;
}

/**
 * orm_query_new:
 * @session: The session to query through
 * @gtype: The GType to query
 *
 * Creates a new query for the given type.
 *
 * Returns: (transfer full): A new #OrmQuery
 */
OrmQuery *
orm_query_new (OrmSession *session,
               GType       gtype)
{
    OrmQuery *self;

    g_return_val_if_fail (ORM_IS_SESSION (session), NULL);
    g_return_val_if_fail (gtype != G_TYPE_NONE, NULL);

    self = g_object_new (ORM_TYPE_QUERY, NULL);
    self->session = session;  /* Weak reference */
    self->gtype = gtype;
    self->mapper = orm_session_get_mapper (session, gtype);

    /* Auto-register mapper if needed */
    if (self->mapper == NULL && g_type_is_a (gtype, ORM_TYPE_SERIALIZABLE))
    {
        g_autoptr(OrmMapper) mapper = orm_mapper_new_from_serializable (gtype);
        orm_session_register_mapper (session, mapper);
        self->mapper = orm_session_get_mapper (session, gtype);
    }

    return self;
}

/**
 * orm_query_filter:
 * @self: An #OrmQuery
 * @property_name: The property to filter on
 * @op: The comparison operator
 * @value: The value to compare against
 *
 * Adds a filter condition to the query.  The filter holds one value,
 * so %ORM_OP_IN, %ORM_OP_NOT_IN and %ORM_OP_BETWEEN are refused with
 * %ORM_ERROR_NOT_SUPPORTED when the query runs; build an #OrmSelect for
 * those.  %ORM_OP_EQ and %ORM_OP_NE with a NULL value, or with none, are
 * written as IS NULL and IS NOT NULL.  %ORM_OP_ILIKE is written as LOWER(col) LIKE LOWER(value)
 * outside PostgreSQL.
 * Returns self for method chaining.
 *
 * Returns: (transfer none): The query
 */
OrmQuery *
orm_query_filter (OrmQuery    *self,
                  const gchar *property_name,
                  OrmCompareOp  op,
                  OrmValue    *value)
{
    OrmProperty *prop;
    FilterClause *clause;
    const gchar *col_name;

    g_return_val_if_fail (ORM_IS_QUERY (self), NULL);
    g_return_val_if_fail (property_name != NULL, self);

    if (self->mapper == NULL)
    {
        g_warning ("No mapper for query type");
        return self;
    }

    prop = orm_mapper_get_property (self->mapper, property_name);
    col_name = prop != NULL ? orm_property_get_column_name (prop) : property_name;

    clause = filter_clause_new (property_name, col_name, op, value);
    self->filters = g_list_append (self->filters, clause);

    return self;
}

/**
 * orm_query_filter_by:
 * @self: An #OrmQuery
 * @property_name: The property to filter on
 * @value: The value to compare (equality)
 *
 * Adds an equality filter condition.
 * Shorthand for orm_query_filter(query, name, ORM_OP_EQ, value).
 *
 * Returns: (transfer none): The query
 */
OrmQuery *
orm_query_filter_by (OrmQuery    *self,
                     const gchar *property_name,
                     OrmValue    *value)
{
    return orm_query_filter (self, property_name, ORM_OP_EQ, value);
}

/**
 * orm_query_order_by:
 * @self: An #OrmQuery
 * @property_name: The property to order by
 * @order: The sort order
 *
 * Adds an ordering to the query.
 * Returns self for method chaining.
 *
 * Returns: (transfer none): The query
 */
OrmQuery *
orm_query_order_by (OrmQuery     *self,
                    const gchar  *property_name,
                    OrmSortOrder  order)
{
    OrmProperty *prop;
    OrderClause *clause;
    const gchar *col_name;

    g_return_val_if_fail (ORM_IS_QUERY (self), NULL);
    g_return_val_if_fail (property_name != NULL, self);

    if (self->mapper != NULL)
    {
        prop = orm_mapper_get_property (self->mapper, property_name);
        col_name = prop != NULL ? orm_property_get_column_name (prop) : property_name;
    }
    else
    {
        col_name = property_name;
    }

    clause = order_clause_new (col_name, order);
    self->order_by = g_list_append (self->order_by, clause);

    return self;
}

/**
 * orm_query_limit:
 * @self: An #OrmQuery
 * @limit: Maximum number of results
 *
 * Sets the maximum number of results to return.
 *
 * Returns: (transfer none): The query
 */
OrmQuery *
orm_query_limit (OrmQuery *self,
                 gint      limit)
{
    g_return_val_if_fail (ORM_IS_QUERY (self), NULL);
    self->limit_value = limit;
    return self;
}

/**
 * orm_query_offset:
 * @self: An #OrmQuery
 * @offset: Number of results to skip
 *
 * Sets the number of results to skip.
 *
 * Returns: (transfer none): The query
 */
OrmQuery *
orm_query_offset (OrmQuery *self,
                  gint      offset)
{
    g_return_val_if_fail (ORM_IS_QUERY (self), NULL);
    self->offset_value = offset;
    return self;
}

/*
 * Get the SQL operator string for a filter op.
 *
 * Returns: the operator, or %NULL for one a single bound value cannot
 *   express.  IN and NOT IN need a parenthesised list and BETWEEN two
 *   values, and an OrmQuery filter holds one #OrmValue: "col" IN ? is a
 *   syntax error on all three backends (VENTURE #911).  An unknown
 *   value used to become "=", which is a different query, silently.
 */
static const gchar *
filter_op_to_sql (OrmCompareOp op)
{
    switch (op)
    {
    case ORM_OP_EQ:          return "=";
    case ORM_OP_NE:          return "!=";
    case ORM_OP_LT:          return "<";
    case ORM_OP_LE:          return "<=";
    case ORM_OP_GT:          return ">";
    case ORM_OP_GE:          return ">=";
    case ORM_OP_LIKE:        return "LIKE";
    case ORM_OP_ILIKE:       return "ILIKE";
    case ORM_OP_IS_NULL:     return "IS NULL";
    case ORM_OP_IS_NOT_NULL: return "IS NOT NULL";
    case ORM_OP_IN:
    case ORM_OP_NOT_IN:
    case ORM_OP_BETWEEN:
        return NULL;
    }

    return NULL;
}

/*
 * query_dialect:
 *
 * The dialect of the session's connection, which every statement this
 * query builds is written for.
 */
static OrmDialectType
query_dialect (OrmQuery *self)
{
    return orm_connection_get_dialect_type (orm_session_get_connection (self->session));
}

/*
 * query_append_table:
 *
 * Appends the mapped table's name, quoted for @dialect.
 */
static void
query_append_table (OrmQuery       *self,
                    GString        *sql,
                    OrmDialectType  dialect)
{
    orm_sql_append_identifier (sql, orm_mapper_get_table_name (self->mapper),
                               orm_sql_identifier_quote_char (dialect));
}

/*
 * query_append_where:
 * @params: (inout): the bound values, appended to in text order
 *
 * Appends the WHERE clause for the query's filters -- the one copy the
 * SELECT, COUNT and DELETE statements share.  Each value is bound, and
 * its placeholder is numbered by its position in @params: "?" was
 * written for every dialect, which PostgreSQL cannot bind
 * (VENTURE #903).  Column names are quoted for @dialect.
 *
 * Returns: %TRUE, or %FALSE with @error set
 */
static gboolean
query_append_where (OrmQuery        *self,
                    GString         *sql,
                    OrmDialectType   dialect,
                    GList          **params,
                    GError         **error)
{
    gchar quote_char;
    gboolean first;
    GList *l;

    if (self->filters == NULL)
    {
        return TRUE;
    }

    quote_char = orm_sql_identifier_quote_char (dialect);
    g_string_append (sql, " WHERE ");
    first = TRUE;

    for (l = self->filters; l != NULL; l = l->next)
    {
        FilterClause *clause = l->data;
        OrmCompareOp op = clause->op;
        const gchar *op_sql;
        gboolean fold_case;

        /* "col" = NULL is true of no row, and neither is != NULL */
        if (clause->value == NULL || orm_value_is_null (clause->value))
        {
            if (op == ORM_OP_EQ)
                op = ORM_OP_IS_NULL;
            else if (op == ORM_OP_NE)
                op = ORM_OP_IS_NOT_NULL;
        }

        op_sql = filter_op_to_sql (op);

        if (op_sql == NULL)
        {
            g_set_error (error, ORM_ERROR, ORM_ERROR_NOT_SUPPORTED,
                         "OrmQuery cannot filter \"%s\" with operator %d: it "
                         "takes one value; build an OrmSelect for IN, NOT IN "
                         "and BETWEEN",
                         clause->property_name, (gint) clause->op);
            return FALSE;
        }

        if (!first)
        {
            g_string_append (sql, " AND ");
        }
        first = FALSE;

        /*
         * ILIKE is PostgreSQL's.  Elsewhere both sides are lowered and
         * compared with LIKE, which is what ILIKE means, rather than
         * trusting a collation to be case-insensitive.
         */
        fold_case = op == ORM_OP_ILIKE && dialect != ORM_DIALECT_POSTGRES;

        if (fold_case)
            g_string_append (sql, "LOWER(");
        orm_sql_append_identifier (sql, clause->column_name, quote_char);
        if (fold_case)
            g_string_append_c (sql, ')');
        g_string_append_c (sql, ' ');
        g_string_append (sql, fold_case ? "LIKE" : op_sql);

        /* Add parameter placeholder if needed */
        if (op != ORM_OP_IS_NULL && op != ORM_OP_IS_NOT_NULL)
        {
            *params = g_list_append (*params,
                                     clause->value != NULL
                                         ? orm_value_copy (clause->value)
                                         : orm_value_new_null ());
            g_string_append_c (sql, ' ');
            if (fold_case)
                g_string_append (sql, "LOWER(");
            orm_sql_append_placeholder (sql, dialect, g_list_length (*params));
            if (fold_case)
                g_string_append_c (sql, ')');
        }
    }

    return TRUE;
}

/*
 * Build the SELECT SQL for this query.
 */
static gchar *
build_select_sql (OrmQuery        *self,
                  OrmDialectType   dialect,
                  GList          **out_params,
                  GError         **error)
{
    GString *sql;
    GList *params = NULL;
    GList *l;
    gboolean first;

    *out_params = NULL;

    if (self->mapper == NULL)
    {
        g_set_error (error, ORM_ERROR, ORM_ERROR_MAPPER_ERROR,
                     "No mapper configured for query");
        return NULL;
    }

    sql = g_string_new ("SELECT * FROM ");
    query_append_table (self, sql, dialect);

    /* WHERE clause */
    if (!query_append_where (self, sql, dialect, &params, error))
    {
        g_list_free_full (params, (GDestroyNotify) orm_value_free);
        g_string_free (sql, TRUE);
        return NULL;
    }

    /* ORDER BY clause */
    if (self->order_by != NULL)
    {
        g_string_append (sql, " ORDER BY ");
        first = TRUE;

        for (l = self->order_by; l != NULL; l = l->next)
        {
            OrderClause *clause = l->data;

            if (!first)
            {
                g_string_append (sql, ", ");
            }
            first = FALSE;

            orm_sql_append_identifier (sql, clause->column_name,
                                       orm_sql_identifier_quote_char (dialect));
            g_string_append (sql, clause->order == ORM_SORT_DESC ? " DESC" : " ASC");
        }
    }

    /* LIMIT and OFFSET */
    orm_sql_append_limit_offset (sql, dialect, self->limit_value,
                                 self->offset_value);

    *out_params = params;
    return g_string_free (sql, FALSE);
}

/*
 * Create an object from a result row, through the session.
 *
 * The session's identity map decides: a row the session already holds
 * comes back as that same object, unchanged (any modification the
 * caller has made to it stands, and is written by the next flush);
 * any other row becomes a new object attached to the session and
 * snapshotted, so that changing it and committing writes the change.
 * Before, every result was a new object the session had never heard
 * of, and a change to it was silently dropped by commit (VENTURE #901).
 */
static GObject *
row_to_object (OrmQuery *self,
               OrmRow   *row)
{
    GObject *object;
    GObject *existing;
    GList *props;
    GList *l;
    OrmProperty *pk_prop;
    g_autoptr(OrmValue) pk_value = NULL;

    /* Build the object from the row */
    object = g_object_new (self->gtype, NULL);
    props = orm_mapper_get_properties (self->mapper);

    for (l = props; l != NULL; l = l->next)
    {
        OrmProperty *prop = ORM_PROPERTY (l->data);
        const gchar *col_name = orm_property_get_column_name (prop);
        const gchar *prop_name = orm_property_get_property_name (prop);
        OrmValue *value = orm_row_get_value_by_name (row, col_name);

        if (value != NULL && ORM_IS_SERIALIZABLE (object))
        {
            gboolean success;

            success = orm_serializable_set_property_value (ORM_SERIALIZABLE (object),
                                                            prop_name, value);
            if (!success)
            {
                g_warning ("Failed to deserialize property '%s' from column '%s'",
                           prop_name, col_name);
                /*
                 * Continue to other properties rather than failing entirely.
                 * Some properties may be optional or have default values.
                 */
            }
        }
    }

    if (!ORM_IS_SERIALIZABLE (object))
    {
        return object;
    }

    /*
     * The key is read back off the object, not the row, so it has the
     * same type as the keys the session files objects under elsewhere
     * (a boolean or datetime column comes out of SQLite as an integer
     * or a string).
     */
    pk_prop = orm_mapper_get_primary_key_property (self->mapper);
    if (pk_prop != NULL)
    {
        pk_value = orm_serializable_get_property_value (ORM_SERIALIZABLE (object),
                                                        orm_property_get_property_name (pk_prop));
        if (pk_value != NULL && orm_value_is_null (pk_value))
        {
            g_clear_pointer (&pk_value, orm_value_free);
        }
    }

    if (pk_value != NULL)
    {
        existing = orm_session_lookup_identity (self->session, self->gtype, pk_value);
        if (existing != NULL)
        {
            g_object_unref (object);
            return g_object_ref (existing);
        }
    }

    orm_session_attach_loaded (self->session, object, pk_value);
    return object;
}

/**
 * orm_query_all:
 * @self: An #OrmQuery
 * @error: Return location for error
 *
 * Executes the query and returns all matching objects.  %NULL is also
 * the empty list: @error tells a failure, one while the rows were being
 * read included, from a query nothing matched.
 *
 * Returns: (transfer full) (element-type GObject) (nullable): List of objects
 */
GList *
orm_query_all (OrmQuery  *self,
               GError   **error)
{
    g_autofree gchar *sql = NULL;
    GList *params = NULL;
    g_autoptr(OrmResult) result = NULL;
    GList *objects = NULL;
    OrmConnection *conn;

    g_return_val_if_fail (ORM_IS_QUERY (self), NULL);

    sql = build_select_sql (self, query_dialect (self), &params, error);
    if (sql == NULL)
    {
        return NULL;
    }

    conn = orm_session_get_connection (self->session);
    result = orm_connection_query_with_params (conn, sql, params, error);
    g_list_free_full (params, (GDestroyNotify) orm_value_free);

    if (result == NULL)
    {
        return NULL;
    }

    while (orm_result_next (result))
    {
        OrmRow *row = orm_result_get_row (result);
        GObject *object = row_to_object (self, row);
        objects = g_list_append (objects, object);
    }

    /* Half a list is not an answer, and an empty one is a wrong one */
    if (!orm_result_check (result, error))
    {
        g_list_free_full (objects, g_object_unref);
        return NULL;
    }

    return objects;
}

/**
 * orm_query_first:
 * @self: An #OrmQuery
 * @error: Return location for error
 *
 * Executes the query and returns the first matching object.
 *
 * Returns: (transfer full) (nullable): The first object, or %NULL
 */
GObject *
orm_query_first (OrmQuery  *self,
                 GError   **error)
{
    gint original_limit;
    GList *results;
    GObject *object = NULL;

    g_return_val_if_fail (ORM_IS_QUERY (self), NULL);

    /* Temporarily set limit to 1 */
    original_limit = self->limit_value;
    self->limit_value = 1;

    results = orm_query_all (self, error);

    self->limit_value = original_limit;

    if (results != NULL)
    {
        object = g_object_ref (results->data);
        g_list_free_full (results, g_object_unref);
    }

    return object;
}

/**
 * orm_query_one:
 * @self: An #OrmQuery
 * @error: Return location for error
 *
 * Executes the query and returns exactly one object.
 * Sets an error if no object or multiple objects are found.
 *
 * Returns: (transfer full) (nullable): The single object
 */
GObject *
orm_query_one (OrmQuery  *self,
               GError   **error)
{
    GList *results;
    GObject *object = NULL;
    GError *local_error = NULL;

    g_return_val_if_fail (ORM_IS_QUERY (self), NULL);

    results = orm_query_all (self, &local_error);
    if (local_error != NULL)
    {
        g_propagate_error (error, local_error);
        return NULL;
    }

    if (results == NULL)
    {
        g_set_error (error, ORM_ERROR, ORM_ERROR_NOT_FOUND,
                     "No result found");
        return NULL;
    }

    if (g_list_length (results) != 1)
    {
        g_set_error (error, ORM_ERROR, ORM_ERROR_QUERY_FAILED,
                     "Expected exactly one result, got %u",
                     g_list_length (results));
        g_list_free_full (results, g_object_unref);
        return NULL;
    }

    object = g_object_ref (results->data);
    g_list_free_full (results, g_object_unref);

    return object;
}

/**
 * orm_query_one_or_none:
 * @self: An #OrmQuery
 * @error: Return location for error
 *
 * Executes the query and returns one object or none.
 * Sets an error if multiple objects are found.
 *
 * Returns: (transfer full) (nullable): The object or %NULL
 */
GObject *
orm_query_one_or_none (OrmQuery  *self,
                       GError   **error)
{
    GList *results;
    GObject *object = NULL;

    g_return_val_if_fail (ORM_IS_QUERY (self), NULL);

    results = orm_query_all (self, error);
    if (results == NULL)
    {
        return NULL;
    }

    if (g_list_length (results) > 1)
    {
        g_set_error (error, ORM_ERROR, ORM_ERROR_QUERY_FAILED,
                     "Expected at most one result, got %u",
                     g_list_length (results));
        g_list_free_full (results, g_object_unref);
        return NULL;
    }

    if (results != NULL)
    {
        object = g_object_ref (results->data);
    }
    g_list_free_full (results, g_object_unref);

    return object;
}

/**
 * orm_query_count:
 * @self: An #OrmQuery
 * @error: Return location for error
 *
 * Returns the count of matching objects.
 *
 * Returns: The count, or -1 on error
 */
gint64
orm_query_count (OrmQuery  *self,
                 GError   **error)
{
    GString *sql;
    g_autofree gchar *sql_text = NULL;
    GList *params = NULL;
    g_autoptr(OrmResult) result = NULL;
    OrmConnection *conn;
    OrmValue *value;
    OrmDialectType dialect;
    gint64 count;

    g_return_val_if_fail (ORM_IS_QUERY (self), -1);

    if (self->mapper == NULL)
    {
        g_set_error (error, ORM_ERROR, ORM_ERROR_MAPPER_ERROR,
                     "No mapper configured");
        return -1;
    }

    dialect = query_dialect (self);
    sql = g_string_new ("SELECT COUNT(*) FROM ");
    query_append_table (self, sql, dialect);

    /* WHERE clause */
    if (!query_append_where (self, sql, dialect, &params, error))
    {
        g_list_free_full (params, (GDestroyNotify) orm_value_free);
        g_string_free (sql, TRUE);
        return -1;
    }

    conn = orm_session_get_connection (self->session);

    /*
     * g_string_free with FALSE hands back the buffer, so it needs an
     * owner.  Passed straight as an argument it has none and leaks on
     * every call.
     */
    sql_text = g_string_free (sql, FALSE);
    sql = NULL;

    result = orm_connection_query_with_params (conn, sql_text, params, error);
    g_list_free_full (params, (GDestroyNotify) orm_value_free);

    if (result == NULL)
    {
        return -1;
    }

    value = orm_result_get_scalar (result);
    if (value == NULL)
    {
        return orm_result_check (result, error) ? 0 : -1;
    }

    count = orm_value_get_integer (value);
    orm_value_free (value);

    return count;
}

/**
 * orm_query_exists:
 * @self: An #OrmQuery
 * @error: Return location for error
 *
 * Checks if any matching objects exist.
 *
 * Returns: %TRUE if at least one object matches; %FALSE when none does,
 *   and with @error set when that could not be found out
 */
gboolean
orm_query_exists (OrmQuery  *self,
                  GError   **error)
{
    gint64 count;

    g_return_val_if_fail (ORM_IS_QUERY (self), FALSE);

    count = orm_query_count (self, error);
    return count > 0;
}

/**
 * orm_query_delete:
 * @self: An #OrmQuery
 * @error: Return location for error
 *
 * Deletes all matching rows with one DELETE statement.  Objects the
 * session already holds for those rows stay attached; expunge them.
 *
 * A DELETE takes no LIMIT or OFFSET, so a query with either is refused
 * with %ORM_ERROR_NOT_SUPPORTED and deletes nothing.  An ordering has no
 * bearing on which rows go, and is ignored.
 *
 * Returns: Number of deleted rows, or -1 on error
 */
gint64
orm_query_delete (OrmQuery  *self,
                  GError   **error)
{
    GString *sql;
    GList *params = NULL;
    OrmConnection *conn;
    OrmDialectType dialect;

    g_return_val_if_fail (ORM_IS_QUERY (self), -1);

    if (self->mapper == NULL)
    {
        g_set_error (error, ORM_ERROR, ORM_ERROR_MAPPER_ERROR,
                     "No mapper configured");
        return -1;
    }

    /* Left out of the statement, they would delete every matching row */
    if (self->limit_value >= 0 || self->offset_value > 0)
    {
        g_set_error (error, ORM_ERROR, ORM_ERROR_NOT_SUPPORTED,
                     "OrmQuery cannot delete with a limit or an offset");
        return -1;
    }

    dialect = query_dialect (self);
    sql = g_string_new ("DELETE FROM ");
    query_append_table (self, sql, dialect);

    /* WHERE clause */
    if (!query_append_where (self, sql, dialect, &params, error))
    {
        g_list_free_full (params, (GDestroyNotify) orm_value_free);
        g_string_free (sql, TRUE);
        return -1;
    }

    conn = orm_session_get_connection (self->session);
    if (!orm_connection_execute_with_params (conn, sql->str, params, error))
    {
        g_string_free (sql, TRUE);
        g_list_free_full (params, (GDestroyNotify) orm_value_free);
        return -1;
    }

    g_string_free (sql, TRUE);
    g_list_free_full (params, (GDestroyNotify) orm_value_free);

    /*
     * The rows the statement deleted.  This returned 0 always, so a
     * caller testing "nothing matched" was told so every time
     * (VENTURE #911).  Objects the session holds for deleted rows stay
     * attached; expunge them, as no synchronisation is attempted.
     */
    return orm_connection_get_changes (conn);
}

/**
 * orm_query_get_sql:
 * @self: An #OrmQuery
 *
 * Gets the generated SQL for debugging, for the session's dialect.
 *
 * Returns: (transfer full) (nullable): The SQL string, or %NULL when
 *   the query cannot be built
 */
gchar *
orm_query_get_sql (OrmQuery *self)
{
    GList *params = NULL;
    gchar *sql;

    g_return_val_if_fail (ORM_IS_QUERY (self), NULL);

    sql = build_select_sql (self, query_dialect (self), &params, NULL);
    g_list_free_full (params, (GDestroyNotify) orm_value_free);

    return sql;
}

/**
 * orm_query_compile:
 * @self: An #OrmQuery
 * @dialect: The dialect to write the SQL for
 * @params: (out) (element-type OrmValue) (optional): Parameter values
 * @error: Return location for error
 *
 * Compiles the query's SELECT for @dialect, as orm_select_compile()
 * does for an #OrmSelect: names quoted for @dialect, and every value
 * bound, with "$n" placeholders on PostgreSQL and "?" elsewhere.
 *
 * Returns: (transfer full) (nullable): The SQL, or %NULL with @error set
 */
gchar *
orm_query_compile (OrmQuery        *self,
                   OrmDialectType   dialect,
                   GList          **params,
                   GError         **error)
{
    GList *values = NULL;
    gchar *sql;

    g_return_val_if_fail (ORM_IS_QUERY (self), NULL);

    sql = build_select_sql (self, dialect, &values, error);

    if (params != NULL)
        *params = values;
    else
        g_list_free_full (values, (GDestroyNotify) orm_value_free);

    return sql;
}
