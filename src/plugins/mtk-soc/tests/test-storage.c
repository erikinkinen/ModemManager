/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/*
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details:
 *
 * Copyright (C) 2026 Erik Inkinen <erik.inkinen@erikinkinen.fi>
 */

/* Synthetic factory and mutable data only. */
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <gio/gio.h>
#include <glib/gstdio.h>

#include "mm-mt6293-storage.h"

void register_storage_tests (void);

static void
put (GByteArray *a, guint offset, guint32 value)
{
    value = GUINT32_TO_LE (value);
    memcpy (a->data + offset, &value, sizeof (value));
}

static void
add (GByteArray *a, const gchar *path, const gchar *data)
{
    guint32 fields[] = {
        GUINT32_TO_LE (strlen (path)),
        GUINT32_TO_LE (data ? strlen (data) : 0),
        GUINT32_TO_LE (data ? 2 : 1),
    };

    g_byte_array_append (a, (guint8 *) fields, sizeof (fields));
    g_byte_array_append (a, (const guint8 *) path, strlen (path));
    if (data)
        g_byte_array_append (a, (const guint8 *) data, strlen (data));
}

static GByteArray *
snapshot (gboolean reorder, const gchar *identity)
{
    const guint8 header[32] = "MTKMD1F1";
    GByteArray *a = g_byte_array_new ();

    g_byte_array_append (a, header, sizeof (header));
    put (a, 12, 17);
    put (a, 16, 16384);
    put (a, 20, 1);
    add (a, "Z", NULL);
    add (a, "X", NULL);
    add (a, "Y", NULL);
    add (a, "V", NULL);
    add (a, "U", NULL);
    add (a, "W", NULL);
    add (a, "T", NULL);
    add (a, "Z/NVRAM", NULL);
    add (a, "Z/NVRAM/NVD_IMEI", NULL);
    if (!reorder)
        add (a, "Z/NVRAM/NVD_IMEI/B", "synthetic");
    add (a, "Z/NVRAM/NVD_IMEI/A", identity);
    if (reorder)
        add (a, "Z/NVRAM/NVD_IMEI/B", "synthetic");
    add (a, "Z/test", "original");
    add (a, "Z/removed", "deleted");
    add (a, "Z/dir", NULL);
    add (a, "Z/dir/lower", "hidden");
    add (a, "W/firmware", reorder ? "changed" : "image");
    add (a, "V/empty", "");
    return a;
}

static void
seal (GByteArray *a)
{
    g_autoptr(GChecksum) sum = g_checksum_new (G_CHECKSUM_SHA256);
    guint8 digest[32];
    gsize length = sizeof (digest);

    put (a, 8, a->len + length);
    g_checksum_update (sum, a->data, a->len);
    g_checksum_get_digest (sum, digest, &length);
    g_byte_array_append (a, digest, length);
}

static void
prepare (const gchar *dir, GByteArray *a, gboolean valid)
{
    g_autoptr(GError) error = NULL;
    guint blocks = 42;

    if (valid) {
        g_assert_true (mm_mt6293_storage_prepare (dir, a->data, a->len, &blocks, &error));
        g_assert_no_error (error);
        g_assert_cmpuint (blocks, ==, 16384);
    } else {
        g_assert_false (mm_mt6293_storage_prepare (dir, a->data, a->len, &blocks, &error));
        g_assert_nonnull (error);
        g_assert_cmpuint (blocks, ==, 0);
    }
}

static void
remove_tree (const gchar *dir)
{
    g_autoptr(GDir) stream = g_dir_open (dir, 0, NULL);
    const gchar *name;

    g_assert_nonnull (stream);
    while ((name = g_dir_read_name (stream))) {
        g_autofree gchar *path = g_build_filename (dir, name, NULL);
        struct stat st;

        g_assert_cmpint (lstat (path, &st), ==, 0);
        if (S_ISDIR (st.st_mode))
            remove_tree (path);
        else
            g_assert_cmpint (unlink (path), ==, 0);
    }
    g_assert_cmpint (rmdir (dir), ==, 0);
}

static void
contents (const gchar *dir, const gchar *path, const gchar *expected)
{
    g_autofree gchar *file = g_build_filename (dir, path, NULL);
    g_autofree gchar *data = NULL;
    struct stat st;

    if (!expected) {
        g_assert_false (g_file_test (file, G_FILE_TEST_EXISTS));
        return;
    }
    g_assert_true (g_file_get_contents (file, &data, NULL, NULL));
    g_assert_cmpstr (data, ==, expected);
    g_assert_cmpint (stat (file, &st), ==, 0);
    g_assert_cmpint (st.st_mode & 0777, ==, 0600);
    g_assert_cmpuint (st.st_uid, ==, geteuid ());
}

