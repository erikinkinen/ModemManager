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

/* MT6293 automatic IMS PDN. The carrier owns the APN and P-CSCF.
 * Bringing the link up says nothing about SIP registration or voice. */

#include <config.h>
#include <arpa/inet.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

#include "mm-mt6293.h"
#include "mm-mtk-gen93.h"
#include "mm-modem-mtk-soc.h"
#include "mm-mtk-gen93-ims.h"
#include "mm-base-modem-at.h"
#include "mm-broadband-bearer.h"
#include "mm-iface-modem.h"
#include "mm-iface-modem-3gpp.h"
#include "mm-modem-helpers.h"
#include "mm-port-net.h"

#define IMS_DEVICE MM_MT6293_IMS_DEVICE
#define IMS_ENV MM_MT6293_IMS_DIR "/imsd.env"
#define IMS_OWNER "mt6293-ims-owner"
#define IMS_SESSION "mt6293-ims-session"
#define IMS_CONTROL "/run/imsd-volla/activate"

typedef enum {
    CHECK_REPORTING,
    CHECK_IDLE,
    CHECK_DOMAIN,
    CHECK_VOPS,
    CHECK_CALLS,
    REPORT,
    SUBSCRIBE,
    ENABLE,
    READ_CONTEXT,
    RECHECK_VOPS,
    READ_ADDRESS,
    REQUEST_DOMAIN,
    REQUEST_VOPS,
    REQUEST_CALLS,
    REQUEST_ACTIVE,
    REQUEST_CONTEXT,
    DISABLE,
    UNSUBSCRIBE,
    RESTORE,
    DONE
} ImsStep;

typedef struct {
    MMBaseModem *modem;
    MMPortSerialAt *primary;
    GRegex *event;
    GRegex *mapping;
    gboolean allow_roaming;
    ImsStep step;
    ImsStep undo;
    GError *failure;
    guint polls;
    guint cid;
    guint transaction;
    gboolean rejected;
    gboolean notified;
    gboolean requested;
    GSocket *control;
    gint64 deadline;
    gboolean disconnect;
    gchar *proxies;
    gchar *mapped_address;
} ImsOperation;

static gboolean
ims_profile_allowed (MMBearerProperties *props)
{
    const gchar *apn = mm_bearer_properties_get_apn (props);

    return apn && !g_ascii_strcasecmp (apn, "ims") &&
           mm_bearer_properties_get_apn_type (props) == MM_BEARER_APN_TYPE_IMS &&
           mm_bearer_properties_get_ip_type (props) == MM_BEARER_IP_FAMILY_IPV4V6 &&
           mm_bearer_properties_get_profile_id (props) == MM_3GPP_PROFILE_ID_UNKNOWN &&
           !mm_bearer_properties_get_user (props) && !mm_bearer_properties_get_password (props);
}

static gboolean
ims_network_allowed (MMBaseModem *modem, gboolean allow_roaming)
{
    g_autoptr(MmGdbusModem3gppSkeleton) skeleton = NULL;
    MMModem3gppRegistrationState state;
    const gchar *operator_code;

    g_object_get (modem,
                  MM_IFACE_MODEM_3GPP_REGISTRATION_STATE, &state,
                  MM_IFACE_MODEM_3GPP_DBUS_SKELETON, &skeleton, NULL);
    if (!skeleton || !mm_mtk_soc_registration_allowed (state, allow_roaming) ||
        mm_iface_modem_get_access_technologies (MM_IFACE_MODEM (modem)) != MM_MODEM_ACCESS_TECHNOLOGY_LTE)
        return FALSE;
    operator_code = mm_gdbus_modem3gpp_get_operator_code (MM_GDBUS_MODEM3GPP (skeleton));
    return operator_code && mm_3gpp_parse_operator_id (operator_code, NULL, NULL, NULL, NULL);
}

/* Both colon notation and the decimal octets of +CGPIAF=0 occur on AT
 * ports. Reformat from the binary address before writing an environment. */
