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

/* Gen93 CCCI packet activation and CCMNI bearer. */

#include <config.h>
#include <arpa/inet.h>
#include <string.h>

#include "mm-modem-mtk-soc.h"
#include "mm-modem-mtk-soc-private.h"
#include "mm-mtk-gen93-bearer.h"
#include "mm-mtk-gen93.h"
#include "mm-mtk-gen93-ims.h"
#include "mm-base-modem-at.h"
#include "mm-bind.h"
#include "mm-broadband-bearer.h"
#include "mm-iface-modem.h"
#include "mm-iface-modem-3gpp.h"
#include "mm-log-object.h"
#include "mm-modem-helpers.h"

typedef struct {
    MMBroadbandBearer parent;
    guint transaction;
} MMBearerMtkGen93;
typedef MMBroadbandBearerClass MMBearerMtkGen93Class;
GType mm_bearer_mtk_gen93_get_type (void);

G_DEFINE_TYPE (MMBearerMtkGen93, mm_bearer_mtk_gen93, MM_TYPE_BROADBAND_BEARER)

/* Data setup is tied to a single raw IP port. */
typedef struct {
    MMPort *port;
    MMPortSerialAt *primary;
    GRegex *event;
    GRegex *ifup;
    guint transaction;
    gchar *offered_ip;
    gchar *dns1;
    gchar *dns2;
    gchar *apn;
    gboolean allow_roaming;
    gboolean initial;
    MMBearerAllowedAuth allowed_auth;
    gchar *ip;
    guint step;
    guint aid;
    GError *failure;
} Activation;

static void
activation_free (Activation *act)
{
    g_free (act->apn);
    g_free (act->offered_ip);
    g_clear_pointer (&act->ifup, g_regex_unref);
    g_free (act->ip);
    g_free (act->dns1);
    g_free (act->dns2);
    g_clear_object (&act->port);
    g_clear_object (&act->primary);
    g_clear_pointer (&act->event, g_regex_unref);
    g_clear_error (&act->failure);
    g_free (act);
}

static gboolean
network_allowed (MMBaseModem *modem, Activation *act)
{
    MMModem3gppRegistrationState state;

    g_object_get (modem, MM_IFACE_MODEM_3GPP_REGISTRATION_STATE, &state, NULL);
    return mm_mtk_soc_registration_allowed (state, act->allow_roaming);
}

static gboolean
usable_ipv4 (const gchar *text)
{
    struct in_addr addr;

    return text && inet_pton (AF_INET, text, &addr) == 1 && addr.s_addr != INADDR_ANY;
}

static void
rollback_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    Activation *act = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;

    mm_base_modem_at_command_finish (modem, res, &error);
    if (error)
        mm_obj_warn (modem, "failed to deactivate context during rollback");
    g_task_return_error (task, g_steal_pointer (&act->failure));
    g_object_unref (task);
}

static void
rollback (MMBaseModem *modem, GTask *task, GError *error)
{
    Activation *act = g_task_get_task_data (task);
    g_autofree gchar *command = g_strdup_printf ("+EAPNACT=0,%u,1", act->aid);

    act->failure = error;
    mm_base_modem_at_command (modem, command, 30, FALSE, (GAsyncReadyCallback) rollback_ready, task);
}

static void
interface_up (MMPortSerialAt *port, GMatchInfo *info, Activation *act)
{
    guint id;

    if (!mm_get_uint_from_match_info (info, 1, &id) || mm_mtk_gen93_ccmni_id (id) == G_MAXUINT)
        return;
    act->transaction = id;
    g_free (act->offered_ip);
    act->offered_ip = g_match_info_fetch (info, 2);
}

