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

#ifndef MM_MT6293_H
#define MM_MT6293_H

#include <glib.h>

#include "mm-mtk-soc-mux.h"

/* Bind only the verified platform driver. Marketing names and firmware
 * identification strings cannot select the MD1 control ABI. */
#define MM_MT6293_DRIVER      "mt6763-md1"
#define MM_MT6293_CCMNI_COUNT 21
#define MM_MT6293_MAX_CID     10

static inline gboolean
mm_mt6293_matches (const gchar **drivers)
{
    return drivers && g_strv_contains (drivers, MM_MT6293_DRIVER);
}

#define MM_MT6293_IMS_DEVICE "ccmni-ims0"
#define MM_MT6293_IMS_DIR    "/run/mt6293-ims"

extern const MMMtkSocMuxLayout mm_mt6293_mux_layout;

#endif
