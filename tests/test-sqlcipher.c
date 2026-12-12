/* test-sqlcipher.c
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

/*
 * SQLCipher at-rest encryption.
 *
 * The property that matters is negative: a caller that asked for
 * encryption must never end up with plaintext on disk, and a wrong key
 * must fail at connect time rather than at some later query.  On builds
 * without SQLCipher only the refusal paths are exercised.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <glib-object.h>
#include <string.h>

#include "orm.h"

#ifdef ORM_ENABLE_SQLCIPHER
#include <sqlite3.h>
#endif

static const guint8 test_key[ORM_ENGINE_ENCRYPTION_KEY_LEN] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
    0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
    0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f
};

/*
 * make_db_path:
 *
 * Returns a fresh path inside a private temp directory; the directory is
 * returned through @dir so the test can remove both.
 */
static gchar *
make_db_path (gchar **dir)
{
    g_autoptr(GError) error = NULL;

    *dir = g_dir_make_tmp ("orm-sqlcipher-XXXXXX", &error);
    g_assert_no_error (error);
    return g_build_filename (*dir, "enc.db", NULL);
}

/*
 * open_keyed:
 *
 * Opens @path with @key (raw when @raw, else passphrase).  Returns the
 * connection or NULL with @error set.
 */
static OrmConnection *
open_keyed (const gchar  *path,
            const guint8 *key,
            gboolean      raw,
            const gchar  *passphrase,
            GError      **error)
{
    g_autoptr(OrmEngine) engine = NULL;

    engine = orm_engine_new_sqlite (path, error);
    if (engine == NULL)
        return NULL;

    if (raw && !orm_engine_set_encryption_key (engine, key,
                                               ORM_ENGINE_ENCRYPTION_KEY_LEN,
                                               error))
        return NULL;
    if (!raw && passphrase != NULL &&
        !orm_engine_set_encryption_passphrase (engine, passphrase, error))
        return NULL;

    return orm_engine_connect (engine, error);
}

/*
 * file_has_plain_header:
 *
 * A plaintext SQLite file starts with "SQLite format 3\0"; an encrypted
 * one starts with random salt.
 */
static gboolean
file_has_plain_header (const gchar *path)
{
    g_autofree gchar *data = NULL;
    gsize             len = 0;

    g_assert_true (g_file_get_contents (path, &data, &len, NULL));
    return len >= 16 && memcmp (data, "SQLite format 3", 16) == 0;
}

static void
cleanup (const gchar *path,
         const gchar *dir)
{
    g_unlink (path);
    g_rmdir (dir);
}

/* A raw key round-trips and the file on disk is not plaintext. */
static void
test_sqlcipher_raw_key_roundtrip (void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = make_db_path (&dir);
    OrmConnection *conn;
    g_autoptr(OrmResult) result = NULL;

    conn = open_keyed (path, test_key, TRUE, NULL, &error);
    g_assert_no_error (error);
    g_assert_true (orm_connection_execute (conn,
                   "CREATE TABLE t (v TEXT); INSERT INTO t VALUES ('secret-marker')",
                   &error));
    g_assert_no_error (error);
    orm_connection_close (conn);
    g_object_unref (conn);

    g_assert_false (file_has_plain_header (path));

    conn = open_keyed (path, test_key, TRUE, NULL, &error);
    g_assert_no_error (error);
    result = orm_connection_query (conn, "SELECT v FROM t", &error);
    g_assert_no_error (error);
    g_assert_nonnull (result);
    orm_connection_close (conn);
    g_object_unref (conn);

    cleanup (path, dir);
}

/* The wrong key fails at connect time, not later. */
static void
test_sqlcipher_wrong_key (void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = make_db_path (&dir);
    guint8 bad[ORM_ENGINE_ENCRYPTION_KEY_LEN];
    OrmConnection *conn;

    conn = open_keyed (path, test_key, TRUE, NULL, &error);
    g_assert_no_error (error);
    g_assert_true (orm_connection_execute (conn, "CREATE TABLE t (v INTEGER)", &error));
    orm_connection_close (conn);
    g_object_unref (conn);

    memcpy (bad, test_key, sizeof (bad));
    bad[0] ^= 0xff;
    conn = open_keyed (path, bad, TRUE, NULL, &error);
    g_assert_null (conn);
    g_assert_error (error, ORM_ERROR, ORM_ERROR_CONNECTION);

    cleanup (path, dir);
}

/* Opening an encrypted file with no key is refused, not silently empty. */
static void
test_sqlcipher_no_key_refused (void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GError) query_error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = make_db_path (&dir);
    OrmConnection *conn;
    g_autoptr(OrmResult) result = NULL;

    conn = open_keyed (path, test_key, TRUE, NULL, &error);
    g_assert_no_error (error);
    g_assert_true (orm_connection_execute (conn, "CREATE TABLE t (v INTEGER)", &error));
    orm_connection_close (conn);
    g_object_unref (conn);

    conn = open_keyed (path, NULL, FALSE, NULL, &error);
    /*
     * Without a key the driver cannot tell an encrypted file from a corrupt
     * one until it reads a page; either the open or the first query must
     * fail -- it must never return rows.
     */
    if (conn != NULL)
    {
        result = orm_connection_query (conn, "SELECT * FROM t", &query_error);
        g_assert_null (result);
        g_assert_nonnull (query_error);
        orm_connection_close (conn);
        g_object_unref (conn);
    }

    cleanup (path, dir);
}

