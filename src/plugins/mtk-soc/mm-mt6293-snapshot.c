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

/* Shared by the early MT6293 controller and offline state migration. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "mm-mt6293-storage.h"

#define NVMEM_SIZE (4 * 1024 * 1024)

typedef int SnapshotFd;
G_DEFINE_AUTO_CLEANUP_FREE_FUNC (SnapshotFd, close, -1)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (DIR, closedir)

static int
take_fd (int *fd)
{
    int result = *fd;

    *fd = -1;
    return result;
}

/* Provider numbers depend on probe order. Identify the reserved memory by
 * its single, NUL-terminated DT compatible and pin the provider directory
 * before opening the binary attribute. Never choose between duplicates. */
static int
open_snapshot (gboolean *retry)
{
    static const char compatible[] = "volla,yggdrasil-modem-files";
    g_autoptr(DIR) bus = opendir ("/sys/bus/nvmem/devices");
    g_auto(SnapshotFd) snapshot = -1;
    struct stat st;

    if (!bus) {
        *retry = errno == ENOENT;
        return -1;
    }
    for (;;) {
        struct dirent *entry;
        g_auto(SnapshotFd) device = -1;
        g_auto(SnapshotFd) of = -1;
        char value[sizeof (compatible) + 1];
        ssize_t n;

        errno = 0;
        entry = readdir (bus);
        if (!entry) {
            if (errno)
                return -1;
            break;
        }
        if (entry->d_name[0] == '.')
            continue;
        /* Entries in the sysfs bus directory are links to actual devices. */
        device = openat (dirfd (bus), entry->d_name, O_RDONLY | O_CLOEXEC | O_DIRECTORY);
        if (device < 0)
            return -1;
        of = openat (device, "of_node/compatible", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (of < 0) {
            if (errno == ENOENT)
                continue;
            return -1;
        }
        n = read (of, value, sizeof (value));
        if (n < 0)
            return -1;
        if (n != sizeof (compatible) || memcmp (value, compatible, sizeof (compatible)))
            continue;
        if (snapshot >= 0)
            return -1;
        snapshot = openat (device, "nvmem", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (snapshot < 0 || fstat (snapshot, &st) || !S_ISREG (st.st_mode) ||
            st.st_uid || (st.st_mode & 07777) != 0400 || st.st_size != NVMEM_SIZE)
            return -1;
    }
    if (snapshot < 0)
        *retry = TRUE; /* The reserved-memory driver may register after MD1. */
    return take_fd (&snapshot);
}

static gboolean
read_snapshot (int fd, guint8 *data, gsize length)
{
    while (length) {
        ssize_t n = read (fd, data, length);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return FALSE;
        length -= n;
        data += n;
    }
    return TRUE;
}

gboolean
mm_mt6293_storage_import (guint *blocks, gboolean *retry)
{
    g_auto(SnapshotFd) fd = -1;
    g_autofree guint8 *archive = NULL;
    guint8 header[32];
    guint32 length;
    gboolean prepared;

    *retry = FALSE;
    fd = open_snapshot (retry);
    if (fd < 0 || !read_snapshot (fd, header, sizeof (header)))
        return FALSE;
    memcpy (&length, header + 8, sizeof (length));
    length = GUINT32_FROM_LE (length);
    if (length < sizeof (header) + 32 || length > NVMEM_SIZE)
        return FALSE;

    archive = g_malloc (length);
    memcpy (archive, header, sizeof (header));
    prepared = read_snapshot (fd, archive + sizeof (header), length - sizeof (header)) &&
               mm_mt6293_storage_prepare (MM_MT6293_STATE, archive, length, blocks, NULL);
    explicit_bzero (archive, length);
    return prepared;
}

int
mm_mt6293_storage_lock (void)
{
    g_auto(SnapshotFd) lock = -1;
    struct stat st;
    struct statvfs space;

    if (g_mkdir_with_parents (PKGSTATEDIR, 0755) ||
        lstat (PKGSTATEDIR, &st) || !S_ISDIR (st.st_mode) || st.st_uid || (st.st_mode & 0022) ||
        (mkdir (MM_MT6293_STATE, 0700) && errno != EEXIST) ||
        lstat (MM_MT6293_STATE, &st) || !S_ISDIR (st.st_mode) || st.st_uid || (st.st_mode & 07777) != 0700)
        return -1;
    lock = open (MM_MT6293_STATE "/lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock < 0 || fstat (lock, &st) || !S_ISREG (st.st_mode) || st.st_uid ||
        st.st_nlink != 1 || (st.st_mode & 07777) != 0600 || flock (lock, LOCK_EX | LOCK_NB) ||
        fstatvfs (lock, &space) || (guint64) space.f_bavail * space.f_frsize <= 128 * 1024 * 1024)
        return -1;
    return take_fd (&lock);
}
