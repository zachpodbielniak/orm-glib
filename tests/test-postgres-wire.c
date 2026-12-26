/* test-postgres-wire.c
 *
 * Copyright 2026 Zach Pobiel
 *
 * This file is part of orm-glib.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * What the PostgreSQL driver sends, and how it reads answers only a real
 * server can give, without a server: a thread speaks just enough of the
 * wire protocol (version 3) on an abstract unix socket.  It keeps the
 * text of the last parameter bound, and treats transactions the way
 * PostgreSQL does -- "FAIL" fails, and a COMMIT after that is answered
 * with the tag ROLLBACK and no error.  A SELECT with parameters gives rows
 * of a bytea and a timestamp.
 *
 * Needs ENABLE_POSTGRES=1; skipped otherwise.
 */

#include <glib.h>
#include <string.h>

#include "orm.h"

#ifdef ORM_ENABLE_POSTGRES

#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct
{
    gint     listener;
    gchar   *name;
    GThread *thread;
    gchar    status;        /* I, T or E, as in ReadyForQuery */
    gchar   *sql;           /* The last statement parsed */

    /* Written by the thread before it answers, read after the answer */
    gchar   *last_param;
} FakeServer;

static gboolean
read_all (gint    fd,
          guint8 *buffer,
          gsize   length)
{
    while (length > 0)
    {
        gssize n = read (fd, buffer, length);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return FALSE;
        buffer += n;
        length -= (gsize) n;
    }

    return TRUE;
}

static guint32
get_u32 (const guint8 *p)
{
    return ((guint32) p[0] << 24) | ((guint32) p[1] << 16) |
           ((guint32) p[2] << 8) | (guint32) p[3];
}

/* Appends one message: its type, its length and @length bytes of body */
static void
put_message (GByteArray  *out,
             gchar        type,
             const gchar *body,
             gsize        length)
{
    guint32 size = g_htonl ((guint32) length + 4);

    g_byte_array_append (out, (const guint8 *) &type, 1);
    g_byte_array_append (out, (const guint8 *) &size, 4);
    g_byte_array_append (out, (const guint8 *) body, (guint) length);
}

/* Runs @sql: a CommandComplete, or an ErrorResponse */
static void
put_outcome (FakeServer  *server,
             GByteArray  *out,
             const gchar *sql)
{
    const gchar *tag = "INSERT 0 1";

    if (g_str_equal (sql, "FAIL"))
    {
        static const gchar body[] = "SERROR\0C23505\0Mrefused\0";

        put_message (out, 'E', body, sizeof body);
        if (server->status == 'T')
            server->status = 'E';
        return;
    }

    if (g_str_equal (sql, "BEGIN"))
    {
        tag = "BEGIN";
        server->status = 'T';
    }
    else if (g_str_equal (sql, "COMMIT"))
    {
        tag = server->status == 'E' ? "ROLLBACK" : "COMMIT";
        server->status = 'I';
    }
    else if (g_str_equal (sql, "ROLLBACK"))
    {
        tag = "ROLLBACK";
        server->status = 'I';
    }

    put_message (out, 'C', tag, strlen (tag) + 1);
}

/* Describes the two columns: type 17 is bytea, 1114 a timestamp */
static void
put_columns (GByteArray *out)
{
    static const gchar body[] =
        "\0\2"
        "data\0" "\0\0\0\0" "\0\0" "\0\0\0\021" "\377\377" "\377\377\377\377" "\0\0"
        "made\0" "\0\0\0\0" "\0\0" "\0\0\004\132" "\0\010" "\377\377\377\377" "\0\0";

    put_message (out, 'T', body, sizeof body - 1);
}

/* The same bytes in both encodings the server has for them, then none */
static void
put_rows (GByteArray *out)
{
    static const gchar * const encoded[] = {
        "\\x6100ff5c", "a\\000\\377\\\\", "\\x"
    };
    static const gchar made[] = "2026-12-25 10:00:00.5";
    guint i;

    for (i = 0; i < G_N_ELEMENTS (encoded); i++)
    {
        g_autoptr(GByteArray) row = g_byte_array_new ();
        guint32               length;

        g_byte_array_append (row, (const guint8 *) "\0\2", 2);
        length = g_htonl ((guint32) strlen (encoded[i]));
        g_byte_array_append (row, (const guint8 *) &length, 4);
        g_byte_array_append (row, (const guint8 *) encoded[i], strlen (encoded[i]));
        length = g_htonl ((guint32) strlen (made));
        g_byte_array_append (row, (const guint8 *) &length, 4);
        g_byte_array_append (row, (const guint8 *) made, strlen (made));
        put_message (out, 'D', (const gchar *) row->data, row->len);
    }
}

/* Keeps the text of the first parameter in a Bind message */
static void
keep_param (FakeServer   *server,
            const guint8 *body)
{
    const guint8 *p = body;
    guint         n_formats;
    guint         n_params;

    p += strlen ((const gchar *) p) + 1;            /* Portal */
    p += strlen ((const gchar *) p) + 1;            /* Statement */
    n_formats = ((guint) p[0] << 8) | p[1];
    p += 2 + 2 * n_formats;
    n_params = ((guint) p[0] << 8) | p[1];
    p += 2;

    g_clear_pointer (&server->last_param, g_free);
    if (n_params > 0 && get_u32 (p) != G_MAXUINT32)
        server->last_param = g_strndup ((const gchar *) p + 4, get_u32 (p));
}

