/* SPDX-License-Identifier: GPL-2.0-or-later */
/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */

#include <config.h>
#include <string.h>

#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>
#include "mm-base-sim.h"
#include "mm-base-modem-at.h"
#include "mm-sim-uicc.h"
#include "mm-modem-helpers.h"
#include "mm-iface-modem.h"
#include "mm-log-object.h"

/* EF.DIR is a linear fixed file under the MF. A registered USIM AID
 * prefix is not necessarily selectable; take the full AID from tag 4F
 * inside the application template (TS 102 221, section 13.1). */
typedef struct {
    guint record;
    guint le;
    gboolean corrected;
    gboolean padded_read;
    GBytes *aid;
} Directory;

static void
directory_free (Directory *dir)
{
    g_clear_pointer (&dir->aid, g_bytes_unref);
    g_free (dir);
}

static gboolean
read_directory_record (Directory *dir, const guint8 *data, gsize size, GError **error)
{
    /* A modem may return all Le bytes even for a shorter fixed record.
     * With Le=0 the short READ RECORD response buffer is 256 bytes.
     * Limit these replies to their single application template. */
    if (dir->padded_read && !dir->le && size == 256) {
        const guint8 *cursor = data;
        const guint8 *value;
        gsize left = size;
        gsize length;
        guint tag;

        if (*data == 0xff || !*data)
            return TRUE;
        if (!mm_utils_next_ber_tlv (&cursor, &left, &tag, &value, &length) || tag != 0x61)
            goto malformed;
        size -= left;
    }
    /* Unused records and the tail of a fixed-length record may be
     * zero-filled. Reject any non-padding bytes after the first pad. */
    while (size && *data != 0xff && *data != 0x00) {
        const guint8 *entry;
        gsize left;
        guint tag;

        if (!mm_utils_next_ber_tlv (&data, &size, &tag, &entry, &left))
            goto malformed;
        if (tag != 0x61)
            continue;
        while (left) {
            const guint8 *value;
            gsize length;

            if (!mm_utils_next_ber_tlv (&entry, &left, &tag, &value, &length))
                goto malformed;
            if (tag == 0x4f && mm_uicc_is_usim_aid (value, length)) {
                g_autoptr(GBytes) aid = g_bytes_new (value, length);

                if (dir->aid && !g_bytes_equal (dir->aid, aid)) {
                    g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                                         "Multiple USIM applications in EF.DIR; specify the full application identifier");
                    return FALSE;
                }
                if (!dir->aid)
                    dir->aid = g_steal_pointer (&aid);
            }
        }
    }
    while (size--) {
        if (*data != 0xff && *data != 0x00)
            goto malformed;
        data++;
    }
    return TRUE;
malformed:
    g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Malformed application record in EF.DIR");
    return FALSE;
}

static void read_directory (MMBaseModem *modem, GTask *task);

static void
directory_ready (MMBaseModem *modem, GAsyncResult *res, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    Directory *dir = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *hex = NULL;
    g_autofree guint8 *data = NULL;
    const gchar *reply;
    guint sw1, sw2;
    gsize size;

    reply = mm_base_modem_at_command_full_finish (modem, res, &error);
    if (!reply || !mm_3gpp_parse_crsm_response (reply, &sw1, &sw2, &hex, &error))
        goto fail;
    if (g_task_return_error_if_cancelled (task))
        return;
    if (sw1 == 0x6c && sw2 && !dir->corrected) {
        dir->le = sw2;
        dir->corrected = TRUE;
        read_directory (modem, task);
        return;
    }
    if (mm_uicc_status_success (sw1, sw2)) {
        if (!hex || !*hex) {
            g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Empty EF.DIR record");
            goto fail;
        }
        data = mm_utils_hexstr2bin (hex, -1, &size, &error);
        if (!data || !read_directory_record (dir, data, size, &error))
            goto fail;
        if (++dir->record <= 254) {
            dir->corrected = FALSE;
            read_directory (modem, task);
            return;
        }
    } else if (!((sw1 == 0x6a && sw2 == 0x83) || (sw1 == 0x94 && sw2 == 0x02))) {
        g_set_error (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Reading EF.DIR record %u returned %02X%02X",
                     dir->record, sw1, sw2);
        goto fail;
    }
    if (!dir->aid) {
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_NOT_FOUND, "No USIM application in EF.DIR");
        goto fail;
    }
    g_task_return_pointer (task, g_steal_pointer (&dir->aid), (GDestroyNotify) g_bytes_unref);
    return;
