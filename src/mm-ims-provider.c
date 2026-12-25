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

/*
 * Optional system-bus voice provider. The modem owns the name watch,
 * each owner gets a fresh peer, and each IP call stays with that peer.
 */

#include <config.h>
#include <string.h>
#include <unistd.h>

#include "mm-ims-provider.h"
#include "mm-bind.h"
#include "mm-call-list.h"
#include "mm-context.h"
#include "mm-log-object.h"

#define PROVIDER_NAME "org.freedesktop.ModemManager1.IMSProvider"
#define PROVIDER_PATH "/org/freedesktop/ModemManager1/IMSProvider"
#define WATCH_KEY "mm-ims-provider-watch"
#define PEER_KEY "mm-ims-provider-peer"
#define CALL_KEY "mm-ims-provider-call"

G_DECLARE_FINAL_TYPE (MMImsPeer, mm_ims_peer, MM, IMS_PEER, GObject)

struct _MMImsPeer {
    GObject            parent;
    MMIfaceModemVoice *modem; /* weak, cleared on detach */
    GDBusConnection   *connection;
    gchar             *owner;
    GCancellable      *cancellable;
    guint              subscription;
    gboolean           registered;
    gboolean           next_registered;
    gboolean           refreshing;
    gboolean           dirty;
    guint              pending_dials;
    guint              retry_id;
    GTask             *pending_hold;
};

typedef struct {
    MMCallState target;
    gboolean    acknowledged;
    gboolean    changed;
    guint       timeout_id;
} HoldRequest;

typedef struct {
    MMImsPeer  *peer;
    gchar      *uni;
    GTask      *pending_hangup;
} ImsCall;

G_DEFINE_TYPE (MMImsPeer, mm_ims_peer, G_TYPE_OBJECT)

static ImsCall *
get_call (MMBaseCall *call)
{
    return g_object_get_data (G_OBJECT (call), CALL_KEY);
}

static void refresh (MMImsPeer *peer);

/*****************************************************************************/
/* Call operations. Never route a failed or ambiguous operation to the modem. */

static void
request_ready (GDBusConnection *connection,
               GAsyncResult    *res,
               GTask           *task)
{
    g_autoptr(GVariant) result = NULL;
    MMBaseCall *call = g_task_get_source_object (task);
    ImsCall *self = get_call (call);

    result = g_dbus_connection_call_finish (connection, res, NULL);
    if (!result || !self->peer->modem)
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                 "IMS provider did not acknowledge the request");
    else if (g_task_get_task_data (task))
        g_task_return_int (task, GPOINTER_TO_UINT (g_task_get_task_data (task)));
    else
        g_task_return_boolean (task, TRUE);
    refresh (self->peer);
    g_object_unref (task);
}

static void
request (GTask       *task,
         const gchar *method,
         const gchar *tones)
{
    MMBaseCall *call = g_task_get_source_object (task);
    ImsCall *self = get_call (call);
    MMImsPeer *peer = self->peer;

    if (!peer->modem || !self->uni || mm_base_call_get_state (call) == MM_CALL_STATE_TERMINATED) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "No live IMS call for this request");
        g_object_unref (task);
        return;
    }

    if (tones)
        g_task_set_task_data (task, GUINT_TO_POINTER (strlen (tones)), NULL);
    g_dbus_connection_call (peer->connection, peer->owner, PROVIDER_PATH, PROVIDER_NAME, method,
                            tones ? g_variant_new ("(ss)", self->uni, tones) : g_variant_new ("(s)", self->uni),
                            G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_NO_AUTO_START, 5000,
                            peer->cancellable, (GAsyncReadyCallback) request_ready, task);
}

