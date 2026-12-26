/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */

#include <config.h>
#include "mm-sim.h"
#include "mm-errors-types.h"

#define UICC_IFACE    "org.freedesktop.ModemManager1.Sim.Uicc"
#define CHANNEL_IFACE "org.freedesktop.ModemManager1.UiccChannel"

/**
 * SECTION:mm-uicc-channel
 * @title: MMUiccChannel
 * @short_description: A logical channel to a UICC application
 *
 * A channel is bound to the bus connection and daemon instance that opened
 * it. Release it with mm_uicc_channel_close() when finished. Dropping the
 * last reference also requests a best-effort close.
 */

struct _MMUiccChannel {
    GObject parent;
    GDBusConnection *connection;
    gchar *owner;
    gchar *path;
    guint8 session_id;
    gint timeout;
    gint closed;
};

G_DEFINE_TYPE (MMUiccChannel, mm_uicc_channel, G_TYPE_OBJECT)

static void
finalize (GObject *object)
{
    MMUiccChannel *self = MM_UICC_CHANNEL (object);

    if (!g_atomic_int_get (&self->closed) && self->connection && !g_dbus_connection_is_closed (self->connection))
        g_dbus_connection_call (self->connection, self->owner, self->path, CHANNEL_IFACE, "Close",
                                NULL, NULL, G_DBUS_CALL_FLAGS_NONE, self->timeout, NULL, NULL, NULL);
    g_clear_object (&self->connection);
    g_free (self->owner);
    g_free (self->path);
    G_OBJECT_CLASS (mm_uicc_channel_parent_class)->finalize (object);
}

static void
mm_uicc_channel_class_init (MMUiccChannelClass *klass)
{
    G_OBJECT_CLASS (klass)->finalize = finalize;
}

static void
mm_uicc_channel_init (MMUiccChannel *self)
{
}

/**
 * mm_uicc_channel_get_path:
 * @self: a #MMUiccChannel
 *
 * Returns: (transfer none): the D-Bus object path.
 *
 * Since: 1.26
 */
const gchar *
mm_uicc_channel_get_path (MMUiccChannel *self)
{
    g_return_val_if_fail (MM_IS_UICC_CHANNEL (self), NULL);
    return self->path;
}

/**
 * mm_uicc_channel_get_session_id:
 * @self: a #MMUiccChannel
 *
 * Returns: the logical channel number allocated by the card (1 to 19).
 *
 * Since: 1.26
 */
guint8
mm_uicc_channel_get_session_id (MMUiccChannel *self)
{
    g_return_val_if_fail (MM_IS_UICC_CHANNEL (self), 0);
    return self->session_id;
}

static GVariant *
bytes_variant (GBytes *bytes)
{
    return g_variant_new_from_bytes (G_VARIANT_TYPE ("ay"), bytes, TRUE);
}

static GBytes *
reply_bytes (GVariant *reply, guint index)
{
    g_autoptr(GVariant) bytes = g_variant_get_child_value (reply, index);
    return g_variant_get_data_as_bytes (bytes);
}

static MMUiccChannel *
new_channel (MMSim *sim, const gchar *owner, GVariant *reply)
{
    MMUiccChannel *channel = g_object_new (MM_TYPE_UICC_CHANNEL, NULL);

    channel->connection = g_object_ref (g_dbus_proxy_get_connection (G_DBUS_PROXY (sim)));
    channel->owner = g_strdup (owner);
    channel->timeout = g_dbus_proxy_get_default_timeout (G_DBUS_PROXY (sim));
    g_variant_get_child (reply, 0, "o", &channel->path);
    g_variant_get_child (reply, 1, "y", &channel->session_id);
    return channel;
}

static void
open_ready (GDBusConnection *connection, GAsyncResult *res, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (connection, res, &error);
    MMUiccChannel *channel;

    if (!reply) {
        g_task_return_error (task, g_steal_pointer (&error));
        return;
    }
    channel = new_channel (g_task_get_source_object (task), g_task_get_task_data (task), reply);
    g_task_set_task_data (task, reply_bytes (reply, 2), (GDestroyNotify) g_bytes_unref);
    g_task_return_pointer (task, channel, g_object_unref);
}

/**
 * mm_sim_open_uicc_channel:
 * @self: a #MMSim
 * @aid: application identifier as binary bytes, or empty to resolve the USIM
 * @p2: SELECT response template (0x00, 0x04 or 0x0c)
 * @timeout: channel inactivity timeout in seconds, or zero for the default of 60 seconds
 * @cancellable: (nullable): a #GCancellable
 * @callback: a #GAsyncReadyCallback
 * @user_data: User data to pass to @callback.
 *
 * Opens a logical channel and selects the application. Finish with
 * mm_sim_open_uicc_channel_finish().
 *
 * Since: 1.26
 */
