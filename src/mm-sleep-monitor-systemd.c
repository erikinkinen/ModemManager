/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 *
 * (C) Copyright 2012 Red Hat, Inc.
 * Author: Matthias Clasen <mclasen@redhat.com>
 */

#include "config.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <glib/gi18n.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>

#include "mm-log-object.h"
#include "mm-utils.h"
#include "mm-sleep-monitor.h"
#include "mm-sleep-context.h"

#define SD_NAME              "org.freedesktop.login1"
#define SD_PATH              "/org/freedesktop/login1"
#define SD_INTERFACE         "org.freedesktop.login1.Manager"

typedef struct {
    MMSleepMonitor *monitor;
    GCancellable   *cancellable;
    gboolean        retry;
} CallRequest;

struct _MMSleepMonitor {
    GObject parent_instance;

    GDBusProxy     *sd_proxy;
    gint            inhibit_fd;
    MMSleepContext *sleep_ctx;
    guint           sleep_done_id;

    /* Independent of the delay inhibitor used for PrepareForSleep. */
    guint           active_call_lists;
    gint            call_fd;
    CallRequest    *call_request;
    guint           call_retry_id;
};

struct _MMSleepMonitorClass {
    GObjectClass parent_class;

    void (*sleeping) (MMSleepMonitor *monitor, MMSleepContext *ctx);
    void (*resuming) (MMSleepMonitor *monitor);
};


enum {
    SLEEPING,
    RESUMING,
    LAST_SIGNAL,
};

static guint signals[LAST_SIGNAL] = {0};

static void log_object_iface_init (MMLogObjectInterface *iface);

G_DEFINE_TYPE_EXTENDED (MMSleepMonitor, mm_sleep_monitor, G_TYPE_OBJECT, 0,
                        G_IMPLEMENT_INTERFACE (MM_TYPE_LOG_OBJECT, log_object_iface_init))

/*****************************************************************************/

static gchar *
log_object_build_id (MMLogObject *_self)
{
    return g_strdup ("sleep-monitor-systemd");
}

/********************************************************************/

static gboolean
drop_inhibitor (MMSleepMonitor *self)
{
    if (self->inhibit_fd >= 0) {
        mm_obj_dbg (self, "dropping systemd sleep inhibitor");
        close (self->inhibit_fd);
        self->inhibit_fd = -1;
        return TRUE;
    }
    return FALSE;
}

static void
inhibit_done (GObject      *source,
              GAsyncResult *result,
              gpointer      user_data)
{
    GDBusProxy *sd_proxy = G_DBUS_PROXY (source);
    MMSleepMonitor *self = user_data;
    GError *error = NULL;
    GVariant *res;
    GUnixFDList *fd_list;

    res = g_dbus_proxy_call_with_unix_fd_list_finish (sd_proxy, &fd_list, result, &error);
    if (!res) {
        mm_obj_warn (self, "inhibit failed: %s", error->message);
        g_error_free (error);
    } else {
        if (!fd_list || g_unix_fd_list_get_length (fd_list) != 1)
            mm_obj_warn (self, "didn't get a single fd back");

        self->inhibit_fd = g_unix_fd_list_get (fd_list, 0, NULL);

        mm_obj_dbg (self, "inhibitor fd is %d", self->inhibit_fd);
        g_object_unref (fd_list);
        g_variant_unref (res);
    }
}

static void
take_inhibitor (MMSleepMonitor *self)
{
    if (self->inhibit_fd != -1) {
        // logind didn't send us a `PrepareForSleep(true)` so we didn't drop our previous inhibitor.
        // Just reuse it.
        mm_obj_warn (self, "logind did not send sleep notification! Taking over existing inhibitor.");
        return;
    }

    mm_obj_dbg (self, "taking systemd sleep inhibitor");
    g_dbus_proxy_call_with_unix_fd_list (self->sd_proxy,
                                         "Inhibit",
                                         g_variant_new ("(ssss)",
                                                        "sleep",
                                                        "ModemManager",
                                                        _("ModemManager needs to reset devices"),
                                                        "delay"),
                                         0,
                                         G_MAXINT,
                                         NULL,
                                         NULL,
                                         inhibit_done,
                                         self);
}

static void request_call_inhibitor (MMSleepMonitor *self, gboolean retry);

static void
release_call_inhibitor (MMSleepMonitor *self)
{
    g_clear_handle_id (&self->call_retry_id, g_source_remove);
    if (self->call_request) {
        CallRequest *request;

        request = g_steal_pointer (&self->call_request);
        g_cancellable_cancel (request->cancellable);
    }
    if (self->call_fd >= 0) {
        close (self->call_fd);
        self->call_fd = -1;
    }
}

