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

#include "mm-mtk-gen93.h"

#define ALL_MODES (MM_MODEM_MODE_2G | MM_MODEM_MODE_3G | MM_MODEM_MODE_4G)

/* MT6293 uses 6,4 for automatic selection. The legacy MTK combinations
 * and preference values cannot be inferred from the +ERAT=? ranges. */
const MMMtkGen93Mode mm_mtk_gen93_modes[] = {
    { ALL_MODES,        "6,4" },
    { MM_MODEM_MODE_2G, "0,0" },
    { MM_MODEM_MODE_3G, "1,0" },
    { MM_MODEM_MODE_4G, "3,0" },
    { MM_MODEM_MODE_NONE, NULL }
};

MMModemMode
mm_mtk_gen93_parse_erat (const gchar *response)
{
    g_autoptr(GRegex) regex = NULL;
    g_autoptr(GMatchInfo) info = NULL;
    g_autofree gchar *erat = NULL;
    const MMMtkGen93Mode *mode;

    /* Only fields three and four describe the configured selection. */
    regex = g_regex_new ("\\A\\+ERAT: *[0-9]+, *[0-9]+, *([0-9]), *([0-9])\\z", 0, 0, NULL);
    if (!response || !g_regex_match (regex, response, 0, &info))
        return MM_MODEM_MODE_NONE;
    erat = g_match_info_expand_references (info, "\\1,\\2", NULL);
    for (mode = mm_mtk_gen93_modes; mode->erat; mode++) {
        if (g_str_equal (mode->erat, erat))
            return mode->allowed;
    }
    return MM_MODEM_MODE_NONE;
}

gchar *
mm_mtk_gen93_build_erat (MMModemMode allowed, MMModemMode preferred)
{
    const MMMtkGen93Mode *mode;

    if (preferred != MM_MODEM_MODE_NONE)
        return NULL;
    if (allowed == MM_MODEM_MODE_ANY)
        allowed = ALL_MODES;
    for (mode = mm_mtk_gen93_modes; mode->erat; mode++) {
        if (mode->allowed == allowed)
            return g_strdup_printf ("+ERAT=%s", mode->erat);
    }
    return NULL;
}

gboolean
mm_mtk_gen93_mode_needs_attach (MMModemMode allowed)
{
    /* ANY is also the initial value when the +ERAT query failed. */
    return allowed == ALL_MODES || allowed == MM_MODEM_MODE_4G;
}
