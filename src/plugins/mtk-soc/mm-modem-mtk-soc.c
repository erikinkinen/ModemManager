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

/* MediaTek SoC modem and subscription management. */

#include <config.h>
#include <string.h>

#include "mm-modem-mtk-soc.h"
#include "mm-modem-mtk-soc-private.h"
#include "mm-mtk-gen93-bearer.h"
#include "mm-mtk-gen93.h"
#include "mm-mtk-soc-radio.h"
#include "mm-mtk-soc-slots.h"
#include "mm-mtk-gen93-release.h"
#include "mm-mtk-soc-eaic.h"
#include "mm-bind.h"
#include "mm-sim-mtk-soc.h"
#include "mm-mt6293.h"
#include "mm-base-modem-at.h"
#include "mm-bearer-list.h"
#include "mm-broadband-bearer.h"
#include "mm-iface-modem.h"
#include "mm-iface-modem-3gpp.h"
#include "mm-iface-modem-messaging.h"
#include "mm-log-object.h"
#include "mm-call-mtk-soc.h"
#include "mm-modem-helpers.h"

typedef MMBroadbandModemClass MMModemMtkSocClass;
static void voice_iface_init (MMIfaceModemVoiceInterface *iface);
static void modem_iface_init (MMIfaceModemInterface *iface);
static void modem_3gpp_iface_init (MMIfaceModem3gppInterface *iface);
static void messaging_iface_init (MMIfaceModemMessagingInterface *iface);

G_DEFINE_TYPE_WITH_CODE (MMModemMtkSoc, mm_modem_mtk_soc, MM_TYPE_BROADBAND_MODEM,
                         G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM, modem_iface_init)
                         G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM_VOICE, voice_iface_init)
                         G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM_MESSAGING, messaging_iface_init)
                         G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM_3GPP, modem_3gpp_iface_init))

static MMIfaceModemInterface *iface_modem_parent;

/* Both subscriptions share the physical WWAN device. Prefer its identity
 * over the firmware's placeholder AT replies, one field at a time. */
static gboolean
load_physical_identity (MMIfaceModem        *self,
                        const gchar       *(*get_value) (MMKernelDevice *),
                        GAsyncReadyCallback  callback,
                        gpointer             data)
{
    MMPortSerialAt *port;
    MMKernelDevice *device;
    g_autofree gchar *value = NULL;
    g_autoptr(GTask) task = NULL;

    port = mm_base_modem_peek_port_primary (MM_BASE_MODEM (self));
    device = port ? mm_port_peek_kernel_device (MM_PORT (port)) : NULL;
    if (!device)
        return FALSE;

    value = g_strdup (get_value (device));
    if (!value || !*g_strstrip (value) || !g_utf8_validate (value, -1, NULL))
        return FALSE;

    task = g_task_new (self, NULL, callback, data);
    g_task_set_source_tag (task, load_physical_identity);
    g_task_return_pointer (task, g_steal_pointer (&value), g_free);
    return TRUE;
}

static void
load_manufacturer (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer data)
{
    if (!load_physical_identity (self, mm_kernel_device_get_physdev_manufacturer, callback, data))
        iface_modem_parent->load_manufacturer (self, callback, data);
}

static gchar *
load_manufacturer_finish (MMIfaceModem *self, GAsyncResult *res, GError **error)
{
    if (!g_async_result_is_tagged (res, load_physical_identity))
        return iface_modem_parent->load_manufacturer_finish (self, res, error);
    return g_task_propagate_pointer (G_TASK (res), error);
}

static void
load_model (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer data)
{
    if (!load_physical_identity (self, mm_kernel_device_get_physdev_product, callback, data))
        iface_modem_parent->load_model (self, callback, data);
}

static gchar *
load_model_finish (MMIfaceModem *self, GAsyncResult *res, GError **error)
{
    if (!g_async_result_is_tagged (res, load_physical_identity))
        return iface_modem_parent->load_model_finish (self, res, error);
    return g_task_propagate_pointer (G_TASK (res), error);
}

static void
lock_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;
    const gchar *str = mm_base_modem_at_command_finish (modem, res, &error);

    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_int (task, mm_parse_cpin_response (str, TRUE));
    g_object_unref (task);
}

static void
sim_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;

    mm_base_modem_at_command_finish (modem, res, &error);
    if (error) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    ((MMModemMtkSoc *) modem)->sim_initialized = TRUE;
    mm_base_modem_at_command (modem, "+CPIN?", 10, FALSE, (GAsyncReadyCallback) lock_ready, task);
}

