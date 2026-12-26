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
#include <string.h>
#include <unistd.h>

#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-bind.h"
#include "mm-context.h"
#include "mm-log.h"
#include "mm-mtk-soc-slots.h"
#include "mm-sim-mtk-soc.h"
#include "mm-sim-uicc.h"
#include "mock-at-modem.h"

/* Stand in for a validated slot inventory. The SIM object, the port,
 * EF.DIR resolver and the serial command queue are real. */
static MMIfaceModem *selected;

gboolean
mm_mtk_soc_slots_require_primary (MMIfaceModem *self, GError **error)
{
    return self == selected;
}

typedef struct {
    const gchar *command;
    const gchar *reply;
} Exchange;

static GTask *
run (MMBaseSim *sim, GSocket *peer, MMUiccCommand *cmd, const Exchange *script)
{
    g_autoptr(GCancellable) card = g_cancellable_new ();
    GTask *task = g_task_new (sim, card, NULL, NULL);
    gint64 deadline = g_get_monotonic_time () + 8 * G_TIME_SPAN_SECOND;

    g_task_set_task_data (task, cmd, NULL);
    MM_BASE_SIM_GET_CLASS (sim)->uicc_command (sim, task);
    while (!g_task_get_completed (task)) {
        g_assert_cmpint (g_get_monotonic_time (), <, deadline);
        if (g_socket_condition_check (peer, G_IO_IN) & G_IO_IN) {
            g_autoptr(GSocketConnection) conn = g_socket_connection_factory_create_connection (peer);
            g_autofree gchar *expected = NULL;
            gchar buf[256];
            gsize count;

            g_assert_nonnull (script);
            g_assert_nonnull (script->command);
            expected = g_strconcat ("AT", script->command, "\r\n", NULL);
            g_assert_cmpuint (strlen (expected), <=, sizeof (buf));
            g_assert_true (g_input_stream_read_all (g_io_stream_get_input_stream (G_IO_STREAM (conn)),
                                                    buf, strlen (expected), &count, NULL, NULL));
            g_assert_cmpmem (buf, count, expected, strlen (expected));
            if (script->reply)
                g_assert_true (g_output_stream_write_all (g_io_stream_get_output_stream (G_IO_STREAM (conn)),
                                                          script->reply, strlen (script->reply), NULL, NULL, NULL));
            script++;
        }
        if (!g_main_context_iteration (NULL, FALSE))
            g_usleep (1000);
    }
    g_assert_true (!script || !script->command);
    g_assert_false (g_socket_condition_check (peer, G_IO_IN) & G_IO_IN);
    g_clear_pointer (&cmd->data, g_bytes_unref);
    return task;
}

