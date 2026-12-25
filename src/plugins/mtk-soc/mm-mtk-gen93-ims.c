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

/* MT6293 IMS PDN. The carrier owns the APN and P-CSCF.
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
#include "mm-mtk-soc-slots.h"
#include "mm-mtk-soc-radio.h"
#include "mm-mtk-gen93-inventory.h"
#include "mm-mtk-gen93-release.h"
#include "mm-mtk-soc-voice.h"
#include "mm-base-modem-at.h"
#include "mm-broadband-bearer.h"
#include "mm-call-list.h"
#include "mm-iface-modem-voice.h"
#include "mm-iface-modem.h"
#include "mm-iface-modem-3gpp.h"
#include "mm-modem-helpers.h"
#include "mm-port-net.h"

#define IMS_DEVICE MM_MT6293_IMS_DEVICE
#define IMS_WATCH "mt6293-ims-voice"
#define IMS_AT_BEARER "/run/imsd/at-bearer"
#define IMS_OWNER "mt6293-ims-owner"
#define IMS_SESSION "mt6293-ims-session"
#define IMS_CONTROL "/run/imsd/activate"

typedef enum {
    CONFIGURE_NETWORK,
    CHECK_REPORTING,
    CHECK_IDLE,
    CHECK_DOMAIN,
    CHECK_VOPS,
    CHECK_CALLS,
    CHECK_ACTIVE,
    LOCK_APN,
    SET_AUTH,
    SET_PROFILE,
    UNLOCK_APN,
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
    AT_ACTIVATE,
    /* The remaining steps only run during cleanup. */
    FIND_OWNED,
    UNSUBSCRIBE,
    RESTORE,
    DONE
} ImsStep;

typedef struct {
    MMBaseModem *modem;
    MMPortSerialAt *primary;
    GRegex *event;
    GRegex *mapping;
    GRegex *activation;
    gboolean allow_roaming;
    gboolean explicit_at;
    gboolean locked;
    guint aid;
    ImsStep step;
    ImsStep undo;
    GError *failure;
    guint polls;
    guint cid;
    guint ebi;
    guint transaction;
    gboolean rejected;
    gboolean notified;
    gboolean requested;
    GSocket *control;
    gint64 deadline;
    gboolean disconnect;
    gchar *proxies[3];
    gchar *mapped_address;
    MMMtkGen93Inventory *inventory;
} ImsOperation;

gboolean
mm_mtk_gen93_ims_profile_allowed (MMBearerProperties *props)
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
    if (!skeleton || !mm_mtk_soc_slots_exclusive (modem, TRUE) ||
        !mm_mtk_soc_registration_allowed (state, allow_roaming) ||
        mm_iface_modem_get_access_technologies (MM_IFACE_MODEM (modem)) != MM_MODEM_ACCESS_TECHNOLOGY_LTE)
        return FALSE;
    operator_code = mm_gdbus_modem3gpp_get_operator_code (MM_GDBUS_MODEM3GPP (skeleton));
    return operator_code && mm_3gpp_parse_operator_id (operator_code, NULL, NULL, NULL, NULL);
}

/* The context has an unprefixed IID and the event has its link-local
 * address. Canonicalize only the expected half of each report. */
static gchar *
ims_link_local (const gchar *text, gboolean event)
{
    static const guint8 prefix[8] = { 0xfe, 0x80 };
    struct in6_addr addr;
    gchar canonical[INET6_ADDRSTRLEN];

    if (!mm_mtk_gen93_parse_ipv6 (text, &addr) ||
        memcmp (addr.s6_addr, event ? prefix : in6addr_any.s6_addr, 8) ||
        !memcmp (addr.s6_addr + 8, in6addr_any.s6_addr, 8) ||
        IN6_IS_ADDR_LOOPBACK (&addr) || IN6_IS_ADDR_V4MAPPED (&addr))
        return NULL;
    memcpy (addr.s6_addr, prefix, 8);
    return g_strdup (inet_ntop (AF_INET6, &addr, canonical, sizeof (canonical)));
}

/* The MT6293 leaves address and gateway empty. Require its exact field
 * layout. In particular never use a DNS server as a SIP proxy. */