static void
load_unlock_required (MMIfaceModem *self, gboolean last, GCancellable *cancellable,
                      GAsyncReadyCallback callback, gpointer data)
{
    GTask *task = g_task_new (self, cancellable, callback, data);

    if (mm_mtk_soc_radio_enabled ()) {
        GError *error = NULL;

        if (mm_mtk_soc_slots_empty (self)) {
            g_task_return_new_error (task, MM_MOBILE_EQUIPMENT_ERROR,
                                     MM_MOBILE_EQUIPMENT_ERROR_SIM_NOT_INSERTED,
                                     "Both MediaTek SoC modem SIM slots are empty");
            g_object_unref (task);
            return;
        }
        if (!mm_mtk_soc_slots_require_primary (self, &error)) {
            g_task_return_error (task, error);
            g_object_unref (task);
            return;
        }
        ((MMModemMtkSoc *) self)->sim_initialized = TRUE;
    }
    /* Initial +CFUN: 0 leaves CPIN busy even with an empty slot. */
    if (!((MMModemMtkSoc *) self)->sim_initialized)
        mm_base_modem_at_command (MM_BASE_MODEM (self), "+CFUN=1", 20, FALSE,
                                  (GAsyncReadyCallback) sim_ready, task);
    else
        mm_base_modem_at_command (MM_BASE_MODEM (self), "+CPIN?", 10, FALSE,
                                  (GAsyncReadyCallback) lock_ready, task);
}

static MMModemLock
load_unlock_required_finish (MMIfaceModem *self, GAsyncResult *res, GError **error)
{
    gssize value = g_task_propagate_int (G_TASK (res), error);

    return value < 0 ? MM_MODEM_LOCK_UNKNOWN : (MMModemLock) value;
}

static void
load_power_state (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer data)
{
    /* CFUN can report full functionality while both radios are off. */
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+EFUN?", 5, FALSE, callback, data);
}

static MMModemPowerState
load_power_state_finish (MMIfaceModem *self, GAsyncResult *res, GError **error)
{
    const gchar *str = mm_base_modem_at_command_finish (MM_BASE_MODEM (self), res, error);

    if (!str)
        return MM_MODEM_POWER_STATE_UNKNOWN;
    if (g_str_equal (str, "+EFUN: 1"))
        return MM_MODEM_POWER_STATE_ON;
    if (g_str_equal (str, "+EFUN: 0"))
        return MM_MODEM_POWER_STATE_LOW;
    g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Unknown MediaTek SoC modem radio state");
    return MM_MODEM_POWER_STATE_UNKNOWN;
}

static const MMBaseModemAtCommand packet_attach[] = {
    { "+EDALLOW=1", 10, FALSE, mm_base_modem_response_processor_no_result_continue },
    { "+EGTYPE=4", 30, FALSE, mm_base_modem_response_processor_no_result },
    { NULL }
};

static void (*radio_power_up) (MMIfaceModem *, GAsyncReadyCallback, gpointer);
static gboolean (*radio_power_up_finish) (MMIfaceModem *, GAsyncResult *, GError **);

static gboolean
current_mode_needs_attach (MMIfaceModem *self)
{
    MMModemMode allowed, preferred;

    return mm_iface_modem_get_current_modes (self, &allowed, &preferred) &&
           mm_mtk_gen93_mode_needs_attach (allowed);
}

static void
attach_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;

    mm_base_modem_at_sequence_finish (modem, res, NULL, &error);
    /* A rejected automatic attach must not prevent circuit-switched
     * service. Registration polling reports the actual packet state. */
    if (error && !((MMModemMtkSoc *) modem)->initial_apn &&
        error->domain == MM_MOBILE_EQUIPMENT_ERROR) {
        mm_obj_warn (modem, "automatic packet attachment rejected (code %d)", error->code);
        g_clear_error (&error);
    }
    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
radio_ready (MMIfaceModem *self, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;

    if (!radio_power_up_finish (self, res, &error))
        g_task_return_error (task, error);
    else if (!mm_mtk_soc_slots_exclusive (MM_BASE_MODEM (self), TRUE)) {
        if (((MMModemMtkSoc *) self)->initial_apn)
            g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                     "Lost MediaTek SoC modem initial attach subscription");
        else
            g_task_return_boolean (task, TRUE);
    } else if (((MMModemMtkSoc *) self)->initial_apn || current_mode_needs_attach (self)) {
        /* Request packet service immediately after EFUN readback. Waiting
         * for registration can strand the modem on GSM. Leave initial APN
         * selection to the modem unless the client supplied a profile. */
        mm_base_modem_at_sequence (MM_BASE_MODEM (self), packet_attach, NULL, NULL,
                                   (GAsyncReadyCallback) attach_ready, task);
        return;
    } else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
