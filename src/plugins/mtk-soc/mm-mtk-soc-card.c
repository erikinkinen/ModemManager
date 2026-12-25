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

/* MediaTek SoC modem USIM for a native IMS client. One operation at a time.
 * A local client cannot select a file, choose an APDU or keep a channel.
 * Neither identity files nor PINs are needed here. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <config.h>
#include <string.h>

#include "mm-gdbus-mtk-ims.h"
#include "mm-base-sim.h"
#include "mm-mtk-soc-card.h"
#include "mm-mtk-soc-slots.h"
#include "mm-base-modem-at.h"
#include "mm-iface-modem.h"
#include "mm-modem-helpers.h"
#include "mm-log-object.h"

#define CARD_TAG "mm-mtk-soc-card"

typedef enum {
    DIRECTORY,
    OPEN_CHANNEL,
    EXCHANGE,
    RESPONSE,
    CLOSE_CHANNEL
} CardStep;

typedef struct {
    CardStep step;
    guint record;
    guint length;
    gchar *aid;
    guint channel;
    guint retries;
    gboolean authenticate;
    guint8 challenge[16];
    guint8 token[16];
    guint8 answer[258];
    gsize answer_len;
} Transfer;

typedef struct {
    MMBaseModem *modem; /* Held during a transfer. */
    const MMMtkSocImsOps *ops;
    GDBusMethodInvocation *invocation;
    gchar *sim;
    gboolean uncertain;
    Transfer transfer;
} Card;

static gboolean
next_tlv (const guint8 **cursor, gsize *left, guint8 *tag, const guint8 **data, gsize *len)
{
    const guint8 *p = *cursor;
    gsize offset = 2;

    if (*left < 2)
        return FALSE;
    *tag = p[0];
    *len = p[1];
    if (*len == 0x81 && *left > 2)
        *len = p[offset++];
    else if (*len >= 0x80)
        return FALSE;
    if (*len > *left - offset)
        return FALSE;
    *data = p + offset;
    *cursor = *data + *len;
    *left -= offset + *len;
    return TRUE;
}

/* EF_DIR is linear fixed, one application template per record. This
 * backend currently supports the board's single USIM without an ISIM.
 * Never silently choose between applications with different identities. */
static gboolean
directory_entry (Transfer *transfer, const guint8 *buf, gsize size)
{
    static const guint8 rid[] = { 0xa0, 0, 0, 0, 0x87, 0x10 };
    const guint8 *app;
    gsize left;
    guint8 tag;

    if (size > 0 && (*buf == 0xff || !*buf))
        return TRUE;
    if (!next_tlv (&buf, &size, &tag, &app, &left) || tag != 0x61)
        return FALSE;
    while (left) {
        const guint8 *value;
        gsize len;

        if (!next_tlv (&app, &left, &tag, &value, &len))
            return FALSE;
        if (tag != 0x4f || len < 7 || memcmp (value, rid, sizeof (rid)))
            continue;
        if (value[6] == 4)
            return FALSE;
        if (value[6] != 2)
            continue;
        if (len > 16 || transfer->aid)
            return FALSE;
        transfer->aid = mm_utils_bin2hexstr (value, len);
    }
    return TRUE;
}

static gboolean
directory_result (Transfer *transfer, const gchar *line)
{
    g_autoptr(GRegex) pattern = g_regex_new (
        "\\A\\+CRSM: *([0-9]{1,3}), *([0-9]{1,3})(?:, *(\")?([a-fA-F0-9]{0,512})(?(3)\"))?\\z",
        0, 0, NULL);
    g_autoptr(GMatchInfo) info = NULL;
    g_autofree gchar *hex = NULL;
    g_autofree guint8 *data = NULL;
    gsize len;
    guint sw1, sw2;

    if (!line || !g_regex_match (pattern, line, 0, &info) ||
        !mm_get_uint_from_match_info (info, 1, &sw1) ||
        !mm_get_uint_from_match_info (info, 2, &sw2))
        return FALSE;
    if (sw1 == 0x6c && sw2 && sw2 <= 255 && !transfer->length) {
        transfer->length = sw2;
        return TRUE;
    }
    if (sw1 == 0x6a && sw2 == 0x83 && transfer->aid) {
        transfer->step = OPEN_CHANNEL;
        return TRUE;
    }
    hex = g_match_info_fetch (info, 4);
    if (sw1 != 0x90 || sw2 || !hex || !*hex || transfer->record > 16)
        return FALSE;
    data = mm_utils_hexstr2bin (hex, -1, &len, NULL);
    if (!data || !directory_entry (transfer, data, len))
        return FALSE;
    transfer->record++;
    transfer->length = 0;
    return TRUE;
}

