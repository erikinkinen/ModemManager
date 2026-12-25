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

#ifndef MM_MTK_SOC_VOICE_H
#define MM_MTK_SOC_VOICE_H

#include <glib.h>

/* Numeric values in the private status file. Never serialize AT replies. */
typedef enum {
    MM_MTK_SOC_QUERY_UNREAD      = 0,
    MM_MTK_SOC_QUERY_OK          = 1,
    MM_MTK_SOC_QUERY_UNSUPPORTED = 2,
    MM_MTK_SOC_QUERY_TIMEOUT     = 3,
    MM_MTK_SOC_QUERY_ERROR       = 4,
    MM_MTK_SOC_QUERY_MALFORMED   = 5,
} MMMtkSocQueryResult;

/* This state belongs to one established IMS PDN. The masks use modem
 * context identifiers as bit positions. They never leave the plugin. */
typedef struct {
    guint primary;
    guint primary_ebi;
    guint32 pending_modify;
    guint32 announced;
    guint32 dedicated;
    guint32 confirmed;
    gboolean active;
    guint activations;
    guint modifications;
    guint deactivations;
    guint checks;
    guint failures;
    guint confirmations;
    guint releases;
    MMMtkSocQueryResult context_result;
    MMMtkSocQueryResult qos_result;
} MMMtkSocVoice;

/* Private CS offer and final progress events for one subscription. */
typedef struct {
    gint64 offered;
    guint  index;
    guint  releases[7];
} MMMtkSocProgress;

GRegex   *mm_mtk_soc_voice_eaic_regex (void);
GRegex   *mm_mtk_soc_voice_release_regex (void);
void      mm_mtk_soc_voice_release (MMMtkSocProgress *progress, GMatchInfo *info);
gboolean  mm_mtk_soc_voice_released (const MMMtkSocProgress *progress, guint index, guint previous);
gboolean  mm_mtk_soc_voice_parse_progress_mask (const gchar *response, guint *mask);
gboolean  mm_mtk_soc_voice_parse_eaic (GMatchInfo *info, guint *index, guint *sequence);
gboolean  mm_mtk_soc_voice_parse_incoming (const gchar *response, guint *index, gboolean *active);
GRegex   *mm_mtk_soc_voice_event_regex (void);
gboolean  mm_mtk_soc_voice_event       (MMMtkSocVoice *self, GMatchInfo *info);
gboolean  mm_mtk_soc_voice_contexts    (MMMtkSocVoice *self, const gchar *response);
void      mm_mtk_soc_voice_qos         (MMMtkSocVoice *self, const gchar *response);
gchar    *mm_mtk_soc_voice_status      (const MMMtkSocVoice *self);

#endif
