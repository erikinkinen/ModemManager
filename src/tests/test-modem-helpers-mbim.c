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
 * Copyright (c) 2025 Dan Williams <dan@ioncontrol.co>
 */

#include <glib.h>
#include <glib-object.h>
#include <string.h>
#include <stdlib.h>
#include <locale.h>

#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-enums-types.h"
#include "mm-flags-types.h"
#include "mm-modem-helpers-mbim.h"
#include "mm-log-test.h"

/*****************************************************************************/

typedef struct {
    const MbimDataClass data_class;
    const gdouble       rssi;
    const gdouble       rscp;
    const gdouble       ecio;
    const gdouble       sinr;
    const gdouble       io;
    const gdouble       rsrq;
    const gdouble       rsrp;
    const gdouble       snr;
    const gdouble       error_rate;
} ExpectedSignal;

typedef struct {
    const gchar    *detail;
    const gboolean  expect_success;

    const MbimDataClass   data_class;
    const guint           coded_rssi;
    const guint           coded_error_rate;
    const MbimRsrpSnrInfo rsrp_snr[2];

    const ExpectedSignal expected[2];
} SignalStateTestcase;

const SignalStateTestcase signal_tests[] = {
    { "5g-no-rsrp-snr",
      TRUE,
      MBIM_DATA_CLASS_5G_SA,
      16, 99,
      { { .system_type = MBIM_DATA_CLASS_NONE }, { .system_type = MBIM_DATA_CLASS_NONE } },
      { { MBIM_DATA_CLASS_5G_SA,
          -81,
          MM_SIGNAL_UNKNOWN,
          MM_SIGNAL_UNKNOWN,
          MM_SIGNAL_UNKNOWN,
          MM_SIGNAL_UNKNOWN,
          MM_SIGNAL_UNKNOWN,
          MM_SIGNAL_UNKNOWN,
          MM_SIGNAL_UNKNOWN,
          MM_SIGNAL_UNKNOWN,
        },
        { MBIM_DATA_CLASS_NONE }
      },
    },
};

#if 0
typedef struct {
    guint32 rsrp;
    guint32 snr;
    guint32 rsrp_threshold;
    guint32 snr_threshold;
    guint32 system_type;
} MbimRsrpSnrInfo;
#endif

static MMSignal *
select_signal_for_data_class (MbimDataClass   data_class,
                              MMSignal      **cdma,
                              MMSignal      **evdo,
                              MMSignal      **gsm,
                              MMSignal      **umts,
                              MMSignal      **lte,
                              MMSignal      **nr5g)
{
    if (data_class & (MBIM_DATA_CLASS_5G_NSA |
                      MBIM_DATA_CLASS_5G_SA))
        return *nr5g;
    if (data_class & (MBIM_DATA_CLASS_LTE))
        return *lte;
    if (data_class & (MBIM_DATA_CLASS_UMTS |
                      MBIM_DATA_CLASS_HSDPA |
                      MBIM_DATA_CLASS_HSUPA))
        return *umts;
    if (data_class & (MBIM_DATA_CLASS_GPRS |
                      MBIM_DATA_CLASS_EDGE))
        return *gsm;
    if (data_class & (MBIM_DATA_CLASS_1XEVDO |
                      MBIM_DATA_CLASS_1XEVDO_REVA |
                      MBIM_DATA_CLASS_1XEVDV |
                      MBIM_DATA_CLASS_3XRTT |
                      MBIM_DATA_CLASS_1XEVDO_REVB))
        return *evdo;
    if (data_class & MBIM_DATA_CLASS_1XRTT)
        return *cdma;
    return NULL;
}