fail:
    g_task_return_error (task, g_steal_pointer (&error));
}

static void
read_directory (MMBaseModem *modem, GTask *task)
{
    Directory *dir = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *command = NULL;
    MMIfacePortAt *port = mm_base_modem_peek_best_at_port (modem, &error);

    if (!port) {
        g_task_return_error (task, g_steal_pointer (&error));
        return;
    }
    command = g_strdup_printf ("+CRSM=178,12032,%u,4,%u", dir->record, dir->le);
    mm_base_modem_at_command_full (modem, port, command, 10, FALSE, FALSE, g_task_get_cancellable (task),
                                   (GAsyncReadyCallback) directory_ready, g_object_ref (task));
}

void
mm_sim_uicc_at_load_usim_aid (MMBaseSim *sim, GTask *task)
{
    mm_sim_uicc_at_load_usim_aid_full (sim, task, FALSE);
}

void
mm_sim_uicc_at_load_usim_aid_full (MMBaseSim *sim, GTask *task, gboolean padded_read)
{
    g_autoptr(MMBaseModem) modem = NULL;
    Directory *dir = g_new0 (Directory, 1);

    dir->padded_read = padded_read;
    dir->record = 1;
    g_object_get (sim, MM_BASE_SIM_MODEM, &modem, NULL);
    g_task_set_task_data (task, dir, (GDestroyNotify) directory_free);
    read_directory (modem, task);
}

/* TS 27.007 +CSIM uses the number of hexadecimal characters on the wire. */
static GBytes *
parse_csim (const gchar *reply, GError **error)
{
    const gchar *hex;
    gchar *end;
    guint64 length;
    gsize size;
    guint8 *data;

    if (!g_str_has_prefix (reply, "+CSIM:"))
        goto invalid;
    reply += strlen ("+CSIM:");
    while (g_ascii_isspace (*reply))
        reply++;
    if (!g_ascii_isdigit (*reply))
        goto invalid;
    length = g_ascii_strtoull (reply, &end, 10);
    while (g_ascii_isspace (*end))
        end++;
    if (*end++ != ',')
        goto invalid;
    while (g_ascii_isspace (*end))
        end++;
    if (*end++ != '"')
        goto invalid;
    hex = end;
    while (g_ascii_isxdigit (*end))
        end++;
    if (length != (guint64) (end - hex) || length < 4 || length % 2 || *end++ != '"')
        goto invalid;
    while (g_ascii_isspace (*end))
        end++;
    if (*end)
        goto invalid;
    data = mm_utils_hexstr2bin (hex, length, &size, error);
    return data ? g_bytes_new_take (data, size) : NULL;

invalid:
    g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Malformed +CSIM response");
    return NULL;
}

static void
exchange (MMBaseModem *modem, GBytes *bytes, GAsyncReadyCallback callback, GTask *task)
{
    const guint8 *data;
    gsize size;
    g_autofree gchar *hex = NULL;
    g_autofree gchar *command = NULL;
    g_autoptr(GError) error = NULL;
    MMIfacePortAt *port;

    port = mm_base_modem_peek_best_at_port (modem, &error);
    if (!port) {
        g_task_return_error (task, g_steal_pointer (&error));
        return;
    }
    data = g_bytes_get_data (bytes, &size);
    hex = mm_utils_bin2hexstr (data, size);
    command = g_strdup_printf ("+CSIM=%" G_GSIZE_FORMAT ",\"%s\"", 2 * size, hex);
    mm_base_modem_at_command_full (modem, port, command, 30, FALSE, FALSE, g_task_get_cancellable (task),
                                   callback, g_object_ref (task));
}