static gchar *
ims_address (const gchar *text)
{
    struct in6_addr addr;
    gchar canonical[INET6_ADDRSTRLEN];

    if (!text || !*text)
        return NULL;
    if (inet_pton (AF_INET6, text, &addr) != 1) {
        g_auto(GStrv) octets = g_strsplit (text, ".", 17);
        guint i;

        if (g_strv_length (octets) != 16)
            return NULL;
        for (i = 0; i < 16; i++) {
            guint n;

            if (!g_ascii_isdigit (*octets[i]) || !mm_get_uint_from_str (octets[i], &n) || n > 255)
                return NULL;
            addr.s6_addr[i] = n;
        }
    }
    if (IN6_IS_ADDR_UNSPECIFIED (&addr) || IN6_IS_ADDR_LOOPBACK (&addr) ||
        IN6_IS_ADDR_LINKLOCAL (&addr) || IN6_IS_ADDR_MULTICAST (&addr) ||
        IN6_IS_ADDR_V4MAPPED (&addr) || IN6_IS_ADDR_V4COMPAT (&addr))
        return NULL;
    return g_strdup (inet_ntop (AF_INET6, &addr, canonical, sizeof (canonical)));
}

/* The MT6293 leaves address and gateway empty. Require its exact field
 * layout. In particular never use a DNS server as a SIP proxy. */
static gboolean
ims_context (ImsOperation *op, const gchar *str)
{
    g_autoptr(GRegex) pattern = g_regex_new (
        "\\A\\+CGCONTRDP: *([0-9]+),[0-9]+,\"([^\"]+)\","
        "\"\",\"\",\"[0-9A-Fa-f:.]*\",\"[0-9A-Fa-f:.]*\","
        "\"([0-9A-Fa-f:.]*)\"(?:,\"([0-9A-Fa-f:.]*)\")?(?:,[0-9,\"]*)?\\z", 0, 0, NULL);
    g_autoptr(GMatchInfo) info = NULL;
    g_autofree gchar *apn = NULL;
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autofree gchar *a = NULL;
    g_autofree gchar *b = NULL;

    if (!str || !g_regex_match (pattern, str, 0, &info) ||
        !mm_get_uint_from_match_info (info, 1, &op->cid) || !op->cid || op->cid > MM_MT6293_MAX_CID)
        return FALSE;
    apn = g_match_info_fetch (info, 2);
    if (!mm_mtk_soc_apn_matches ("ims", apn))
        return FALSE;
    first = g_match_info_fetch (info, 3);
    second = g_match_info_fetch (info, 4);
    a = ims_address (first);
    b = ims_address (second);
    if (!a && !b)
        return FALSE;
    op->proxies = a && b && strcmp (a, b) ? g_strconcat (a, ",", b, NULL) : g_strdup (a ? a : b);
    return TRUE;
}

static gchar *
ims_local (guint expected, const gchar *str)
{
    g_autoptr(GRegex) pattern = g_regex_new (
        "\\A\\+CGPADDR: *([0-9]+), *\"([0-9A-Fa-f:.]*)\"(?:, *\"([0-9A-Fa-f:.]*)\")?\\z", 0, 0, NULL);
    g_autoptr(GMatchInfo) info = NULL;
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    guint cid;

    if (!str || !g_regex_match (pattern, str, 0, &info) ||
        !mm_get_uint_from_match_info (info, 1, &cid) || cid != expected)
        return NULL;
    first = g_match_info_fetch (info, 2);
    second = g_match_info_fetch (info, 3);
    return ims_address (second && *second ? second : first);
}

static void
ims_event (MMPortSerialAt *port, GMatchInfo *info, gpointer data)
{
    ImsOperation *op = data;
    g_autofree gchar *kind = g_match_info_fetch (info, 1);

    /* A notify is a request, never proof the context exists. */
    if (!g_ascii_strcasecmp (kind, "reject"))
        op->rejected = TRUE;
    else if (!g_ascii_strcasecmp (kind, "notify"))
        op->notified = TRUE;
}

static void
ims_mapping (MMPortSerialAt *port, GMatchInfo *info, gpointer data)
{
    ImsOperation *op = data;
    g_autofree gchar *action = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *address = NULL;
    struct in_addr ipv4;
    guint id;

    if (op->step < ENABLE || op->step >= DISABLE)
        return;
    action = g_match_info_fetch (info, 2);
    if (!mm_get_uint_from_match_info (info, 1, &id) || mm_mtk_gen93_ccmni_id (id) == G_MAXUINT ||
        (op->transaction != G_MAXUINT && op->transaction != id) ||
        !g_str_equal (action, "ifup")) {
        op->rejected = TRUE;
        return;
    }
    op->transaction = id;

    /* A dual-stack link can announce IPv4 first. Only the IPv6 address
     * from this transaction can corroborate the IMS context address. */
    text = g_match_info_fetch (info, 3);
    if (text && inet_pton (AF_INET, text, &ipv4) == 1)
        return;
    address = ims_address (text);
    if (!address || (op->mapped_address && !g_str_equal (op->mapped_address, address)))
        op->rejected = TRUE;
    else if (!op->mapped_address)
        op->mapped_address = g_steal_pointer (&address);
}

