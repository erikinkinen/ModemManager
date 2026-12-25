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
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <gio/gio.h>
#include <glib/gstdio.h>

#include "mm-mtk-gen93-fs.h"
#include "mm-mt6293.h"
#include "mm-mt6293-session.h"

/* Provisional Linux interface, synchronized with uapi/linux/mt6293.h. */
#define MT6293_CHECK _IO ('M', 0xe0)
#define MT6293_RUN   _IOW ('M', 0xe1, gint32)
#define CONTROLLER "mt6293-md1"
#define CONTROL "/dev/" CONTROLLER
#define MISC "/sys/class/misc/" CONTROLLER
#define STATE "/var/lib/ModemManager/mt6293"
#define RUNTIME "/run/mt6293"

typedef int LocalFd;
G_DEFINE_AUTO_CLEANUP_FREE_FUNC (LocalFd, close, -1)

#define DIR_FLAGS (O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW)
#define SAFE_FLAGS (MS_NOSUID | MS_NODEV | MS_NOEXEC)

typedef struct {
    GThread *thread;
    GMutex lock;
    int peer;
    gint stopping;
    gint finished;
    gboolean retry;
    gboolean follow_nm;
    gboolean automatic;
    guint timer;
} Session;

typedef struct {
    int control;
    int endpoint;
    int result;
} Power;

typedef struct {
    gchar *path;
    gboolean mounted;
} Volume;

/* An installed service drop-in grants access to the private runtime directory.
 * A leftover directory or the similarly named IMS directory alone
 * must never enable a new controller. Explicit settings take precedence. */
