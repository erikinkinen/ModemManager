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
 * Copyright (C) 2025 Dan Williams <dan@ioncontrol.co>
 */

#include <glib.h>
#include <glib-object.h>
#include <gio/gunixsocketaddress.h>
#include <string.h>
#include <stdio.h>
#include <locale.h>

#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-base-call.h"
#include "mm-broadband-modem.h"
#include "mm-context.h"
#include "mm-call-list.h"
#include "mm-iface-modem-voice.h"
#include "mm-kernel-device-generic.h"
#include "fake-modem.h"
#include "fake-call.h"
#include "mm-log.h"
#include "mm-test-utils.h"

/****************************************************************/
/* Make the linker happy */

#if defined WITH_QMI

typedef struct MMBroadbandModemQmi MMBroadbandModemQmi;
GType mm_broadband_modem_qmi_get_type (void);
MMPortQmi *mm_broadband_modem_qmi_peek_port_qmi (MMBroadbandModemQmi *self);

GType
mm_broadband_modem_qmi_get_type (void)
{
    return G_TYPE_INVALID;
}

MMPortQmi *
mm_broadband_modem_qmi_peek_port_qmi (MMBroadbandModemQmi *self)
{
    return NULL;
}

#endif /* WITH_QMI */

#if defined WITH_MBIM

typedef struct MMBroadbandModemMbim MMBroadbandModemMbim;
GType mm_broadband_modem_mbim_get_type (void);
MMPortMbim *mm_broadband_modem_mbim_peek_port_mbim (MMBroadbandModemMbim *self);

GType
mm_broadband_modem_mbim_get_type (void)
{
    return G_TYPE_INVALID;
}

MMPortMbim *
mm_broadband_modem_mbim_peek_port_mbim (MMBroadbandModemMbim *self)
{
    return NULL;
}

#endif /* WITH_MBIM */

/****************************************************************/

typedef struct {
    const gchar *desc;

    const gchar *start_error_msg;
    const gchar *accept_error_msg;
    const gchar *deflect_error_msg;
    const gchar *hangup_error_msg;

    const gchar *number;

    /* DTMF */
    const gchar *dtmf_error_msg;
    const gchar *dtmf_stop_error_msg;
    const guint  dtmf_accept_len; /* how many chars modem can accept at a time */
    const guint  dtmf_tone_duration;
    const gchar *dtmf;
    const guint  dtmf_min_duration;
} Testcase;

typedef struct {
    GTestDBus *dbus;
    GDBusConnection *connection;
    GMainLoop *loop;
    guint name_id;

    MmGdbusModemVoice *voice_proxy;
    MMFakeModem *modem;

    MmGdbusCall *call_proxy;
    MMFakeCall  *call;

    GError *error;

    const Testcase *tc;
} TestFixture;

/****************************************************************/

static MMFakeCall *
get_call (TestFixture *tf)
{
    MMCallList  *list;
    MMFakeCall  *call;
    const gchar *call_path;

    list = mm_fake_modem_get_call_list (tf->modem);
    g_assert (list);

    g_assert (tf->call_proxy);
    call_path = g_dbus_proxy_get_object_path (G_DBUS_PROXY (tf->call_proxy));
    call = (MMFakeCall *) mm_call_list_get_call (list, call_path);
    g_assert (call);
    return call;
}

/****************************************************************/

static void
dtmf_send_ready (MmGdbusCall *call,
                 GAsyncResult *res,
                 TestFixture *tf)
{
    if (!mm_gdbus_call_call_send_dtmf_finish (call, res, &tf->error))
        g_assert_true (tf->error);
    g_main_loop_quit (tf->loop);
}

static void
dtmf_call_start_ready (MmGdbusCall *call,
                       GAsyncResult *res,
                       TestFixture *tf)
{
    gboolean          success;
    g_autoptr(GError) error = NULL;
    const MMCallInfo        cinfo = {
        .index = 1,
        .number = (gchar *) tf->tc->number,
        .direction = MM_CALL_DIRECTION_OUTGOING,
        .state = MM_CALL_STATE_ACTIVE,
    };

    success = mm_gdbus_call_call_start_finish (call, res, &error);
    g_assert_no_error (error);
    g_assert_true (success);

    /* Set the call active */
    mm_iface_modem_voice_report_call (MM_IFACE_MODEM_VOICE (tf->modem), &cinfo);
    g_main_loop_quit (tf->loop);
}

static void
dtmf_proxy_ready (gpointer unused,
                  GAsyncResult *res,
                  TestFixture *tf)
{
    g_autoptr(GError)     error = NULL;
    g_autoptr(MMCallList) list = NULL;

    tf->call_proxy = mm_gdbus_call_proxy_new_for_bus_finish (res, &error);
    g_assert_no_error (error);
    g_assert (tf->call_proxy);
    g_main_loop_quit (tf->loop);
}

static void
dtmf_create_call_ready (MMIfaceModemVoice *self,
                        GAsyncResult *res,
                        TestFixture  *tf)
{
    g_autoptr(GError)  error = NULL;
    g_autofree gchar  *call_path = NULL;
    gboolean           success;

    success = mm_gdbus_modem_voice_call_create_call_finish (MM_GDBUS_MODEM_VOICE (self),
                                                            &call_path,
                                                            res,
                                                            &error);
    g_assert_true (success);
    g_assert_no_error (error);

    /* Create our call proxy */
    mm_gdbus_call_proxy_new_for_bus (G_BUS_TYPE_SESSION,
                                     G_DBUS_PROXY_FLAGS_NONE,
                                     "org.freedesktop.ModemManager1",
                                     call_path,
                                     NULL,
                                     (GAsyncReadyCallback) dtmf_proxy_ready,
                                     tf);
}