static gboolean
mapping_matches (Activation *act)
{
    g_autofree gchar *path = NULL;
    g_autofree gchar *value = NULL;
    guint index;

    if (act->transaction == G_MAXUINT || g_strcmp0 (act->offered_ip, act->ip))
        return FALSE;
    path = g_build_filename ("/sys/class/net", mm_port_get_device (act->port), "ccmni_id", NULL);
    return g_file_get_contents (path, &value, NULL, NULL) &&
           mm_get_uint_from_str (g_strstrip (value), &index) && mm_mtk_gen93_ccmni_matches (act->transaction, index);
}

static gboolean
parse_dns (Activation *act, const gchar *str, gchar **dns1, gchar **dns2)
{
    g_autoptr(GRegex) pattern = g_regex_new ("^\\+CGCONTRDP: *([0-9]+),[0-9]+,\"([^\"]*)\","
                                            "\"\",\"\",\"([0-9.]+)\",\"([0-9.]*)\"(?:,|$)", 0, 0, NULL);
    g_autoptr(GMatchInfo) info = NULL;
    g_autofree gchar *name = NULL;
    guint cid;

    if (!str || !g_regex_match (pattern, str, 0, &info) ||
        !mm_get_uint_from_match_info (info, 1, &cid) || cid != act->aid)
        return FALSE;
    name = g_match_info_fetch (info, 2);
    if (!mm_mtk_soc_apn_matches (act->apn, name))
        return FALSE;
    *dns1 = g_match_info_fetch (info, 3);
    *dns2 = g_match_info_fetch (info, 4);
    return usable_ipv4 (*dns1);
}

static void
confirmed (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    Activation *act = g_task_get_task_data (task);
    g_autoptr(MMBearerIpConfig) config = NULL;
    MMBearerConnectResult *result;
    const gchar *dns[3] = {NULL};
    GError *error = NULL;
    guint count = 0;
    mm_base_modem_at_command_finish (modem, res, &error);

    if (!error && (!network_allowed (modem, act) || g_cancellable_is_cancelled (g_task_get_cancellable (task))))
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_ABORTED, "Activation interrupted");
    if (error) {
        rollback (modem, task, error);
        return;
    }

    ((MMBearerMtkGen93 *) g_task_get_source_object (task))->transaction = act->transaction;
    config = mm_bearer_ip_config_new ();
    mm_bearer_ip_config_set_method (config, MM_BEARER_IP_METHOD_STATIC);
    mm_bearer_ip_config_set_address (config, act->ip);
    /* CCMNI is point to point. No ARP or on-link subnet is required. */
    mm_bearer_ip_config_set_prefix (config, 32);
    if (usable_ipv4 (act->dns1))
        dns[count++] = act->dns1;
    if (usable_ipv4 (act->dns2))
        dns[count++] = act->dns2;
    if (count)
        mm_bearer_ip_config_set_dns (config, dns);
    mm_bearer_ip_config_set_mtu (config, 1500);
    result = mm_bearer_connect_result_new (act->port, config, NULL);
    mm_bearer_connect_result_set_profile_id (result, act->aid);
    g_task_return_pointer (task, result, (GDestroyNotify) mm_bearer_connect_result_unref);
    g_object_unref (task);
}

static void
ip_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    Activation *act = g_task_get_task_data (task);
    g_autofree gchar *command = NULL;
    GError *error = NULL;
    const gchar *str = mm_base_modem_at_command_finish (modem, res, &error);

    if (!error && !parse_dns (act, str, &act->dns1, &act->dns2))
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Invalid MT6293 context or DNS");
    if (!error && !mapping_matches (act))
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Unmatched MT6293 interface");
    if (error) {
        rollback (modem, task, error);
        return;
    }
    command = g_strdup_printf ("+EIF=%u,\"ifst\",\"up\",1", act->transaction);
    mm_base_modem_at_command (modem, command, 10, FALSE, (GAsyncReadyCallback) confirmed, task);
}