static gboolean
ims_link_matches (guint transaction)
{
    g_autofree gchar *value = NULL;
    guint index;

    return transaction != G_MAXUINT &&
           g_file_get_contents ("/sys/class/net/" IMS_DEVICE "/ccmni_id", &value, NULL, NULL) &&
           mm_get_uint_from_str (g_strstrip (value), &index) && mm_mtk_gen93_ccmni_matches (transaction, index);
}

static void
ims_operation_free (ImsOperation *op)
{
    g_clear_object (&op->control);
    g_clear_object (&op->primary);
    g_clear_object (&op->modem);
    g_clear_pointer (&op->event, g_regex_unref);
    g_clear_pointer (&op->mapping, g_regex_unref);
    g_clear_error (&op->failure);
    g_free (op->proxies);
    g_free (op->mapped_address);
    g_free (op);
}

static void
ims_release (MMBaseModem *modem)
{
    g_unlink (IMS_ENV);
    g_object_set_data (G_OBJECT (modem), IMS_OWNER, NULL);
    g_object_unref (modem);
}

static void
ims_status_changed (MMBaseBearer *self, GParamSpec *pspec, gpointer unused)
{
    if (mm_base_bearer_get_status (self) == MM_BEARER_STATUS_DISCONNECTED)
        g_object_set_data (G_OBJECT (self), IMS_SESSION, NULL);
}

static void
ims_unwatch (ImsOperation *op)
{
    if (!op->event)
        return;
    mm_port_serial_at_add_unsolicited_msg_handler (op->primary, op->event, NULL, NULL, NULL);
    mm_port_serial_at_add_unsolicited_msg_handler (op->primary, op->mapping, NULL, NULL, NULL);
    mm_port_serial_at_enable_unsolicited_msg_handler (op->primary, op->mapping, FALSE);
    mm_port_serial_at_enable_unsolicited_msg_handler (op->primary, op->event, FALSE);
}

static gboolean
ims_publish (GTask *task, const gchar *str)
{
    ImsOperation *op = g_task_get_task_data (task);
    GObject *bearer = g_task_get_source_object (task);
    g_autofree gchar *local = ims_local (op->cid, str);
    g_autofree gchar *env = NULL;
    g_autoptr(MMPortNet) port = NULL;
    g_autoptr(MMBearerIpConfig) config = NULL;
    MMBearerConnectResult *result;

    if (!local || g_strcmp0 (local, op->mapped_address) || !ims_link_matches (op->transaction))
        return FALSE;
    env = g_strdup_printf ("DEV=" IMS_DEVICE "\nLOCAL=%s\nPCSCF_DISCOVERED=%s\nPCSCF_DISCOVERY=found\n",
                           local, op->proxies);
    if (!g_file_set_contents_full (IMS_ENV, env, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &op->failure))
        return FALSE;

    port = mm_port_net_new (IMS_DEVICE);
    config = mm_bearer_ip_config_new ();
    mm_bearer_ip_config_set_method (config, MM_BEARER_IP_METHOD_STATIC);
    mm_bearer_ip_config_set_address (config, local);
    mm_bearer_ip_config_set_prefix (config, 128);
    result = mm_bearer_connect_result_new (MM_PORT (port), NULL, config);
    mm_bearer_connect_result_set_profile_id (result, op->cid);
    ims_unwatch (op);
    g_object_set_data_full (bearer, IMS_SESSION, g_object_ref (op->modem), (GDestroyNotify) ims_release);
    g_signal_handlers_disconnect_by_func (bearer, ims_status_changed, NULL);
    g_signal_connect (bearer, "notify::" MM_BASE_BEARER_STATUS, G_CALLBACK (ims_status_changed), NULL);
    g_task_return_pointer (task, result, (GDestroyNotify) mm_bearer_connect_result_unref);
    g_object_unref (task);
    return TRUE;
}

static void ims_dispatch (GTask *task);

/* Only the supervisor that created this bearer can request a Gen93
 * activation. Keep all raw hardware access outside ModemManager. */
