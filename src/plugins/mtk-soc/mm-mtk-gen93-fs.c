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

/* MT6293 CCCI file requests. All paths stay relative to pre-opened volumes. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include "mm-mtk-gen93-fs.h"

#define PACKET 3456u
#define MESSAGE (16 * PACKET)
#define LIMIT (16 * 1024 * 1024)
#define CREATE 0x10000
#define TRUNCATE 0x20000
#define READ_ONLY 0x100
#define DIRECTORY (O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC)

typedef struct {
    const guint8 *data;
    guint32 size;
} Arg;

typedef struct {
    GByteArray *body;
    guint32 op;
} Slot;

struct _MMMtkGen93Fs {
    int roots[26];
    gboolean writable[26];
    int handles[129];
    guint written;
    guint32 blocks;
    gboolean ready;
    Slot slots[5];
};

MMMtkGen93Fs *
mm_mtk_gen93_fs_new (guint32 blocks)
{
    MMMtkGen93Fs *self;

    if (!blocks || blocks > 16384)
        return NULL;
    self = g_new0 (MMMtkGen93Fs, 1);
    memset (self->roots, -1, sizeof (self->roots));
    memset (self->handles, -1, sizeof (self->handles));
    self->blocks = blocks;
    return self;
}

gboolean
mm_mtk_gen93_fs_volume (MMMtkGen93Fs *self, char drive, int fd, gboolean writable)
{
    struct stat st;

    if (drive < 'A' || drive > 'Z' || !strchr (writable ? "ZVUXY" : "ZXYWVUT", drive) ||
        self->roots[drive - 'A'] != -1 || fstat (fd, &st) || !S_ISDIR (st.st_mode))
        return FALSE;
    self->writable[drive - 'A'] = writable;
    self->roots[drive - 'A'] = fcntl (fd, F_DUPFD_CLOEXEC, 3);
    return self->roots[drive - 'A'] >= 0;
}

void
mm_mtk_gen93_fs_free (MMMtkGen93Fs *self)
{
    guint i;

    for (i = 0; i < G_N_ELEMENTS (self->roots); i++)
        if (self->roots[i] >= 0)
            close (self->roots[i]);
    for (i = 1; i < G_N_ELEMENTS (self->handles); i++)
        if (self->handles[i] >= 0)
            close (self->handles[i]);
    for (i = 0; i < G_N_ELEMENTS (self->slots); i++)
        g_clear_pointer (&self->slots[i].body, g_byte_array_unref);
    g_free (self);
}

gboolean
mm_mtk_gen93_fs_ready (MMMtkGen93Fs *self)
{
    return self->ready;
}

static guint32
word (const guint8 *p)
{
    guint32 n;

    memcpy (&n, p, sizeof (n));
    return GUINT32_FROM_LE (n);
}

static gboolean
parse (const guint8 *p, guint size, Arg args[8], guint *count)
{
    guint i;

    if (size < 4 || (*count = word (p)) > 8)
        return FALSE;
    p += 4;
    size -= 4;
    for (i = 0; i < *count; i++) {
        guint padded;

        if (size < 4 || word (p) > size - 4)
            return FALSE;
        args[i].size = word (p);
        args[i].data = p + 4;
        padded = (args[i].size + 3) & ~3u;
        if (padded > size - 4)
            return FALSE;
        size -= padded + 4;
        p += padded + 4;
    }
    return !size;
}

static void
append (GByteArray *out, const void *buf, guint len)
{
    guint32 n = GUINT32_TO_LE (len);
    guint32 zero = 0;

    g_byte_array_append (out, (const guint8 *)&n, sizeof (n));
    if (len)
        g_byte_array_append (out, buf, len);
    g_byte_array_append (out, (const guint8 *)&zero, (4 - len % 4) % 4);
}

static void
scalar (GByteArray *out, guint32 value)
{
    guint32 n = GUINT32_TO_LE (value);

    append (out, &n, sizeof (n));
}

static int
fs_error (void)
{
    switch (errno) {
    case ENOENT: return -9;
    case EACCES: return -16;
    case EMFILE: return -5;
    default: return -18;
    }
}

/* EPROTO denotes a malformed request, never a modem-visible filesystem error. */
static int
resolve_parent (MMMtkGen93Fs *self, Arg input, gboolean write_access, gchar **leaf)
{
    g_autofree gchar *path = NULL;
    g_auto(GStrv) names = NULL;
    guint size = input.size;
    guint i, depth = 0;
    int dir;
    char *last = NULL;

    if (size < 4 || size > 1024 || size % 2)
        goto invalid;
    while (size && !input.data[size - 1] && !input.data[size - 2])
        size -= 2;
    for (i = 0; i < size; i += 2)
        if (!input.data[i] && !input.data[i+1])
            goto invalid;
    path = g_convert ((const gchar *)input.data, size, "UTF-8", "UTF-16LE", NULL, NULL, NULL);
    if (!path || path[0] < 'A' || path[0] > 'Z' || path[1] != ':' ||
        (path[2] && path[2] != '/' && path[2] != '\\') ||
        self->roots[path[0] - 'A'] < 0 || (write_access && !self->writable[path[0] - 'A']))
        goto invalid;
    names = g_strsplit_set (path + 2, "/\\", -1);
    for (i = 0; names[i]; i++) {
        const guchar *p = (const guchar *)names[i];

        if (!*p)
            continue;
        if (++depth > 32 || strlen (names[i]) > 255 || !strcmp (names[i], ".") ||
            !strcmp (names[i], "..") || strpbrk (names[i], ":*?"))
            goto invalid;
        for (; *p; p++)
            if (*p < 32)
                goto invalid;
        last = names[i];
    }
    if (!last && write_access)
        goto invalid;
    *leaf = g_strdup (last ? last : ".");
    dir = fcntl (self->roots[path[0] - 'A'], F_DUPFD_CLOEXEC, 3);
    for (i = 0; dir >= 0 && names[i] && names[i] != last; i++) {
        int next, saved;

        if (!*names[i])
            continue;
        next = openat (dir, names[i], DIRECTORY);
        saved = errno;
        close (dir);
        dir = next;
        errno = saved;
    }
    return dir;

invalid:
    errno = EPROTO;
    return -1;
}