power_up (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer data)
{
    static const MMBaseModemAtCommand radio[] = {
        { "+EFUN=1", 30, FALSE, mm_base_modem_response_processor_no_result },
        { NULL }
    };
    static const MMBaseModemAtCommand eps[] = {
        { "+EFUN=1", 30, FALSE, mm_base_modem_response_processor_no_result_continue },
        { "+EDALLOW=1", 10, FALSE, mm_base_modem_response_processor_no_result_continue },
        { "+EGTYPE=4", 30, FALSE, mm_base_modem_response_processor_no_result },
        { NULL }
    };

    if (radio_power_up) {
        radio_power_up (self, (GAsyncReadyCallback) radio_ready,
                        g_task_new (self, mm_base_modem_peek_cancellable (MM_BASE_MODEM (self)), callback, data));
        return;
    }
    /* The legacy transport cannot verify the other SIM slot. */
    mm_base_modem_at_sequence (MM_BASE_MODEM (self),
                               ((MMModemMtkSoc *) self)->initial_apn ? eps : radio,
                               NULL, NULL, callback, data);
}

static gboolean
power_up_finish (MMIfaceModem *self, GAsyncResult *res, GError **error)
{
    GError *inner_error = NULL;

    if (radio_power_up)
        return g_task_propagate_boolean (G_TASK (res), error);
    mm_base_modem_at_sequence_finish (MM_BASE_MODEM (self), res, NULL, &inner_error);
    if (inner_error) {
        g_propagate_error (error, inner_error);
        return FALSE;
    }
    return TRUE;
}

/* Both transports must preserve the packet-operation interlock. */
static void (*radio_power_down) (MMIfaceModem *, GAsyncReadyCallback, gpointer);

static void
power_down (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer data)
{
    MMModemState state;

    /* Setting a new initial EPS profile lowers radio power before the
     * profile setter runs. Preserve established contexts at this point.
     * Modem disable has its own deliberate disconnect sequence. */
    g_object_get (self, MM_IFACE_MODEM_STATE, &state, NULL);
    if (state != MM_MODEM_STATE_DISABLING &&
        (((MMModemMtkSoc *) self)->packet_mutation || state >= MM_MODEM_STATE_DISCONNECTING)) {
        g_task_report_new_error (self, callback, data, power_down, MM_CORE_ERROR, MM_CORE_ERROR_IN_PROGRESS,
                                 "Packet operation or bearer active");
        return;
    }
    if (radio_power_down)
        radio_power_down (self, callback, data);
    else
        mm_base_modem_at_command (MM_BASE_MODEM (self), "+EFUN=0", 30, FALSE, callback, data);
}

static gboolean
command_finish (MMIfaceModem *self, GAsyncResult *res, GError **error)
{
    return mm_base_modem_at_command_finish (MM_BASE_MODEM (self), res, error) != NULL;
}

static void
load_supported_modes (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer data)
{
    g_autoptr(GTask) task = g_task_new (self, NULL, callback, data);
    GArray *modes = g_array_new (FALSE, FALSE, sizeof (MMModemModeCombination));
    const MMMtkGen93Mode *mode;

    for (mode = mm_mtk_gen93_modes; mode->erat; mode++) {
        MMModemModeCombination combination = { mode->allowed, MM_MODEM_MODE_NONE };

        g_array_append_val (modes, combination);
    }
    g_task_return_pointer (task, modes, (GDestroyNotify) g_array_unref);
}

static GArray *
load_supported_modes_finish (MMIfaceModem *self, GAsyncResult *res, GError **error)
{
    return g_task_propagate_pointer (G_TASK (res), error);
}

static void
load_current_modes (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer data)
{
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+ERAT?", 5, FALSE, callback, data);
}

static gboolean
load_current_modes_finish (MMIfaceModem *self, GAsyncResult *res,
                           MMModemMode *allowed, MMModemMode *preferred, GError **error)
{
    const gchar *response = mm_base_modem_at_command_finish (MM_BASE_MODEM (self), res, error);
    MMModemMode mode;

    if (!response)
        return FALSE;
    mode = mm_mtk_gen93_parse_erat (response);
    if (mode == MM_MODEM_MODE_NONE) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Unexpected MediaTek SoC modem +ERAT response");
        return FALSE;
    }
    *allowed = mode;
    *preferred = MM_MODEM_MODE_NONE;
    return TRUE;
}

/* Simple.Connect and direct Bearer.Connect can enter independently.
 * Serialize the entire operation on the modem's main context, including
 * APN unlock, rollback and IMS cleanup. A rejected task has no lease. */

static void
release_mutation (gpointer data)
{
    MMModemMtkSoc *self = data;

    self->packet_mutation = FALSE;
    g_object_unref (self);
}

