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

#include <config.h>
#include <sys/socket.h>
#include <unistd.h>

#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-context.h"
#include "mm-device.h"
#include "mm-kernel-device-generic.h"
#include "mm-log.h"
#include "mm-mt6293.h"
#include "mm-mtk-soc-radio.h"
#include "mm-mtk-soc-slots.h"
#include "mm-serial-parsers.h"

/* Runtime power requests are outside the initial radio probe. */
gboolean
mm_mtk_soc_slots_require_primary (MMIfaceModem *self, GError **error)
{
    return FALSE;
}

#define OK        "\r\nOK\r\n"
#define REJECT    "\r\nERROR\r\n"
#define OFF       "\r\n+EFUN: 0\r\n" OK
#define ON        "\r\n+EFUN: 1\r\n" OK
#define MALFORMED "\r\n+EFUN: private\r\n" OK

typedef enum {
    CANCEL_NONE,
    CANCEL_BEFORE_START,
    CANCEL_RETRY,
    CANCEL_HANDOFF,
    CANCEL_CMUX,
} CancelStep;

typedef struct {
    const gchar *startup;
    const gchar *reads[3];
    guint        n_reads;
    CancelStep   cancel;
    const gchar *failure;
    gboolean     disconnect;
} Scenario;

static void
test_probe (gconstpointer data)
{
    const Scenario *scenario = data;
    g_autoptr(MMPortSerialAt) port = NULL;
    g_autoptr(GCancellable) cancellable = g_cancellable_new ();
    g_autoptr(GTask) task = g_task_new (NULL, cancellable, NULL, NULL);
    g_autoptr(GError) error = NULL;
    gint fds[2];
    guint commands = 0;
    gint64 cancel_at = 0;
    gint64 deadline = g_get_monotonic_time () + 10 * G_TIME_SPAN_SECOND;

    g_assert_cmpint (socketpair (AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds), ==, 0);
    port = g_object_new (MM_TYPE_PORT_SERIAL_AT,
                         MM_PORT_DEVICE, "test",
                         MM_PORT_SUBSYS, MM_PORT_SUBSYS_WWAN,
                         MM_PORT_GROUP, MM_PORT_GROUP_USED,
                         MM_PORT_TYPE, MM_PORT_TYPE_AT,
                         MM_PORT_SERIAL_FD, fds[0],
                         MM_PORT_SERIAL_AT_INIT_SEQUENCE_ENABLED, FALSE,
                         NULL);
    mm_port_serial_at_set_response_parser (port, mm_serial_parser_v1_parse,
                                           mm_serial_parser_v1_remove_echo,
                                           mm_serial_parser_v1_new (), mm_serial_parser_v1_destroy);
    g_assert_true (mm_port_serial_open (MM_PORT_SERIAL (port), &error));
    g_assert_no_error (error);
    if (scenario->cancel == CANCEL_BEFORE_START)
        g_cancellable_cancel (cancellable);

    mm_mtk_soc_radio_probe_start (g_object_ref (task), port, &mm_mt6293_mux_layout);
    while (!g_task_get_completed (task)) {
        const gchar *command;
        const gchar *reply;
        gchar buffer[64];
        ssize_t n;

        g_assert_cmpint (g_get_monotonic_time (), <, deadline);
        g_main_context_iteration (NULL, FALSE);
        /* Cancel after MMPortSerial has relinquished the descriptor but
         * before the new writable source can send the mode command. */
        if (scenario->cancel == CANCEL_HANDOFF &&
            !g_cancellable_is_cancelled (cancellable) &&
            !mm_port_serial_is_open (MM_PORT_SERIAL (port))) {
            deadline = g_get_monotonic_time () + 2 * G_TIME_SPAN_SECOND;
            g_cancellable_cancel (cancellable);
        }
        if (cancel_at && g_get_monotonic_time () >= cancel_at) {
            g_cancellable_cancel (cancellable);
            cancel_at = 0;
        }
        n = read (fds[1], buffer, sizeof (buffer));
        if (n <= 0) {
            g_usleep (1000);
            continue;
        }
        if (!commands) {
            command = "AT+CFUN=1\r\n";
            reply = scenario->startup;
            g_assert_nonnull (reply);
        } else if (commands <= scenario->n_reads) {
            command = "AT+EFUN?\r\n";
            reply = scenario->reads[commands - 1];
            if (scenario->cancel == CANCEL_RETRY)
                cancel_at = g_get_monotonic_time () + 100 * G_TIME_SPAN_MILLISECOND;
        } else {
            /* Stop at the first mode command. The mux has separate tests. */
            g_assert_null (scenario->failure);
            g_assert_true (scenario->cancel == CANCEL_NONE || scenario->cancel == CANCEL_CMUX);
            command = mm_mt6293_mux_layout.mode;
            if (scenario->cancel == CANCEL_CMUX) {
                /* The peer never replies. Cancellation must close the duplicated
                 * WWAN descriptor without waiting for the mode timeout. */
                deadline = g_get_monotonic_time () + 2 * G_TIME_SPAN_SECOND;
                g_cancellable_cancel (cancellable);
                reply = NULL;
            } else
                reply = REJECT;
        }
        g_assert_cmpmem (buffer, n, command, strlen (command));
        commands++;
        if (commands == 2 && scenario->disconnect)
            mm_port_serial_close (MM_PORT_SERIAL (port));
        else if (reply)
            g_assert_cmpint (write (fds[1], reply, strlen (reply)), ==, strlen (reply));
    }
    g_assert_false (g_task_propagate_boolean (task, &error));
    if (scenario->cancel)
        g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    else if (scenario->failure) {
        g_assert_error (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED);
        g_assert_true (g_str_has_suffix (error->message, scenario->failure));
        g_assert_null (strstr (error->message, "private"));
    } else {
        g_assert_cmpuint (error->domain, ==, G_IO_ERROR);
        g_assert_true (g_str_has_prefix (error->message, "MediaTek SoC CMUX phase"));
    }
    g_assert_cmpuint (commands, ==, !!scenario->startup + scenario->n_reads +
                      (!scenario->failure && (!scenario->cancel || scenario->cancel == CANCEL_CMUX)));
    if (scenario->cancel == CANCEL_HANDOFF || scenario->cancel == CANCEL_CMUX) {
        char byte;

        g_assert_false (mm_port_serial_is_open (MM_PORT_SERIAL (port)));
        g_assert_cmpint (read (fds[1], &byte, 1), ==, 0);
    }
    if (mm_port_serial_is_open (MM_PORT_SERIAL (port)))
        mm_port_serial_close (MM_PORT_SERIAL (port));
    close (fds[1]);
}