static GBytes *
exchange_finish (MMBaseModem *modem, GAsyncResult *res, GError **error)
{
    const gchar *reply = mm_base_modem_at_command_finish (modem, res, error);

    return reply ? parse_csim (reply, error) : NULL;
}

static void
exchange_ready (MMBaseModem *modem, GAsyncResult *res, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    MMUiccCommand *cmd = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) response = NULL;
    const guint8 *data;
    gsize size;

    response = exchange_finish (modem, res, &error);
    if (!response) {
        g_task_return_error (task, g_steal_pointer (&error));
        return;
    }
    data = g_bytes_get_data (response, &size);
    if (cmd->operation == MM_UICC_CLOSE && !mm_uicc_status_success (data[size - 2], data[size - 1])) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                 "MANAGE CHANNEL close returned %02X%02X", data[size - 2], data[size - 1]);
        return;
    }
    cmd->response = g_steal_pointer (&response);
    g_task_return_boolean (task, TRUE);
}

static void
manage_open_ready (MMBaseModem *modem, GAsyncResult *res, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    MMUiccCommand *cmd = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) response = NULL;
    g_autoptr(GBytes) basic = NULL;
    g_autoptr(GBytes) select = NULL;
    guint8 apdu[5 + 16] = { 0x00, 0xa4, 0x04 };
    const guint8 *data;
    gsize size;

    response = exchange_finish (modem, res, &error);
    if (!response) {
        g_task_return_error (task, g_steal_pointer (&error));
        return;
    }
    data = g_bytes_get_data (response, &size);
    if (size != 3 || !mm_uicc_status_success (data[size - 2], data[size - 1]) || !data[0] || data[0] > 19) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                 "MANAGE CHANNEL open returned %02X%02X", data[size - 2], data[size - 1]);
        return;
    }
    cmd->channel = data[0];
    if (g_task_return_error_if_cancelled (task))
        return;
    data = g_bytes_get_data (cmd->data, &size);
    apdu[3] = cmd->p2;
    apdu[4] = size;
    memcpy (&apdu[5], data, size);
    basic = g_bytes_new (apdu, 5 + size);
    select = mm_uicc_channel_apdu (basic, cmd->channel);
    exchange (modem, select, (GAsyncReadyCallback) exchange_ready, task);
}

static void
at_command (MMBaseSim *sim, GTask *task)
{
    MMUiccCommand *cmd = g_task_get_task_data (task);
    g_autoptr(MMBaseModem) modem = NULL;
    g_autoptr(GBytes) apdu = NULL;
    static const guint8 open[] = { 0x00, 0x70, 0x00, 0x00, 0x01 };
    guint8 close[] = { 0x00, 0x70, 0x80, cmd->channel, 0x00 };
    GAsyncReadyCallback callback = (GAsyncReadyCallback) exchange_ready;

    if (mm_sim_uicc_resolve_usim (sim, task, at_command))
        return;
    g_object_get (sim, MM_BASE_SIM_MODEM, &modem, NULL);
    switch (cmd->operation) {
    case MM_UICC_OPEN:
        apdu = g_bytes_new_static (open, sizeof (open));
        callback = (GAsyncReadyCallback) manage_open_ready;
        break;
    case MM_UICC_SEND:
        apdu = mm_uicc_channel_apdu (cmd->data, cmd->channel);
        break;
    case MM_UICC_CLOSE:
        apdu = g_bytes_new (close, sizeof (close));
        break;
    default:
        g_assert_not_reached ();
    }
    exchange (modem, apdu, callback, task);
}