/* Takes ownership of the task on failure. Finish releases the lease
 * before the next operation can start. Dropping an uncollected result
 * also releases it without touching the task's operation-specific data. */
gboolean
mm_mtk_soc_begin_mutation (MMBaseModem *modem, GTask *task, gboolean require_idle)
{
    MMModemMtkSoc *self = (MMModemMtkSoc *) modem;
    MMBaseModem *peer = mm_mtk_soc_radio_peek_peer (modem);
    gboolean busy = self->packet_mutation;

    /* Both subscriptions use the same network agent and CCMNI queue.
     * Reserve them before the first async operation. Never detach a
     * sibling that is connecting, connected or still releasing its PDN. */
    if (peer && (((MMModemMtkSoc *) peer)->packet_mutation || !mm_mtk_gen93_peer_current (peer, task)))
        busy = TRUE;

    if (g_task_return_error_if_cancelled (task)) {
        g_object_unref (task);
        return FALSE;
    }
    if (!busy && require_idle) {
        gpointer source = g_task_get_source_object (task);

        if (MM_IS_BASE_BEARER (source)) {
            MMBearerProperties *props = mm_base_bearer_peek_config (source);

            busy = !props || !mm_mtk_gen93_select_peer (modem, task, mm_mtk_gen93_is_ims_profile (props) ?
                                                      MM_MTK_GEN93_ROLE_IMS : MM_MTK_GEN93_ROLE_DATA);
        } else
            busy = !mm_mtk_gen93_peer_current (modem, task);
    }
    if (busy) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_IN_PROGRESS,
                                 "Another packet operation or bearer is active");
        g_object_unref (task);
        return FALSE;
    }
    self->packet_mutation = TRUE;
    g_object_set_data_full (G_OBJECT (task), MM_MTK_SOC_MUTATION_MODEM, g_object_ref (self), release_mutation);
    return TRUE;
}

static gboolean
can_attach_after_mode_change (MMBaseModem *modem)
{
    MMModemState state;

    g_object_get (modem, MM_IFACE_MODEM_STATE, &state, NULL);
    return state >= MM_MODEM_STATE_ENABLED && state <= MM_MODEM_STATE_REGISTERED &&
           mm_mtk_soc_slots_exclusive (modem, TRUE);
}

static void
modes_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;

    mm_base_modem_at_command_finish (modem, res, &error);
    if (error)
        g_task_return_error (task, error);
    else if (g_object_get_data (G_OBJECT (task), MM_MTK_SOC_MUTATION_MODEM) &&
             can_attach_after_mode_change (modem) && mm_mtk_gen93_peer_current (modem, task)) {
        mm_base_modem_at_sequence (modem, packet_attach, NULL, NULL,
                                   (GAsyncReadyCallback) attach_ready, task);
        return;
    } else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
set_current_modes (MMIfaceModem *self, MMModemMode allowed, MMModemMode preferred,
                   GAsyncReadyCallback callback, gpointer data)
{
    MMBaseModem *modem = MM_BASE_MODEM (self);
    g_autofree gchar *command = mm_mtk_gen93_build_erat (allowed, preferred);
    GTask *task;

    if (!command) {
        g_task_report_new_error (self, callback, data, set_current_modes,
                                 MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                                 "Unsupported MediaTek SoC modem mode combination");
        return;
    }
    task = g_task_new (self, mm_base_modem_peek_cancellable (modem), callback, data);
    /* A disabled modem will attach at power-up. A live switch to LTE
     * must serialize the mode change and attach with bearer operations. */
    if (radio_power_up && (allowed == MM_MODEM_MODE_ANY || mm_mtk_gen93_mode_needs_attach (allowed)) &&
        can_attach_after_mode_change (modem) && !mm_mtk_soc_begin_mutation (modem, task, TRUE))
        return;
    mm_base_modem_at_command (modem, command, 30, FALSE, (GAsyncReadyCallback) modes_ready, task);
}

static gboolean
set_current_modes_finish (MMIfaceModem *self, GAsyncResult *res, GError **error)
{
    g_object_set_data (G_OBJECT (res), MM_MTK_SOC_MUTATION_MODEM, NULL);
    return g_task_propagate_boolean (G_TASK (res), error);
}

typedef struct {
    MMModem3gppPacketServiceState expected;
    gint64 deadline;
} PacketRequest;

static gboolean refresh_packet_state (GTask *task);