static void
dial_ready (GDBusConnection *connection,
            GAsyncResult    *res,
            GTask           *task)
{
    MMBaseCall *call = g_task_get_source_object (task);
    ImsCall *self = get_call (call);
    MMImsPeer *peer = self->peer;
    g_autoptr(GVariant) result = NULL;
    const gchar *uni = NULL;

    result = g_dbus_connection_call_finish (connection, res, NULL);
    if (result)
        g_variant_get (result, "(&s)", &uni);
    if (!peer->modem || !uni || !*uni ||
        mm_base_call_get_state (call) == MM_CALL_STATE_TERMINATED)
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                 "IMS provider did not confirm the outgoing call");
    else {
        self->uni = g_strdup (uni);
        g_task_return_boolean (task, TRUE);
    }

    if (self->pending_hangup)
        request (g_steal_pointer (&self->pending_hangup), "HangUp", NULL);

    /* Changed can arrive before Dial's reply. Match by ID, never by number.
     * Also recover a call which succeeded despite a lost method reply. */
    peer->pending_dials--;
    refresh (peer);
    g_object_unref (task);
}

static void
start (MMBaseCall          *call,
       GCancellable        *cancellable,
       GAsyncReadyCallback  callback,
       gpointer             user_data)
{
    MMImsPeer *peer = get_call (call)->peer;
    GTask *task = g_task_new (call, cancellable, callback, user_data);

    if (!peer->modem || !peer->registered) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "IMS registration lost before call start");
        g_object_unref (task);
        return;
    }

    peer->pending_dials++;
    peer->dirty = TRUE;
    g_dbus_connection_call (peer->connection, peer->owner, PROVIDER_PATH, PROVIDER_NAME, "Dial",
                            g_variant_new ("(s)", mm_base_call_get_number (call)),
                            G_VARIANT_TYPE ("(s)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 10000,
                            peer->cancellable, (GAsyncReadyCallback) dial_ready, task);
}

static void
accept_call (MMBaseCall          *call,
             GAsyncReadyCallback  callback,
             gpointer             user_data)
{
    request (g_task_new (call, NULL, callback, user_data), "Accept", NULL);
}

static void
hangup (MMBaseCall          *call,
        GAsyncReadyCallback  callback,
        gpointer             user_data)
{
    ImsCall *self = get_call (call);
    GTask *task = g_task_new (call, NULL, callback, user_data);

    /* Hangup during Dial must wait for the provider's call ID. */
    if (!self->uni && !self->pending_hangup && self->peer->pending_dials &&
        mm_base_call_get_state (call) == MM_CALL_STATE_DIALING)
        self->pending_hangup = task;
    else
        request (task, "HangUp", NULL);
}

static void
send_dtmf (MMBaseCall          *call,
           const gchar         *tones,
           GAsyncReadyCallback  callback,
           gpointer             user_data)
{
    request (g_task_new (call, NULL, callback, user_data), "SendDtmf", tones);
}

static gssize
send_dtmf_finish (MMBaseCall    *call,
                  GAsyncResult  *res,
                  GError       **error)
{
    return g_task_propagate_int (G_TASK (res), error);
}

static gboolean
request_finish (MMBaseCall    *call,
                GAsyncResult  *res,
                GError       **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
finish_hold (MMImsPeer *peer,
             GError    *error)
{
    g_autoptr(GTask) task = g_steal_pointer (&peer->pending_hold);
    HoldRequest *hold = g_task_get_task_data (task);

    g_clear_handle_id (&hold->timeout_id, g_source_remove);
    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
}

static gboolean
hold_timeout (MMImsPeer *peer)
{
    HoldRequest *hold = g_task_get_task_data (peer->pending_hold);

    hold->timeout_id = 0;
    finish_hold (peer, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_TIMEOUT,
                                            "IMS provider did not confirm the requested call state"));
    return G_SOURCE_REMOVE;
}

static void
set_held_ready (GDBusConnection *connection,
                GAsyncResult    *res,
                GTask           *user_data)
{
    g_autoptr(GTask) task = user_data;
    g_autoptr(GVariant) result = NULL;
    MMImsPeer *peer = get_call (g_task_get_source_object (task))->peer;
    HoldRequest *hold = g_task_get_task_data (task);

    result = g_dbus_connection_call_finish (connection, res, NULL);
    if (task != peer->pending_hold)
        return;
    if (!result || !peer->modem) {
        finish_hold (peer, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                                "IMS provider rejected the hold request"));
        return;
    }

    /* A Changed signal can precede the reply. Invalidate any read started
     * before SetHeld acknowledged clearing the previous failure reason. */
    hold->acknowledged = TRUE;
    if (hold->changed)
        refresh (peer);
}

