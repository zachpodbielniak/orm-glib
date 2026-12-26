/* test-mysql-wire.c
 *
 * Copyright 2026 Zach Podbielniak
 *
 * This file is part of orm-glib.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * What the MySQL driver sends, and how it reads answers, without a
 * server: a thread speaks just enough of the client/server protocol on a
 * loopback socket.  It answers by the text of the statement:
 *
 *   SELECT ...   one row of a TEXT and a BLOB column
 *   CALL ...     the same, then the status a procedure ends with
 *   anything     an OK that says 3 rows changed and 7 was generated
 *
 * and it keeps the text of the last string parameter bound.  Whether the
 * driver left something unread is for the client library to say: it
 * refuses the next command.
 *
 * Needs ENABLE_MYSQL=1; skipped otherwise.
 */

#include <glib.h>
#include <gio/gio.h>
#include <string.h>

#include "orm.h"

#ifdef ORM_ENABLE_MYSQL

#define COM_QUIT         (0x01)
#define COM_QUERY        (0x03)
#define COM_STMT_PREPARE (0x16)
#define COM_STMT_EXECUTE (0x17)
#define COM_STMT_CLOSE   (0x19)

#define STATUS_AUTOCOMMIT   (0x0002)
#define STATUS_MORE_RESULTS (0x0008)

#define FIELD_TYPE_BLOB (252)
#define CHARSET_BINARY  (63)
#define CHARSET_UTF8MB4 (45)

/* The row of every SELECT: a TEXT column and a BLOB one */
static const gchar  row_text[] = "some text";
static const guint8 row_blob[] = { 'a', 0x00, 0xff, 'b' };

typedef struct
{
    GSocketListener *listener;
    guint16          port;
    GThread         *thread;
    GOutputStream   *out;
    guint8           sequence;
    gchar           *sql;           /* The last statement prepared */

    /* Written by the thread before it answers, read after the answer */
    gchar           *last_param;
    guint            executed;      /* Prepared statements run */
} FakeServer;

static void
put_int (GByteArray *out,
         guint32     value,
         guint       bytes)
{
    guint i;

    for (i = 0; i < bytes; i++)
    {
        guint8 byte = (guint8) (value >> (8 * i));

        g_byte_array_append (out, &byte, 1);
    }
}

/* A length-encoded string; everything here is shorter than 251 */
static void
put_string (GByteArray    *out,
            gconstpointer  data,
            gsize          length)
{
    put_int (out, (guint32) length, 1);
    g_byte_array_append (out, data, (guint) length);
}

/* Sends @payload as one packet, and empties it for the next */
static void
send_packet (FakeServer *server,
             GByteArray *payload)
{
    g_autoptr(GByteArray) packet = g_byte_array_new ();

    put_int (packet, payload->len, 3);
    put_int (packet, server->sequence++, 1);
    g_byte_array_append (packet, payload->data, payload->len);

    g_output_stream_write_all (server->out, packet->data, packet->len,
                               NULL, NULL, NULL);
    g_byte_array_set_size (payload, 0);
}

static void
send_ok (FakeServer *server,
         guint       changes,
         guint       insert_id)
{
    g_autoptr(GByteArray) packet = g_byte_array_new ();

    put_int (packet, 0x00, 1);
    put_int (packet, changes, 1);
    put_int (packet, insert_id, 1);
    put_int (packet, STATUS_AUTOCOMMIT, 2);
    put_int (packet, 0, 2);
    send_packet (server, packet);
}

static void
send_eof (FakeServer *server,
          guint       status)
{
    g_autoptr(GByteArray) packet = g_byte_array_new ();

    put_int (packet, 0xfe, 1);
    put_int (packet, 0, 2);
    put_int (packet, status, 2);
    send_packet (server, packet);
}

static void
send_column (FakeServer  *server,
             const gchar *name,
             guint        charset)
{
    g_autoptr(GByteArray) packet = g_byte_array_new ();

    put_string (packet, "def", 3);
    put_string (packet, "", 0);
    put_string (packet, "t", 1);
    put_string (packet, "t", 1);
    put_string (packet, name, strlen (name));
    put_string (packet, name, strlen (name));
    put_int (packet, 0x0c, 1);
    put_int (packet, charset, 2);
    put_int (packet, 65535, 4);
    put_int (packet, FIELD_TYPE_BLOB, 1);
    put_int (packet, 0, 2);
    put_int (packet, 0, 1);
    put_int (packet, 0, 2);
    send_packet (server, packet);
}

