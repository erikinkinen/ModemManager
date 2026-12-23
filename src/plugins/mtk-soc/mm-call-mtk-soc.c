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

/* Native MediaTek SoC modem circuit-switched call control. */

#include <config.h>
#include <string.h>

#include "mm-base-modem-at.h"
#include "mm-call-at.h"
#include "mm-call-list.h"
#include "mm-call-mtk-soc.h"
#include "mm-modem-helpers.h"

typedef MMCallAt MMCallMtkSoc;
typedef MMCallAtClass MMCallMtkSocClass;

G_DEFINE_TYPE (MMCallMtkSoc, mm_call_mtk_soc, MM_TYPE_CALL_AT)

typedef struct {
    MMBaseCall *target;
    gboolean    other;
} SingleCallCheck;

static void
count_other (MMBaseCall *call, gpointer data)
{
    SingleCallCheck *check = data;

    if (call != check->target && mm_base_call_get_state (call) != MM_CALL_STATE_TERMINATED)
        check->other = TRUE;
}

/* Never apply a group release command to an unrelated held/waiting call. */
static gboolean
single_call (MMBaseModem *modem, MMBaseCall *self)
{
    g_autoptr(MMCallList) list = NULL;
    SingleCallCheck check = { .target = self };

    g_object_get (modem, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
    if (!list)
        return FALSE;
    mm_call_list_foreach_modem (list, count_other, &check);
    return !check.other;
}

/* Only one outgoing voice call can be attributed to this dial attempt.
 * The modem may already have progressed to alerting or connected while
 * the command response was missing. Never retry ATD on a timeout. */
static gboolean
recover_outgoing (MMBaseCall *self, const gchar *response)
{
    GList *calls = NULL;
    MMCallInfo *info;
    gboolean found = FALSE;

    if (!response || !*response || strpbrk (response, "\r\n") ||
        !mm_3gpp_parse_clcc_response (response, self, &calls, NULL))
        return FALSE;
    if (!calls || calls->next)
        goto out;
    info = calls->data;
    if (!info->index || info->direction != MM_CALL_DIRECTION_OUTGOING ||
        (info->state != MM_CALL_STATE_DIALING && info->state != MM_CALL_STATE_RINGING_OUT &&
         info->state != MM_CALL_STATE_ACTIVE))
        goto out;
    if (mm_base_call_get_index (self) && mm_base_call_get_index (self) != info->index)
        goto out;
    if (info->number && info->number[0] &&
        g_strcmp0 (mm_base_call_get_number (self), info->number))
        goto out;
    if (mm_base_call_get_state (self) != MM_CALL_STATE_DIALING)
        goto out;
    mm_base_call_set_index (self, info->index);
    if (info->state != MM_CALL_STATE_DIALING)
        mm_base_call_change_state (self, info->state, MM_CALL_STATE_REASON_UNKNOWN);
    found = TRUE;
out:
    mm_3gpp_call_info_list_free (calls);
    return found;
}

static void
dial_checked (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    MMBaseCall *self = g_task_get_source_object (task);
    const gchar *response = mm_base_modem_at_command_finish (modem, res, NULL);
    MMCallState state = mm_base_call_get_state (self);

    if (state == MM_CALL_STATE_ACTIVE || state == MM_CALL_STATE_RINGING_OUT ||
        (single_call (modem, self) && recover_outgoing (self, response)))
        g_task_return_boolean (task, TRUE);
    else
        g_task_return_new_error (task, MM_SERIAL_ERROR, MM_SERIAL_ERROR_RESPONSE_TIMEOUT,
                                 "MediaTek SoC modem did not confirm the outgoing call");
    g_object_unref (task);
}

static void
dial_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;
    const gchar *response = mm_base_modem_at_command_finish (modem, res, &error);

    if (g_error_matches (error, MM_SERIAL_ERROR, MM_SERIAL_ERROR_RESPONSE_TIMEOUT)) {
        g_clear_error (&error);
        mm_base_modem_at_command (modem, "+CLCC", 4, FALSE,
                                  (GAsyncReadyCallback) dial_checked, task);
        return;
    }
    if (error)
        g_task_return_error (task, error);
    else if (response && *response)
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                 "Unexpected MediaTek SoC modem dial response");
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
start_call (MMBaseCall *self, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
    g_autoptr(MMBaseModem) modem = NULL;
    g_autofree gchar *command = NULL;
    MMIfacePortAt *port;
    GError *error = NULL;
    GTask *task = g_task_new (self, NULL, callback, data);

    g_object_get (self, MM_BASE_CALL_IFACE_MODEM_VOICE, &modem, NULL);
    port = mm_base_modem_peek_best_at_port (modem, &error);
    if (!port) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    /* ATD normally completes before alerting. A 90-second wait on the
     * only AT port blocks both call polling and the user's hang-up. */
    command = g_strdup_printf ("ATD%s;", mm_gdbus_call_get_number (MM_GDBUS_CALL (self)));
    mm_base_modem_at_command_full (modem, port, command, 12, FALSE, FALSE, cancellable,
                                   (GAsyncReadyCallback) dial_ready, task);
}

static guint
active_incoming_index (const gchar *response)
{
    g_autoptr(GRegex) pattern = NULL;
    g_autoptr(GMatchInfo) info = NULL;
    guint index;

    /* Only the first five fields are required. The optional CLI trailer
     * varies, and is not needed to confirm an answered voice call. */
    pattern = g_regex_new ("^\\+CLCC:\\s*([1-7]),\\s*1,\\s*0,\\s*0,\\s*0(?:,|$)",
                           G_REGEX_MULTILINE, 0, NULL);
    if (!response || !g_regex_match (pattern, response, 0, &info) ||
        !mm_get_uint_from_match_info (info, 1, &index))
        return 0;
    return index;
}

