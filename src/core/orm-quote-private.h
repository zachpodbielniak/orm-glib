/* orm-quote-private.h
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

#ifndef ORM_QUOTE_PRIVATE_H
#define ORM_QUOTE_PRIVATE_H

#include <glib.h>
#include "orm-enums.h"

G_BEGIN_DECLS

/*
 * The one place an identifier is quoted for SQL text built inside the
 * library.  Six statement builders and three DDL compilers each wrapped
 * a name in quote characters with a printf and never doubled a quote
 * character inside it, so a column, table, constraint or index name
 * containing one closed its own quoting and the rest ran as SQL
 * (VENTURE #813).  Not installed; no API promise.
 */

G_GNUC_INTERNAL
gchar orm_sql_identifier_quote_char (OrmDialectType dialect);

G_GNUC_INTERNAL
void orm_sql_append_identifier (GString     *out,
                                const gchar *identifier,
                                gchar        quote_char);

G_GNUC_INTERNAL
gchar * orm_sql_quote_identifier (const gchar    *identifier,
                                  OrmDialectType  dialect);

/*
 * The one place a string literal is written into SQL text for a dialect
 * (VENTURE #902).  Quote-doubling alone is not enough on MySQL, whose
 * default sql_mode reads a backslash as an escape: "\'" became "\''",
 * the backslash ate one quote and the other closed the literal.
 */
G_GNUC_INTERNAL
void orm_sql_append_string_literal (GString        *out,
                                    const gchar    *str,
                                    OrmDialectType  dialect);

G_GNUC_INTERNAL
gchar * orm_sql_quote_string_literal (const gchar    *str,
                                      OrmDialectType  dialect);

/*
 * The one place a bound-parameter placeholder is written (VENTURE
 * #903).  Every builder wrote "?", which libpq does not accept:
 * PostgreSQL numbers its parameters $1..$n, so no parameterised
 * statement the library built could run there.  @index is 1-based and
 * is the parameter's position in the list handed to the driver.
 */
G_GNUC_INTERNAL
void orm_sql_append_placeholder (GString        *out,
                                 OrmDialectType  dialect,
                                 guint           index);

/*
 * The one place LIMIT and OFFSET are written.  Only PostgreSQL takes an
 * OFFSET without a LIMIT; elsewhere it is a syntax error.  A negative
 * @limit is none, and an @offset of 0 or less skips nothing.
 */
G_GNUC_INTERNAL
void orm_sql_append_limit_offset (GString        *out,
                                  OrmDialectType  dialect,
                                  gint64          limit,
                                  gint64          offset);

/*
 * The one place a double is written as text.  A printf "%g" keeps six
 * digits -- 1234567.89 went to PostgreSQL as 1.23457e+06 -- and writes
 * the decimal separator of the locale (VENTURE #1001).
 */
G_GNUC_INTERNAL
gchar * orm_double_to_buffer (gdouble  value,
                              gchar   *buffer,
                              gsize    buffer_len);

G_GNUC_INTERNAL
gchar * orm_double_to_string (gdouble value);

/*
 * The one place the text of a datetime is read.  A database column with
 * no zone (SQLite's CURRENT_TIMESTAMP, MySQL's DATETIME, PostgreSQL's
 * TIMESTAMP) gives text with none, which is taken as UTC.
 */
G_GNUC_INTERNAL
GDateTime * orm_datetime_from_text (const gchar *text);

G_GNUC_INTERNAL
gchar * orm_datetime_to_text (GDateTime      *datetime,
                              OrmDialectType  dialect);

G_END_DECLS

#endif /* ORM_QUOTE_PRIVATE_H */