static gboolean
channel_result (Transfer *transfer, const gchar *line)
{
    guint channel;

    if (!line)
        return FALSE;
    if (g_str_has_prefix (line, "+CCHO:"))
        line += strlen ("+CCHO:");
    if (!mm_get_uint_from_str (line, &channel) || channel < 1 || channel > 19)
        return FALSE;
    transfer->channel = channel;
    transfer->step = EXCHANGE;
    return TRUE;
}

static guint
channel_class (guint channel)
{
    return channel <= 3 ? channel : 0x40 + channel - 4;
}

static gchar *
card_command (Transfer *transfer)
{
    g_autofree gchar *apdu = NULL;
    guint cla = channel_class (transfer->channel);

    switch (transfer->step) {
    case DIRECTORY:
        return g_strdup_printf ("+CRSM=178,12032,%u,4,%u", transfer->record, transfer->length);
    case OPEN_CHANNEL:
        return g_strdup_printf ("+CCHO=\"%s\"", transfer->aid);
    case EXCHANGE:
        if (!transfer->authenticate)
            /* Select EF_UST with no FCI. Do not read any file content. */
            apdu = g_strdup_printf ("%02XA4000C026F38", cla);
        else {
            g_autofree gchar *rand_hex = mm_utils_bin2hexstr (transfer->challenge, 16);
            g_autofree gchar *autn_hex = mm_utils_bin2hexstr (transfer->token, 16);

            /* 3G security context only. No GSM authentication or key files. */
            apdu = g_strdup_printf ("%02X8800812210%s10%s", cla, rand_hex, autn_hex);
        }
        break;
    case RESPONSE:
        apdu = g_strdup_printf ("%02XC00000%02X", cla, transfer->length);
        break;
    case CLOSE_CHANNEL:
        return g_strdup_printf ("+CCHC=%u", transfer->channel);
    default:
        g_assert_not_reached ();
    }
    return g_strdup_printf ("+CGLA=%u,%u,\"%s\"", transfer->channel, (guint) strlen (apdu), apdu);
}

static gboolean
exchange_result (Transfer *transfer, const gchar *line)
{
    g_autoptr(GRegex) pattern = g_regex_new (
        "\\A\\+CGLA: *([0-9]{1,3}), *(\"?)([a-fA-F0-9]{4,516})\\2\\z", 0, 0, NULL);
    g_autoptr(GMatchInfo) info = NULL;
    g_autofree gchar *hex = NULL;
    g_autofree guint8 *data = NULL;
    gsize len;
    guint count;

    if (!line || !g_regex_match (pattern, line, 0, &info) ||
        !mm_get_uint_from_match_info (info, 1, &count))
        return FALSE;
    hex = g_match_info_fetch (info, 3);
    if ((count & 1) || strlen (hex) != count)
        return FALSE;
    data = mm_utils_hexstr2bin (hex, -1, &len, NULL);
    if (!data || len < 2 || len > sizeof (transfer->answer))
        return FALSE;
    /* Only follow data already made available by this exchange. Never
     * replay AUTHENTICATE on a timeout or length correction. */
    if (len == 2 && (data[0] == 0x61 || (transfer->step == RESPONSE && data[0] == 0x6c))) {
        if (++transfer->retries > 2)
            return FALSE;
        transfer->step = RESPONSE;
        transfer->length = data[1];
        return TRUE;
    }
    if (data[len - 2] != 0x90 || data[len - 1] != 0)
        return FALSE;
    if (transfer->authenticate) {
        if (len < 3 || (data[0] != 0xdb && data[0] != 0xdc))
            return FALSE;
        memcpy (transfer->answer, data, len);
        explicit_bzero (data, len);
        explicit_bzero (hex, count);
        transfer->answer_len = len;
    } else
        transfer->answer_len = 1;
    transfer->step = CLOSE_CHANNEL;
    return TRUE;
}