MMMt6293SessionMode
mm_mt6293_session_mode (const gchar       *mode,
                        const gchar       *runtime_dirs,
                        const struct stat *runtime)
{
    g_auto(GStrv) dirs = NULL;

    if (mode) {
        if (g_str_equal (mode, "networkmanager"))
            return MM_MT6293_SESSION_NETWORK_MANAGER;
        if (g_str_equal (mode, "1"))
            return MM_MT6293_SESSION_STANDALONE;
        return MM_MT6293_SESSION_DISABLED;
    }

    if (!runtime_dirs || !runtime || !S_ISDIR (runtime->st_mode) ||
        runtime->st_uid || (runtime->st_mode & 0777) != 0700)
        return MM_MT6293_SESSION_DISABLED;
    dirs = g_strsplit (runtime_dirs, ":", -1);
    return g_strv_contains ((const gchar *const *) dirs, RUNTIME) ?
           MM_MT6293_SESSION_AUTO : MM_MT6293_SESSION_DISABLED;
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

static guint32
le32 (const guint8 *ptr)
{
    guint32 value;

    memcpy (&value, ptr, 4);
    return GUINT32_FROM_LE (value);
}

/* Pin the actual block device, including its partition name and major/minor. */
static int
partition (guint number, const gchar *label)
{
    g_autofree gchar *path = g_strdup_printf ("/dev/mmcblk0p%u", number);
    g_autofree gchar *link = g_build_filename ("/dev/disk/by-partlabel", label, NULL);
    g_autofree gchar *uevent = g_strdup_printf ("/sys/class/block/mmcblk0p%u/uevent", number);
    g_autofree gchar *wanted = g_strdup_printf ("\nPARTNAME=%s\n", label);
    g_autofree gchar *data = NULL;
    struct stat dev, by_name;
    int fd;

    if (!g_file_get_contents (uevent, &data, NULL, NULL) || !strstr (data, wanted))
        return -1;
    fd = open (path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (fstat (fd, &dev) || !S_ISBLK (dev.st_mode) || stat (link, &by_name) ||
        !S_ISBLK (by_name.st_mode) || dev.st_rdev != by_name.st_rdev) {
        close (fd);
        return -1;
    }
    return fd;
}

static gboolean
firmware_matches (guint number, const gchar *label)
{
    static const char expected[] = "fdefc9eba1fb14716e250bb3bece9f1a56140a35fc4d30719f61d5ed8f306a26";
    g_autofree guint8 *segment = g_malloc (51712);
    g_autofree gchar *digest = NULL;
    g_auto(LocalFd) fd = partition (number, label);
    guint8 header[512];

    if (fd < 0 || pread (fd, header, 512, 0x13e00) != 512 ||
        le32 (header) != 0x58881688 || le32 (header + 4) != 51712 ||
        memcmp (header + 8, "atf_dram", 9) || le32 (header + 40) != 0x54600000 ||
        pread (fd, segment, 51712, 0x14000) != 51712)
        return FALSE;
    digest = g_compute_checksum_for_data (G_CHECKSUM_SHA256, segment, 51712);
    return g_str_equal (digest, expected);
}

static gboolean
private_dir (const gchar *path)
{
    struct stat st;

    if (mkdir (path, 0700) && errno != EEXIST)
        return FALSE;
    return !lstat (path, &st) && S_ISDIR (st.st_mode) && !st.st_uid && !(st.st_mode & 0077);
}

static void
volume_clear (gpointer data)
{
    Volume *v = data;

    if (v->mounted)
        umount2 (v->path, MNT_DETACH);
    rmdir (v->path);
    g_free (v->path);
    g_free (v);
}

static const gchar *
volume_mount (GPtrArray *mounts, const gchar *base, const gchar *name,
              const gchar *source, const gchar *type, const gchar *opts, gboolean ro)
{
    Volume *v;
    struct statvfs st;

    v = g_new0 (Volume, 1);
    v->path = g_build_filename (base, name, NULL);
    g_ptr_array_add (mounts, v);
    if (mkdir (v->path, 0700) ||
        mount (source, v->path, type, SAFE_FLAGS | (ro ? MS_RDONLY : 0), opts))
        return NULL;
    v->mounted = TRUE;
    if (statvfs (v->path, &st) || !!(st.f_flag & ST_RDONLY) != ro)
        return NULL;
    return v->path;
}

static const gchar *
mount_stock (GPtrArray *mounts, const gchar *base, guint number, const gchar *label)
{
    g_auto(LocalFd) fd = partition (number, label);
    g_autofree gchar *src = NULL;
    g_autofree gchar *info = NULL;
    g_autofree gchar *id = NULL;
    g_autofree gchar *path = g_strdup_printf ("/sys/class/block/mmcblk0p%u/dev", number);
    g_auto(GStrv) lines = NULL;
    guint8 sb[128];
    guint i;

    if (fd < 0 || !g_file_get_contents (path, &id, NULL, NULL) ||
        !g_file_get_contents ("/proc/thread-self/mountinfo", &info, NULL, NULL))
        return NULL;
    g_strchomp (id);
    lines = g_strsplit (info, "\n", -1);
    for (i = 0; lines[i]; i++) {
        g_auto(GStrv) cols = g_strsplit (lines[i], " ", 4);
        if (g_strv_length (cols) > 2 && !strcmp (cols[2], id))
            return NULL;
    }
    /* ext4 magic, clean state, no journal recovery. Never replay factory data. */
    if (pread (fd, sb, sizeof (sb), 1024) != sizeof (sb) ||
        le32 (sb + 56) != 0x0001ef53 || (le32 (sb + 96) & 4))
        return NULL;
    src = g_strdup_printf ("/proc/self/fd/%d", fd);
    return volume_mount (mounts, base, label, src, "ext4", "noload", TRUE);
}

static MMMtkGen93Fs *
volumes_open (GPtrArray *mounts, const gchar *base)
{
    static const struct { guint index; const gchar *label; } parts[] = {
        { 8, "nvdata" }, { 10, "protect1" }, { 11, "protect2" }, { 30, "vendor" }
    };
    static const struct { char drive; guint part; const gchar *path; gboolean write; } roots[] = {
        { 'Z', 0, "md", TRUE }, { 'X', 1, "md", TRUE }, { 'Y', 2, "md", TRUE },
        { 'W', 3, "firmware", FALSE }, { 'V', 0, "md_cmn", TRUE }, { 'T', 3, "etc/mdota", FALSE }
    };
    const gchar *stock[G_N_ELEMENTS (parts)];
    g_autoptr(MMMtkGen93Fs) fs = NULL;
    g_auto(LocalFd) local = -1;
    struct statvfs st;
    guint i;

    if (statvfs (STATE, &st) || (guint64)st.f_bavail * st.f_frsize <= 128 * 1024 * 1024)
        return NULL;
    for (i = 0; i < G_N_ELEMENTS (parts); i++) {
        stock[i] = mount_stock (mounts, base, parts[i].index, parts[i].label);
        if (!stock[i])
            return NULL;
    }
    if (statvfs (stock[0], &st) || st.f_bsize != 4096 || st.f_frsize != 4096 ||
        !st.f_blocks || st.f_blocks > 16384)
        return NULL;
    fs = mm_mtk_gen93_fs_new (st.f_blocks);
    for (i = 0; i < G_N_ELEMENTS (roots); i++) {
        char label[] = { roots[i].drive, 0 };
        g_autofree gchar *lower = g_build_filename (stock[roots[i].part], roots[i].path, NULL);
        g_autofree gchar *resolved = realpath (lower, NULL);
        const gchar *dir = lower;
        g_auto(LocalFd) fd = -1;

        if (!resolved && errno == ENOENT && label[0] != 'Z')
            continue;
        if (!resolved || strcmp (lower, resolved) || !g_file_test (lower, G_FILE_TEST_IS_DIR))
            return NULL;
        if (roots[i].write) {
            g_autofree gchar *upper = g_build_filename (STATE, label, NULL);
            g_autofree gchar *work = g_strconcat (upper, ".work", NULL);
            g_autofree gchar *opts = g_strdup_printf ("lowerdir=%s,upperdir=%s,workdir=%s,index=off,metacopy=off",
                                                      lower, upper, work);
            if (!private_dir (upper) || !private_dir (work))
                return NULL;
            dir = volume_mount (mounts, base, label, "overlay", "overlay", opts, FALSE);
        }
        if (!dir || (fd = open (dir, DIR_FLAGS)) < 0 ||
            !mm_mtk_gen93_fs_volume (fs, label[0], fd, roots[i].write))
            return NULL;
    }
    if (!private_dir (STATE "/U") || (local = open (STATE "/U", DIR_FLAGS)) < 0 ||
        !mm_mtk_gen93_fs_volume (fs, 'U', local, TRUE))
        return NULL;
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
    g_autoptr(GPtrArray) mounts = g_ptr_array_new_with_free_func (volume_clear);
    MMMtkGen93Fs *fs;
    gchar base[] = RUNTIME "/session.XXXXXX";
    gboolean retry = FALSE;
    struct stat expected = { 0 }, opened;

    if (session->automatic && !discover_controller (&expected))
        return !g_file_test (CONTROL, G_FILE_TEST_EXISTS);
    control = open (CONTROL, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (control < 0)
        return errno == ENOENT || errno == ENODEV;
    if (session->automatic &&
        (fstat (control, &opened) || opened.st_dev != expected.st_dev ||
         opened.st_ino != expected.st_ino || opened.st_rdev != expected.st_rdev))
        return FALSE;
    if (ioctl (control, MT6293_CHECK))
        return errno == ERFKILL || errno == EHOSTDOWN;
    if (!wwan_allowed (session))
        return TRUE;
    if (!firmware_matches (28, "tee1") || !firmware_matches (29, "tee2"))
        return FALSE;
    /* Only this worker and its synchronous power thread see these mounts. */
    if (unshare (CLONE_NEWNS) || mount (NULL, "/", NULL, MS_PRIVATE | MS_REC, NULL) ||
        g_mkdir_with_parents ("/var/lib/ModemManager", 0755) ||
        !private_dir (STATE) || !private_dir (RUNTIME))
        return FALSE;
    lock = open (STATE "/lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock < 0 || flock (lock, LOCK_EX | LOCK_NB) || !g_mkdtemp (base))
        return FALSE;
    fs = volumes_open (mounts, base);
    if (fs) {
        /* Preparing the mounts may have raced a change in airplane mode. */
        retry = !wwan_allowed (session) || serve (session, control, fs);
        mm_mtk_gen93_fs_free (fs);
    }
    while (mounts->len)
        g_ptr_array_remove_index (mounts, mounts->len - 1);
    if (rmdir (base))
        return FALSE;
    return retry;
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
    struct stat runtime;
    Session *session;

    mode = mm_mt6293_session_mode (setting, g_getenv ("RUNTIME_DIRECTORY"),
                                   !setting && !lstat (RUNTIME, &runtime) ? &runtime : NULL);
    if (mode == MM_MT6293_SESSION_DISABLED)
        return;
    session = g_new0 (Session, 1);
    session->automatic = mode == MM_MT6293_SESSION_AUTO;
    session->follow_nm = mode != MM_MT6293_SESSION_STANDALONE;
    g_mutex_init (&session->lock);
    session->peer = -1;
    session->timer = g_timeout_add_seconds (2, check_controller, session);
    g_object_set_data_full (plugin, "mt6293-session", session, session_free);
}
