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

/* Import the bootloader's MT6293 factory snapshot once, before starting MD1. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <linux/fs.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <gio/gio.h>

#include "mm-mt6293-storage.h"

#define DRIVES "ZXYVUWT"
#define MAGIC "MTKMD1F1"
#define DIGEST_SIZE 32
#define MARKER ".complete"
#define MARKER_SIZE (8 + DIGEST_SIZE)
#define DIR_FLAGS (O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW)
#define FILE_FLAGS (O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW)
#define FILE_LIMIT (16 * 1024 * 1024)

typedef int LocalFd;
G_DEFINE_AUTO_CLEANUP_FREE_FUNC (LocalFd, close, -1)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (DIR, closedir)

/* Building a bounded tree before creating anything on disk also lets us
 * apply the old OverlayFS upper without ever deleting a persistent file. */
typedef struct {
    GHashTable *children;
    GBytes *contents;
} Entry;

static void
entry_free (Entry *entry)
{
    g_clear_pointer (&entry->children, g_hash_table_unref);
    g_clear_pointer (&entry->contents, g_bytes_unref);
    g_free (entry);
}

static Entry *
entry_new (GBytes *contents)
{
    Entry *entry = g_new0 (Entry, 1);

    if (contents)
        entry->contents = contents;
    else
        entry->children = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) entry_free);
    return entry;
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (Entry, entry_free)

static guint32
word (const guint8 *p)
{
    guint32 value;

    memcpy (&value, p, sizeof (value));
    return GUINT32_FROM_LE (value);
}

static gboolean
add_record (Entry *root, const guint8 *path, guint size, gboolean directory, guint length)
{
    g_autofree gchar *name = NULL;
    g_auto(GStrv) parts = NULL;
    guint i;

    if (!size || size > 511 || (directory && length))
        return FALSE;
    for (i = 0; i < size; i++)
        if (!g_ascii_isprint (path[i]) || path[i] == '\\')
            return FALSE;
    name = g_strndup ((const gchar *) path, size);
    parts = g_strsplit (name, "/", -1);
    if (strlen (parts[0]) != 1 || !strchr (DRIVES, parts[0][0]) || (!parts[1] && !directory))
        return FALSE;
    for (i = 0; parts[i]; i++) {
        const gchar *part = parts[i];

        if (i >= 16 || !*part || strlen (part) > 255 || !strcmp (part, ".") || !strcmp (part, ".."))
            return FALSE;
        if (!parts[i + 1]) {
            if (g_hash_table_contains (root->children, part))
                return FALSE;
            g_hash_table_insert (root->children, g_strdup (part),
                                 entry_new (directory ? NULL : g_bytes_new_static (path + size, length)));
            return TRUE;
        }
        root = g_hash_table_lookup (root->children, part);
        if (!root || !root->children)
            return FALSE;
    }
    return FALSE;
}

/* Bind the state to this device without coupling it to the firmware version
 * or to mutable NVRAM. Only a digest of the ordered factory identity records
 * goes into the marker, outside every drive visible to the modem. */
static gboolean
identity (Entry *root, guint8 *marker)
{
    static const gchar *const parts[] = { "Z", "NVRAM", "NVD_IMEI" };
    g_autoptr(GChecksum) sum = g_checksum_new (G_CHECKSUM_SHA256);
    g_autoptr(GList) names = NULL;
    gsize size = DIGEST_SIZE;
    gboolean has_data = FALSE;
    GList *it;
    guint i;

    for (i = 0; i < G_N_ELEMENTS (parts); i++) {
        root = g_hash_table_lookup (root->children, parts[i]);
        if (!root || !root->children)
            return FALSE;
    }
    names = g_list_sort (g_hash_table_get_keys (root->children), (GCompareFunc) strcmp);
    for (it = names; it; it = it->next) {
        Entry *entry = g_hash_table_lookup (root->children, it->data);
        guint32 lengths[2];
        gconstpointer data;
        gsize length;

        if (!entry->contents)
            return FALSE;
        data = g_bytes_get_data (entry->contents, &length);
        has_data |= length != 0;
        lengths[0] = GUINT32_TO_LE (strlen (it->data));
        lengths[1] = GUINT32_TO_LE (length);
        g_checksum_update (sum, (const guint8 *) lengths, sizeof (lengths));
        g_checksum_update (sum, it->data, strlen (it->data));
        g_checksum_update (sum, data, length);
    }
    if (!has_data)
        return FALSE;
    memcpy (marker, MAGIC, 8);
    g_checksum_get_digest (sum, marker + 8, &size);
    return TRUE;
}