static gboolean
card_allowed (Card *card)
{
    g_autoptr(MMBaseSim) sim = NULL;
    MMModemState state;

    if (!mm_base_modem_get_valid (card->modem) || card->uncertain ||
        !mm_mtk_soc_slots_exclusive (card->modem, TRUE))
        return FALSE;
    g_object_get (card->modem, MM_IFACE_MODEM_STATE, &state, MM_IFACE_MODEM_SIM, &sim, NULL);
    if (!sim || g_strcmp0 (mm_base_sim_get_path (sim), card->sim))
        return FALSE;
    if (card->transfer.authenticate)
        return state == MM_MODEM_STATE_CONNECTED && card->ops->active (card->modem);
    return state == MM_MODEM_STATE_REGISTERED || state == MM_MODEM_STATE_CONNECTED;
}

static void
finish_request (Card *card, gboolean success)
{
    Transfer *transfer = &card->transfer;
    GDBusMethodInvocation *invocation = g_steal_pointer (&card->invocation);

    if (!success || !transfer->answer_len || !card_allowed (card))
        g_dbus_method_invocation_return_error_literal (invocation, G_DBUS_ERROR, G_DBUS_ERROR_FAILED,
                                                       "USIM operation unavailable");
    else if (transfer->authenticate)
        g_dbus_method_invocation_return_value (
            invocation, g_variant_new ("(@ay)", g_variant_new_fixed_array (
                G_VARIANT_TYPE_BYTE, transfer->answer, transfer->answer_len, 1)));
    else
        g_dbus_method_invocation_return_value (invocation, NULL);
    g_clear_pointer (&card->sim, g_free);
    g_free (transfer->aid);
    explicit_bzero (transfer, sizeof (*transfer));
    g_object_unref (card->modem);
}

static void send_command (Card *card);

static void
command_ready (MMBaseModem *modem, GAsyncResult *res, Card *card)
{
    Transfer *transfer = &card->transfer;
    g_autoptr(GError) error = NULL;
    const gchar *line = mm_base_modem_at_command_finish (modem, res, &error);
    gboolean ok = FALSE;

    switch (transfer->step) {
    case DIRECTORY:
        ok = !error && directory_result (transfer, line);
        break;
    case OPEN_CHANNEL:
        ok = !error && channel_result (transfer, line);
        if (!ok) {
            /* The modem may have opened a channel whose number was lost. */
            card->uncertain = TRUE;
            mm_obj_warn (modem, "USIM channel open unconfirmed, suspending IMS card access");
        }
        break;
    case EXCHANGE:
    case RESPONSE:
        ok = !error && exchange_result (transfer, line);
        break;
    case CLOSE_CHANNEL:
        if (error) {
            card->uncertain = TRUE;
            mm_obj_warn (modem, "USIM channel close unconfirmed, suspending IMS card access");
        }
        finish_request (card, !error);
        return;
    default:
        g_assert_not_reached ();
    }
    if (!ok || !card_allowed (card)) {
        if (!transfer->channel) {
            finish_request (card, FALSE);
            return;
        }
        transfer->answer_len = 0;
        transfer->step = CLOSE_CHANNEL;
    }
    send_command (card);
}

static void
send_command (Card *card)
{
    g_autofree gchar *command = card_command (&card->transfer);

    mm_base_modem_at_command (card->modem, command, 5, FALSE, (GAsyncReadyCallback) command_ready, card);
}

/* GDBus runs this signal in a worker. Verify the unique sender on the
 * invocation's bus even when the daemon uses a permissive bus policy.
 * Do not consult mutable modem state outside the main context. */
static gboolean
authorize (GDBusInterfaceSkeleton *skeleton, GDBusMethodInvocation *invocation, gpointer unused)
{
    const gchar *sender = g_dbus_method_invocation_get_sender (invocation);
    g_autoptr(GVariant) result = NULL;
    guint32 uid;

    if (sender && g_dbus_is_unique_name (sender))
        result = g_dbus_connection_call_sync (
            g_dbus_method_invocation_get_connection (invocation),
            "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "GetConnectionUnixUser",
            g_variant_new ("(s)", sender), G_VARIANT_TYPE ("(u)"),
            G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, NULL);
    if (result) {
        g_variant_get (result, "(u)", &uid);
        if (!uid)
            return TRUE;
    }
    g_dbus_method_invocation_return_error_literal (invocation, G_DBUS_ERROR,
                                                   G_DBUS_ERROR_ACCESS_DENIED, "Root required");
    return FALSE;
}

