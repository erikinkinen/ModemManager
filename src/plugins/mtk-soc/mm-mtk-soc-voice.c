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

/* MediaTek SoC modem voice bearer observation. The IMS context and +CIREP both
 * predate a call. Require an active secondary of that context and its
 * negotiated conversational voice QCI (TS 23.203, table 6.1.7-A). */

#include "mm-mtk-soc-voice.h"

#include <string.h>

static gboolean
number (const gchar *str, guint max, guint *out)
{
    guint64 value;

    if (!str || !g_ascii_string_to_unsigned (str, 10, 0, max, &value, NULL))
        return FALSE;
    *out = (guint) value;
    return TRUE;
}

gboolean
mm_mtk_soc_voice_parse_progress_mask (const gchar *response, guint *mask)
{
    if (!response || !g_str_has_prefix (response, "+ECPI:"))
        return FALSE;
    response += strlen ("+ECPI:");
    response += strspn (response, " \t");
    /* Some firmware prints an all-ones mask as a signed integer. */
    if (g_str_equal (response, "-1")) {
        *mask = G_MAXUINT32;
        return TRUE;
    }
    return number (response, G_MAXUINT32, mask);
}

GRegex *
mm_mtk_soc_voice_release_regex (void)
{
    /* ECPI fields 1 and 2 identify the CS call and final release. Check
     * the framing of optional fields without capturing caller details. */
    return g_regex_new ("\\r\\n\\+ECPI: *([1-7]) *, *133"
                        "(?: *, *(?:\\+?[0-9]{1,40}|\"[^\"\\\\\\r\\n]*\")?){0,8} *\\r\\n",
                        G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
}

void
mm_mtk_soc_voice_release (MMMtkSocProgress *progress, GMatchInfo *info)
{
    g_autofree gchar *index = g_match_info_fetch (info, 1);
    guint id;

    if (number (index, G_N_ELEMENTS (progress->releases), &id) && id)
        progress->releases[id - 1]++;
}

gboolean
mm_mtk_soc_voice_released (const MMMtkSocProgress *progress, guint index, guint previous)
{
    return progress && index && index <= G_N_ELEMENTS (progress->releases) &&
           progress->releases[index - 1] > previous;
}

GRegex *
mm_mtk_soc_voice_eaic_regex (void)
{
    /* Index, address, type, CS mode, sequence, optional forwarding
     * fields. Do not retain or print caller or forwarding addresses.
     * Leave the single-value mode and capability replies untouched. */
#define EAIC_ADDRESS "(?:\"(?:\\+?[0-9]{1,40})?\"|(?:\\+?[0-9]{1,40})?)"
    return g_regex_new ("\\r\\n\\+EAIC: *([1-7]) *, *" EAIC_ADDRESS
                        " *, *([0-9]{1,3}) *, *(?:[0-9]|1[0-9]) *, *([0-9]{1,10})"
                        "(?: *, *" EAIC_ADDRESS "){0,2} *\\r\\n",
                        G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
#undef EAIC_ADDRESS
}

gboolean
mm_mtk_soc_voice_parse_eaic (GMatchInfo *info, guint *index, guint *sequence)
{
    g_autofree gchar *index_str = g_match_info_fetch (info, 1);
    g_autofree gchar *type_str = g_match_info_fetch (info, 2);
    g_autofree gchar *seq_str = g_match_info_fetch (info, 3);
    guint id, type, seq;

    if (!number (index_str, 7, &id) || !id ||
        !number (type_str, 255, &type) ||
        !number (seq_str, G_MAXINT, &seq))
        return FALSE;
    *index = id;
    *sequence = seq;
    return TRUE;
}

/* Accept only a single non-conference incoming voice call. The optional
 * CLI trailer varies and is not needed to confirm the call state. */
gboolean
mm_mtk_soc_voice_parse_incoming (const gchar *response, guint *index, gboolean *active)
{
    g_auto(GStrv) fields = NULL;
    guint i;

    if (!response || !g_str_has_prefix (response, "+CLCC:") || strpbrk (response, "\r\n"))
        return FALSE;
    fields = g_strsplit (response + strlen ("+CLCC:"), ",", 6);
    for (i = 0; i < 5; i++) {
        if (!fields[i] || strlen (g_strstrip (fields[i])) != 1)
            return FALSE;
    }
    if (fields[0][0] < '1' || fields[0][0] > '7' || fields[1][0] != '1' ||
        (fields[2][0] != '0' && fields[2][0] != '4') ||
        fields[3][0] != '0' || fields[4][0] != '0')
        return FALSE;
    *index = fields[0][0] - '0';
    *active = (fields[2][0] == '0');
    return TRUE;
}

static void
drop_absent (MMMtkSocVoice *self, guint32 present)
{
    if (self->confirmed) {
        self->confirmed &= present;
        if (!self->confirmed) {
            self->active = FALSE;
            self->releases++;
        }
    }
}

GRegex *
mm_mtk_soc_voice_event_regex (void)
{
    /* Zero-width so the generic +CGEV handler still gets the entire URC,
     * including secondary deactivations belonging to other bearers. */
    return g_regex_new ("(?=\\r\\n\\+CGEV: *(?:NW|ME) (ACT|DEACT|MODIFY) +"
                        "([0-9]+)(?:, *([0-9]+)(?:, *([01])(?:, *[0-3])?)?)?\\r\\n)",
                        G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
}

gboolean
mm_mtk_soc_voice_event (MMMtkSocVoice *self, GMatchInfo *info)
{
    g_auto(GStrv) fields = g_match_info_fetch_all (info);
    guint first, second;
    guint32 bit;

    /* TS 27.007 +CGEV. Event type 1 is a request for acknowledgement.
     * This observer never answers requests or treats them as completed. */
    if (!number (fields[2], 31, &first) || !first)
        return FALSE;
    if (g_str_equal (fields[1], "MODIFY")) {
        /* Treat even a short MODIFY as a hint to read the actual
         * parameters. Its change bitmap cannot establish negotiated QoS. */
        if (first == self->primary || (self->dedicated & (1u << first))) {
            self->modifications++;
            self->active = FALSE;
        } else
            self->pending_modify |= 1u << first;
        /* An unknown CID might be a newly activated dedicated context.
         * Only a fresh dynamic mapping can associate it with our PDN. */
        return TRUE;
    }
    if (g_match_info_get_match_count (info) < 5 ||
        !number (fields[3], 31, &second) || !second || second == first)
        return FALSE;
    if (fields[4][0] != '0')
        return first == self->primary;
    bit = 1u << second;
    if (first != self->primary) {
        /* A CID can be reused by an unrelated PDN. Invalidate the event
         * fallback before accepting any more QoS reports for that CID. */
        if (!(self->dedicated & bit) && !(self->announced & bit))
            return FALSE;
        self->announced &= ~bit;
        self->dedicated &= ~bit;
        self->confirmed &= ~bit;
        self->active = FALSE;
        return TRUE;
    }
    if (g_str_equal (fields[1], "ACT")) {
        self->announced |= bit;
        self->dedicated |= bit;
        self->activations++;
    } else {
        self->announced &= ~bit;
        self->dedicated &= ~bit;
        self->deactivations++;
        drop_absent (self, ~bit);
    }
    return TRUE;
}

/* TS 27.007 sections 10.1.24 and 10.1.27. An unfiltered read returns one
 * line per active context. Gen93 can frame adjacent lines with two CRLFs.
 * Reject the entire snapshot on ambiguous, partial or duplicate records. */
static gboolean
read_mask (const MMMtkSocVoice *self, const gchar *response, gboolean qos, guint32 *mask)
{
    const gchar *tag = qos ? "+CGEQOSRDP:" : "+CGSCONTRDP:";
    g_auto(GStrv) lines = NULL;
    guint32 seen = 0;
    guint32 bearers = 0;
    guint i;

    *mask = 0;
    if (strlen (response) > 4096)
        return FALSE;
    lines = g_strsplit (response, "\n", -1);
    for (i = 0; lines[i]; i++) {
        g_auto(GStrv) fields = NULL;
        gchar *line = g_strstrip (lines[i]);
        guint n, j, cid, value;
        guint32 bit;

        if (!*line)
            continue;
        if (!g_str_has_prefix (line, tag))
            return FALSE;
        fields = g_strsplit (line + strlen (tag), ",", -1);
        n = g_strv_length (fields);
        if (n < (qos ? 2 : 3) || n > (qos ? 8 : 7))
            return FALSE;
        for (j = 0; j < n; j++) {
            guint unused;

            g_strstrip (fields[j]);
            if (fields[j][0] && !number (fields[j], G_MAXUINT, &unused))
                return FALSE;
        }
        if (!number (fields[0], 31, &cid) ||
            !number (fields[1], qos ? 254 : 31, &value))
            return FALSE;
        bit = 1u << cid;
        if (seen & bit)
            return FALSE;
        seen |= bit;
        if (qos) {
            if (value == 1)
                *mask |= bit;
        } else {
            guint ebi, signalling = 0;

            if (!cid || cid == self->primary || cid == value ||
                !number (fields[2], 15, &ebi) || ebi < 5 ||
                ebi == self->primary_ebi || (bearers & (1u << ebi)) ||
                (n > 3 && fields[3][0] && !number (fields[3], 1, &signalling)))
                return FALSE;
            bearers |= 1u << ebi;
            if (value == self->primary && !signalling)
                *mask |= bit;
        }
    }
    return !*response || seen;
}

/* TRUE asks the caller for a matching read of negotiated QoS. A failed
 * snapshot invalidates live evidence but cannot prove a release. */
gboolean
mm_mtk_soc_voice_contexts (MMMtkSocVoice *self, const gchar *response)
{
    guint32 contexts;
    guint32 pending = self->pending_modify;

    self->pending_modify = 0;
    self->checks++;
    self->context_result = MM_MTK_SOC_QUERY_OK;
    if (!response) {
        self->context_result = MM_MTK_SOC_QUERY_ERROR;
        self->failures++;
        self->active = FALSE;
        /* Some modems only implement +CGEV secondary activation.
         * Never infer the parent from a primary MODIFY or a QoS line. */
        self->dedicated = self->announced;
        return self->dedicated != 0;
    }
    if (!read_mask (self, response, FALSE, &contexts)) {
        self->context_result = MM_MTK_SOC_QUERY_MALFORMED;
        self->dedicated = 0;
        self->failures++;
        self->active = FALSE;
        return FALSE;
    }
    if (pending & contexts)
        self->modifications++;
    self->announced &= contexts;
    self->dedicated = contexts;
    drop_absent (self, contexts);
    return contexts != 0;
}

void
mm_mtk_soc_voice_qos (MMMtkSocVoice *self, const gchar *response)
{
    guint32 voice;

    self->active = FALSE;
    self->qos_result = MM_MTK_SOC_QUERY_OK;
    if (!response || !read_mask (self, response, TRUE, &voice)) {
        self->qos_result = response ? MM_MTK_SOC_QUERY_MALFORMED : MM_MTK_SOC_QUERY_ERROR;
        self->failures++;
        return;
    }
    voice &= self->dedicated;
    if (voice) {
        self->active = TRUE;
        self->confirmed |= voice;
        self->confirmations++;
    }
}

gchar *
mm_mtk_soc_voice_status (const MMMtkSocVoice *self)
{
    return g_strdup_printf ("active=%u dedicated=%u activations=%u modifications=%u "
                            "deactivations=%u checks=%u failures=%u confirmations=%u releases=%u "
                            "context_result=%u qos_result=%u\n",
                            !!self->active, !!self->dedicated, self->activations,
                            self->modifications, self->deactivations, self->checks,
                            self->failures, self->confirmations, self->releases,
                            self->context_result, self->qos_result);
}