static void
test_archive (void)
{
    static const guint32 invalid[][2] = {
        { 0, 0 }, { 12, 0 }, { 12, 16 }, { 12, 18 }, { 12, 4097 },
        { 16, 0 }, { 16, 16385 }, { 20, 0 }, { 20, 3 }, { 24, 1 }, { 28, 1 },
        { 32, 0 }, { 32, G_MAXUINT32 }, { 36, 1 }, { 36, G_MAXUINT32 },
        { 40, 0 }, { 40, 2 }, { 40, 3 },
    };
    static const gchar *const bad[] = {
        "", "Q", "/Z", "Z/", "Z/.", "Z/../file", "Z//double", "Z/space\t",
        "Z/\\bad", "Z/test", "Z/test/child", "Z/missing/child",
        "Z/\177", "Z/\200", "Z/NVRAM/NVD_IMEI",
    };
    g_autofree gchar *dir = g_dir_make_tmp ("mm-storage-XXXXXX", NULL);
    g_autoptr(GByteArray) good = snapshot (FALSE, "mock");
    guint i, blocks;

    for (i = 0; i < G_N_ELEMENTS (invalid); i++) {
        g_autoptr(GByteArray) a = snapshot (FALSE, "mock");

        put (a, invalid[i][0], invalid[i][1]);
        seal (a);
        prepare (dir, a, FALSE);
    }
    for (i = 0; i < G_N_ELEMENTS (bad); i++) {
        g_autoptr(GByteArray) a = snapshot (FALSE, "mock");

        add (a, bad[i], "extra");
        put (a, 12, 18);
        seal (a);
        prepare (dir, a, FALSE);
    }
    for (i = 0; i < 3; i++) {
        g_autoptr(GByteArray) a = snapshot (FALSE, "mock");

        a->data[44] = (guint8[]) { 'X', 'P', 0 }[i];
        seal (a);
        prepare (dir, a, FALSE);
    }
    seal (good);
    for (i = 0; i < good->len; i++)
        g_assert_false (mm_mt6293_storage_prepare (dir, good->data, i, &blocks, NULL));
    good->data[good->len - 1] ^= 1;
    prepare (dir, good, FALSE);
    contents (dir, "files", NULL);
    remove_tree (dir);
}

static void
test_reuse (void)
{
    g_autofree gchar *dir = g_dir_make_tmp ("mm-storage-XXXXXX", NULL);
    g_autofree gchar *stale = g_build_filename (dir, ".import-old", NULL);
    g_autofree gchar *removed = g_build_filename (dir, "files/Z/removed", NULL);
    g_autofree gchar *mutable = g_build_filename (dir, "files/Z/test", NULL);
    g_autofree gchar *marker = g_build_filename (dir, "files/.complete", NULL);
    g_autoptr(GByteArray) original = snapshot (FALSE, "mock");
    g_autoptr(GByteArray) other = snapshot (FALSE, "different");
    g_autoptr(GByteArray) updated = snapshot (TRUE, "mock");

    seal (original);
    seal (other);
    seal (updated);
    g_assert_cmpint (mkdir (stale, 0700), ==, 0);
    prepare (dir, original, TRUE);
    contents (dir, "files/Z/test", "original");
    contents (dir, "files/V/empty", "");
    g_assert_cmpint (unlink (removed), ==, 0);
    g_assert_true (g_file_set_contents (mutable, "user", -1, NULL));
    g_assert_cmpint (chmod (mutable, 0600), ==, 0);
    prepare (dir, updated, TRUE);
    prepare (dir, other, FALSE);
    original->data[original->len - 1] ^= 1;
    prepare (dir, original, FALSE);
    contents (dir, "files/Z/removed", NULL);
    contents (dir, "files/Z/test", "user");
    contents (dir, "files/W/firmware", "image");
    g_assert_true (g_file_test (stale, G_FILE_TEST_IS_DIR));
    g_assert_cmpint (unlink (marker), ==, 0);
    prepare (dir, updated, FALSE);
    contents (dir, "files/Z/test", "user");
    remove_tree (dir);
}

static void
test_unsafe (void)
{
    g_autofree gchar *dir = g_dir_make_tmp ("mm-storage-XXXXXX", NULL);
    g_autofree gchar *files = g_build_filename (dir, "files", NULL);
    g_autofree gchar *drive = g_build_filename (dir, "files/T", NULL);
    g_autofree gchar *linkpath = g_build_filename (dir, "files/U/link", NULL);
    g_autofree gchar *src = g_build_filename (dir, "files/Z/test", NULL);
    g_autoptr(GByteArray) a = snapshot (FALSE, "mock");

    seal (a);
    g_assert_cmpint (symlink (dir, files), ==, 0);
    prepare (dir, a, FALSE);
    g_assert_cmpint (unlink (files), ==, 0);
    g_assert_cmpint (mkdir (files, 0700), ==, 0);
    prepare (dir, a, FALSE);
    g_assert_cmpint (rmdir (files), ==, 0);
    g_assert_cmpint (chmod (dir, 0755), ==, 0);
    prepare (dir, a, FALSE);
    g_assert_cmpint (chmod (dir, 0700), ==, 0);
    prepare (dir, a, TRUE);
    g_assert_cmpint (symlink (src, linkpath), ==, 0);
    prepare (dir, a, FALSE);
    g_assert_cmpint (unlink (linkpath), ==, 0);
    g_assert_cmpint (link (src, linkpath), ==, 0);
    prepare (dir, a, FALSE);
    g_assert_cmpint (unlink (linkpath), ==, 0);
    g_assert_cmpint (mkfifo (linkpath, 0600), ==, 0);
    prepare (dir, a, FALSE);
    g_assert_cmpint (unlink (linkpath), ==, 0);
    g_assert_cmpint (rmdir (drive), ==, 0);
    prepare (dir, a, FALSE);
    g_assert_cmpint (symlink ("Z", drive), ==, 0);
    prepare (dir, a, FALSE);
    contents (dir, "files/Z/test", "original");
    remove_tree (dir);
}

