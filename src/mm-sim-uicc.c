/* SPDX-License-Identifier: GPL-2.0-or-later */
/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */

#include <config.h>
#include <string.h>
#include "mm-base-sim.h"
#include "mm-sim-uicc.h"
#include "mm-auth-provider.h"
#include "mm-log-object.h"
#include "mm-iface-op-lock.h"
#include "mm-iface-modem.h"

struct _MMUiccService {
    MMBaseSim      *sim;
    MmGdbusSimUicc *iface;
    GList          *channels;
    GCancellable   *card;
    gboolean        resetting;
    gulong          active_id;
};

typedef struct {
    MMUiccService         *service;
    GWeakRef               sim;
    MmGdbusUiccChannel    *iface;
    GDBusMethodInvocation *invocation;
    GDBusConnection       *connection;
    gchar                 *owner;
    gchar                 *path;
    guint                  watch;
    guint                  timeout;
    guint                  timeout_id;
    guint                  number;
    gboolean               busy;
    gboolean               abandoned;
} Channel;

typedef struct {
    MMBaseSim             *sim;
    MmGdbusSimUicc        *iface;
    GDBusMethodInvocation *invocation;
    GBytes                *aid;
    GCancellable          *card;
    guint8                 p2;
    guint                  timeout;
} OpenRequest;

static void close_channel (Channel *channel);

static void
command_free (MMUiccCommand *cmd)
{
    g_clear_pointer (&cmd->data, g_bytes_unref);
    g_clear_pointer (&cmd->response, g_bytes_unref);
    g_free (cmd);
}

typedef struct {
    GTask *command;
    MMUiccDispatch dispatch;
} AidRequest;

static void
usim_aid_ready (MMBaseSim *sim, GAsyncResult *res, gpointer user_data)
{
    g_autofree AidRequest *req = user_data;
    g_autoptr(GTask) task = req->command;
    MMUiccCommand *cmd = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) aid = g_task_propagate_pointer (G_TASK (res), &error);

    if (!aid) {
        g_task_return_error (task, g_steal_pointer (&error));
        return;
    }
    if (!mm_uicc_is_usim_aid (g_bytes_get_data (aid, NULL), g_bytes_get_size (aid))) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED, "Active application is not a USIM");
        return;
    }
    g_bytes_unref (cmd->data);
    cmd->data = g_steal_pointer (&aid);
    req->dispatch (sim, task);
}

gboolean
mm_sim_uicc_resolve_usim (MMBaseSim *sim, GTask *task, MMUiccDispatch dispatch)
{
    MMUiccCommand *cmd = g_task_get_task_data (task);
    g_autoptr(GTask) lookup = NULL;
    AidRequest *req;

    if (cmd->operation != MM_UICC_OPEN || g_bytes_get_size (cmd->data))
        return FALSE;
    req = g_new0 (AidRequest, 1);
    req->command = g_object_ref (task);
    req->dispatch = dispatch;
    lookup = g_task_new (sim, g_task_get_cancellable (task), (GAsyncReadyCallback) usim_aid_ready, req);
    MM_BASE_SIM_GET_CLASS (sim)->uicc_load_usim_aid (sim, lookup);
    return TRUE;
}

static void
run_command (MMUiccService *service, MMUiccOperation op, guint number, guint8 p2, GBytes *data,
             GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(GTask) task = NULL;
    MMUiccCommand *cmd;

    task = g_task_new (service->sim, service->card, callback, user_data);
    cmd = g_new0 (MMUiccCommand, 1);
    cmd->operation = op;
    cmd->channel = number;
    cmd->p2 = p2;
    cmd->data = data ? g_bytes_ref (data) : NULL;
    g_task_set_task_data (task, cmd, (GDestroyNotify) command_free);
    MM_BASE_SIM_GET_CLASS (service->sim)->uicc_command (service->sim, task);
}