static gpointer
fake_server_thread (gpointer data)
{
    FakeServer *server = (FakeServer *) data;
    guint8      header[5];
    gint        fd;

    fd = accept (server->listener, NULL, NULL);
    if (fd < 0)
        return NULL;

    /* The startup message has no type byte; let whoever it is in */
    if (read_all (fd, header, 4))
    {
        g_autofree guint8     *startup = g_malloc (get_u32 (header));
        g_autoptr(GByteArray)  hello = g_byte_array_new ();

        if (read_all (fd, startup, get_u32 (header) - 4))
        {
            put_message (hello, 'R', "\0\0\0\0", 4);
            put_message (hello, 'Z', "I", 1);
            g_assert_cmpint (write (fd, hello->data, hello->len), ==, hello->len);
        }
    }

    while (read_all (fd, header, 5))
    {
        gsize                  length = get_u32 (header + 1) - 4;
        g_autofree guint8     *body = g_malloc0 (length + 1);
        g_autoptr(GByteArray)  out = g_byte_array_new ();

        if (!read_all (fd, body, length) || header[0] == 'X')
            break;

        switch (header[0])
        {
        case 'Q':
            put_outcome (server, out, (const gchar *) body);
            put_message (out, 'Z', &server->status, 1);
            break;
        case 'P':
            g_free (server->sql);
            server->sql = g_strdup ((const gchar *) body + strlen ((const gchar *) body) + 1);
            put_message (out, '1', "", 0);
            break;
        case 'B':
            keep_param (server, body);
            put_message (out, '2', "", 0);
            break;
        case 'D':
            if (g_str_has_prefix (server->sql, "SELECT"))
                put_columns (out);
            else
                put_message (out, 'n', "", 0);
            break;
        case 'E':
            if (g_str_has_prefix (server->sql, "SELECT"))
                put_rows (out);
            put_outcome (server, out, server->sql);
            break;
        case 'S':
            put_message (out, 'Z', &server->status, 1);
            break;
        default:
            break;
        }

        if (out->len > 0)
            g_assert_cmpint (write (fd, out->data, out->len), ==, out->len);
    }

    close (fd);

    return NULL;
}

/*
 * Starts the server and connects to it.  libpq takes a host beginning
 * with "@" for an abstract unix socket, so nothing touches the network
 * or the disk.
 */
