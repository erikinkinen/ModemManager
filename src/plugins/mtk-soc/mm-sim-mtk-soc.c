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

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <config.h>
#include <string.h>

#include "mm-sim-mtk-soc.h"
#include "mm-mtk-soc-slots.h"
#include "mm-sim-uicc.h"
#include "mm-modem-helpers.h"

/* This AT implementation exposes card logical channels via +CCHO, +CGLA
 * and +CCHC. Never fall back to MANAGE CHANNEL over +CSIM. */
typedef struct {
    MMBaseSim parent;
    guint32   channels;
    guint32   closing;
    gboolean  uncertain;
} MMSimMtkSoc;

typedef MMBaseSimClass MMSimMtkSocClass;

G_DEFINE_TYPE (MMSimMtkSoc, mm_sim_mtk_soc, MM_TYPE_BASE_SIM)

/* A peer modem in dual-SIM mode has its own primary AT port and a
 * different active SIM. Never use a secondary or data port as fallback. */
static MMPortSerialAt *
get_card_port (GTask *task)
{
    MMBaseSim *sim = g_task_get_source_object (task);
    g_autoptr(MMBaseModem) modem = NULL;
    g_autoptr(MMBaseSim) primary = NULL;
    MMPortSerialAt *port;

    g_object_get (sim, MM_BASE_SIM_MODEM, &modem, NULL);
    if (!modem || !mm_base_modem_get_valid (modem) ||
        g_cancellable_is_cancelled (mm_base_modem_peek_cancellable (modem)) ||
        g_cancellable_is_cancelled (g_task_get_cancellable (task)) ||
        !mm_gdbus_sim_get_active (MM_GDBUS_SIM (sim)))
        return NULL;
    g_object_get (modem, MM_IFACE_MODEM_SIM, &primary, NULL);
    if (sim != primary ||
        (mm_base_sim_get_slot_number (sim) &&
         !mm_mtk_soc_slots_require_primary (MM_IFACE_MODEM (modem), NULL)))
        return NULL;
    port = mm_base_modem_peek_port_primary (modem);
    if (!port || !mm_port_serial_is_open (MM_PORT_SERIAL (port)) ||
        mm_base_modem_peek_best_at_port (modem, NULL) != MM_IFACE_PORT_AT (port))
        return NULL;
    return port;
}

static gboolean
command_allowed (gpointer user_data)
{
    GTask *task = G_TASK (user_data);
    MMSimMtkSoc *self = g_task_get_source_object (task);
    MMUiccCommand *cmd = g_task_get_task_data (task);

    if ((cmd->operation != MM_UICC_CLOSE && self->uncertain) ||
        (cmd->operation == MM_UICC_OPEN && self->closing))
        return FALSE;
    return get_card_port (task) != NULL;
}

/* The firmware may omit the tag on +CCHO and the quotes on +CGLA. */
static guint
parse_channel (const gchar *line)
{
    guint channel;

    if (!mm_get_uint_from_str (mm_strip_tag (line, "+CCHO:"), &channel) || channel > 19)
        return 0;
    return channel;
}

static GBytes *
parse_apdu (const gchar *line)
{
    g_autoptr(GRegex) regex = g_regex_new (
        "\\A\\+CGLA: *([0-9]{1,3}), *(\"?)([[:xdigit:]]{4,516})\\2\\z", 0, 0, NULL);
    g_autoptr(GMatchInfo) match = NULL;
    guint count;
    gint start, end;
    guint8 *data;
    gsize size;

    if (!g_regex_match (regex, line, 0, &match) ||
        !mm_get_uint_from_match_info (match, 1, &count) ||
        !g_match_info_fetch_pos (match, 3, &start, &end) ||
        (count & 1) || count != (guint) (end - start))
        return NULL;
    data = mm_utils_hexstr2bin (line + start, count, &size, NULL);
    return data ? g_bytes_new_take (data, size) : NULL;
}