static void
unexport (GDBusInterfaceSkeleton *iface)
{
    if (g_dbus_interface_skeleton_get_object_path (iface))
        g_dbus_interface_skeleton_unexport (iface);
}

static void
channel_free (Channel *channel)
{
    g_assert (!channel->busy);
    g_clear_handle_id (&channel->timeout_id, g_source_remove);
    if (channel->service)
        channel->service->channels = g_list_remove (channel->service->channels, channel);
    if (channel->watch)
        g_bus_unwatch_name (channel->watch);
    unexport (G_DBUS_INTERFACE_SKELETON (channel->iface));
    g_object_unref (channel->iface);
    g_clear_object (&channel->invocation);
    g_object_unref (channel->connection);
    g_weak_ref_clear (&channel->sim);
    g_free (channel->path);
    g_free (channel->owner);
    g_free (channel);
}

static void
abandon (Channel *channel)
{
    g_clear_handle_id (&channel->timeout_id, g_source_remove);
    channel->abandoned = TRUE;
    unexport (G_DBUS_INTERFACE_SKELETON (channel->iface));
    if (!channel->busy)
        close_channel (channel);
}

static gboolean
channel_timeout (Channel *channel)
{
    channel->timeout_id = 0;
    abandon (channel);
    return G_SOURCE_REMOVE;
}

static void
start_channel_timeout (Channel *channel)
{
    g_assert (!channel->timeout_id);
    channel->timeout_id = g_timeout_add_seconds (channel->timeout, (GSourceFunc) channel_timeout, channel);
}

static void
owner_vanished (GDBusConnection *connection, const gchar *name, Channel *channel)
{
    abandon (channel);
}

static void
close_ready (MMBaseSim *sim, GAsyncResult *res, Channel *channel)
{
    g_autoptr(GError) error = NULL;

    channel->busy = FALSE;
    if (!g_task_propagate_boolean (G_TASK (res), &error)) {
        if (channel->invocation) {
            g_dbus_method_invocation_return_gerror (channel->invocation, error);
            g_clear_object (&channel->invocation);
            if (!channel->abandoned) {
                start_channel_timeout (channel);
                return; /* The owner can retry a failed explicit close. */
            }
        } else
            mm_obj_warn (sim, "couldn't release UICC channel %u: %s", channel->number, error->message);
        if (channel->service && channel->abandoned)
            mm_sim_uicc_at_forget_channels (sim, channel->service->card, channel->number);
    } else if (channel->invocation)
        mm_gdbus_uicc_channel_complete_close (channel->iface, channel->invocation);
    channel_free (channel);
}

static void
close_channel (Channel *channel)
{
    g_autoptr(MMBaseSim) sim = g_weak_ref_get (&channel->sim);

    if (!sim || !channel->number || !channel->service ||
        !mm_gdbus_sim_get_active (MM_GDBUS_SIM (sim))) {
        channel_free (channel);
        return;
    }
    g_clear_handle_id (&channel->timeout_id, g_source_remove);
    channel->busy = TRUE;
    run_command (channel->service, MM_UICC_CLOSE, channel->number, 0, NULL,
                 (GAsyncReadyCallback) close_ready, channel);
}

static gboolean
begin_channel_call (Channel *channel, GDBusMethodInvocation *invocation)
{
    if (!g_str_equal (channel->owner, g_dbus_method_invocation_get_sender (invocation)))
        g_dbus_method_invocation_return_error_literal (invocation, MM_CORE_ERROR, MM_CORE_ERROR_UNAUTHORIZED,
                                                      "UICC channel belongs to another D-Bus connection");
    else if (channel->busy)
        g_dbus_method_invocation_return_error_literal (invocation, MM_CORE_ERROR, MM_CORE_ERROR_IN_PROGRESS,
                                                      "Another UICC channel operation is in progress");
    else
        return TRUE;
    return FALSE;
}

