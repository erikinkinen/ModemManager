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

/* Early controller for MT6293, before the CCCI WWAN ports exist. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <gio/gio.h>
#include <glib/gstdio.h>

#include "mm-mtk-gen93-fs.h"
#include "mm-mt6293.h"
#include "mm-mt6293-session.h"
#include "mm-mt6293-storage.h"

/* Provisional Linux interface, synchronized with uapi/linux/mt6293.h. */
#define MT6293_CHECK _IO ('M', 0xe0)
#define MT6293_RUN   _IOW ('M', 0xe1, gint32)
#define CONTROLLER "mt6293-md1"
#define CONTROL "/dev/" CONTROLLER
#define MISC "/sys/class/misc/" CONTROLLER

typedef int LocalFd;
G_DEFINE_AUTO_CLEANUP_FREE_FUNC (LocalFd, close, -1)

#define DIR_FLAGS (O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW)

typedef struct {
    GThread *thread;
    GMutex lock;
    int peer;
    gint stopping;
    gint finished;
    gboolean retry;
    gboolean follow_nm;
    guint timer;
} Session;

typedef struct {
    int control;
    int endpoint;
    int result;
} Power;

MMMt6293SessionMode
mm_mt6293_session_mode (const gchar *mode)
{
    if (!mode || g_str_equal (mode, "networkmanager"))
        return MM_MT6293_SESSION_NETWORK_MANAGER;
    if (g_str_equal (mode, "1"))
        return MM_MT6293_SESSION_STANDALONE;
    return MM_MT6293_SESSION_DISABLED;
}

gboolean
mm_mt6293_controller_matches (const struct stat *node,
                              const gchar       *dev,
                              const gchar       *driver)
{
    g_autofree gchar *expected = NULL;

    if (!S_ISCHR (node->st_mode) || node->st_uid || (node->st_mode & 0077) ||
        g_strcmp0 (driver, "/sys/bus/platform/drivers/" MM_MT6293_DRIVER))
        return FALSE;
    expected = g_strdup_printf ("%u:%u\n", (guint) major (node->st_rdev), (guint) minor (node->st_rdev));
    return !g_strcmp0 (dev, expected);
}

/* The WWAN ports arrive only after RUN. Match the misc device to its bound
 * platform driver before opening it, then pin that same node for both ioctls. */
static gboolean
discover_controller (struct stat *node)
{
    g_autofree gchar *driver = realpath (MISC "/device/driver", NULL);
    g_autofree gchar *dev = NULL;

    return !lstat (CONTROL, node) &&
           g_file_get_contents (MISC "/dev", &dev, NULL, NULL) &&
           mm_mt6293_controller_matches (node, dev, driver);
}

static MMMtkGen93Fs *
volumes_open (guint blocks)
{
    g_autoptr(MMMtkGen93Fs) fs = mm_mtk_gen93_fs_new (blocks);
    g_auto(LocalFd) root = open (MM_MT6293_STATE "/files", DIR_FLAGS);
    const gchar *p;

    if (!fs || root < 0)
        return NULL;
    for (p = "ZXYVUWT"; *p; p++) {
        char label[] = { *p, 0 };
        g_auto(LocalFd) fd = openat (root, label, DIR_FLAGS);

        if (fd < 0 || !mm_mtk_gen93_fs_volume (fs, *p, fd, *p != 'W' && *p != 'T'))
            return NULL;
    }
    return g_steal_pointer (&fs);
}

/* The kernel owns the lifetime of the transport. Keep servicing the other
 * end while it is powering up, including before the first AT port exists. */
static gpointer
run_modem (gpointer data)
{
    Power *power = data;

    if (ioctl (power->control, MT6293_RUN, &power->endpoint) < 0)
        power->result = -errno;
    shutdown (power->endpoint, SHUT_RDWR);
    return NULL;
}

static gboolean
serve (Session *session, int control, MMMtkGen93Fs *fs)
{
    int pair[2];
    GThread *owner;
    Power power = { .control = control };

    if (socketpair (AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair))
        return FALSE;
    power.endpoint = pair[1];
    g_mutex_lock (&session->lock);
    if (g_atomic_int_get (&session->stopping)) {
        g_mutex_unlock (&session->lock);
        close (pair[0]);
        close (pair[1]);
        return FALSE;
    }
    session->peer = pair[0];
    owner = g_thread_new ("mt6293-power", run_modem, &power);
    g_mutex_unlock (&session->lock);
    while (!g_atomic_int_get (&session->stopping) && mm_mtk_gen93_fs_step (fs, pair[0]))
        ;
    g_mutex_lock (&session->lock);
    session->peer = -1;
    shutdown (pair[0], SHUT_RDWR);
    g_mutex_unlock (&session->lock);
    g_thread_join (owner);
    close (pair[0]);
    close (pair[1]);
    /* A clean session returns zero on rfkill or suspend after HS2. Do not
     * cycle power on protocol errors, failed handshakes or transport faults. */
    return power.result == -ERFKILL || (!power.result && mm_mtk_gen93_fs_ready (fs));
}