static void
command_ready (MMPortSerialAt *port, GAsyncResult *res, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    MMSimMtkSoc *self = g_task_get_source_object (task);
    MMUiccCommand *cmd = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *line = mm_port_serial_at_command_finish (port, res, &error);
    guint channel;

    if (get_card_port (task) != port) {
        if (line)
            explicit_bzero (line, strlen (line));
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_ABORTED, "UICC slot changed");
        return;
    }
    /* After a timeout, a late +CGLA response could be mistaken for a
     * different client's response. Allow cleanup of known channels only. */
    if (error && error->domain == MM_SERIAL_ERROR)
        self->uncertain = TRUE;
    switch (cmd->operation) {
    case MM_UICC_OPEN:
        channel = line ? parse_channel (line) : 0;
        if (!channel || (self->channels & (1u << channel))) {
            /* A lost or ambiguous +CCHO reply may leave a channel open.
             * Never guess its ID, close a peer's channel or retry the open. */
            if (line)
                self->uncertain = TRUE;
            break;
        }
        self->channels |= 1u << channel;
        cmd->channel = channel;
        /* +CCHO confirms selection without returning a SELECT template. */
        cmd->response = mm_uicc_response (NULL, 0, 0x90, 0);
        break;
    case MM_UICC_SEND:
        /* Return status words untouched. Only the client knows whether
         * following up with GET RESPONSE is appropriate. */
        if (line) {
            cmd->response = parse_apdu (line);
            explicit_bzero (line, strlen (line));
        }
        break;
    case MM_UICC_CLOSE:
        if (line && !*line) {
            self->channels &= ~(1u << cmd->channel);
            self->closing &= ~(1u << cmd->channel);
            g_task_return_boolean (task, TRUE);
            return;
        }
        break;
    default:
        g_assert_not_reached ();
    }
    if (!cmd->response)
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "UICC command failed");
    else
        g_task_return_boolean (task, TRUE);
}

static void
uicc_command (MMBaseSim *sim, GTask *task)
{
    MMSimMtkSoc *self = (MMSimMtkSoc *) sim;
    MMUiccCommand *cmd = g_task_get_task_data (task);
    MMPortSerialAt *port = get_card_port (task);
    g_autofree gchar *command = NULL;
    g_autofree gchar *hex = NULL;

    if (!port) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_ABORTED, "UICC slot unavailable");
        return;
    }
    /* Include fragmented replies, echoes and late responses after timeout. */
    mm_port_serial_at_disable_trace (port);
    if ((cmd->operation != MM_UICC_CLOSE && self->uncertain) ||
        (cmd->operation == MM_UICC_OPEN && self->closing)) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE, "UICC channel state uncertain");
        return;
    }
    if (cmd->operation == MM_UICC_OPEN) {
        if (mm_sim_uicc_resolve_usim (sim, task, uicc_command))
            return;
        hex = mm_utils_bin2hexstr (g_bytes_get_data (cmd->data, NULL), g_bytes_get_size (cmd->data));
        command = g_strdup_printf ("+CCHO=\"%s\"", hex);
    } else {
        if (cmd->channel > 19 || !(self->channels & (1u << cmd->channel))) {
            g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_NOT_FOUND, "Unknown UICC channel");
            return;
        }
        if (cmd->operation == MM_UICC_CLOSE) {
            /* Allow the owner to retry a failed close. Never send another
             * APDU or risk reassigning the ID until close is confirmed. */
            self->closing |= 1u << cmd->channel;
            command = g_strdup_printf ("+CCHC=%u", cmd->channel);
        } else {
            g_autoptr(GBytes) apdu = NULL;
            gsize size = g_bytes_get_size (cmd->data);

            if (self->closing & (1u << cmd->channel)) {
                g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE, "UICC channel closing");
                return;
            }
            /* Short command and response APDUs are bounded by 261 and
             * 258 bytes respectively on this transport. */
            if (size > 261) {
                g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED, "UICC command too long");
                return;
            }
            apdu = mm_uicc_channel_apdu (cmd->data, cmd->channel);
            hex = mm_utils_bin2hexstr (g_bytes_get_data (apdu, NULL), size);
            command = g_strdup_printf ("+CGLA=%u,%u,\"%s\"", cmd->channel, (guint) size * 2, hex);
        }
    }
    mm_port_serial_at_command_full (port, command, 5, FALSE, FALSE, g_task_get_cancellable (task),
                                    command_allowed, task, (GAsyncReadyCallback) command_ready, g_object_ref (task));
    if (hex)
        explicit_bzero (hex, strlen (hex));
    explicit_bzero (command, strlen (command));
}

static void
load_usim_aid (MMBaseSim *sim, GTask *task)
{
    /* The MT6293 can return a padded 256-byte +CRSM reply for Le=0. */
    mm_sim_uicc_at_load_usim_aid_full (sim, task, TRUE);
}

static void
mm_sim_mtk_soc_init (MMSimMtkSoc *self)
{
}

static void
mm_sim_mtk_soc_class_init (MMSimMtkSocClass *klass)
{
    klass->uicc_load_usim_aid = load_usim_aid;
    klass->uicc_command = uicc_command;
}