static gboolean
handle_close (MmGdbusUiccChannel *iface, GDBusMethodInvocation *invocation, Channel *channel)
{
    if (begin_channel_call (channel, invocation)) {
        channel->invocation = g_object_ref (invocation);
        close_channel (channel);
    }
    return TRUE;
}

static void
send_ready (MMBaseSim *sim, GAsyncResult *res, Channel *channel)
{
    MMUiccCommand *cmd = g_task_get_task_data (G_TASK (res));
    g_autoptr(GError) error = NULL;

    if (!g_task_propagate_boolean (G_TASK (res), &error))
        g_dbus_method_invocation_return_gerror (channel->invocation, error);
    else
        mm_gdbus_uicc_channel_complete_send_apdu (channel->iface, channel->invocation,
            g_variant_new_from_bytes (G_VARIANT_TYPE_BYTESTRING, cmd->response, TRUE));
    g_clear_object (&channel->invocation);
    channel->busy = FALSE;
    if (channel->abandoned)
        close_channel (channel);
    else
        start_channel_timeout (channel);
}

static gboolean
handle_send (MmGdbusUiccChannel *iface, GDBusMethodInvocation *invocation, GVariant *command, Channel *channel)
{
    g_autoptr(GBytes) bytes = NULL;
    g_autoptr(GError) error = NULL;

    if (!begin_channel_call (channel, invocation))
        return TRUE;
    bytes = g_variant_get_data_as_bytes (command);
    if (!mm_uicc_validate_apdu (bytes, channel->number, &error)) {
        g_dbus_method_invocation_return_gerror (invocation, error);
        return TRUE;
    }
    channel->invocation = g_object_ref (invocation);
    g_clear_handle_id (&channel->timeout_id, g_source_remove);
    channel->busy = TRUE;
    run_command (channel->service, MM_UICC_SEND, channel->number, 0, bytes,
                 (GAsyncReadyCallback) send_ready, channel);
    return TRUE;
}

static void
open_ready (MMBaseSim *sim, GAsyncResult *res, Channel *channel)
{
    MMUiccCommand *cmd = g_task_get_task_data (G_TASK (res));
    g_autoptr(GError) error = NULL;

    const guint8 *response;
    gsize size;

    channel->busy = FALSE;
    if (cmd->channel > 0 && cmd->channel <= 19)
        channel->number = cmd->channel;
    if (!g_task_propagate_boolean (G_TASK (res), &error))
        goto fail;
    if (!channel->number || !cmd->response || g_bytes_get_size (cmd->response) < 2) {
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Invalid logical channel response");
        goto fail;
    }
    response = g_bytes_get_data (cmd->response, &size);
    if (!mm_uicc_status_success (response[size - 2], response[size - 1]) &&
        response[size - 2] != 0x61 && response[size - 2] != 0x9f) {
        g_set_error (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                     "SELECT application returned %02X%02X", response[size - 2], response[size - 1]);
        goto fail;
    }
    if (channel->abandoned) {
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_ABORTED, "UICC channel owner or SIM disappeared");
        goto fail;
    }
    mm_gdbus_uicc_channel_set_session_id (channel->iface, channel->number);
    if (!g_dbus_interface_skeleton_export (G_DBUS_INTERFACE_SKELETON (channel->iface),
                                           channel->connection, channel->path, &error))
        goto fail;
    mm_gdbus_sim_uicc_complete_open_channel (channel->service->iface, channel->invocation,
        channel->path, channel->number, g_variant_new_from_bytes (G_VARIANT_TYPE_BYTESTRING, cmd->response, TRUE));
    start_channel_timeout (channel);
    g_clear_object (&channel->invocation);
    return;

fail:
    g_dbus_method_invocation_return_gerror (channel->invocation, error);
    g_clear_object (&channel->invocation);
    abandon (channel);
}

