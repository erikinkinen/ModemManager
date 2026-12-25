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

/* Synthetic replies only. No modem, network or filesystem operations. */

#include <sys/socket.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "mm-mt6293.h"
#include "mm-mt6293-session.h"
#include "mm-mtk-gen93.h"
#include "mm-modem-mtk-soc.h"
#include "mm-mtk-gen93-fs.h"
#include "mm-mtk-soc-voice.h"

#define IMS_PRIMARY 2
#define SNAPSHOT "+CGSCONTRDP: 3, 2, 6, 0, 0"
#define QUALITY "+CGEQOSRDP: 3, 1, 24, 24, 24, 24"
#define STATE { .primary = IMS_PRIMARY, .primary_ebi = 5 }

static gboolean
event (MMMtkSocVoice *state, const gchar *text)
{
    g_autoptr(GRegex) regex = mm_mtk_soc_voice_event_regex ();
    g_autoptr(GMatchInfo) info = NULL;
    g_autofree gchar *line = g_strdup_printf ("\r\n+CGEV: %s\r\n", text);
    gint start, end;

    if (!g_regex_match (regex, line, 0, &info))
        return FALSE;
    g_assert_true (g_match_info_fetch_pos (info, 0, &start, &end));
    /* The serial port removes matches before the generic parser runs. */
    g_assert_cmpint (end, ==, start);
    return mm_mtk_soc_voice_event (state, info);
}

static void
test_progress_mask (void)
{
    const gchar *invalid[] = {
        NULL, "", "0", "+ECPI:", "+ECPI: -2", "+ECPI: 4294967296",
        "+ECPI: 1,133", "+ECPI: 0,1", "+ECPI: 0\r\n+ECPI: 1", "+ECPI: 0x0",
    };
    guint mask;
    guint i;

    g_assert_true (mm_mtk_soc_voice_parse_progress_mask ("+ECPI: 0", &mask));
    g_assert_cmpuint (mask, ==, 0);
    g_assert_true (mm_mtk_soc_voice_parse_progress_mask ("+ECPI:\t17", &mask));
    g_assert_cmpuint (mask, ==, 17);
    g_assert_true (mm_mtk_soc_voice_parse_progress_mask ("+ECPI: 4294967295", &mask));
    g_assert_cmpuint (mask, ==, G_MAXUINT32);
    g_assert_true (mm_mtk_soc_voice_parse_progress_mask ("+ECPI:-1", &mask));
    g_assert_cmpuint (mask, ==, G_MAXUINT32);
    for (i = 0; i < G_N_ELEMENTS (invalid); i++)
        g_assert_false (mm_mtk_soc_voice_parse_progress_mask (invalid[i], &mask));
}

static void
test_release (void)
{
    static const gchar *invalid[] = {
        "133", "4294967295", "0,133", "8,133", "1,1330", "1,132",
        "1,133,invalid", "1,133,\"", "1,133,0,0,0,0,0,0,0,0,0",
        "1,133\rAT", "1,133\nOK"
    };
    g_autoptr(GRegex) regex = mm_mtk_soc_voice_release_regex ();
    g_autoptr(GMatchInfo) info = NULL;
    MMMtkSocProgress progress = { 0 };
    MMMtkSocProgress other = { 0 };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (invalid); i++) {
        g_autofree gchar *line = g_strdup_printf ("\r\n+ECPI: %s\r\n", invalid[i]);

        g_assert_false (g_regex_match (regex, line, 0, NULL));
    }
    g_assert_false (g_regex_match (regex, "\r\n+ECPI: 1,133", 0, NULL));
    g_assert_true (g_regex_match (regex, "\r\n+ECPI: 1,133,0,0,1,0,\"\",129,,16\r\n", 0, &info));
    mm_mtk_soc_voice_release (&progress, info);
    g_assert_true (mm_mtk_soc_voice_released (&progress, 1, 0));
    /* A stale release, another subscription or an invalid ID is not proof. */
    g_assert_false (mm_mtk_soc_voice_released (&progress, 1, 1));
    g_assert_false (mm_mtk_soc_voice_released (&other, 1, 0));
    g_assert_false (mm_mtk_soc_voice_released (&other, 1, 1));
    g_assert_false (mm_mtk_soc_voice_released (&progress, 0, 0));
    g_assert_false (mm_mtk_soc_voice_released (&progress, 8, 0));
    g_assert_false (mm_mtk_soc_voice_released (NULL, 1, 0));
    g_clear_pointer (&info, g_match_info_free);
    g_assert_true (g_regex_match (regex, "\r\n+ECPI:7, 133\r\n", 0, &info));
    mm_mtk_soc_voice_release (&progress, info);
    g_assert_true (mm_mtk_soc_voice_released (&progress, 7, 0));
    g_assert_false (mm_mtk_soc_voice_released (&progress, 1, 1));
}

