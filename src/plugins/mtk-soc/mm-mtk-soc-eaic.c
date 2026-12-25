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

/* MediaTek SoC modem call progress and incoming call indications. */

#include <config.h>
#include <string.h>

#include "mm-mtk-soc-eaic.h"
#include "mm-mtk-soc-radio.h"
#include "mm-mtk-soc-slots.h"
#include "mm-mtk-soc-voice.h"
#include "mm-base-modem-at.h"
#include "mm-log-object.h"

typedef struct {
    guint  sequence;
    gint64 received;
} EaicOffer;

typedef struct {
    EaicOffer history[8];
    guint     current;
} EaicSlot;

typedef struct {
    GWeakRef        modem;
    EaicSlot        slots[7];
    gboolean        enabled;
    gboolean        restore;
    MMPortSerialAt *restore_progress;
    MMMtkSocProgress progress;
    gboolean         claimed;
} EaicHandler;

typedef struct {
    MMBaseModem    *modem;
    MMPortSerialAt *port;
    MMPortSerialAt *command;
    guint           index;
    EaicOffer       offer;
} EaicReply;

#define EAIC_HANDLER_KEY "mm-mtk-soc-eaic-handler"

static void
eaic_handler_free (EaicHandler *handler)
{
    g_weak_ref_clear (&handler->modem);
    g_clear_object (&handler->restore_progress);
    g_free (handler);
}

/* Check again immediately before dispatch. A different sequence can
 * supersede a queued indication even if the same call index is reused. */
static gboolean
eaic_reply_current (gpointer user_data)
{
    EaicReply *reply = user_data;
    EaicHandler *handler;
    EaicSlot *slot;
    EaicOffer *offer;
    g_autoptr(MMBaseModem) modem = NULL;

    handler = g_object_get_data (G_OBJECT (reply->port), EAIC_HANDLER_KEY);
    if (!handler || !handler->enabled)
        return FALSE;
    modem = g_weak_ref_get (&handler->modem);
    if (!modem || modem != reply->modem ||
        g_cancellable_is_cancelled (mm_base_modem_peek_cancellable (modem)) ||
        (mm_mtk_soc_radio_enabled () && mm_mtk_soc_slots_voice (modem) != reply->command) ||
        mm_base_modem_peek_port_primary (modem) != reply->port ||
        mm_base_modem_peek_best_at_port (modem, NULL) != MM_IFACE_PORT_AT (reply->port))
        return FALSE;
    slot = &handler->slots[reply->index - 1];
    if (slot->current >= G_N_ELEMENTS (slot->history))
        return FALSE;
    offer = &slot->history[slot->current];
    return (offer->sequence == reply->offer.sequence &&
            offer->received == reply->offer.received &&
            g_get_monotonic_time () - offer->received < 1500 * G_TIME_SPAN_MILLISECOND);
}

static void
eaic_reply_ready (MMBaseModem *modem, GAsyncResult *res, EaicReply *reply)
{
    g_autoptr(GError) error = NULL;

    mm_base_modem_at_command_finish (modem, res, &error);
    if (error)
        mm_obj_dbg (modem, "incoming indication response failed");
    else
        mm_obj_dbg (modem, "incoming indication response acknowledged");
    g_object_unref (reply->port);
    g_object_unref (reply->command);
    g_object_unref (reply->modem);
    g_free (reply);
}

