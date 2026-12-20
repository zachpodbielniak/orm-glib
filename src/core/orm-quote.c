/* orm-quote.c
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


#include "orm-quote-private.h"

/*
 * orm_sql_identifier_quote_char:
 * @dialect: the dialect the SQL is for
 *
 * MySQL quotes identifiers with backticks (a double quote is a string
 * there unless ANSI_QUOTES is on); SQLite and PostgreSQL use the
 * standard double quote.
 */
gchar
orm_sql_identifier_quote_char (OrmDialectType dialect)
{
    switch (dialect)
    {
    case ORM_DIALECT_MYSQL:
        return '`';
    case ORM_DIALECT_SQLITE:
    case ORM_DIALECT_POSTGRES:
        return '"';
    }

    return '"';
}

/*
 * orm_sql_append_identifier:
 * @out: the statement being built
 * @identifier: the name, as the caller gave it
 * @quote_char: the dialect's identifier quote
 *
 * Appends @identifier quoted, doubling every @quote_char inside it --
 * the doubling is SQL's way of writing a literal quote character, and
 * it is what keeps a hostile name inside its own quotes.
 */
void
orm_sql_append_identifier (GString     *out,
                           const gchar *identifier,
                           gchar        quote_char)
{
    const gchar *p;

    g_string_append_c (out, quote_char);
    for (p = identifier; p != NULL && *p != '\0'; p++)
    {
        if (*p == quote_char)
            g_string_append_c (out, quote_char);
        g_string_append_c (out, *p);
    }
    g_string_append_c (out, quote_char);
}

/*
 * orm_sql_quote_identifier:
 * @identifier: the name
 * @dialect: the dialect the SQL is for
 *
 * Returns: (transfer full): @identifier quoted and escaped for @dialect
 */
gchar *
orm_sql_quote_identifier (const gchar    *identifier,
                          OrmDialectType  dialect)
{
    GString *out;

    out = g_string_new (NULL);
    orm_sql_append_identifier (out, identifier,
                               orm_sql_identifier_quote_char (dialect));
    return g_string_free (out, FALSE);
}