static gboolean
ims_context (ImsOperation *op, const gchar *str)
{
    g_autoptr(GRegex) pattern = g_regex_new (
        "\\A\\+CGCONTRDP: *([0-9]+),([0-9]+),\"([^\"]+)\","
        "\"\",\"\",\"[0-9A-Fa-f:.]*\",\"[0-9A-Fa-f:.]*\","
        "\"([0-9A-Fa-f:.]*)\"(?:,\"([0-9A-Fa-f:.]*)\")?(?:,[0-9,\"]*)?\\z", 0, 0, NULL);
    g_autoptr(GMatchInfo) info = NULL;
    g_autofree gchar *apn = NULL;
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autofree gchar *a = NULL;
    g_autofree gchar *b = NULL;

    if (!str || !g_regex_match (pattern, str, 0, &info) ||
        !mm_get_uint_from_match_info (info, 1, &op->cid) || !op->cid || op->cid > MM_MT6293_MAX_CID ||
        !mm_get_uint_from_match_info (info, 2, &op->ebi))
        return FALSE;
    apn = g_match_info_fetch (info, 3);
    if (!mm_mtk_soc_apn_matches ("ims", apn))
        return FALSE;
    first = g_match_info_fetch (info, 4);
    second = g_match_info_fetch (info, 5);
    a = mm_mtk_gen93_ims_address (first);
    b = mm_mtk_gen93_ims_address (second);
    if (!a && !b)
        return FALSE;
    g_free (op->proxies[0]);
    g_free (op->proxies[1]);
    op->proxies[0] = g_strdup (a ? a : b);
    op->proxies[1] = a && b && strcmp (a, b) ? g_strdup (b) : NULL;
    return TRUE;
}

static gchar *
ims_local (guint expected, const gchar *str, gboolean slaac)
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
    if (slaac)
        return ims_link_local (second && *second ? second : first, FALSE);
    return mm_mtk_gen93_ims_address (second && *second ? second : first);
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

    if (op->step < ENABLE || op->step >= FIND_OWNED)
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
    address = op->explicit_at ? ims_link_local (text, TRUE) : mm_mtk_gen93_ims_address (text);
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
    g_clear_pointer (&op->activation, g_regex_unref);
    g_clear_error (&op->failure);
    g_clear_pointer (&op->inventory, mm_mtk_gen93_inventory_free);
    g_free (op->proxies[0]);
    g_free (op->proxies[1]);
    g_free (op->mapped_address);
    g_free (op);
}

/* A watcher lives only while the IMS bearer owns its context. One AT
 * command can be outstanding. A packet-domain event during a read makes
 * the response stale, even if the modem recycles the same context ID. */
typedef struct {
    MMBaseModem    *modem;
    MMPortSerialAt *port;
    GRegex         *event;
    MMMtkSocVoice   voice;
    GVariant       *snapshot;
    guint           timer;
    gboolean        busy;
    gboolean        pending;
    gboolean        qos;
    gboolean        stopped;
} ImsVoiceMonitor;

/* Keep private metadata with its owner. No snapshot survives release or
 * a daemon restart, even if a bearer object path is later reused. */
GVariant *
mm_mtk_gen93_ims_bearer (MMBaseModem *modem)
{
    ImsVoiceMonitor *watch = g_object_get_data (G_OBJECT (modem), IMS_WATCH);

    if (watch && mm_mtk_gen93_ims_active (modem))
        return g_variant_ref (watch->snapshot);
    if (g_object_get_data (G_OBJECT (modem), IMS_OWNER))
        return NULL; /* Activation, teardown or an unconfirmed release. */
    return g_variant_ref_sink (g_variant_new ("(oss@as)", "/", "", "", g_variant_new_strv (NULL, 0)));
}

gchar *
mm_mtk_gen93_ims_voice (MMBaseModem *modem)
{
    ImsVoiceMonitor *watch = g_object_get_data (G_OBJECT (modem), IMS_WATCH);

    if (watch && mm_mtk_gen93_ims_active (modem))
        return mm_mtk_soc_voice_status (&watch->voice);
    return g_strdup ("");
}

static gboolean voice_check (gpointer data);

