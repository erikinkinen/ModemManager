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
#include <glib-unix.h>
#include <unistd.h>
#include <errno.h>
#include "mm-mtk-soc-radio.h"

#include "mm-bind.h"
#include "mm-sim-mtk-soc.h"
#include "mm-mtk-soc-slots.h"
#include "mm-mtk-soc-mux-port.h"

#define SLOTS_KEY "mm-mtk-soc-slot-session"

typedef struct {
    MMMtkSocMux      *mux;
    MMPortSerialAt   *at;
    guint             bank;
    MMMtkSocMuxCard   cards[2];
    GWeakRef          sims[2];
    gboolean          published;
    int               urc_fd;
    guint             source;
    GByteArray       *buffer;
    gboolean          other;
    MMPortSerialAt   *voice;
    MMPortSerialAt   *packet;
    MMPortSerialAt   *net;
    int               net_fd;
    guint             net_source;
    GByteArray       *net_buffer;
} Slots;

static void
release (Slots *s)
{
    /* Detach the source before closing the endpoint. Keep a tombstone
     * on this modem so an old async callback can never see a new bank. */
    g_autoptr(MMPortSerialAt) at = g_steal_pointer (&s->at);

    s->mux = NULL;
    g_clear_handle_id (&s->source, g_source_remove);
    g_clear_handle_id (&s->net_source, g_source_remove);
    if (s->net_fd >= 0)
        close (s->net_fd);
    s->net_fd = -1;
    g_clear_pointer (&s->net_buffer, g_byte_array_unref);
    if (s->net && mm_port_serial_is_open (MM_PORT_SERIAL (s->net)))
        mm_port_serial_close (MM_PORT_SERIAL (s->net));
    g_clear_object (&s->net);
    if (s->packet && mm_port_serial_is_open (MM_PORT_SERIAL (s->packet)))
        mm_port_serial_close (MM_PORT_SERIAL (s->packet));
    g_clear_object (&s->packet);
    if (s->voice && mm_port_serial_is_open (MM_PORT_SERIAL (s->voice)))
        mm_port_serial_close (MM_PORT_SERIAL (s->voice));
    g_clear_object (&s->voice);
    if (s->urc_fd >= 0)
        close (s->urc_fd);
    s->urc_fd = -1;
    g_clear_pointer (&s->buffer, g_byte_array_unref);
    if (at && mm_port_serial_is_open (MM_PORT_SERIAL (at)))
        mm_port_serial_close (MM_PORT_SERIAL (at));
}

static void
slots_free (Slots *s)
{
    release (s);
    g_weak_ref_clear (&s->sims[0]);
    g_weak_ref_clear (&s->sims[1]);
    g_free (s);
}

void
mm_mtk_soc_slots_revoke (MMBaseModem *self)
{
    Slots *s = g_object_get_data (G_OBJECT (self), SLOTS_KEY);

    if (s)
        release (s);
}

static gboolean
fail (GError **error)
{
    /* The core retries generic errors and may attempt single-SIM
     * creation. Unknown or stale is never proof of an empty tray. */
    g_set_error_literal (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_SIM_FAILURE,
                         "Missing or stale MediaTek SoC modem primary SIM selection");
    return FALSE;
}

static gboolean
present (MMMtkSocMuxCard card)
{
    return card == MM_MTK_SOC_MUX_READY || card == MM_MTK_SOC_MUX_LOCKED;
}

static gboolean
empty_tray (MMMtkSocMux *mux, guint bank, gboolean other)
{
    return bank == 1 && !other &&
           mm_mtk_soc_mux_card (mux, 1) == MM_MTK_SOC_MUX_ABSENT &&
           mm_mtk_soc_mux_card (mux, 2) == MM_MTK_SOC_MUX_ABSENT;
}

static void
discard_unclaimed_packet_events (MMPortSerialAt *port)
{
    g_autoptr(GRegex) regex = NULL;

    /* Install first so the per-operation handlers, which are prepended,
     * see each indication before this fallback consumes it. Release only
     * observes events with a lookahead. Without a consumer, an old ifdown
     * or IMS rejection can be replayed when the next activation starts.
     * Keep incomplete lines until the rest of the CMUX payload arrives. */
    regex = g_regex_new ("(?:^|\\r\\n)\\+(?:EIF|EIMSPDN):[^\\r\\n]*\\r\\n",
                         G_REGEX_RAW, 0, NULL);
    mm_port_serial_at_add_unsolicited_msg_handler (port, regex, NULL, NULL, NULL);
}