static void
test_uicc (void)
{
    static const Exchange open[] = {
        { "+CRSM=178,12032,1,4,0", "\r\n+CRSM: 108,12\r\n\r\nOK\r\n" },
        { "+CRSM=178,12032,1,4,12", "\r\n+CRSM: 144,0,\"610A4F08A0000000871002FF\"\r\n\r\nOK\r\n" },
        { "+CRSM=178,12032,2,4,12", "\r\n+CRSM: 106,131\r\n\r\nOK\r\n" },
        { "+CCHO=\"A0000000871002FF\"", "\r\n+CCHO: 4\r\n\r\nOK\r\n" },
        { NULL }
    };
    /* The MT6293 can fill a 256-byte response with unrelated bytes
     * after the application template or the unused-record marker. */
    g_autofree gchar *tail = g_strnfill (488, 'A');
    g_autofree gchar *used = g_strdup_printf ("\r\n+CRSM: 144,0,\"610A4F08A0000000871002FF%s\"\r\n\r\nOK\r\n", tail);
    g_autofree gchar *unused = g_strdup_printf ("\r\n+CRSM: 144,0,\"FF%s61094F07A0000000871002\"\r\n\r\nOK\r\n", tail);
    g_autofree gchar *broken = g_strdup_printf ("\r\n+CRSM: 144,0,\"610A4F09A0000000871002FF%s\"\r\n\r\nOK\r\n", tail);
    const Exchange invalid_record[] = {
        { "+CRSM=178,12032,1,4,0", broken },
        { NULL }
    };
    const Exchange multiple[] = {
        { "+CRSM=178,12032,1,4,0", used },
        { "+CRSM=178,12032,2,4,0", "\r\n+CRSM: 144,0,\"61094F07A0000000871002\"\r\n\r\nOK\r\n" },
        { NULL }
    };
    const Exchange padded[] = {
        { "+CRSM=178,12032,1,4,0", used },
        { "+CRSM=178,12032,2,4,0", unused },
        { "+CRSM=178,12032,3,4,0", "\r\n+CRSM: 106,131\r\n\r\nOK\r\n" },
        { "+CCHO=\"A0000000871002FF\"", "\r\n4\r\n\r\nOK\r\n" },
        { NULL }
    };
    static const Exchange send[] = {
        { "+CGLA=4,10,\"40C0000002\"", "\r\n+CGLA: 8,\"ABCD9000\"\r\n\r\nOK\r\n" },
        { NULL }
    };
    static const Exchange auth[] = {
        { "+CGLA=4,12,\"408800810100\"", "\r\n+CGLA: 4,6102\r\n\r\nOK\r\n" },
        { NULL }
    };
    static const Exchange malformed[] = {
        { "+CGLA=4,10,\"40C0000002\"", "\r\n+CGLA: 4,\"ABCD9000\"\r\n\r\nOK\r\n" },
        { NULL }
    };
    static const Exchange failed_close[] = { { "+CCHC=4", "\r\nERROR\r\n" }, { NULL } };
    static const Exchange retry_close[] = { { "+CCHC=4", "\r\nOK\r\n" }, { NULL } };
    static const Exchange timeout[] = { { "+CCHO=\"A0000000871002\"", NULL }, { NULL } };
    g_autoptr(MMBroadbandModem) modem = NULL;
    g_autoptr(MMBaseSim) sim = NULL;
    g_autoptr(GSocket) peer = NULL;
    g_autoptr(GTask) task = NULL;
    g_autoptr(GError) error = NULL;
    MMUiccCommand cmd = { .operation = MM_UICC_OPEN, .p2 = 0x0c };

    g_autofree gchar *logfile = NULL;
    g_autofree gchar *trace = NULL;
    gint fd;

    fd = g_file_open_tmp ("mm-uicc-XXXXXX", &logfile, &error);
    g_assert_no_error (error);
    g_assert_cmpint (close (fd), ==, 0);
    g_assert_true (mm_log_setup ("DEBUG", logfile, FALSE, FALSE, FALSE, TRUE, &error));
    mm_obj_dbg (NULL, "UICC trace test");
    modem = mock_at_modem_new (&peer);
    mm_base_modem_set_valid (MM_BASE_MODEM (modem), TRUE);
    sim = g_object_new (MM_TYPE_SIM_MTK_SOC, MM_BASE_SIM_MODEM, modem,
                        MM_BIND_TO, modem, MM_BASE_SIM_SLOT_NUMBER, 2, "active", TRUE, NULL);
    g_object_set (modem, MM_IFACE_MODEM_SIM, sim, NULL);

    /* A stale slot must be rejected before attempting even EF.DIR. */
    cmd.data = g_bytes_new (NULL, 0);
    task = run (sim, peer, &cmd, NULL);
    g_assert_false (g_task_propagate_boolean (task, &error));
    g_assert_error (error, MM_CORE_ERROR, MM_CORE_ERROR_ABORTED);
    g_clear_error (&error);
    g_clear_object (&task);

    selected = MM_IFACE_MODEM (modem);
    cmd.data = g_bytes_new (NULL, 0);
    task = run (sim, peer, &cmd, open);
    g_assert_true (g_task_propagate_boolean (task, &error));
    g_assert_cmpuint (cmd.channel, ==, 4);
    g_assert_cmpmem (g_bytes_get_data (cmd.response, NULL), g_bytes_get_size (cmd.response), "\x90\x00", 2);
    g_clear_pointer (&cmd.response, g_bytes_unref);
    g_clear_object (&task);

    /* SW1=61 must reach the client unchanged. No automatic replay. */
    cmd.operation = MM_UICC_SEND;
    cmd.data = g_bytes_new_static ("\x00\x88\x00\x81\x01\x00", 6);
    task = run (sim, peer, &cmd, auth);
    g_assert_true (g_task_propagate_boolean (task, &error));
    g_assert_cmpmem (g_bytes_get_data (cmd.response, NULL), g_bytes_get_size (cmd.response), "\x61\x02", 2);
    g_clear_pointer (&cmd.response, g_bytes_unref);
    g_clear_object (&task);

    cmd.data = g_bytes_new_static ("\x00\xc0\x00\x00\x02", 5);
    task = run (sim, peer, &cmd, send);
    g_assert_true (g_task_propagate_boolean (task, &error));
    g_assert_cmpmem (g_bytes_get_data (cmd.response, NULL), g_bytes_get_size (cmd.response), "\xab\xcd\x90\x00", 4);
    g_clear_pointer (&cmd.response, g_bytes_unref);
    g_clear_object (&task);

    cmd.data = g_bytes_new_static ("\x00\xc0\x00\x00\x02", 5);
    task = run (sim, peer, &cmd, malformed);
    g_assert_false (g_task_propagate_boolean (task, &error));
    g_assert_error (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED);
    g_assert_null (strstr (error->message, "ABCD"));
    g_clear_error (&error);
    g_clear_object (&task);

    cmd.operation = MM_UICC_CLOSE;
    task = run (sim, peer, &cmd, failed_close);
    g_assert_false (g_task_propagate_boolean (task, &error));
    g_clear_error (&error);
    g_clear_object (&task);
    task = run (sim, peer, &cmd, retry_close);
    g_assert_true (g_task_propagate_boolean (task, &error));
    g_clear_object (&task);

    cmd.operation = MM_UICC_OPEN;
    cmd.channel = 0;
    cmd.data = g_bytes_new (NULL, 0);
    task = run (sim, peer, &cmd, invalid_record);
    g_assert_false (g_task_propagate_boolean (task, &error));
    g_assert_error (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED);
    g_clear_error (&error);
    g_clear_object (&task);
    cmd.data = g_bytes_new (NULL, 0);
    task = run (sim, peer, &cmd, multiple);
    g_assert_false (g_task_propagate_boolean (task, &error));
    g_assert_error (error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED);
    g_clear_error (&error);
    g_clear_object (&task);
    cmd.data = g_bytes_new (NULL, 0);
    task = run (sim, peer, &cmd, padded);
    g_assert_true (g_task_propagate_boolean (task, &error));
    g_assert_cmpuint (cmd.channel, ==, 4);
    g_clear_pointer (&cmd.response, g_bytes_unref);
    g_clear_object (&task);
    cmd.operation = MM_UICC_CLOSE;
    task = run (sim, peer, &cmd, retry_close);
    g_assert_true (g_task_propagate_boolean (task, &error));
    g_clear_object (&task);

    /* A timeout may leave a channel open with an unknown ID. Do not retry
     * an open or guess a channel to close on a subsequent request. */
    cmd.operation = MM_UICC_OPEN;
    cmd.channel = 0;
    cmd.data = g_bytes_new_static ("\xa0\x00\x00\x00\x87\x10\x02", 7);
    task = run (sim, peer, &cmd, timeout);
    g_assert_false (g_task_propagate_boolean (task, &error));
    g_assert_cmpuint (cmd.channel, ==, 0);
    g_clear_error (&error);
    g_clear_object (&task);
    cmd.data = g_bytes_new (NULL, 0);
    task = run (sim, peer, &cmd, NULL);
    g_assert_false (g_task_propagate_boolean (task, &error));
    g_assert_error (error, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE);
    g_clear_object (&task);

    selected = NULL;
    g_object_set (modem, MM_IFACE_MODEM_SIM, NULL, NULL);
    g_clear_object (&sim);
    mm_port_serial_close (MM_PORT_SERIAL (mm_base_modem_peek_port_primary (MM_BASE_MODEM (modem))));
    g_clear_object (&modem);
    mm_log_shutdown ();

    g_assert_true (g_file_get_contents (logfile, &trace, NULL, &error));
    g_assert_cmpint (unlink (logfile), ==, 0);
    g_assert_nonnull (strstr (trace, "UICC trace test"));
    g_assert_null (strstr (trace, "A0000000871002"));
    g_assert_null (strstr (trace, "408800810100"));
    g_assert_null (strstr (trace, "ABCD9000"));
}

int
main (int argc, char **argv)
{
    const gchar *test_args[] = { argv[0], "--test-session" };

    g_test_init (&argc, &argv, NULL);
    mm_context_init (G_N_ELEMENTS (test_args), (gchar **) test_args);
    g_test_add_func ("/MM/mtk-soc/UICC", test_uicc);
    return g_test_run ();
}