static int
open_file (MMMtkGen93Fs *self, Arg path, guint flags)
{
    g_autofree gchar *leaf = NULL;
    gboolean writable = (flags & (CREATE | TRUNCATE)) || !(flags & READ_ONLY);
    struct stat st;
    int dir, fd, saved, mode;
    guint h;

    if (flags & ~0x31030f00u) {
        errno = EPROTO;
        return -1;
    }
    for (h = 1; h < G_N_ELEMENTS (self->handles); h++)
        if (self->handles[h] < 0)
            break;
    if (h == G_N_ELEMENTS (self->handles)) {
        errno = EMFILE;
        return -1;
    }
    dir = resolve_parent (self, path, writable, &leaf);
    if (dir < 0)
        return -1;
    mode = O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW | (writable ? O_RDWR : O_RDONLY);
    if (flags & (CREATE | TRUNCATE))
        mode |= O_CREAT;
    fd = openat (dir, leaf, mode, 0600);
    saved = errno;
    close (dir);
    errno = saved;
    if (fd < 0)
        return -1;
    if (fstat (fd, &st) ||
        (!(S_ISREG (st.st_mode) && st.st_size <= LIMIT) && (writable || !S_ISDIR (st.st_mode))) ||
        ((flags & TRUNCATE) && ftruncate (fd, 0))) {
        close (fd);
        errno = EPROTO;
        return -1;
    }
    self->handles[h] = fd;
    return h;
}

static int
seek_file (int fd, gint32 offset, guint origin)
{
    off_t pos;

    if (origin > SEEK_END) {
        errno = EPROTO;
        return -1;
    }
    pos = lseek (fd, offset, origin);
    if (pos > LIMIT) {
        errno = EPROTO;
        return -1;
    }
    return pos;
}

static gboolean
fatal_error (void)
{
    return errno == ELOOP || errno == ENOTDIR || errno == EPROTO;
}

static gboolean
compact (MMMtkGen93Fs *self, Arg path, Arg request, GByteArray *out)
{
    g_autofree guint8 *data = NULL;
    const guint8 *p = request.data;
    guint32 actions, done = 0, size = 0, result[2];
    int handle, fd, n = 0, error = 0;

    if (request.size != 40)
        return FALSE;
    actions = word (p);
    if ((actions & 17) != 17 || (actions & ~31u) || word (p + 32) > MESSAGE - 64)
        return FALSE;
    handle = open_file (self, path, word (p + 12));
    if (handle < 0)
        goto fail;
    fd = self->handles[handle];
    done |= 1;
    if (actions & 2) {
        struct stat st;
        if (fstat (fd, &st))
            goto fail;
        size = st.st_size;
        done |= 2;
    }
    if (actions & 4) {
        if (seek_file (fd, word (p + 20), word (p + 24)) < 0)
            goto fail;
        done |= 4;
    }
    if (actions & 8) {
        data = g_malloc (word (p + 32));
        n = read (fd, data, word (p + 32));
        if (n < 0)
            goto fail;
        done |= 8;
    }
    goto finish;
fail:
    n = 0;
    error = fatal_error () ? 1 : fs_error ();
finish:
    if (handle >= 0) {
        close (self->handles[handle]);
        self->handles[handle] = -1;
        done |= 16;
    }
    if (error == 1)
        return FALSE;
    result[0] = GUINT32_TO_LE (done);
    result[1] = GUINT32_TO_LE (error);
    append (out, result, sizeof (result));
    scalar (out, size);
    scalar (out, n);
    append (out, data, n);
    return TRUE;
}