static void
open_authorized (MMAuthProvider *auth, GAsyncResult *res, OpenRequest *request)
{
    static guint64 next_channel;
    g_autoptr(GError) error = NULL;
    MMUiccService *service;
    Channel *channel;

    service = g_object_get_data (G_OBJECT (request->iface), "uicc-service");
    if (!mm_auth_provider_authorize_finish (auth, res, &error))
        goto out;
    if (!service || g_cancellable_is_cancelled (request->card) ||
        !mm_gdbus_sim_get_active (MM_GDBUS_SIM (request->sim))) {
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE, "SIM is no longer active");
        goto out;
    }
    if (service->resetting) {
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_IN_PROGRESS, "UICC reset in progress");
        goto out;
    }
    if (g_list_length (service->channels) >= 19) {
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_TOO_MANY, "No more logical channels");
        goto out;
    }

    channel = g_new0 (Channel, 1);
    channel->service = service;
    channel->timeout = request->timeout;
    service->channels = g_list_prepend (service->channels, channel);
    g_weak_ref_init (&channel->sim, request->sim);
    channel->iface = mm_gdbus_uicc_channel_skeleton_new ();
    channel->connection = g_object_ref (g_dbus_method_invocation_get_connection (request->invocation));
    channel->owner = g_strdup (g_dbus_method_invocation_get_sender (request->invocation));
    channel->path = g_strdup_printf ("%s/Channel/%" G_GUINT64_FORMAT, mm_base_sim_get_path (request->sim), ++next_channel);
    channel->watch = g_bus_watch_name_on_connection (channel->connection, channel->owner,
        G_BUS_NAME_WATCHER_FLAGS_NONE, NULL, (GBusNameVanishedCallback) owner_vanished, channel, NULL);
    g_signal_connect (channel->iface, "handle-send-apdu", G_CALLBACK (handle_send), channel);
    g_signal_connect (channel->iface, "handle-close", G_CALLBACK (handle_close), channel);
    channel->invocation = g_object_ref (request->invocation);
    channel->busy = TRUE;
    run_command (service, MM_UICC_OPEN, 0, request->p2, request->aid,
                 (GAsyncReadyCallback) open_ready, channel);
out:
    if (error)
        g_dbus_method_invocation_return_gerror (request->invocation, error);
    g_object_unref (request->sim);
    g_object_unref (request->iface);
    g_object_unref (request->invocation);
    g_bytes_unref (request->aid);
    g_object_unref (request->card);
    g_free (request);
}

static gboolean
handle_open (MmGdbusSimUicc *iface, GDBusMethodInvocation *invocation, GVariant *aid, guint8 p2,
             guint timeout, MMUiccService *service)
{
    OpenRequest *request;

    if ((g_variant_get_size (aid) && g_variant_get_size (aid) < 5) || g_variant_get_size (aid) > 16 ||
        (p2 != 0x00 && p2 != 0x04 && p2 != 0x0c)) {
        g_dbus_method_invocation_return_error_literal (invocation, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS,
                                                      "Invalid application identifier or SELECT P2");
        return TRUE;
    }
    request = g_new0 (OpenRequest, 1);
    request->sim = g_object_ref (service->sim);
    request->card = g_object_ref (service->card);
    request->iface = g_object_ref (iface);
    request->invocation = g_object_ref (invocation);
    request->aid = g_variant_get_data_as_bytes (aid);
    request->p2 = p2;
    request->timeout = timeout ? timeout : 60;
    mm_auth_provider_authorize (mm_auth_provider_get (), invocation, MM_AUTHORIZATION_UICC, request->card,
                                (GAsyncReadyCallback) open_authorized, request);
    return TRUE;
}

static void
discard_channels (MMUiccService *service)
{
    mm_sim_uicc_at_forget_channels (service->sim, service->card, 0);
    while (service->channels) {
        Channel *channel = service->channels->data;

        service->channels = g_list_delete_link (service->channels, service->channels);
        /* The old slot is gone. Never send a close to a replacement card. */
        channel->service = NULL;
        abandon (channel);
    }
}