static void
voice_schedule (ImsVoiceMonitor *watch, guint delay_ms)
{
    if (watch->timer)
        g_source_remove (watch->timer);
    watch->timer = g_timeout_add_full (G_PRIORITY_DEFAULT, delay_ms, voice_check, watch, NULL);
}

static void
voice_event (MMPortSerialAt *port, GMatchInfo *info, gpointer data)
{
    ImsVoiceMonitor *watch = data;

    if (!mm_mtk_soc_voice_event (&watch->voice, info))
        return;
    if (watch->busy)
        watch->pending = TRUE;
    else
        voice_schedule (watch, 200);
}

static MMMtkSocQueryResult
voice_error_kind (const GError *error)
{
    if (g_error_matches (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_NOT_SUPPORTED) ||
        g_error_matches (error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED))
        return MM_MTK_SOC_QUERY_UNSUPPORTED;
    if (g_error_matches (error, MM_SERIAL_ERROR, MM_SERIAL_ERROR_RESPONSE_TIMEOUT) ||
        g_error_matches (error, MM_CORE_ERROR, MM_CORE_ERROR_TIMEOUT))
        return MM_MTK_SOC_QUERY_TIMEOUT;
    /* A bare ERROR can also mean the modem has no matching context. */
    return MM_MTK_SOC_QUERY_ERROR;
}

static void
voice_ready (MMBaseModem *modem, GAsyncResult *res, ImsVoiceMonitor *watch)
{
    g_autoptr(GError) error = NULL;
    const gchar *str = mm_base_modem_at_command_finish (modem, res, &error);

    watch->busy = FALSE;
    if (watch->stopped) {
        g_free (watch);
        return;
    }
    if (!mm_mtk_gen93_ims_active (modem)) {
        watch->voice.active = FALSE;
        return;
    }
    if (watch->pending) {
        voice_schedule (watch, 200);
        return;
    }
    if (watch->qos) {
        mm_mtk_soc_voice_qos (&watch->voice, str);
        if (error)
            watch->voice.qos_result = voice_error_kind (error);
    } else {
        gboolean dedicated = mm_mtk_soc_voice_contexts (&watch->voice, str);

        if (error)
            watch->voice.context_result = voice_error_kind (error);
        /* Read QoS once at baseline, even with no secondary context.
         * This distinguishes unsupported queries before the first call. */
        if (dedicated || watch->voice.checks == 1) {
            watch->qos = TRUE;
            watch->busy = TRUE;
            mm_base_modem_at_command (modem, "+CGEQOSRDP", 3, FALSE,
                                      (GAsyncReadyCallback) voice_ready, watch);
            return;
        }
    }
    /* Gen93 reports changes via NW MODIFY but some configurations may
     * suppress URCs. Read back periodically, backing off on AT errors. */
    if (error || (!watch->voice.dedicated && watch->voice.context_result != MM_MTK_SOC_QUERY_OK))
        voice_schedule (watch, 30000);
    else
        voice_schedule (watch, watch->voice.dedicated ? 2000 : 5000);
}

static gboolean
voice_check (gpointer data)
{
    ImsVoiceMonitor *watch = data;

    watch->timer = 0;
    if (!mm_mtk_gen93_ims_active (watch->modem)) {
        watch->voice.active = FALSE;
        return G_SOURCE_REMOVE;
    }
    watch->busy = TRUE;
    watch->pending = FALSE;
    watch->qos = FALSE;
    mm_base_modem_at_command (watch->modem, "+CGSCONTRDP", 3, FALSE,
                              (GAsyncReadyCallback) voice_ready, watch);
    return G_SOURCE_REMOVE;
}

static void
voice_stop (ImsVoiceMonitor *watch)
{
    watch->stopped = TRUE;
    if (watch->timer)
        g_source_remove (watch->timer);
    mm_port_serial_at_add_unsolicited_msg_handler (watch->port, watch->event, NULL, NULL, NULL);
    mm_port_serial_at_enable_unsolicited_msg_handler (watch->port, watch->event, FALSE);
    g_regex_unref (watch->event);
    g_object_unref (watch->port);
    g_variant_unref (watch->snapshot);
    /* A pending command owns the last reference until its callback runs. */
    if (!watch->busy)
        g_free (watch);
}

