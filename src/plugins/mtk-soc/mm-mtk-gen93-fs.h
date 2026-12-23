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

#ifndef MM_MTK_GEN93_FS_H
#define MM_MTK_GEN93_FS_H

#include <glib.h>

typedef struct _MMMtkGen93Fs MMMtkGen93Fs;

MMMtkGen93Fs *mm_mtk_gen93_fs_new    (guint32 blocks);
void        mm_mtk_gen93_fs_free   (MMMtkGen93Fs *self);
gboolean    mm_mtk_gen93_fs_volume (MMMtkGen93Fs *self, char drive, int fd, gboolean writable);
gboolean    mm_mtk_gen93_fs_step   (MMMtkGen93Fs *self, int socket_fd);
gboolean    mm_mtk_gen93_fs_ready  (MMMtkGen93Fs *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (MMMtkGen93Fs, mm_mtk_gen93_fs_free)

#endif