static void
test_invalid_bank (void)
{
    if (g_test_subprocess ()) {
        g_autoptr(GTask) task = NULL;
        g_autoptr(GError) error = NULL;

        g_setenv ("MM_MT6293_BANK", "private", TRUE);
        task = g_task_new (NULL, NULL, NULL, NULL);
        mm_mtk_soc_radio_probe_start (g_object_ref (task), NULL, &mm_mt6293_mux_layout);
        g_assert_false (g_task_propagate_boolean (task, &error));
        g_assert_error (error, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS);
        g_assert_null (strstr (error->message, "private"));
        return;
    }
    g_test_trap_subprocess (NULL, 5 * G_TIME_SPAN_SECOND, 0);
    g_test_trap_assert_passed ();
}

/* Give the synthetic WWAN port a driver without accessing sysfs. */
typedef MMKernelDeviceGeneric ProbePort;
typedef MMKernelDeviceGenericClass ProbePortClass;
GType probe_port_get_type (void);
G_DEFINE_TYPE (ProbePort, probe_port, MM_TYPE_KERNEL_DEVICE_GENERIC)

static const gchar *
probe_port_get_driver (MMKernelDevice *self)
{
    return g_object_get_data (G_OBJECT (self), "driver");
}

static void
probe_port_class_init (ProbePortClass *klass)
{
    MM_KERNEL_DEVICE_CLASS (klass)->get_driver = probe_port_get_driver;
}

