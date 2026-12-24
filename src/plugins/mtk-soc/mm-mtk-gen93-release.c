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

#include "mm-mtk-gen93.h"
#include "mm-mtk-gen93-release.h"
#include "mm-mtk-gen93-ims.h"
#include "mm-base-modem-at.h"
#include "mm-bearer-list.h"
#include "mm-iface-modem.h"
#include "mm-modem-helpers.h"

#define CONTEXT "mt6293-primary-context"

/* A pending activation owns its evidence until publication. Never recover
 * it by CID, APN or from a previously connected instance of the bearer. */
typedef struct {
    MMMtkGen93ContextOwner owner;
    gchar               *device;
    gboolean             explicit_at;
    MMMtkGen93ReadLocal    read_local;
} Context;

static void
context_free (Context *ctx)
{
    g_free ((gchar *) ctx->owner.path);
    g_free ((gchar *) ctx->owner.apn);
    g_free ((gchar *) ctx->owner.mapped_address);
    g_free ((gchar *) ctx->owner.local_address);
    g_free (ctx->device);
    g_free (ctx);
}

void
mm_mtk_gen93_record_context (GTask               *task,
                          MMMtkGen93ContextRole  role,
                          const gchar         *device,
                          const gchar         *apn,
                          guint                cid,
                          guint                ebi,
                          guint                transaction,
                          const gchar         *mapped,
                          const gchar         *local,
                          gboolean             explicit_at,
                          MMMtkGen93ReadLocal    read_local)
{
    Context *ctx = g_new0 (Context, 1);

    ctx->owner.path = g_strdup (mm_base_bearer_get_path (g_task_get_source_object (task)));
    ctx->owner.role = role;
    ctx->owner.apn = g_strdup (apn);
    ctx->owner.cid = cid;
    ctx->owner.ebi = ebi;
    ctx->owner.transaction = transaction;
    ctx->owner.mapped_address = g_strdup (mapped);
    ctx->owner.local_address = g_strdup (local);
    ctx->device = g_strdup (device);
    ctx->explicit_at = explicit_at;
    ctx->read_local = read_local;
    g_object_set_data_full (G_OBJECT (task), CONTEXT, ctx, (GDestroyNotify) context_free);
}

static void
context_status_changed (MMBaseBearer *bearer, GParamSpec *pspec, gpointer unused)
{
    if (mm_base_bearer_get_status (bearer) == MM_BEARER_STATUS_DISCONNECTED)
        g_object_set_data (G_OBJECT (bearer), CONTEXT, NULL);
}

void
mm_mtk_gen93_commit_context (GTask *task)
{
    GObject *bearer = g_task_get_source_object (task);

    g_signal_handlers_disconnect_by_func (bearer, context_status_changed, NULL);
    g_signal_connect (bearer, "notify::" MM_BASE_BEARER_STATUS, G_CALLBACK (context_status_changed), NULL);
    g_object_set_data_full (bearer, CONTEXT,
                            g_object_steal_data (G_OBJECT (task), CONTEXT),
                            (GDestroyNotify) context_free);
}

typedef enum {
    READ_LOCAL,
    READ_CONTEXTS,
    READ_STATES,
    RELEASE_PRIMARY,
    CHECK_CONTEXTS,
    CHECK_STATES,
    CLOSE_INTERFACE
} ReleaseStep;

typedef struct {
    MMBaseBearer   *bearer;
    GObject        *holder;
    Context        *ctx;
    ReleaseStep     step;
    gchar          *rows;
    MMPortSerialAt *primary;
    GRegex         *event;
    gboolean        stale;
    gboolean        dispatched;
    gboolean        peer;
    gboolean        rollback;
} Release;

/* Stop observing before delivering the result. The outer finish method
 * may release its lease and start another operation immediately. */
static void
stop_observing (Release *r)
{
    if (!r->event)
        return;
    mm_port_serial_at_add_unsolicited_msg_handler (r->primary, r->event, NULL, NULL, NULL);
    mm_port_serial_at_enable_unsolicited_msg_handler (r->primary, r->event, FALSE);
    g_clear_pointer (&r->event, g_regex_unref);
    g_clear_object (&r->primary);
}

static void
release_free (Release *r)
{
    stop_observing (r);
    g_free (r->rows);
    g_free (r);
}