static gboolean
retry_call_inhibitor (MMSleepMonitor *self)
{
    self->call_retry_id = 0;
    request_call_inhibitor (self, FALSE);
    return G_SOURCE_REMOVE;
}

static void
call_inhibit_done (GObject      *source,
                   GAsyncResult *result,
                   gpointer      user_data)
{
    CallRequest            *request = user_data;
    MMSleepMonitor         *self = request->monitor;
    g_autoptr(GUnixFDList)  fds = NULL;
    g_autoptr(GVariant)     reply = NULL;
    g_autoptr(GError)       error = NULL;
    gint                    handle;

    reply = g_dbus_connection_call_with_unix_fd_list_finish (G_DBUS_CONNECTION (source), &fds, result, &error);

    /* A hangup or logind replacement can race even a successful reply.
     * Discard stale descriptors without disturbing a newer request. */
    if (request != self->call_request)
        goto out;
    self->call_request = NULL;

    if (reply && fds && g_unix_fd_list_get_length (fds) == 1) {
        g_variant_get (reply, "(h)", &handle);
        if (handle == 0)
            self->call_fd = g_unix_fd_list_get (fds, handle, &error);
    }
    if (self->call_fd < 0) {
        /* logind may still be completing a resume. Never stall the call
         * or keep retrying indefinitely if access is denied. */
        if (request->retry)
            self->call_retry_id = g_timeout_add (1000, (GSourceFunc)retry_call_inhibitor, self);
        else
            mm_obj_warn (self, "could not inhibit sleep during calls: %s", error ? error->message : "invalid fd reply");
    }

out:
    g_object_unref (request->monitor);
    g_object_unref (request->cancellable);
    g_free (request);
}

static void
request_call_inhibitor (MMSleepMonitor *self,
                        gboolean        retry)
{
    g_autofree gchar *owner = NULL;

    if (!self->active_call_lists || !self->sd_proxy || self->call_fd >= 0 ||
        self->call_request || self->call_retry_id)
        return;

    owner = g_dbus_proxy_get_name_owner (self->sd_proxy);
    if (!owner)
        return;

    self->call_request = g_new (CallRequest, 1);
    self->call_request->monitor = g_object_ref (self);
    self->call_request->cancellable = g_cancellable_new ();
    self->call_request->retry = retry;

    g_dbus_connection_call_with_unix_fd_list (g_dbus_proxy_get_connection (self->sd_proxy),
                                              owner, SD_PATH, SD_INTERFACE, "Inhibit",
                                              g_variant_new ("(ssss)", "sleep", "ModemManager",
                                                             _("A voice call is in progress"), "block"),
                                              G_VARIANT_TYPE ("(h)"),
                                              G_DBUS_CALL_FLAGS_NO_AUTO_START,
                                              2000, NULL, self->call_request->cancellable,
                                              call_inhibit_done, self->call_request);
}

static void
cleanup_sleep_context (MMSleepMonitor *self)
{
    if (self->sleep_ctx && self->sleep_done_id)
        g_signal_handler_disconnect (self->sleep_ctx, self->sleep_done_id);
    self->sleep_done_id = 0;
    g_clear_object (&self->sleep_ctx);
}

static void
sleep_context_done (MMSleepContext *sleep_ctx,
                    GError         *error,
                    MMSleepMonitor *self)
{
    if (error)
        mm_obj_warn (self, "sleep context failed: %s", error->message);
    mm_obj_msg (self, "ready to sleep; dropping inhibitor");
    drop_inhibitor (self);
    cleanup_sleep_context (self);
}

static void
signal_cb (GDBusProxy  *proxy,
           const gchar *sendername,
           const gchar *signalname,
           GVariant    *args,
           gpointer     data)
{
    MMSleepMonitor *self = data;
    gboolean is_about_to_suspend;

    if (strcmp (signalname, "PrepareForSleep") != 0)
        return;

    g_variant_get (args, "(b)", &is_about_to_suspend);

    if (is_about_to_suspend) {
        mm_obj_msg (self, "system is about to suspend");

        if (self->sleep_ctx || self->sleep_done_id) {
            mm_obj_warn (self, "clearing unfinished sleep context...");
            cleanup_sleep_context (self);
        }
        self->sleep_ctx = mm_sleep_context_new (5);
        self->sleep_done_id = g_signal_connect (self->sleep_ctx,
                                                MM_SLEEP_CONTEXT_DONE,
                                                (GCallback)sleep_context_done,
                                                self);
        g_signal_emit (self, signals[SLEEPING], 0, self->sleep_ctx);
    } else {
        mm_obj_msg (self, "system is resuming");
        take_inhibitor (self);
        request_call_inhibitor (self, TRUE);
        g_signal_emit (self, signals[RESUMING], 0);
    }
}