static void
test_eaic (void)
{
    static const gchar *invalid[] = {
        "3", "(0,1,2,3)", "0,,129,0,42", "8,,129,0,42", "1,,256,0,42",
        "1,,129,20,42", "1,,129,0,-1", "1,,129,0,2147483648",
        "1,,129,0,42;A", "1,,129,0,42,,,", "1,\"123,129,0,42",
        "1,,129,0,42\rAT", "1,,129,0,42\nOK"
    };
    g_autoptr(GRegex) regex = mm_mtk_soc_voice_eaic_regex ();
    g_autoptr(GMatchInfo) info = NULL;
    guint index, seq, i;

    g_assert_true (g_regex_match (regex, "\r\n+EAIC: 7,\"\",129,0,2147483647\r\n", 0, &info));
    g_assert_true (mm_mtk_soc_voice_parse_eaic (info, &index, &seq));
    g_assert_cmpuint (index, ==, 7);
    g_assert_cmpuint (seq, ==, G_MAXINT);
    g_clear_pointer (&info, g_match_info_free);
    g_assert_true (g_regex_match (regex, "\r\n+EAIC:1,+123,145,0,0,\"456\",129\r\n", 0, &info));
    g_assert_true (mm_mtk_soc_voice_parse_eaic (info, &index, &seq));
    g_assert_cmpuint (index, ==, 1);
    g_assert_cmpuint (seq, ==, 0);
    for (i = 0; i < G_N_ELEMENTS (invalid); i++) {
        g_autofree gchar *line = g_strdup_printf ("\r\n+EAIC: %s\r\n", invalid[i]);

        g_clear_pointer (&info, g_match_info_free);
        if (g_regex_match (regex, line, 0, &info))
            g_assert_false (mm_mtk_soc_voice_parse_eaic (info, &index, &seq));
    }
}

static void
test_incoming (void)
{
    static const gchar *invalid[] = {
        NULL, "", "+CLCC:", "+CLCC: 1,1,0,0", "+CLCC: 1,1,0,0,",
        "+CLCC: 0,1,0,0,0", "+CLCC: 8,1,0,0,0", "+CLCC: 1,0,0,0,0",
        "+CLCC: 1,1,1,0,0", "+CLCC: 1,1,5,0,0", "+CLCC: 1,1,0,1,0",
        "+CLCC: 1,1,0,0,1", "+CLCC: 1,1,0,0,00", "+CLCC: 1,1,0,0,0\n",
        "+CLCC: 1,1,0,0,0,\"\",128\r\n+CLCC: 2,1,4,0,0",
    };
    guint index;
    gboolean active;
    guint i;

    g_assert_true (mm_mtk_soc_voice_parse_incoming ("+CLCC: 7, 1, 4, 0, 0", &index, &active));
    g_assert_cmpuint (index, ==, 7);
    g_assert_false (active);
    g_assert_true (mm_mtk_soc_voice_parse_incoming ("+CLCC:1,1,0,0,0,\"\",128", &index, &active));
    g_assert_cmpuint (index, ==, 1);
    g_assert_true (active);
    for (i = 0; i < G_N_ELEMENTS (invalid); i++)
        g_assert_false (mm_mtk_soc_voice_parse_incoming (invalid[i], &index, &active));
}