static gboolean
parse_archive (Entry *root, const guint8 *archive, gsize length, guint8 *marker)
{
    g_autoptr(GChecksum) sum = g_checksum_new (G_CHECKSUM_SHA256);
    guint8 digest[DIGEST_SIZE];
    gsize size = sizeof (digest);
    gsize offset = 32;
    guint i, count;

    if (!archive || length < 32 + DIGEST_SIZE || length > 4 * 1024 * 1024 ||
        memcmp (archive, MAGIC, 8) || word (archive + 8) != length ||
        !(count = word (archive + 12)) || count > 4096 ||
        !word (archive + 16) || word (archive + 16) > 16384 ||
        word (archive + 20) != 1 || word (archive + 24) || word (archive + 28))
        return FALSE;
    length -= DIGEST_SIZE;
    g_checksum_update (sum, archive, length);
    g_checksum_get_digest (sum, digest, &size);
    if (memcmp (digest, archive + length, size))
        return FALSE;

    for (i = 0; i < count; i++) {
        guint32 path, data, type;

        if (length - offset < 12)
            return FALSE;
        path = word (archive + offset);
        data = word (archive + offset + 4);
        type = word (archive + offset + 8);
        offset += 12;
        if (path > length - offset || data > length - offset - path ||
            (type != 1 && type != 2) ||
            !add_record (root, archive + offset, path, type == 1, data))
            return FALSE;
        offset += path + data;
    }
    return offset == length && g_hash_table_size (root->children) == strlen (DRIVES) &&
           identity (root, marker);
}

static gboolean
private_node (struct stat *st, gboolean directory)
{
    return st->st_uid == geteuid () &&
           (directory ? S_ISDIR (st->st_mode) && (st->st_mode & 07777) == 0700 :
                        S_ISREG (st->st_mode) && (st->st_mode & 07777) == 0600 && st->st_nlink == 1);
}

static gboolean
read_full (int fd, guint8 *data, gsize size)
{
    while (size) {
        ssize_t n = read (fd, data, size);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return FALSE;
        size -= n;
        data += n;
    }
    return TRUE;
}

/* Old upper directories may contain Android-owned files. The unprivileged
 * service must not silently lose trusted.overlay attributes or skip files. */
static gboolean
can_migrate (void)
{
    struct __user_cap_header_struct header = { .version = _LINUX_CAPABILITY_VERSION_3 };
    struct __user_cap_data_struct caps[_LINUX_CAPABILITY_U32S_3];

    /* Only the system instance (private state owned by root) can have
     * used privileged OverlayFS mounts with trusted.* metadata. */
    if (geteuid () != 0)
        return TRUE;
    return !syscall (SYS_capget, &header, caps) &&
           (caps[CAP_TO_INDEX (CAP_SYS_ADMIN)].effective & CAP_TO_MASK (CAP_SYS_ADMIN)) &&
           (caps[CAP_TO_INDEX (CAP_DAC_OVERRIDE)].effective & CAP_TO_MASK (CAP_DAC_OVERRIDE));
}

static gboolean
overlay_flags (int fd, gboolean directory, gboolean *hide)
{
    static const gchar *const prefixes[] = { "trusted.overlay.", "user.overlay." };
    static const gchar *const flags[] = { "opaque", "whiteout", "metacopy", "redirect" };
    guint i, j;

    *hide = FALSE;
    for (i = 0; i < G_N_ELEMENTS (prefixes); i++) {
        for (j = 0; j < G_N_ELEMENTS (flags); j++) {
            g_autofree gchar *name = g_strconcat (prefixes[i], flags[j], NULL);
            gchar value;
            ssize_t n = fgetxattr (fd, name, &value, 1);

            if (n < 0 && (errno == ENODATA || errno == ENOTSUP))
                continue;
            if (directory && j == 0 && n == 1 && (value == 'y' || value == 'x'))
                *hide |= value == 'y'; /* 'x' only hints at child whiteouts. */
            else if (!directory && j == 1 && n >= 0)
                *hide = TRUE;
            else
                return FALSE; /* Never copy metadata-only data or redirects. */
        }
    }
    return TRUE;
}

typedef struct {
    guint entries;
    guint64 bytes;
} Budget;

static DIR *
open_stream (int dir)
{
    int fd = openat (dir, ".", DIR_FLAGS);
    DIR *stream;

    if (fd < 0)
        return NULL;
    stream = fdopendir (fd);
    if (!stream)
        close (fd);
    return stream;
}

/* With dest == NULL, validate an existing private tree without changing it.
 * Otherwise merge into the in-memory factory snapshot, never the originals. */