static void
packet_state_checked (MMIfaceModem3gpp *self, GAsyncResult *res, GTask *task)
{
    PacketRequest *request = g_task_get_task_data (task);
    MMModem3gppPacketServiceState state;
    GError *error = NULL;

    mm_iface_modem_3gpp_run_registration_checks_finish (self, res, &error);
    g_object_get (self, MM_IFACE_MODEM_3GPP_PACKET_SERVICE_STATE, &state, NULL);
    if (error)
        g_task_return_error (task, error);
    else if (state == request->expected)
        g_task_return_boolean (task, TRUE);
    else if (g_get_monotonic_time () >= request->deadline)
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                 "MediaTek SoC modem packet registration timed out");
    else {
        g_timeout_add_seconds (2, (GSourceFunc) refresh_packet_state, task);
        return;
    }
    g_object_unref (task);
}

static gboolean
refresh_packet_state (GTask *task)
{
    MMIfaceModem3gpp *self = g_task_get_source_object (task);

    if (g_task_return_error_if_cancelled (task))
        g_object_unref (task);
    else
        mm_iface_modem_3gpp_run_registration_checks (self, (GAsyncReadyCallback) packet_state_checked, task);
    return G_SOURCE_REMOVE;
}

static void
packet_requested (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;

    mm_base_modem_at_sequence_finish (modem, res, NULL, &error);
    if (error) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    /* EGTYPE acknowledges immediately. The first EDGE registration can
     * outlast the generic attach wait and provides no reliable URC. */
    refresh_packet_state (task);
}

static void
request_packet (MMBaseModem *modem, MMModem3gppPacketServiceState state,
                GAsyncReadyCallback callback, gpointer data)
{
    static const MMBaseModemAtCommand detach[] = {
        { "+EGTYPE=5", 30, FALSE, mm_base_modem_response_processor_no_result_continue },
        { "+EDALLOW=0", 10, FALSE, mm_base_modem_response_processor_no_result },
        { NULL }
    };

    GTask *task = g_task_new (modem, mm_base_modem_peek_cancellable (modem), callback, data);
    PacketRequest *request = g_new0 (PacketRequest, 1);

    request->expected = state;
    request->deadline = g_get_monotonic_time () + 40 * G_USEC_PER_SEC;
    g_task_set_task_data (task, request, g_free);
    mm_base_modem_at_sequence (modem,
                               state == MM_MODEM_3GPP_PACKET_SERVICE_STATE_ATTACHED ? packet_attach : detach,
                               NULL, NULL, (GAsyncReadyCallback) packet_requested, task);
}

static void
packet_done (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;

    if (!g_task_propagate_boolean (G_TASK (res), &error))
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
standby_detached (MMBaseModem *peer, GAsyncResult *res, GTask *task)
{
    MMBaseModem *modem = g_task_get_source_object (task);
    GError *error = NULL;

    if (!g_task_propagate_boolean (G_TASK (res), &error))
        g_task_return_error (task, error);
    else if (!mm_mtk_soc_slots_dual (modem, TRUE) || mm_mtk_soc_radio_peek_peer (modem) != peer ||
             g_cancellable_is_cancelled (g_task_get_cancellable (task)))
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_ABORTED, "Packet selection interrupted");
    else {
        request_packet (modem, MM_MODEM_3GPP_PACKET_SERVICE_STATE_ATTACHED,
                        (GAsyncReadyCallback) packet_done, task);
        return;
    }
    g_object_unref (task);
}

/* The caller holds the shared packet lease throughout both requests.
 * LTE can report attachment even when EDALLOW still blocks activation.
 * Always reassert data permission on the requested subscription. */
void
mm_mtk_soc_select_packet (MMBaseModem *modem, GTask *task)
{
    MMBaseModem *peer = mm_mtk_soc_radio_peek_peer (modem);
    MMModem3gppPacketServiceState state;
    MMModemState modem_state;

    if (peer) {
        g_object_get (peer, MM_IFACE_MODEM_3GPP_PACKET_SERVICE_STATE, &state,
                      MM_IFACE_MODEM_STATE, &modem_state, NULL);
        if (modem_state >= MM_MODEM_STATE_ENABLED && state != MM_MODEM_3GPP_PACKET_SERVICE_STATE_DETACHED) {
            request_packet (peer, MM_MODEM_3GPP_PACKET_SERVICE_STATE_DETACHED,
                            (GAsyncReadyCallback) standby_detached, task);
            return;
        }
    }
    request_packet (modem, MM_MODEM_3GPP_PACKET_SERVICE_STATE_ATTACHED,
                    (GAsyncReadyCallback) packet_done, task);
}

gboolean
mm_mtk_soc_packet_available (MMBaseModem *modem)
{
    return mm_mtk_soc_slots_exclusive (modem, TRUE) || mm_mtk_soc_slots_dual (modem, TRUE);
}