/* A guard may run again after EAGAIN. Latch events even after a
 * successful guard, until the port actually completes the command. */
static void
release_event (MMPortSerialAt *port, GMatchInfo *info, gpointer data)
{
    Release *r = data;

    r->stale = TRUE;
}

static void
check_other (MMBaseBearer *bearer, gpointer data)
{
    Release *r = data;

    if (r->bearer != bearer && mm_base_bearer_get_status (bearer) != MM_BEARER_STATUS_DISCONNECTED)
        r->peer = TRUE;
}

/* Recheck at serial dispatch too. A remap or a local ownership change
 * while a command waits in the port queue invalidates this operation. */
static gboolean
still_owned (gpointer data)
{
    GTask *task = data;
    Release *r = g_task_get_task_data (task);
    MMBaseModem *modem = g_task_get_source_object (task);
    g_autoptr(MMBaseModem) parent = NULL;
    g_autoptr(MMBearerList) list = NULL;
    g_autoptr(MMBaseBearer) current = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *value = NULL;
    MMMtkGen93ContextOwner *owner;
    MMBearerProperties *props;

    if (r->stale || mm_base_modem_peek_port_primary (modem) != r->primary ||
        g_object_get_data (r->holder, CONTEXT) != r->ctx)
        return FALSE;
    owner = &r->ctx->owner;
    g_object_get (r->bearer, MM_BASE_BEARER_MODEM, &parent, NULL);
    g_object_get (modem, MM_IFACE_MODEM_BEARER_LIST, &list, NULL);
    props = mm_base_bearer_peek_config (r->bearer);
    if (parent != modem || !list || !props || !owner->path ||
        g_strcmp0 (owner->path, mm_base_bearer_get_path (r->bearer)) ||
        g_strcmp0 (owner->apn, mm_bearer_properties_get_apn (props)))
        return FALSE;
    if (owner->role == MM_MTK_GEN93_ROLE_IMS && !mm_mtk_gen93_ims_owns (modem, G_OBJECT (r->bearer), r->rollback))
        return FALSE;
    current = mm_bearer_list_find_by_path (list, owner->path);
    if (current != r->bearer)
        return FALSE;
    mm_bearer_list_foreach (list, check_other, r);
    if (r->peer)
        return FALSE;
    path = g_build_filename ("/sys/class/net", r->ctx->device, "ccmni_id", NULL);
    return g_file_get_contents (path, &value, NULL, NULL) &&
           mm_get_uint_from_str (g_strstrip (value), &owner->ccmni_id) &&
           owner->ccmni_id == owner->transaction % 100;
}

static gboolean
authorize_write (gpointer data)
{
    Release *r = g_task_get_task_data (data);

    r->dispatched = still_owned (data);
    return r->dispatched;
}

static void
unresolved (GTask *task)
{
    stop_observing (g_task_get_task_data (task));
    g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                             "Cannot confirm ownership or release of MT6293 context");
    g_object_unref (task);
}