static OrmConnection *
fake_server_connect (FakeServer  *server,
                     OrmEngine  **engine)
{
    g_autoptr(GError)   error = NULL;
    g_autofree gchar   *path = NULL;
    g_autofree gchar   *url = NULL;
    struct sockaddr_un  address;
    socklen_t           length;
    OrmConnection      *connection;

    memset (server, 0, sizeof *server);
    server->status = 'I';
    server->name = g_strdup_printf ("@orm-wire-%d-%08x", (gint) getpid (),
                                    g_random_int ());
    path = g_strdup_printf ("%s/.s.PGSQL.5432", server->name);

    memset (&address, 0, sizeof address);
    address.sun_family = AF_UNIX;
    g_assert_cmpuint (strlen (path), <, sizeof address.sun_path);
    memcpy (address.sun_path + 1, path + 1, strlen (path) - 1);
    length = (socklen_t) (G_STRUCT_OFFSET (struct sockaddr_un, sun_path) + strlen (path));

    server->listener = socket (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    g_assert_cmpint (server->listener, >=, 0);
    g_assert_cmpint (bind (server->listener, (struct sockaddr *) &address, length), ==, 0);
    g_assert_cmpint (listen (server->listener, 1), ==, 0);
    server->thread = g_thread_new ("fake-postgres", fake_server_thread, server);

    url = g_strdup_printf ("postgresql://tester@%s:5432/db", server->name);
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
    close (server->listener);
    g_free (server->name);
    g_free (server->sql);
    g_free (server->last_param);
}

/* "%g" sent 1.23457e+06 for this number (VENTURE #1001) */
static void
test_wire_float_parameter (void)
{
    g_autoptr(GError)    error = NULL;
    g_autoptr(OrmEngine) engine = NULL;
    OrmConnection       *connection;
    FakeServer           server;
    GList               *params;

    connection = fake_server_connect (&server, &engine);

    params = g_list_append (NULL, orm_value_new_float (1234567.89));
    g_assert_true (orm_connection_execute_with_params (connection,
                                                       "INSERT INTO t VALUES ($1)",
                                                       params, &error));
    g_assert_no_error (error);
    g_assert_cmpstr (server.last_param, ==, "1234567.89");
    g_list_free_full (params, (GDestroyNotify) orm_value_free);

    g_object_unref (connection);
    fake_server_stop (&server);
}

/*
 * The server answers COMMIT of a failed transaction with success and the
 * tag ROLLBACK; the driver called that committed (VENTURE #1002).
 */
static void
test_wire_commit_of_failed_transaction (void)
{
    g_autoptr(GError)         error = NULL;
    g_autoptr(OrmEngine)      engine = NULL;
    g_autoptr(OrmTransaction) good = NULL;
    g_autoptr(OrmTransaction) bad = NULL;
    OrmConnection            *connection;
    FakeServer                server;

    connection = fake_server_connect (&server, &engine);

    /* One that is committed, and one the caller rolls back */
    good = orm_connection_begin_transaction (connection, &error);
    g_assert_no_error (error);
    g_assert_true (orm_connection_execute (connection, "INSERT", &error));
    g_assert_true (orm_transaction_commit (good, &error));
    g_assert_no_error (error);

    bad = orm_connection_begin_transaction (connection, &error);
    g_assert_no_error (error);
    g_assert_false (orm_connection_execute (connection, "FAIL", NULL));
    g_assert_false (orm_transaction_commit (bad, &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_TRANSACTION_FAILED);
    g_clear_error (&error);

    /* The usual answer to a failed commit still works, asked for by name */
    g_assert_true (orm_transaction_rollback (bad, &error));
    g_assert_no_error (error);

    /* The query path reads the same answer */
    g_assert_true (orm_connection_execute (connection, "BEGIN", &error));
    g_assert_false (orm_connection_execute (connection, "FAIL", NULL));
    g_assert_null (orm_connection_query (connection, "COMMIT", &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_TRANSACTION_FAILED);

    g_object_unref (connection);
    fake_server_stop (&server);
}

/* A blob was written as bytes and read back as their hexadecimal text */
static void
test_wire_bytea (void)
{
    static const guint8  expected[] = { 'a', 0x00, 0xff, '\\' };
    g_autoptr(GError)    error = NULL;
    g_autoptr(OrmEngine) engine = NULL;
    g_autoptr(OrmResult) result = NULL;
    OrmConnection       *connection;
    FakeServer           server;
    GList               *params;
    guint                i;

    connection = fake_server_connect (&server, &engine);

    params = g_list_append (NULL, orm_value_new_integer (1));
    result = orm_connection_query_with_params (connection,
                                               "SELECT data, made FROM t WHERE id = $1",
                                               params, &error);
    g_assert_no_error (error);
    g_list_free_full (params, (GDestroyNotify) orm_value_free);

    for (i = 0; i < 3; i++)
    {
        g_auto(GValue)     made = G_VALUE_INIT;
        g_autofree gchar  *text = NULL;
        OrmValue          *value;
        GBytes            *bytes;

        g_assert_true (orm_result_next (result));
        value = orm_row_get_value (orm_result_get_row (result), 0);
        g_assert_cmpint (orm_value_get_value_type (value), ==, ORM_VALUE_BLOB);
        bytes = orm_value_get_blob (value);
        g_assert_cmpmem (g_bytes_get_data (bytes, NULL), g_bytes_get_size (bytes),
                         expected, i < 2 ? sizeof expected : 0);

        /* A timestamp has no zone, and is the UTC it was written as */
        value = orm_row_get_value (orm_result_get_row (result), 1);
        g_assert_true (orm_value_to_gvalue_with_type (value, &made, G_TYPE_DATE_TIME));
        text = g_date_time_format_iso8601 (g_value_get_boxed (&made));
        g_assert_cmpstr (text, ==, "2026-12-25T10:00:00.500000Z");
    }
    g_assert_false (orm_result_next (result));

    /* A result keeps its connection open, which the server waits for */
    g_clear_object (&result);
    g_object_unref (connection);
    fake_server_stop (&server);
}

/* TIMESTAMP ignores an offset, so the driver has to have applied it */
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

    datetime = g_date_time_new (zone, 2026, 1, 1, 1, 30, 5.0);
    params = g_list_append (NULL, orm_value_new_datetime (datetime));
    g_assert_true (orm_connection_execute_with_params (connection,
                                                       "INSERT INTO t VALUES ($1)",
                                                       params, &error));
    g_assert_no_error (error);
    g_assert_cmpstr (server.last_param, ==, "2025-12-31T23:30:05Z");
    g_list_free_full (params, (GDestroyNotify) orm_value_free);

    g_object_unref (connection);
    fake_server_stop (&server);
}

#else

static void
test_wire_skipped (void)
{
    g_test_skip ("needs a build with ENABLE_POSTGRES=1");
}

#endif

int
main (int   argc,
      char *argv[])
{
    g_test_init (&argc, &argv, NULL);

#ifdef ORM_ENABLE_POSTGRES
    g_test_add_func ("/postgres-wire/float-parameter", test_wire_float_parameter);
    g_test_add_func ("/postgres-wire/commit-of-failed-transaction",
                     test_wire_commit_of_failed_transaction);
    g_test_add_func ("/postgres-wire/bytea", test_wire_bytea);
    g_test_add_func ("/postgres-wire/datetime-parameter", test_wire_datetime_parameter);
#else
    g_test_add_func ("/postgres-wire/skipped", test_wire_skipped);
#endif

    return g_test_run ();
}
