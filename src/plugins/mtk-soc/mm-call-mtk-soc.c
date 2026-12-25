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
#include "mm-log-object.h"
#include "mm-modem-helpers.h"
#include "mm-mtk-soc-eaic.h"
#include "mm-mtk-soc-radio.h"
#include "mm-mtk-soc-slots.h"
#include "mm-mtk-soc-voice.h"

typedef struct {
    MMCallAt  parent;
    gboolean  preparing_dial;
    gboolean  dial_pending;
    gboolean  answer_requested;
    gboolean  answer_pending;
    gint64    offered;
    GTask    *pending_hangup;
} MMCallMtkSoc;

typedef MMCallAtClass MMCallMtkSocClass;

G_DEFINE_TYPE (MMCallMtkSoc, mm_call_mtk_soc, MM_TYPE_CALL_AT)

/* Never apply a group release command to an unrelated held/waiting call. */
static gboolean
single_call (MMBaseModem *modem, MMBaseCall *self)
{
    g_autoptr(MMCallList) list = NULL;

    if (!modem || g_cancellable_is_cancelled (mm_base_modem_peek_cancellable (modem)))
        return FALSE;
    g_object_get (modem, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
    return list && mm_call_list_peek_single_modem_call (list) == self;
}

/* ATA, CHLD=0 and CHUP do not include a call identifier. Another call
 * may have arrived while the AT port was busy with a prior command.
 * The operation's GTask holds the original call until completion. */
static gboolean
still_current (gpointer data)
{
    MMBaseCall *self = data;
    g_autoptr(MMBaseModem) modem = NULL;

    g_object_get (self, MM_BASE_CALL_IFACE_MODEM_VOICE, &modem, NULL);
    return mm_base_call_get_state (self) != MM_CALL_STATE_TERMINATED &&
           single_call (modem, self);
}

static gboolean
still_ringing (gpointer data)
{
    return mm_base_call_get_state (data) == MM_CALL_STATE_RINGING_IN && still_current (data);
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

static void dispatch_hangup (GTask *task, gboolean answered_call);

static void
dial_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    MMCallMtkSoc *self = g_task_get_source_object (task);
    GError *error = NULL;
    const gchar *response = mm_base_modem_at_command_finish (modem, res, &error);

    self->dial_pending = FALSE;
    if (self->pending_hangup) {
        GTask *hangup = g_steal_pointer (&self->pending_hangup);

        /* A rejected pre-write check means ATD never left the queue.
         * Otherwise the modem may already have originated the call. */
        if (g_error_matches (error, MM_CORE_ERROR, MM_CORE_ERROR_ABORTED)) {
            g_task_return_boolean (hangup, TRUE);
            g_object_unref (hangup);
        } else
            dispatch_hangup (hangup, FALSE);
    }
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

/* The common call handler has its own port on each multiplexed bank.
 * Bind both writes to the original port and recheck ownership as the
 * serial queue drains. Never redirect a pending dial to a new SIM. */
static gboolean
dial_current (gpointer data)
{
    GTask *task = data;
    MMBaseCall *self = g_task_get_source_object (task);
    g_autoptr(MMBaseModem) modem = NULL;

    if (((MMCallMtkSoc *) self)->pending_hangup ||
        g_cancellable_is_cancelled (g_task_get_cancellable (task)) ||
        mm_base_call_get_state (self) != MM_CALL_STATE_DIALING)
        return FALSE;
    g_object_get (self, MM_BASE_CALL_IFACE_MODEM_VOICE, &modem, NULL);
    return single_call (modem, self) &&
           mm_mtk_soc_slots_voice (modem) == g_task_get_task_data (task);
}

static void
dial_mode_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    MMBaseCall *self = g_task_get_source_object (task);
    g_autofree gchar *command = NULL;
    GError *error = NULL;
    const gchar *response = mm_base_modem_at_command_finish (modem, res, &error);

    ((MMCallMtkSoc *) self)->preparing_dial = FALSE;
    if (!error && (!dial_current (task) || (response && *response)))
        error = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_ABORTED,
                                     "MediaTek SoC modem voice setup interrupted");
    if (error) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    command = g_strdup_printf ("ATD%s;", mm_gdbus_call_get_number (MM_GDBUS_CALL (self)));
    ((MMCallMtkSoc *) self)->dial_pending = TRUE;
    mm_base_modem_at_command_guarded_on_port (modem, MM_IFACE_PORT_AT (g_task_get_task_data (task)),
                                              command, 12, dial_current, task,
                                              (GAsyncReadyCallback) dial_ready, task);
}