static void
test_modify (void)
{
    MMMtkSocVoice state = STATE;
    g_autofree gchar *status = NULL;

    g_assert_false (mm_mtk_soc_voice_contexts (&state, ""));
    g_assert_true (event (&state, "NW MODIFY 2,3,0"));
    g_assert_false (state.active);
    g_assert_true (mm_mtk_soc_voice_contexts (&state, SNAPSHOT "\r\n\r\n+CGSCONTRDP: 4,1,7"));
    mm_mtk_soc_voice_qos (&state, "+CGEQOSRDP: 2,5,,,,\r\n" QUALITY);
    g_assert_true (state.active);
    status = mm_mtk_soc_voice_status (&state);
    g_assert_cmpstr (status, ==, "active=1 dedicated=1 activations=0 modifications=1 "
                     "deactivations=0 checks=2 failures=0 confirmations=1 releases=0 "
                     "context_result=1 qos_result=1\n");
    g_assert_true (event (&state, "ME MODIFY 3, 2, 0, 1"));
    g_assert_false (state.active);
    g_assert_cmpuint (state.modifications, ==, 2);
    g_assert_false (mm_mtk_soc_voice_contexts (&state, "+CGSCONTRDP: 4,1,7"));
    g_assert_cmpuint (state.releases, ==, 1);
    g_assert_false (mm_mtk_soc_voice_contexts (&state, ""));
    g_assert_cmpuint (state.releases, ==, 1);
}

static void
test_activation (void)
{
    MMMtkSocVoice state = STATE;

    g_assert_false (event (&state, "NW PDN ACT 2"));
    g_assert_false (event (&state, "ME PDN DEACT 2"));
    g_assert_false (event (&state, "NW DEACT IP,192.0.2.1,2"));
    g_assert_false (event (&state, "NW ACT 1,3,0"));
    g_assert_false (event (&state, "NW ACT 2,2,0"));
    g_assert_false (event (&state, "NW ACT 2,0,0"));
    g_assert_false (event (&state, "NW ACT 2,32,0"));
    g_assert_false (event (&state, "NW ACT 2,3,0 extra"));
    g_assert_false (event (&state, "NW ACT 2,3"));
    g_assert_false (event (&state, "NW DEACT 2"));
    g_assert_true (event (&state, "NW ACT 2,3,1"));
    g_assert_false (state.dedicated);
    g_assert_true (event (&state, "NW ACT 2,3,0,2"));
    g_assert_cmpuint (state.activations, ==, 1);
    g_assert_true (state.dedicated != 0);
    g_assert_false (state.active);
    /* CGSCONTRDP unavailable. Still require the announced secondary's
     * actual negotiated QoS before it can count as voice. */
    g_assert_true (mm_mtk_soc_voice_contexts (&state, NULL));
    mm_mtk_soc_voice_qos (&state, "+CGEQOSRDP: 2,1\r\n+CGEQOSRDP: 3,5");
    g_assert_false (state.active);
    g_assert_true (mm_mtk_soc_voice_contexts (&state, NULL));
    mm_mtk_soc_voice_qos (&state, QUALITY);
    g_assert_true (state.active);
    g_assert_false (event (&state, "NW DEACT 1,4,0"));
    g_assert_true (state.active);
    g_assert_true (event (&state, "ME DEACT 2,3,0"));
    g_assert_cmpuint (state.releases, ==, 1);
    g_assert_cmpuint (state.deactivations, ==, 1);
    g_assert_false (state.active);
    g_assert_false (mm_mtk_soc_voice_contexts (&state, NULL));
    g_assert_true (event (&state, "NW MODIFY 8,2,0"));
    g_assert_cmpuint (state.modifications, ==, 0);
    g_assert_true (event (&state, "NW ACT 2,3,0"));
    g_assert_true (event (&state, "NW ACT 1,3,0"));
    g_assert_false (mm_mtk_soc_voice_contexts (&state, NULL));
}