static void
voice_start (ImsOperation *op, const gchar *path, const gchar *local)
{
    ImsVoiceMonitor *watch = g_new0 (ImsVoiceMonitor, 1);

    watch->modem = op->modem;
    watch->port = g_object_ref (op->primary);
    watch->event = mm_mtk_soc_voice_event_regex ();
    watch->snapshot = g_variant_ref_sink (g_variant_new ("(oss^as)", path, IMS_DEVICE, local, op->proxies));
    watch->voice.primary = op->cid;
    watch->voice.primary_ebi = op->ebi;
    g_object_set_data_full (G_OBJECT (op->modem), IMS_WATCH, watch, (GDestroyNotify) voice_stop);
    mm_port_serial_at_add_unsolicited_msg_handler (watch->port, watch->event, voice_event, watch, NULL);
    voice_schedule (watch, 1000);
}

static void
ims_release (MMBaseModem *modem)
{
    g_object_set_data (G_OBJECT (modem), IMS_WATCH, NULL);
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
    if (op->activation) {
        mm_port_serial_at_add_unsolicited_msg_handler (op->primary, op->activation, NULL, NULL, NULL);
        mm_port_serial_at_enable_unsolicited_msg_handler (op->primary, op->activation, FALSE);
    }
    mm_port_serial_at_enable_unsolicited_msg_handler (op->primary, op->mapping, FALSE);
    mm_port_serial_at_enable_unsolicited_msg_handler (op->primary, op->event, FALSE);
}

static gboolean
ims_publish (GTask *task, const gchar *str)
{
    ImsOperation *op = g_task_get_task_data (task);
    GObject *bearer = g_task_get_source_object (task);
    g_autofree gchar *local = ims_local (op->cid, str, op->explicit_at);
    const gchar *path = mm_base_bearer_get_path (MM_BASE_BEARER (bearer));
    g_autoptr(MMPortNet) port = NULL;
    g_autoptr(MMBearerIpConfig) config = NULL;
    MMBearerConnectResult *result;

    if (op->explicit_at && (!op->requested || op->aid != op->cid))
        return FALSE;
    if (!local || g_strcmp0 (local, op->mapped_address) || !ims_link_matches (op->transaction))
        return FALSE;
    mm_mtk_gen93_record_context (task, MM_MTK_GEN93_ROLE_IMS, IMS_DEVICE,
                              mm_bearer_properties_get_apn (mm_base_bearer_peek_config (MM_BASE_BEARER (bearer))),
                              op->cid, op->ebi, op->transaction, op->mapped_address,
                              local, op->explicit_at, ims_local);
    if (mm_mtk_gen93_has_peer (task) &&
        !mm_mtk_gen93_match_contexts (op->modem, task, op->inventory, TRUE))
        return FALSE;
    if (!path || !g_variant_is_object_path (path))
        return FALSE;

    port = mm_port_net_new (IMS_DEVICE);
    config = mm_bearer_ip_config_new ();
    mm_bearer_ip_config_set_method (config, op->explicit_at ?
                                    MM_BEARER_IP_METHOD_DHCP : MM_BEARER_IP_METHOD_STATIC);
    mm_bearer_ip_config_set_address (config, local);
    mm_bearer_ip_config_set_prefix (config, op->explicit_at ? 64 : 128);
    result = mm_bearer_connect_result_new (MM_PORT (port), NULL, config);
    mm_bearer_connect_result_set_profile_id (result, op->cid);
    ims_unwatch (op);
    mm_mtk_gen93_commit_context (task);
    g_object_set_data_full (bearer, IMS_SESSION, g_object_ref (op->modem), (GDestroyNotify) ims_release);
    voice_start (op, path, local);
    g_signal_handlers_disconnect_by_func (bearer, ims_status_changed, NULL);
    g_signal_connect (bearer, "notify::" MM_BASE_BEARER_STATUS, G_CALLBACK (ims_status_changed), NULL);
    g_task_return_pointer (task, result, (GDestroyNotify) mm_bearer_connect_result_unref);
    g_object_unref (task);
    return TRUE;
}

static void ims_dispatch (GTask *task);

