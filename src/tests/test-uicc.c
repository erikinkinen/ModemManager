/* SPDX-License-Identifier: GPL-2.0-or-later */
/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */

#include <config.h>
#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>
#include "mm-sim-uicc.h"

static void
test_apdu_lengths (void)
{
    static const struct {
        const gchar *hex;
        gboolean valid;
    } cases[] = {
        { "00A40000", TRUE },               /* case 1 */
        { "00B0000000", TRUE },             /* case 2S */
        { "00A40004026F38", TRUE },         /* case 3S */
        { "00A40004026F3800", TRUE },       /* case 4S */
        { "00B00000000100", TRUE },         /* case 2E */
        { "00DA0000000001FF", TRUE },       /* case 3E */
        { "00DA0000000001FF0000", TRUE },   /* case 4E */
        { "00A400", FALSE },
        { "00A400040201", FALSE },
        { "00A400040001", FALSE },
        { "00DA0000000000FF", FALSE },
        { "00DA0000000001FF01", FALSE },
        { "01B0000000", FALSE },           /* channel bits */
        { "40B0000000", FALSE },
        { "0070000001", FALSE },           /* broker owns MANAGE CHANNEL */
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (cases); i++) {
        g_autoptr(GError) error = NULL;
        g_autoptr(GBytes) bytes = NULL;
        gsize len;
        guint8 *buf = mm_utils_hexstr2bin (cases[i].hex, -1, &len, &error);

        g_assert_no_error (error);
        bytes = g_bytes_new_take (buf, len);
        g_assert_cmpint (mm_uicc_validate_apdu (bytes, 1, &error), ==, cases[i].valid);
        if (cases[i].valid)
            g_assert_no_error (error);
        else
            g_assert_error (error, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS);
    }
}

static void
test_channel_encoding (void)
{
    static const struct { guint8 cla, channel, expected; } cases[] = {
        { 0x00, 1, 0x01 }, { 0x08, 3, 0x0b }, { 0x80, 1, 0x81 },
        { 0x00, 4, 0x40 }, { 0x08, 19, 0x6f }, { 0x80, 19, 0xcf },
        { 0x10, 4, 0x50 }, { 0x88, 7, 0xe3 },
        { 0x04, 3, 0x07 }, { 0x0c, 2, 0x0e },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (cases); i++) {
        guint8 command[] = { cases[i].cla, 0xca, 0x00, 0x00, 0x00 };
        g_autoptr(GBytes) basic = g_bytes_new (command, sizeof (command));
        g_autoptr(GBytes) encoded = mm_uicc_channel_apdu (basic, cases[i].channel);
        const guint8 *bytes = g_bytes_get_data (encoded, NULL);

        g_assert_cmpuint (bytes[0], ==, cases[i].expected);
        g_assert_cmpmem (bytes + 1, 4, command + 1, 4);
        g_assert_cmpmem (g_bytes_get_data (basic, NULL), 5, command, 5);
    }
}

static void
test_secure_messaging (void)
{
    static const guint8 classes[] = { 0x04, 0x0c, 0x84, 0x8c };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (classes); i++) {
        const guint8 command[] = { classes[i], 0xca, 0x00, 0x00, 0x00 };
        g_autoptr(GBytes) bytes = g_bytes_new (command, sizeof (command));
        g_autoptr(GError) error = NULL;

        g_assert_true (mm_uicc_validate_apdu (bytes, 3, &error));
        g_assert_no_error (error);
        g_assert_false (mm_uicc_validate_apdu (bytes, 4, &error));
        g_assert_error (error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED);
    }
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);
    g_test_add_func ("/MM/UICC/apdu-lengths", test_apdu_lengths);
    g_test_add_func ("/MM/UICC/channel-encoding", test_channel_encoding);
    g_test_add_func ("/MM/UICC/secure-messaging", test_secure_messaging);
    return g_test_run ();
}
