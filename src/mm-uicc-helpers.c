/* SPDX-License-Identifier: GPL-2.0-or-later */
/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */

#include <config.h>
#include <string.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>
#include "mm-sim-uicc.h"

gboolean
mm_uicc_is_usim_aid (const guint8 *data, gsize len)
{
    static const guint8 prefix[] = { 0xa0, 0x00, 0x00, 0x00, 0x87, 0x10, 0x02 };

    return len >= sizeof (prefix) && len <= 16 && !memcmp (data, prefix, sizeof (prefix));
}

gboolean
mm_uicc_status_success (guint8 sw1, guint8 sw2)
{
    return (sw1 == 0x90 && sw2 == 0x00) || sw1 == 0x91;
}

gboolean
mm_uicc_validate_apdu (GBytes *bytes, guint channel, GError **error)
{
    const guint8 *data;
    gsize size;
    guint lc;

    data = g_bytes_get_data (bytes, &size);
    if (size < 4 || size > 65544)
        goto invalid;
    /* The broker owns the logical channels. The client supplies a class
     * byte encoded for the basic channel, including any SM/chaining bits. */
    if ((data[0] & 0x63) || data[1] == 0x70) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS,
                             "Invalid channel class or reserved MANAGE CHANNEL instruction");
        return FALSE;
    }
    /* ETSI TS 102 221, tables 10.4 and 10.4b: on further channels the
     * single SM bit only represents a command with an unauthenticated header. */
    if (channel >= 4 && (data[0] & 0x04)) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                             "Secure messaging mode unavailable on this logical channel");
        return FALSE;
    }
    if (size <= 5)
        return TRUE;
    lc = data[4];
    if (lc && (size == 5 + lc || size == 6 + lc))
        return TRUE;
    if (!lc && size >= 7) {
        lc = ((guint) data[5] << 8) | data[6];
        if (size == 7 || (lc && (size == 7 + lc || size == 9 + lc)))
            return TRUE;
    }
invalid:
    g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS, "Invalid command APDU length");
    return FALSE;
}

GBytes *
mm_uicc_channel_apdu (GBytes *command, guint channel)
{
    const guint8 *data;
    guint8 *copy;
    gsize len;

    g_assert (channel > 0 && channel <= 19);
    data = g_bytes_get_data (command, &len);
    copy = g_malloc (len);
    memcpy (copy, data, len);
    if (channel <= 3)
        copy[0] = (data[0] & 0xfc) | channel;
    else
        copy[0] = (data[0] & 0x90) | 0x40 | (channel - 4) | ((data[0] & 0x08) ? 0x20 : 0);
    return g_bytes_new_take (copy, len);
}

GBytes *
mm_uicc_response (const guint8 *data, gsize len, guint8 sw1, guint8 sw2)
{
    guint8 *out = g_malloc (len + 2);

    if (len)
        memcpy (out, data, len);
    out[len] = sw1;
    out[len + 1] = sw2;
    return g_bytes_new_take (out, len + 2);
}
