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

#include <string.h>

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

/*
 * orm_sql_append_string_literal:
 * @out: the statement being built
 * @str: the text, as the caller gave it
 * @dialect: the dialect the SQL is for
 *
 * Appends @str as a single-quoted string literal.  A quote is doubled
 * on every dialect.  On MySQL a backslash is doubled as well: MySQL's
 * default sql_mode treats a backslash in a literal as an escape, so an
 * undoubled one could escape the quote after it and end the literal
 * early -- which is how "\' OR 1=1 -- " used to match every row.
 * (Under NO_BACKSLASH_ESCAPES a doubled backslash is stored as two,
 * which is wrong data but never SQL; bound parameters avoid both.)
 *
 * SQLite never treats a backslash specially, and neither does
 * PostgreSQL with standard_conforming_strings on, its default since
 * 9.1.
 */
void
orm_sql_append_string_literal (GString        *out,
                               const gchar    *str,
                               OrmDialectType  dialect)
{
    const gchar *p;

    g_string_append_c (out, '\'');
    for (p = str; p != NULL && *p != '\0'; p++)
    {
        if (*p == '\'')
            g_string_append_c (out, '\'');
        else if (*p == '\\' && dialect == ORM_DIALECT_MYSQL)
            g_string_append_c (out, '\\');
        g_string_append_c (out, *p);
    }
    g_string_append_c (out, '\'');
}

/*
 * orm_sql_quote_string_literal:
 * @str: the text
 * @dialect: the dialect the SQL is for
 *
 * Returns: (transfer full): @str as a string literal for @dialect
 */
gchar *
orm_sql_quote_string_literal (const gchar    *str,
                              OrmDialectType  dialect)
{
    GString *out;

    out = g_string_new (NULL);
    orm_sql_append_string_literal (out, str, dialect);
    return g_string_free (out, FALSE);
}

/*
 * orm_sql_append_placeholder:
 * @out: the statement being built
 * @dialect: the dialect the SQL is for
 * @index: the parameter's 1-based position in the bound list
 *
 * Appends "$@index" on PostgreSQL and "?" elsewhere.  Numbering by the
 * position in the list is what keeps the text and the values in step,
 * so a builder calls this right after appending the value.
 */
void
orm_sql_append_placeholder (GString        *out,
                            OrmDialectType  dialect,
                            guint           index)
{
    if (dialect == ORM_DIALECT_POSTGRES)
        g_string_append_printf (out, "$%u", index);
    else
        g_string_append_c (out, '?');
}

/*
 * orm_sql_append_limit_offset:
 * @out: the statement being built
 * @dialect: the dialect the SQL is for
 * @limit: the most rows to return, or a negative number for all
 * @offset: how many rows to skip
 *
 * Appends " LIMIT n OFFSET m", or what of it is needed.  To skip rows and
 * return all the rest, SQLite wants LIMIT -1 and MySQL, whose manual says
 * to use "some large number", the largest there is.
 */
void
orm_sql_append_limit_offset (GString        *out,
                             OrmDialectType  dialect,
                             gint64          limit,
                             gint64          offset)
{
    if (limit >= 0)
        g_string_append_printf (out, " LIMIT %" G_GINT64_FORMAT, limit);
    else if (offset > 0 && dialect == ORM_DIALECT_SQLITE)
        g_string_append (out, " LIMIT -1");
    else if (offset > 0 && dialect == ORM_DIALECT_MYSQL)
        g_string_append (out, " LIMIT 18446744073709551615");

    if (offset > 0)
        g_string_append_printf (out, " OFFSET %" G_GINT64_FORMAT, offset);
}

/*
 * orm_double_to_buffer:
 * @value: the number
 * @buffer: (out caller-allocates) (array length=buffer_len): destination
 * @buffer_len: size of @buffer; %G_ASCII_DTOSTR_BUF_SIZE always suffices
 *
 * Writes the shortest of three precisions that reads back as @value, in
 * the C locale: 0.1 stays "0.1", and nothing is ever rounded.
 *
 * Returns: (transfer none): @buffer
 */
gchar *
orm_double_to_buffer (gdouble  value,
                      gchar   *buffer,
                      gsize    buffer_len)
{
    static const gchar * const formats[] = { "%.15g", "%.16g", "%.17g" };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS (formats); i++)
    {
        g_ascii_formatd (buffer, (gint) buffer_len, formats[i], value);

        if (g_ascii_strtod (buffer, NULL) == value)
            break;
    }

    return buffer;
}

/*
 * orm_double_to_string:
 * @value: the number
 *
 * Returns: (transfer full): @value as orm_double_to_buffer() writes it
 */
gchar *
orm_double_to_string (gdouble value)
{
    gchar buffer[G_ASCII_DTOSTR_BUF_SIZE];

    return g_strdup (orm_double_to_buffer (value, buffer, sizeof buffer));
}

/*
 * orm_datetime_to_text:
 * @datetime: the datetime
 * @dialect: the dialect of the database it is for
 *
 * The text a backend reads @datetime from, as the same instant.
 *
 * MySQL's DATETIME takes neither a "Z" nor "+02" -- strict mode refuses
 * the value -- and PostgreSQL's TIMESTAMP takes the offset and ignores
 * it, storing the local time.  Neither column keeps a zone, so both get
 * UTC, which is how orm_datetime_from_text() reads them.  SQLite keeps
 * the text itself, and with it the offset.
 *
 * Returns: (transfer full): the text
 */
gchar *
orm_datetime_to_text (GDateTime      *datetime,
                      OrmDialectType  dialect)
{
    g_autoptr(GDateTime) utc = NULL;

    if (dialect == ORM_DIALECT_SQLITE)
        return g_date_time_format_iso8601 (datetime);

    utc = g_date_time_to_utc (datetime);

    if (dialect == ORM_DIALECT_MYSQL)
        return g_strdup_printf ("%04d-%02d-%02d %02d:%02d:%02d.%06d",
                                g_date_time_get_year (utc),
                                g_date_time_get_month (utc),
                                g_date_time_get_day_of_month (utc),
                                g_date_time_get_hour (utc),
                                g_date_time_get_minute (utc),
                                g_date_time_get_second (utc),
                                g_date_time_get_microsecond (utc));

    return g_date_time_format_iso8601 (utc);
}

/*
 * orm_datetime_from_text:
 * @text: (nullable): a date and time as a database writes it
 *
 * Reads ISO 8601, with a "T" or a space between date and time.  Text
 * without a zone is UTC: that is what SQLite's CURRENT_TIMESTAMP is, and
 * what the drivers convert to before they write to a column that keeps no
 * zone.  GLib refuses such text unless it is told a zone, so it used to
 * load as NULL.  A date alone is its midnight.
 *
 * Returns: (transfer full) (nullable): the datetime, or %NULL when @text
 *   is not one
 */
GDateTime *
orm_datetime_from_text (const gchar *text)
{
    g_autoptr(GTimeZone) utc = NULL;
    g_autofree gchar    *midnight = NULL;

    if (text == NULL || *text == '\0')
        return NULL;

    /* "YYYY-MM-DD", the text of a DATE column: GLib wants a time too */
    if (strlen (text) == 10 && text[4] == '-' && text[7] == '-')
    {
        midnight = g_strconcat (text, "T00:00:00", NULL);
        text = midnight;
    }

    utc = g_time_zone_new_utc ();

    return g_date_time_new_from_iso8601 (text, utc);
}