static void
test_dtmf (TestFixture *tf, const Testcase *tc, gboolean test_stop)
{
    g_autoptr(GError)            error = NULL;
    g_autoptr(GVariant)          dictionary = NULL;
    g_autoptr(MMCallProperties)  call_props = NULL;
    MMFakeCall                  *call;
    guint                        dtmf_len_no_pause = 0;
    const gchar                 *p;
    gint64                       call_start_time;

    tf->tc = tc;

    call_props = mm_call_properties_new ();
    mm_call_properties_set_number (call_props, tf->tc->number);
    mm_call_properties_set_dtmf_tone_duration (call_props, tf->tc->dtmf_tone_duration);
    dictionary = mm_call_properties_get_dictionary (call_props);

    /* Create the voice call we'll use for DTMF */
    mm_gdbus_modem_voice_call_create_call (tf->voice_proxy,
                                           dictionary,
                                           NULL,
                                           (GAsyncReadyCallback)dtmf_create_call_ready,
                                           tf);
    g_main_loop_run (tf->loop);

    /* start the voice call */
    mm_gdbus_call_call_start (tf->call_proxy,
                              NULL,
                              (GAsyncReadyCallback) dtmf_call_start_ready,
                              tf);
    g_main_loop_run (tf->loop);

    /* Get the call and copy expectations into it */
    call = get_call (tf);
    call->priv->dtmf_accept_len = tf->tc->dtmf_accept_len;
    call->priv->start_error_msg = tf->tc->start_error_msg;
    call->priv->accept_error_msg = tf->tc->accept_error_msg;
    call->priv->deflect_error_msg = tf->tc->deflect_error_msg;
    call->priv->hangup_error_msg = tf->tc->hangup_error_msg;
    call->priv->dtmf_error_msg = tf->tc->dtmf_error_msg;
    call->priv->dtmf_stop_error_msg = tf->tc->dtmf_stop_error_msg;

    mm_fake_call_enable_dtmf_stop (call, test_stop);

g_message ("####### about to run %s", tf->tc->desc);
    /* Run the test */
    call_start_time = g_get_real_time ();
    mm_gdbus_call_call_send_dtmf (tf->call_proxy,
                                  tf->tc->dtmf,
                                  NULL,
                                  (GAsyncReadyCallback) dtmf_send_ready,
                                  tf);
    g_main_loop_run (tf->loop);

    /* Validate results */
    if (tf->tc->start_error_msg)
        mm_assert_error_str (tf->error, tf->tc->start_error_msg);
    else if (tf->tc->accept_error_msg)
        mm_assert_error_str (tf->error, tf->tc->accept_error_msg);
    else if (tf->tc->deflect_error_msg)
        mm_assert_error_str (tf->error, tf->tc->deflect_error_msg);
    else if (tf->tc->hangup_error_msg)
        mm_assert_error_str (tf->error, tf->tc->hangup_error_msg);
    else if (tf->tc->dtmf_error_msg)
        mm_assert_error_str (tf->error, tf->tc->dtmf_error_msg);
    else if (test_stop && tf->tc->dtmf_stop_error_msg)
        mm_assert_error_str (tf->error, tf->tc->dtmf_stop_error_msg);
    else {
        p = tf->tc->dtmf;
        while (*p++) {
            if (*p != MM_CALL_DTMF_PAUSE_CHAR)
                dtmf_len_no_pause++;
        }
        g_assert_cmpint (strlen (call->priv->dtmf_sent->str), ==, dtmf_len_no_pause);

        if (tf->tc->dtmf_min_duration) {
            g_assert_cmpint (call_start_time + (tf->tc->dtmf_min_duration * G_USEC_PER_SEC), <=, g_get_real_time ());
        }
    }
    if (test_stop && !tf->tc->dtmf_error_msg)
        g_assert_true (call->priv->dtmf_stop_called);
}

static void
test_dtmf_nostop (TestFixture *tf, gconstpointer user_data)
{
    test_dtmf (tf, (const Testcase *) user_data, FALSE);
}

static void
test_dtmf_need_stop (TestFixture *tf, gconstpointer user_data)
{
    test_dtmf (tf, (const Testcase *) user_data, TRUE);
}

/************************************************************/

static void
on_bus_acquired (GDBusConnection *connection,
                 const gchar     *name,
                 TestFixture     *tf)
{
    tf->connection = connection;
}

static void
name_acquired_cb (GDBusConnection *connection,
                  const gchar *name,
                  TestFixture *tf)
{
    g_main_loop_quit (tf->loop);
}

static void
voice_init_ready (MMIfaceModemVoice *_self,
                  GAsyncResult      *result,
                  TestFixture       *tf)
{
    g_autoptr(GError)  error = NULL;
    gboolean           success;

    success = mm_iface_modem_voice_initialize_finish (_self, result, &error);
    g_assert_no_error (error);
    g_assert (success);
    g_main_loop_quit (tf->loop);
}

static void
voice_proxy_ready (gpointer unused,
                   GAsyncResult *res,
                   TestFixture *tf)
{
    g_autoptr(GError) error = NULL;

    tf->voice_proxy = mm_gdbus_modem_voice_proxy_new_for_bus_finish (res, &error);
    g_assert_no_error (error);
    g_assert (tf->voice_proxy);
    g_main_loop_quit (tf->loop);
}

static void
test_fixture_setup (TestFixture *tf, gconstpointer unused)
{
    g_autoptr(GError) error = NULL;
    gboolean          success;

    success = mm_log_setup (mm_context_get_log_level (),
                            mm_context_get_log_file (),
                            mm_context_get_log_journal (),
                            mm_context_get_log_timestamps (),
                            mm_context_get_log_relative_timestamps (),
                            mm_context_get_log_personal_info (),
                            &error);
    g_assert_no_error (error);
    g_assert (success);

    tf->loop = g_main_loop_new (NULL, FALSE);

    /* Create the global dbus-daemon for this test suite */
    tf->dbus = g_test_dbus_new (G_TEST_DBUS_NONE);
    g_assert (tf->dbus);

    /* Add the private directory with our in-tree service files,
     * TEST_SERVICES is defined by the build system to point
     * to the right directory. */
    g_test_dbus_add_service_dir (tf->dbus, TEST_SERVICES);

    /* Start the private DBus daemon */
    g_test_dbus_up (tf->dbus);

    /* Acquire name, don't allow replacement */
    tf->name_id = g_bus_own_name (G_BUS_TYPE_SESSION,
                                  MM_DBUS_SERVICE,
                                  G_BUS_NAME_OWNER_FLAGS_NONE,
                                  (GBusAcquiredCallback) on_bus_acquired,
                                  (GBusNameAcquiredCallback) name_acquired_cb,
                                  NULL,
                                  tf,
                                  NULL);
    /* Wait for name acquired */
    g_main_loop_run (tf->loop);

    /* Create and export the server-side modem voice interface */
    g_assert (tf->connection);
    tf->modem = mm_fake_modem_new (tf->connection);
    mm_iface_modem_voice_initialize (MM_IFACE_MODEM_VOICE (tf->modem),
                                     NULL,
                                     (GAsyncReadyCallback) voice_init_ready,
                                     tf);
    g_main_loop_run (tf->loop);

    if (!mm_fake_modem_export_interfaces (tf->modem, &error))
        g_assert_no_error (error);

    /* Create client-side modem proxy */
    mm_gdbus_modem_voice_proxy_new_for_bus (G_BUS_TYPE_SESSION,
                                            G_DBUS_PROXY_FLAGS_NONE,
                                            "org.freedesktop.ModemManager1",
                                            mm_fake_modem_get_path (tf->modem),
                                            NULL,
                                            (GAsyncReadyCallback) voice_proxy_ready,
                                            tf);
    g_main_loop_run (tf->loop);
}

static void
test_fixture_cleanup (TestFixture *tf, gconstpointer unused)
{
    g_bus_unown_name (tf->name_id);
    mm_iface_modem_voice_shutdown (MM_IFACE_MODEM_VOICE (tf->modem));

    g_clear_error (&tf->error);

    g_clear_object (&tf->call_proxy);
    g_clear_object (&tf->call);
    g_clear_object (&tf->voice_proxy);
    /* Run dispose to break a ref cycle in case there's still a FakeCall hanging around */
    g_object_run_dispose (G_OBJECT (tf->modem));
    g_clear_object (&tf->modem);
    g_dbus_connection_close_sync (tf->connection, NULL, NULL);
    g_test_dbus_stop (tf->dbus);
    g_test_dbus_down (tf->dbus);
    g_clear_object (&tf->dbus);
    g_main_loop_unref (tf->loop);
    mm_log_shutdown ();
}