static void
eaic_received (MMPortSerialAt *port, GMatchInfo *info, gpointer user_data)
{
    EaicHandler *handler = user_data;
    g_autoptr(MMBaseModem) modem = NULL;
    g_autofree gchar *command = NULL;
    guint index, seq;
    gint64 now;
    EaicReply *reply;
    MMPortSerialAt *command_port;
    EaicSlot *slot;
    EaicOffer *offer;
    guint i, unused;

    if (!handler->enabled)
        return;
    modem = g_weak_ref_get (&handler->modem);
    if (!modem || mm_base_modem_peek_port_primary (modem) != port ||
        mm_base_modem_peek_best_at_port (modem, NULL) != MM_IFACE_PORT_AT (port))
        return;

    if (!mm_mtk_soc_voice_parse_eaic (info, &index, &seq))
        return;

    /* A storage read on the primary port can outlast an incoming offer.
     * The common voice channel belongs to the same subscription and
     * can acknowledge it without waiting for the storage operation. */
    command_port = mm_mtk_soc_radio_enabled () ? mm_mtk_soc_slots_voice (modem) : port;
    if (!command_port)
        return;
    now = g_get_monotonic_time ();
    /* A delayed duplicate of the previous sequence must not supersede
     * the new one. Do not evict an unexpired entry during a burst. */
    slot = &handler->slots[index - 1];
    unused = G_N_ELEMENTS (slot->history);
    for (i = 0; i < G_N_ELEMENTS (slot->history); i++) {
        offer = &slot->history[i];
        if (!offer->received || now - offer->received >= 30 * G_TIME_SPAN_SECOND)
            unused = i;
        else if (offer->sequence == seq)
            return;
    }
    slot->current = unused;
    handler->progress.offered = now;
    handler->progress.index = unused < G_N_ELEMENTS (slot->history) ? index : 0;
    handler->claimed = FALSE;
    if (unused == G_N_ELEMENTS (slot->history))
        return;
    offer = &slot->history[unused];
    offer->received = now;
    offer->sequence = seq;
    reply = g_new0 (EaicReply, 1);
    reply->port = g_object_ref (port);
    reply->command = g_object_ref (command_port);
    reply->modem = g_object_ref (modem);
    reply->index = index;
    reply->offer = *offer;

    /* Allow the network offer to proceed to ringing. Only an explicit
     * user action on the resulting call may send ATA. */
    command = g_strdup_printf ("+EAIC=0,%u,%u", reply->index, reply->offer.sequence);
    mm_base_modem_at_command_guarded_on_port (modem, MM_IFACE_PORT_AT (command_port),
                                              command, 2, eaic_reply_current, reply,
                                              (GAsyncReadyCallback) eaic_reply_ready, reply);
}

/* An unlisted CRING has no public call index. Associate the preceding
 * EAIC offer at creation only, and never reuse it on a second call. */
const MMMtkSocProgress *
mm_mtk_soc_eaic_progress (MMBaseModem *modem, gboolean claim)
{
    MMPortSerialAt *port = mm_base_modem_peek_port_primary (modem);
    EaicHandler *handler = port ? g_object_get_data (G_OBJECT (port), EAIC_HANDLER_KEY) : NULL;

    if (!handler)
        return NULL;
    if (claim) {
        if (handler->claimed || !handler->enabled || !handler->progress.index ||
            g_get_monotonic_time () - handler->progress.offered > 3 * G_TIME_SPAN_SECOND)
            return NULL;
        handler->claimed = TRUE;
    }
    return &handler->progress;
}

static void
release_received (MMPortSerialAt *port, GMatchInfo *info, gpointer user_data)
{
    EaicHandler *handler = user_data;

    mm_mtk_soc_voice_release (&handler->progress, info);
}