void
mm_ims_provider_set_held (MMIfaceModemVoice   *modem,
                          MMBaseCall          *call,
                          gboolean             held,
                          GAsyncReadyCallback  callback,
                          gpointer             user_data)
{
    MMImsPeer *peer = g_object_get_data (G_OBJECT (modem), PEER_KEY);
    ImsCall *self = get_call (call);
    HoldRequest *hold;

    if (!peer || peer->modem != modem || !self || self->peer != peer || !self->uni ||
        mm_base_call_get_state (call) != (held ? MM_CALL_STATE_ACTIVE : MM_CALL_STATE_HELD)) {
        g_task_report_new_error (call, callback, user_data, mm_ims_provider_set_held,
                                 MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE, "No matching live IMS call");
        return;
    }
    if (peer->pending_hold || peer->pending_dials) {
        g_task_report_new_error (call, callback, user_data, mm_ims_provider_set_held,
                                 MM_CORE_ERROR, MM_CORE_ERROR_IN_PROGRESS, "IMS call operation in progress");
        return;
    }

    peer->pending_hold = g_task_new (call, NULL, callback, user_data);
    hold = g_new0 (HoldRequest, 1);
    hold->target = held ? MM_CALL_STATE_HELD : MM_CALL_STATE_ACTIVE;
    /* Allow a 32 second SIP transaction and both snapshot reads. */
    hold->timeout_id = g_timeout_add_seconds (38, (GSourceFunc) hold_timeout, peer);
    g_task_set_task_data (peer->pending_hold, hold, g_free);
    g_dbus_connection_call (peer->connection, peer->owner, PROVIDER_PATH, PROVIDER_NAME, "SetHeld",
                            g_variant_new ("(sb)", self->uni, held), G_VARIANT_TYPE_UNIT,
                            G_DBUS_CALL_FLAGS_NO_AUTO_START, 5000, peer->cancellable,
                            (GAsyncReadyCallback) set_held_ready, g_object_ref (peer->pending_hold));
}