/****************************************************************/

/****************************************************************/
/* Run the real Voice and Call D-Bus handlers against a separate bus
 * connection implementing the external provider XML. */

#define IMS_NAME "org.freedesktop.ModemManager1.IMSProvider"
#define IMS_PATH "/org/freedesktop/ModemManager1/IMSProvider"
#define VOICE_IFACE "org.freedesktop.ModemManager1.Modem.Voice"
#define CALL_IFACE "org.freedesktop.ModemManager1.Call"
#define TEST_NUMBER "+358401234567"

typedef struct {
    GDBusConnection *bus;
    const gchar     *modem;
    gboolean         registered;
    const gchar     *direction;
    const gchar     *state;
    const gchar     *uni;
    const gchar     *reason;
    guint            status_reads;
    guint            snapshots;
    guint            dials;
    guint            accepts;
    guint            hangups;
    guint            tones;
    guint            holds;
    gboolean         held;
    gboolean         reject_hold;
    gboolean         delay_hold;
    gboolean         second_call;
    gboolean         fail_dial;
    gboolean         delay_dial;
    GDBusMethodInvocation *dial;
    GDBusMethodInvocation *hold;
} Provider;

static void
notify_changed (Provider *provider)
{
    g_assert_true (g_dbus_connection_emit_signal (provider->bus, NULL, IMS_PATH, IMS_NAME,
                                                   "Changed", NULL, NULL));
}

static void
provider_method (GDBusConnection       *connection,
                 const gchar           *sender,
                 const gchar           *path,
                 const gchar           *interface,
                 const gchar           *method,
                 GVariant              *parameters,
                 GDBusMethodInvocation *invocation,
                 gpointer               user_data)
{
    Provider *p = user_data;
    const gchar *id;

    if (g_str_equal (method, "GetStatus")) {
        GVariantBuilder status;

        p->status_reads++;
        g_variant_builder_init (&status, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add (&status, "{sv}", "modem", g_variant_new_object_path (p->modem));
        g_variant_builder_add (&status, "{sv}", "registered", g_variant_new_boolean (p->registered));
        g_dbus_method_invocation_return_value (invocation, g_variant_new ("(a{sv})", &status));
        return;
    }
    if (g_str_equal (method, "GetCalls")) {
        GVariantBuilder calls;
        GVariantBuilder dict;

        p->snapshots++;
        g_variant_builder_init (&calls, G_VARIANT_TYPE ("aa{sv}"));
        if (p->state) {
            g_variant_builder_init (&dict, G_VARIANT_TYPE_VARDICT);
            g_variant_builder_add (&dict, "{sv}", "uni", g_variant_new_string (p->uni));
            g_variant_builder_add (&dict, "{sv}", "direction", g_variant_new_string (p->direction));
            g_variant_builder_add (&dict, "{sv}", "number", g_variant_new_string (TEST_NUMBER));
            g_variant_builder_add (&dict, "{sv}", "state", g_variant_new_string (p->state));
            g_variant_builder_add (&dict, "{sv}", "reason", g_variant_new_string (p->reason ? p->reason : "refused-or-busy"));
            g_variant_builder_add_value (&calls, g_variant_builder_end (&dict));
        }
        if (p->second_call)
            g_variant_builder_add_parsed (&calls, "{'uni': <'other'>, 'direction': <'incoming'>,"
                                          " 'number': <''>, 'state': <'held'>, 'reason': <'held'>}");
        g_dbus_method_invocation_return_value (invocation, g_variant_new ("(aa{sv})", &calls));
        return;
    }

    g_variant_get_child (parameters, 0, "&s", &id);
    if (g_str_equal (method, "Dial")) {
        p->dials++;
        g_assert_cmpstr (id, ==, TEST_NUMBER);
        if (p->fail_dial) {
            g_dbus_method_invocation_return_dbus_error (invocation, IMS_NAME ".Failed", "Dial failed");
            return;
        }
        p->direction = "outgoing";
        p->state = "ringing";
        /* The invalidation deliberately races the method reply. */
        notify_changed (p);
        if (p->delay_dial)
            p->dial = invocation;
        else
            g_dbus_method_invocation_return_value (invocation, g_variant_new ("(s)", p->uni));
        return;
    }

    g_assert_cmpstr (id, ==, p->uni);
    if (g_str_equal (method, "SetHeld")) {
        p->holds++;
        g_variant_get_child (parameters, 1, "b", &p->held);
        if (p->reject_hold) {
            g_dbus_method_invocation_return_dbus_error (invocation, IMS_NAME ".Failed", "SetHeld failed");
            return;
        }
        p->reason = NULL;
        if (p->delay_hold) {
            p->hold = invocation;
            return;
        }
    } else if (g_str_equal (method, "Accept"))
        p->accepts++;
    else if (g_str_equal (method, "HangUp")) {
        p->hangups++;
        p->state = NULL;
        notify_changed (p);
    } else if (g_str_equal (method, "SendDtmf")) {
        const gchar *tones;

        g_variant_get_child (parameters, 1, "&s", &tones);
        g_assert_cmpstr (tones, ==, "12#");
        p->tones++;
    } else
        g_assert_not_reached ();
    g_dbus_method_invocation_return_value (invocation, NULL);
}

static void
provider_start (Provider *p, GTestDBus *bus)
{
    static const GDBusInterfaceVTable vtable = { .method_call = provider_method };
    g_autoptr(GDBusNodeInfo) node = NULL;
    g_autoptr(GVariant) result = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *xml = NULL;
    guint registration;
    guint32 reply;

    g_assert_true (g_file_get_contents (IMS_PROVIDER_XML, &xml, NULL, &error));
    node = g_dbus_node_info_new_for_xml (xml, &error);
    g_assert_no_error (error);
    p->bus = g_dbus_connection_new_for_address_sync (
        g_test_dbus_get_bus_address (bus),
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &error);
    g_assert_no_error (error);
    registration = g_dbus_connection_register_object (p->bus, node->path, node->interfaces[0],
                                                       &vtable, p, NULL, &error);
    g_assert_no_error (error);
    g_assert_cmpuint (registration, >, 0);
    result = g_dbus_connection_call_sync (p->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                          "org.freedesktop.DBus", "RequestName",
                                          g_variant_new ("(su)", IMS_NAME, 4), G_VARIANT_TYPE ("(u)"),
                                          G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &error);
    g_assert_no_error (error);
    g_variant_get (result, "(u)", &reply);
    g_assert_cmpuint (reply, ==, 1);
}

static void
provider_stop (Provider *p)
{
    g_assert_true (g_dbus_connection_close_sync (p->bus, NULL, NULL));
    g_clear_object (&p->bus);
}

#define WAIT_FOR(condition) G_STMT_START { \
    gint64 deadline = g_get_monotonic_time () + 3 * G_TIME_SPAN_SECOND; \
    while (!(condition) && g_get_monotonic_time () < deadline) { \
        if (!g_main_context_iteration (NULL, FALSE)) \
            g_usleep (1000); \
    } \
    g_assert_true (condition); \
} G_STMT_END