static gboolean
walk_tree (int dir, Entry *dest, gboolean overlay, guint depth, Budget *budget)
{
    g_autoptr(DIR) stream = open_stream (dir);
    gboolean hide;

    if (!stream || depth > 32)
        return FALSE;
    if (overlay) {
        if (!overlay_flags (dir, TRUE, &hide))
            return FALSE;
        if (hide)
            g_hash_table_remove_all (dest->children);
    }
    for (;;) {
        struct dirent *item;
        const gchar *name;
        struct stat st, opened;
        g_auto(LocalFd) fd = -1;
        Entry *child = NULL;

        errno = 0;
        item = readdir (stream);
        if (!item)
            return errno == 0;
        name = item->d_name;
        if (!strcmp (name, ".") || !strcmp (name, ".."))
            continue;
        if (++budget->entries > 16384 || fstatat (dir, name, &st, AT_SYMLINK_NOFOLLOW))
            return FALSE;
        if (overlay && S_ISCHR (st.st_mode) && !st.st_rdev) {
            g_hash_table_remove (dest->children, name);
            continue;
        }
        if ((!S_ISDIR (st.st_mode) && !S_ISREG (st.st_mode)) ||
            (!dest && !private_node (&st, S_ISDIR (st.st_mode))))
            return FALSE;
        if (S_ISREG (st.st_mode)) {
            if (st.st_nlink != 1 || st.st_size < 0 || st.st_size > FILE_LIMIT ||
                (budget->bytes += st.st_size) > 128 * 1024 * 1024)
                return FALSE;
            if (!dest)
                continue;
        }
        fd = openat (dir, name, S_ISDIR (st.st_mode) ? DIR_FLAGS : FILE_FLAGS);
        if (fd < 0 || fstat (fd, &opened) || opened.st_dev != st.st_dev ||
            opened.st_ino != st.st_ino || opened.st_size != st.st_size)
            return FALSE;
        if (S_ISDIR (st.st_mode)) {
            if (dest) {
                child = g_hash_table_lookup (dest->children, name);
                if (!child || !child->children) {
                    child = entry_new (NULL);
                    g_hash_table_replace (dest->children, g_strdup (name), child);
                }
            }
            if (!walk_tree (fd, child, overlay, depth + 1, budget))
                return FALSE;
        } else {
            g_autofree guint8 *data = NULL;

            if (overlay && !overlay_flags (fd, FALSE, &hide))
                return FALSE;
            if (overlay && hide) {
                if (st.st_size)
                    return FALSE;
                g_hash_table_remove (dest->children, name);
                continue;
            }
            data = g_try_malloc (MAX (st.st_size, 1));
            if (!data || !read_full (fd, data, st.st_size))
                return FALSE;
            child = entry_new (g_bytes_new_take (g_steal_pointer (&data), st.st_size));
            g_hash_table_replace (dest->children, g_strdup (name), child);
        }
    }
}

static gboolean
migrate (int state, Entry *root)
{
    Budget budget = { 0 };
    gboolean found = FALSE;
    gboolean z = FALSE;
    gboolean u = FALSE;
    const gchar *p;

    for (p = "ZXYVU"; *p; p++) {
        gchar drive[] = { *p, 0 };
        g_auto(LocalFd) dir = openat (state, drive, DIR_FLAGS);
        Entry *dest;
        struct stat st;

        if (dir < 0) {
            g_autofree gchar *work = NULL;

            if (errno != ENOENT)
                return FALSE;
            work = g_strconcat (drive, ".work", NULL);
            if (!fstatat (state, work, &st, AT_SYMLINK_NOFOLLOW) || errno != ENOENT)
                return FALSE;
            continue;
        }
        if ((!found && !can_migrate ()) || fstat (dir, &st) || !private_node (&st, TRUE))
            return FALSE;
        found = TRUE;
        z |= *p == 'Z';
        u |= *p == 'U';
        dest = g_hash_table_lookup (root->children, drive);
        if (*p == 'U')
            g_hash_table_remove_all (dest->children); /* Plain directory, no lower. */
        if (!walk_tree (dir, dest, *p != 'U', 0, &budget))
            return FALSE;
    }
    return !found || (z && u);
}