static void
start_call (MMBaseCall *self, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
    g_autoptr(MMBaseModem) modem = NULL;
    g_autofree gchar *command = NULL;
    MMIfacePortAt *port;
    GError *error = NULL;
    GTask *task = g_task_new (self, mm_mtk_soc_radio_enabled () ? cancellable : NULL, callback, data);

    g_object_get (self, MM_BASE_CALL_IFACE_MODEM_VOICE, &modem, NULL);
    if (mm_mtk_soc_radio_enabled ()) {
        MMPortSerialAt *voice = mm_mtk_soc_slots_voice (modem);

        if (!voice) {
            g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                     "No MediaTek SoC modem voice channel for this subscription");
            g_object_unref (task);
            return;
        }
        g_task_set_task_data (task, g_object_ref (voice), g_object_unref);
        ((MMCallMtkSoc *) self)->preparing_dial = TRUE;
        mm_base_modem_at_command_guarded_on_port (modem, MM_IFACE_PORT_AT (voice),
                                                  "+EVADSMOD=5,0", 3, dial_current, task,
                                                  (GAsyncReadyCallback) dial_mode_ready, task);
        return;
    }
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

typedef struct {
    GError *error;
    gint64  deadline;
    guint   checks;
    guint   index;
} AnswerContext;

static void
answer_context_free (AnswerContext *ctx)
{
    g_clear_error (&ctx->error);
    g_free (ctx);
}

static gboolean check_answer (GTask *task);

static void
finish_answer (GTask *task, GError *error)
{
    MMCallMtkSoc *self = g_task_get_source_object (task);
    gboolean confirmed = !error;

    self->answer_pending = FALSE;
    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    /* Declining a ringing call cannot release an active call. */
    if (self->pending_hangup)
        dispatch_hangup (g_steal_pointer (&self->pending_hangup), confirmed);
    g_object_unref (task);
}

static gboolean
answer_current (MMBaseModem *modem, MMBaseCall *self)
{
    MMCallState state = mm_base_call_get_state (self);

    return (state == MM_CALL_STATE_RINGING_IN || state == MM_CALL_STATE_ACTIVE) &&
           single_call (modem, self);
}

static void
answer_checked (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    MMBaseCall *self = g_task_get_source_object (task);
    AnswerContext *ctx = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    const gchar *response;
    const gchar *result;
    gboolean active = FALSE;
    guint index = 0;

    response = mm_base_modem_at_command_finish (modem, res, &error);
    if (!answer_current (modem, self))
        result = "stale";
    else if (error || !response)
        result = "failed";
    else if (*response &&
             (!mm_mtk_soc_voice_parse_incoming (response, &index, &active) ||
              (ctx->index && index != ctx->index) ||
              (mm_base_call_get_index (self) && index != mm_base_call_get_index (self))))
        result = "unmatched";
    else {
        if (*response) {
            if (active) {
                mm_base_call_set_index (self, index);
                finish_answer (task, NULL);
                return;
            }
            ctx->index = index;
        }
        /* An offered call may still be invisible just after ATA. Only
         * repeat the read, never the command that changes call state. */
        if (ctx->checks < 10 && g_get_monotonic_time () + 200 * G_TIME_SPAN_MILLISECOND < ctx->deadline) {
            g_timeout_add (200, (GSourceFunc) check_answer, task);
            return;
        }
        result = *response ? "ringing" : "empty";
    }

    /* Do not log reply text or the caller information in the list. */
    mm_obj_warn (self, "answer unconfirmed (ATA %s/%d, list %s, checks %u)",
                 ctx->error ? g_quark_to_string (ctx->error->domain) : "ok",
                 ctx->error ? ctx->error->code : 0, result, ctx->checks);
    if (ctx->error)
        finish_answer (task, g_steal_pointer (&ctx->error));
    else if (error)
        finish_answer (task, g_steal_pointer (&error));
    else
        finish_answer (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                                  "MediaTek SoC modem did not confirm an active incoming voice call"));
}

static gboolean
check_answer (GTask *task)
{
    MMBaseCall *self = g_task_get_source_object (task);
    AnswerContext *ctx = g_task_get_task_data (task);
    g_autoptr(MMBaseModem) modem = NULL;

    g_object_get (self, MM_BASE_CALL_IFACE_MODEM_VOICE, &modem, NULL);
    if (!answer_current (modem, self) || g_get_monotonic_time () >= ctx->deadline) {
        finish_answer (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_ABORTED,
                                                  "Incoming call confirmation expired"));
        return G_SOURCE_REMOVE;
    }
    ctx->checks++;
    mm_base_modem_at_command (modem, "+CLCC", 2, FALSE, (GAsyncReadyCallback) answer_checked, task);
    return G_SOURCE_REMOVE;
}

