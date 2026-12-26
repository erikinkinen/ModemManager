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
 * Copyright (C) 2016 Aleksander Morgado <aleksander@gnu.org>
 */

#include <sys/types.h>
#include <string.h>
#include <unistd.h>

#include <glib.h>
#include <glib-object.h>

#include <libmm-glib.h>

#include "test-port-context.h"
#include "test-fixture.h"

/*****************************************************************************/

static void
test_enable_disable (TestFixture *fixture)
{
    GError *error = NULL;
    MMObject *obj;
    MMModem *modem;
    TestPortContext *port0;
    gchar *ports [] = { NULL, NULL };

    /* Create port name, and add process ID so that multiple runs of this test
     * in the same system don't clash with each other */
    ports[0] = g_strdup_printf ("abstract:port0:%ld", (glong) getpid ());
    g_debug ("test service generic: using abstract port at '%s'", ports[0]);

    /* Setup new port context */
    port0 = test_port_context_new (ports[0]);
    test_port_context_load_commands (port0, COMMON_GSM_PORT_CONF);
    test_port_context_start (port0);

    /* Ensure no modem is modem exported */
    test_fixture_no_modem (fixture);

    /* Set the test profile */
    test_fixture_set_profile (fixture,
                              "test-enable-disable",
                              "generic",
                              (const gchar *const *)ports);

    /* Wait and get the modem object */
    obj = test_fixture_get_modem (fixture);

    /* Get Modem interface, and enable */
    modem = mm_object_get_modem (obj);
    g_assert (modem != NULL);
    mm_modem_enable_sync (modem, NULL, &error);
    g_assert_no_error (error);

    /* And disable */
    mm_modem_disable_sync (modem, NULL, &error);
    g_assert_no_error (error);

    g_object_unref (modem);
    g_object_unref (obj);

    /* Stop port context */
    test_port_context_stop (port0);
    test_port_context_free (port0);

    g_free (ports[0]);
}

/*****************************************************************************/

static void
mock_csim (TestPortContext *port, const gchar *command, const gchar *response)
{
    g_autofree gchar *at = g_strdup_printf ("AT+CSIM=%" G_GSIZE_FORMAT ",\"%s\"", strlen (command), command);
    g_autofree gchar *reply = g_strdup_printf ("\r\n+CSIM: %" G_GSIZE_FORMAT ",\"%s\"\r\n\r\nOK\r\n",
                                               strlen (response), response);

    test_port_context_set_command (port, at, reply);
}

static void
wait_for_closes (TestPortContext *port, guint count)
{
    const gchar *close = "AT+CSIM=10,\"0070800100\"";
    gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;

    while (test_port_context_command_count (port, close) < count && g_get_monotonic_time () < deadline)
        g_usleep (10000);
    g_assert_cmpuint (test_port_context_command_count (port, close), ==, count);
}

static gchar *
run_uicc_cli (const gchar *path, const gchar *option, gboolean success)
{
    const gchar *argv[] = { MMCLI_PATH, "--test-session", "-i", path, "-J", option, NULL };
    g_autoptr(GSubprocess) process = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *output = NULL;
    g_autofree gchar *err = NULL;

    process = g_subprocess_newv (argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &error);
    g_assert_no_error (error);
    g_subprocess_communicate_utf8 (process, NULL, NULL, &output, &err, &error);
    g_assert_no_error (error);
    if (g_subprocess_get_successful (process) != success)
        g_error ("mmcli %s: %s %s", option, output, err);
    return success ? g_steal_pointer (&output) : g_steal_pointer (&err);
}

/* Lose only the open reply. The server has allocated a real channel in the
 * test modem, and the calling bus connection stays alive throughout. */
static GDBusMessage *
drop_open_reply (GDBusConnection *connection, GDBusMessage *message, gboolean incoming, gpointer user_data)
{
    if (incoming && g_dbus_message_get_message_type (message) == G_DBUS_MESSAGE_TYPE_METHOD_RETURN &&
        g_str_equal (g_dbus_message_get_signature (message), "oyay")) {
        if (user_data)
            g_cancellable_cancel (G_CANCELLABLE (user_data));
        g_object_unref (message);
        return NULL;
    }
    return message;
}