static gboolean
dispatch (MMMtkGen93Fs *self, guint op, Arg *a, guint count, GByteArray *out)
{
    static const guint8 arities[] = {
        [1] = 2, [2] = 3, [3] = 2, [4] = 3, [5] = 1, [7] = 1, [9] = 1,
        [14] = 2, [15] = 1, [16] = 1, [34] = 2,
    };
    g_autofree gchar *leaf = NULL;
    g_autofree guint8 *data = NULL;
    struct stat st;
    guint h, len;
    int fd, dir, ret, saved;

    if (op == 0x101c && !count) {
        scalar (out, 0);
        return TRUE;
    }
    if (op < 0x1001 || op - 0x1000 >= G_N_ELEMENTS (arities) ||
        !count || count != arities[op - 0x1000])
        return FALSE;
    switch (op) {
    case 0x100e: {
        guint32 info[21] = { [12] = GUINT32_TO_LE (512), [13] = GUINT32_TO_LE (8),
                             [14] = GUINT32_TO_LE (self->blocks), [16] = GUINT32_TO_LE (512) };
        if (a[0].size != 8 || a[1].size != 4)
            return FALSE;
        scalar (out, 0);
        append (out, info, sizeof (info));
        return TRUE;
    }
    case 0x1022:
        return compact (self, a[0], a[1], out);
    case 0x1007:
    case 0x100f:
    case 0x1010:
        dir = resolve_parent (self, a[0], op != 0x1010, &leaf);
        if (dir < 0)
            goto fail;
        if (op == 0x1007)
            ret = mkdirat (dir, leaf, 0700);
        else {
            ret = fstatat (dir, leaf, &st, AT_SYMLINK_NOFOLLOW);
            if (!ret && op == 0x100f) {
                /* Only remove regular files through the private overlay.
                 * unlinkat never follows the final component. */
                if (!S_ISREG (st.st_mode)) {
                    close (dir);
                    return FALSE;
                }
                ret = unlinkat (dir, leaf, 0);
            }
        }
        saved = errno;
        close (dir);
        errno = saved;
        if (ret)
            goto fail;
        if (op == 0x1010) {
            if (!S_ISREG (st.st_mode) && !S_ISDIR (st.st_mode))
                return FALSE;
            ret = (S_ISDIR (st.st_mode) ? 16 : 0) |
                  ((st.st_mode & 0444) && !(st.st_mode & 0333));
        }
        scalar (out, ret);
        return TRUE;
    case 0x1001:
        if (a[1].size != 4)
            return FALSE;
        ret = open_file (self, a[0], word (a[1].data));
        if (ret < 0)
            goto fail;
        scalar (out, ret);
        return TRUE;
    default:
        break;
    }

    if (a[0].size != 4 || !(h = word (a[0].data)) || h >= G_N_ELEMENTS (self->handles) ||
        (fd = self->handles[h]) < 0)
        return FALSE;
    switch (op) {
    case 0x1002:
        if (a[1].size != 4 || a[2].size != 4)
            return FALSE;
        ret = seek_file (fd, word (a[1].data), word (a[2].data));
        if (ret < 0)
            goto fail;
        scalar (out, ret);
        break;
    case 0x1003:
        if (a[1].size != 4 || (len = word (a[1].data)) > MESSAGE - 64)
            return FALSE;
        data = g_malloc (len);
        ret = read (fd, data, len);
        if (ret < 0)
            goto fail;
        scalar (out, 0);
        scalar (out, ret);
        append (out, data, ret);
        break;
    case 0x1004: {
        off_t pos = lseek (fd, 0, SEEK_CUR);

        len = a[1].size;
        if (a[2].size != 4 || word (a[2].data) != len || pos < 0 ||
            pos > LIMIT - len || self->written > LIMIT - len)
            return FALSE;
        ret = write (fd, a[1].data, len);
        if (ret < 0)
            goto fail;
        self->written += ret;
        if (fsync (fd))
            goto fail;
        scalar (out, 0);
        scalar (out, ret);
        break;
    }
    case 0x1005:
        self->handles[h] = -1;
        if (close (fd))
            goto fail;
        scalar (out, 0);
        break;
    case 0x1009:
        if (fstat (fd, &st))
            goto fail;
        scalar (out, 0);
        scalar (out, st.st_size);
        break;
    default:
        return FALSE;
    }
    return TRUE;

fail:
    if (fatal_error ())
        return FALSE;
    scalar (out, fs_error ());
    if (op == 0x1003 || op == 0x1004 || op == 0x1009)
        scalar (out, 0);
    if (op == 0x1003)
        append (out, NULL, 0);
    return TRUE;
}

