/* SPDX-License-Identifier: GPL-2.0-or-later */
/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */

#include <config.h>
#include <string.h>

#define _LIBMM_INSIDE_MMCLI
#include <libmm-glib.h>
#include "mmcli-sim-uicc.h"
#include "mmcli-output.h"

static gboolean
get_file_size (GBytes *fcp, guint *size, GError **error)
{
    const guint8 *data, *value;
    gsize left, length;
    guint tag;

    data = g_bytes_get_data (fcp, &left);
    if (!mm_utils_next_ber_tlv (&data, &left, &tag, &value, &length) || tag != 0x62 || left)
        goto invalid;
    data = value;
    left = length;
    while (left) {
        if (!mm_utils_next_ber_tlv (&data, &left, &tag, &value, &length))
            goto invalid;
        if (tag == 0x80) {
            if (!length || length > 2)
                goto invalid;
            *size = (length == 2) ? (value[0] << 8) | value[1] : value[0];
            if (*size > 0x8000)
                goto invalid;
            return TRUE;
        }
    }
invalid:
    g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Missing or invalid EF size in SELECT response");
    return FALSE;
}

/* Consume procedure bytes for the read-only USIM workflow. The generic
 * --sim-send-apdu option always returns the actual card status to its caller. */
static GBytes *
read_response (MMUiccChannel *channel, GBytes *command, GBytes *initial, GError **error)
{
    g_autoptr(GByteArray) result = g_byte_array_new ();
    g_autoptr(GBytes) next = command ? g_bytes_ref (command) : NULL;
    g_autoptr(GBytes) reply = initial ? g_bytes_ref (initial) : NULL;
    gboolean corrected = FALSE;
    guint i;

    for (i = 0; i < 256; i++) {
        const guint8 *data;
        gsize len;
        guint8 sw1, sw2;
        guint8 get_response[] = { 0x00, 0xc0, 0x00, 0x00, 0x00 };

        if (!reply)
            reply = mm_uicc_channel_send_apdu_sync (channel, next, NULL, error);
        if (!reply)
            return NULL;
        data = g_bytes_get_data (reply, &len);
        if (len < 2 || result->len + len - 2 > 65536)
            break;
        sw1 = data[len - 2];
        sw2 = data[len - 1];
        if (sw1 == 0x6c && next && g_bytes_get_size (next) == 5 && !corrected) {
            guint8 with_le[5];

            memcpy (with_le, g_bytes_get_data (next, NULL), 5);
            with_le[4] = sw2;
            g_clear_pointer (&next, g_bytes_unref);
            next = g_bytes_new (with_le, 5);
            corrected = TRUE;
        } else {
            g_byte_array_append (result, data, len - 2);
            if ((sw1 == 0x90 && !sw2) || sw1 == 0x91 ||
                (sw1 == 0x62 && sw2 == 0x82 && command &&
                 ((const guint8 *) g_bytes_get_data (command, NULL))[1] == 0xb0))
                return g_byte_array_free_to_bytes (g_steal_pointer (&result));
            if (sw1 != 0x61 && sw1 != 0x9f) {
                g_set_error (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Card returned %02X%02X", sw1, sw2);
                return NULL;
            }
            get_response[4] = sw2;
            g_clear_pointer (&next, g_bytes_unref);
            next = g_bytes_new (get_response, sizeof (get_response));
            corrected = FALSE;
        }
        g_clear_pointer (&reply, g_bytes_unref);
    }
    g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Invalid or excessive card response");
    return NULL;
}

static GBytes *
read_ef (MMUiccChannel *channel, guint16 fid, GError **error)
{
    guint8 select[] = { 0x00, 0xa4, 0x00, 0x04, 0x02, fid >> 8, fid & 0xff };
    g_autoptr(GBytes) command = g_bytes_new (select, sizeof (select));
    g_autoptr(GBytes) fcp = NULL;
    g_autoptr(GByteArray) contents = NULL;
    guint size;

    fcp = read_response (channel, command, NULL, error);
    if (!fcp || !get_file_size (fcp, &size, error))
        goto fail;
    contents = g_byte_array_sized_new (size);
    while (contents->len < size) {
        guint count = MIN (size - contents->len, 256);
        guint8 read[] = { 0x00, 0xb0, contents->len >> 8, contents->len & 0xff, count & 0xff };
        g_autoptr(GBytes) request = g_bytes_new (read, sizeof (read));
        g_autoptr(GBytes) part = read_response (channel, request, NULL, error);
        gsize n;

        if (!part)
            goto fail;
        n = g_bytes_get_size (part);
        if (!n || n > size - contents->len || n > 256) {
            g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Invalid READ BINARY response length");
            goto fail;
        }
        g_byte_array_append (contents, g_bytes_get_data (part, NULL), n);
    }
    return g_byte_array_free_to_bytes (g_steal_pointer (&contents));
fail:
    g_prefix_error (error, "Reading EF %04X: ", fid);
    return NULL;
}

static gchar *
decode_apn (const guint8 *data, gsize size)
{
    g_autoptr(GString) name = g_string_new (NULL);

    if (size > 100)
        return NULL;
    while (size) {
        guint n = *data++;
        guint i;

        size--;
        if (!n || n > 63 || n > size)
            return NULL;
        if (!g_ascii_isalnum (data[0]) || !g_ascii_isalnum (data[n - 1]))
            return NULL;
        if (name->len)
            g_string_append_c (name, '.');
        for (i = 0; i < n; i++) {
            if (!g_ascii_isalnum (data[i]) && data[i] != '-')
                return NULL;
            g_string_append_c (name, data[i]);
        }
        size -= n;
        data += n;
    }
    return g_string_free (g_steal_pointer (&name), FALSE);
}

static gboolean
read_allowed_apns (MMUiccChannel *channel, GBytes *selected, GError **error)
{
    g_autoptr(GBytes) select_data = NULL;
    g_autoptr(GBytes) ust = NULL;
    g_autoptr(GBytes) est = NULL;
    g_autoptr(GBytes) acl = NULL;
    g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func (g_free);
    const guint8 *data;
    gsize size;
    guint count, i;
    gboolean enabled, network_provided = FALSE;

    select_data = read_response (channel, NULL, selected, error);
    if (!select_data)
        return FALSE;
    ust = read_ef (channel, 0x6f38, error);
    if (!ust)
        return FALSE;
    data = g_bytes_get_data (ust, &size);
    if (!size)
        goto invalid;
    /* TS 31.102, service 35 in EF.UST and service 3 in EF.EST. */
    if (size < 5 || !(data[4] & 0x04)) {
        mmcli_output_string (MMC_F_SIM_UICC_APN_CONTROL, "unavailable");
        return TRUE;
    }
    est = read_ef (channel, 0x6f56, error);
    if (!est)
        return FALSE;
    data = g_bytes_get_data (est, &size);
    if (!size)
        goto invalid;
    enabled = !!(data[0] & 0x04);
    acl = read_ef (channel, 0x6f57, error);
    if (!acl)
        return FALSE;
    data = g_bytes_get_data (acl, &size);
    if (!size)
        goto invalid;
    count = *data++;
    size--;
    for (i = 0; i < count; i++) {
        const guint8 *value;
        gsize length;
        guint tag;
        gchar *apn;

        if (!mm_utils_next_ber_tlv (&data, &size, &tag, &value, &length) || tag != 0xdd)
            goto invalid;
        if (!length) {
            network_provided = TRUE;
            continue;
        }
        apn = decode_apn (value, length);
        if (!apn)
            goto invalid;
        g_ptr_array_add (names, apn);
    }
    while (size--) {
        if (*data++ != 0xff)
            goto invalid;
    }
    g_ptr_array_add (names, NULL);
    mmcli_output_string (MMC_F_SIM_UICC_APN_CONTROL, enabled ? "enabled" : "disabled");
    mmcli_output_string (MMC_F_SIM_UICC_NETWORK_PROVIDED, network_provided ? "listed" : "absent");
    mmcli_output_string_array (MMC_F_SIM_UICC_ALLOWED_APNS, (const gchar **) names->pdata, TRUE);
    return TRUE;
invalid:
    g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Malformed USIM APN control data");
    return FALSE;
}

static GBytes *
parse_hex (const gchar *hex, GError **error)
{
    gsize size;
    guint8 *data;

    if (!*hex) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS, "Empty hexadecimal argument");
        return NULL;
    }
    data = mm_utils_hexstr2bin (hex, -1, &size, error);
    return data ? g_bytes_new_take (data, size) : NULL;
}