static void
test_signal_state_case (gconstpointer user_data)
{
    const SignalStateTestcase *tc = user_data;
    gboolean                   success;
    guint                      count;
    g_autoptr(MMSignal)        cdma;
    g_autoptr(MMSignal)        evdo;
    g_autoptr(MMSignal)        gsm;
    g_autoptr(MMSignal)        umts;
    g_autoptr(MMSignal)        lte;
    g_autoptr(MMSignal)        nr5g;
    MMSignal                  *tmp;

    for (count = 0;
         count < G_N_ELEMENTS (tc->rsrp_snr) && tc->rsrp_snr[count].system_type;
         count++);

    success = mm_signal_from_mbim_signal_state (tc->data_class,
                                                tc->coded_rssi,
                                                tc->coded_error_rate,
                                                (MbimRsrpSnrInfo **) &tc->rsrp_snr,
                                                count,
                                                NULL,
                                                &cdma,
                                                &evdo,
                                                &gsm,
                                                &umts,
                                                &lte,
                                                &nr5g);
    g_assert_cmpint (success, ==, tc->expect_success);

    for (count = 0;
         count < G_N_ELEMENTS (tc->expected) && (tc->expected[count].data_class != MBIM_DATA_CLASS_NONE);
         count++) {
        tmp = select_signal_for_data_class (tc->expected[count].data_class,
                                            &cdma, &evdo, &gsm, &umts, &lte, &nr5g);
        g_assert (tmp);
        g_assert_cmpfloat (mm_signal_get_rssi (tmp), ==, tc->expected[count].rssi);
        g_assert_cmpfloat (mm_signal_get_rscp (tmp), ==, tc->expected[count].rscp);
        g_assert_cmpfloat (mm_signal_get_ecio (tmp), ==, tc->expected[count].ecio);
        g_assert_cmpfloat (mm_signal_get_sinr (tmp), ==, tc->expected[count].sinr);
        g_assert_cmpfloat (mm_signal_get_io (tmp), ==, tc->expected[count].io);
        g_assert_cmpfloat (mm_signal_get_rsrq (tmp), ==, tc->expected[count].rsrq);
        g_assert_cmpfloat (mm_signal_get_rsrp (tmp), ==, tc->expected[count].rsrp);
        g_assert_cmpfloat (mm_signal_get_snr (tmp), ==, tc->expected[count].snr);
        g_assert_cmpfloat (mm_signal_get_error_rate (tmp), ==, tc->expected[count].error_rate);
    }
    if (count == 0 ) {
        g_assert (!cdma);
        g_assert (!evdo);
        g_assert (!gsm);
        g_assert (!umts);
        g_assert (!lte);
        g_assert (!nr5g);
    }
}

/*****************************************************************************/

static MbimMessage *
uicc_reply (guint32 cid, const guint8 *info, guint32 size)
{
    g_autoptr(GByteArray) bytes = g_byte_array_sized_new (48 + size);
    guint32 header[12] = { 0 };

    header[0] = GUINT32_TO_LE (MBIM_MESSAGE_TYPE_COMMAND_DONE);
    header[1] = GUINT32_TO_LE (48 + size);
    header[2] = GUINT32_TO_LE (1);
    header[3] = GUINT32_TO_LE (1);
    memcpy (&header[5], mbim_uuid_from_service (MBIM_SERVICE_MS_UICC_LOW_LEVEL_ACCESS), 16);
    header[9] = GUINT32_TO_LE (cid);
    header[11] = GUINT32_TO_LE (size);
    g_byte_array_append (bytes, (const guint8 *) header, sizeof (header));
    g_byte_array_append (bytes, info, size);
    return mbim_message_new (bytes->data, bytes->len);
}