static void
name_owner_cb (GObject    *object,
               GParamSpec *pspec,
               gpointer    user_data)
{
    GDBusProxy *proxy = G_DBUS_PROXY (object);
    MMSleepMonitor *self = MM_SLEEP_MONITOR (user_data);
    char *owner;

    g_assert (proxy == self->sd_proxy);

    release_call_inhibitor (self);
    owner = g_dbus_proxy_get_name_owner (proxy);
    if (owner) {
        take_inhibitor (self);
        request_call_inhibitor (self, TRUE);
    } else
        drop_inhibitor (self);
    g_free (owner);
}

static void
on_proxy_acquired (GObject *object,
                   GAsyncResult *res,
                   MMSleepMonitor *self)
{
    GError *error = NULL;
    char *owner;

    self->sd_proxy = g_dbus_proxy_new_for_bus_finish (res, &error);
    if (!self->sd_proxy) {
        mm_obj_warn (self, "failed to acquire logind proxy: %s", error->message);
        g_clear_error (&error);
        return;
    }

    g_signal_connect (self->sd_proxy, "notify::g-name-owner", G_CALLBACK (name_owner_cb), self);
    g_signal_connect (self->sd_proxy, "g-signal", G_CALLBACK (signal_cb), self);

    owner = g_dbus_proxy_get_name_owner (self->sd_proxy);
    if (owner) {
        take_inhibitor (self);
        request_call_inhibitor (self, TRUE);
    }
    g_free (owner);
}

static void
mm_sleep_monitor_init (MMSleepMonitor *self)
{
    self->inhibit_fd = -1;
    self->call_fd = -1;
    g_dbus_proxy_new_for_bus (G_BUS_TYPE_SYSTEM,
                              G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START |
                              G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES,
                              NULL,
                              SD_NAME, SD_PATH, SD_INTERFACE,
                              NULL,
                              (GAsyncReadyCallback) on_proxy_acquired, self);
}

static void
dispose (GObject *object)
{
    MMSleepMonitor *self = MM_SLEEP_MONITOR (object);

    release_call_inhibitor (self);
    cleanup_sleep_context (self);
    g_clear_object (&self->sd_proxy);

    G_OBJECT_CLASS (mm_sleep_monitor_parent_class)->dispose (object);
}

static void
finalize (GObject *object)
{
    MMSleepMonitor *self = MM_SLEEP_MONITOR (object);

    drop_inhibitor (self);

    G_OBJECT_CLASS (mm_sleep_monitor_parent_class)->finalize (object);
}

static void
log_object_iface_init (MMLogObjectInterface *iface)
{
    iface->build_id = log_object_build_id;
}

static void
mm_sleep_monitor_class_init (MMSleepMonitorClass *klass)
{
    GObjectClass *gobject_class;

    gobject_class = G_OBJECT_CLASS (klass);

    gobject_class->dispose = dispose;
    gobject_class->finalize = finalize;

    signals[SLEEPING] = g_signal_new (MM_SLEEP_MONITOR_SLEEPING,
                                      MM_TYPE_SLEEP_MONITOR,
                                      G_SIGNAL_RUN_LAST,
                                      G_STRUCT_OFFSET (MMSleepMonitorClass, sleeping),
                                      NULL,                   /* accumulator      */
                                      NULL,                   /* accumulator data */
                                      g_cclosure_marshal_VOID__OBJECT,
                                      G_TYPE_NONE, 1, MM_TYPE_SLEEP_CONTEXT);
    signals[RESUMING] = g_signal_new (MM_SLEEP_MONITOR_RESUMING,
                                      MM_TYPE_SLEEP_MONITOR,
                                      G_SIGNAL_RUN_LAST,
                                      G_STRUCT_OFFSET (MMSleepMonitorClass, resuming),
                                      NULL,                   /* accumulator      */
                                      NULL,                   /* accumulator data */
                                      g_cclosure_marshal_VOID__VOID,
                                      G_TYPE_NONE, 0);
}

MM_DEFINE_SINGLETON_GETTER (MMSleepMonitor, mm_sleep_monitor_get, MM_TYPE_SLEEP_MONITOR);

/* Called once per transition between zero and one or more live calls on
 * each modem. Never start the sleep monitor when disabled at runtime. */
void
mm_sleep_monitor_update_call_list (gboolean ongoing)
{
    MMSleepMonitor *self = singleton_instance;

    if (!self)
        return;

    if (ongoing) {
        if (++self->active_call_lists == 1)
            request_call_inhibitor (self, TRUE);
    } else {
        g_return_if_fail (self->active_call_lists > 0);
        if (--self->active_call_lists == 0)
            release_call_inhibitor (self);
    }
}