static void
probe_port_init (ProbePort *self)
{
}

static void
test_exclusive_driver (void)
{
    const gchar *drivers[] = { MM_MT6293_DRIVER, NULL };
    const gchar *subsystems[] = { "wwan", NULL };
    g_autoptr(MMDevice) device = mm_device_new ("test", "/virtual", FALSE, FALSE, NULL);
    g_autoptr(MMKernelEventProperties) props = mm_kernel_event_properties_new ();
    g_autoptr(MMKernelEventProperties) sibling_props = mm_kernel_event_properties_new ();
    g_autoptr(MMKernelDevice) port = NULL;
    g_autoptr(MMKernelDevice) sibling = NULL;
    g_autoptr(MMPlugin) exclusive = NULL;
    g_autoptr(MMPlugin) ordinary = NULL;

    mm_kernel_event_properties_set_action (props, "add");
    mm_kernel_event_properties_set_subsystem (props, "wwan");
    mm_kernel_event_properties_set_name (props, "wwan0at0");
    port = g_object_new (probe_port_get_type (), "properties", props, NULL);
    g_object_set_data (G_OBJECT (port), "driver", (gpointer) MM_MT6293_DRIVER);
    g_assert_true (mm_device_grab_port (device, port));
    exclusive = g_object_new (MM_TYPE_PLUGIN, MM_PLUGIN_NAME, "exclusive",
                              MM_PLUGIN_ALLOWED_DRIVERS, drivers,
                              MM_PLUGIN_ALLOWED_SUBSYSTEMS, subsystems,
                              MM_PLUGIN_EXCLUSIVE_DRIVERS, TRUE, NULL);
    ordinary = g_object_new (MM_TYPE_PLUGIN, MM_PLUGIN_NAME, "ordinary",
                             MM_PLUGIN_ALLOWED_DRIVERS, drivers,
                             MM_PLUGIN_ALLOWED_SUBSYSTEMS, subsystems, NULL);
    g_assert_cmpint (mm_plugin_discard_port_early (exclusive, device, port), ==, MM_PLUGIN_SUPPORTS_HINT_EXCLUSIVE);
    g_assert_cmpint (mm_plugin_discard_port_early (ordinary, device, port), ==, MM_PLUGIN_SUPPORTS_HINT_SUPPORTED);
    g_object_set_data (G_OBJECT (port), "driver", (gpointer) "unrelated");
    g_assert_cmpint (mm_plugin_discard_port_early (exclusive, device, port), ==, MM_PLUGIN_SUPPORTS_HINT_UNSUPPORTED);
    g_object_set_data (G_OBJECT (port), "driver", NULL);
    g_assert_cmpint (mm_plugin_discard_port_early (exclusive, device, port), ==, MM_PLUGIN_SUPPORTS_HINT_EXCLUSIVE);
    mm_kernel_event_properties_set_action (sibling_props, "add");
    mm_kernel_event_properties_set_subsystem (sibling_props, "wwan");
    mm_kernel_event_properties_set_name (sibling_props, "wwan0at1");
    sibling = g_object_new (probe_port_get_type (), "properties", sibling_props, NULL);
    g_object_set_data (G_OBJECT (sibling), "driver", (gpointer) "unrelated");
    g_assert_true (mm_device_grab_port (device, sibling));
    g_assert_cmpint (mm_plugin_discard_port_early (exclusive, device, port), ==, MM_PLUGIN_SUPPORTS_HINT_UNSUPPORTED);
    g_assert_cmpint (mm_plugin_discard_port_early (ordinary, device, port), ==, MM_PLUGIN_SUPPORTS_HINT_SUPPORTED);
    g_assert_cmpint (mm_plugin_discard_port_early (exclusive, device, sibling), ==, MM_PLUGIN_SUPPORTS_HINT_UNSUPPORTED);
    g_object_set_data (G_OBJECT (port), "driver", (gpointer) MM_MT6293_DRIVER);
    g_assert_cmpint (mm_plugin_discard_port_early (exclusive, device, port), ==, MM_PLUGIN_SUPPORTS_HINT_EXCLUSIVE);
    mm_kernel_event_properties_set_subsystem (props, "tty");
    g_assert_cmpint (mm_plugin_discard_port_early (exclusive, device, port), ==, MM_PLUGIN_SUPPORTS_HINT_UNSUPPORTED);
}