gboolean
mm_ims_provider_set_held_finish (MMBaseCall    *call,
                                GAsyncResult  *res,
                                GError       **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static const MMBaseCallOps ims_ops = {
    .start = start,
    .start_finish = request_finish,
    .accept = accept_call,
    .accept_finish = request_finish,
    .hangup = hangup,
    .hangup_finish = request_finish,
    .send_dtmf = send_dtmf,
    .send_dtmf_finish = send_dtmf_finish,
};

static void
free_call (ImsCall *self)
{
    g_object_unref (self->peer);
    g_free (self->uni);
    g_free (self);
}

static void
attach_call (MMImsPeer   *peer,
             MMBaseCall  *call,
             const gchar *uni)
{
    ImsCall *self = g_new0 (ImsCall, 1);

    self->peer = g_object_ref (peer);
    self->uni = g_strdup (uni);
    g_object_set_data_full (G_OBJECT (call), CALL_KEY, self, (GDestroyNotify) free_call);
    mm_base_call_set_ip_ops (call, &ims_ops);
}

static gboolean
eligible (MMIfaceModemVoice *modem,
          const gchar       *number)
{
    g_autoptr(MMBaseSim) sim = NULL;
    g_autoptr(MmGdbusModemVoiceSkeleton) voice = NULL;
    const gchar *digits;
    gsize length;

    /* Only plain phone numbers. This excludes 112, 911, the no-SIM
     * emergency codes, short codes and supplementary service strings. */
    digits = number + (number[0] == '+');
    length = strspn (digits, "0123456789");
    if (digits[length] || length < 5 || length > 15)
        return FALSE;

    g_object_get (modem, MM_IFACE_MODEM_SIM, &sim,
                  MM_IFACE_MODEM_VOICE_DBUS_SKELETON, &voice, NULL);
    if (!voice || mm_gdbus_modem_voice_get_emergency_only (MM_GDBUS_MODEM_VOICE (voice)) ||
        (sim && (mm_base_sim_is_emergency_number (sim, number) ||
                 mm_base_sim_is_emergency_number (sim, digits))))
        return FALSE;

    return TRUE;
}

gboolean
mm_ims_provider_select (MMIfaceModemVoice *modem,
                        MMBaseCall        *call)
{
    MMImsPeer *peer = g_object_get_data (G_OBJECT (modem), PEER_KEY);
    ImsCall *self = get_call (call);

    if (peer && peer->registered && (!self || self->peer == peer) &&
        eligible (modem, mm_base_call_get_number (call))) {
        if (!self)
            attach_call (peer, call, NULL);
        return TRUE;
    }
    if (self) {
        g_object_set_data (G_OBJECT (call), CALL_KEY, NULL);
        mm_base_call_set_ip_ops (call, NULL);
    }
    return FALSE;
}

/*****************************************************************************/
/* Validate a whole snapshot before making any changes to the call list. */

typedef struct {
    gchar             *uni;
    gchar             *number;
    MMCallDirection    direction;
    MMCallState        state;
    MMCallStateReason  reason;
    gboolean           hold_failed;
} CallInfo;

static void
call_info_free (CallInfo *info)
{
    g_free (info->uni);
    g_free (info->number);
    g_free (info);
}

static gboolean
parse_call (GVariant *dict,
            CallInfo *info)
{
    const gchar *state, *direction, *reason;

    if (!g_variant_lookup (dict, "uni", "s", &info->uni) || !*info->uni ||
        !g_variant_lookup (dict, "number", "s", &info->number) ||
        !g_variant_lookup (dict, "direction", "&s", &direction) ||
        !g_variant_lookup (dict, "state", "&s", &state) ||
        !g_variant_lookup (dict, "reason", "&s", &reason))
        return FALSE;

    if (g_str_equal (direction, "incoming"))
        info->direction = MM_CALL_DIRECTION_INCOMING;
    else if (g_str_equal (direction, "outgoing"))
        info->direction = MM_CALL_DIRECTION_OUTGOING;
    else
        return FALSE;

    if (g_str_equal (state, "incoming") && info->direction == MM_CALL_DIRECTION_INCOMING) {
        info->state = MM_CALL_STATE_RINGING_IN;
        info->reason = MM_CALL_STATE_REASON_INCOMING_NEW;
    } else if (g_str_equal (state, "dialing") && info->direction == MM_CALL_DIRECTION_OUTGOING) {
        info->state = MM_CALL_STATE_DIALING;
        info->reason = MM_CALL_STATE_REASON_OUTGOING_STARTED;
    } else if (g_str_equal (state, "ringing") && info->direction == MM_CALL_DIRECTION_OUTGOING) {
        info->state = MM_CALL_STATE_RINGING_OUT;
        info->reason = MM_CALL_STATE_REASON_OUTGOING_STARTED;
    } else if (g_str_equal (state, "active")) {
        info->state = MM_CALL_STATE_ACTIVE;
        info->reason = MM_CALL_STATE_REASON_ACCEPTED;
        info->hold_failed = g_str_equal (reason, "hold-failed");
    } else if (g_str_equal (state, "held")) {
        info->state = MM_CALL_STATE_HELD;
        info->reason = MM_CALL_STATE_REASON_UNKNOWN;
        info->hold_failed = g_str_equal (reason, "resume-failed");
    } else if (g_str_equal (state, "terminated")) {
        info->state = MM_CALL_STATE_TERMINATED;
        if (g_str_equal (reason, "refused-or-busy"))
            info->reason = MM_CALL_STATE_REASON_REFUSED_OR_BUSY;
        else if (g_str_equal (reason, "error"))
            info->reason = MM_CALL_STATE_REASON_ERROR;
        else
            info->reason = MM_CALL_STATE_REASON_TERMINATED;
    } else
        return FALSE;
    return TRUE;
}

typedef struct {
    MMImsPeer  *peer;
    GHashTable *calls;
} Snapshot;

static void
check_hold (MMImsPeer  *peer,
            MMBaseCall *call,
            CallInfo   *info)
{
    HoldRequest *hold;

    if (!peer->pending_hold || g_task_get_source_object (peer->pending_hold) != call)
        return;
    if (!info || mm_base_call_get_state (call) == MM_CALL_STATE_TERMINATED) {
        finish_hold (peer, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_ABORTED,
                                                "IMS call ended during hold request"));
        return;
    }
    hold = g_task_get_task_data (peer->pending_hold);
    if (!hold->acknowledged || !hold->changed)
        return;
    if (info->state == hold->target)
        finish_hold (peer, NULL);
    else if (info->hold_failed)
        finish_hold (peer, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                                "IMS call state negotiation failed"));
}