static void
rpc_ready (GDBusConnection *connection,
           GAsyncResult    *res,
           GAsyncResult   **out_result)
{
    *out_result = g_object_ref (res);
}

static GVariant *
rpc (TestFixture *tf, const gchar *path, const gchar *interface, const gchar *method, GVariant *args)
{
    g_autoptr(GAsyncResult) result = NULL;
    g_autoptr(GError) error = NULL;
    GVariant *reply;

    g_dbus_connection_call (tf->connection, MM_DBUS_SERVICE, path, interface, method, args, NULL,
                            G_DBUS_CALL_FLAGS_NONE, 2000, NULL, (GAsyncReadyCallback) rpc_ready, &result);
    WAIT_FOR (result != NULL);
    reply = g_dbus_connection_call_finish (tf->connection, result, &error);
    g_assert_no_error (error);
    return reply;
}

static void
assert_audio_path (TestFixture *tf, MMBaseCall *call, const gchar *expected)
{
    g_autoptr(GVariant) reply = NULL;
    g_autoptr(GVariant) value = NULL;

    reply = rpc (tf, mm_base_call_get_path (call), "org.freedesktop.DBus.Properties",
                 "Get", g_variant_new ("(ss)", CALL_IFACE, "AudioPath"));
    g_variant_get (reply, "(v)", &value);
    g_assert_cmpstr (g_variant_get_string (value, NULL), ==, expected);
}

static MMBaseCall *
create_call (TestFixture *tf, const gchar *number, const gchar *expected_audio)
{
    GVariantBuilder props;
    g_autoptr(GVariant) reply = NULL;
    const gchar *path;
    MMBaseCall *call;

    g_variant_builder_init (&props, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&props, "{sv}", "number", g_variant_new_string (number));
    reply = rpc (tf, mm_fake_modem_get_path (tf->modem), VOICE_IFACE,
                 "CreateCall", g_variant_new ("(a{sv})", &props));
    g_variant_get (reply, "(&o)", &path);
    call = mm_call_list_get_call (mm_fake_modem_get_call_list (tf->modem), path);
    g_assert_nonnull (call);
    assert_audio_path (tf, call, expected_audio);
    return call;
}

static void
call_method (TestFixture *tf, MMBaseCall *call, const gchar *method, GVariant *args)
{
    g_autoptr(GVariant) reply = rpc (tf, mm_base_call_get_path (call), CALL_IFACE, method, args);

    g_assert_true (g_variant_is_of_type (reply, G_VARIANT_TYPE_UNIT));
}

static void
test_dial_result (TestFixture *tf, gconstpointer unused)
{
    static const MMConnectionError results[] = {
        MM_CONNECTION_ERROR_BUSY,
        MM_CONNECTION_ERROR_NO_ANSWER,
        MM_CONNECTION_ERROR_NO_CARRIER,
        MM_CONNECTION_ERROR_NO_DIALTONE,
    };
    MMCallList *list = mm_fake_modem_get_call_list (tf->modem);
    guint i;

    g_object_set (tf->modem,
                  "g-object-path", mm_fake_modem_get_path (tf->modem),
                  MM_IFACE_MODEM_STATE, MM_MODEM_STATE_REGISTERED,
                  NULL);
    for (i = 0; i < G_N_ELEMENTS (results); i++) {
        g_autoptr(GAsyncResult) result = NULL;
        g_autoptr(GError) error = NULL;
        g_autoptr(GVariant) reply = NULL;
        MMBaseCall *call;

        call = create_call (tf, TEST_NUMBER, "modem");
        g_assert_true (mm_call_list_peek_single_modem_call (list) == call);
        g_assert_false (mm_base_call_report_dial_error (call, results[i]));
        g_dbus_connection_call (tf->connection, MM_DBUS_SERVICE, mm_base_call_get_path (call),
                                CALL_IFACE, "Start", NULL, NULL, G_DBUS_CALL_FLAGS_NONE,
                                2000, NULL, (GAsyncReadyCallback) rpc_ready, &result);
        /* Simulate a final indication before the pending Start callback. */
        WAIT_FOR (mm_base_call_get_state (call) == MM_CALL_STATE_DIALING);
        g_assert_true (mm_base_call_report_dial_error (call, results[i]));
        WAIT_FOR (result != NULL);
        reply = g_dbus_connection_call_finish (tf->connection, result, &error);
        g_assert_null (reply);
        g_assert_error (error, MM_CONNECTION_ERROR, (gint) results[i]);
        g_assert_cmpint (mm_base_call_get_state (call), ==, MM_CALL_STATE_TERMINATED);
        g_assert_cmpint (mm_gdbus_call_get_state_reason (MM_GDBUS_CALL (call)), ==,
                         results[i] == MM_CONNECTION_ERROR_NO_DIALTONE ?
                             MM_CALL_STATE_REASON_ERROR : MM_CALL_STATE_REASON_REFUSED_OR_BUSY);
        g_assert_null (mm_call_list_peek_single_modem_call (list));
    }

    create_call (tf, TEST_NUMBER, "modem");
    create_call (tf, TEST_NUMBER, "modem");
    g_assert_null (mm_call_list_peek_single_modem_call (list));
}