int
main (int argc, char **argv)
{
    const gchar *test_args[] = { argv[0], "--test-session" };
    static const Scenario initial = { OK, { OFF }, 1 };
    static const Scenario settling = { OK, { ON, REJECT, OFF }, 3 };
    static const Scenario timeout = { OK, { NULL, OFF }, 2 };
    static const Scenario disconnect = { OK, { NULL }, 1, CANCEL_NONE, "transport failure", TRUE };
    static const Scenario nonzero = { OK, { ON, ON, ON }, 3, CANCEL_NONE, "nonzero radio mask" };
    static const Scenario malformed = { OK, { MALFORMED, MALFORMED, MALFORMED }, 3, CANCEL_NONE, "malformed response" };
    static const Scenario rejected = { OK, { REJECT, REJECT, REJECT }, 3, CANCEL_NONE, "modem rejection" };
    static const Scenario startup = { REJECT, { NULL }, 0, CANCEL_NONE, "SIM startup failed" };
    static const Scenario cancel = { OK, { ON }, 1, CANCEL_RETRY };
    static const Scenario cancelled = { .cancel = CANCEL_BEFORE_START };
    static const Scenario cancel_handoff = { OK, { OFF }, 1, CANCEL_HANDOFF };
    static const Scenario cancel_mux = { OK, { OFF }, 1, CANCEL_CMUX };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *logfile = NULL;
    g_autofree gchar *trace = NULL;
    gint fd;
    gint result;

    g_test_init (&argc, &argv, NULL);
    g_unsetenv ("MM_MT6293_BANK");
    mm_context_init (G_N_ELEMENTS (test_args), (gchar **) test_args);
    fd = g_file_open_tmp ("mm-radio-probe-XXXXXX", &logfile, &error);
    g_assert_no_error (error);
    g_assert_cmpint (close (fd), ==, 0);
    g_assert_true (mm_log_setup ("DEBUG", logfile, FALSE, FALSE, FALSE, TRUE, &error));
    g_assert_no_error (error);
    g_test_add_func ("/mtk-soc/probe/invalid-bank", test_invalid_bank);
    g_test_add_func ("/mtk-soc/probe/exclusive-driver", test_exclusive_driver);
    g_test_add_data_func ("/mtk-soc/probe/initial", &initial, test_probe);
    g_test_add_data_func ("/mtk-soc/probe/settling", &settling, test_probe);
    g_test_add_data_func ("/mtk-soc/probe/timeout", &timeout, test_probe);
    g_test_add_data_func ("/mtk-soc/probe/disconnect", &disconnect, test_probe);
    g_test_add_data_func ("/mtk-soc/probe/nonzero", &nonzero, test_probe);
    g_test_add_data_func ("/mtk-soc/probe/malformed", &malformed, test_probe);
    g_test_add_data_func ("/mtk-soc/probe/rejected", &rejected, test_probe);
    g_test_add_data_func ("/mtk-soc/probe/startup", &startup, test_probe);
    g_test_add_data_func ("/mtk-soc/probe/cancel", &cancel, test_probe);
    g_test_add_data_func ("/mtk-soc/probe/cancelled", &cancelled, test_probe);
    g_test_add_data_func ("/mtk-soc/probe/cancel-handoff", &cancel_handoff, test_probe);
    g_test_add_data_func ("/mtk-soc/probe/cancel-cmux", &cancel_mux, test_probe);
    result = g_test_run ();
    mm_log_shutdown ();
    g_assert_true (g_file_get_contents (logfile, &trace, NULL, &error));
    g_assert_no_error (error);
    g_assert_cmpint (unlink (logfile), ==, 0);
    g_assert_null (strstr (trace, "private"));
    return result;
}