static void
send_columns (FakeServer *server)
{
    send_column (server, "body", CHARSET_UTF8MB4);
    send_column (server, "data", CHARSET_BINARY);
    send_eof (server, STATUS_AUTOCOMMIT);
}

/* One result set with the row, as text or as a prepared statement's */
static void
send_rows (FakeServer *server,
           gboolean    prepared,
           guint       status)
{
    g_autoptr(GByteArray) packet = g_byte_array_new ();

    put_int (packet, 2, 1);
    send_packet (server, packet);
    send_columns (server);

    /* A binary row starts with a zero and a bitmap of its NULLs */
    if (prepared)
        put_int (packet, 0, 2);
    put_string (packet, row_text, strlen (row_text));
    put_string (packet, row_blob, sizeof row_blob);
    send_packet (server, packet);

    send_eof (server, status);
}

static guint
count_placeholders (const gchar *sql)
{
    guint n = 0;

    for (; *sql != '\0'; sql++)
        n += (*sql == '?');

    return n;
}

static void
send_prepared (FakeServer *server)
{
    g_autoptr(GByteArray) packet = g_byte_array_new ();
    gboolean              select = g_str_has_prefix (server->sql, "SELECT");
    guint                 n_params = count_placeholders (server->sql);
    guint                 i;

    put_int (packet, 0x00, 1);
    put_int (packet, 1, 4);
    put_int (packet, select ? 2 : 0, 2);
    put_int (packet, n_params, 2);
    put_int (packet, 0, 1);
    put_int (packet, 0, 2);
    send_packet (server, packet);

    for (i = 0; i < n_params; i++)
        send_column (server, "?", CHARSET_BINARY);
    if (n_params > 0)
        send_eof (server, STATUS_AUTOCOMMIT);
    if (select)
        send_columns (server);
}

/*
 * Keeps the first parameter of an execute, when it is a string: after
 * the command, statement id, flags and iteration count come the NULL
 * bitmap, a 1, two bytes of type for each parameter, and the values.
 */
static void
keep_param (FakeServer   *server,
            const guint8 *body,
            gsize         length)
{
    guint n_params = count_placeholders (server->sql);
    gsize types = 10 + (n_params + 7) / 8 + 1;
    gsize values = types + 2 * n_params;

    g_clear_pointer (&server->last_param, g_free);
    if (n_params == 0 || values >= length || body[types] < 0x0f ||
        values + 1 + body[values] > length)
        return;

    server->last_param = g_strndup ((const gchar *) body + values + 1,
                                    body[values]);
}

static void
send_greeting (FakeServer *server)
{
    g_autoptr(GByteArray) packet = g_byte_array_new ();

    /*
     * Protocol 4.1 with plugin authentication and transactions, several
     * result sets, and a database at connect; no TLS
     */
    guint32 capabilities = 0x00000001 | 0x00000008 | 0x00000200 | 0x00002000 |
                           0x00008000 | 0x00020000 | 0x00080000;

    put_int (packet, 10, 1);
    g_byte_array_append (packet, (const guint8 *) "8.0.0-fake", 11);
    put_int (packet, 1, 4);
    g_byte_array_append (packet, (const guint8 *) "saltsalt", 8);
    put_int (packet, 0, 1);
    put_int (packet, capabilities & 0xffff, 2);
    put_int (packet, CHARSET_UTF8MB4, 1);
    put_int (packet, STATUS_AUTOCOMMIT, 2);
    put_int (packet, capabilities >> 16, 2);
    put_int (packet, 21, 1);
    put_int (packet, 0, 4);
    put_int (packet, 0, 4);
    put_int (packet, 0, 2);
    g_byte_array_append (packet, (const guint8 *) "saltsaltsalt", 13);
    g_byte_array_append (packet, (const guint8 *) "mysql_native_password", 22);
    send_packet (server, packet);
}