/* Passphrases work and a different passphrase is refused. */
static void
test_sqlcipher_passphrase (void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = make_db_path (&dir);
    OrmConnection *conn;

    conn = open_keyed (path, NULL, FALSE, "correct horse", &error);
    g_assert_no_error (error);
    g_assert_true (orm_connection_execute (conn, "CREATE TABLE t (v INTEGER)", &error));
    orm_connection_close (conn);
    g_object_unref (conn);

    conn = open_keyed (path, NULL, FALSE, "correct horse", &error);
    g_assert_no_error (error);
    orm_connection_close (conn);
    g_object_unref (conn);

    conn = open_keyed (path, NULL, FALSE, "battery staple", &error);
    g_assert_null (conn);
    g_assert_error (error, ORM_ERROR, ORM_ERROR_CONNECTION);

    cleanup (path, dir);
}

/* Invalid key material is rejected before anything is stored. */
static void
test_sqlcipher_bad_arguments (void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmEngine) engine = orm_engine_new_sqlite (":memory:", &error);

    g_assert_no_error (error);
    g_assert_false (orm_engine_set_encryption_key (engine, test_key, 16, &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_INVALID_OPERATION);
    g_clear_error (&error);

    g_assert_false (orm_engine_set_encryption_passphrase (engine, "", &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_INVALID_OPERATION);
    g_clear_error (&error);

    g_assert_false (orm_engine_is_encrypted (engine));
    g_assert_true (orm_engine_set_encryption_key (engine, test_key,
                   ORM_ENGINE_ENCRYPTION_KEY_LEN, &error));
    g_assert_true (orm_engine_is_encrypted (engine));
    orm_engine_clear_encryption_key (engine);
    g_assert_false (orm_engine_is_encrypted (engine));
}

/* Builds without SQLCipher refuse keys instead of writing plaintext. */
static void
test_sqlcipher_unsupported_refuses (void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(OrmEngine) engine = orm_engine_new_sqlite (":memory:", &error);

    g_assert_no_error (error);
    g_assert_false (orm_engine_set_encryption_key (engine, test_key,
                    ORM_ENGINE_ENCRYPTION_KEY_LEN, &error));
    g_assert_error (error, ORM_ERROR, ORM_ERROR_NOT_SUPPORTED);
    g_assert_false (orm_engine_is_encrypted (engine));
}

/*
 * The guard itself: in this test binary SQLCipher is the only SQLite, so
 * the codec must be reported present (the interposed case is exercised by
 * the lattice/matrix-glib link tests, which load plain libsqlite3 first).
 */
#ifdef ORM_ENABLE_SQLCIPHER
static void
test_sqlcipher_codec_active (void)
{
    g_assert_true (sqlite3_compileoption_used ("HAS_CODEC"));
}
#endif

typedef struct
{
    const gchar *path;
    GError      *error;
} OpenJob;

static gpointer
open_in_thread (gpointer data)
{
    OpenJob *job = data;

    return open_keyed (job->path, test_key, TRUE, NULL, &job->error);
}

/*
 * A connection opened while another holds a lock waits for it (the busy
 * timeout) instead of failing the key check with "database is locked",
 * which reads as a wrong key.
 */
static void
test_sqlcipher_open_while_locked (void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = make_db_path (&dir);
    OrmConnection *holder;
    OrmConnection *late;
    OpenJob job = { NULL, NULL };
    GThread *thread;

    holder = open_keyed (path, test_key, TRUE, NULL, &error);
    g_assert_no_error (error);
    g_assert_true (orm_connection_execute (holder, "CREATE TABLE t (v INTEGER)", &error));
    g_assert_true (orm_connection_execute (holder, "BEGIN EXCLUSIVE", &error));
    g_assert_no_error (error);

    job.path = path;
    thread = g_thread_new ("late-open", open_in_thread, &job);
    g_usleep (300 * 1000);
    g_assert_true (orm_connection_execute (holder, "COMMIT", &error));
    g_assert_no_error (error);
    late = g_thread_join (thread);
    g_assert_no_error (job.error);
    g_assert_nonnull (late);

    orm_connection_close (late);
    g_object_unref (late);
    orm_connection_close (holder);
    g_object_unref (holder);
    cleanup (path, dir);
}

int
main (int   argc,
      char *argv[])
{
    g_test_init (&argc, &argv, NULL);

    if (orm_engine_supports_encryption ())
    {
        g_test_add_func ("/sqlcipher/raw-key-roundtrip", test_sqlcipher_raw_key_roundtrip);
        g_test_add_func ("/sqlcipher/wrong-key", test_sqlcipher_wrong_key);
        g_test_add_func ("/sqlcipher/open-while-locked", test_sqlcipher_open_while_locked);
        g_test_add_func ("/sqlcipher/no-key-refused", test_sqlcipher_no_key_refused);
        g_test_add_func ("/sqlcipher/passphrase", test_sqlcipher_passphrase);
        g_test_add_func ("/sqlcipher/bad-arguments", test_sqlcipher_bad_arguments);
#ifdef ORM_ENABLE_SQLCIPHER
        g_test_add_func ("/sqlcipher/codec-active", test_sqlcipher_codec_active);
#endif
    }
    else
    {
        g_test_add_func ("/sqlcipher/unsupported-refuses", test_sqlcipher_unsupported_refuses);
    }

    return g_test_run ();
}