static void
active_changed (MMBaseSim *sim, GParamSpec *pspec, MMUiccService *service)
{
    if (!mm_gdbus_sim_get_active (MM_GDBUS_SIM (sim))) {
        g_cancellable_cancel (service->card);
        discard_channels (service);
    } else if (g_cancellable_is_cancelled (service->card)) {
        service->resetting = FALSE;
        g_object_unref (service->card);
        service->card = g_cancellable_new ();
    }
}

typedef struct {
    MMUiccControl control;
    MMBaseModem *modem;
    MMBaseSim *sim;
    MmGdbusSimUicc *iface;
    GCancellable *card;
    GDBusMethodInvocation *invocation;
    gssize lock;
} ControlRequest;

static void
control_request_free (ControlRequest *req)
{
    if (req->lock >= 0)
        mm_iface_op_lock_unlock (MM_IFACE_OP_LOCK (req->modem), req->lock);
    g_object_unref (req->modem);
    g_object_unref (req->sim);
    g_object_unref (req->iface);
    g_object_unref (req->card);
    g_object_unref (req->invocation);
    g_clear_pointer (&req->control.argument, g_variant_unref);
    g_free (req);
}

static void
control_ready (MMBaseSim *sim, GAsyncResult *res, ControlRequest *req)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) result = g_task_propagate_pointer (G_TASK (res), &error);
    MMUiccService *service = g_object_get_data (G_OBJECT (req->iface), "uicc-service");

    if (req->control.operation == MM_UICC_SET_PASSTHROUGH && service && service->card == req->card)
        service->resetting = FALSE;
    if (result)
        g_dbus_method_invocation_return_value (req->invocation, result);
    else
        g_dbus_method_invocation_return_gerror (req->invocation, error);
    control_request_free (req);
}

static void
control_authorized (MMIfaceOpLock *modem, GAsyncResult *res, ControlRequest *req)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GTask) task = NULL;
    MMUiccService *service = g_object_get_data (G_OBJECT (req->iface), "uicc-service");

    req->lock = mm_iface_op_lock_authorize_and_lock_finish (modem, res, &error);
    if (req->lock < 0)
        goto fail;
    if (!service || g_cancellable_is_cancelled (req->card) || !mm_gdbus_sim_get_active (MM_GDBUS_SIM (req->sim))) {
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE, "SIM is no longer active");
        goto fail;
    }
    if (!(MM_BASE_SIM_GET_CLASS (req->sim)->uicc_control_mask & MM_UICC_CONTROL_MASK (req->control.operation))) {
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED, "UICC control unsupported by this modem");
        goto fail;
    }
    if (req->control.operation == MM_UICC_SET_PASSTHROUGH) {
        MMModemState state;

        g_object_get (modem, MM_IFACE_MODEM_STATE, &state, NULL);
        if (state != MM_MODEM_STATE_DISABLED || service->channels) {
            g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "Changing UICC passthrough requires a disabled modem and closed logical channels");
            goto fail;
        }
        service->resetting = TRUE;
    }
    task = g_task_new (req->sim, req->card, (GAsyncReadyCallback) control_ready, req);
    g_task_set_task_data (task, &req->control, NULL);
    MM_BASE_SIM_GET_CLASS (req->sim)->uicc_control (req->sim, task);
    return;
fail:
    g_dbus_method_invocation_return_gerror (req->invocation, error);
    control_request_free (req);
}

static gboolean
start_control (MMUiccService *service, GDBusMethodInvocation *invocation, MMUiccControlOperation operation, GVariant *arg)
{
    ControlRequest *req = g_new0 (ControlRequest, 1);

    req->control.operation = operation;
    req->control.argument = arg ? g_variant_ref_sink (arg) : NULL;
    req->iface = g_object_ref (service->iface);
    req->sim = g_object_ref (service->sim);
    req->card = g_object_ref (service->card);
    req->invocation = g_object_ref (invocation);
    g_object_get (service->sim, MM_BASE_SIM_MODEM, &req->modem, NULL);
    req->lock = -1;
    mm_iface_op_lock_authorize_and_lock (MM_IFACE_OP_LOCK (req->modem), invocation, MM_AUTHORIZATION_UICC,
                                         MM_OPERATION_PRIORITY_DEFAULT, g_dbus_method_invocation_get_method_name (invocation),
                                         (GAsyncReadyCallback) control_authorized, req);
    return TRUE;
}