static void
update_call (MMBaseCall *call,
             gpointer    user_data)
{
    Snapshot *snapshot = user_data;
    ImsCall *self;
    CallInfo *info;

    if (!mm_base_call_is_ip (call))
        return;
    self = get_call (call);
    if (self->peer != snapshot->peer)
        return;
    if (!snapshot->calls) {
        if (mm_base_call_get_state (call) == MM_CALL_STATE_UNKNOWN)
            return; /* Not dispatched. Start can still use the modem. */
        mm_base_call_change_state (call, MM_CALL_STATE_TERMINATED, MM_CALL_STATE_REASON_ERROR);
        check_hold (self->peer, call, NULL);
        return;
    }
    if (!self->uni)
        return; /* created, not started yet */

    info = g_hash_table_lookup (snapshot->calls, self->uni);
    if (mm_base_call_get_state (call) != MM_CALL_STATE_TERMINATED) {
        if (!info)
            mm_base_call_change_state (call, MM_CALL_STATE_TERMINATED, MM_CALL_STATE_REASON_TERMINATED);
        else {
            if (*info->number && g_strcmp0 (info->number, mm_base_call_get_number (call)))
                mm_base_call_set_number (call, info->number);
            mm_base_call_change_state (call, info->state, info->reason);
        }
    }
    check_hold (self->peer, call, info);
    g_hash_table_remove (snapshot->calls, self->uni);
}

static gboolean
apply_snapshot (MMImsPeer *peer,
                GVariant  *calls)
{
    g_autoptr(MMCallList) list = NULL;
    g_autoptr(GHashTable) by_id = NULL;
    GHashTableIter iter;
    gpointer value;
    Snapshot snapshot = { .peer = peer };

    g_object_get (peer->modem, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
    if (!list)
        return FALSE;

    /* NULL means the peer no longer serves this modem. */
    if (calls) {
        GVariantIter entries;
        GVariant *dict;

        by_id = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, (GDestroyNotify) call_info_free);
        g_variant_iter_init (&entries, calls);
        while ((dict = g_variant_iter_next_value (&entries))) {
            CallInfo *info = g_new0 (CallInfo, 1);
            gboolean valid = parse_call (dict, info);

            g_variant_unref (dict);
            if (!valid || g_hash_table_contains (by_id, info->uni)) {
                call_info_free (info);
                return FALSE;
            }
            g_hash_table_insert (by_id, info->uni, info);
        }
    }

    snapshot.calls = by_id;
    mm_call_list_foreach (list, update_call, &snapshot);
    if (!by_id)
        return TRUE;

    g_hash_table_iter_init (&iter, by_id);
    while (g_hash_table_iter_next (&iter, NULL, &value)) {
        CallInfo *info = value;
        g_autoptr(MMBaseCall) call = NULL;

        if (info->state == MM_CALL_STATE_TERMINATED)
            continue;
        call = g_object_new (MM_TYPE_BASE_CALL,
                             MM_BASE_CALL_IFACE_MODEM_VOICE, peer->modem,
                             MM_BIND_TO,                     peer->modem,
                             MM_CALL_DIRECTION,              info->direction,
                             MM_CALL_NUMBER,                 info->number,
                             MM_BASE_CALL_SKIP_INCOMING_TIMEOUT, TRUE,
                             NULL);
        attach_call (peer, call, info->uni);
        mm_base_call_change_state (call, info->state, info->reason);
        mm_base_call_export (call);
        mm_call_list_add_call (list, call);
    }
    return TRUE;
}

/*****************************************************************************/
/* Serialize status and call reads. A Changed signal received mid-read
 * invalidates both replies. Never let a stale snapshot undo a newer Dial. */

static gboolean
retry_refresh (gpointer user_data)
{
    MMImsPeer *peer = user_data;

    peer->retry_id = 0;
    refresh (peer);
    return G_SOURCE_REMOVE;
}