static void
save_open_result (GObject *source, GAsyncResult *res, gpointer user_data)
{
    GAsyncResult **result = user_data;

    *result = g_object_ref (res);
}

static void
test_uicc (TestFixture *fixture)
{
    static const guint8 usim[] = { 0xa0, 0x00, 0x00, 0x00, 0x87, 0x10, 0x02 };
    const gchar *acl_select = "01A40004026F57";
    const gchar *app_select = "01A4040407A0000000871002";
    g_autofree gchar *name = g_strdup_printf ("abstract:uicc:%ld", (glong) getpid ());
    const gchar *ports[] = { name, NULL };
    TestPortContext *port = test_port_context_new (name);
    g_autoptr(MMObject) obj = NULL;
    g_autoptr(MMSim) sim = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GDBusConnection) other = NULL;
    g_autoptr(MMUiccChannel) channel = NULL;
    g_autoptr(GBytes) aid = g_bytes_new_static (usim, sizeof (usim));
    g_autoptr(GVariant) reply = NULL;
    g_autofree gchar *output = NULL;
    g_autoptr(GString) block = g_string_new ("02DD0904696E657403696F74DD00");
    const gchar *path;

    test_port_context_load_commands (port, COMMON_GSM_PORT_CONF);
    test_port_context_set_command (port, "AT+CGMI", "\r\nSIMCOM INCORPORATED\r\n\r\nOK\r\n");
    test_port_context_set_command (port, "AT+CGMM", "\r\nSIM7672G-LNGV\r\n\r\nOK\r\n");
    test_port_context_set_command (port, "AT+CSIMSLEEP?", "\r\n+CSIMSLEEP: 1\r\n\r\nOK\r\n");
    test_port_context_set_command (port, "AT+CSIMSLEEP=0", "\r\nOK\r\n");
    test_port_context_set_command (port, "AT+CSIMSLEEP=1", "\r\nOK\r\n");
    test_port_context_set_command (port, "AT+CRSM=178,12032,1,4,0", "\r\n+CRSM: 108,14,\"\"\r\n\r\nOK\r\n");
    test_port_context_set_command (port, "AT+CRSM=178,12032,1,4,14", "\r\n+CRSM: 144,0,\"610A4F08A0000000871002A1FFFF\"\r\n\r\nOK\r\n");
    test_port_context_set_command (port, "AT+CRSM=178,12032,2,4,14", "\r\n+CRSM: 144,0,\"0000000000000000000000000000\"\r\n\r\nOK\r\n");
    test_port_context_set_command (port, "AT+CRSM=178,12032,3,4,14", "\r\n+CRSM: 144,0,\"61094F07A0000000871004000000\"\r\n\r\nOK\r\n");
    test_port_context_set_command (port, "AT+CRSM=178,12032,4,4,14", "\r\n+CRSM: 106,131,\"\"\r\n\r\nOK\r\n");
    mock_csim (port, "01A4040408A0000000871002A1", "9000");
    mock_csim (port, "0070000001", "019000");
    mock_csim (port, app_select, "9000");
    mock_csim (port, "0070800100", "9000");
    mock_csim (port, "01A40004026F38", "6106");
    mock_csim (port, "01C0000006", "6204800200069000");
    mock_csim (port, "01B0000006", "6C05");
    mock_csim (port, "01B0000005", "00000000049000");
    mock_csim (port, "01B0000501", "009000");
    mock_csim (port, "01A40004026F56", "6204800200019000");
    mock_csim (port, "01B0000001", "049000");
    mock_csim (port, acl_select, "6204800201049000");
    while (block->len < 512)
        g_string_append (block, "FF");
    g_string_append (block, "9000");
    mock_csim (port, "01B0000000", block->str);
    mock_csim (port, "01B0010004", "FFFFFFFF9000");
    mock_csim (port, "01CA000000", "006A82");
    test_port_context_start (port);
    test_fixture_set_profile (fixture, "test-uicc", "generic", ports);
    obj = test_fixture_get_modem (fixture);
    sim = mm_modem_get_sim_sync (mm_object_peek_modem (obj), NULL, &error);
    g_assert_no_error (error);
    path = mm_sim_get_path (sim);

    output = run_uicc_cli (path, "--sim-get-atr", FALSE);
    g_assert_nonnull (strstr (output, "Unsupported"));
    g_clear_pointer (&output, g_free);
    output = run_uicc_cli (path, "--sim-set-terminal-capabilities=none", FALSE);
    g_assert_nonnull (strstr (output, "Unsupported"));
    g_clear_pointer (&output, g_free);
    output = run_uicc_cli (path, "--sim-set-passthrough=unknown", FALSE);
    g_assert_nonnull (strstr (output, "on or off"));
    g_clear_pointer (&output, g_free);

    output = run_uicc_cli (path, "--sim-list-allowed-apns", TRUE);
    g_assert_nonnull (strstr (output, "\"enabled\""));
    g_assert_nonnull (strstr (output, "\"inet.iot\""));
    g_assert_nonnull (strstr (output, "\"listed\""));
    g_clear_pointer (&output, g_free);
    wait_for_closes (port, 1);
    g_assert_cmpuint (test_port_context_command_position (port, "AT+CSIMSLEEP=0"), <,
                      test_port_context_command_position (port, "AT+CRSM=178,12032,1,4,0"));

    mock_csim (port, "01B0000001", "009000");
    output = run_uicc_cli (path, "--sim-list-allowed-apns", TRUE);
    g_assert_nonnull (strstr (output, "\"disabled\""));
    g_assert_nonnull (strstr (output, "\"inet.iot\""));
    g_clear_pointer (&output, g_free);
    mock_csim (port, "01B0000005", "00000000009000");
    output = run_uicc_cli (path, "--sim-list-allowed-apns", TRUE);
    g_assert_nonnull (strstr (output, "\"unavailable\""));
    g_assert_null (strstr (output, "inet.iot"));
    g_assert_cmpuint (test_port_context_command_count (port, "AT+CSIM=14,\"01A40004026F57\""), ==, 2);
    g_clear_pointer (&output, g_free);

    mock_csim (port, "01B0000005", "00000000049000");
    mock_csim (port, acl_select, "6204800200039000");
    mock_csim (port, "01B0000003", "01DD0F9000");
    output = run_uicc_cli (path, "--sim-list-allowed-apns", FALSE);
    g_assert_nonnull (strstr (output, "Malformed"));
    g_clear_pointer (&output, g_free);
    mock_csim (port, "01B0000003", "00FFFF9000");
    output = run_uicc_cli (path, "--sim-list-allowed-apns", TRUE);
    g_assert_nonnull (strstr (output, "\"absent\""));
    g_assert_null (strstr (output, "inet.iot"));
    g_clear_pointer (&output, g_free);

    output = run_uicc_cli (path, "--sim-send-apdu=A0000000871002,00CA000000,00CA000000", TRUE);
    g_assert_nonnull (strstr (output, "\"006A82\""));
    g_assert_cmpuint (test_port_context_command_count (port, "AT+CSIM=10,\"01CA000000\""), ==, 2);
    g_clear_pointer (&output, g_free);
    output = run_uicc_cli (path, "--sim-send-apdu=A0000000871002,0070000001", FALSE);
    g_assert_nonnull (strstr (output, "MANAGE CHANNEL"));
    g_clear_pointer (&output, g_free);
    mock_csim (port, app_select, "6A82");
    output = run_uicc_cli (path, "--sim-list-allowed-apns=A0000000871002", FALSE);
    g_assert_nonnull (strstr (output, "6A82"));
    g_clear_pointer (&output, g_free);
    wait_for_closes (port, 8);
    mock_csim (port, app_select, "9000");

    channel = mm_sim_open_uicc_channel_sync (sim, aid, 0x04, 0, NULL, NULL, &error);
    g_assert_no_error (error);
    g_assert_cmpuint (mm_uicc_channel_get_session_id (channel), ==, 1);
    other = g_dbus_connection_new_for_address_sync (g_test_dbus_get_bus_address (fixture->dbus),
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &error);
    g_assert_no_error (error);
    reply = g_dbus_connection_call_sync (other, MM_DBUS_SERVICE, mm_uicc_channel_get_path (channel),
        "org.freedesktop.ModemManager1.UiccChannel", "Close", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 1000, NULL, &error);
    g_assert_error (error, MM_CORE_ERROR, MM_CORE_ERROR_UNAUTHORIZED);
    g_clear_error (&error);
    g_assert_null (reply);
    reply = g_dbus_connection_call_sync (other, MM_DBUS_SERVICE, mm_uicc_channel_get_path (channel),
        "org.freedesktop.ModemManager1.UiccChannel", "SendApdu",
        g_variant_new ("(@ay)", g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, usim, sizeof (usim), 1)), NULL,
        G_DBUS_CALL_FLAGS_NONE, 1000, NULL, &error);
    g_assert_error (error, MM_CORE_ERROR, MM_CORE_ERROR_UNAUTHORIZED);
    g_clear_error (&error);
    g_assert_null (reply);
    g_assert_true (mm_uicc_channel_close_sync (channel, NULL, &error));
    g_assert_no_error (error);

    reply = g_dbus_connection_call_sync (other, MM_DBUS_SERVICE, path, "org.freedesktop.ModemManager1.Sim.Uicc",
        "OpenChannel", g_variant_new ("(@ayyu)", g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, usim, sizeof (usim), 1), 4, 0u),
        G_VARIANT_TYPE ("(oyay)"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &error);
    g_assert_no_error (error);
    g_assert_nonnull (reply);
    g_dbus_connection_close_sync (other, NULL, &error);
    g_assert_no_error (error);
    wait_for_closes (port, 10);
    {
        gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;

        while (test_port_context_command_count (port, "AT+CSIMSLEEP=1") < 10 &&
               g_get_monotonic_time () < deadline)
            g_usleep (10000);
        g_assert_cmpuint (test_port_context_command_count (port, "AT+CSIMSLEEP=0"), ==, 10);
        g_assert_cmpuint (test_port_context_command_count (port, "AT+CSIMSLEEP=1"), ==, 10);
    }

    test_port_context_set_command (port, "AT+CSIMSLEEP?", "\r\n+CSIMSLEEP: 0\r\n\r\nOK\r\n");
    g_clear_object (&channel);
    channel = mm_sim_open_uicc_channel_sync (sim, aid, 0x04, 0, NULL, NULL, &error);
    g_assert_no_error (error);
    g_assert_true (mm_uicc_channel_close_sync (channel, NULL, &error));
    g_assert_no_error (error);
    g_assert_cmpuint (test_port_context_command_count (port, "AT+CSIMSLEEP=1"), ==, 10);

    /* Both users share one wake interval. Closing the first channel must
     * leave the second usable. */
    {
        g_autoptr(MMUiccChannel) second = NULL;
        g_autoptr(GBytes) read = g_bytes_new_static ("\x00\xca\x00\x00\x00", 5);
        g_autoptr(GBytes) response = NULL;
        g_autoptr(GVariant) property = NULL;
        g_autoptr(GVariant) value = NULL;

        test_port_context_set_command (port, "AT+CSIMSLEEP?", "\r\n+CSIMSLEEP: 1\r\n\r\nOK\r\n");
        g_clear_object (&channel);
        channel = mm_sim_open_uicc_channel_sync (sim, aid, 0x04, 0, NULL, NULL, &error);
        g_assert_no_error (error);
        mock_csim (port, "0070000001", "029000");
        mock_csim (port, "02A4040407A0000000871002", "9000");
        mock_csim (port, "02CA000000", "9000");
        mock_csim (port, "0070800200", "9000");
        second = mm_sim_open_uicc_channel_sync (sim, aid, 0x04, 0, NULL, NULL, &error);
        g_assert_no_error (error);
        g_assert_cmpuint (mm_uicc_channel_get_session_id (second), ==, 2);
        property = g_dbus_connection_call_sync (g_dbus_proxy_get_connection (G_DBUS_PROXY (sim)),
            MM_DBUS_SERVICE, mm_uicc_channel_get_path (second), "org.freedesktop.DBus.Properties", "Get",
            g_variant_new ("(ss)", "org.freedesktop.ModemManager1.UiccChannel", "SessionId"),
            G_VARIANT_TYPE ("(v)"), G_DBUS_CALL_FLAGS_NONE, 1000, NULL, &error);
        g_assert_no_error (error);
        g_variant_get (property, "(v)", &value);
        g_assert_cmpuint (g_variant_get_byte (value), ==, 2);
        g_assert_cmpuint (test_port_context_command_count (port, "AT+CSIMSLEEP=0"), ==, 11);
        g_assert_true (mm_uicc_channel_close_sync (channel, NULL, &error));
        g_assert_no_error (error);
        g_assert_cmpuint (test_port_context_command_count (port, "AT+CSIMSLEEP=1"), ==, 10);
        response = mm_uicc_channel_send_apdu_sync (second, read, NULL, &error);
        g_assert_no_error (error);
        g_assert_cmpuint (g_bytes_get_size (response), ==, 2);
        g_assert_true (mm_uicc_channel_close_sync (second, NULL, &error));
        g_assert_no_error (error);
        g_assert_cmpuint (test_port_context_command_count (port, "AT+CSIMSLEEP=1"), ==, 11);
    }

    {
        GDBusConnection *connection = g_dbus_proxy_get_connection (G_DBUS_PROXY (sim));
        g_autoptr(GCancellable) cancellable = g_cancellable_new ();
        g_autoptr(GAsyncResult) result = NULL;
        guint closes = test_port_context_command_count (port, "AT+CSIM=10,\"0070800100\"");
        guint filter;

        mock_csim (port, "0070000001", "019000");
        g_clear_object (&channel);
        g_dbus_proxy_set_default_timeout (G_DBUS_PROXY (sim), 500);
        filter = g_dbus_connection_add_filter (connection, drop_open_reply, NULL, NULL);
        channel = mm_sim_open_uicc_channel_sync (sim, aid, 0x04, 1, NULL, NULL, &error);
        g_assert_null (channel);
        g_assert_error (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
        g_clear_error (&error);
        g_dbus_connection_remove_filter (connection, filter);
        wait_for_closes (port, ++closes);

        g_dbus_proxy_set_default_timeout (G_DBUS_PROXY (sim), 5000);
        filter = g_dbus_connection_add_filter (connection, drop_open_reply, g_object_ref (cancellable), g_object_unref);
        mm_sim_open_uicc_channel (sim, aid, 0x04, 1, cancellable, save_open_result, &result);
        while (!result)
            g_main_context_iteration (NULL, TRUE);
        channel = mm_sim_open_uicc_channel_finish (sim, result, NULL, &error);
        g_assert_null (channel);
        g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_clear_error (&error);
        g_dbus_connection_remove_filter (connection, filter);
        wait_for_closes (port, ++closes);
    }

    /* An eUICC management application can be selected even when EF.DIR
     * supplies no USIM. The class and payload come from the caller. */
    {
        const gchar *read_dir = "AT+CRSM=178,12032,1,4,0";
        guint        dir_reads = test_port_context_command_count (port, read_dir);

        test_port_context_set_command (port, read_dir, "\r\n+CRSM: 106,130,\"\"\r\n\r\nOK\r\n");
        mock_csim (port, "01A4040410A0000005591010FFFFFFFF8900000100", "9000");
        mock_csim (port, "09CA000002DEAD", "BEEF9000");
        g_clear_pointer (&output, g_free);
        output = run_uicc_cli (path, "--sim-send-apdu=A0000005591010FFFFFFFF8900000100,08CA000002DEAD", TRUE);
        g_assert_nonnull (strstr (output, "\"BEEF9000\""));
        g_assert_cmpuint (test_port_context_command_count (port, read_dir), ==, dir_reads);
    }

    test_port_context_stop (port);
    test_port_context_free (port);
}

/*****************************************************************************/

int main (int   argc,
          char *argv[])
{
    g_test_init (&argc, &argv, NULL);

    TEST_ADD ("/MM/Service/Generic/enable-disable", test_enable_disable);
    TEST_ADD ("/MM/Service/Generic/uicc", test_uicc);

    return g_test_run ();
}