static void
address_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    Activation *act = g_task_get_task_data (task);
    g_autofree gchar *command = NULL;
    g_autoptr(GMatchInfo) info = NULL;
    g_autoptr(GRegex) pattern = g_regex_new ("^\\+CGPADDR: *([0-9]+),\"([0-9.]+)\"(?:,|$)", 0, 0, NULL);
    GError *error = NULL;
    guint cid;
    const gchar *str = mm_base_modem_at_command_finish (modem, res, &error);

    if (str && g_regex_match (pattern, str, 0, &info) &&
        mm_get_uint_from_match_info (info, 1, &cid) && cid == act->aid)
        act->ip = g_match_info_fetch (info, 2);
    if (!error && !usable_ipv4 (act->ip))
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Missing CCMNI address");
    if (error) {
        rollback (modem, task, error);
        return;
    }
    command = g_strdup_printf ("+CGCONTRDP=%u", act->aid);
    mm_base_modem_at_command (modem, command, 15, FALSE, (GAsyncReadyCallback) ip_ready, task);
}

static void
pdn_activated (MMPortSerialAt *port, GMatchInfo *info, Activation *act)
{
    guint aid;

    if (mm_get_uint_from_match_info (info, 1, &aid) && aid <= 10)
        act->aid = aid;
}

static void
activated (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    Activation *act = g_task_get_task_data (task);
    GError *error = NULL;
    const gchar *str = mm_base_modem_at_command_finish (modem, res, &error);
    g_autofree gchar *command = NULL;
    g_autoptr(GMatchInfo) info = NULL;

    mm_port_serial_at_add_unsolicited_msg_handler (act->primary, act->event, NULL, NULL, NULL);
    mm_port_serial_at_enable_unsolicited_msg_handler (act->primary, act->event, FALSE);
    mm_port_serial_at_add_unsolicited_msg_handler (act->primary, act->ifup, NULL, NULL, NULL);
    mm_port_serial_at_enable_unsolicited_msg_handler (act->primary, act->ifup, FALSE);
    if (!error && act->transaction == G_MAXUINT && str &&
        g_regex_match (act->ifup, str, 0, &info))
        interface_up (act->primary, info, act);
    g_clear_pointer (&info, g_match_info_free);
    if (!error && act->aid == G_MAXUINT && str &&
        g_regex_match (act->event, str, 0, &info))
        pdn_activated (act->primary, info, act);
    if (error && act->aid != G_MAXUINT) {
        rollback (modem, task, error);
        return;
    }
    if (!error && act->aid == G_MAXUINT)
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Missing MT6293 activation ID");
    if (error) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    /* The modem maps CCMNI before the final OK. CGCONTRDP omits the
     * local address on this firmware, so obtain it separately. */
    command = g_strdup_printf ("+CGPADDR=%u", act->aid);
    mm_base_modem_at_command (modem, command, 15, FALSE, (GAsyncReadyCallback) address_ready, task);
}

enum {
    PROFILE_LOCK,
    PROFILE_CREDENTIALS,
    PROFILE_OPTIONS,
    PROFILE_UNLOCK
};

static void
initial_apn_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    MMModemMtkSoc *self = (MMModemMtkSoc *) modem;
    Activation *act = g_task_get_task_data (task);
    GError *error = NULL;

    if (!mm_base_modem_at_command_finish (modem, res, &error))
        g_task_return_error (task, error);
    else {
        g_free (self->initial_apn);
        self->initial_apn = g_steal_pointer (&act->apn);
        self->initial_auth = act->allowed_auth;
        g_task_return_boolean (task, TRUE);
    }
    g_object_unref (task);
}