static gboolean
board_request (guint op, Arg *a, guint count, GByteArray *out)
{
    if (count != 1)
        return FALSE;
    if (op == 0x4008 && a->size == 6) {
        scalar (out, -1);
        return TRUE;
    }
    if (op == 0x400e && a->size == 66 && a->data[0] == 1 && memchr (a->data + 2, 0, 64)) {
        guint8 attrs[68];

        memset (attrs, 15, sizeof (attrs));
        scalar (out, 0);
        append (out, attrs, sizeof (attrs));
        return TRUE;
    }
    return FALSE;
}

static gboolean
respond (int fd, guint32 token, guint32 state, guint32 op, const guint8 *data, guint len)
{
    guint32 header[] = { GUINT32_TO_LE (token), GUINT32_TO_LE (state), GUINT32_TO_LE (0xffff0000 | op) };
    struct iovec vec[] = { { header, op ? 12 : 8 }, { (void *)data, len } };
    struct msghdr msg = { .msg_iov = vec, .msg_iovlen = len ? 2 : 1 };
    ssize_t sent;

    do
        sent = sendmsg (fd, &msg, MSG_NOSIGNAL);
    while (sent < 0 && errno == EINTR);
    return sent == (ssize_t)(vec[0].iov_len + len);
}

gboolean
mm_mtk_gen93_fs_step (MMMtkGen93Fs *self, int socket_fd)
{
    g_autoptr(GByteArray) out = NULL;
    guint8 frame[PACKET + 24];
    Arg args[8];
    guint32 token, flags, size, channel, slot, op, count, i, offset;
    ssize_t n;

    do
        n = recv (socket_fd, frame, sizeof (frame), MSG_TRUNC);
    while (n < 0 && errno == EINTR);
    if (n < 20 || n > (ssize_t)sizeof (frame))
        return FALSE;
    token = word (frame);
    flags = word (frame + 4);
    size = word (frame + 8);
    channel = word (frame + 12) & 0xffff;
    slot = word (frame + 16);
    if (!token)
        return FALSE;
    if (n == 20) {
        if (self->ready || size || channel || slot == 0x5555ffff)
            return FALSE;
        self->ready = respond (socket_fd, token, 0, 0, NULL, 0);
        return self->ready;
    }
    if (n < 24 || size != n - 4)
        return FALSE;
    op = word (frame + 20);
    out = g_byte_array_new ();
    g_byte_array_set_size (out, 4);
    if (channel == 32) {
        if (flags || slot > 2 || size > 2048 || !parse (frame + 24, n - 24, args, &count) ||
            !board_request (op, args, count, out))
            return FALSE;
    } else {
        Slot *s;

        if (channel != 14 || slot >= G_N_ELEMENTS (self->slots) ||
            (flags && flags != 0x80000000u) || op < 0x1001 || op > 0x1025)
            return FALSE;
        s = &self->slots[slot];
        if (!s->body) {
            s->op = op;
            s->body = g_byte_array_new ();
        }
        if (s->op != op || n == 24 || s->body->len + (n - 24) > MESSAGE)
            return FALSE;
        g_byte_array_append (s->body, frame + 24, n - 24);
        if (flags)
            return respond (socket_fd, token, 1, 0, NULL, 0);
        if (!parse (s->body->data, s->body->len, args, &count) ||
            !dispatch (self, op, args, count, out))
            return FALSE;
        g_clear_pointer (&s->body, g_byte_array_unref);
    }
    if (out->len > MESSAGE)
        return FALSE;
    for (offset = 4, i = 0; offset < out->len; i++)
        offset += 4 + ((word (out->data + offset) + 3) & ~3u);
    i = GUINT32_TO_LE (i);
    memcpy (out->data, &i, 4);
    for (offset = 0; offset < out->len; offset += PACKET) {
        guint len = MIN (PACKET, out->len - offset);

        if (!respond (socket_fd, token, offset + len < out->len ? 2 : 0, op, out->data + offset, len))
            return FALSE;
    }
    return TRUE;
}