static void
test_invalid (void)
{
    const gchar *const bad_contexts[] = {
        NULL, "OK", " ", "+CGSCONTRDP: 3,2", "+CGSCONTRDP: 3, 2, 0",
        "+CGSCONTRDP: 2,2,6", "+CGSCONTRDP: 3,2,5", "+CGSCONTRDP: 3,2,16",
        "+CGSCONTRDP: -1,2,6", "+CGSCONTRDP: 3,2,6,2", "+CGSCONTRDP: 3,2,6,bad",
        SNAPSHOT "\r\n+CGSCONTRDP: 3,1,7", SNAPSHOT "\r\n+CGSCONTRDP: 4,2,6",
        SNAPSHOT "\n+CGSCONTRDP: 4294967299,2,7", SNAPSHOT "\n+CGEV: NW MODIFY 2,3,0",
    };
    const gchar *const bad_qos[] = {
        NULL, "OK", "+CGEQOSRDP: 3", "+CGEQOSRDP: 3,1junk",
        "+CGEQOSRDP: 3,1,+1", "+CGEQOSRDP: 3,1,100\rERROR",
        QUALITY "\r\n+CGEQOSRDP: 3,5", QUALITY "\n+CGEQOSRDP: 4,255",
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (bad_contexts); i++) {
        MMMtkSocVoice state = STATE;

        g_assert_true (mm_mtk_soc_voice_contexts (&state, SNAPSHOT));
        mm_mtk_soc_voice_qos (&state, QUALITY);
        g_assert_false (mm_mtk_soc_voice_contexts (&state, bad_contexts[i]));
        g_assert_false (state.active);
        g_assert_cmpuint (state.failures, ==, 1);
        g_assert_cmpuint (state.releases, ==, 0);
        g_assert_cmpint (state.context_result, ==, bad_contexts[i] ? MM_MTK_SOC_QUERY_MALFORMED : MM_MTK_SOC_QUERY_ERROR);
    }
    for (i = 0; i < G_N_ELEMENTS (bad_qos); i++) {
        MMMtkSocVoice state = STATE;

        g_assert_true (mm_mtk_soc_voice_contexts (&state, SNAPSHOT));
        mm_mtk_soc_voice_qos (&state, bad_qos[i]);
        g_assert_false (state.active);
        g_assert_cmpuint (state.confirmations, ==, 0);
        g_assert_cmpuint (state.failures, ==, 1);
        g_assert_cmpint (state.qos_result, ==, bad_qos[i] ? MM_MTK_SOC_QUERY_MALFORMED : MM_MTK_SOC_QUERY_ERROR);
    }
}

static void
test_correlate (void)
{
    MMMtkSocVoice state = STATE;

    g_assert_false (mm_mtk_soc_voice_contexts (&state, "+CGSCONTRDP: 3,2,6,1"));
    g_assert_true (event (&state, "NW MODIFY 3,2"));
    g_assert_false (mm_mtk_soc_voice_contexts (&state, "+CGSCONTRDP: 3,1,6"));
    g_assert_cmpuint (state.modifications, ==, 0);
    g_assert_true (event (&state, "NW MODIFY 3"));
    g_assert_true (mm_mtk_soc_voice_contexts (&state, SNAPSHOT));
    g_assert_cmpuint (state.modifications, ==, 1);
    mm_mtk_soc_voice_qos (&state, "+CGEQOSRDP: 2,5\n+CGEQOSRDP: 4,1");
    g_assert_false (state.active);
    g_assert_true (mm_mtk_soc_voice_contexts (&state, SNAPSHOT));
    mm_mtk_soc_voice_qos (&state, QUALITY);
    g_assert_true (state.active);
    g_assert_true (event (&state, "NW DEACT 2,4,0"));
    g_assert_true (state.active);
    g_assert_false (mm_mtk_soc_voice_contexts (&state, NULL));
    g_assert_false (state.active);
    g_assert_cmpuint (state.releases, ==, 0);
    g_assert_true (event (&state, "NW DEACT 2,4,0"));
    g_assert_cmpuint (state.releases, ==, 0);
    g_assert_true (event (&state, "NW DEACT 2,3,0"));
    g_assert_cmpuint (state.releases, ==, 1);
}

