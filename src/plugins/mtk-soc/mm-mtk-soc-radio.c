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
#include <fcntl.h>
#include <unistd.h>

#include "mm-mtk-soc-radio.h"
#include "mm-mtk-soc-slots.h"
#include "mm-mtk-soc-mux-port.h"
#include "mm-device.h"

#define RADIO_KEY "mtk-soc-radio"
#define OTHER_KEY "mtk-soc-other"

struct _MMMtkSocRadio {
    guint             refs;
    GTask            *probe;
    MMMtkSocMux      *mux;
    MMPortSerialAt   *control;
    GQueue            queue;
    MMBaseModem      *modems[2]; /* Weak, both modems own the radio. */
};

/* Keep the original MT6293 environment variable for existing deployments. */
gboolean
mm_mtk_soc_radio_enabled (void)
{
    return g_strcmp0 (g_getenv ("MM_MT6293_BANK"), "off") != 0;
}

void
mm_mtk_soc_radio_unref (MMMtkSocRadio *self)
{
    if (--self->refs)
        return;
    g_assert (!self->probe && g_queue_is_empty (&self->queue));
    mm_mtk_soc_mux_free (self->mux);
    if (self->control) {
        if (mm_port_serial_is_open (MM_PORT_SERIAL (self->control)))
            mm_port_serial_close (MM_PORT_SERIAL (self->control));
        g_object_unref (self->control);
    }
    g_free (self);
}

void
mm_mtk_soc_radio_bind (MMBaseModem *modem, MMMtkSocRadio *self, gboolean other)
{
    g_assert (!self->modems[other]);
    self->modems[other] = modem;
    g_object_add_weak_pointer (G_OBJECT (modem), (gpointer *) &self->modems[other]);
    self->refs++;
    g_object_set_data_full (G_OBJECT (modem), RADIO_KEY, self, (GDestroyNotify) mm_mtk_soc_radio_unref);
    g_object_set_data (G_OBJECT (modem), OTHER_KEY, GUINT_TO_POINTER (other));
}

MMBaseModem *
mm_mtk_soc_radio_peek_peer (MMBaseModem *modem)
{
    MMMtkSocRadio *radio = g_object_get_data (G_OBJECT (modem), RADIO_KEY);

    if (!radio)
        return NULL;
    return radio->modems[!g_object_get_data (G_OBJECT (modem), OTHER_KEY)];
}

/* Only the first object grabbed the physical CCMNI port. */
MMBaseModem *
mm_mtk_soc_radio_peek_main (MMBaseModem *modem)
{
    MMMtkSocRadio *radio = g_object_get_data (G_OBJECT (modem), RADIO_KEY);

    return radio ? radio->modems[0] : modem;
}

MMMtkSocMux *
mm_mtk_soc_radio_mux (MMBaseModem *modem, gboolean *other)
{
    MMMtkSocRadio *radio = g_object_get_data (G_OBJECT (modem), RADIO_KEY);

    *other = !!g_object_get_data (G_OBJECT (modem), OTHER_KEY);
    return radio ? radio->mux : NULL;
}

MMMtkSocRadio *
mm_mtk_soc_radio_take (GList *probes)
{
    GList *l;

    for (l = probes; l; l = l->next) {
        MMMtkSocRadio *radio = g_object_steal_data (G_OBJECT (l->data), RADIO_KEY);

        if (radio)
            return radio;
    }
    return NULL;
}

static void
mux_ready (MMMtkSocMux *mux, const GError *error, gpointer user_data)
{
    MMMtkSocRadio *radio = user_data;
    g_autoptr(GTask) task = g_steal_pointer (&radio->probe);
    g_autoptr(GError) inner = NULL;
    MMPortProbe *probe;

    if (!task) {
        /* Closing the pairs also notifies both MM port owners. */
        g_warning ("MediaTek SoC modem lost multiplexed transport");
        return;
    }
    probe = g_task_get_source_object (task);
    if (!error)
        radio->control = mm_mtk_soc_mux_open_port (mux, MM_MTK_SOC_MUX_POWER_AT, &inner);
    if (error || !radio->control || g_task_return_error_if_cancelled (task)) {
        if (error || inner)
            g_task_return_error (task, error ? g_error_copy (error) : g_steal_pointer (&inner));
        mm_mtk_soc_radio_unref (radio);
        return;
    }
    mm_port_probe_set_result_at (probe, TRUE);
    g_object_set_data_full (G_OBJECT (probe), RADIO_KEY, radio, (GDestroyNotify) mm_mtk_soc_radio_unref);
    g_task_return_boolean (task, TRUE);
}