static gchar *
format_bytes (GBytes *bytes)
{
    return mm_utils_bin2hexstr (g_bytes_get_data (bytes, NULL), g_bytes_get_size (bytes));
}

gboolean
mmcli_sim_uicc_run (MMSim *sim, const gchar *apdu_sequence, const gchar *usim_aid, GError **error)
{
    g_autoptr(MMUiccChannel) channel = NULL;
    g_autoptr(GBytes) aid = NULL;
    g_autoptr(GBytes) selected = NULL;
    g_autoptr(GPtrArray) commands = g_ptr_array_new_with_free_func ((GDestroyNotify) g_bytes_unref);
    g_autoptr(GPtrArray) replies = g_ptr_array_new_with_free_func (g_free);
    g_autoptr(GError) close_error = NULL;
    gboolean ok = FALSE;
    guint i;

    if (apdu_sequence) {
        g_auto(GStrv) args = g_strsplit (apdu_sequence, ",", -1);

        if (g_strv_length (args) < 2) {
            g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS, "Expected AID,APDU[,APDU...]");
            return FALSE;
        }
        aid = parse_hex (args[0], error);
        if (!aid)
            return FALSE;
        for (i = 1; args[i]; i++) {
            GBytes *apdu = parse_hex (args[i], error);
            if (!apdu)
                return FALSE;
            g_ptr_array_add (commands, apdu);
        }
    } else {
        aid = usim_aid ? parse_hex (usim_aid, error) : g_bytes_new (NULL, 0);
        if (!aid)
            return FALSE;
    }

    channel = mm_sim_open_uicc_channel_sync (sim, aid, 0x04, 0, &selected, NULL, error);
    if (!channel)
        return FALSE;
    if (!apdu_sequence)
        ok = read_allowed_apns (channel, selected, error);
    else {
        for (i = 0; i < commands->len; i++) {
            g_autoptr(GBytes) reply = mm_uicc_channel_send_apdu_sync (
                channel, g_ptr_array_index (commands, i), NULL, error);
            if (!reply)
                goto out;
            g_ptr_array_add (replies, format_bytes (reply));
        }
        g_ptr_array_add (replies, NULL);
        mmcli_output_string_take (MMC_F_SIM_UICC_SELECT_RESPONSE, format_bytes (selected));
        mmcli_output_string_array (MMC_F_SIM_UICC_APDU_RESPONSES, (const gchar **) replies->pdata, TRUE);
        ok = TRUE;
    }