static void
answer_checked (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    MMBaseCall *self = g_task_get_source_object (task);
    GError *error = NULL;
    const gchar *response;
    guint index;

    response = mm_base_modem_at_command_finish (modem, res, &error);
    index = active_incoming_index (response);
    if (error)
        g_task_return_error (task, error);
    else if (!index || mm_base_call_get_state (self) == MM_CALL_STATE_TERMINATED)
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                 "MediaTek SoC modem did not confirm an active incoming voice call");
    else {
        mm_base_call_set_index (self, index);
        g_task_return_boolean (task, TRUE);
    }
    g_object_unref (task);
}

static void
answered (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    /* An intermediate response to ATA is not an indication of failure.
     * Even a timeout can leave a network call active. Check CLCC before
     * reporting the result and never issue a second ATA. */
    mm_base_modem_at_command_finish (modem, res, NULL);
    mm_base_modem_at_command (modem, "+CLCC", 5, FALSE,
                              (GAsyncReadyCallback) answer_checked, task);
}

static void
accept_call (MMBaseCall *self, GAsyncReadyCallback callback, gpointer data)
{
    g_autoptr(MMBaseModem) modem = NULL;
    GTask *task = g_task_new (self, NULL, callback, data);

    g_object_get (self, MM_BASE_CALL_IFACE_MODEM_VOICE, &modem, NULL);
    if (!single_call (modem, self)) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "Use explicit call waiting controls for multiple calls");
        g_object_unref (task);
        return;
    }
    mm_base_modem_at_command (modem, "ATA", 5, FALSE, (GAsyncReadyCallback) answered, task);
}

static void
release_checked (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;
    const gchar *response = mm_base_modem_at_command_finish (modem, res, &error);

    if (error)
        g_task_return_error (task, error);
    else if (!response || response[0])
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                 "MediaTek SoC modem call list not empty after hang-up");
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
released (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;

    mm_base_modem_at_command_finish (modem, res, &error);
    if (error) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    mm_base_modem_at_command (modem, "+CLCC", 5, FALSE,
                              (GAsyncReadyCallback) release_checked, task);
}

/* CHLD=0 can complete with a command error even when the network releases
 * the call. A pending call is invisible to CLCC, so require a separate
 * termination indication. A local ring timeout is not such an indication. */
static gboolean
network_released (MMBaseCall *self)
{
    return (mm_base_call_get_state (self) == MM_CALL_STATE_TERMINATED &&
            mm_gdbus_call_get_state_reason (MM_GDBUS_CALL (self)) == MM_CALL_STATE_REASON_UNKNOWN);
}

static gboolean
check_decline (GTask *task)
{
    MMBaseCall *self = g_task_get_source_object (task);
    gint64 *deadline = g_task_get_task_data (task);

    if (network_released (self)) {
        g_autoptr(MMBaseModem) modem = NULL;

        g_object_get (self, MM_BASE_CALL_IFACE_MODEM_VOICE, &modem, NULL);
        mm_base_modem_at_command (modem, "+CLCC", 3, FALSE,
                                  (GAsyncReadyCallback) release_checked, task);
        return G_SOURCE_REMOVE;
    }
    if (g_get_monotonic_time () < *deadline &&
        mm_base_call_get_state (self) == MM_CALL_STATE_RINGING_IN)
        return G_SOURCE_CONTINUE;
    g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                             "MediaTek SoC modem did not confirm release of the incoming call");
    g_object_unref (task);
    return G_SOURCE_REMOVE;
}

static void
declined (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    gint64 *deadline;

    mm_base_modem_at_command_finish (modem, res, NULL);
    deadline = g_new (gint64, 1);
    *deadline = g_get_monotonic_time () + 2 * G_TIME_SPAN_SECOND;
    g_task_set_task_data (task, deadline, g_free);
    g_timeout_add (100, (GSourceFunc) check_decline, task);
}

static void
hangup_call (MMBaseCall *self, GAsyncReadyCallback callback, gpointer data)
{
    g_autoptr(MMBaseModem) modem = NULL;
    GTask *task = g_task_new (self, NULL, callback, data);
    gboolean ringing = mm_base_call_get_state (self) == MM_CALL_STATE_RINGING_IN;

    g_object_get (self, MM_BASE_CALL_IFACE_MODEM_VOICE, &modem, NULL);
    if (!single_call (modem, self)) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "Cannot release multiple calls with one hang-up");
        g_object_unref (task);
        return;
    }
    /* CHUP returns OK but leaves an offered incoming call ringing. */
    if (ringing)
        mm_base_modem_at_command (modem, "+CHLD=0", 3, FALSE,
                                  (GAsyncReadyCallback) declined, task);
    else
        mm_base_modem_at_command (modem, "+CHUP", 5, FALSE,
                                  (GAsyncReadyCallback) released, task);
}

static void
mm_call_mtk_soc_init (MMCallMtkSoc *self)
{
}

static void
mm_call_mtk_soc_class_init (MMCallMtkSocClass *klass)
{
    MMBaseCallOps *base = &MM_BASE_CALL_CLASS (klass)->ops;

    base->unlisted_ringing = TRUE;
    base->start = start_call;
    base->accept = accept_call;
    base->hangup = hangup_call;
}

MMBaseCall *
mm_call_mtk_soc_new (MMIfaceModemVoice *self, MMCallDirection direction, const gchar *number,
                    guint dtmf_tone_duration)
{
    return mm_call_at_new_for_type (mm_call_mtk_soc_get_type (), MM_BASE_MODEM (self), G_OBJECT (self),
                                    direction, number, dtmf_tone_duration,
                                    direction == MM_CALL_DIRECTION_OUTGOING, TRUE, TRUE);
}