static void
finish_refresh (MMImsPeer *peer,
                gboolean   success)
{
    peer->refreshing = FALSE;
    if (peer->dirty)
        refresh (peer);
    else if (!success) {
        /* A failed read is not evidence that an established call ended. */
        peer->registered = FALSE;
        peer->retry_id = g_timeout_add_seconds (5, retry_refresh, peer);
    }
}

static void
calls_ready (GDBusConnection *connection,
             GAsyncResult    *res,
             MMImsPeer       *user_data)
{
    g_autoptr(MMImsPeer) peer = user_data;
    g_autoptr(GVariant) result = NULL;
    g_autoptr(GVariant) calls = NULL;

    result = g_dbus_connection_call_finish (connection, res, NULL);
    if (!peer->modem)
        return;

    if (result && !peer->dirty && !peer->pending_dials)
        calls = g_variant_get_child_value (result, 0);
    if (calls && apply_snapshot (peer, calls)) {
        peer->registered = peer->next_registered;
        finish_refresh (peer, TRUE);
    } else
        finish_refresh (peer, FALSE);
}

static void
status_ready (GDBusConnection *connection,
              GAsyncResult    *res,
              MMImsPeer       *user_data)
{
    g_autoptr(MMImsPeer) peer = user_data;
    g_autoptr(GVariant) result = NULL;
    g_autoptr(GVariant) status = NULL;
    const gchar *modem;
    gboolean registered;

    result = g_dbus_connection_call_finish (connection, res, NULL);
    if (!peer->modem)
        return;

    if (result)
        status = g_variant_get_child_value (result, 0);
    if (peer->dirty || !status ||
        !g_variant_lookup (status, "modem", "&o", &modem) ||
        !g_variant_lookup (status, "registered", "b", &registered)) {
        finish_refresh (peer, FALSE);
        return;
    }
    if (g_strcmp0 (modem, g_dbus_object_get_object_path (G_DBUS_OBJECT (peer->modem)))) {
        peer->registered = FALSE;
        apply_snapshot (peer, NULL);
        finish_refresh (peer, TRUE);
        return;
    }

    peer->next_registered = registered;
    g_dbus_connection_call (connection, peer->owner, PROVIDER_PATH, PROVIDER_NAME,
                            "GetCalls", NULL, G_VARIANT_TYPE ("(aa{sv})"),
                            G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, peer->cancellable,
                            (GAsyncReadyCallback) calls_ready, g_object_ref (peer));
}

static void
refresh (MMImsPeer *peer)
{
    if (!peer->modem)
        return;

    if (peer->refreshing || peer->pending_dials) {
        peer->dirty = TRUE;
        return;
    }
    g_clear_handle_id (&peer->retry_id, g_source_remove);
    peer->dirty = FALSE;
    peer->refreshing = TRUE;
    g_dbus_connection_call (peer->connection, peer->owner, PROVIDER_PATH, PROVIDER_NAME,
                            "GetStatus", NULL, G_VARIANT_TYPE ("(a{sv})"),
                            G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, peer->cancellable,
                            (GAsyncReadyCallback) status_ready, g_object_ref (peer));
}

static void
changed (GDBusConnection *connection,
         const gchar     *sender,
         const gchar     *path,
         const gchar     *interface,
         const gchar     *signal,
         GVariant        *parameters,
         gpointer         user_data)
{
    MMImsPeer *peer = user_data;

    if (peer->pending_hold) {
        HoldRequest *hold = g_task_get_task_data (peer->pending_hold);

        hold->changed = TRUE;
    }
    /* Avoid routing new calls on a snapshot the provider invalidated. */
    peer->registered = FALSE;
    refresh (peer);
}

/*****************************************************************************/
/* Only trust a verified unique owner, including for Changed signals. */