static gboolean
ims_control_send (GTask *task)
{
    ImsOperation *op = g_task_get_task_data (task);
    g_autoptr(GSocketAddress) address = g_unix_socket_address_new (IMS_CONTROL);
    g_autoptr(GCredentials) credentials = NULL;
    const gchar *path;

    path = mm_base_bearer_get_path (MM_BASE_BEARER (g_task_get_source_object (task)));
    if (!path || !*path || strlen (path) > 128)
        return FALSE;
    op->control = g_socket_new (G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_SEQPACKET,
                                G_SOCKET_PROTOCOL_DEFAULT, NULL);
    if (!op->control)
        return FALSE;
    g_socket_set_blocking (op->control, FALSE);
    if (!g_socket_connect (op->control, address, NULL, NULL))
        return FALSE;
    credentials = g_socket_get_credentials (op->control, NULL);
    if (!credentials || g_credentials_get_unix_user (credentials, NULL) != geteuid ())
        return FALSE;
    op->deadline = g_get_monotonic_time () + 30 * G_TIME_SPAN_SECOND;
    return g_socket_send (op->control, path, strlen (path), NULL, NULL) == (gssize) strlen (path);
}

static gboolean
ims_control_poll (gpointer data)
{
    GTask *task = G_TASK (data);
    ImsOperation *op = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    gchar reply[2];
    gssize len;

    if (op->rejected || !ims_network_allowed (op->modem, op->allow_roaming) ||
        g_cancellable_is_cancelled (g_task_get_cancellable (task)))
        op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_ABORTED,
                                           "Interrupted IMS activation");
    else if (g_get_monotonic_time () >= op->deadline)
        op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_TIMEOUT,
                                           "IMS supervisor timed out");
    else {
        len = g_socket_receive (op->control, reply, sizeof (reply), NULL, &error);
        if (len < 0 && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK))
            return G_SOURCE_CONTINUE;
        /* Even a returned context needs the normal AT address, proxy
         * and kernel interface checks. Never infer registration here. */
        if (len == 1 && (reply[0] == 'C' || reply[0] == 'D'))
            op->step = READ_CONTEXT;
        else if (len == 1 && reply[0] == 'R')
            op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                               "Modem rejected the IMS context");
        else
            op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                               "No usable IMS activation response");
    }
    g_clear_object (&op->control);
    ims_dispatch (task);
    return G_SOURCE_REMOVE;
}

static gboolean
ims_control_allowed (ImsOperation *op)
{
    return !op->rejected && !op->notified && op->transaction == G_MAXUINT &&
           !op->requested && ims_network_allowed (op->modem, op->allow_roaming);
}

static gboolean
ims_poll (gpointer data)
{
    ims_dispatch (G_TASK (data));
    return G_SOURCE_REMOVE;
}