/* Each indication stream has its own buffer. Only feed the unsolicited
 * handlers of its corresponding primary port. In particular these bytes
 * cannot complete or split a command on either subscription. */
static gboolean
indications (int fd, GIOCondition condition, gpointer data)
{
    Slots *s = data;
    gboolean network = fd == s->net_fd;
    GByteArray *buffer = network ? s->net_buffer : s->buffer;
    /* Shared agent indications must never look like calls or messages
     * on whichever SIM happened to supply the first command port. */
    MMPortSerialAt *port = network && s->packet ? s->net : s->at;
    guint8 buf[2048];
    ssize_t n;

    n = read (fd, buf, sizeof (buf));
    if (n < 0 && (errno == EAGAIN || errno == EINTR) && !(condition & (G_IO_ERR | G_IO_HUP)))
        return G_SOURCE_CONTINUE;
    if (n <= 0) {
        if (network)
            s->net_source = 0;
        else
            s->source = 0;
        return G_SOURCE_REMOVE;
    }
    g_byte_array_append (buffer, buf, n);
    MM_PORT_SERIAL_GET_CLASS (port)->parse_unsolicited (MM_PORT_SERIAL (port), buffer);
    if (buffer->len > 8192)
        g_byte_array_remove_range (buffer, 0, buffer->len - 4096);
    return G_SOURCE_CONTINUE;
}

MMPort *
mm_mtk_soc_slots_create_primary (MMBaseModem *self, GError **error)
{
    g_autoptr(MMPortSerialAt) at = NULL;
    gboolean other;
    MMMtkSocMux *mux = mm_mtk_soc_radio_mux (self, &other);
    guint bank = mux ? mm_mtk_soc_mux_bank (mux) : 0;
    Slots *s;
    guint i;

    if (other && bank)
        bank = 3 - bank;
    if (!bank || bank > 2 ||
        (!present (mm_mtk_soc_mux_card (mux, bank)) && !empty_tray (mux, bank, other)) ||
        g_object_get_data (G_OBJECT (self), SLOTS_KEY) || mm_base_modem_peek_port_primary (self)) {
        fail (error);
        return NULL;
    }
    at = mm_mtk_soc_mux_open_port (mux, other ? MM_MTK_SOC_MUX_OTHER_AT : MM_MTK_SOC_MUX_SELECTED_AT, error);
    if (!at)
        return NULL;
    s = g_new0 (Slots, 1);
    s->net_fd = -1;
    s->mux = mux;
    s->other = other;
    s->urc_fd = mm_mtk_soc_mux_take_fd (mux, other ? MM_MTK_SOC_MUX_OTHER_URC : MM_MTK_SOC_MUX_SELECTED_URC);
    if (s->urc_fd < 0) {
        mm_port_serial_close (MM_PORT_SERIAL (at));
        g_free (s);
        fail (error);
        return NULL;
    }
    discard_unclaimed_packet_events (at);
    s->buffer = g_byte_array_new ();
    s->source = g_unix_fd_add (s->urc_fd, G_IO_IN | G_IO_HUP | G_IO_ERR, indications, s);
    s->bank = bank;
    s->at = g_object_ref (at);
    for (i = 0; i < G_N_ELEMENTS (s->cards); i++) {
        s->cards[i] = mm_mtk_soc_mux_card (s->mux, i + 1);
        g_weak_ref_init (&s->sims[i], NULL);
    }
    if (present (s->cards[bank - 1])) {
        s->voice = mm_mtk_soc_mux_open_port (mux, other ? MM_MTK_SOC_MUX_OTHER_VOICE_AT :
                                           MM_MTK_SOC_MUX_SELECTED_VOICE_AT, error);
        if (!s->voice) {
            slots_free (s);
            return NULL;
        }
    }
    if (s->cards[0] == MM_MTK_SOC_MUX_READY && s->cards[1] == MM_MTK_SOC_MUX_READY) {
        s->packet = mm_mtk_soc_mux_open_port (mux, other ? MM_MTK_SOC_MUX_OTHER_PACKET_AT :
                                            MM_MTK_SOC_MUX_SELECTED_PACKET_AT, error);
        if (!s->packet) {
            slots_free (s);
            return NULL;
        }
    }
    if (!other && present (s->cards[bank - 1]) && (s->cards[2 - bank] == MM_MTK_SOC_MUX_ABSENT || s->packet)) {
        s->net = mm_mtk_soc_mux_open_port (mux, MM_MTK_SOC_MUX_NET_AT, error);
        s->net_fd = mm_mtk_soc_mux_take_fd (mux, MM_MTK_SOC_MUX_NET_URC);
        if (!s->net || s->net_fd < 0) {
            slots_free (s);
            return NULL;
        }
        if (s->packet)
            discard_unclaimed_packet_events (s->net);
        s->net_buffer = g_byte_array_new ();
        s->net_source = g_unix_fd_add (s->net_fd, G_IO_IN | G_IO_HUP | G_IO_ERR, indications, s);
    }
    g_object_set_data_full (G_OBJECT (self), SLOTS_KEY, s, (GDestroyNotify) slots_free);
    return MM_PORT (g_steal_pointer (&at));
}

