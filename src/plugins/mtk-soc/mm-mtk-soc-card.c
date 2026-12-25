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

/* MediaTek SoC modem USIM for a native IMS client. One packet per connection.
 * A local client cannot select a file, choose an APDU or keep a channel.
 * Neither identity files nor PINs are needed here. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <config.h>
#include <glib-unix.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "mm-mtk-soc-card.h"
#include "mm-mtk-soc-slots.h"
#include "mm-base-modem-at.h"
#include "mm-iface-modem.h"
#include "mm-modem-helpers.h"
#include "mm-log-object.h"

#define CARD_TAG "mm-mtk-soc-card"

enum {
    USIM_PROBE = 1,
    USIM_AUTH = 2,
};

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
    guint8 request[33];
    guint8 answer[259];
    gsize answer_len;
} Transfer;

typedef struct {
    MMBaseModem *modem; /* modem owns the listener */
    gchar *runtime_dir;
    struct sockaddr_un address;
    MMMtkSocImsActive ims_active;
    int listener;
    int peer;
    guint accept_id;
    guint input_id;
    guint timeout_id;
    gboolean uncertain;
    gboolean busy;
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
        if (transfer->request[0] == USIM_PROBE)
            /* Select EF_UST with no FCI. Do not read any file content. */
            apdu = g_strdup_printf ("%02XA4000C026F38", cla);
        else {
            g_autofree gchar *rand_hex = mm_utils_bin2hexstr (&transfer->request[1], 16);
            g_autofree gchar *autn_hex = mm_utils_bin2hexstr (&transfer->request[17], 16);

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
    if (!data || len < 2 || len >= sizeof (transfer->answer))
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
    if (transfer->request[0] == USIM_AUTH) {
        if (len < 3 || (data[0] != 0xdb && data[0] != 0xdc))
            return FALSE;
        memcpy (&transfer->answer[1], data, len);
        explicit_bzero (data, len);
        explicit_bzero (hex, count);
        transfer->answer_len = len + 1;
    } else
        transfer->answer_len = 1;
    transfer->step = CLOSE_CHANNEL;
    return TRUE;
}

static gboolean
card_allowed (Card *card)
{
    MMModemState state;

    if (!mm_base_modem_get_valid (card->modem) || card->uncertain ||
        !mm_mtk_soc_slots_exclusive (card->modem, TRUE))
        return FALSE;
    g_object_get (card->modem, MM_IFACE_MODEM_STATE, &state, NULL);
    if (card->transfer.request[0] == USIM_AUTH)
        return state == MM_MODEM_STATE_CONNECTED && card->ims_active (card->modem);
    return state == MM_MODEM_STATE_REGISTERED || state == MM_MODEM_STATE_CONNECTED;
}

static void
drop_peer (Card *card)
{
    if (card->timeout_id)
        g_source_remove (card->timeout_id);
    if (card->input_id)
        g_source_remove (card->input_id);
    card->input_id = card->timeout_id = 0;
    if (card->peer >= 0)
        close (card->peer);
    card->peer = -1;
}