/* SIM7672 rejects +CSIM while SIM sleep is enabled. Keep the card awake
 * across all open channels, including SELECT failure cleanup. The setting
 * is modem-wide, so serialize transitions even when the SIM is replaced. */
typedef struct {
    GQueue pending;
    GCancellable *card;
    guint32 channels;
    gboolean busy;
    gboolean restore;
    GError *error;
} SimSleep;

#define SIM_SLEEP_KEY "mm-sim-uicc-simcom-sleep"

static void sleep_next (MMBaseModem *modem, SimSleep *sleep);

static void
sleep_free (SimSleep *sleep)
{
    g_assert (g_queue_is_empty (&sleep->pending));
    g_clear_object (&sleep->card);
    g_clear_error (&sleep->error);
    g_free (sleep);
}

static void
sleep_complete (MMBaseModem *modem, SimSleep *sleep)
{
    g_autoptr(GTask) task = g_queue_pop_head (&sleep->pending);

    if (sleep->error)
        g_task_return_error (task, g_steal_pointer (&sleep->error));
    else
        g_task_return_boolean (task, TRUE);
    sleep->busy = FALSE;
    sleep_next (modem, sleep);
}

static void
sleep_restore_ready (MMBaseModem *modem, GAsyncResult *res, gpointer user_data)
{
    SimSleep *sleep = g_object_get_data (G_OBJECT (modem), SIM_SLEEP_KEY);
    g_autoptr(GError) error = NULL;

    mm_base_modem_at_command_finish (modem, res, &error);
    if (error)
        mm_obj_warn (modem, "couldn't restore SIM sleep: %s", error->message);
    else
        sleep->restore = FALSE;
    if (GPOINTER_TO_INT (user_data))
        sleep_complete (modem, sleep);
    else {
        sleep->busy = FALSE;
        sleep_next (modem, sleep);
    }
}

static void
sleep_restore (MMBaseModem *modem, SimSleep *sleep, gboolean complete)
{
    sleep->busy = TRUE;
    mm_base_modem_at_command (modem, "+CSIMSLEEP=1", 10, FALSE,
                              (GAsyncReadyCallback) sleep_restore_ready, GINT_TO_POINTER (complete));
}

static void
sleep_command_ready (MMBaseSim *sim, GAsyncResult *res, gpointer user_data)
{
    g_autoptr(MMBaseModem) modem = user_data;
    SimSleep *sleep = g_object_get_data (G_OBJECT (modem), SIM_SLEEP_KEY);
    GTask *outer = g_queue_peek_head (&sleep->pending);
    MMUiccCommand *cmd = g_task_get_task_data (outer);
    gboolean ok = g_task_propagate_boolean (G_TASK (res), &sleep->error);

    if (!g_cancellable_is_cancelled (g_task_get_cancellable (outer)) && cmd->channel > 0 && cmd->channel <= 19) {
        if (cmd->operation == MM_UICC_OPEN)
            sleep->channels |= 1u << cmd->channel;
        else if (cmd->operation == MM_UICC_CLOSE && ok)
            sleep->channels &= ~(1u << cmd->channel);
    }
    if (!sleep->channels && sleep->restore)
        sleep_restore (modem, sleep, TRUE);
    else
        sleep_complete (modem, sleep);
}

static void
sleep_dispatch (MMBaseModem *modem, SimSleep *sleep)
{
    GTask *outer = g_queue_peek_head (&sleep->pending);
    MMBaseSim *sim = g_task_get_source_object (outer);
    g_autoptr(GTask) task = g_task_new (sim, g_task_get_cancellable (outer),
                                        (GAsyncReadyCallback) sleep_command_ready, g_object_ref (modem));

    g_task_set_task_data (task, g_task_get_task_data (outer), NULL);
    if (!g_task_return_error_if_cancelled (task))
        at_command (sim, task);
}