static void
ims_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    ImsOperation *op = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    const gchar *str = mm_base_modem_at_command_finish (modem, res, &error);

    if (error && !op->failure)
        op->failure = g_steal_pointer (&error);
    if (op->step >= DISABLE) {
        /* Even a failed disable must not strand the other subscriptions. */
        op->step++;
    } else if (!op->failure) {
        switch (op->step) {
        case CHECK_REPORTING:
            if (!str || !g_regex_match_simple ("\\A\\+CIREG: *0, *0, *0\\z", str, 0, 0))
                op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                                   "IMS registration or reporting already in use");
            op->step = CHECK_IDLE;
            break;
        case CHECK_IDLE:
            if (!str || *str)
                op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                                   "IMS setup requires an idle modem");
            op->step = CHECK_DOMAIN;
            break;
        case CHECK_DOMAIN:
        case REQUEST_DOMAIN:
            /* TS 27.007 +CEVDP settings 2 and 3 allow both domains.
             * Leave the user's preference and CS fallback untouched. */
            if (!str || !g_regex_match_simple ("\\A\\+CEVDP: *[23]\\z", str, 0, 0))
                op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                                   "MT6293 requires IMS and CS voice to be allowed");
            op->step = op->step == CHECK_DOMAIN ? CHECK_VOPS : REQUEST_VOPS;
            break;
        case CHECK_VOPS:
        case RECHECK_VOPS:
        case REQUEST_VOPS:
            /* The second field reports the network indication. The first
             * only controls unsolicited reporting. Neither proves IMS
             * registration. Recheck after the asynchronous PDN wait. */
            if (!str || !g_regex_match_simple ("\\A\\+CIREP: *[01], *1\\z", str, 0, 0))
                op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                                   "No positive LTE IMS voice indication");
            if (op->step == RECHECK_VOPS)
                op->step = READ_ADDRESS;
            else
                op->step = op->step == CHECK_VOPS ? CHECK_CALLS : REQUEST_CALLS;
            break;
        case CHECK_CALLS:
        case REQUEST_CALLS:
            if (!str || *str)
                op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                                   "Cannot start IMS during a call");
            op->step = op->step == CHECK_CALLS ? REPORT : REQUEST_ACTIVE;
            break;
        case REQUEST_ACTIVE:
            if (!str || (*str && !g_regex_match_simple (
                    "\\A\\+CGACT: *[0-9]+, *0(?:\\r?\\n\\+CGACT: *[0-9]+, *0)*\\z", str, 0, 0)))
                op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                                   "Active or unknown packet context");
            op->step = REQUEST_CONTEXT;
            break;
        case REQUEST_CONTEXT:
            if (!str || *str || !ims_control_allowed (op) ||
                g_cancellable_is_cancelled (g_task_get_cancellable (task)) ||
                !ims_control_send (task))
                op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                                   "Cannot request a dedicated IMS context");
            else {
                op->requested = TRUE;
                g_timeout_add (100, ims_control_poll, task);
                return;
            }
            break;
        case REPORT:
            op->step = SUBSCRIBE;
            break;
        case SUBSCRIBE:
            op->step = ENABLE;
            break;
        case ENABLE:
            op->step = READ_CONTEXT;
            break;
        case READ_CONTEXT:
            if (!str || !*str) {
                /* Allow automatic setup first. Only the opt-in supervisor
                 * opens the socket, and only while connecting its bearer. */
                if (str && !op->polls && ims_control_allowed (op) &&
                    g_file_test (IMS_CONTROL, G_FILE_TEST_EXISTS)) {
                    op->step = REQUEST_DOMAIN;
                    break;
                }
                if (++op->polls >= 4)
                    op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_TIMEOUT,
                                                       "No automatic IMS context");
            } else if (!ims_context (op, str))
                op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                                   "Missing or ambiguous IMS proxy information");
            else
                op->step = RECHECK_VOPS;
            break;
        case READ_ADDRESS:
            if (!op->rejected && !g_cancellable_is_cancelled (g_task_get_cancellable (task)) &&
                ims_network_allowed (modem, op->allow_roaming) && ims_publish (task, str))
                return;
            if (!op->failure)
                op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                                   "No matching IMS interface and address");
            break;
        default:
            g_assert_not_reached ();
        }
        if (!op->failure && op->step == READ_CONTEXT && !op->rejected &&
            !g_cancellable_is_cancelled (g_task_get_cancellable (task))) {
            g_timeout_add (5000, ims_poll, task);
            return;
        }
    }
    ims_dispatch (task);
}