static void
profile_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    Activation *act = g_task_get_task_data (task);
    GError *error = NULL;
    g_autofree gchar *command = NULL;

    mm_base_modem_at_command_finish (modem, res, &error);
    if (error && !act->failure)
        act->failure = g_steal_pointer (&error);
    g_clear_error (&error);
    if (!act->failure && !act->initial &&
        (!network_allowed (modem, act) || g_cancellable_is_cancelled (g_task_get_cancellable (task))))
        act->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_ABORTED, "Profile setup interrupted");

    /* Always release the APN table even if the second write fails. Never
     * clear the table, which may contain unrelated service profiles. */
    if (act->step == PROFILE_UNLOCK) {
        if (act->failure) {
            g_task_return_error (task, g_steal_pointer (&act->failure));
            g_object_unref (task);
            return;
        }
        if (act->initial) {
            command = g_strdup_printf ("+EIAAPN=\"%s\",0", act->apn);
            mm_base_modem_at_command (modem, command, 10, FALSE, (GAsyncReadyCallback) initial_apn_ready, task);
            return;
        }
        /* Capture the solicited activation ID before the generic +CGEV filter. */
        act->aid = G_MAXUINT;
        act->transaction = G_MAXUINT;
        act->ifup = g_regex_new ("(?:^|\\r\\n)\\+EIF: *([0-9]+), *ifup, *1, *([0-9.]+), *[0-9]+(?:\\r\\n|$)",
                                 G_REGEX_RAW, 0, NULL);
        mm_port_serial_at_add_unsolicited_msg_handler (act->primary, act->ifup,
                                                       (MMPortSerialAtUnsolicitedMsgFn) interface_up,
                                                       act, NULL);
        act->event = g_regex_new ("(?:^|\\r\\n)\\+CGEV: *ME PDN ACT ([0-9]+)(?:,[0-9]+)?(?:\\r\\n|$)",
                                  G_REGEX_RAW, 0, NULL);
        mm_port_serial_at_add_unsolicited_msg_handler (act->primary, act->event,
                                                       (MMPortSerialAtUnsolicitedMsgFn) pdn_activated,
                                                       act, NULL);
        command = g_strdup_printf ("+EAPNACT=1,\"%s\",\"default\",0", act->apn);
        mm_base_modem_at_command (modem, command, 60, FALSE, (GAsyncReadyCallback) activated, task);
        return;
    }
    act->step = act->failure ? PROFILE_UNLOCK : act->step + 1;
    switch (act->step) {
    case PROFILE_CREDENTIALS:
        command = g_strdup_printf ("+EAPNSET=\"%s\",1,\"\",\"\"", act->apn);
        break;
    case PROFILE_OPTIONS:
        command = g_strdup_printf ("+EAPNSET=\"%s\",2,\"type=default;protocol=IP;roaming_protocol=IP;"
                                   "authtype=0;carrier_enabled=1;max_conns=0;max_conns_time=0;"
                                   "wait_time=0;bearer_bitmask=0;inactive_timer=0\"", act->apn);
        break;
    case PROFILE_UNLOCK:
        command = g_strdup ("+EAPNLOCK=0");
        break;
    default:
        g_assert_not_reached ();
    }
    mm_base_modem_at_command (modem, command, 10, FALSE, (GAsyncReadyCallback) profile_ready, task);
}

/* The initial attach profile is selected by APN while the radio is off.
 * Gen93 assigns context IDs at activation, so the first +CGDCONT index
 * cannot identify this profile. Keep the acknowledged selection only for
 * the lifetime of this modem. It never indicates successful registration. */
static void
load_initial_settings (MMIfaceModem3gpp *self, GAsyncReadyCallback callback, gpointer data)
{
    const gchar *apn = ((MMModemMtkSoc *) self)->initial_apn;
    g_autoptr(GTask) task = g_task_new (self, NULL, callback, data);
    MMBearerProperties *props;

    if (!apn) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_NOT_FOUND,
                                 "No initial attach profile selected");
        return;
    }
    props = mm_bearer_properties_new ();
    mm_bearer_properties_set_apn (props, apn);
    mm_bearer_properties_set_ip_type (props, MM_BEARER_IP_FAMILY_IPV4);
    mm_bearer_properties_set_allowed_auth (props, ((MMModemMtkSoc *) self)->initial_auth);
    g_task_return_pointer (task, props, g_object_unref);
}