static void
answered (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    AnswerContext *ctx = g_task_get_task_data (task);

    /* Even an error or timeout can leave a network call active. */
    mm_base_modem_at_command_finish (modem, res, &ctx->error);
    if (g_error_matches (ctx->error, MM_CORE_ERROR, MM_CORE_ERROR_ABORTED)) {
        finish_answer (task, g_steal_pointer (&ctx->error));
        return;
    }
    ctx->deadline = g_get_monotonic_time () + 2 * G_TIME_SPAN_SECOND;
    check_answer (task);
}

static void
accept_call (MMBaseCall *self, GAsyncReadyCallback callback, gpointer data)
{
    MMCallMtkSoc *call = (MMCallMtkSoc *) self;
    g_autoptr(MMBaseModem) modem = NULL;
    GTask *task = g_task_new (self, NULL, callback, data);
    AnswerContext *ctx;

    g_object_get (self, MM_BASE_CALL_IFACE_MODEM_VOICE, &modem, NULL);
    if (call->answer_pending) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_IN_PROGRESS,
                                 "Already answering this call");
        g_object_unref (task);
        return;
    }
    if (call->answer_requested || !single_call (modem, self)) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "Expected a single unanswered incoming offer");
        g_object_unref (task);
        return;
    }
    ctx = g_new0 (AnswerContext, 1);
    ctx->index = mm_base_call_get_index (self);
    g_task_set_task_data (task, ctx, (GDestroyNotify) answer_context_free);
    call->answer_requested = TRUE;
    call->answer_pending = TRUE;
    mm_base_modem_at_command_guarded (modem, "ATA", 5, still_ringing, self,
                                      (GAsyncReadyCallback) answered, task);
}

typedef struct {
    MMPortSerialAt *port;
    gint64          deadline;
    gint64          offered;
    guint           index;
    guint           releases;
    gboolean        dispatched;
} DeclineContext;

static void
decline_context_free (DeclineContext *ctx)
{
    g_clear_object (&ctx->port);
    g_free (ctx);
}

/* Preserve the private offer identity without assigning a public CLCC
 * index prematurely. Empty list polls must leave an unlisted offer alone. */
static gboolean
decline_current (MMBaseModem *modem, MMBaseCall *self, DeclineContext *ctx)
{
    const MMMtkSocProgress *progress = mm_mtk_soc_eaic_progress (modem, FALSE);
    guint index = mm_base_call_get_index (self);

    return ctx->port && ctx->port == mm_base_modem_peek_port_primary (modem) &&
           mm_base_modem_peek_best_at_port (modem, NULL) == MM_IFACE_PORT_AT (ctx->port) &&
           !g_cancellable_is_cancelled (mm_base_modem_peek_cancellable (modem)) &&
           (!index || !ctx->index || index == ctx->index) &&
           ctx->offered == (progress ? progress->offered : 0);
}

static gboolean
decline_dispatch (gpointer data)
{
    GTask *task = data;
    DeclineContext *ctx = g_task_get_task_data (task);
    MMBaseCall *self = g_task_get_source_object (task);
    g_autoptr(MMBaseModem) modem = NULL;
    const MMMtkSocProgress *progress;

    g_object_get (self, MM_BASE_CALL_IFACE_MODEM_VOICE, &modem, NULL);
    if (!still_ringing (self) || !decline_current (modem, self, ctx))
        return FALSE;
    /* Sample at the serial write, including retries after EAGAIN. A
     * release received while queued cannot confirm this command. */
    progress = mm_mtk_soc_eaic_progress (modem, FALSE);
    if (progress && ctx->index && ctx->index <= G_N_ELEMENTS (progress->releases))
        ctx->releases = progress->releases[ctx->index - 1];
    ctx->dispatched = TRUE;
    return TRUE;
}