static void
packet_state (MMIfaceModem3gpp *self, MMModem3gppPacketServiceState state,
              GAsyncReadyCallback callback, gpointer data)
{
    MMBaseModem *modem = MM_BASE_MODEM (self);
    GTask *task = g_task_new (self, mm_base_modem_peek_cancellable (modem), callback, data);

    if (state == MM_MODEM_3GPP_PACKET_SERVICE_STATE_ATTACHED && !mm_mtk_soc_packet_available (modem)) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                                 "No MediaTek SoC modem packet interface for this subscription");
        g_object_unref (task);
        return;
    }
    if (!mm_mtk_soc_begin_mutation (modem, task, TRUE))
        return;
    if (state == MM_MODEM_3GPP_PACKET_SERVICE_STATE_ATTACHED)
        mm_mtk_soc_select_packet (modem, task);
    else
        request_packet (modem, state, (GAsyncReadyCallback) packet_done, task);
}

static gboolean
request_finish (MMIfaceModem3gpp *self, GAsyncResult *res, GError **error)
{
    g_object_set_data (G_OBJECT (res), MM_MTK_SOC_MUTATION_MODEM, NULL);
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
voice_iface_init (MMIfaceModemVoiceInterface *iface)
{
    iface->create_call = mm_call_mtk_soc_new;
    mm_mtk_soc_eaic_voice_init (iface);
}

/* The MediaTek SoC modem accepts +CNMI=? before its SIM message service is ready.
 * The service may also restart when one radio is power cycled. */
static gboolean
sms_service_starting (const GError *error)
{
    return g_error_matches (error, MM_MESSAGE_ERROR, MM_MESSAGE_ERROR_UNKNOWN) ||
           g_error_matches (error, MM_MESSAGE_ERROR, MM_MESSAGE_ERROR_SIM_BUSY) ||
           g_error_matches (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_UNKNOWN) ||
           g_error_matches (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_SIM_BUSY);
}

static gboolean query_sms_storages (GTask *task);

static void
sms_storages_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    const gchar *response;
    GError *error = NULL;
    guint retries = GPOINTER_TO_UINT (g_task_get_task_data (task));

    response = mm_base_modem_at_command_finish (modem, res, &error);
    if (error && retries && sms_service_starting (error)) {
        g_error_free (error);
        g_task_set_task_data (task, GUINT_TO_POINTER (retries - 1), NULL);
        g_timeout_add (250, (GSourceFunc) query_sms_storages, task);
        return;
    }

    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_pointer (task, g_strdup (response), g_free);
    g_object_unref (task);
}

static gboolean
query_sms_storages (GTask *task)
{
    if (g_task_return_error_if_cancelled (task))
        g_object_unref (task);
    else
        mm_base_modem_at_command (g_task_get_source_object (task), "+CPMS=?", 3, FALSE,
                                  (GAsyncReadyCallback) sms_storages_ready, task);
    return G_SOURCE_REMOVE;
}

static void
load_supported_storages (MMIfaceModemMessaging *self, GAsyncReadyCallback callback, gpointer data)
{
    GTask *task;

    task = g_task_new (self, mm_base_modem_peek_cancellable (MM_BASE_MODEM (self)), callback, data);
    g_task_set_task_data (task, GUINT_TO_POINTER (20), NULL);
    query_sms_storages (task);
}

static gboolean
load_supported_storages_finish (MMIfaceModemMessaging *self, GAsyncResult *res,
                                GArray **mem1, GArray **mem2, GArray **mem3, GError **error)
{
    g_autofree gchar *response = g_task_propagate_pointer (G_TASK (res), error);
    g_auto(GStrv)     lines = NULL;
    const gchar      *cpms = NULL;
    guint             i;

    if (!response)
        return FALSE;

    /* Startup indications may share the response with the capability
     * lists. Only pass the tagged line to the generic group parser. */
    lines = g_strsplit_set (response, "\r\n", -1);
    for (i = 0; lines[i]; i++) {
        const gchar *line = g_strstrip (lines[i]);

        if (!g_str_has_prefix (line, "+CPMS:"))
            continue;
        if (cpms) {
            cpms = NULL;
            break;
        }
        cpms = line;
    }

    if (!cpms) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                             "Expected one +CPMS response");
        return FALSE;
    }

    return mm_3gpp_parse_cpms_test_response (cpms, mem1, mem2, mem3, error);
}

typedef struct {
    gboolean verify;
    guint    retries;
} SmsFormat;