static void
test_ims_provider (TestFixture *tf,
                   gconstpointer unused)
{
    const gchar *path = mm_fake_modem_get_path (tf->modem);
    MMCallList *list = mm_fake_modem_get_call_list (tf->modem);
    Provider p = { .modem = "/", .registered = TRUE, .uni = "out-1" };
    MMBaseCall *call, *incoming, *unstarted;
    guint n;
    g_autoptr(GVariant) reply = NULL;
    g_autoptr(GAsyncResult) result = NULL;
    g_autoptr(GError) error = NULL;
    const MMCallInfo release = { .state = MM_CALL_STATE_TERMINATED };

    g_object_set (tf->modem, "g-object-path", path, MM_IFACE_MODEM_STATE, MM_MODEM_STATE_REGISTERED, NULL);
    call = create_call (tf, TEST_NUMBER, "modem");
    call_method (tf, call, "Start", NULL);
    call_method (tf, call, "Hangup", NULL);

    /* A provider serving another modem cannot route or inject calls. */
    provider_start (&p, tf->dbus);
    WAIT_FOR (p.status_reads == 1);
    create_call (tf, TEST_NUMBER, "modem");
    g_assert_cmpuint (p.snapshots, ==, 0);
    p.modem = path;
    p.registered = FALSE;
    notify_changed (&p);
    WAIT_FOR (p.snapshots == 1);
    create_call (tf, TEST_NUMBER, "modem");
    p.registered = TRUE;
    notify_changed (&p);
    WAIT_FOR (p.snapshots == 2);
    create_call (tf, "112", "modem");
    create_call (tf, "+911", "modem");
    create_call (tf, "*123#", "modem");

    call = create_call (tf, TEST_NUMBER, "ip");
    n = mm_call_list_get_count (list);
    call_method (tf, call, "Start", NULL);
    WAIT_FOR (mm_base_call_get_state (call) == MM_CALL_STATE_RINGING_OUT);
    g_assert_cmpuint (mm_call_list_get_count (list), ==, n);
    g_assert_cmpuint (p.dials, ==, 1);
    g_assert_true (mm_call_list_has_ongoing_calls (list, TRUE));
    p.state = "active";
    notify_changed (&p);
    WAIT_FOR (mm_base_call_get_state (call) == MM_CALL_STATE_ACTIVE);
    mm_iface_modem_voice_report_all_calls (MM_IFACE_MODEM_VOICE (tf->modem), NULL);
    mm_iface_modem_voice_report_call (MM_IFACE_MODEM_VOICE (tf->modem), &release);
    g_assert_cmpint (mm_base_call_get_state (call), ==, MM_CALL_STATE_ACTIVE);
    call_method (tf, call, "SendDtmf", g_variant_new ("(s)", "12#"));
    g_assert_cmpuint (p.tones, ==, 1);
    call_method (tf, call, "Hangup", NULL);
    WAIT_FOR (mm_base_call_get_state (call) == MM_CALL_STATE_TERMINATED);
    g_assert_cmpuint (p.hangups, ==, 1);
    g_assert_false (mm_call_list_has_ongoing_calls (list, FALSE));

    /* An explicit provider error must never cause a second, native dial. */
    p.fail_dial = TRUE;
    call = create_call (tf, TEST_NUMBER, "ip");
    g_dbus_connection_call (tf->connection, MM_DBUS_SERVICE, mm_base_call_get_path (call), CALL_IFACE,
                            "Start", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL,
                            (GAsyncReadyCallback) rpc_ready, &result);
    WAIT_FOR (result != NULL);
    reply = g_dbus_connection_call_finish (tf->connection, result, &error);
    g_assert_null (reply);
    g_assert_nonnull (error);
    g_assert_cmpuint (p.dials, ==, 2);
    g_assert_cmpint (mm_base_call_get_state (call), ==, MM_CALL_STATE_TERMINATED);
    assert_audio_path (tf, call, "ip");
    p.fail_dial = FALSE;

    n = mm_call_list_get_count (list);
    p.uni = "in-1";
    p.direction = "incoming";
    p.state = "incoming";
    notify_changed (&p);
    WAIT_FOR (mm_call_list_get_count (list) == n + 1);
    incoming = mm_call_list_get_first_incoming_call (list, MM_CALL_STATE_RINGING_IN);
    g_assert_nonnull (incoming);
    assert_audio_path (tf, incoming, "ip");
    call_method (tf, incoming, "Accept", NULL);
    g_assert_cmpuint (p.accepts, ==, 1);
    g_assert_cmpint (mm_base_call_get_state (incoming), ==, MM_CALL_STATE_RINGING_IN);
    p.state = "active";
    p.registered = FALSE;
    notify_changed (&p);
    WAIT_FOR (mm_base_call_get_state (incoming) == MM_CALL_STATE_ACTIVE);
    create_call (tf, TEST_NUMBER, "modem");
    reply = rpc (tf, path, VOICE_IFACE, "HangupAll", NULL);
    WAIT_FOR (mm_base_call_get_state (incoming) == MM_CALL_STATE_TERMINATED);
    g_assert_cmpuint (p.hangups, ==, 2);

    /* Peer loss terminates live calls. An undispatched call can still use
     * the modem. A new owner may reuse its predecessor's opaque IDs. */
    p.registered = TRUE;
    p.state = "incoming";
    p.uni = "in-2";
    notify_changed (&p);
    WAIT_FOR (mm_call_list_get_first_incoming_call (list, MM_CALL_STATE_RINGING_IN) != NULL);
    incoming = mm_call_list_get_first_incoming_call (list, MM_CALL_STATE_RINGING_IN);
    unstarted = create_call (tf, TEST_NUMBER, "ip");
    provider_stop (&p);
    WAIT_FOR (mm_base_call_get_state (incoming) == MM_CALL_STATE_TERMINATED);
    call_method (tf, unstarted, "Start", NULL);
    assert_audio_path (tf, unstarted, "modem");
    call_method (tf, unstarted, "Hangup", NULL);
    g_assert_cmpuint (p.dials, ==, 2);
    provider_start (&p, tf->dbus);
    WAIT_FOR (mm_call_list_get_first_incoming_call (list, MM_CALL_STATE_RINGING_IN) != NULL);
    call = mm_call_list_get_first_incoming_call (list, MM_CALL_STATE_RINGING_IN);
    g_assert_true (call != incoming);
    p.state = "terminated";
    notify_changed (&p);
    WAIT_FOR (mm_base_call_get_state (call) == MM_CALL_STATE_TERMINATED);
    g_assert_cmpuint (mm_gdbus_call_get_state_reason (MM_GDBUS_CALL (call)), ==,
                      MM_CALL_STATE_REASON_REFUSED_OR_BUSY);
    /* Registration can go away while an unstarted call is exported. */
    unstarted = create_call (tf, TEST_NUMBER, "ip");
    n = p.snapshots;
    p.registered = FALSE;
    notify_changed (&p);
    WAIT_FOR (p.snapshots > n);
    call_method (tf, unstarted, "Start", NULL);
    assert_audio_path (tf, unstarted, "modem");
    call_method (tf, unstarted, "Hangup", NULL);
    g_assert_cmpuint (p.dials, ==, 2);

    /* DeleteCall must release a live provider call before unexporting. */
    n = mm_call_list_get_count (list);
    p.state = "incoming";
    p.uni = "in-3";
    notify_changed (&p);
    WAIT_FOR (mm_call_list_get_first_incoming_call (list, MM_CALL_STATE_RINGING_IN) != NULL);
    incoming = mm_call_list_get_first_incoming_call (list, MM_CALL_STATE_RINGING_IN);
    g_clear_pointer (&reply, g_variant_unref);
    reply = rpc (tf, path, VOICE_IFACE, "DeleteCall", g_variant_new ("(o)", mm_base_call_get_path (incoming)));
    g_assert_null (mm_call_list_get_first_incoming_call (list, MM_CALL_STATE_RINGING_IN));
    g_assert_cmpuint (p.hangups, ==, 3);
    g_assert_cmpuint (mm_call_list_get_count (list), ==, n);
    provider_stop (&p);
}

