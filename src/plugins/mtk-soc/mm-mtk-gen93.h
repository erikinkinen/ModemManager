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

#ifndef MM_MTK_GEN93_H
#define MM_MTK_GEN93_H

#include <glib.h>
#include <ModemManager.h>

#include "mm-mt6293.h"

/* The low two decimal digits of a Gen93 interface transaction select
 * the CCMNI queue. Never let a malformed transaction alias a live queue. */
static inline guint
mm_mtk_gen93_ccmni_id (guint transaction)
{
    if (transaction > G_MAXUINT16 || transaction % 100 >= MM_MT6293_CCMNI_COUNT)
        return G_MAXUINT;
    return transaction % 100;
}

static inline gboolean
mm_mtk_gen93_ccmni_matches (guint transaction, guint index)
{
    return index != G_MAXUINT && mm_mtk_gen93_ccmni_id (transaction) == index;
}

typedef struct {
    MMModemMode  allowed;
    const gchar *erat;
} MMMtkGen93Mode;

extern const MMMtkGen93Mode mm_mtk_gen93_modes[];

MMModemMode mm_mtk_gen93_parse_erat (const gchar *response);
gchar      *mm_mtk_gen93_build_erat (MMModemMode allowed,
                                       MMModemMode preferred);
gboolean    mm_mtk_gen93_mode_needs_attach (MMModemMode allowed);

#endif