static gboolean
start_request (MMBaseModem *modem, GDBusMethodInvocation *invocation, const gchar *sim,
               GVariant *challenge, GVariant *token)
{
    Card *card = g_object_get_data (G_OBJECT (modem), CARD_TAG);
    Transfer *transfer = &card->transfer;

    if (card->invocation) {
        g_dbus_method_invocation_return_error_literal (invocation, G_DBUS_ERROR,
                                                       G_DBUS_ERROR_FAILED, "USIM busy");
        return TRUE;
    }
    if (challenge) {
        if (g_variant_n_children (challenge) != 16 || g_variant_n_children (token) != 16) {
            g_dbus_method_invocation_return_error_literal (invocation, G_DBUS_ERROR,
                                                           G_DBUS_ERROR_INVALID_ARGS, "Invalid AKA input size");
            return TRUE;
        }
        transfer->authenticate = TRUE;
        memcpy (transfer->challenge, g_variant_get_data (challenge), 16);
        memcpy (transfer->token, g_variant_get_data (token), 16);
    }
    card->sim = g_strdup (sim);
    card->invocation = invocation;
    g_object_ref (modem);
    if (!card_allowed (card))
        finish_request (card, FALSE);
    else {
        transfer->record = 1;
        transfer->step = DIRECTORY;
        send_command (card);
    }
    return TRUE;
}

static gboolean
probe_sim (MmGdbusMtkIms *iface, GDBusMethodInvocation *invocation,
           const gchar *sim, MMBaseModem *modem)
{
    return start_request (modem, invocation, sim, NULL, NULL);
}

static gboolean
authenticate (MmGdbusMtkIms *iface, GDBusMethodInvocation *invocation, const gchar *sim,
              GVariant *challenge, GVariant *token, MMBaseModem *modem)
{
    return start_request (modem, invocation, sim, challenge, token);
}

static gboolean
get_bearer (MmGdbusMtkIms *iface, GDBusMethodInvocation *invocation, MMBaseModem *modem)
{
    Card *card = g_object_get_data (G_OBJECT (modem), CARD_TAG);
    g_autoptr(GVariant) value = mm_base_modem_get_valid (modem) ? card->ops->bearer (modem) : NULL;

    if (!value)
        g_dbus_method_invocation_return_error_literal (invocation, G_DBUS_ERROR,
                                                       G_DBUS_ERROR_FAILED, "IMS bearer changing");
    else
        g_dbus_method_invocation_return_value (invocation, value);
    return TRUE;
}

static gboolean
get_voice (MmGdbusMtkIms *iface, GDBusMethodInvocation *invocation, MMBaseModem *modem)
{
    Card *card = g_object_get_data (G_OBJECT (modem), CARD_TAG);
    g_autofree gchar *status = card->ops->voice (modem);

    mm_gdbus_mtk_ims_complete_get_voice (iface, invocation, status);
    return TRUE;
}

void
mm_mtk_soc_card_init (MMBaseModem *modem, const MMMtkSocImsOps *ops)
{
    MMPortSerialAt *primary = mm_base_modem_peek_port_primary (modem);
    MmGdbusMtkIms *iface;
    Card *card;

    if (!primary)
        return;
    /* Redact at the port, including fragmented and late replies. */
    mm_port_serial_at_disable_trace (primary);
    if (g_object_get_data (G_OBJECT (modem), CARD_TAG))
        return;
    card = g_new0 (Card, 1);
    card->modem = modem;
    card->ops = ops;
    g_object_set_data_full (G_OBJECT (modem), CARD_TAG, card, g_free);
    iface = mm_gdbus_mtk_ims_skeleton_new ();
    g_signal_connect (iface, "g-authorize-method", G_CALLBACK (authorize), NULL);
    g_signal_connect_object (iface, "handle-probe-sim", G_CALLBACK (probe_sim), modem, 0);
    g_signal_connect_object (iface, "handle-authenticate", G_CALLBACK (authenticate), modem, 0);
    g_signal_connect_object (iface, "handle-get-bearer", G_CALLBACK (get_bearer), modem, 0);
    g_signal_connect_object (iface, "handle-get-voice", G_CALLBACK (get_voice), modem, 0);
    g_dbus_object_skeleton_add_interface (G_DBUS_OBJECT_SKELETON (modem), G_DBUS_INTERFACE_SKELETON (iface));
    g_object_unref (iface);
}