static void
ims_dispatch (GTask *task)
{
    static const gchar *const commands[] = {
        [CHECK_REPORTING] = "+CIREG?",
        [CHECK_IDLE]      = "+CGCONTRDP",
        [CHECK_DOMAIN]    = "+CEVDP?",
        [CHECK_VOPS]      = "+CIREP?",
        [CHECK_CALLS]     = "+CLCC",
        [REPORT]          = "+CIREG=2",
        [SUBSCRIBE]       = "+EIMSPDN= \"onoff\", 1",
        [ENABLE]          = "+EIMS=1",
        [READ_CONTEXT]    = "+CGCONTRDP",
        [RECHECK_VOPS]    = "+CIREP?",
        [REQUEST_DOMAIN]  = "+CEVDP?",
        [REQUEST_VOPS]    = "+CIREP?",
        [REQUEST_CALLS]   = "+CLCC",
        [REQUEST_ACTIVE]  = "+CGACT?",
        [REQUEST_CONTEXT] = "+CGCONTRDP",
        [DISABLE]         = "+EIMS=0",
        [UNSUBSCRIBE]     = "+EIMSPDN= \"onoff\", 0",
        [RESTORE]         = "+CIREG=0"
    };
    ImsOperation *op = g_task_get_task_data (task);
    GObject *bearer = g_task_get_source_object (task);
    g_autofree gchar *command = NULL;

    if (op->step < DISABLE) {
        if (!op->failure && (op->rejected || !ims_network_allowed (op->modem, op->allow_roaming) ||
                             g_cancellable_is_cancelled (g_task_get_cancellable (task))))
            op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_ABORTED,
                                               "IMS setup interrupted");
        if (op->failure)
            op->step = op->undo;
    }
    /* Record ownership before each write. The modem may apply the
     * request even if the final OK never reaches the host. */
    switch (op->step) {
    case REPORT:
        op->undo = RESTORE;
        break;
    case SUBSCRIBE:
        op->undo = UNSUBSCRIBE;
        op->event = g_regex_new ("\\r\\n\\+EIMSPDN: *\"([a-z]+)\"[^\\r\\n]*\\r\\n",
                                 G_REGEX_RAW | G_REGEX_CASELESS, 0, NULL);
        op->mapping = g_regex_new ("\\r\\n\\+EIF: *([0-9]+), *(ifup|ifdown)"
                                   "(?:, *[0-9]+, *([0-9A-Fa-f:.]+))?(?:, *[^\\r\\n]*)?\\r\\n",
                                   G_REGEX_RAW, 0, NULL);
        mm_port_serial_at_add_unsolicited_msg_handler (op->primary, op->event, ims_event, op, NULL);
        mm_port_serial_at_add_unsolicited_msg_handler (op->primary, op->mapping, ims_mapping, op, NULL);
        break;
    case ENABLE:
        op->undo = DISABLE;
        break;
    case READ_ADDRESS:
        command = g_strdup_printf ("+CGPADDR=%u", op->cid);
        break;
    case DONE:
        ims_unwatch (op);
        if (!op->disconnect)
            g_object_set_data (G_OBJECT (op->modem), IMS_OWNER, NULL);
        else if (!op->failure)
            g_object_set_data (bearer, IMS_SESSION, NULL);
        if (op->failure)
            g_task_return_error (task, g_steal_pointer (&op->failure));
        else
            g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    default:
        break;
    }
    mm_base_modem_at_command (op->modem, command ? command : commands[op->step], 5, FALSE,
                              (GAsyncReadyCallback) ims_ready, task);
}

void
mm_mtk_gen93_ims_connect (MMBaseModem *modem, MMPortSerialAt *primary, MMBearerProperties *props, GTask *task)
{
    ImsOperation *op;

    if (!ims_profile_allowed (props) ||
        !ims_network_allowed (modem, mm_bearer_properties_get_allow_roaming (props))) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                                 "A dedicated IMS profile on an allowed LTE network is required");
        g_object_unref (task);
        return;
    }
    if (g_object_get_data (G_OBJECT (modem), IMS_OWNER)) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_IN_PROGRESS,
                                 "MT6293 IMS is already in use");
        g_object_unref (task);
        return;
    }
    g_object_set_data (G_OBJECT (modem), IMS_OWNER, g_task_get_source_object (task));
    op = g_new0 (ImsOperation, 1);
    op->modem = g_object_ref (modem);
    op->primary = g_object_ref (primary);
    op->transaction = G_MAXUINT;
    op->allow_roaming = mm_bearer_properties_get_allow_roaming (props);
    op->step = CHECK_REPORTING;
    op->undo = DONE;
    g_task_set_check_cancellable (task, FALSE);
    g_task_set_task_data (task, op, (GDestroyNotify) ims_operation_free);
    ims_dispatch (task);
}

void
mm_mtk_gen93_ims_disconnect (MMBaseModem *modem, GTask *task)
{
    ImsOperation *op;

    if (g_object_get_data (G_OBJECT (g_task_get_source_object (task)), IMS_SESSION) != modem) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "No MT6293 IMS session to release");
        g_object_unref (task);
        return;
    }
    g_unlink (IMS_ENV);
    op = g_new0 (ImsOperation, 1);
    op->modem = g_object_ref (modem);
    op->disconnect = TRUE;
    op->step = DISABLE;
    g_task_set_task_data (task, op, (GDestroyNotify) ims_operation_free);
    ims_dispatch (task);
}

gboolean
mm_mtk_gen93_ims_active (MMBaseModem *modem)
{
    GObject *bearer = g_object_get_data (G_OBJECT (modem), IMS_OWNER);

    return bearer && g_object_get_data (bearer, IMS_SESSION) == modem &&
           mm_base_bearer_get_status (MM_BASE_BEARER (bearer)) == MM_BEARER_STATUS_CONNECTED &&
           ims_network_allowed (modem, mm_bearer_properties_get_allow_roaming (
               mm_base_bearer_peek_config (MM_BASE_BEARER (bearer))));
}