static MMBearerProperties *
load_initial_settings_finish (MMIfaceModem3gpp *self, GAsyncResult *res, GError **error)
{
    return g_task_propagate_pointer (G_TASK (res), error);
}

static void
set_initial_settings (MMIfaceModem3gpp *self, MMBearerProperties *props,
                      GAsyncReadyCallback callback, gpointer data)
{
    const gchar *apn = mm_bearer_properties_get_apn (props);
    MMBearerIpFamily ip = mm_bearer_properties_get_ip_type (props);
    MMBearerAllowedAuth auth = mm_bearer_properties_get_allowed_auth (props);
    GTask *task = g_task_new (self, NULL, callback, data);
    Activation *act;

    /* NetworkManager offers a mask of acceptable methods, including
     * NONE for a profile which does not require authentication. */
    if (!mm_mtk_soc_apn_valid (apn) ||
        (ip != MM_BEARER_IP_FAMILY_IPV4 && ip != MM_BEARER_IP_FAMILY_NONE && ip != MM_BEARER_IP_FAMILY_ANY) ||
        (auth != MM_BEARER_ALLOWED_AUTH_UNKNOWN && !(auth & MM_BEARER_ALLOWED_AUTH_NONE)) ||
        mm_bearer_properties_get_user (props) || mm_bearer_properties_get_password (props)) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                                 "MT6293 initial attach requires an IPv4 APN without credentials");
        g_object_unref (task);
        return;
    }
    act = g_new0 (Activation, 1);
    act->apn = g_strdup (apn);
    act->initial = TRUE;
    act->allowed_auth = auth;
    g_task_set_task_data (task, act, (GDestroyNotify) activation_free);
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+EAPNLOCK=1", 10, FALSE,
                              (GAsyncReadyCallback) profile_ready, task);
}

void
mm_mtk_gen93_setup_eps (MMIfaceModem3gppInterface *iface)
{
    iface->load_initial_eps_bearer = NULL;
    iface->load_initial_eps_bearer_finish = NULL;
    iface->load_initial_eps_bearer_settings = load_initial_settings;
    iface->load_initial_eps_bearer_settings_finish = load_initial_settings_finish;
    iface->set_initial_eps_bearer_settings = set_initial_settings;
}

static gboolean
is_ims_profile (MMBearerProperties *props)
{
    const gchar *apn = mm_bearer_properties_get_apn (props);

    return (mm_bearer_properties_get_apn_type (props) & MM_BEARER_APN_TYPE_IMS) ||
           (apn && (!g_ascii_strcasecmp (apn, "ims") || !g_ascii_strncasecmp (apn, "ims.mnc", 7)));
}

static void
connect_3gpp (MMBroadbandBearer *self, MMBroadbandModem *modem, MMPortSerialAt *primary,
              MMPortSerialAt *secondary, GCancellable *cancellable,
              GAsyncReadyCallback callback, gpointer data)
{
    MMBearerProperties *props = mm_base_bearer_peek_config (MM_BASE_BEARER (self));
    const gchar *apn = mm_bearer_properties_get_apn (props);
    GTask *task = g_task_new (self, cancellable, callback, data);
    Activation *act;

    if (is_ims_profile (props)) {
        mm_mtk_gen93_ims_connect (MM_BASE_MODEM (modem), primary, props, task);
        return;
    }
    act = g_new0 (Activation, 1);
    g_task_set_task_data (task, act, (GDestroyNotify) activation_free);
    act->port = mm_base_modem_get_best_data_port (MM_BASE_MODEM (modem), MM_PORT_TYPE_NET);
    act->allow_roaming = mm_bearer_properties_get_allow_roaming (props);
    if (!act->port || !network_allowed (MM_BASE_MODEM (modem), act) || !mm_mtk_soc_apn_valid (apn) ||
        mm_bearer_properties_get_ip_type (props) == MM_BEARER_IP_FAMILY_IPV6 ||
        mm_bearer_properties_get_user (props) || mm_bearer_properties_get_password (props)) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS,
                                 "An allowed network, an IP bearer with an APN and a free CCMNI port are required");
        g_object_unref (task);
        return;
    }
    act->apn = g_strdup (apn);
    act->primary = g_object_ref (primary);
    mm_base_modem_at_command (MM_BASE_MODEM (modem), "+EAPNLOCK=1", 10, FALSE,
                              (GAsyncReadyCallback) profile_ready, task);
}