static void
test_uicc_apdu (void)
{
    static const struct {
        guint8                  cla;
        guint                   channel;
        MbimUiccSecureMessaging security;
        MbimUiccClassByteType   type;
    } cases[] = {
        { 0x00,  1, MBIM_UICC_SECURE_MESSAGING_NONE,        MBIM_UICC_CLASS_BYTE_TYPE_INTER_INDUSTRY },
        { 0x08, 19, MBIM_UICC_SECURE_MESSAGING_NO_HDR_AUTH, MBIM_UICC_CLASS_BYTE_TYPE_INTER_INDUSTRY },
        { 0x80,  4, MBIM_UICC_SECURE_MESSAGING_NONE,        MBIM_UICC_CLASS_BYTE_TYPE_EXTENDED },
        { 0x88,  3, MBIM_UICC_SECURE_MESSAGING_NO_HDR_AUTH, MBIM_UICC_CLASS_BYTE_TYPE_EXTENDED },
    };
    static const guint8 unsupported[] = { 0x04, 0x0c, 0x10, 0x84 };
    guint               i;

    for (i = 0; i < G_N_ELEMENTS (cases); i++) {
        const guint8           apdu[] = { cases[i].cla, 0xca, 0, 0, 2, 0xde, 0xad };
        const guint32          fields[] = { GUINT32_TO_LE (cases[i].channel), GUINT32_TO_LE (cases[i].security),
                                            GUINT32_TO_LE (cases[i].type), GUINT32_TO_LE (sizeof (apdu)), GUINT32_TO_LE (20) };
        g_autoptr(GBytes)      command = g_bytes_new (apdu, sizeof (apdu));
        g_autoptr(MbimMessage) request = NULL;
        g_autoptr(GError)      error = NULL;
        const guint8          *data;
        guint32                size;

        request = mm_mbim_uicc_apdu_request (cases[i].channel, command, &error);
        g_assert_no_error (error);
        g_assert_cmpuint (mbim_message_command_get_cid (request), ==, MBIM_CID_MS_UICC_LOW_LEVEL_ACCESS_APDU);
        data = mbim_message_command_get_raw_information_buffer (request, &size);
        g_assert_cmpuint (size, >=, sizeof (fields) + sizeof (apdu));
        g_assert_cmpmem (data, sizeof (fields), fields, sizeof (fields));
        g_assert_cmpmem (data + sizeof (fields), sizeof (apdu), apdu, sizeof (apdu));
    }

    for (i = 0; i < G_N_ELEMENTS (unsupported); i++) {
        const guint8           apdu[] = { unsupported[i], 0xca, 0, 0 };
        g_autoptr(GBytes)      command = g_bytes_new (apdu, sizeof (apdu));
        g_autoptr(MbimMessage) request = NULL;
        g_autoptr(GError)      error = NULL;

        request = mm_mbim_uicc_apdu_request (1, command, &error);
        g_assert_error (error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED);
        g_assert_null (request);
    }
}