out:
    if (!mm_uicc_channel_close_sync (channel, NULL, &close_error) && ok) {
        g_propagate_prefixed_error (error, g_steal_pointer (&close_error), "Closing UICC channel: ");
        return FALSE;
    }
    if (ok)
        mmcli_output_dump ();
    return ok;
}

static gboolean get_atr;
static gboolean get_capabilities;
static gchar *set_capabilities;
static gboolean get_passthrough;
static gchar *set_passthrough;

void
mmcli_sim_uicc_add_control_options (GOptionGroup *group)
{
    static const GOptionEntry options[] = {
        { "sim-get-atr", 0, 0, G_OPTION_ARG_NONE, &get_atr, "Read the card's answer to reset.", NULL },
        { "sim-get-terminal-capabilities", 0, 0, G_OPTION_ARG_NONE, &get_capabilities,
          "Read the terminal capability objects stored by the modem.", NULL },
        { "sim-set-terminal-capabilities", 0, 0, G_OPTION_ARG_STRING, &set_capabilities,
          "Store terminal capability objects for the next card initialization.", "HEX-TLV[,HEX-TLV...]|none" },
        { "sim-get-passthrough", 0, 0, G_OPTION_ARG_NONE, &get_passthrough, "Read the UICC passthrough mode.", NULL },
        { "sim-set-passthrough", 0, 0, G_OPTION_ARG_STRING, &set_passthrough,
          "Reset the card and change passthrough mode on a disabled modem.", "on|off" },
        { NULL }
    };

    g_option_group_add_entries (group, options);
}