void
mm_sim_open_uicc_channel (MMSim *self, GBytes *aid, guint8 p2, guint timeout, GCancellable *cancellable,
                          GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(GTask) task = NULL;
    gchar *owner;

    g_return_if_fail (MM_IS_SIM (self) && aid);
    task = g_task_new (self, cancellable, callback, user_data);
    if (g_task_return_error_if_cancelled (task))
        return;
    owner = g_dbus_proxy_get_name_owner (G_DBUS_PROXY (self));
    if (!owner) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE, "ModemManager is unavailable");
        return;
    }
    g_task_set_task_data (task, owner, g_free);
    g_dbus_connection_call (g_dbus_proxy_get_connection (G_DBUS_PROXY (self)), owner,
                            mm_sim_get_path (self), UICC_IFACE, "OpenChannel",
                            g_variant_new ("(@ayyu)", bytes_variant (aid), p2, timeout), G_VARIANT_TYPE ("(oyay)"),
                            G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION,
                            g_dbus_proxy_get_default_timeout (G_DBUS_PROXY (self)), cancellable,
                            (GAsyncReadyCallback) open_ready, g_object_ref (task));
}

/**
 * mm_sim_open_uicc_channel_finish:
 * @self: a #MMSim
 * @res: the #GAsyncResult
 * @response: (out) (optional) (transfer full): SELECT response including SW1 and SW2
 * @error: return location for an error
 *
 * Returns: (transfer full): the new logical channel, or %NULL on error.
 *
 * Since: 1.26
 */
MMUiccChannel *
mm_sim_open_uicc_channel_finish (MMSim *self, GAsyncResult *res, GBytes **response, GError **error)
{
    MMUiccChannel *channel;

    g_return_val_if_fail (g_task_is_valid (res, self), NULL);
    channel = g_task_propagate_pointer (G_TASK (res), error);
    if (channel && response)
        *response = g_bytes_ref (g_task_get_task_data (G_TASK (res)));
    return channel;
}

/**
 * mm_sim_open_uicc_channel_sync:
 * @self: a #MMSim
 * @aid: application identifier as binary bytes, or empty to resolve the USIM
 * @p2: SELECT response template (0x00, 0x04 or 0x0c)
 * @timeout: channel inactivity timeout in seconds, or zero for the default of 60 seconds
 * @response: (out) (optional) (transfer full): SELECT response including SW1 and SW2
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for an error
 *
 * Returns: (transfer full): the new logical channel, or %NULL on error.
 *
 * Since: 1.26
 */
MMUiccChannel *
mm_sim_open_uicc_channel_sync (MMSim *self, GBytes *aid, guint8 p2, guint timeout, GBytes **response,
                               GCancellable *cancellable, GError **error)
{
    g_autofree gchar *owner = NULL;
    g_autoptr(GVariant) reply = NULL;
    g_autoptr(MMUiccChannel) channel = NULL;

    g_return_val_if_fail (MM_IS_SIM (self) && aid, NULL);
    if (g_cancellable_set_error_if_cancelled (cancellable, error))
        return NULL;
    owner = g_dbus_proxy_get_name_owner (G_DBUS_PROXY (self));
    if (!owner) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE, "ModemManager is unavailable");
        return NULL;
    }
    reply = g_dbus_connection_call_sync (g_dbus_proxy_get_connection (G_DBUS_PROXY (self)), owner,
                                         mm_sim_get_path (self), UICC_IFACE, "OpenChannel",
                                         g_variant_new ("(@ayyu)", bytes_variant (aid), p2, timeout), G_VARIANT_TYPE ("(oyay)"),
                                         G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION,
                                         g_dbus_proxy_get_default_timeout (G_DBUS_PROXY (self)), cancellable, error);
    if (!reply)
        return NULL;
    channel = new_channel (self, owner, reply);
    if (g_cancellable_set_error_if_cancelled (cancellable, error))
        return NULL;
    if (response)
        *response = reply_bytes (reply, 2);
    return g_steal_pointer (&channel);
}

static void
channel_call_ready (GDBusConnection *connection, GAsyncResult *res, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (connection, res, &error);

    if (!reply)
        g_task_return_error (task, g_steal_pointer (&error));
    else if (g_variant_n_children (reply))
        g_task_return_pointer (task, reply_bytes (reply, 0), (GDestroyNotify) g_bytes_unref);
    else {
        MMUiccChannel *self = g_task_get_source_object (task);
        g_atomic_int_set (&self->closed, TRUE);
        g_task_return_boolean (task, TRUE);
    }
}

