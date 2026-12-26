/* orm-expression-list.c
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

#include "orm-expression-list-private.h"

/*
 * OrmExpressionList - a parenthesised list of expressions.
 *
 * Its items are compiled in order, so the placeholders of bound values
 * are numbered in the order their values are appended.
 */
struct _OrmExpressionList
{
    OrmExpression parent_instance;

    GList *items;       /* OrmExpression, owned */
};

G_DEFINE_FINAL_TYPE (OrmExpressionList, orm_expression_list, ORM_TYPE_EXPRESSION)

/*
 * Compile the list to "(a, b, c)".  SQL has no empty list; the binary
 * expression that holds this one answers for that case itself.
 */
static gchar *
orm_expression_list_compile_impl (OrmExpression  *expr,
                                  OrmDialectType  dialect,
                                  GList         **params)
{
    OrmExpressionList *self = ORM_EXPRESSION_LIST (expr);
    GString           *sql;
    GList             *l;

    sql = g_string_new ("(");

    for (l = self->items; l != NULL; l = l->next)
    {
        g_autofree gchar *item = NULL;

        item = orm_expression_compile (ORM_EXPRESSION (l->data), dialect, params);
        if (l != self->items)
            g_string_append (sql, ", ");
        g_string_append (sql, item);
    }

    g_string_append_c (sql, ')');

    return g_string_free (sql, FALSE);
}

static OrmExpression *
orm_expression_list_clone_impl (OrmExpression *expr)
{
    return orm_expression_list_new (ORM_EXPRESSION_LIST (expr)->items);
}

static void
orm_expression_list_finalize (GObject *object)
{
    OrmExpressionList *self = ORM_EXPRESSION_LIST (object);

    g_list_free_full (self->items, g_object_unref);

    G_OBJECT_CLASS (orm_expression_list_parent_class)->finalize (object);
}

static void
orm_expression_list_class_init (OrmExpressionListClass *klass)
{
    GObjectClass       *object_class = G_OBJECT_CLASS (klass);
    OrmExpressionClass *expr_class = ORM_EXPRESSION_CLASS (klass);

    object_class->finalize = orm_expression_list_finalize;

    expr_class->compile = orm_expression_list_compile_impl;
    expr_class->clone = orm_expression_list_clone_impl;
}

static void
orm_expression_list_init (OrmExpressionList *self)
{
    self->items = NULL;
}

/*
 * orm_expression_list_new:
 * @items: (element-type OrmExpression) (transfer none): the items, which
 *   are copied
 *
 * Returns: (transfer full): the list
 */
OrmExpression *
orm_expression_list_new (GList *items)
{
    OrmExpressionList *self;
    GList             *l;

    self = g_object_new (ORM_TYPE_EXPRESSION_LIST, NULL);

    for (l = items; l != NULL; l = l->next)
        self->items = g_list_prepend (self->items,
                                      orm_expression_clone (ORM_EXPRESSION (l->data)));
    self->items = g_list_reverse (self->items);

    return ORM_EXPRESSION (self);
}

gboolean
orm_expression_list_is_empty (OrmExpressionList *self)
{
    return self->items == NULL;
}