static void
test_handshake (void)
{
    g_autoptr(MMMtkGen93Fs) fs = mm_mtk_gen93_fs_new (16384);
    guint32 hs2[] = { GUINT32_TO_LE (7), 0, 0, 0, 0 };
    guint32 ack[2];
    int pair[2];

    g_assert_null (mm_mtk_gen93_fs_new (0));
    g_assert_null (mm_mtk_gen93_fs_new (16385));
    g_assert_cmpint (socketpair (AF_UNIX, SOCK_SEQPACKET, 0, pair), ==, 0);
    g_assert_false (mm_mtk_gen93_fs_ready (fs));
    g_assert_cmpint (send (pair[0], hs2, sizeof (hs2), 0), ==, sizeof (hs2));
    g_assert_true (mm_mtk_gen93_fs_step (fs, pair[1]));
    g_assert_true (mm_mtk_gen93_fs_ready (fs));
    g_assert_cmpint (recv (pair[0], ack, sizeof (ack), MSG_DONTWAIT), ==, sizeof (ack));
    g_assert_cmpuint (ack[0], ==, hs2[0]);
    g_assert_cmpuint (ack[1], ==, 0);
    g_assert_cmpint (send (pair[0], hs2, sizeof (hs2), 0), ==, sizeof (hs2));
    g_assert_false (mm_mtk_gen93_fs_step (fs, pair[1]));
    close (pair[0]);
    g_assert_false (mm_mtk_gen93_fs_step (fs, pair[1]));
    close (pair[1]);
}

static void
test_modes (void)
{
    const MMModemMode all = MM_MODEM_MODE_2G | MM_MODEM_MODE_3G | MM_MODEM_MODE_4G;
    const struct {
        MMModemMode  allowed;
        const gchar *command;
        const gchar *response;
    } cases[] = {
        { MM_MODEM_MODE_2G, "+ERAT=0,0", "+ERAT: 0,0,0,0" },
        { MM_MODEM_MODE_3G, "+ERAT=1,0", "+ERAT: 7,0,1,0" },
        { MM_MODEM_MODE_4G, "+ERAT=3,0", "+ERAT: 0,0,3,0" },
        { all,              "+ERAT=6,4", "+ERAT: 7,0,6,4" },
    };
    g_autofree gchar *automatic = NULL;
    guint i;

    for (i = 0; i < G_N_ELEMENTS (cases); i++) {
        g_autofree gchar *command = NULL;

        command = mm_mtk_gen93_build_erat (cases[i].allowed, MM_MODEM_MODE_NONE);
        g_assert_cmpstr (command, ==, cases[i].command);
        g_assert_cmpuint (mm_mtk_gen93_parse_erat (cases[i].response), ==, cases[i].allowed);
        g_assert_cmpint (mm_mtk_gen93_mode_needs_attach (cases[i].allowed), ==,
                         !!(cases[i].allowed & MM_MODEM_MODE_4G));
    }
    g_assert_null (mm_mtk_gen93_modes[i].erat);
    automatic = mm_mtk_gen93_build_erat (MM_MODEM_MODE_ANY, MM_MODEM_MODE_NONE);
    g_assert_cmpstr (automatic, ==, "+ERAT=6,4");
    g_assert_cmpuint (mm_mtk_gen93_parse_erat ("+ERAT: 0,0,6,4"), ==, all);
    g_assert_cmpuint (mm_mtk_gen93_parse_erat ("+ERAT: 7, 0, 3, 0"), ==, MM_MODEM_MODE_4G);
}