static gboolean
check_tree (int files, const guint8 *marker)
{
    g_auto(LocalFd) fd = -1;
    struct stat st;
    guint8 saved[MARKER_SIZE];
    Budget budget = { 0 };
    const gchar *p;

    if (fstat (files, &st) || !private_node (&st, TRUE) ||
        fstatat (files, MARKER, &st, AT_SYMLINK_NOFOLLOW) ||
        !private_node (&st, FALSE) || st.st_size != sizeof (saved))
        return FALSE;
    fd = openat (files, MARKER, FILE_FLAGS);
    if (fd < 0 || !read_full (fd, saved, sizeof (saved)) ||
        memcmp (saved, marker, sizeof (saved)))
        return FALSE;
    for (p = DRIVES; *p; p++) {
        gchar drive[] = { *p, 0 };
        g_auto(LocalFd) dir = openat (files, drive, DIR_FLAGS);

        if (dir < 0 || fstat (dir, &st) || !private_node (&st, TRUE) ||
            !walk_tree (dir, NULL, FALSE, 0, &budget))
            return FALSE;
    }
    return TRUE;
}

static gboolean
write_file (int dir, const gchar *name, const guint8 *data, gsize length)
{
    g_auto(LocalFd) fd = openat (dir, name, O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);

    if (fd < 0)
        return FALSE;
    while (length) {
        ssize_t n = write (fd, data, length);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return FALSE;
        data += n;
        length -= n;
    }
    return !fsync (fd);
}

static gboolean
write_tree (int dir, Entry *parent)
{
    GHashTableIter iter;
    gpointer key, value;

    g_hash_table_iter_init (&iter, parent->children);
    while (g_hash_table_iter_next (&iter, &key, &value)) {
        Entry *child = value;

        if (child->contents) {
            gsize length;
            gconstpointer data = g_bytes_get_data (child->contents, &length);

            if (!write_file (dir, key, data, length))
                return FALSE;
        } else {
            g_auto(LocalFd) fd = -1;

            if (mkdirat (dir, key, 0700))
                return FALSE;
            fd = openat (dir, key, DIR_FLAGS);
            if (fd < 0 || !write_tree (fd, child))
                return FALSE;
        }
    }
    return !fsync (dir);
}

/* Cleanup is confined to the tree created by this invocation. An interrupted
 * import leaves a private, unreferenced directory, never a partial files/. */
static void
discard (int dir, Entry *parent)
{
    GHashTableIter iter;
    gpointer key, value;

    g_hash_table_iter_init (&iter, parent->children);
    while (g_hash_table_iter_next (&iter, &key, &value)) {
        Entry *child = value;

        if (child->contents)
            unlinkat (dir, key, 0);
        else {
            g_auto(LocalFd) fd = openat (dir, key, DIR_FLAGS);

            if (fd >= 0) {
                discard (fd, child);
                unlinkat (dir, key, AT_REMOVEDIR);
            }
        }
    }
}

static gboolean
publish (int state, Entry *root, const guint8 *marker)
{
    g_autofree gchar *id = g_uuid_string_random ();
    g_autofree gchar *name = g_strconcat (".import-", id, NULL);
    g_auto(LocalFd) files = -1;

    if (mkdirat (state, name, 0700))
        return FALSE;
    files = openat (state, name, DIR_FLAGS);
    if (files >= 0 && write_tree (files, root) &&
        write_file (files, MARKER, marker, MARKER_SIZE) && !fsync (files) &&
        check_tree (files, marker) &&
        !syscall (SYS_renameat2, state, name, state, "files", RENAME_NOREPLACE))
        return !fsync (state);
    if (files >= 0) {
        unlinkat (files, MARKER, 0);
        discard (files, root);
    }
    unlinkat (state, name, AT_REMOVEDIR);
    return FALSE;
}

gboolean
mm_mt6293_storage_prepare (const gchar  *state,
                           const guint8 *archive,
                           gsize         length,
                           guint        *blocks,
                           GError      **error)
{
    g_autoptr(Entry) root = entry_new (NULL);
    g_auto(LocalFd) dir = -1;
    g_auto(LocalFd) files = -1;
    struct stat st;
    guint8 marker[MARKER_SIZE];

    g_return_val_if_fail (state && blocks, FALSE);
    *blocks = 0;
    if (!parse_archive (root, archive, length, marker)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                             "Invalid MT6293 factory snapshot");
        return FALSE;
    }
    dir = open (state, DIR_FLAGS);
    if (dir < 0 || fstat (dir, &st) || !private_node (&st, TRUE))
        goto fail;
    files = openat (dir, "files", DIR_FLAGS);
    if (files >= 0) {
        if (!check_tree (files, marker))
            goto fail;
    } else if (errno != ENOENT || !migrate (dir, root) || !publish (dir, root, marker))
        goto fail;
    *blocks = word (archive + 16);
    return TRUE;

fail:
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                         "Cannot prepare private MT6293 modem storage");
    return FALSE;
}