static void
finish_request (Card *card, gboolean success)
{
    Transfer *transfer = &card->transfer;
    const guint8 unavailable = 1;

    if (card->peer >= 0) {
        if (success && transfer->answer_len && card_allowed (card))
            send (card->peer, transfer->answer, transfer->answer_len, MSG_NOSIGNAL);
        else
            send (card->peer, &unavailable, 1, MSG_NOSIGNAL);
    }
    drop_peer (card);
    g_free (transfer->aid);
    explicit_bzero (transfer, sizeof (*transfer));
    card->busy = FALSE;
    /* Acquired by receive_request(), held throughout all AT callbacks. */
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
    if (!ok || card->peer < 0 || !card_allowed (card)) {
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

static gboolean
receive_request (int fd, GIOCondition condition, gpointer user_data)
{
    Card *card = user_data;
    Transfer *transfer = &card->transfer;
    ssize_t size;

    card->input_id = 0;
    g_source_remove (card->timeout_id);
    card->timeout_id = 0;
    size = recv (fd, transfer->request, sizeof (transfer->request), MSG_TRUNC);
    if (!(condition & G_IO_IN) ||
        !((size == 1 && transfer->request[0] == USIM_PROBE) ||
          (size == 33 && transfer->request[0] == USIM_AUTH)) || !card_allowed (card)) {
        const guint8 unavailable = 1;

        send (fd, &unavailable, 1, MSG_NOSIGNAL);
        explicit_bzero (transfer, sizeof (*transfer));
        drop_peer (card);
        return G_SOURCE_REMOVE;
    }
    card->busy = TRUE;
    g_object_ref (card->modem);
    transfer->record = 1;
    transfer->step = DIRECTORY;
    send_command (card);
    return G_SOURCE_REMOVE;
}

static gboolean
peer_timeout (gpointer user_data)
{
    Card *card = user_data;

    card->timeout_id = 0;
    drop_peer (card);
    return G_SOURCE_REMOVE;
}

static gboolean
accept_peer (int fd, GIOCondition condition, gpointer user_data)
{
    Card *card = user_data;
    struct ucred peer;
    socklen_t len = sizeof (peer);
    int client;

    client = accept4 (fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (client < 0)
        return G_SOURCE_CONTINUE;
    if (card->busy || card->peer >= 0 ||
        getsockopt (client, SOL_SOCKET, SO_PEERCRED, &peer, &len) || len != sizeof (peer) || peer.uid) {
        close (client);
        return G_SOURCE_CONTINUE;
    }
    card->peer = client;
    card->timeout_id = g_timeout_add_seconds (2, peer_timeout, card);
    card->input_id = g_unix_fd_add (client, G_IO_IN | G_IO_ERR | G_IO_HUP, receive_request, card);
    return G_SOURCE_CONTINUE;
}

static void
card_stop (Card *card)
{
    drop_peer (card);
    if (card->accept_id)
        g_source_remove (card->accept_id);
    card->accept_id = 0;
    if (card->listener >= 0) {
        close (card->listener);
        unlink (card->address.sun_path);
        card->listener = -1;
    }
}

static void
card_free (Card *card)
{
    card_stop (card);
    g_free (card->runtime_dir);
    g_free (card);
}

static void
valid_changed (MMBaseModem *modem, GParamSpec *pspec, Card *card)
{
    struct stat st;
    int fd;

    if (!mm_base_modem_get_valid (modem)) {
        card_stop (card);
        return;
    }
    if (card->listener >= 0 || lstat (card->runtime_dir, &st) || !S_ISDIR (st.st_mode) ||
        st.st_uid || (st.st_mode & 0777) != 0700)
        return;
    /* The private runtime directory is removed by systemd on daemon stop.
     * Never replace another modem's socket. */
    fd = socket (AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return;
    if (bind (fd, (struct sockaddr *) &card->address, sizeof (card->address))) {
        close (fd);
        return;
    }
    card->listener = fd;
    if (chmod (card->address.sun_path, 0600) || listen (fd, 1)) {
        card_stop (card);
        return;
    }
    card->accept_id = g_unix_fd_add (fd, G_IO_IN, accept_peer, card);
}

void
mm_mtk_soc_card_init (MMBaseModem       *modem,
                      const gchar       *runtime_dir,
                      MMMtkSocImsActive  ims_active)
{
    MMPortSerialAt *primary = mm_base_modem_peek_port_primary (modem);
    Card *card;

    if (!primary)
        return;
    /* Redact at the port, including fragmented and late replies. */
    mm_port_serial_at_disable_trace (primary);
    if (g_object_get_data (G_OBJECT (modem), CARD_TAG))
        return;
    g_return_if_fail (runtime_dir && g_path_is_absolute (runtime_dir));
    g_return_if_fail (strlen (runtime_dir) + sizeof ("/card") <= sizeof (card->address.sun_path));
    g_return_if_fail (ims_active);
    card = g_new0 (Card, 1);
    card->runtime_dir = g_strdup (runtime_dir);
    card->address.sun_family = AF_UNIX;
    g_snprintf (card->address.sun_path, sizeof (card->address.sun_path), "%s/card", runtime_dir);
    card->ims_active = ims_active;
    card->modem = modem;
    card->listener = card->peer = -1;
    g_object_set_data_full (G_OBJECT (modem), CARD_TAG, card, (GDestroyNotify) card_free);
    g_signal_connect (modem, "notify::" MM_BASE_MODEM_VALID, G_CALLBACK (valid_changed), card);
    valid_changed (modem, NULL, card);
}