static gboolean
current (MMIfaceModem *self, Slots *s)
{
    MMBaseModem *modem = MM_BASE_MODEM (self);
    guint i;

    if (!s || !s->mux || !s->at || g_cancellable_is_cancelled (mm_base_modem_peek_cancellable (modem)) ||
        mm_mtk_soc_mux_bank (s->mux) != (s->other ? 3 - s->bank : s->bank) ||
        mm_base_modem_peek_port_primary (modem) != s->at ||
        !mm_port_serial_is_open (MM_PORT_SERIAL (s->at)) ||
        mm_port_get_connected (MM_PORT (s->at)) ||
        mm_base_modem_peek_best_at_port (modem, NULL) != MM_IFACE_PORT_AT (s->at))
        return FALSE;
    for (i = 0; i < G_N_ELEMENTS (s->cards); i++) {
        if ((!present (s->cards[i]) && s->cards[i] != MM_MTK_SOC_MUX_ABSENT) ||
            mm_mtk_soc_mux_card (s->mux, i + 1) != s->cards[i])
            return FALSE;
    }
    return present (s->cards[s->bank - 1]) || empty_tray (s->mux, s->bank, s->other);
}

/* IMS and initial EPS configuration still require
 * an unambiguous single subscription. */
gboolean
mm_mtk_soc_slots_exclusive (MMBaseModem *modem, gboolean check_sim)
{
    MMMtkSocMux *mux;
    gboolean other;
    guint bank;

    if (!mm_mtk_soc_radio_enabled ())
        return TRUE;
    mux = mm_mtk_soc_radio_mux (modem, &other);
    if (!mux || other)
        return FALSE;
    bank = mm_mtk_soc_mux_bank (mux);
    return bank && mm_mtk_soc_mux_card (mux, bank) == MM_MTK_SOC_MUX_READY &&
           mm_mtk_soc_mux_card (mux, 3 - bank) == MM_MTK_SOC_MUX_ABSENT &&
           (!check_sim || mm_mtk_soc_slots_require_primary (MM_IFACE_MODEM (modem), NULL));
}

MMPortSerialAt *
mm_mtk_soc_slots_voice (MMBaseModem *self)
{
    Slots *s = g_object_get_data (G_OBJECT (self), SLOTS_KEY);

    if (!s || !s->voice || !mm_port_serial_is_open (MM_PORT_SERIAL (s->voice)) ||
        !mm_mtk_soc_slots_require_primary (MM_IFACE_MODEM (self), NULL))
        return NULL;
    return s->voice;
}

MMPortSerialAt *
mm_mtk_soc_slots_network (MMBaseModem *self)
{
    MMBaseModem *main = mm_mtk_soc_radio_peek_main (self);
    Slots *s = main ? g_object_get_data (G_OBJECT (main), SLOTS_KEY) : NULL;

    if (!s || !s->net || !s->net_source || !current (MM_IFACE_MODEM (main), s) ||
        !mm_port_serial_is_open (MM_PORT_SERIAL (s->net)))
        return NULL;
    return s->net;
}

MMPortSerialAt *
mm_mtk_soc_slots_packet (MMBaseModem *self)
{
    Slots *s = g_object_get_data (G_OBJECT (self), SLOTS_KEY);

    if (!s || !s->packet || !mm_port_serial_is_open (MM_PORT_SERIAL (s->packet)) ||
        !mm_mtk_soc_slots_require_primary (MM_IFACE_MODEM (self), NULL))
        return NULL;
    return s->packet;
}