static void
hold_request (TestFixture   *tf,
              GAsyncResult **result)
{
    g_dbus_connection_call (tf->connection, MM_DBUS_SERVICE, mm_fake_modem_get_path (tf->modem),
                            VOICE_IFACE, "HoldAndAccept", NULL, G_VARIANT_TYPE_UNIT,
                            G_DBUS_CALL_FLAGS_NONE, 2000, NULL, (GAsyncReadyCallback) rpc_ready, result);
}

static void
hold_result (TestFixture   *tf,
             GAsyncResult **result,
             gint           expected_error)
{
    g_autoptr(GVariant) reply = NULL;
    g_autoptr(GError) error = NULL;

    WAIT_FOR (*result != NULL);
    reply = g_dbus_connection_call_finish (tf->connection, *result, &error);
    g_clear_object (result);
    if (expected_error >= 0) {
        g_assert_null (reply);
        g_assert_error (error, MM_CORE_ERROR, expected_error);
    } else {
        g_assert_no_error (error);
        g_assert_nonnull (reply);
    }
}

static void
test_ims_hold (TestFixture *tf, gconstpointer unused)
{
    const gchar *path = mm_fake_modem_get_path (tf->modem);
    MMCallList *list = mm_fake_modem_get_call_list (tf->modem);
    Provider p = { .modem = path, .uni = "live", .direction = "incoming", .state = "incoming" };
    g_autoptr(GAsyncResult) result = NULL;
    g_autoptr(GAsyncResult) duplicate = NULL;
    MMBaseCall *call, *native;
    guint n;

    g_object_set (tf->modem, "g-object-path", path, MM_IFACE_MODEM_STATE, MM_MODEM_STATE_REGISTERED, NULL);
    native = create_call (tf, TEST_NUMBER, "modem");
    provider_start (&p, tf->dbus);
    WAIT_FOR (mm_call_list_get_first_incoming_call (list, MM_CALL_STATE_RINGING_IN) != NULL);
    call = mm_call_list_get_first_incoming_call (list, MM_CALL_STATE_RINGING_IN);

    /* A ringing, mixed or ambiguous call list must not dispatch SetHeld. */
    hold_request (tf, &result);
    hold_result (tf, &result, MM_CORE_ERROR_UNSUPPORTED);
    p.state = "active";
    notify_changed (&p);
    WAIT_FOR (mm_base_call_get_state (call) == MM_CALL_STATE_ACTIVE);
    mm_base_call_change_state (native, MM_CALL_STATE_ACTIVE, MM_CALL_STATE_REASON_ACCEPTED);
    hold_request (tf, &result);
    hold_result (tf, &result, MM_CORE_ERROR_UNSUPPORTED);
    mm_base_call_change_state (native, MM_CALL_STATE_TERMINATED, MM_CALL_STATE_REASON_TERMINATED);
    n = mm_call_list_get_count (list);
    p.second_call = TRUE;
    notify_changed (&p);
    WAIT_FOR (mm_call_list_get_count (list) == n + 1);
    hold_request (tf, &result);
    hold_result (tf, &result, MM_CORE_ERROR_UNSUPPORTED);
    p.second_call = FALSE;
    n = p.snapshots;
    notify_changed (&p);
    WAIT_FOR (p.snapshots > n);
    assert_audio_path (tf, call, "ip");
    g_assert_cmpuint (p.holds, ==, 0);

    /* Existing calls remain controllable without new-call registration.
     * The queued reply alone cannot complete HoldAndAccept. */
    hold_request (tf, &result);
    WAIT_FOR (p.holds == 1);
    g_assert_true (p.held);
    hold_request (tf, &duplicate);
    hold_result (tf, &duplicate, MM_CORE_ERROR_IN_PROGRESS);
    g_assert_null (result);
    g_assert_cmpint (mm_base_call_get_state (call), ==, MM_CALL_STATE_ACTIVE);
    p.state = p.reason = "held";
    notify_changed (&p);
    hold_result (tf, &result, -1);
    g_assert_cmpint (mm_base_call_get_state (call), ==, MM_CALL_STATE_HELD);

    /* A rejected resume must leave the call held. */
    hold_request (tf, &result);
    WAIT_FOR (p.holds == 2);
    g_assert_false (p.held);
    p.reason = "resume-failed";
    notify_changed (&p);
    hold_result (tf, &result, MM_CORE_ERROR_FAILED);
    g_assert_cmpint (mm_base_call_get_state (call), ==, MM_CALL_STATE_HELD);

    /* A signal and snapshot may also race ahead of the acknowledgement. */
    p.delay_hold = TRUE;
    hold_request (tf, &result);
    WAIT_FOR (p.hold != NULL);
    g_assert_false (p.held);
    p.state = "active";
    p.reason = "resumed";
    notify_changed (&p);
    WAIT_FOR (mm_base_call_get_state (call) == MM_CALL_STATE_ACTIVE);
    g_assert_null (result);
    g_dbus_method_invocation_return_value (g_steal_pointer (&p.hold), NULL);
    hold_result (tf, &result, -1);
    assert_audio_path (tf, call, "ip");

    p.delay_hold = FALSE;
    p.reject_hold = TRUE;
    hold_request (tf, &result);
    hold_result (tf, &result, MM_CORE_ERROR_FAILED);
    g_assert_cmpint (mm_base_call_get_state (call), ==, MM_CALL_STATE_ACTIVE);
    p.reject_hold = FALSE;
    hold_request (tf, &result);
    WAIT_FOR (p.holds == 5);
    p.reason = "hold-failed";
    notify_changed (&p);
    hold_result (tf, &result, MM_CORE_ERROR_FAILED);
    g_assert_cmpint (mm_base_call_get_state (call), ==, MM_CALL_STATE_ACTIVE);

    /* A new provider cannot complete a previous owner's operation. */
    hold_request (tf, &result);
    WAIT_FOR (p.holds == 6);
    assert_audio_path (tf, call, "ip");
    provider_stop (&p);
    hold_result (tf, &result, MM_CORE_ERROR_ABORTED);
    g_assert_cmpint (mm_base_call_get_state (call), ==, MM_CALL_STATE_TERMINATED);
}