/* Before the AT port exists there is no modem object to disable. A newly
 * registered rfkill switch may still reflect its kernel default. On systems
 * using NetworkManager for airplane mode, wait for the saved WWAN policy.
 * RadioFlags can omit WWAN until the modem has published its ports.
 * The controller checks the actual rfkill switch at CHECK and RUN. */
static gboolean
wwan_allowed (Session *session)
{
    g_autoptr(GDBusConnection) bus = NULL;
    g_autoptr(GVariant) result = NULL;
    g_autoptr(GVariant) props = NULL;
    gboolean enabled, wwan;

    if (!session->follow_nm)
        return TRUE;

    bus = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (!bus)
        return FALSE;
    result = g_dbus_connection_call_sync (bus,
                                          "org.freedesktop.NetworkManager",
                                          "/org/freedesktop/NetworkManager",
                                          "org.freedesktop.DBus.Properties",
                                          "GetAll",
                                          g_variant_new ("(s)", "org.freedesktop.NetworkManager"),
                                          G_VARIANT_TYPE ("(a{sv})"),
                                          G_DBUS_CALL_FLAGS_NO_AUTO_START,
                                          1000, NULL, NULL);
    if (!result)
        return FALSE;
    props = g_variant_get_child_value (result, 0);
    return g_variant_lookup (props, "NetworkingEnabled", "b", &enabled) && enabled &&
           g_variant_lookup (props, "WwanEnabled", "b", &wwan) && wwan;
}

static gboolean
start (Session *session)
{
    g_auto(LocalFd) control = -1;
    g_auto(LocalFd) lock = -1;
    g_autoptr(MMMtkGen93Fs) fs = NULL;
    struct stat expected, opened;
    gboolean retry = FALSE;
    guint blocks;

    if (!discover_controller (&expected))
        return !g_file_test (CONTROL, G_FILE_TEST_EXISTS);
    control = open (CONTROL, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (control < 0)
        return errno == ENOENT || errno == ENODEV;
    if (fstat (control, &opened) || opened.st_dev != expected.st_dev ||
        opened.st_ino != expected.st_ino || opened.st_rdev != expected.st_rdev)
        return FALSE;
    if (ioctl (control, MT6293_CHECK))
        return errno == ERFKILL || errno == EHOSTDOWN;
    if (!wwan_allowed (session))
        return TRUE;
    lock = mm_mt6293_storage_lock ();
    if (lock < 0 || !mm_mt6293_storage_import (&blocks, &retry))
        return retry;
    fs = volumes_open (blocks);
    /* Import can race an airplane-mode request. Never issue RUN on a stale
     * NetworkManager decision. The kernel also rechecks hardware rfkill. */
    return fs && (!wwan_allowed (session) || serve (session, control, fs));
}

static gpointer
session_worker (gpointer data)
{
    Session *session = data;

    session->retry = start (session);
    g_atomic_int_set (&session->finished, TRUE);
    return NULL;
}

static gboolean
check_controller (gpointer data)
{
    Session *session = data;

    if (session->thread) {
        if (!g_atomic_int_get (&session->finished))
            return G_SOURCE_CONTINUE;
        g_thread_join (session->thread);
        session->thread = NULL;
        if (!session->retry) {
            g_warning ("MT6293 session failed, leaving modem off");
            session->timer = 0;
            return G_SOURCE_REMOVE;
        }
    }
    if (g_file_test (CONTROL, G_FILE_TEST_EXISTS)) {
        g_atomic_int_set (&session->finished, FALSE);
        session->thread = g_thread_new ("mt6293-fs", session_worker, session);
    }
    return G_SOURCE_CONTINUE;
}

static void
session_free (gpointer data)
{
    Session *session = data;

    if (session->timer)
        g_source_remove (session->timer);
    g_mutex_lock (&session->lock);
    g_atomic_int_set (&session->stopping, TRUE);
    if (session->peer >= 0)
        shutdown (session->peer, SHUT_RDWR);
    g_mutex_unlock (&session->lock);
    if (session->thread)
        g_thread_join (session->thread);
    g_mutex_clear (&session->lock);
    g_free (session);
}

void
mm_mt6293_session_attach (GObject *plugin)
{
    const gchar *setting = g_getenv ("MM_MT6293_ENABLE");
    MMMt6293SessionMode mode;
    Session *session;

    mode = mm_mt6293_session_mode (setting);
    if (mode == MM_MT6293_SESSION_DISABLED)
        return;
    session = g_new0 (Session, 1);
    session->follow_nm = mode != MM_MT6293_SESSION_STANDALONE;
    g_mutex_init (&session->lock);
    session->peer = -1;
    session->timer = g_timeout_add_seconds (2, check_controller, session);
    g_object_set_data_full (plugin, "mt6293-session", session, session_free);
}