gboolean
mm_mtk_soc_slots_dual (MMBaseModem *self, gboolean check_sim)
{
    MMBaseModem *peer = mm_mtk_soc_radio_peek_peer (self);
    gboolean other;
    MMMtkSocMux *mux = mm_mtk_soc_radio_mux (self, &other);

    if (!mux || !peer || mm_mtk_soc_mux_card (mux, 1) != MM_MTK_SOC_MUX_READY ||
        mm_mtk_soc_mux_card (mux, 2) != MM_MTK_SOC_MUX_READY)
        return FALSE;
    /* The core asks for bearer capacity before publishing the SIMs. */
    return !check_sim || (mm_mtk_soc_slots_packet (self) && mm_mtk_soc_slots_packet (peer) &&
                          mm_mtk_soc_slots_network (self));
}

static gboolean
can_publish (MMIfaceModem *self, Slots *s)
{
    g_autoptr(MMBaseSim) sim = NULL;
    g_autoptr(GPtrArray) slots = NULL;
    g_autoptr(MmGdbusModemSkeleton) skeleton = NULL;
    const gchar *path;

    if (!current (self, s) || s->published)
        return FALSE;
    g_object_get (self, MM_IFACE_MODEM_SIM, &sim, MM_IFACE_MODEM_SIM_SLOTS, &slots,
                  MM_IFACE_MODEM_DBUS_SKELETON, &skeleton, NULL);
    if (!skeleton || sim || slots || mm_gdbus_modem_get_sim_slots (MM_GDBUS_MODEM (skeleton)) ||
        mm_gdbus_modem_get_primary_sim_slot (MM_GDBUS_MODEM (skeleton)))
        return FALSE;
    path = mm_gdbus_modem_get_sim (MM_GDBUS_MODEM (skeleton));
    return !path || g_str_equal (path, "/");
}

static void
load_slots (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer data)
{
    Slots *s = g_object_get_data (G_OBJECT (self), SLOTS_KEY);
    g_autoptr(GTask) task = g_task_new (self, mm_base_modem_peek_cancellable (MM_BASE_MODEM (self)),
                                        callback, data);

    g_task_set_source_tag (task, load_slots);
    g_task_return_boolean (task, can_publish (self, s));
}

static void
slot_free (MMBaseSim *sim)
{
    if (sim)
        g_object_unref (sim);
}

static gboolean
load_slots_finish (MMIfaceModem *self, GAsyncResult *res, GPtrArray **out, guint *primary, GError **error)
{
    Slots *s = g_object_get_data (G_OBJECT (self), SLOTS_KEY);
    g_autoptr(GPtrArray) slots = NULL;
    g_autoptr(GError) inner = NULL;
    guint i;

    *out = NULL;
    *primary = 0;
    if (!g_task_is_valid (res, self) || !g_async_result_is_tagged (res, load_slots) ||
        !g_task_propagate_boolean (G_TASK (res), &inner) || !can_publish (self, s)) {
        if (inner) {
            g_propagate_error (error, g_steal_pointer (&inner));
            return FALSE;
        }
        return fail (error);
    }
    /* Every path belongs to this snapshot alone. The core will run
     * mm_base_sim_initialize on the primary after its lock check. */
    slots = g_ptr_array_new_with_free_func ((GDestroyNotify) slot_free);
    for (i = 0; i < G_N_ELEMENTS (s->cards); i++) {
        MMBaseSim *sim = NULL;

        if (present (s->cards[i])) {
            sim = g_object_new (MM_TYPE_SIM_MTK_SOC,
                                MM_BASE_SIM_MODEM, self, MM_BIND_TO, self,
                                MM_BASE_SIM_SLOT_NUMBER, i + 1,
                                "active", i + 1 == s->bank, NULL);
            mm_base_sim_export (sim);
            g_weak_ref_set (&s->sims[i], sim);
        }
        g_ptr_array_add (slots, sim);
    }
    if (!can_publish (self, s))
        return fail (error);
    s->published = TRUE;
    *primary = s->bank;
    *out = g_steal_pointer (&slots);
    return TRUE;
}

/* Only report SIM_NOT_INSERTED after validating the published empty
 * inventory too. A missing primary alone may indicate a failed probe. */