static void
test_ims_early_hangup (TestFixture *tf, gconstpointer unused)
{
    const gchar *path = mm_fake_modem_get_path (tf->modem);
    Provider p = { .modem = path, .registered = TRUE, .uni = "out-1", .delay_dial = TRUE };
    MMBaseCall *call;
    g_autoptr(GAsyncResult) start_result = NULL;
    g_autoptr(GAsyncResult) hangup_result = NULL;
    g_autoptr(GVariant) started = NULL;
    g_autoptr(GVariant) hung_up = NULL;
    g_autoptr(GError) error = NULL;

    g_object_set (tf->modem, "g-object-path", path, MM_IFACE_MODEM_STATE, MM_MODEM_STATE_REGISTERED, NULL);
    provider_start (&p, tf->dbus);
    WAIT_FOR (p.snapshots == 1);
    /* Let the snapshot reply pass through the bus before placing a call. */
    create_call (tf, "112", "modem");
    call = create_call (tf, TEST_NUMBER, "ip");
    g_dbus_connection_call (tf->connection, MM_DBUS_SERVICE, mm_base_call_get_path (call), CALL_IFACE,
                            "Start", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL,
                            (GAsyncReadyCallback) rpc_ready, &start_result);
    WAIT_FOR (p.dial != NULL);
    g_dbus_connection_call (tf->connection, MM_DBUS_SERVICE, mm_base_call_get_path (call), CALL_IFACE,
                            "Hangup", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL,
                            (GAsyncReadyCallback) rpc_ready, &hangup_result);
    /* Round trip while Dial is pending. No synchronous wait or stray hangup. */
    assert_audio_path (tf, call, "ip");
    g_assert_null (start_result);
    g_assert_null (hangup_result);
    g_assert_cmpuint (p.hangups, ==, 0);
    g_dbus_method_invocation_return_value (p.dial, g_variant_new ("(s)", p.uni));
    WAIT_FOR (start_result && hangup_result);
    started = g_dbus_connection_call_finish (tf->connection, start_result, &error);
    g_assert_no_error (error);
    hung_up = g_dbus_connection_call_finish (tf->connection, hangup_result, &error);
    g_assert_no_error (error);
    WAIT_FOR (mm_base_call_get_state (call) == MM_CALL_STATE_TERMINATED);
    g_assert_cmpuint (p.dials, ==, 1);
    g_assert_cmpuint (p.hangups, ==, 1);
    g_assert_cmpuint (mm_call_list_get_count (mm_fake_modem_get_call_list (tf->modem)), ==, 2);
    provider_stop (&p);
}

/****************************************************************/
/* Call-end indications and solicited dial results share the same port. */

static void
voice_ready (GObject      *source,
             GAsyncResult *res,
             gpointer      user_data)
{
    GAsyncResult **result = user_data;

    *result = g_object_ref (res);
}

static void
ringing_state_changed (GDBusConnection *connection,
                       const gchar     *sender,
                       const gchar     *path,
                       const gchar     *interface,
                       const gchar     *signal,
                       GVariant        *parameters,
                       gpointer         user_data)
{
    gint  old_state, new_state;
    guint reason;

    g_variant_get (parameters, "(iiu)", &old_state, &new_state, &reason);
    g_assert_cmpint (old_state, ==, MM_CALL_STATE_RINGING_IN);
    g_assert_cmpint (new_state, ==, MM_CALL_STATE_TERMINATED);
    (*(guint *) user_data)++;
}

static void
test_disable_ringing (TestFixture *tf, gconstpointer unused)
{
    MMIfaceModemVoice        *voice = MM_IFACE_MODEM_VOICE (tf->modem);
    MMCallList               *list = mm_fake_modem_get_call_list (tf->modem);
    g_autoptr(GAsyncResult)   result = NULL;
    g_autoptr(GError)         error = NULL;
    MMBaseCall               *incoming;
    guint                     changes = 0;
    guint                     id;
    MMCallInfo                ring = {
        .direction = MM_CALL_DIRECTION_INCOMING,
        .state = MM_CALL_STATE_RINGING_IN,
    };
    GList row = { .data = &ring };

    mm_iface_modem_voice_report_call (voice, &ring);
    incoming = mm_call_list_get_first_incoming_call (list, MM_CALL_STATE_RINGING_IN);
    g_assert_nonnull (incoming);
    id = g_dbus_connection_signal_subscribe (tf->connection, NULL, CALL_IFACE, "StateChanged",
                                             mm_base_call_get_path (incoming), NULL,
                                             G_DBUS_SIGNAL_FLAGS_NONE, ringing_state_changed, &changes, NULL);

    mm_iface_modem_voice_disable (voice, voice_ready, &result);
    WAIT_FOR (result != NULL);
    g_assert_true (mm_iface_modem_voice_disable_finish (voice, result, &error));
    g_assert_no_error (error);
    g_assert_cmpint (mm_base_call_get_state (incoming), ==, MM_CALL_STATE_TERMINATED);
    WAIT_FOR (changes == 1);

    /* A late indication or a pending list reply must not restart ringing. */
    ring.index = 1;
    mm_iface_modem_voice_report_call (voice, &ring);
    mm_iface_modem_voice_report_all_calls (voice, &row);
    g_assert_cmpuint (mm_call_list_get_count (list), ==, 1);
    g_assert_false (mm_call_list_has_ongoing_calls (list, FALSE));

    g_clear_object (&result);
    mm_iface_modem_voice_enable (voice, NULL, voice_ready, &result);
    WAIT_FOR (result != NULL);
    g_assert_true (mm_iface_modem_voice_enable_finish (voice, result, &error));
    g_assert_no_error (error);
    mm_iface_modem_voice_report_call (voice, &ring);
    g_assert_cmpuint (mm_call_list_get_count (list), ==, 2);
    g_assert_nonnull (mm_call_list_get_first_incoming_call (list, MM_CALL_STATE_RINGING_IN));
    g_assert_cmpuint (changes, ==, 1);
    g_dbus_connection_signal_unsubscribe (tf->connection, id);
}