void
mm_mtk_soc_eaic_setup_port (MMBaseModem *modem)
{
    MMPortSerialAt *port;
    EaicHandler *handler;
    g_autoptr(GRegex) regex = NULL;

    port = mm_base_modem_peek_port_primary (modem);
    if (!port)
        return;

    regex = mm_mtk_soc_voice_eaic_regex ();
    handler = g_new0 (EaicHandler, 1);
    g_weak_ref_init (&handler->modem, modem);
    g_object_set_data_full (G_OBJECT (port), EAIC_HANDLER_KEY, handler,
                            (GDestroyNotify) eaic_handler_free);
    mm_port_serial_at_add_unsolicited_msg_handler (port, regex,
                                                   eaic_received,
                                                   handler, NULL);

    /* Drain progress indications on this subscription's notification
     * channel. CLCC remains authoritative for call state. Leave the
     * single-value +ECPI? response alone. */
    g_clear_pointer (&regex, g_regex_unref);
    regex = g_regex_new ("\\r\\n\\+ECPI: *[0-9]+ *,[^\\r\\n]*\\r\\n",
                         G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    mm_port_serial_at_add_unsolicited_msg_handler (port, regex, NULL, NULL, NULL);

    /* The serial layer prepends new handlers. Observe final release
     * before draining the remaining progress indications above. */
    g_clear_pointer (&regex, g_regex_unref);
    regex = mm_mtk_soc_voice_release_regex ();
    mm_port_serial_at_add_unsolicited_msg_handler (port, regex, release_received, handler, NULL);
}

/* Mode 3 may report CRING on a fresh radio session while CLCC remains
 * empty and ATA fails. In mode 2 the modem requests permission to present
 * the call first. Keep other firmware defaults and the generic voice
 * handlers intact. Only restore a mode we changed on this port. */
static MMIfaceModemVoiceInterface *parent_voice;

typedef struct {
    MMPortSerialAt *primary;
    MMPortSerialAt *voice;
} EventsContext;

static void
events_context_free (EventsContext *ctx)
{
    g_clear_object (&ctx->primary);
    g_clear_object (&ctx->voice);
    g_free (ctx);
}

static GTask *
events_task_new (MMIfaceModemVoice *self, GAsyncReadyCallback callback, gpointer data)
{
    GTask *task = g_task_new (self, NULL, callback, data);
    EventsContext *ctx = g_new0 (EventsContext, 1);

    ctx->primary = mm_base_modem_get_port_primary (MM_BASE_MODEM (self));
    if (mm_mtk_soc_radio_enabled ())
        g_set_object (&ctx->voice, mm_mtk_soc_slots_voice (MM_BASE_MODEM (self)));
    g_task_set_task_data (task, ctx, (GDestroyNotify) events_context_free);
    return task;
}

static EaicHandler *
get_handler (GTask *task)
{
    MMBaseModem *modem = g_task_get_source_object (task);
    EventsContext *ctx = g_task_get_task_data (task);
    MMPortSerialAt *port = ctx->primary;
    EaicHandler *handler;
    g_autoptr(MMBaseModem) owner = NULL;

    if (!port || port != mm_base_modem_peek_port_primary (modem) ||
        mm_base_modem_peek_best_at_port (modem, NULL) != MM_IFACE_PORT_AT (port))
        return NULL;
    handler = g_object_get_data (G_OBJECT (port), EAIC_HANDLER_KEY);
    if (!handler)
        return NULL;
    owner = g_weak_ref_get (&handler->modem);
    return (owner == modem) ? handler : NULL;
}

static void
enable_done (GTask *task)
{
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
parent_disabled (MMIfaceModemVoice *self, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;

    if (!parent_voice->disable_unsolicited_events_finish (self, res, &error))
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
disable_parent (GTask *task)
{
    parent_voice->disable_unsolicited_events (g_task_get_source_object (task),
                                               (GAsyncReadyCallback) parent_disabled, task);
}

static void
mode_restored (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    EaicHandler *handler = get_handler (task);
    g_autoptr(GError) error = NULL;

    mm_base_modem_at_command_finish (modem, res, &error);
    if (error)
        mm_obj_warn (modem, "couldn't restore incoming call indication mode");
    else if (handler) {
        handler->enabled = FALSE;
        handler->restore = FALSE;
        memset (handler->slots, 0, sizeof (handler->slots));
        memset (&handler->progress, 0, sizeof (handler->progress));
    }

    if (g_async_result_is_tagged (G_ASYNC_RESULT (task), enable_done))
        enable_done (task);
    else
        disable_parent (task);
}

static void
mode_selected (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    g_autoptr(GError) error = NULL;

    mm_base_modem_at_command_finish (modem, res, &error);
    if (error && get_handler (task)) {
        /* A timeout may leave the change in effect. Keep handling
         * indications until the previous mode is confirmed. */
        mm_obj_dbg (modem, "couldn't select incoming call indication mode");
        mm_base_modem_at_command (modem, "+EAIC=3", 3, FALSE,
                                  (GAsyncReadyCallback) mode_restored, task);
        return;
    }
    enable_done (task);
}

static void
mode_read (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    EaicHandler *handler = get_handler (task);
    const gchar *response;
    const gchar *mode;

    response = mm_base_modem_at_command_finish (modem, res, NULL);
    if (handler && response && g_str_has_prefix (response, "+EAIC:")) {
        mode = response + strlen ("+EAIC:");
        mode += strspn (mode, " \t");
        if (g_str_equal (mode, "3")) {
            /* The indication can arrive before the command completes. */
            handler->enabled = TRUE;
            handler->restore = TRUE;
            mm_base_modem_at_command (modem, "+EAIC=2", 3, FALSE,
                                      (GAsyncReadyCallback) mode_selected, task);
            return;
        }
        if (g_str_equal (mode, "2"))
            handler->enabled = TRUE;
        else if (g_str_equal (mode, "0") || g_str_equal (mode, "1")) {
            handler->enabled = FALSE;
            handler->restore = FALSE;
        }
    }
    enable_done (task);
}

static void
configure_incoming (GTask *task)
{
    MMBaseModem *modem = g_task_get_source_object (task);
    EaicHandler *handler = get_handler (task);

    if (g_async_result_is_tagged (G_ASYNC_RESULT (task), enable_done)) {
        if (handler)
            mm_base_modem_at_command (modem, "+EAIC?", 3, FALSE,
                                      (GAsyncReadyCallback) mode_read, task);
        else
            enable_done (task);
    } else if (handler && handler->restore)
        mm_base_modem_at_command (modem, "+EAIC=3", 3, FALSE,
                                  (GAsyncReadyCallback) mode_restored, task);
    else
        disable_parent (task);
}

/* With progress reporting off, the MediaTek SoC modem can reject a second ATD with
 * CME 100 even after CHUP succeeded and CLCC was empty. Enable the full
 * progress mask on the common voice port of each subscription. */
static gboolean
progress_current (gpointer data)
{
    GTask *task = data;
    MMBaseModem *modem = g_task_get_source_object (task);
    EventsContext *ctx = g_task_get_task_data (task);

    return ctx->voice && get_handler (task) &&
           !g_cancellable_is_cancelled (mm_base_modem_peek_cancellable (modem)) &&
           ctx->voice == mm_mtk_soc_slots_voice (modem);
}

static void
progress_command (GTask *task, const gchar *command, GAsyncReadyCallback callback)
{
    EventsContext *ctx = g_task_get_task_data (task);

    mm_base_modem_at_command_guarded_on_port (g_task_get_source_object (task),
                                              MM_IFACE_PORT_AT (ctx->voice),
                                              command, 3, progress_current, task,
                                              callback, task);
}

static void
progress_checked (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    const gchar *response;
    gboolean enable = g_async_result_is_tagged (G_ASYNC_RESULT (task), enable_done);
    guint mask;

    response = mm_base_modem_at_command_finish (modem, res, NULL);
    if (progress_current (task)) {
        if (!mm_mtk_soc_voice_parse_progress_mask (response, &mask) ||
            mask != (enable ? G_MAXUINT32 : 0))
            mm_obj_warn (modem, "couldn't verify call progress reporting mode");
        else if (!enable)
            g_clear_object (&get_handler (task)->restore_progress);
    }
    configure_incoming (task);
}

static void
progress_changed (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    /* A timed-out write may still have taken effect. */
    mm_base_modem_at_command_finish (modem, res, NULL);
    if (progress_current (task))
        progress_command (task, "+ECPI?", (GAsyncReadyCallback) progress_checked);
    else
        configure_incoming (task);
}

static void
progress_read (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    EventsContext *ctx = g_task_get_task_data (task);
    const gchar *response;
    guint mask;

    response = mm_base_modem_at_command_finish (modem, res, NULL);
    if (progress_current (task) &&
        mm_mtk_soc_voice_parse_progress_mask (response, &mask) && !mask) {
        g_set_object (&get_handler (task)->restore_progress, ctx->voice);
        progress_command (task, "+ECPI=4294967295", (GAsyncReadyCallback) progress_changed);
        return;
    }
    configure_incoming (task);
}

static void
configure_progress (GTask *task)
{
    EventsContext *ctx = g_task_get_task_data (task);

    if (progress_current (task)) {
        if (g_async_result_is_tagged (G_ASYNC_RESULT (task), enable_done)) {
            progress_command (task, "+ECPI?", (GAsyncReadyCallback) progress_read);
            return;
        }
        /* Never reset a pre-existing mask or a replacement port. */
        if (get_handler (task)->restore_progress == ctx->voice) {
            progress_command (task, "+ECPI=0", (GAsyncReadyCallback) progress_changed);
            return;
        }
    }
    configure_incoming (task);
}

static void
parent_enabled (MMIfaceModemVoice *self, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;

    if (!parent_voice->enable_unsolicited_events_finish (self, res, &error)) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    configure_progress (task);
}

static void
enable_events (MMIfaceModemVoice *self, GAsyncReadyCallback callback, gpointer data)
{
    GTask *task = events_task_new (self, callback, data);

    g_task_set_source_tag (task, enable_done);
    parent_voice->enable_unsolicited_events (self, (GAsyncReadyCallback) parent_enabled, task);
}

static void
disable_events (MMIfaceModemVoice *self, GAsyncReadyCallback callback, gpointer data)
{
    configure_progress (events_task_new (self, callback, data));
}

static gboolean
events_finish (MMIfaceModemVoice *self, GAsyncResult *res, GError **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

void
mm_mtk_soc_eaic_voice_init (MMIfaceModemVoiceInterface *iface)
{
    parent_voice = g_type_interface_peek_parent (iface);
    iface->enable_unsolicited_events = enable_events;
    iface->enable_unsolicited_events_finish = events_finish;
    iface->disable_unsolicited_events = disable_events;
    iface->disable_unsolicited_events_finish = events_finish;
}