gboolean
mm_mtk_soc_slots_empty (MMIfaceModem *self)
{
    Slots *s = g_object_get_data (G_OBJECT (self), SLOTS_KEY);
    g_autoptr(MMBaseSim) primary = NULL;
    g_autoptr(GPtrArray) slots = NULL;
    g_autoptr(MmGdbusModemSkeleton) skeleton = NULL;
    const gchar *const *paths;
    const gchar *path;

    if (!current (self, s) || !s->published || !empty_tray (s->mux, s->bank, s->other))
        return FALSE;
    g_object_get (self, MM_IFACE_MODEM_SIM, &primary, MM_IFACE_MODEM_SIM_SLOTS, &slots,
                  MM_IFACE_MODEM_DBUS_SKELETON, &skeleton, NULL);
    if (!skeleton || primary || !slots || slots->len != 2 ||
        g_ptr_array_index (slots, 0) || g_ptr_array_index (slots, 1) ||
        mm_gdbus_modem_get_primary_sim_slot (MM_GDBUS_MODEM (skeleton)) != s->bank)
        return FALSE;
    path = mm_gdbus_modem_get_sim (MM_GDBUS_MODEM (skeleton));
    paths = mm_gdbus_modem_get_sim_slots (MM_GDBUS_MODEM (skeleton));
    return (!path || g_str_equal (path, "/")) && paths &&
           !g_strcmp0 (paths[0], "/") && !g_strcmp0 (paths[1], "/") && !paths[2];
}

gboolean
mm_mtk_soc_slots_require_primary (MMIfaceModem *self, GError **error)
{
    Slots *s = g_object_get_data (G_OBJECT (self), SLOTS_KEY);
    g_autoptr(MMBaseSim) primary = NULL;
    g_autoptr(GPtrArray) slots = NULL;
    g_autoptr(MmGdbusModemSkeleton) skeleton = NULL;
    const gchar *const *paths;
    guint i;

    if (!current (self, s) || !s->published)
        return fail (error);
    g_object_get (self, MM_IFACE_MODEM_SIM, &primary, MM_IFACE_MODEM_SIM_SLOTS, &slots,
                  MM_IFACE_MODEM_DBUS_SKELETON, &skeleton, NULL);
    if (!skeleton || !primary || !slots || slots->len != 2 ||
        primary != g_ptr_array_index (slots, s->bank - 1) ||
        mm_gdbus_modem_get_primary_sim_slot (MM_GDBUS_MODEM (skeleton)) != s->bank ||
        g_strcmp0 (mm_gdbus_modem_get_sim (MM_GDBUS_MODEM (skeleton)), mm_base_sim_get_path (primary)))
        return fail (error);
    paths = mm_gdbus_modem_get_sim_slots (MM_GDBUS_MODEM (skeleton));
    if (!paths || !paths[0] || !paths[1] || paths[2])
        return fail (error);
    for (i = 0; i < 2; i++) {
        g_autoptr(MMBaseSim) sim = g_weak_ref_get (&s->sims[i]);

        if (sim != g_ptr_array_index (slots, i) || !!sim != present (s->cards[i]) ||
            g_strcmp0 (paths[i], sim ? mm_base_sim_get_path (sim) : "/"))
            return fail (error);
        if (sim && (mm_base_sim_get_slot_number (sim) != i + 1 ||
                    mm_gdbus_sim_get_active (MM_GDBUS_SIM (sim)) != (s->bank == i + 1)))
            return fail (error);
    }
    return TRUE;
}

/* SIM slot discovery errors are nonfatal in MM. Keep create_sim installed
 * so the core can initialize an existing primary, but never let it fall
 * through to generic single-SIM creation when the primary is missing. */
static void
missing_sim (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer data)
{
    g_autoptr(GTask) task = g_task_new (self, NULL, callback, data);
    GError *error = NULL;

    fail (&error);
    g_task_return_error (task, error);
}

static MMBaseSim *
missing_sim_finish (MMIfaceModem *self, GAsyncResult *res, GError **error)
{
    return g_task_propagate_pointer (G_TASK (res), error);
}

void
mm_mtk_soc_slots_iface_init (MMIfaceModemInterface *iface)
{
    iface->load_sim_slots = load_slots;
    iface->load_sim_slots_finish = load_slots_finish;
    iface->create_sim = missing_sim;
    iface->create_sim_finish = missing_sim_finish;
    iface->set_primary_sim_slot = NULL;
    iface->set_primary_sim_slot_finish = NULL;
}