static MMBearerConnectResult *
connect_finish (MMBroadbandBearer *self, GAsyncResult *res, GError **error)
{
    return g_task_propagate_pointer (G_TASK (res), error);
}

static void
disconnected (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;

    mm_base_modem_at_command_finish (modem, res, &error);
    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
deactivated (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    MMBearerMtkGen93 *bearer = g_task_get_source_object (task);
    GError *error = NULL;
    g_autofree gchar *command = NULL;

    mm_base_modem_at_command_finish (modem, res, &error);
    if (error) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    command = g_strdup_printf ("+EIF=%u,\"ifst\",\"down\",0", bearer->transaction);
    mm_base_modem_at_command (modem, command, 10, FALSE, (GAsyncReadyCallback) disconnected, task);
}

static void
disconnect_3gpp (MMBroadbandBearer *self, MMBroadbandModem *modem, MMPortSerialAt *primary,
                 MMPortSerialAt *secondary, MMPort *port, guint cid,
                 GAsyncReadyCallback callback, gpointer data)
{
    GTask *task = g_task_new (self, NULL, callback, data);
    g_autofree gchar *command = NULL;

    if (is_ims_profile (mm_base_bearer_peek_config (MM_BASE_BEARER (self)))) {
        mm_mtk_gen93_ims_disconnect (MM_BASE_MODEM (modem), task);
        return;
    }
    command = g_strdup_printf ("+EAPNACT=0,%u,1", cid);
    mm_base_modem_at_command (MM_BASE_MODEM (modem), command, 30, FALSE,
                              (GAsyncReadyCallback) deactivated, task);
}

static gboolean
disconnect_finish (MMBroadbandBearer *self, GAsyncResult *res, GError **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
created (GObject *source, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;
    MMBaseBearer *bearer = mm_broadband_bearer_new_finish (res, &error);

    if (bearer)
        g_task_return_pointer (task, bearer, g_object_unref);
    else
        g_task_return_error (task, error);
    g_object_unref (task);
}

static void
create_bearer (MMIfaceModem *self, MMBearerProperties *props,
               GAsyncReadyCallback callback, gpointer data)
{
    g_async_initable_new_async (mm_bearer_mtk_gen93_get_type (), G_PRIORITY_DEFAULT, NULL,
                                (GAsyncReadyCallback) created, g_task_new (self, NULL, callback, data),
                                MM_BASE_BEARER_MODEM, self, MM_BIND_TO, self,
                                MM_BASE_BEARER_CONFIG, props, NULL);
}

static MMBaseBearer *
create_bearer_finish (MMIfaceModem *self, GAsyncResult *res, GError **error)
{
    return g_task_propagate_pointer (G_TASK (res), error);
}

static void
mm_bearer_mtk_gen93_class_init (MMBearerMtkGen93Class *klass)
{
    klass->connect_3gpp = connect_3gpp;
    klass->connect_3gpp_finish = connect_finish;
    klass->disconnect_3gpp = disconnect_3gpp;
    klass->disconnect_3gpp_finish = disconnect_finish;
}

static void mm_bearer_mtk_gen93_init (MMBearerMtkGen93 *self) {}

void
mm_mtk_gen93_setup_bearer (MMIfaceModemInterface *iface)
{
    iface->create_bearer = create_bearer;
    iface->create_bearer_finish = create_bearer_finish;
}