static void
test_uicc_controls (void)
{
    static const guint8 atr_info[] = { 4, 0, 0, 0, 8, 0, 0, 0, 0x3b, 0x80, 0x00, 0x01 };
    static const guint8 tlv[] = { 0x80, 0x01, 0x00 };
    static const guint8 enabled[] = { 1, 0, 0, 0 };
    MMUiccControl control = { MM_UICC_GET_ATR, NULL };
    g_autoptr(MbimMessage) request = NULL;
    g_autoptr(MbimMessage) reply = NULL;
    g_autoptr(GVariant) result = NULL;
    g_autoptr(GVariant) argument = NULL;
    g_autoptr(GVariant) value = NULL;
    g_autoptr(GError) error = NULL;
    const guint8 *data;
    guint32 size;
    gboolean passthrough;

    request = mm_mbim_uicc_control_request (&control, &error);
    g_assert_no_error (error);
    g_assert_cmpuint (mbim_message_command_get_cid (request), ==, MBIM_CID_MS_UICC_LOW_LEVEL_ACCESS_ATR);
    reply = uicc_reply (MBIM_CID_MS_UICC_LOW_LEVEL_ACCESS_ATR, atr_info, sizeof (atr_info));
    result = mm_mbim_uicc_control_response (&control, reply, &error);
    g_assert_no_error (error);
    value = g_variant_get_child_value (result, 0);
    g_assert_cmpmem (g_variant_get_data (value), g_variant_get_size (value), atr_info + 8, 4);
    g_clear_pointer (&value, g_variant_unref);
    g_clear_pointer (&result, g_variant_unref);
    g_clear_pointer (&reply, mbim_message_unref);
    g_clear_pointer (&request, mbim_message_unref);

    value = g_variant_ref_sink (g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, tlv, sizeof (tlv), 1));
    argument = g_variant_ref_sink (g_variant_new_array (G_VARIANT_TYPE ("ay"), &value, 1));
    control.operation = MM_UICC_SET_CAPABILITIES;
    control.argument = argument;
    request = mm_mbim_uicc_control_request (&control, &error);
    g_assert_no_error (error);
    g_assert_cmpuint (mbim_message_command_get_cid (request), ==, MBIM_CID_MS_UICC_LOW_LEVEL_ACCESS_TERMINAL_CAPABILITY);
    data = mbim_message_command_get_raw_information_buffer (request, &size);
    reply = uicc_reply (MBIM_CID_MS_UICC_LOW_LEVEL_ACCESS_TERMINAL_CAPABILITY, data, size);
    control.operation = MM_UICC_GET_CAPABILITIES;
    result = mm_mbim_uicc_control_response (&control, reply, &error);
    g_assert_no_error (error);
    g_clear_pointer (&value, g_variant_unref);
    value = g_variant_get_child_value (result, 0);
    g_assert_true (g_variant_equal (value, argument));
    g_clear_pointer (&result, g_variant_unref);
    g_clear_pointer (&reply, mbim_message_unref);
    g_clear_pointer (&request, mbim_message_unref);
    g_clear_pointer (&argument, g_variant_unref);
    g_clear_pointer (&value, g_variant_unref);

    value = g_variant_ref_sink (g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, tlv, 2, 1));
    argument = g_variant_ref_sink (g_variant_new_array (G_VARIANT_TYPE ("ay"), &value, 1));
    control.operation = MM_UICC_SET_CAPABILITIES;
    control.argument = argument;
    request = mm_mbim_uicc_control_request (&control, &error);
    g_assert_null (request);
    g_assert_error (error, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS);
    g_clear_error (&error);
    g_clear_pointer (&argument, g_variant_unref);

    argument = g_variant_ref_sink (g_variant_new_boolean (FALSE));
    control.operation = MM_UICC_SET_PASSTHROUGH;
    control.argument = argument;
    request = mm_mbim_uicc_control_request (&control, &error);
    g_assert_no_error (error);
    g_assert_cmpuint (mbim_message_command_get_cid (request), ==, MBIM_CID_MS_UICC_LOW_LEVEL_ACCESS_RESET);
    reply = uicc_reply (MBIM_CID_MS_UICC_LOW_LEVEL_ACCESS_RESET, enabled, sizeof (enabled));
    result = mm_mbim_uicc_control_response (&control, reply, &error);
    g_assert_null (result);
    g_assert_error (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED);
    g_clear_error (&error);
    control.operation = MM_UICC_GET_PASSTHROUGH;
    result = mm_mbim_uicc_control_response (&control, reply, &error);
    g_assert_no_error (error);
    g_variant_get (result, "(b)", &passthrough);
    g_assert_true (passthrough);
}

int main (int argc, char **argv)
{
    guint i;

    setlocale (LC_ALL, "");

    g_test_init (&argc, &argv, NULL);
    g_test_add_func ("/MM/MBIM/UICC/apdu", test_uicc_apdu);
    g_test_add_func ("/MM/MBIM/UICC/controls", test_uicc_controls);

    for (i = 0; i < G_N_ELEMENTS (signal_tests); i++) {
        g_autofree gchar *detail;

        detail = g_strdup_printf ("/MM/mbim/signal-state/%s", signal_tests[i].detail);
        g_test_add_data_func (detail, &signal_tests[i], test_signal_state_case);
    }

    return g_test_run ();
}