static gpointer
fake_server_thread (gpointer data)
{
    FakeServer                   *server = (FakeServer *) data;
    g_autoptr(GSocketConnection)  connection = NULL;
    GInputStream                 *in;
    gboolean                      greeted = FALSE;

    connection = g_socket_listener_accept (server->listener, NULL, NULL, NULL);
    if (connection == NULL)
        return NULL;

    in = g_io_stream_get_input_stream (G_IO_STREAM (connection));
    server->out = g_io_stream_get_output_stream (G_IO_STREAM (connection));
    send_greeting (server);

    while (TRUE)
    {
        guint8             header[4];
        g_autofree guint8 *body = NULL;
        gsize              length;
        gsize              got;

        if (!g_input_stream_read_all (in, header, sizeof header, &got, NULL, NULL) ||
            got != sizeof header)
            break;

        length = (gsize) header[0] | ((gsize) header[1] << 8) | ((gsize) header[2] << 16);
        body = g_malloc0 (length + 1);
        if (!g_input_stream_read_all (in, body, length, &got, NULL, NULL) ||
            got != length)
            break;
        server->sequence = (guint8) (header[3] + 1);

        /* The first packet is who the client is; let them in */
        if (!greeted)
        {
            greeted = TRUE;
            send_ok (server, 0, 0);
            continue;
        }

        if (length == 0 || body[0] == COM_QUIT)
            break;

        switch (body[0])
        {
        case COM_QUERY:
            if (g_str_has_prefix ((const gchar *) body + 1, "SELECT"))
            {
                send_rows (server, FALSE, STATUS_AUTOCOMMIT);
            }
            else if (g_str_has_prefix ((const gchar *) body + 1, "CALL"))
            {
                send_rows (server, FALSE, STATUS_AUTOCOMMIT | STATUS_MORE_RESULTS);
                send_ok (server, 0, 0);
            }
            else
            {
                send_ok (server, 3, 7);
            }
            break;

        case COM_STMT_PREPARE:
            g_free (server->sql);
            server->sql = g_strdup ((const gchar *) body + 1);
            send_prepared (server);
            break;

        case COM_STMT_EXECUTE:
            keep_param (server, body, length);
            server->executed++;
            if (g_str_has_prefix (server->sql, "SELECT"))
            {
                send_rows (server, TRUE, STATUS_AUTOCOMMIT);
            }
            else if (g_str_has_prefix (server->sql, "CALL"))
            {
                send_rows (server, TRUE, STATUS_AUTOCOMMIT | STATUS_MORE_RESULTS);
                send_ok (server, 0, 0);
            }
            else
            {
                send_ok (server, 3, 7);
            }
            break;

        case COM_STMT_CLOSE:
            /* The one command that has no answer */
            break;

        default:
            send_ok (server, 0, 0);
            break;
        }
    }

    return NULL;
}

/* Starts the server on a loopback port of its own and connects to it */
static OrmConnection *
fake_server_connect (FakeServer  *server,
                     OrmEngine  **engine)
{
    g_autoptr(GError)          error = NULL;
    g_autoptr(GInetAddress)    loopback = NULL;
    g_autoptr(GSocketAddress)  address = NULL;
    g_autoptr(GSocketAddress)  bound = NULL;
    g_autofree gchar          *url = NULL;
    OrmConnection             *connection;

    memset (server, 0, sizeof *server);

    loopback = g_inet_address_new_loopback (G_SOCKET_FAMILY_IPV4);
    address = g_inet_socket_address_new (loopback, 0);
    server->listener = g_socket_listener_new ();
    g_socket_listener_add_address (server->listener, address,
                                   G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP,
                                   NULL, &bound, &error);
    g_assert_no_error (error);
    server->port = g_inet_socket_address_get_port (G_INET_SOCKET_ADDRESS (bound));
    server->thread = g_thread_new ("fake-mysql", fake_server_thread, server);

    url = g_strdup_printf ("mysql://tester@127.0.0.1:%u/db", server->port);
    *engine = orm_engine_new (url, &error);
    g_assert_no_error (error);
    connection = orm_engine_connect (*engine, &error);
    g_assert_no_error (error);

    return connection;
}

static void
fake_server_stop (FakeServer *server)
{
    g_thread_join (server->thread);
    g_socket_listener_close (server->listener);
    g_object_unref (server->listener);
    g_free (server->sql);
    g_free (server->last_param);
}