static gboolean
decline_confirmed (MMBaseModem *modem, GTask *task)
{
    MMBaseCall *self = g_task_get_source_object (task);
    DeclineContext *ctx = g_task_get_task_data (task);
    const MMMtkSocProgress *progress;

    if (!ctx->dispatched || !decline_current (modem, self, ctx))
        return FALSE;
    if (mm_base_call_get_state (self) == MM_CALL_STATE_TERMINATED) {
        g_autoptr(MMCallList) list = NULL;

        /* A generic network end has reason UNKNOWN. The local ringing
         * timer sets TERMINATED and cannot confirm the request. */
        g_object_get (modem, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
        return list && !mm_call_list_has_ongoing_calls (list, FALSE) &&
               mm_gdbus_call_get_state_reason (MM_GDBUS_CALL (self)) == MM_CALL_STATE_REASON_UNKNOWN;
    }
    progress = mm_mtk_soc_eaic_progress (modem, FALSE);
    return mm_mtk_soc_voice_released (progress, ctx->index, ctx->releases) && still_ringing (self);
}

static void
release_checked (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;
    const gchar *response = mm_base_modem_at_command_finish (modem, res, &error);

    if (error)
        g_task_return_error (task, error);
    else if (g_task_get_task_data (task) && !decline_confirmed (modem, task))
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                 "MediaTek SoC modem incoming offer changed during release");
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
check_decline (GTask *task)
{
    MMBaseCall *self = g_task_get_source_object (task);
    DeclineContext *ctx = g_task_get_task_data (task);
    g_autoptr(MMBaseModem) modem = NULL;

    g_object_get (self, MM_BASE_CALL_IFACE_MODEM_VOICE, &modem, NULL);
    if (modem && g_get_monotonic_time () <= ctx->deadline && decline_confirmed (modem, task)) {
        mm_base_modem_at_command (modem, "+CLCC", 3, FALSE,
                                  (GAsyncReadyCallback) release_checked, task);
        return G_SOURCE_REMOVE;
    }
    if (g_get_monotonic_time () < ctx->deadline &&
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
    g_autoptr(GError) error = NULL;
    DeclineContext *ctx = g_task_get_task_data (task);

    mm_base_modem_at_command_finish (modem, res, &error);
    if (g_error_matches (error, MM_CORE_ERROR, MM_CORE_ERROR_ABORTED)) {
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    ctx->deadline = g_get_monotonic_time () + 2 * G_TIME_SPAN_SECOND;
    g_timeout_add (100, (GSourceFunc) check_decline, task);
}

static void
dispatch_hangup (GTask *task, gboolean answered_call)
{
    MMBaseCall *self = g_task_get_source_object (task);
    g_autoptr(MMBaseModem) modem = NULL;
    MMCallState state = mm_base_call_get_state (self);

    g_object_get (self, MM_BASE_CALL_IFACE_MODEM_VOICE, &modem, NULL);
    if (state == MM_CALL_STATE_TERMINATED || !single_call (modem, self)) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "Expected a single ongoing call");
        g_object_unref (task);
        return;
    }
    /* CHUP returns OK but leaves an offered incoming call ringing. */
    if (!answered_call && state == MM_CALL_STATE_RINGING_IN) {
        const MMMtkSocProgress *progress = mm_mtk_soc_eaic_progress (modem, FALSE);
        DeclineContext *ctx = g_new0 (DeclineContext, 1);

        ctx->port = mm_base_modem_get_port_primary (modem);
        ctx->offered = ((MMCallMtkSoc *) self)->offered;
        ctx->index = mm_base_call_get_index (self);
        if (ctx->offered && progress && ctx->offered == progress->offered)
            ctx->index = progress->index;
        else if (!ctx->offered && progress)
            ctx->offered = progress->offered;
        g_task_set_task_data (task, ctx, (GDestroyNotify) decline_context_free);
        mm_base_modem_at_command_guarded (modem, "+CHLD=0", 3, decline_dispatch, task,
                                          (GAsyncReadyCallback) declined, task);
    } else
        mm_base_modem_at_command_guarded (modem, "+CHUP", 5, still_current, self,
                                          (GAsyncReadyCallback) released, task);
}

static void
hangup_call (MMBaseCall *self, GAsyncReadyCallback callback, gpointer data)
{
    MMCallMtkSoc *call = (MMCallMtkSoc *) self;
    GTask *task = g_task_new (self, NULL, callback, data);

    if (call->preparing_dial) {
        /* No ATD has been submitted. A group release could affect a
         * different call while the setup command is still outstanding. */
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
    } else if (!call->answer_pending && !call->dial_pending)
        dispatch_hangup (task, FALSE);
    else if (!call->pending_hangup)
        call->pending_hangup = task;
    else {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_IN_PROGRESS,
                                 "Already hanging up this call");
        g_object_unref (task);
    }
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
    base->defer_dial_polling = TRUE;
    base->allow_unidentified_dial = TRUE;
    base->start = start_call;
    base->accept = accept_call;
    base->hangup = hangup_call;
}

MMBaseCall *
mm_call_mtk_soc_new (MMIfaceModemVoice *self, MMCallDirection direction, const gchar *number,
                    guint dtmf_tone_duration)
{
    MMBaseCall *call;

    call = mm_call_at_new_for_type (mm_call_mtk_soc_get_type (), MM_BASE_MODEM (self), G_OBJECT (self),
                                    direction, number, dtmf_tone_duration,
                                    direction == MM_CALL_DIRECTION_OUTGOING, TRUE, TRUE);
    if (direction == MM_CALL_DIRECTION_INCOMING) {
        const MMMtkSocProgress *progress = mm_mtk_soc_eaic_progress (MM_BASE_MODEM (self), TRUE);

        if (progress)
            ((MMCallMtkSoc *) call)->offered = progress->offered;
    }
    return call;
}