static void
sleep_wake_ready (MMBaseModem *modem, GAsyncResult *res, SimSleep *sleep)
{
    mm_base_modem_at_command_finish (modem, res, &sleep->error);
    if (sleep->error) {
        /* A timeout may have occurred after the device applied the setting. */
        sleep_restore (modem, sleep, TRUE);
        return;
    }
    sleep_dispatch (modem, sleep);
}

static void
sleep_query_ready (MMBaseModem *modem, GAsyncResult *res, SimSleep *sleep)
{
    const gchar *reply;
    const gchar *value;

    reply = mm_base_modem_at_command_finish (modem, res, &sleep->error);
    if (!reply) {
        sleep_complete (modem, sleep);
        return;
    }
    value = mm_strip_tag (reply, "+CSIMSLEEP:");
    if (g_str_equal (value, "0")) {
        sleep_dispatch (modem, sleep);
        return;
    }
    if (!g_str_equal (value, "1")) {
        g_set_error_literal (&sleep->error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Unrecognized SIM sleep setting");
        sleep_complete (modem, sleep);
        return;
    }
    sleep->restore = TRUE;
    mm_base_modem_at_command (modem, "+CSIMSLEEP=0", 10, FALSE, (GAsyncReadyCallback) sleep_wake_ready, sleep);
}

static void
sleep_next (MMBaseModem *modem, SimSleep *sleep)
{
    GTask *task = g_queue_peek_head (&sleep->pending);
    MMUiccCommand *cmd;

    if (sleep->busy || !task)
        return;
    sleep->busy = TRUE;
    cmd = g_task_get_task_data (task);
    if (cmd->operation == MM_UICC_OPEN && !sleep->channels &&
        !g_cancellable_is_cancelled (g_task_get_cancellable (task))) {
        g_set_object (&sleep->card, g_task_get_cancellable (task));
        mm_base_modem_at_command (modem, "+CSIMSLEEP?", 10, FALSE, (GAsyncReadyCallback) sleep_query_ready, sleep);
    } else
        sleep_dispatch (modem, sleep);
}

void
mm_sim_uicc_at_forget_channels (MMBaseSim *sim, GCancellable *card, guint channel)
{
    g_autoptr(MMBaseModem) modem = NULL;
    SimSleep *sleep;

    g_object_get (sim, MM_BASE_SIM_MODEM, &modem, NULL);
    sleep = modem ? g_object_get_data (G_OBJECT (modem), SIM_SLEEP_KEY) : NULL;
    if (!sleep || sleep->card != card)
        return;
    if (channel)
        sleep->channels &= ~(1u << channel);
    else {
        sleep->channels = 0;
        g_clear_object (&sleep->card);
    }
    if (!sleep->busy && !sleep->channels && sleep->restore)
        sleep_restore (modem, sleep, FALSE);
}

void
mm_sim_uicc_at_command (MMBaseSim *sim, GTask *task)
{
    g_autoptr(MMBaseModem) modem = NULL;
    SimSleep *sleep;

    g_object_get (sim, MM_BASE_SIM_MODEM, &modem, NULL);
    sleep = g_object_get_data (G_OBJECT (modem), SIM_SLEEP_KEY);
    if (!sleep) {
        MmGdbusModem *iface = mm_gdbus_object_peek_modem (MM_GDBUS_OBJECT (modem));
        const gchar *model = iface ? mm_gdbus_modem_get_model (iface) : NULL;
        const gchar *vendor = iface ? mm_gdbus_modem_get_manufacturer (iface) : NULL;

        if (!model || !vendor || !g_str_has_prefix (model, "SIM7672") || g_ascii_strncasecmp (vendor, "SIMCOM", 6)) {
            at_command (sim, task);
            return;
        }
        sleep = g_new0 (SimSleep, 1);
        g_object_set_data_full (G_OBJECT (modem), SIM_SLEEP_KEY, sleep, (GDestroyNotify) sleep_free);
    }
    g_queue_push_tail (&sleep->pending, g_object_ref (task));
    sleep_next (modem, sleep);
}