static void
test_migration (void)
{
    g_autofree gchar *dir = g_dir_make_tmp ("mm-storage-XXXXXX", NULL);
    g_autofree gchar *z = g_build_filename (dir, "Z", NULL);
    g_autofree gchar *u = g_build_filename (dir, "U", NULL);
    g_autofree gchar *test = g_build_filename (dir, "Z/test", NULL);
    g_autofree gchar *whiteout = g_build_filename (dir, "Z/removed", NULL);
    g_autofree gchar *opaque = g_build_filename (dir, "Z/dir", NULL);
    g_autofree gchar *upper = g_build_filename (dir, "Z/dir/upper", NULL);
    g_autofree gchar *plain = g_build_filename (dir, "U/plain", NULL);
    g_autofree gchar *unsafe = g_build_filename (dir, "U/bad", NULL);
    g_autoptr(GByteArray) a = snapshot (FALSE, "mock");

    seal (a);
    g_assert_cmpint (mkdir (z, 0700), ==, 0);
    prepare (dir, a, FALSE);
    g_assert_cmpint (mkdir (u, 0700), ==, 0);
    g_assert_cmpint (mkdir (opaque, 0700), ==, 0);
    g_assert_true (g_file_set_contents (upper, "new", -1, NULL));
    g_assert_true (g_file_set_contents (plain, "local", -1, NULL));
    g_assert_true (g_file_set_contents (test, "changed", -1, NULL));
    g_assert_cmpint (chmod (test, 0644), ==, 0);
    g_assert_cmpint (symlink (test, unsafe), ==, 0);
    prepare (dir, a, FALSE);
    g_assert_cmpint (unlink (unsafe), ==, 0);
    g_assert_cmpint (link (test, unsafe), ==, 0);
    prepare (dir, a, FALSE);
    g_assert_cmpint (unlink (unsafe), ==, 0);
    g_assert_true (g_file_set_contents (unsafe, "", 0, NULL));
    g_assert_cmpint (truncate (unsafe, 16 * 1024 * 1024 + 1), ==, 0);
    prepare (dir, a, FALSE);
    g_assert_cmpint (unlink (unsafe), ==, 0);
    contents (dir, "files", NULL);
    g_assert_true (g_file_set_contents (whiteout, "", 0, NULL));
    if (setxattr (whiteout, "user.overlay.whiteout", "", 0, 0)) {
        g_test_skip ("Temporary filesystem lacks user overlay attributes");
        remove_tree (dir);
        return;
    }
    g_assert_cmpint (setxattr (opaque, "user.overlay.opaque", "y", 1, 0), ==, 0);
    g_assert_cmpint (setxattr (test, "user.overlay.metacopy", "", 0, 0), ==, 0);
    prepare (dir, a, FALSE);
    g_assert_cmpint (removexattr (test, "user.overlay.metacopy"), ==, 0);
    prepare (dir, a, TRUE);
    contents (dir, "files/Z/test", "changed");
    contents (dir, "files/Z/removed", NULL);
    contents (dir, "files/Z/dir/lower", NULL);
    contents (dir, "files/Z/dir/upper", "new");
    contents (dir, "files/U/plain", "local");
    contents (dir, "files/Z/NVRAM/NVD_IMEI/A", "mock");
    g_assert_true (g_file_test (whiteout, G_FILE_TEST_IS_REGULAR));
    g_assert_cmpint (getxattr (opaque, "user.overlay.opaque", NULL, 0), ==, 1);
    g_assert_true (g_file_set_contents (test, "stale", -1, NULL));
    prepare (dir, a, TRUE);
    contents (dir, "files/Z/test", "changed");
    remove_tree (dir);
}

void
register_storage_tests (void)
{
    g_test_add_func ("/mt6293/storage/archive", test_archive);
    g_test_add_func ("/mt6293/storage/reuse", test_reuse);
    g_test_add_func ("/mt6293/storage/unsafe", test_unsafe);
    g_test_add_func ("/mt6293/storage/migration", test_migration);
}
