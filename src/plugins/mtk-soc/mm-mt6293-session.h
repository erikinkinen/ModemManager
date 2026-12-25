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

#ifndef MM_MT6293_SESSION_H
#define MM_MT6293_SESSION_H

#include <sys/stat.h>
#include <glib-object.h>

typedef enum {
    MM_MT6293_SESSION_DISABLED,
    MM_MT6293_SESSION_STANDALONE,
    MM_MT6293_SESSION_NETWORK_MANAGER,
    MM_MT6293_SESSION_AUTO,
} MMMt6293SessionMode;

MMMt6293SessionMode mm_mt6293_session_mode (const gchar       *mode,
                                           const gchar       *runtime_dirs,
                                           const struct stat *runtime);
gboolean mm_mt6293_controller_matches (const struct stat *node,
                                      const gchar       *dev,
                                      const gchar       *driver);
void mm_mt6293_session_attach (GObject *plugin);

#endif
