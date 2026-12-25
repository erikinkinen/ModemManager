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

#ifndef MM_MT6293_STORAGE_H
#define MM_MT6293_STORAGE_H

#include <glib.h>

#define MM_MT6293_STATE PKGSTATEDIR "/mt6293"

int mm_mt6293_storage_lock (void);

/* The caller must retain the lock descriptor through import and use. */
gboolean mm_mt6293_storage_import (guint *blocks, gboolean *retry);

/* Caller holds the session lock in the existing private state directory. */
gboolean mm_mt6293_storage_prepare (const gchar  *state,
                                   const guint8 *archive,
                                   gsize         length,
                                   guint        *blocks,
                                   GError      **error);

#endif