static gboolean
sms_pdu_mode_confirmed (const gchar *response)
{
    g_auto(GStrv) lines = NULL;
    gboolean found = FALSE;
    guint i;

    if (!response)
        return FALSE;
    /* Startup indications may share the readback. Require exactly one
     * tagged response and reject conflicting or partial values. */
    lines = g_strsplit_set (response, "\r\n", -1);
    for (i = 0; lines[i]; i++) {
        gchar *line = g_strstrip (lines[i]);

        if (!g_str_has_prefix (line, "+CMGF:"))
            continue;
        if (found || !g_str_equal (g_strstrip (line + strlen ("+CMGF:")), "0"))
            return FALSE;
        found = TRUE;
    }
    return found;
}

static gboolean sms_format_step (GTask *task);

static void
sms_format_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    SmsFormat *ctx = g_task_get_task_data (task);
    const gchar *response;
    g_autoptr(GError) error = NULL;

    response = mm_base_modem_at_command_finish (modem, res, &error);
    if (g_task_return_error_if_cancelled (task)) {
        g_object_unref (task);
        return;
    }
    if (error && ctx->retries && sms_service_starting (error)) {
        ctx->retries--;
        g_timeout_add (250, (GSourceFunc) sms_format_step, task);
        return;
    }
    if (error)
        g_task_return_error (task, g_steal_pointer (&error));
    else if (!ctx->verify) {
        ctx->verify = TRUE;
        sms_format_step (task);
        return;
    } else if (!sms_pdu_mode_confirmed (response))
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                 "Could not verify MediaTek SoC modem SMS PDU mode");
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static gboolean
sms_format_step (GTask *task)
{
    MMBaseModem *modem = g_task_get_source_object (task);
    SmsFormat *ctx = g_task_get_task_data (task);
    GError *error = NULL;

    if (g_task_return_error_if_cancelled (task))
        g_object_unref (task);
    else if (mm_mtk_soc_radio_enabled () && !mm_mtk_soc_slots_require_primary (MM_IFACE_MODEM (modem), &error)) {
        g_task_return_error (task, error);
        g_object_unref (task);
    } else
        mm_base_modem_at_command (modem, ctx->verify ? "+CMGF?" : "+CMGF=0", 3, FALSE,
                                  (GAsyncReadyCallback) sms_format_ready, task);
    return G_SOURCE_REMOVE;
}

static void
setup_sms_format (MMIfaceModemMessaging *self, GAsyncReadyCallback callback, gpointer data)
{
    GTask *task;
    SmsFormat *ctx;

    /* A cached write can outlive an EFUN cycle. Set and read back the
     * format on every enable, with one retry budget for both commands. */
    task = g_task_new (self, mm_base_modem_peek_cancellable (MM_BASE_MODEM (self)), callback, data);
    ctx = g_new0 (SmsFormat, 1);
    ctx->retries = 20;
    g_task_set_task_data (task, ctx, g_free);
    sms_format_step (task);
}

static gboolean
setup_sms_format_finish (MMIfaceModemMessaging *self, GAsyncResult *res, GError **error)
{
    if (!g_task_propagate_boolean (G_TASK (res), error) ||
        (mm_mtk_soc_radio_enabled () && !mm_mtk_soc_slots_require_primary (MM_IFACE_MODEM (self), error))) {
        /* Messaging enable failures are nonfatal to the modem. Block
         * creation on the unverified list until the next enable. */
        g_object_set (self, MM_IFACE_MODEM_MESSAGING_SMS_LIST, NULL, NULL);
        return FALSE;
    }
    g_object_set (self, MM_IFACE_MODEM_MESSAGING_SMS_PDU_MODE, TRUE, NULL);
    return TRUE;
}

static void
messaging_iface_init (MMIfaceModemMessagingInterface *iface)
{
    iface->load_supported_storages = load_supported_storages;
    iface->load_supported_storages_finish = load_supported_storages_finish;
    iface->setup_sms_format = setup_sms_format;
    iface->setup_sms_format_finish = setup_sms_format_finish;
}

/* Each subscription may request the single shared data port. Only a
 * solitary SIM can additionally use the private IMS port. */
static MMBearerList *
create_bearer_list (MMIfaceModem *self)
{
    if (mm_mtk_soc_slots_exclusive (MM_BASE_MODEM (self), FALSE))
        return mm_bearer_list_new (2, 0);
    return mm_bearer_list_new (mm_mtk_soc_slots_dual (MM_BASE_MODEM (self), FALSE) ? 1 : 0, 0);
}

static void
modem_3gpp_iface_init (MMIfaceModem3gppInterface *iface)
{
    iface->poll_registration = mm_mtk_soc_radio_enabled ();
    iface->set_packet_service_state = packet_state;
    iface->set_packet_service_state_finish = request_finish;
    mm_mtk_gen93_setup_eps (iface);
    iface->set_initial_eps_bearer_settings_finish = request_finish;
}