static void
power_checked (MMPortSerialAt *port, GAsyncResult *res, GTask *task)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *reply = mm_port_serial_at_command_finish (port, res, &error);
    const gchar *bank = g_getenv ("MM_MT6293_BANK");
    gboolean automatic = !bank || !g_strcmp0 (bank, "auto");
    MMMtkSocRadio *radio;
    int fd;

    if (g_strcmp0 (reply, "+EFUN: 0") || (!automatic && g_strcmp0 (bank, "1") && g_strcmp0 (bank, "2"))) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "MediaTek SoC modem invalid initial radio state");
        g_object_unref (task);
        return;
    }
    g_object_get (port, MM_PORT_SERIAL_FD, &fd, NULL);
    fd = fcntl (fd, F_DUPFD_CLOEXEC, 3);
    if (fd < 0) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "MediaTek SoC modem command port unavailable");
        g_object_unref (task);
        return;
    }
    /* Stop the AT line reader before the first binary frame. */
    mm_port_serial_close (MM_PORT_SERIAL (port));
    radio = g_new0 (MMMtkSocRadio, 1);
    radio->refs = 1;
    radio->probe = task;
    radio->mux = mm_mtk_soc_mux_new (g_task_get_task_data (task), fd,
                                      automatic ? MM_MTK_SOC_MUX_AUTO : (guint) (bank[0] - '0'),
                                      TRUE, mux_ready, radio, &error);
    if (radio->mux)
        mm_mtk_soc_mux_request_network (radio->mux);
    else {
        close (fd);
        mux_ready (NULL, error, radio);
    }
}

static void
sim_started (MMPortSerialAt *port, GAsyncResult *res, GTask *task)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *reply = mm_port_serial_at_command_finish (port, res, &error);

    if (error) {
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    mm_port_serial_at_command (port, "+EFUN?", 5, FALSE, FALSE, g_task_get_cancellable (task),
                               (GAsyncReadyCallback) power_checked, task);
}

void
mm_mtk_soc_radio_probe_start (GTask *task, MMPortSerialAt *port, const MMMtkSocMuxLayout *layout)
{
    g_task_set_task_data (task, (gpointer) layout, NULL);
    mm_port_serial_at_disable_trace (port);
    mm_port_serial_at_command (port, "+CFUN=1", 20, FALSE, FALSE, g_task_get_cancellable (task),
                               (GAsyncReadyCallback) sim_started, task);
}

/* +EFUN takes a replacement mask for both protocols. Serialize the entire
 * read, optional write and readback, including concurrent enable requests. */
typedef enum {
    POWER_LOAD,
    POWER_UP,
    POWER_DOWN,
} PowerOp;

typedef struct {
    PowerOp op;
    guint bit;
    guint expected;
    gboolean checking;
    guint retries;
} Request;

static void power_next (MMMtkSocRadio *radio);

static void
power_done (GTask *task, MMModemPowerState state, GError *error)
{
    MMBaseModem *modem = g_task_get_source_object (task);
    MMMtkSocRadio *radio = g_object_get_data (G_OBJECT (modem), RADIO_KEY);

    g_assert (g_queue_peek_head (&radio->queue) == task);
    /* Completing a GTask may synchronously enqueue the next request.
     * Keep the completed item at the head until that callback returns. */
    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_int (task, state);
    g_queue_pop_head (&radio->queue);
    power_next (radio);
    g_object_unref (task);
}

static void power_read (MMPortSerialAt *port, GAsyncResult *res, GTask *task);

static void
power_written (MMPortSerialAt *port, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;
    g_autofree gchar *reply = mm_port_serial_at_command_finish (port, res, &error);

    if (error) {
        g_warning ("MediaTek SoC modem radio power request rejected (code %d)", error->code);
        power_done (task, MM_MODEM_POWER_STATE_UNKNOWN, error);
        return;
    }
    mm_port_serial_at_command (port, "+EFUN?", 5, FALSE, FALSE, NULL,
                               (GAsyncReadyCallback) power_read, task);
}

static gboolean
power_retry (GTask *task)
{
    MMBaseModem *modem = g_task_get_source_object (task);
    MMMtkSocRadio *radio = g_object_get_data (G_OBJECT (modem), RADIO_KEY);

    power_next (radio);
    return G_SOURCE_REMOVE;
}