guint
mmcli_sim_uicc_control_actions (void)
{
    return get_atr + get_capabilities + !!set_capabilities + get_passthrough + !!set_passthrough;
}

gboolean
mmcli_sim_uicc_run_control (MMSim *sim, GError **error)
{
    g_autoptr(GVariant) reply = NULL;
    g_autoptr(GVariant) capabilities = NULL;
    GVariant *params = NULL;
    const gchar *method;
    gboolean enabled = FALSE;

    if (get_atr)
        method = "org.freedesktop.ModemManager1.Sim.Uicc.GetAtr";
    else if (get_capabilities)
        method = "org.freedesktop.ModemManager1.Sim.Uicc.GetTerminalCapabilities";
    else if (set_capabilities) {
        g_auto(GVariantBuilder) builder = G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE ("aay"));

        if (!g_str_equal (set_capabilities, "none")) {
            g_auto(GStrv) values = g_strsplit (set_capabilities, ",", -1);
            guint i;

            if (!values[0]) {
                g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS, "Expected a TLV or none");
                return FALSE;
            }
            for (i = 0; values[i]; i++) {
                g_autoptr(GBytes) bytes = parse_hex (values[i], error);

                if (!bytes)
                    return FALSE;
                g_variant_builder_add_value (&builder, g_variant_new_from_bytes (G_VARIANT_TYPE ("ay"), bytes, TRUE));
            }
        }
        capabilities = g_variant_ref_sink (g_variant_builder_end (&builder));
        params = g_variant_new ("(@aay)", capabilities);
        method = "org.freedesktop.ModemManager1.Sim.Uicc.SetTerminalCapabilities";
    } else if (get_passthrough)
        method = "org.freedesktop.ModemManager1.Sim.Uicc.GetPassThrough";
    else {
        if (!g_str_equal (set_passthrough, "on") && !g_str_equal (set_passthrough, "off")) {
            g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS, "Expected passthrough on or off");
            return FALSE;
        }
        enabled = g_str_equal (set_passthrough, "on");
        params = g_variant_new ("(b)", enabled);
        method = "org.freedesktop.ModemManager1.Sim.Uicc.SetPassThrough";
    }
    reply = g_dbus_proxy_call_sync (G_DBUS_PROXY (sim), method, params, G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION,
                                    -1, NULL, error);
    if (!reply)
        return FALSE;
    if (get_atr) {
        g_autoptr(GVariant) value = g_variant_get_child_value (reply, 0);
        g_autoptr(GBytes) atr = g_variant_get_data_as_bytes (value);
        mmcli_output_string_take (MMC_F_SIM_UICC_ATR, format_bytes (atr));
    } else if (get_capabilities || set_capabilities) {
        g_autoptr(GPtrArray) values = g_ptr_array_new_with_free_func (g_free);
        gsize i;

        if (get_capabilities)
            capabilities = g_variant_get_child_value (reply, 0);
        for (i = 0; i < g_variant_n_children (capabilities); i++) {
            g_autoptr(GVariant) value = g_variant_get_child_value (capabilities, i);
            g_autoptr(GBytes) bytes = g_variant_get_data_as_bytes (value);
            g_ptr_array_add (values, format_bytes (bytes));
        }
        g_ptr_array_add (values, NULL);
        mmcli_output_string_array (MMC_F_SIM_UICC_CAPABILITIES, (const gchar **) values->pdata, TRUE);
    } else {
        if (get_passthrough)
            g_variant_get (reply, "(b)", &enabled);
        mmcli_output_string (MMC_F_SIM_UICC_PASSTHROUGH, enabled ? "on" : "off");
    }
    mmcli_output_dump ();
    return TRUE;
}