static gboolean
handle_get_atr (MmGdbusSimUicc *iface, GDBusMethodInvocation *invocation, MMUiccService *service)
{
    return start_control (service, invocation, MM_UICC_GET_ATR, NULL);
}

static gboolean
handle_get_capabilities (MmGdbusSimUicc *iface, GDBusMethodInvocation *invocation, MMUiccService *service)
{
    return start_control (service, invocation, MM_UICC_GET_CAPABILITIES, NULL);
}

static gboolean
handle_set_capabilities (MmGdbusSimUicc *iface, GDBusMethodInvocation *invocation, GVariant *caps, MMUiccService *service)
{
    return start_control (service, invocation, MM_UICC_SET_CAPABILITIES, caps);
}

static gboolean
handle_get_passthrough (MmGdbusSimUicc *iface, GDBusMethodInvocation *invocation, MMUiccService *service)
{
    return start_control (service, invocation, MM_UICC_GET_PASSTHROUGH, NULL);
}

static gboolean
handle_set_passthrough (MmGdbusSimUicc *iface, GDBusMethodInvocation *invocation, gboolean enabled, MMUiccService *service)
{
    return start_control (service, invocation, MM_UICC_SET_PASSTHROUGH, g_variant_new_boolean (enabled));
}

MMUiccService *
mm_sim_uicc_export (MMBaseSim *sim, GDBusConnection *connection, const gchar *path)
{
    MMUiccService *service = g_new0 (MMUiccService, 1);
    g_autoptr(GError) error = NULL;

    service->sim = sim;
    service->card = g_cancellable_new ();
    service->iface = mm_gdbus_sim_uicc_skeleton_new ();
    g_object_set_data (G_OBJECT (service->iface), "uicc-service", service);
    g_signal_connect (service->iface, "handle-open-channel", G_CALLBACK (handle_open), service);
    g_signal_connect (service->iface, "handle-get-atr", G_CALLBACK (handle_get_atr), service);
    g_signal_connect (service->iface, "handle-get-terminal-capabilities", G_CALLBACK (handle_get_capabilities), service);
    g_signal_connect (service->iface, "handle-set-terminal-capabilities", G_CALLBACK (handle_set_capabilities), service);
    g_signal_connect (service->iface, "handle-get-pass-through", G_CALLBACK (handle_get_passthrough), service);
    g_signal_connect (service->iface, "handle-set-pass-through", G_CALLBACK (handle_set_passthrough), service);
    if (!g_dbus_interface_skeleton_export (G_DBUS_INTERFACE_SKELETON (service->iface), connection, path, &error)) {
        mm_obj_warn (sim, "couldn't export UICC interface: %s", error->message);
        mm_sim_uicc_unexport (service);
        return NULL;
    }
    service->active_id = g_signal_connect (sim, "notify::active", G_CALLBACK (active_changed), service);
    return service;
}

void
mm_sim_uicc_unexport (MMUiccService *service)
{
    g_object_set_data (G_OBJECT (service->iface), "uicc-service", NULL);
    if (service->active_id)
        g_signal_handler_disconnect (service->sim, service->active_id);
    unexport (G_DBUS_INTERFACE_SKELETON (service->iface));
    g_cancellable_cancel (service->card);
    discard_channels (service);
    g_object_unref (service->card);
    g_signal_handlers_disconnect_by_data (service->iface, service);
    g_object_unref (service->iface);
    g_free (service);
}