/* Reads the row through @result: text is text, and bytes are bytes */
static void
check_row (OrmResult *result)
{
    g_autoptr(GBytes)  expected = g_bytes_new (row_blob, sizeof row_blob);
    OrmRow            *row;
    OrmValue          *body;
    OrmValue          *data;

    g_assert_nonnull (result);
    g_assert_cmpint (orm_result_get_column_type (result, 0), ==, ORM_VALUE_STRING);
    g_assert_cmpint (orm_result_get_column_type (result, 1), ==, ORM_VALUE_BLOB);
    g_assert_cmpstr (orm_result_get_column_type_name (result, 0), ==, "TEXT");
    g_assert_cmpstr (orm_result_get_column_type_name (result, 1), ==, "BLOB");

    g_assert_true (orm_result_next (result));
    row = orm_result_get_row (result);
    body = orm_row_get_value_by_name (row, "body");
    data = orm_row_get_value_by_name (row, "data");
    g_assert_cmpint (orm_value_get_value_type (body), ==, ORM_VALUE_STRING);
    g_assert_cmpstr (orm_value_get_string (body), ==, row_text);
    g_assert_cmpint (orm_value_get_value_type (data), ==, ORM_VALUE_BLOB);
    g_assert_true (g_bytes_equal (orm_value_get_blob (data), expected));
    g_assert_false (orm_result_next (result));
}

/*
 * TEXT and BLOB share a type code, and every TEXT column was read as a
 * blob, which a string property does not take.
 */
static void
test_wire_text_is_text (void)
{
    g_autoptr(GError)    error = NULL;
    g_autoptr(OrmEngine) engine = NULL;
    g_autoptr(OrmResult) plain = NULL;
    g_autoptr(OrmResult) prepared = NULL;
    OrmConnection       *connection;
    FakeServer           server;
    GList               *params;

    connection = fake_server_connect (&server, &engine);

    plain = orm_connection_query (connection, "SELECT body, data FROM t", &error);
    g_assert_no_error (error);
    check_row (plain);

    params = g_list_append (NULL, orm_value_new_integer (1));
    prepared = orm_connection_query_with_params (connection,
                                                 "SELECT body, data FROM t WHERE id = ?",
                                                 params, &error);
    g_assert_no_error (error);
    check_row (prepared);
    g_list_free_full (params, (GDestroyNotify) orm_value_free);

    /* A result keeps its connection open, which the server waits for */
    g_clear_object (&plain);
    g_clear_object (&prepared);
    g_object_unref (connection);
    fake_server_stop (&server);
}

/*
 * The count was read after the statement was closed, and closing it had
 * set the count to -1, which orm_query_delete() documents as an error.
 */
static void
test_wire_changes (void)
{
    g_autoptr(GError)    error = NULL;
    g_autoptr(OrmEngine) engine = NULL;
    OrmConnection       *connection;
    FakeServer           server;
    GList               *params;

    connection = fake_server_connect (&server, &engine);

    params = g_list_append (NULL, orm_value_new_string ("old"));
    g_assert_true (orm_connection_execute_with_params (connection,
                                                       "DELETE FROM t WHERE name = ?",
                                                       params, &error));
    g_assert_no_error (error);
    g_assert_cmpstr (server.last_param, ==, "old");
    g_assert_cmpint (orm_connection_get_changes (connection), ==, 3);
    g_assert_cmpint (orm_connection_get_last_insert_rowid (connection), ==, 7);
    g_list_free_full (params, (GDestroyNotify) orm_value_free);

    g_assert_true (orm_connection_execute (connection, "SELECT 1", &error));
    g_assert_no_error (error);
    g_assert_cmpint (orm_connection_get_changes (connection), ==, 0);

    g_assert_true (orm_connection_execute (connection, "DELETE FROM t", &error));
    g_assert_no_error (error);
    g_assert_cmpint (orm_connection_get_changes (connection), ==, 3);
    g_assert_cmpint (orm_connection_get_last_insert_rowid (connection), ==, 7);

    g_object_unref (connection);
    fake_server_stop (&server);
}

/* DATETIME takes no zone: "Z" is refused and "+02" is another instant */
static void
test_wire_datetime_parameter (void)
{
    g_autoptr(GError)    error = NULL;
    g_autoptr(OrmEngine) engine = NULL;
    g_autoptr(GTimeZone) zone = g_time_zone_new_offset (2 * 60 * 60);
    g_autoptr(GDateTime) datetime = NULL;
    OrmConnection       *connection;
    FakeServer           server;
    GList               *params;

    connection = fake_server_connect (&server, &engine);

    datetime = g_date_time_new (zone, 2026, 1, 1, 1, 30, 5.25);
    params = g_list_append (NULL, orm_value_new_datetime (datetime));
    g_assert_true (orm_connection_execute_with_params (connection,
                                                       "INSERT INTO t VALUES (?)",
                                                       params, &error));
    g_assert_no_error (error);
    g_assert_cmpstr (server.last_param, ==, "2025-12-31 23:30:05.250000");
    g_list_free_full (params, (GDestroyNotify) orm_value_free);

    g_object_unref (connection);
    fake_server_stop (&server);
}