/**
 * mm_uicc_channel_send_apdu:
 * @self: a #MMUiccChannel
 * @command: complete APDU with a class byte encoded for channel zero
 * @cancellable: (nullable): a #GCancellable
 * @callback: a #GAsyncReadyCallback
 * @user_data: User data to pass to @callback.
 *
 * Since: 1.26
 */
void
mm_uicc_channel_send_apdu (MMUiccChannel *self, GBytes *command, GCancellable *cancellable,
                           GAsyncReadyCallback callback, gpointer user_data)
{
    g_return_if_fail (MM_IS_UICC_CHANNEL (self) && command);
    g_dbus_connection_call (self->connection, self->owner, self->path, CHANNEL_IFACE, "SendApdu",
                            g_variant_new ("(@ay)", bytes_variant (command)), G_VARIANT_TYPE ("(ay)"),
                            G_DBUS_CALL_FLAGS_NONE, self->timeout, cancellable, (GAsyncReadyCallback) channel_call_ready,
                            g_task_new (self, cancellable, callback, user_data));
}

/**
 * mm_uicc_channel_send_apdu_finish:
 * @self: a #MMUiccChannel
 * @res: the #GAsyncResult
 * @error: return location for an error
 *
 * Returns: (transfer full): response bytes including the two card status bytes.
 *
 * Since: 1.26
 */
GBytes *
mm_uicc_channel_send_apdu_finish (MMUiccChannel *self, GAsyncResult *res, GError **error)
{
    g_return_val_if_fail (g_task_is_valid (res, self), NULL);
    return g_task_propagate_pointer (G_TASK (res), error);
}

/**
 * mm_uicc_channel_send_apdu_sync:
 * @self: a #MMUiccChannel
 * @command: complete APDU with a class byte encoded for channel zero
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for an error
 *
 * Returns: (transfer full): response bytes including the two card status bytes.
 *
 * Since: 1.26
 */
GBytes *
mm_uicc_channel_send_apdu_sync (MMUiccChannel *self, GBytes *command, GCancellable *cancellable, GError **error)
{
    g_autoptr(GVariant) reply = NULL;

    g_return_val_if_fail (MM_IS_UICC_CHANNEL (self) && command, NULL);
    reply = g_dbus_connection_call_sync (self->connection, self->owner, self->path, CHANNEL_IFACE, "SendApdu",
                                         g_variant_new ("(@ay)", bytes_variant (command)), G_VARIANT_TYPE ("(ay)"),
                                         G_DBUS_CALL_FLAGS_NONE, self->timeout, cancellable, error);
    return reply ? reply_bytes (reply, 0) : NULL;
}

/**
 * mm_uicc_channel_close:
 * @self: a #MMUiccChannel
 * @cancellable: (nullable): a #GCancellable
 * @callback: a #GAsyncReadyCallback
 * @user_data: User data to pass to @callback.
 *
 * Since: 1.26
 */
void
mm_uicc_channel_close (MMUiccChannel *self, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
    g_return_if_fail (MM_IS_UICC_CHANNEL (self));
    g_dbus_connection_call (self->connection, self->owner, self->path, CHANNEL_IFACE, "Close", NULL,
                            G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_NONE, self->timeout, cancellable,
                            (GAsyncReadyCallback) channel_call_ready, g_task_new (self, cancellable, callback, user_data));
}

/**
 * mm_uicc_channel_close_finish:
 * @self: a #MMUiccChannel
 * @res: the #GAsyncResult
 * @error: return location for an error
 *
 * Returns: %TRUE on success.
 *
 * Since: 1.26
 */
gboolean
mm_uicc_channel_close_finish (MMUiccChannel *self, GAsyncResult *res, GError **error)
{
    g_return_val_if_fail (g_task_is_valid (res, self), FALSE);
    return g_task_propagate_boolean (G_TASK (res), error);
}

/**
 * mm_uicc_channel_close_sync:
 * @self: a #MMUiccChannel
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for an error
 *
 * Returns: %TRUE on success.
 *
 * Since: 1.26
 */
gboolean
mm_uicc_channel_close_sync (MMUiccChannel *self, GCancellable *cancellable, GError **error)
{
    g_autoptr(GVariant) reply = NULL;

    g_return_val_if_fail (MM_IS_UICC_CHANNEL (self), FALSE);
    reply = g_dbus_connection_call_sync (self->connection, self->owner, self->path, CHANNEL_IFACE, "Close", NULL,
                                         G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_NONE, self->timeout, cancellable, error);
    if (reply)
        g_atomic_int_set (&self->closed, TRUE);
    return !!reply;
}