static void
test_invalid_modes (void)
{
    static const gchar *const bad[] = {
        NULL, "", "0,0,6,4", "+ERAT: 6,4", "+ERAT: 7,0,3", "+ERAT: 0,0,3,0,0",
        "+ERAT: 0,,6,4", "+ERAT: a,0,6,4", "+ERAT: 7,0,6,4\r\nOK", "+ERAT: 7,0,3,00",
        "+ERAT: 7,0,3,4", "+ERAT: 7,0,6,0", "+ERAT: 7,0,2,2", "+ERAT: 0,0,8,0"
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (bad); i++)
        g_assert_cmpuint (mm_mtk_gen93_parse_erat (bad[i]), ==, MM_MODEM_MODE_NONE);
    g_assert_null (mm_mtk_gen93_build_erat (MM_MODEM_MODE_NONE, MM_MODEM_MODE_NONE));
    g_assert_null (mm_mtk_gen93_build_erat (MM_MODEM_MODE_5G, MM_MODEM_MODE_NONE));
    g_assert_null (mm_mtk_gen93_build_erat (MM_MODEM_MODE_2G | MM_MODEM_MODE_4G, MM_MODEM_MODE_NONE));
    g_assert_null (mm_mtk_gen93_build_erat (MM_MODEM_MODE_4G, MM_MODEM_MODE_4G));
    g_assert_null (mm_mtk_gen93_build_erat (MM_MODEM_MODE_ANY, MM_MODEM_MODE_3G));
    g_assert_false (mm_mtk_gen93_mode_needs_attach (MM_MODEM_MODE_NONE));
    g_assert_false (mm_mtk_gen93_mode_needs_attach (MM_MODEM_MODE_ANY));
    g_assert_false (mm_mtk_gen93_mode_needs_attach (MM_MODEM_MODE_2G | MM_MODEM_MODE_4G));
}

static void
test_profile_apn (void)
{
    g_autofree gchar *long_apn = g_strnfill (100, 'a');

    g_assert_true (mm_mtk_soc_apn_valid ("example.M2M-1"));
    g_assert_false (mm_mtk_soc_apn_valid (NULL));
    g_assert_false (mm_mtk_soc_apn_valid (""));
    g_assert_false (mm_mtk_soc_apn_valid ("example\""));
    g_assert_false (mm_mtk_soc_apn_valid ("example\r"));
    g_assert_false (mm_mtk_soc_apn_valid ("example\n"));
    g_assert_false (mm_mtk_soc_apn_valid (long_apn));
    long_apn[99] = '\0';
    g_assert_true (mm_mtk_soc_apn_valid (long_apn));
}

static void
test_registration (void)
{
    g_assert_true (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_HOME, FALSE));
    g_assert_true (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_HOME_CSFB_NOT_PREFERRED, TRUE));
    g_assert_false (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_ROAMING, FALSE));
    g_assert_true (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_ROAMING, TRUE));
    g_assert_false (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_ROAMING_CSFB_NOT_PREFERRED, FALSE));
    g_assert_true (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_ROAMING_CSFB_NOT_PREFERRED, TRUE));
    g_assert_false (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_ROAMING_SMS_ONLY, TRUE));
    g_assert_false (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_HOME_SMS_ONLY, TRUE));
    g_assert_false (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_SEARCHING, TRUE));
}