/*
 * A result nobody asked for has to be read all the same, and so has what
 * a procedure sends after its rows, or the connection takes no more.
 */
static void
test_wire_results_are_drained (void)
{
    g_autoptr(GError)    error = NULL;
    g_autoptr(OrmEngine) engine = NULL;
    g_autoptr(OrmResult) result = NULL;
    g_autoptr(OrmResult) prepared = NULL;
    OrmConnection       *connection;
    FakeServer           server;
    GList               *params;
    guint                i;

    static const gchar * const statements[] = {
        "SELECT body, data FROM t", "CALL proc()", "DELETE FROM t"
    };

    connection = fake_server_connect (&server, &engine);

    for (i = 0; i < G_N_ELEMENTS (statements); i++)
    {
        g_assert_true (orm_connection_execute (connection, statements[i], &error));
        g_assert_no_error (error);
    }

    result = orm_connection_query (connection, "CALL proc()", &error);
    g_assert_no_error (error);
    check_row (result);
    g_assert_true (orm_connection_execute (connection, "DELETE FROM t", &error));
    g_assert_no_error (error);

    /* The same with a parameter, which is a prepared statement */
    params = g_list_append (NULL, orm_value_new_integer (1));
    prepared = orm_connection_query_with_params (connection, "CALL proc(?)",
                                                 params, &error);
    g_assert_no_error (error);
    check_row (prepared);
    g_assert_true (orm_connection_execute_with_params (connection, "CALL proc(?)",
                                                       params, &error));
    g_assert_no_error (error);
    g_assert_true (orm_connection_execute (connection, "DELETE FROM t", &error));
    g_assert_no_error (error);
    g_list_free_full (params, (GDestroyNotify) orm_value_free);

    /* A result keeps its connection open, which the server waits for */
    g_clear_object (&result);
    g_clear_object (&prepared);
    g_object_unref (connection);
    fake_server_stop (&server);
}

/* The client library reads one bind per placeholder, given or not */
static void
test_wire_parameter_count (void)
{
    g_autoptr(GError)    error = NULL;
    g_autoptr(OrmEngine) engine = NULL;
    OrmConnection       *connection;
    FakeServer           server;
    GList               *params = NULL;
    guint                i;

    connection = fake_server_connect (&server, &engine);

    for (i = 1; i <= 3; i++)
    {
        gboolean ok;

        params = g_list_append (params, orm_value_new_integer (i));
        ok = orm_connection_execute_with_params (connection,
                                                 "INSERT INTO t VALUES (?, ?)",
                                                 params, &error);
        g_assert_true (ok == (i == 2));
        if (ok)
            g_assert_no_error (error);
        else
            g_assert_error (error, ORM_ERROR, ORM_ERROR_BIND);
        g_clear_error (&error);
    }
    g_assert_cmpuint (server.executed, ==, 1);
    g_list_free_full (params, (GDestroyNotify) orm_value_free);

    g_object_unref (connection);
    fake_server_stop (&server);
}

#else

static void
test_wire_skipped (void)
{
    g_test_skip ("needs a build with ENABLE_MYSQL=1");
}

#endif

int
main (int   argc,
      char *argv[])
{
    g_test_init (&argc, &argv, NULL);

#ifdef ORM_ENABLE_MYSQL
    g_test_add_func ("/mysql-wire/text-is-text", test_wire_text_is_text);
    g_test_add_func ("/mysql-wire/changes", test_wire_changes);
    g_test_add_func ("/mysql-wire/datetime-parameter", test_wire_datetime_parameter);
    g_test_add_func ("/mysql-wire/results-are-drained", test_wire_results_are_drained);
    g_test_add_func ("/mysql-wire/parameter-count", test_wire_parameter_count);
#else
    g_test_add_func ("/mysql-wire/skipped", test_wire_skipped);
#endif

    return g_test_run ();
}