static void
owner_checked (GDBusConnection *connection,
               GAsyncResult    *res,
               MMImsPeer       *user_data)
{
    g_autoptr(MMImsPeer) peer = user_data;
    g_autoptr(GVariant) result = NULL;
    guint32 uid;

    result = g_dbus_connection_call_finish (connection, res, NULL);
    if (!peer->modem || !result)
        return;
    g_variant_get (result, "(u)", &uid);
    if (uid != (mm_context_get_test_session () ? geteuid () : 0)) {
        mm_obj_warn (peer->modem, "ignoring untrusted IMS provider");
        return;
    }
    peer->subscription = g_dbus_connection_signal_subscribe (
        connection, peer->owner, PROVIDER_NAME, "Changed", PROVIDER_PATH, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, changed, peer, NULL);
    refresh (peer);
}

static void
detach_peer (MMImsPeer *peer)
{
    if (peer->subscription)
        g_dbus_connection_signal_unsubscribe (peer->connection, peer->subscription);
    g_clear_handle_id (&peer->retry_id, g_source_remove);
    g_cancellable_cancel (peer->cancellable);
    if (peer->pending_hold)
        finish_hold (peer, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_ABORTED,
                                                "IMS provider disappeared during hold request"));
    apply_snapshot (peer, NULL);
    peer->modem = NULL;
    g_object_unref (peer);
}

static void
appeared (GDBusConnection *connection,
          const gchar     *name,
          const gchar     *owner,
          gpointer         user_data)
{
    MMImsPeer *peer = g_object_new (mm_ims_peer_get_type (), NULL);

    peer->connection = g_object_ref (connection);
    peer->owner = g_strdup (owner);
    peer->modem = MM_IFACE_MODEM_VOICE (user_data);
    g_object_set_data_full (G_OBJECT (user_data), PEER_KEY, peer, (GDestroyNotify) detach_peer);
    g_dbus_connection_call (connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                            "org.freedesktop.DBus", "GetConnectionUnixUser",
                            g_variant_new ("(s)", owner), G_VARIANT_TYPE ("(u)"),
                            G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, peer->cancellable,
                            (GAsyncReadyCallback) owner_checked, g_object_ref (peer));
}

static void
vanished (GDBusConnection *connection,
          const gchar     *name,
          gpointer         user_data)
{
    g_object_set_data (G_OBJECT (user_data), PEER_KEY, NULL);
}

static void
stop_watching (MMIfaceModemVoice *modem)
{
    guint watch_id = GPOINTER_TO_UINT (g_object_steal_data (G_OBJECT (modem), WATCH_KEY));

    if (watch_id)
        g_bus_unwatch_name (watch_id);
    g_object_set_data (G_OBJECT (modem), PEER_KEY, NULL);
}

static void
connection_changed (MMIfaceModemVoice *modem)
{
    g_autoptr(GDBusConnection) connection = NULL;
    guint watch_id;

    stop_watching (modem);
    g_object_get (modem, MM_BINDABLE_CONNECTION, &connection, NULL);
    if (!connection)
        return;

    watch_id = g_bus_watch_name_on_connection (connection, PROVIDER_NAME,
                                                G_BUS_NAME_WATCHER_FLAGS_NONE,
                                                appeared, vanished, modem, NULL);
    g_object_set_data (G_OBJECT (modem), WATCH_KEY, GUINT_TO_POINTER (watch_id));
}

void
mm_ims_provider_watch (MMIfaceModemVoice *modem)
{
    /* Modems normally get their path and bus connection after Voice init. */
    g_signal_connect (modem, "notify::" MM_BINDABLE_CONNECTION,
                      G_CALLBACK (connection_changed), NULL);
    connection_changed (modem);
}

void
mm_ims_provider_unwatch (MMIfaceModemVoice *modem)
{
    g_signal_handlers_disconnect_by_func (modem, connection_changed, NULL);
    stop_watching (modem);
}

static void
mm_ims_peer_init (MMImsPeer *peer)
{
    peer->cancellable = g_cancellable_new ();
}

static void
peer_finalize (GObject *object)
{
    MMImsPeer *peer = MM_IMS_PEER (object);

    g_free (peer->owner);
    g_object_unref (peer->connection);
    g_object_unref (peer->cancellable);
    G_OBJECT_CLASS (mm_ims_peer_parent_class)->finalize (object);
}

static void
mm_ims_peer_class_init (MMImsPeerClass *klass)
{
    G_OBJECT_CLASS (klass)->finalize = peer_finalize;
}