static void
release_ready (MMBaseModem *modem, GAsyncResult *res, GTask *task)
{
    Release *r = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    const gchar *str = mm_base_modem_at_command_finish (modem, res, &error);
    g_autoptr(MMMtkGen93Inventory) inventory = NULL;
    g_autofree gchar *address = NULL;
    g_autofree gchar *command = NULL;
    MMMtkGen93ContextOwner *owner;
    const gchar *query = NULL;

    /* Only a serial response timeout can stand in for a lost final OK.
     * An explicit rejection or a write that never started is an error. */
    if (error && !(r->step == RELEASE_PRIMARY && r->dispatched &&
                   g_error_matches (error, MM_SERIAL_ERROR, MM_SERIAL_ERROR_RESPONSE_TIMEOUT))) {
        stop_observing (r);
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    if (!str && !error)
        goto fail;
    if (r->step == RELEASE_PRIMARY || r->step == CLOSE_INTERFACE) {
        if (!r->dispatched)
            goto fail;
        /* Expected DEACT and ifdown indications may accompany the write.
         * The next read pair must be fresh and uninterrupted. */
        r->stale = FALSE;
        r->dispatched = FALSE;
    }
    if (!still_owned (task))
        goto fail;
    owner = &r->ctx->owner;
    switch (r->step) {
    case READ_LOCAL:
        address = r->ctx->read_local (owner->cid, str, r->ctx->explicit_at);
        if (!address || g_strcmp0 (address, owner->local_address))
            goto fail;
        query = "+CGCONTRDP";
        break;
    case READ_CONTEXTS:
    case CHECK_CONTEXTS:
        if (strnlen (str, 4097) > 4096)
            goto fail;
        r->rows = g_strdup (str);
        query = "+CGACT?";
        break;
    case READ_STATES:
        inventory = mm_mtk_gen93_inventory_parse (r->rows, str);
        g_clear_pointer (&r->rows, g_free);
        if (!mm_mtk_gen93_inventory_match (inventory, owner, 1, NULL, NULL))
            goto fail;
        command = r->ctx->explicit_at ? g_strdup_printf ("+EAPNACT=0,%u,1", owner->cid) :
                                        g_strdup ("+EIMS=0");
        break;
    case RELEASE_PRIMARY:
        /* Even a timeout can follow a successful release. Do not retry
         * the write, reconcile the complete active set instead. */
        query = "+CGCONTRDP";
        break;
    case CHECK_STATES:
        inventory = mm_mtk_gen93_inventory_parse (r->rows, str);
        if (mm_mtk_gen93_inventory_state (inventory, owner->cid) != MM_MTK_GEN93_CONTEXT_INACTIVE ||
            !mm_mtk_gen93_inventory_match (inventory, NULL, 0, NULL, NULL))
            goto fail;
        if (owner->role == MM_MTK_GEN93_ROLE_IMS) {
            if (!r->ctx->explicit_at)
                goto done;
            command = g_strdup ("+EIMS=0");
        } else {
            if (r->rollback)
                goto done;
            command = g_strdup_printf ("+EIF=%u,\"ifst\",\"down\",0", owner->transaction);
        }
        break;
    case CLOSE_INTERFACE:
        goto done;
    }
    r->step++;
    if (command)
        mm_base_modem_at_command_guarded (modem, command, r->step == RELEASE_PRIMARY ? 30 : 10,
                                          authorize_write, task, (GAsyncReadyCallback) release_ready, task);
    else
        mm_base_modem_at_command (modem, query, 5, FALSE, (GAsyncReadyCallback) release_ready, task);
    return;

fail:
    unresolved (task);
    return;

done:
    stop_observing (r);
    g_object_set_data (r->holder, CONTEXT, NULL);
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

void
mm_mtk_gen93_release_context (MMBaseModem         *modem,
                           GTask               *operation,
                           MMMtkGen93ContextRole  role,
                           const gchar         *device,
                           guint                cid,
                           gboolean             rollback,
                           GAsyncReadyCallback  callback)
{
    GTask *task = g_task_new (modem, NULL, callback, operation);
    Release *r = g_new0 (Release, 1);
    g_autofree gchar *command = NULL;

    /* The outer task holds the bearer and the packet mutation lease
     * until its callback finishes. Never borrow another operation's data. */
    g_task_set_task_data (task, r, (GDestroyNotify) release_free);
    r->bearer = g_task_get_source_object (operation);
    r->holder = rollback ? G_OBJECT (operation) : G_OBJECT (r->bearer);
    r->rollback = rollback;
    r->ctx = g_object_get_data (r->holder, CONTEXT);
    r->primary = mm_base_modem_peek_port_primary (modem);
    if (!r->primary || !r->ctx || r->ctx->owner.role != role || r->ctx->owner.cid != cid ||
        cid > MM_MT6293_MAX_CID || !device || g_strcmp0 (device, r->ctx->device) || !still_owned (task)) {
        unresolved (task);
        return;
    }
    /* Zero width preserves indications for MM's normal handlers. */
    g_object_ref (r->primary);
    r->event = g_regex_new ("(?=\\r\\n\\+(?:CGEV|EIF|EIMSPDN):[^\\r\\n]*\\r\\n)", G_REGEX_RAW, 0, NULL);
    mm_port_serial_at_add_unsolicited_msg_handler (r->primary, r->event, release_event, r, NULL);
    command = g_strdup_printf ("+CGPADDR=%u", cid);
    mm_base_modem_at_command (modem, command, 5, FALSE, (GAsyncReadyCallback) release_ready, task);
}