/* The legacy single-port modem has no slot snapshot to pre-create its SIM. */
static void
create_sim (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer data)
{
    g_async_initable_new_async (MM_TYPE_SIM_MTK_SOC, G_PRIORITY_DEFAULT, NULL, callback, data,
                                MM_BASE_SIM_MODEM, self, MM_BIND_TO, self, "active", TRUE, NULL);
}

static void
modem_iface_init (MMIfaceModemInterface *iface)
{
    iface_modem_parent = g_type_interface_peek_parent (iface);

    iface->create_sim = create_sim;
    iface->create_bearer_list = create_bearer_list;
    iface->load_manufacturer = load_manufacturer;
    iface->load_manufacturer_finish = load_manufacturer_finish;
    iface->load_model = load_model;
    iface->load_model_finish = load_model_finish;
    iface->load_unlock_required = load_unlock_required;
    iface->load_unlock_required_finish = load_unlock_required_finish;
    iface->load_power_state = load_power_state;
    iface->load_power_state_finish = load_power_state_finish;
    iface->modem_power_up = power_up;
    iface->modem_power_up_finish = power_up_finish;
    iface->modem_power_down_finish = command_finish;
    iface->load_supported_modes = load_supported_modes;
    iface->load_supported_modes_finish = load_supported_modes_finish;
    iface->load_current_modes = load_current_modes;
    iface->load_current_modes_finish = load_current_modes_finish;
    iface->set_current_modes = set_current_modes;
    iface->set_current_modes_finish = set_current_modes_finish;
    mm_mtk_gen93_setup_bearer (iface);
    if (mm_mtk_soc_radio_enabled ()) {
        mm_mtk_soc_radio_iface_init (iface);
        radio_power_up = iface->modem_power_up;
        radio_power_up_finish = iface->modem_power_up_finish;
        iface->modem_power_up = power_up;
        iface->modem_power_up_finish = power_up_finish;
        radio_power_down = iface->modem_power_down;
        mm_mtk_soc_slots_iface_init (iface);
    }
    iface->modem_power_down = power_down;
}

static void
setup_ports (MMBroadbandModem *self)
{
    MMPortSerialAt *primary;

    MM_BROADBAND_MODEM_CLASS (mm_modem_mtk_soc_parent_class)->setup_ports (self);
    primary = mm_base_modem_peek_port_primary (MM_BASE_MODEM (self));
    if (primary)
        mm_port_serial_at_disable_trace (primary);
    mm_mtk_soc_eaic_setup_port (MM_BASE_MODEM (self));
}

static MMPort *
create_wwan_port (MMBaseModem *modem, const gchar *name, MMPortType type)
{
    if (type == MM_PORT_TYPE_AT && mm_mtk_soc_radio_enabled ())
        return mm_mtk_soc_slots_create_primary (modem, NULL);
    return MM_BASE_MODEM_CLASS (mm_modem_mtk_soc_parent_class)->create_wwan_port (modem, name, type);
}

#if defined WITH_SUSPEND_RESUME
static gboolean
retain_on_suspend (MMBaseModem *modem)
{
    const gchar      *physdev = mm_base_modem_get_physdev (modem);
    g_autofree gchar *path = NULL;
    g_autofree gchar *value = NULL;
    gsize             len;

    /* Both subscriptions use this driver's single retained session.
     * Older kernels stop it during sleep, so require a positive opt-in. */
    if (!physdev || !g_str_has_prefix (physdev, "/sys/devices/") || strstr (physdev, "/../"))
        return FALSE;
    path = g_build_filename (physdev, "suspend_retention", NULL);
    return g_file_get_contents (path, &value, &len, NULL) &&
           (len == 1 || (len == 2 && value[1] == '\n')) && value[0] == '1';
}
#endif

static void
finalize (GObject *object)
{
    mm_mtk_soc_slots_revoke (MM_BASE_MODEM (object));
    g_free (((MMModemMtkSoc *) object)->initial_apn);
    G_OBJECT_CLASS (mm_modem_mtk_soc_parent_class)->finalize (object);
}

static void
mm_modem_mtk_soc_class_init (MMModemMtkSocClass *klass)
{
    G_OBJECT_CLASS (klass)->finalize = finalize;
#if defined WITH_SUSPEND_RESUME
    MM_BASE_MODEM_CLASS (klass)->retain_on_suspend = retain_on_suspend;
#endif
    MM_BASE_MODEM_CLASS (klass)->create_wwan_port = create_wwan_port;
    MM_BROADBAND_MODEM_CLASS (klass)->setup_ports = setup_ports;
}

static void mm_modem_mtk_soc_init (MMModemMtkSoc *self) {}