static void
test_apn (void)
{
    g_assert_true (mm_mtk_soc_apn_matches ("ims", "IMS"));
    g_assert_true (mm_mtk_soc_apn_matches ("ims", "ims.mnc001.mcc001.gprs"));
    g_assert_true (mm_mtk_soc_apn_matches ("ims", "IMS.MNC123.MCC999.GPRS"));
    g_assert_true (mm_mtk_soc_apn_matches ("ip.test", "ip.test.mnc000.mcc001.gprs"));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", NULL));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", "ims2"));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", "ip.mnc001.mcc001.gprs"));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", "ims.mnc01.mcc001.gprs"));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", "ims.mnc001.mcc000.gprs"));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", "ims.mnc001.mcc00X.gprs"));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", "ims.mnc001.mcc001.gprs.extra"));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", "ims.mnc001.mcc001.gprs\n"));
}

void register_inventory_tests (void);

static void
test_session_mode (void)
{
    const gchar *dirs = "/run/mt6293-ims:/run/mt6293:/run/other";
    struct stat runtime = { .st_mode = S_IFDIR | 0700 };

    g_assert_cmpint (mm_mt6293_session_mode (NULL, NULL, NULL), ==, MM_MT6293_SESSION_DISABLED);
    g_assert_cmpint (mm_mt6293_session_mode (NULL, NULL, &runtime), ==, MM_MT6293_SESSION_DISABLED);
    g_assert_cmpint (mm_mt6293_session_mode (NULL, dirs, NULL), ==, MM_MT6293_SESSION_DISABLED);
    g_assert_cmpint (mm_mt6293_session_mode (NULL, MM_MT6293_IMS_DIR, &runtime), ==, MM_MT6293_SESSION_DISABLED);
    g_assert_cmpint (mm_mt6293_session_mode (NULL, "/run/mt6293", &runtime), ==, MM_MT6293_SESSION_AUTO);
    g_assert_cmpint (mm_mt6293_session_mode (NULL, dirs, &runtime), ==, MM_MT6293_SESSION_AUTO);
    g_assert_cmpint (mm_mt6293_session_mode ("0", dirs, &runtime), ==, MM_MT6293_SESSION_DISABLED);
    g_assert_cmpint (mm_mt6293_session_mode ("", dirs, &runtime), ==, MM_MT6293_SESSION_DISABLED);
    g_assert_cmpint (mm_mt6293_session_mode ("wrong", dirs, &runtime), ==, MM_MT6293_SESSION_DISABLED);
    g_assert_cmpint (mm_mt6293_session_mode ("networkmanager", NULL, NULL), ==, MM_MT6293_SESSION_NETWORK_MANAGER);
    g_assert_cmpint (mm_mt6293_session_mode ("1", NULL, NULL), ==, MM_MT6293_SESSION_STANDALONE);

    runtime.st_uid = 1000;
    g_assert_cmpint (mm_mt6293_session_mode (NULL, dirs, &runtime), ==, MM_MT6293_SESSION_DISABLED);
    runtime.st_uid = 0;
    runtime.st_mode = S_IFDIR | 0755;
    g_assert_cmpint (mm_mt6293_session_mode (NULL, dirs, &runtime), ==, MM_MT6293_SESSION_DISABLED);
    runtime.st_mode = S_IFLNK | 0700;
    g_assert_cmpint (mm_mt6293_session_mode (NULL, dirs, &runtime), ==, MM_MT6293_SESSION_DISABLED);
}