static void
test_call_end_handler (void)
{
    const gchar                       *drivers[] = { "virtual", NULL };
    g_autofree gchar                  *uuid = g_uuid_string_random ();
    g_autofree gchar                  *name = g_strconcat ("abstract:", uuid, NULL);
    g_autoptr(GSocketAddress)          address = NULL;
    g_autoptr(GSocket)                 listener = NULL;
    g_autoptr(GSocket)                 peer = NULL;
    g_autoptr(GSocketConnection)       connection = NULL;
    g_autoptr(MMKernelEventProperties) properties = mm_kernel_event_properties_new ();
    g_autoptr(MMKernelDevice)          device = NULL;
    g_autoptr(MMBroadbandModem)        modem = NULL;
    g_autoptr(GError)                  error = NULL;
    GInputStream                      *input;
    GOutputStream                     *output;
    MMIfaceModemVoice                 *voice;
    MMIfaceModemVoiceInterface        *iface;
    MMPortSerial                      *port;
    guint                              i;

    g_assert_true (mm_log_setup ("ERR", NULL, FALSE, FALSE, FALSE, FALSE, &error));
    address = g_unix_socket_address_new_with_type (name, -1, G_UNIX_SOCKET_ADDRESS_ABSTRACT);
    listener = g_socket_new (G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, &error);
    g_assert_no_error (error);
    g_assert_true (g_socket_bind (listener, address, FALSE, &error));
    g_assert_true (g_socket_listen (listener, &error));
    g_socket_set_blocking (listener, FALSE);

    mm_kernel_event_properties_set_action (properties, "add");
    mm_kernel_event_properties_set_subsystem (properties, "virtual");
    mm_kernel_event_properties_set_name (properties, name);
    device = mm_kernel_device_generic_new_with_rules (properties, NULL, &error);
    g_assert_no_error (error);
    modem = mm_broadband_modem_new ("test", "/virtual", drivers, "generic", 0, 0);
    g_assert_true (mm_base_modem_grab_port (MM_BASE_MODEM (modem), device, MM_PORT_GROUP_USED,
                                          MM_PORT_TYPE_AT, MM_PORT_SERIAL_AT_FLAG_PRIMARY, &error));
    g_assert_true (mm_base_modem_organize_ports (MM_BASE_MODEM (modem), &error));
    port = MM_PORT_SERIAL (mm_base_modem_peek_port_primary (MM_BASE_MODEM (modem)));
    g_assert_true (mm_port_serial_open (port, &error));
    peer = g_socket_accept (listener, NULL, &error);
    g_assert_no_error (error);
    g_socket_set_timeout (peer, 1);
    connection = g_socket_connection_factory_create_connection (peer);
    input = g_io_stream_get_input_stream (G_IO_STREAM (connection));
    output = g_io_stream_get_output_stream (G_IO_STREAM (connection));
    voice = MM_IFACE_MODEM_VOICE (modem);
    iface = MM_IFACE_MODEM_VOICE_GET_IFACE (voice);

    /* Keep the same AT port open across cleanup and reinstallation. */
    for (i = 0; i < 2; i++) {
        g_autoptr(MMCallList)   list = mm_call_list_new ();
        g_autoptr(MMBaseCall)   active = NULL;
        g_autoptr(MMBaseCall)   next = NULL;
        g_autoptr(GAsyncResult) result = NULL;
        const gchar             end[] = "\r\nNO CARRIER\r\n";
        const gchar             dial[] = "ATDtest;\r\n";
        const gchar             busy[] = "\r\nBUSY\r\n";
        gchar                   buf[sizeof (dial) - 1];
        gsize                   n_read;

        g_object_set (modem, MM_IFACE_MODEM_VOICE_CALL_LIST, list, NULL);
        active = iface->create_call (voice, MM_CALL_DIRECTION_OUTGOING, "test", 0);
        mm_call_list_add_call (list, active);
        mm_base_call_change_state (active, MM_CALL_STATE_ACTIVE, MM_CALL_STATE_REASON_ACCEPTED);

        iface->setup_in_call_unsolicited_events (voice, voice_ready, &result);
        WAIT_FOR (result != NULL);
        g_assert_true (iface->setup_in_call_unsolicited_events_finish (voice, result, &error));
        g_clear_object (&result);
        g_assert_true (g_output_stream_write_all (output, end, sizeof (end) - 1, NULL, NULL, &error));
        WAIT_FOR (mm_base_call_get_state (active) == MM_CALL_STATE_TERMINATED);

        iface->cleanup_in_call_unsolicited_events (voice, voice_ready, &result);
        WAIT_FOR (result != NULL);
        g_assert_true (iface->cleanup_in_call_unsolicited_events_finish (voice, result, &error));
        g_clear_object (&result);
        g_object_set (modem, MM_IFACE_MODEM_VOICE_CALL_LIST, NULL, NULL);

        /* An immediate result must reach the pending command before
         * unsolicited handling is set up again for the next call. */
        next = iface->create_call (voice, MM_CALL_DIRECTION_OUTGOING, "test", 0);
        mm_base_call_get_ops (next)->start (next, NULL, voice_ready, &result);
        WAIT_FOR (g_socket_condition_check (peer, G_IO_IN) & G_IO_IN);
        g_assert_true (g_input_stream_read_all (input, buf, sizeof (buf), &n_read, NULL, &error));
        g_assert_cmpmem (buf, n_read, dial, sizeof (dial) - 1);
        g_assert_true (g_output_stream_write_all (output, busy, sizeof (busy) - 1, NULL, NULL, &error));
        WAIT_FOR (result != NULL);
        g_assert_false (mm_base_call_get_ops (next)->start_finish (next, result, &error));
        g_assert_error (error, MM_CONNECTION_ERROR, MM_CONNECTION_ERROR_BUSY);
        g_clear_error (&error);
    }

    mm_port_serial_close (port);
    g_clear_object (&modem);
    mm_log_shutdown ();
}

static const Testcase tests[] = {
    {
        .desc = "/MM/Call/DTMF/send-one-accept-len",
        .number = "911",
        .dtmf_accept_len = 1,
        .dtmf_tone_duration = 300,
        .dtmf = "987654321",
    },
    {
        .desc = "/MM/Call/DTMF/send-single-tone",
        .number = "911",
        .dtmf_accept_len = 3,
        .dtmf_tone_duration = 300,
        .dtmf = "9",
    },
    {
        .desc = "/MM/Call/DTMF/send-multi-tone",
        .number = "911",
        .dtmf_accept_len = 3,
        .dtmf_tone_duration = 300,
        .dtmf = "123",
    },
    {
        .desc = "/MM/Call/DTMF/send-pause",
        .number = "911",
        .dtmf_accept_len = 10,
        .dtmf_tone_duration = 300,
        .dtmf = "123,,4",
        .dtmf_min_duration = 4,
    },
    /* Error testing */
    {
        .desc = "/MM/Call/DTMF/send-error",
        .number = "911",
        .dtmf_accept_len = 1,
        .dtmf = "123",
        .dtmf_error_msg = "send failure",
    },
    {
        .desc = "/MM/Call/DTMF/stop-error",
        .number = "911",
        .dtmf_accept_len = 1,
        .dtmf = "123",
        .dtmf_stop_error_msg = "stop failure",
    },
};



#define TCASE(n, d, f)                 \
    g_test_add (n,                     \
                TestFixture,           \
                d,                     \
                test_fixture_setup,    \
                f,                     \
                test_fixture_cleanup); \

#define TCASE_DTMF_STOP(n, d, f) \
    { \
        g_autofree gchar *desc = g_strdup_printf ("%s-stop", n); \
        TCASE(desc, d, f); \
    }

int main (int argc, char **argv)
{
    const gchar *test_args[] = { argv[0], "--test-session" };
    guint i;

    setlocale (LC_ALL, "");

    g_test_init (&argc, &argv, NULL);
    mm_context_init (G_N_ELEMENTS (test_args), (gchar **) test_args);

    g_test_add_func ("/MM/Call/AT/end-handler", test_call_end_handler);
    TCASE ("/MM/Call/disable-ringing", NULL, test_disable_ringing);
    TCASE ("/MM/Call/AT/dial-result", NULL, test_dial_result);
    TCASE ("/MM/Call/IMS/provider", NULL, test_ims_provider);
    TCASE ("/MM/Call/IMS/hold", NULL, test_ims_hold);
    TCASE ("/MM/Call/IMS/early-hangup", NULL, test_ims_early_hangup);
    for (i = 0; i < G_N_ELEMENTS (tests); i++) {
        TCASE(tests[i].desc, &tests[i], test_dtmf_nostop);
        /* Test everything again for paired start/stop (eg QMI) */
        TCASE_DTMF_STOP(tests[i].desc, &tests[i], test_dtmf_need_stop);
    }

    return g_test_run ();
}