static void
power_read (MMPortSerialAt *port, GAsyncResult *res, GTask *task)
{
    GError *error = NULL;
    g_autofree gchar *reply = mm_port_serial_at_command_finish (port, res, &error);
    Request *request = g_task_get_task_data (task);
    static const char *commands[] = { "+EFUN=0", "+EFUN=1", "+EFUN=2", "+EFUN=3" };
    guint mask;

    if (!reply || !g_str_has_prefix (reply, "+EFUN: ") || strlen (reply) != 8 ||
        reply[7] < '0' || reply[7] > '3') {
        if (!error)
            error = g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Unknown MediaTek SoC modem radio mask");
        power_done (task, MM_MODEM_POWER_STATE_UNKNOWN, error);
        return;
    }
    mask = reply[7] - '0';
    if (request->checking && mask != request->expected) {
        /* The firmware may acknowledge EFUN before it applies the mask. */
        if (request->retries++ < 4) {
            g_timeout_add (500, (GSourceFunc) power_retry, task);
            return;
        }
        power_done (task, MM_MODEM_POWER_STATE_UNKNOWN,
                    g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "MediaTek SoC modem radio mask mismatch"));
        return;
    }
    if (request->op == POWER_LOAD || !!(mask & request->bit) == (request->op == POWER_UP)) {
        power_done (task, (mask & request->bit) ? MM_MODEM_POWER_STATE_ON : MM_MODEM_POWER_STATE_LOW, NULL);
        return;
    }
    if (g_cancellable_is_cancelled (g_task_get_cancellable (task)) ||
        (request->op == POWER_UP && !mm_mtk_soc_slots_require_primary (g_task_get_source_object (task), &error))) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled MediaTek SoC modem power change");
        power_done (task, MM_MODEM_POWER_STATE_UNKNOWN, error);
        return;
    }
    request->checking = TRUE;
    request->expected = mask ^ request->bit;
    mm_port_serial_at_command (port, commands[request->expected], 30, FALSE, FALSE, NULL,
                               (GAsyncReadyCallback) power_written, task);
}

static void
power_next (MMMtkSocRadio *radio)
{
    GTask *task = g_queue_peek_head (&radio->queue);

    if (task)
        mm_port_serial_at_command (radio->control, "+EFUN?", 5, FALSE, FALSE, NULL,
                                   (GAsyncReadyCallback) power_read, task);
}

static void
power_request (MMIfaceModem *self, PowerOp op, GAsyncReadyCallback callback, gpointer data)
{
    GTask *task = g_task_new (self, mm_base_modem_peek_cancellable (MM_BASE_MODEM (self)), callback, data);
    MMMtkSocRadio *radio = g_object_get_data (G_OBJECT (self), RADIO_KEY);
    Request *request;
    guint bank = radio ? mm_mtk_soc_mux_bank (radio->mux) : 0;

    if (!bank || !mm_port_serial_is_open (MM_PORT_SERIAL (radio->control))) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Missing MediaTek SoC modem radio session");
        g_object_unref (task);
        return;
    }
    if (g_object_get_data (G_OBJECT (self), OTHER_KEY))
        bank = 3 - bank;
    request = g_new0 (Request, 1);
    request->op = op;
    request->bit = 1u << (bank - 1);
    g_task_set_task_data (task, request, g_free);
    g_queue_push_tail (&radio->queue, task);
    if (radio->queue.length == 1)
        power_next (radio);
}

static void
load_power (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer data)
{
    power_request (self, POWER_LOAD, callback, data);
}

static void
power_up (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer data)
{
    power_request (self, POWER_UP, callback, data);
}

static void
power_down (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer data)
{
    power_request (self, POWER_DOWN, callback, data);
}

static MMModemPowerState
load_finish (MMIfaceModem *self, GAsyncResult *res, GError **error)
{
    gssize state = g_task_propagate_int (G_TASK (res), error);

    return state < 0 ? MM_MODEM_POWER_STATE_UNKNOWN : (MMModemPowerState) state;
}

static gboolean
power_finish (MMIfaceModem *self, GAsyncResult *res, GError **error)
{
    return load_finish (self, res, error) != MM_MODEM_POWER_STATE_UNKNOWN;
}

void
mm_mtk_soc_radio_iface_init (MMIfaceModemInterface *iface)
{
    iface->load_power_state = load_power;
    iface->load_power_state_finish = load_finish;
    iface->modem_power_up = power_up;
    iface->modem_power_up_finish = power_finish;
    iface->modem_power_down = power_down;
    iface->modem_power_down_finish = power_finish;
}
