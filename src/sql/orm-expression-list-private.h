/* orm-expression-list-private.h
 *
 * Copyright 2026 Zach Podbielniak
 *
 * This file is part of orm-glib.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef ORM_EXPRESSION_LIST_PRIVATE_H
#define ORM_EXPRESSION_LIST_PRIVATE_H

#include "orm-expression.h"

G_BEGIN_DECLS

/*
 * The right side of IN and NOT IN: "(a, b, c)".  Made by
 * orm_column_element_in(); not installed, no API promise.
 */
#define ORM_TYPE_EXPRESSION_LIST (orm_expression_list_get_type ())

G_GNUC_INTERNAL
G_DECLARE_FINAL_TYPE (OrmExpressionList, orm_expression_list,
                      ORM, EXPRESSION_LIST, OrmExpression)

G_GNUC_INTERNAL
OrmExpression * orm_expression_list_new (GList *items);

G_GNUC_INTERNAL
gboolean orm_expression_list_is_empty (OrmExpressionList *self);

G_END_DECLS

#endif /* ORM_EXPRESSION_LIST_PRIVATE_H */