/* imsd checks the bearer path before requesting Gen93 activation.
 * Keep all raw hardware access outside ModemManager. */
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
                                           "Timed out waiting for imsd activation");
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

/* +CLCC misses both an offered call before ATA and calls carried by
 * a host IMS provider. Keep the existing modem-side check as well. */
static gboolean
has_calls (MMBaseModem *modem)
{
    g_autoptr(MMCallList) list = NULL;

    g_object_get (modem, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
    return list && mm_call_list_has_ongoing_calls (list, FALSE);
}

static gboolean
ims_control_allowed (ImsOperation *op)
{
    return !op->rejected && !op->notified && op->transaction == G_MAXUINT &&
           !op->requested && ims_network_allowed (op->modem, op->allow_roaming) && !has_calls (op->modem);
}

static gboolean
ims_poll (gpointer data)
{
    ims_dispatch (G_TASK (data));
    return G_SOURCE_REMOVE;
}

static gboolean
ims_at_selected (GTask *task)
{
    g_autofree gchar *target = NULL;
    const gchar *path;
    gsize length;

    /* imsd creates this file in its private runtime directory for the
     * duration of a single Bearer.Connect. */
    path = mm_base_bearer_get_path (MM_BASE_BEARER (g_task_get_source_object (task)));
    return path && *path && g_file_get_contents (IMS_AT_BEARER, &target, &length, NULL) &&
           length == strlen (path) && !memcmp (target, path, length);
}

static void
ims_activated (MMPortSerialAt *port, GMatchInfo *info, gpointer data)
{
    ImsOperation *op = data;
    guint id;

    if (op->step != AT_ACTIVATE ||
        !mm_get_uint_from_match_info (info, 1, &id) || !id || id > MM_MT6293_MAX_CID ||
        (op->aid && op->aid != id)) {
        op->rejected = TRUE;
        return;
    }
    op->aid = id;
}

static gboolean
ims_idle_contexts (const gchar *str)
{
    /* The MT6293 frames every +CGACT record separately, leaving two
     * CRLF pairs between records. Match every state, including CID 0. */
    return str && (!*str || g_regex_match_simple (
        "\\A\\+CGACT: *[0-9]+, *0(?:(?:\\r?\\n){1,2}\\+CGACT: *[0-9]+, *0)*\\z", str, 0, 0));
}

static gboolean
query_with_peer (GTask *task, ImsStep step)
{
    return mm_mtk_gen93_has_peer (task) &&
           (step == CHECK_IDLE || step == CHECK_ACTIVE || step == REQUEST_ACTIVE ||
            step == REQUEST_CONTEXT || step == READ_CONTEXT);
}

static void
ims_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    ImsOperation *op = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    const gchar *str = query_with_peer (task, op->step) ?
        mm_mtk_gen93_query_finish (modem, task, res, &op->inventory, &error) :
        mm_base_modem_at_command_finish (modem, res, &error);

    if (error && !op->failure)
        op->failure = g_steal_pointer (&error);
    if (op->step == UNLOCK_APN) {
        op->locked = FALSE;
        op->step = REPORT;
    } else if (op->step >= UNSUBSCRIBE) {
        /* Continue restoring reporting even if one command fails. */
        op->step++;
    } else if (!op->failure) {
        switch (op->step) {
        case CONFIGURE_NETWORK:
            op->step = CHECK_REPORTING;
            break;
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
            if (!str || *str || has_calls (op->modem))
                op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                                   "Cannot start IMS during a call");
            if (op->step == CHECK_CALLS)
                op->step = op->explicit_at ? CHECK_ACTIVE : REPORT;
            else
                op->step = REQUEST_ACTIVE;
            break;
        case CHECK_ACTIVE:
        case REQUEST_ACTIVE:
            if (mm_mtk_gen93_has_peer (task) ? (!str || *str) : !ims_idle_contexts (str))
                op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                                   "Active or unknown packet context");
            op->step = op->step == CHECK_ACTIVE ? LOCK_APN : REQUEST_CONTEXT;
            break;
        case LOCK_APN:
        case SET_AUTH:
        case SET_PROFILE:
            op->step++;
            break;
        case REQUEST_CONTEXT:
            if (!str || *str || !ims_control_allowed (op) ||
                g_cancellable_is_cancelled (g_task_get_cancellable (task)) ||
                (op->explicit_at ? !ims_at_selected (task) : !ims_control_send (task)))
                op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                                   "Cannot request a dedicated IMS context");
            else if (op->explicit_at)
                op->step = AT_ACTIVATE;
            else {
                op->requested = TRUE;
                g_timeout_add (100, ims_control_poll, task);
                return;
            }
            break;
        case AT_ACTIVATE:
            if (str && *str) {
                g_autoptr(GMatchInfo) info = NULL;

                if (g_regex_match (op->activation, str, 0, &info))
                    ims_activated (op->primary, info, op);
                g_clear_pointer (&info, g_match_info_free);
                if (g_regex_match (op->mapping, str, 0, &info))
                    ims_mapping (op->primary, info, op);
            }
            if (!op->aid)
                op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                                   "No IMS activation identifier");
            op->step = READ_CONTEXT;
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
            /* On Gen93 the feature switch can leave unsolicited lines
             * (including +EIMS) in the first poll. Discard that sample
             * only. The next poll and the final pre-activation query
             * must both be clean. Never discard a context record. */
            if (op->explicit_at && !op->requested && !op->polls &&
                str && *str && !strstr (str, "+CGCONTRDP") &&
                !strstr (str, "+EIMSPDN") && !strstr (str, "+EIF:") &&
                !strstr (str, "+CGEV:") && ims_control_allowed (op)) {
                op->polls++;
                break;
            }
            if (!str || !*str) {
                /* Wait ten seconds for automatic setup before an explicit
                 * AT activation. Never fall through to a second transport. */
                if (str && ims_control_allowed (op) &&
                    (op->explicit_at ? op->polls == 1 :
                     (!op->polls && g_file_test (IMS_CONTROL, G_FILE_TEST_EXISTS)))) {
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
ims_released (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    ImsOperation *op = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;

    if (!g_task_propagate_boolean (G_TASK (res), &error)) {
        if (!op->failure)
            op->failure = g_steal_pointer (&error);
        /* Preserve the handoff and watch for a still-live session.
         * During rollback unwind only the reporting subscriptions. */
        op->step = op->disconnect ? DONE : UNSUBSCRIBE;
    } else {
        g_object_set_data (G_OBJECT (modem), IMS_WATCH, NULL);
        op->step = UNSUBSCRIBE;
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
        [CHECK_ACTIVE]    = "+CGACT?",
        [LOCK_APN]        = "+EAPNLOCK=1",
        [SET_AUTH]        = "+EAPNSET=\"ims\",1,\"\",\"\"",
        /* Gen93 RIL substitutes this default cellular bearer mask
         * when the APN specifies no access technology restriction. */
        [SET_PROFILE]     = "+EAPNSET=\"ims\",2,\"type=ims;protocol=IPV4V6;roaming_protocol=IPV4V6;"
                            "authtype=0;carrier_enabled=1;max_conns=0;max_conns_time=0;"
                            "wait_time=0;bearer_bitmask=2147352575;inactive_timer=0\"",
        [UNLOCK_APN]      = "+EAPNLOCK=0",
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
        [AT_ACTIVATE]     = "+EAPNACT=1,\"ims\",\"ims\",0",
        [UNSUBSCRIBE]     = "+EIMSPDN= \"onoff\", 0",
        [RESTORE]         = "+CIREG=0"
    };
    ImsOperation *op = g_task_get_task_data (task);
    GObject *bearer = g_task_get_source_object (task);
    g_autofree gchar *command = NULL;
    guint timeout = 5;

    if (op->step < FIND_OWNED) {
        if (!op->failure && (op->rejected || !mm_mtk_gen93_peer_current (op->modem, task) ||
                             !ims_network_allowed (op->modem, op->allow_roaming) ||
                             g_cancellable_is_cancelled (g_task_get_cancellable (task))))
            op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_ABORTED,
                                               "IMS setup interrupted");
        if (op->failure)
            op->step = op->locked ? UNLOCK_APN : op->undo;
    }
    /* Record ownership before each write. The modem may apply the
     * request even if the final OK never reaches the host. */
    switch (op->step) {
    case CONFIGURE_NETWORK: {
        MMPortSerialAt *net = mm_mtk_soc_slots_network (op->modem);

        if (!net) {
            op->failure = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                               "Missing MT6293 network agent");
            op->step = DONE;
            ims_dispatch (task);
            return;
        }
        mm_base_modem_at_command_full (op->modem, MM_IFACE_PORT_AT (net), "+EIFCONFIG=3",
                                       5, FALSE, FALSE, NULL, (GAsyncReadyCallback) ims_ready, task);
        return;
    }
    case LOCK_APN:
        op->locked = TRUE;
        break;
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
        op->undo = FIND_OWNED;
        if (op->explicit_at)
            command = g_strdup ("+EIMSCFG=1,0,0,0,1,1");
        break;
    case AT_ACTIVATE:
        op->requested = TRUE;
        op->undo = FIND_OWNED;
        op->activation = g_regex_new ("(?:^|\\r\\n)\\+CGEV: *ME PDN ACT ([0-9]+)(?:, *[0-9]+)?(?:\\r\\n|$)",
                                      G_REGEX_RAW, 0, NULL);
        mm_port_serial_at_add_unsolicited_msg_handler (op->primary, op->activation,
                                                       ims_activated, op, NULL);
        timeout = 45;
        break;
    case FIND_OWNED:
        mm_mtk_gen93_release_context (op->modem, task, MM_MTK_GEN93_ROLE_IMS, IMS_DEVICE,
                                   op->cid, !op->disconnect, (GAsyncReadyCallback) ims_released);
        return;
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
    if (query_with_peer (task, op->step)) {
        gboolean first_poll = op->step == READ_CONTEXT && op->explicit_at &&
                              !op->polls && !op->requested && ims_control_allowed (op);

        mm_mtk_gen93_query_contexts (op->modem, task, first_poll, (GAsyncReadyCallback) ims_ready);
        return;
    }
    mm_base_modem_at_command (op->modem, command ? command : commands[op->step], timeout, FALSE,
                              (GAsyncReadyCallback) ims_ready, task);
}

void
mm_mtk_gen93_ims_connect (MMBaseModem *modem, MMPortSerialAt *primary, MMBearerProperties *props, GTask *task)
{
    ImsOperation *op;

    if (!mm_mtk_gen93_ims_profile_allowed (props) ||
        ((mm_mtk_soc_radio_enabled () || mm_mtk_gen93_has_peer (task)) && !ims_at_selected (task)) ||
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
    op->explicit_at = ims_at_selected (task);
    /* A live data peer already enabled interface notifications. */
    op->step = mm_mtk_soc_radio_enabled () && !mm_mtk_gen93_has_peer (task) ?
               CONFIGURE_NETWORK : CHECK_REPORTING;
    op->undo = DONE;
    g_task_set_check_cancellable (task, FALSE);
    g_task_set_task_data (task, op, (GDestroyNotify) ims_operation_free);
    ims_dispatch (task);
}

gboolean
mm_mtk_gen93_ims_owns (MMBaseModem *modem, GObject *bearer, gboolean rollback)
{
    return g_object_get_data (G_OBJECT (modem), IMS_OWNER) == bearer &&
           g_object_get_data (bearer, IMS_SESSION) == (rollback ? NULL : modem) &&
           mm_mtk_gen93_ims_profile_allowed (mm_base_bearer_peek_config (MM_BASE_BEARER (bearer)));
}

void
mm_mtk_gen93_ims_disconnect (MMBaseModem *modem, GTask *task, MMPort *port, guint cid)
{
    ImsOperation *op;
    GObject *bearer = g_task_get_source_object (task);

    if (!mm_mtk_gen93_ims_owns (modem, bearer, FALSE) ||
        !port || g_strcmp0 (mm_port_get_device (port), IMS_DEVICE)) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "No MT6293 IMS session to release");
        g_object_unref (task);
        return;
    }
    op = g_new0 (ImsOperation, 1);
    op->modem = g_object_ref (modem);
    op->disconnect = TRUE;
    op->cid = cid;
    op->step = FIND_OWNED;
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
