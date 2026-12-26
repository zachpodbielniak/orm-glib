/* orm-ddl-private.h
 *
 * Copyright 2026 Zach Podbielniak
 *
 * This file is part of orm-glib.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef ORM_DDL_PRIVATE_H
#define ORM_DDL_PRIVATE_H

#include "../schema/orm-column.h"
#include "../schema/orm-primary-key.h"
#include "../schema/orm-table.h"

G_BEGIN_DECLS

/*
 * How a CREATE TABLE writes the table's primary key, decided once for the
 * three DDL compilers.  Not installed; no API promise.
 */
G_GNUC_INTERNAL
OrmPrimaryKey * orm_ddl_table_key (OrmTable   *table,
                                   OrmColumn **inline_column);

G_END_DECLS

#endif /* ORM_DDL_PRIVATE_H */