static void
test_session_controller (void)
{
    const gchar *driver = "/sys/bus/platform/drivers/mt6763-md1";
    struct stat node = { .st_mode = S_IFCHR | 0600, .st_rdev = makedev (10, 123) };

    g_assert_true (mm_mt6293_controller_matches (&node, "10:123\n", driver));
    g_assert_false (mm_mt6293_controller_matches (&node, "10:124\n", driver));
    g_assert_false (mm_mt6293_controller_matches (&node, "11:123\n", driver));
    g_assert_false (mm_mt6293_controller_matches (&node, NULL, driver));
    g_assert_false (mm_mt6293_controller_matches (&node, "10:123\n", NULL));
    g_assert_false (mm_mt6293_controller_matches (&node, "10:123\n", "/sys/bus/pci/drivers/mt6763-md1"));
    g_assert_false (mm_mt6293_controller_matches (&node, "10:123\n", "/sys/bus/platform/drivers/mt6768-md1"));
    node.st_uid = 1000;
    g_assert_false (mm_mt6293_controller_matches (&node, "10:123\n", driver));
    node.st_uid = 0;
    node.st_mode = S_IFCHR | 0660;
    g_assert_false (mm_mt6293_controller_matches (&node, "10:123\n", driver));
    node.st_mode = S_IFBLK | 0600;
    g_assert_false (mm_mt6293_controller_matches (&node, "10:123\n", driver));
    node.st_mode = S_IFLNK | 0600;
    g_assert_false (mm_mt6293_controller_matches (&node, "10:123\n", driver));
}

static void
test_platform (void)
{
    const gchar *soc[] = { "mt6763-md1", NULL };
    const gchar *other[] = { "mtk_t7xx", "unknown", NULL };
    MMMtkSocMuxLayout layout = mm_mt6293_mux_layout;

    g_assert_true (mm_mtk_soc_mux_layout_valid (&layout));
    layout.voice[1] = layout.commands[0];
    g_assert_false (mm_mtk_soc_mux_layout_valid (&layout));
    layout = mm_mt6293_mux_layout;
    layout.power = 255;
    g_assert_false (mm_mtk_soc_mux_layout_valid (&layout));
    layout = mm_mt6293_mux_layout;
    layout.n_channels--;
    g_assert_false (mm_mtk_soc_mux_layout_valid (&layout));

    g_assert_true (mm_mt6293_matches (soc));
    g_assert_false (mm_mt6293_matches (other));
    g_assert_false (mm_mt6293_matches (NULL));
    g_assert_true (mm_mtk_gen93_ccmni_matches (0, 0));
    g_assert_true (mm_mtk_gen93_ccmni_matches (65520, 20));
    g_assert_false (mm_mtk_gen93_ccmni_matches (65521, 21));
    g_assert_false (mm_mtk_gen93_ccmni_matches (65600, 0));
    g_assert_false (mm_mtk_gen93_ccmni_matches (101, 2));
    g_assert_false (mm_mtk_gen93_ccmni_matches (G_MAXUINT, G_MAXUINT));
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);
    g_test_add_func ("/mtk-soc/platform", test_platform);
    register_inventory_tests ();
    g_test_add_func ("/mtk-soc/network/modes", test_modes);
    g_test_add_func ("/mtk-soc/network/invalid-modes", test_invalid_modes);
    g_test_add_func ("/mtk-soc/network/profile-apn", test_profile_apn);
    g_test_add_func ("/mtk-soc/network/registration", test_registration);
    g_test_add_func ("/mtk-soc/network/apn", test_apn);
    g_test_add_func ("/mtk-soc/session/mode", test_session_mode);
    g_test_add_func ("/mtk-soc/session/controller", test_session_controller);
    g_test_add_func ("/mtk-soc/session/handshake", test_handshake);
    g_test_add_func ("/mtk-soc/voice/progress-mask", test_progress_mask);
    g_test_add_func ("/mtk-soc/voice/release", test_release);
    g_test_add_func ("/mtk-soc/voice/eaic", test_eaic);
    g_test_add_func ("/mtk-soc/voice/incoming", test_incoming);
    g_test_add_func ("/mtk-soc/voice/modify", test_modify);
    g_test_add_func ("/mtk-soc/voice/activation", test_activation);
    g_test_add_func ("/mtk-soc/voice/invalid", test_invalid);
    g_test_add_func ("/mtk-soc/voice/correlate", test_correlate);
    return g_test_run ();
}
