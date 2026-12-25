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

/* One WWAN AT stream per powered session. No path opens, retries on a
 * different bank, raw fallback, or command logging after mode change. */

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "mm-mtk-soc-mux.h"
#include "cmux.h"

enum Phase {
    MODE, SETTLE, LINK, ATTENTION, PIN, PRESENCE, ONLINE, DEAD
};

typedef struct {
    guint8 data[CMUX_FRAME_MAX];
    gsize length;
} Packet;

typedef struct {
    guint8 dlci; /* zero means disabled, control frames stay in the mux */
    int pair[2];
    gpointer tag;
    Packet tx;
    gint64 blocked;
} Endpoint;

struct _MMMtkSocMux {
    GSource source;
    const MMMtkSocMuxLayout *layout;
    int fd;
    gpointer wire_tag;
    Endpoint ports[MM_MTK_SOC_MUX_N_ENDPOINTS];
    guint cursor;
    MMMtkSocMuxEvent event;
    gpointer user_data;
    gboolean notifications;
    gboolean network;
    guint preferred;
    guint bank;
    guint probe;
    MMMtkSocMuxCard card[2];
    MMMtkSocMuxCard pending;
    gboolean seen;
    gboolean published;
    enum Phase phase;
    guint8 channel;
    gboolean open[CMUX_DLCI_MAX + 1];
    gboolean paused[CMUX_DLCI_MAX + 1];
    struct cmux_decoder rx;
    char line[192];
    guint pos;
    gboolean early_frame;
    gboolean early_line;
    gboolean discard_indication;
    guint budget;
    gint64 deadline;
    gint64 partial;
    Packet tx; /* discovery only */
    Packet control[8];
    guint n_control;
    gint64 drain;
};

static gint64
after (guint ms)
{
    return g_get_monotonic_time () + (gint64) ms * 1000;
}

static int
queue_frame (Packet *packet, guint8 dlci, guint8 ctrl, const void *payload, gsize length)
{
    int n;

    if (packet->length)
        return EPROTO;
    n = cmux_encode (packet->data, sizeof (packet->data), dlci, TRUE, ctrl, payload, length);
    if (n < 0)
        return -n;
    packet->length = n;
    return 0;
}

static int
open_link (MMMtkSocMux *self, guint8 channel)
{
    self->phase = LINK;
    self->channel = channel;
    self->deadline = after (3000);
    self->pos = 0;
    return queue_frame (&self->tx, channel, CMUX_SABM, NULL, 0);
}

static int
query (MMMtkSocMux *self, enum Phase phase, const char *request)
{
    self->phase = phase;
    self->deadline = after (3500);
    self->seen = FALSE;
    self->pending = MM_MTK_SOC_MUX_UNKNOWN;
    return queue_frame (&self->tx, self->channel, CMUX_UIH, request, strlen (request));
}

static int
next_link (MMMtkSocMux *self)
{
    guint i;

    if (self->network) {
        for (i = 0; i < self->layout->n_channels; i++) {
            if (!self->open[self->layout->channels[i]])
                return open_link (self, self->layout->channels[i]);
        }
    }

    /* Both AT DLCIs are already open from discovery. Open power first,
     * then each requested notification channel before publishing any fd. */
    if (!self->open[self->layout->power])
        return open_link (self, self->layout->power);
    for (i = 0; i < G_N_ELEMENTS (self->ports); i++) {
        guint8 dlci = self->ports[i].dlci;

        if (dlci && !self->open[dlci])
            return open_link (self, dlci);
    }
    self->phase = ONLINE;
    self->deadline = G_MAXINT64;
    return 0;
}

static int
select_bank (MMMtkSocMux *self)
{
    const gboolean automatic = self->preferred == MM_MTK_SOC_MUX_AUTO;
    const gboolean first = self->card[0] != MM_MTK_SOC_MUX_ABSENT;
    const gboolean second = self->card[1] != MM_MTK_SOC_MUX_ABSENT;
    gboolean other;
    guint i;

    if (!self->card[0] || !self->card[1])
        return EPROTO;
    if (automatic) {
        /* Prefer the only ready bank to a locked one. Bank 1 breaks ties
         * and provides a control endpoint for a confirmed empty tray. */
        self->bank = second && (!first || (self->card[0] == MM_MTK_SOC_MUX_LOCKED &&
                                            self->card[1] == MM_MTK_SOC_MUX_READY)) ? 2 : 1;
    } else {
        if (!first && !second)
            return ENODEV;
        if (!self->preferred && first && second)
            return EBUSY;
        if ((self->preferred == 1 && !first) || (self->preferred == 2 && !second))
            return ENODEV;
        self->bank = self->preferred ? self->preferred : (first ? 1 : 2);
    }
    other = first && second && (!automatic || self->card[2 - self->bank] == MM_MTK_SOC_MUX_READY);
    self->ports[MM_MTK_SOC_MUX_SELECTED_AT].dlci = self->layout->commands[self->bank - 1];
    self->ports[MM_MTK_SOC_MUX_POWER_AT].dlci = self->layout->power;
    if (self->notifications)
        self->ports[MM_MTK_SOC_MUX_SELECTED_URC].dlci = self->layout->indications[self->bank - 1];
    if (other) {
        self->ports[MM_MTK_SOC_MUX_OTHER_AT].dlci = self->layout->commands[2 - self->bank];
        if (self->notifications)
            self->ports[MM_MTK_SOC_MUX_OTHER_URC].dlci = self->layout->indications[2 - self->bank];
    }

    /* With the full link set, the common CS call handler has a separate
     * command port (relative channel 2) on each populated bank. */
    if (self->network && (first || second)) {
        self->ports[MM_MTK_SOC_MUX_SELECTED_VOICE_AT].dlci = self->layout->voice[self->bank - 1];
        if (other)
            self->ports[MM_MTK_SOC_MUX_OTHER_VOICE_AT].dlci = self->layout->voice[2 - self->bank];
    }

    /* The interface agent has no slot tag. With two ready cards, keep
     * both packet channels for independent checks of its mapping. */
    if (self->network && other && self->card[0] == MM_MTK_SOC_MUX_READY &&
        self->card[1] == MM_MTK_SOC_MUX_READY) {
        self->ports[MM_MTK_SOC_MUX_SELECTED_PACKET_AT].dlci = self->layout->packet[self->bank - 1];
        self->ports[MM_MTK_SOC_MUX_OTHER_PACKET_AT].dlci = self->layout->packet[2 - self->bank];
    }
    if (self->network && (first != second || self->ports[MM_MTK_SOC_MUX_SELECTED_PACKET_AT].dlci)) {
        self->ports[MM_MTK_SOC_MUX_NET_AT].dlci = self->layout->net_at;
        self->ports[MM_MTK_SOC_MUX_NET_URC].dlci = self->layout->net_urc;
    }

    /* Buffer indications arriving while the remaining links open. */
    for (i = 0; i < G_N_ELEMENTS (self->ports); i++) {
        Endpoint *port = &self->ports[i];

        if (!port->dlci)
            continue;
        if (socketpair (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, port->pair))
            return errno;
        port->tag = g_source_add_unix_fd (&self->source, port->pair[0], G_IO_IN);
    }
    return next_link (self);
}

/* A UA and the first indication may share a read. Likewise a notification
 * can follow OK in the same UIH payload. Before writing the next command,
 * accept only unrelated indications, never a result or discovery answer. */
static gboolean
unrelated_indication (const char *line)
{
    const char *p;

    if (g_str_equal (line, "RING"))
        return TRUE;
    if (*line != '+' || !g_ascii_isalpha (line[1]) ||
        g_str_has_prefix (line, "+CPIN") || g_str_has_prefix (line, "+ESIMS"))
        return FALSE;
    for (p = line + 1; g_ascii_isalnum (*p) || *p == '_'; p++)
        ;
    return *p == ':';
}

/* Never resolve an unknown, duplicated or contradictory reply by guessing
 * the other SIM. A locked SIM counts as present. MM owns PIN handling. */
static int
answer_line (MMMtkSocMux *self)
{
    const char *line = self->line;
    gboolean absent = FALSE;

    if (!*line)
        return 0;
    if (self->early_line)
        return unrelated_indication (line) ? 0 : EPROTO;
    if (g_str_equal (line, "ERROR") || g_str_has_prefix (line, "+CME ERROR")) {
        if (self->phase != PIN || self->pending || !g_str_equal (line, "+CME ERROR: 10"))
            return EPROTO;
        self->pending = MM_MTK_SOC_MUX_ABSENT;
        absent = TRUE;
    }
    if (!absent && !g_str_equal (line, "OK")) {
        if (g_str_has_prefix (line, "+CPIN:")) {
            if (self->phase != PIN || self->pending)
                return EPROTO;
            if (g_str_equal (line, "+CPIN: READY"))
                self->pending = MM_MTK_SOC_MUX_READY;
            else if (g_str_equal (line, "+CPIN: SIM PIN") || g_str_equal (line, "+CPIN: SIM PUK"))
                self->pending = MM_MTK_SOC_MUX_LOCKED;
            else
                return EPROTO;
        } else if (g_str_has_prefix (line, "+ESIMS:")) {
            const char *expected = self->card[self->probe] == MM_MTK_SOC_MUX_ABSENT ?
                "+ESIMS: 0" : "+ESIMS: 1";

            if (self->phase != PRESENCE || self->seen || !g_str_equal (line, expected))
                return EPROTO;
            self->seen = TRUE;
        }
        return 0; /* echo or unrelated unsolicited line */
    }
    if (self->phase == ATTENTION)
        return query (self, PIN, "AT+CPIN?\r");
    if (self->phase == PIN && self->pending) {
        self->card[self->probe] = self->pending;
        return query (self, PRESENCE, "AT+ESIMS?\r");
    }
    if (self->phase != PRESENCE || !self->seen)
        return EPROTO;
    if (!self->probe) {
        self->probe = 1;
        return open_link (self, self->layout->commands[1]);
    }
    return select_bank (self);
}

static int
answer (MMMtkSocMux *self, const guint8 *data, gsize length)
{
    gsize i;

    for (i = 0; i < length; i++) {
        guint8 c = data[i];

        if (c == '\r' || c == '\n') {
            int rc;

            if (self->discard_indication) {
                self->discard_indication = FALSE;
                continue;
            }
            self->line[self->pos] = 0;
            self->pos = 0;
            rc = answer_line (self);
            if (rc)
                return rc;
        } else {
            if (self->phase == ONLINE || !g_ascii_isprint (c))
                return EPROTO;
            if (self->discard_indication)
                continue;
            if (self->pos == sizeof (self->line) - 1) {
                /* Some unsolicited reports span several UIH frames. Drop
                 * the entire unrelated line through CR/LF, never parsing
                 * its tail as a reply. The byte and time limits still apply. */
                self->line[self->pos] = 0;
                if (!unrelated_indication (self->line))
                    return EPROTO;
                self->discard_indication = TRUE;
                self->pos = 0;
                continue;
            }
            /* Keep the timing of the first byte even if the line ends
             * after a later write or in another UIH frame. */
            if (!self->pos)
                self->early_line = self->early_frame || self->tx.length;
            self->line[self->pos++] = c;
        }
    }
    return 0;
}

static int
management (MMMtkSocMux *self, const struct cmux_frame *f)
{
    guint8 ack[5];
    guint8 target;
    int rc;

    if ((f->length != 4 && f->length != 5) || f->data[0] != 0xe3 ||
        f->data[1] != 2 * (f->length - 2) + 1 || !(f->data[2] & 1))
        return EPROTO;
    target = f->data[2] >> 2;
    if (!target || target > CMUX_DLCI_MAX ||
        (!self->open[target] && !(self->phase == LINK && target == self->channel)))
        return EPROTO;
    if (self->n_control == G_N_ELEMENTS (self->control))
        return ENOBUFS;
    memcpy (ack, f->data, f->length);
    ack[0] &= ~2u;
    rc = queue_frame (&self->control[self->n_control], 0, CMUX_UIH, ack, f->length);
    if (rc)
        return rc;
    self->n_control++;
    self->paused[target] = !!(ack[3] & 2);
    return 0;
}

static int
frame (MMMtkSocMux *self, const struct cmux_frame *f)
{
    guint i;

    if (f->control == CMUX_UA) {
        if (self->phase != LINK || f->dlci != self->channel || self->tx.length || self->early_frame)
            return EPROTO;
        self->open[f->dlci] = TRUE;
        if (!f->dlci)
            return open_link (self, self->layout->commands[0]);
        if (self->bank)
            return next_link (self);
        /* Never join a previous bank's trailing fragment to this bank. */
        self->pos = 0;
        self->discard_indication = FALSE;
        return query (self, ATTENTION, "AT\r");
    }
    if ((f->control & ~CMUX_PF) != CMUX_UIH)
        return ECONNRESET;
    if (!self->open[f->dlci])
        return EPROTO;
    if (!f->dlci)
        return management (self, f);
    if (!f->length)
        return 0;
    if (!self->bank) {
        if (f->dlci != self->channel)
            return 0;
        if (self->phase == LINK)
            return EPROTO;
        return answer (self, f->data, f->length);
    }
    for (i = 0; i < G_N_ELEMENTS (self->ports); i++) {
        Endpoint *port = &self->ports[i];
        ssize_t n;

        if (port->dlci != f->dlci)
            continue;
        n = send (port->pair[0], f->data, f->length, MSG_NOSIGNAL);
        return n == (ssize_t) f->length ? 0 : ENOBUFS;
    }
    return 0; /* Discard frames with no assigned endpoint. */
}

static int
receive (MMMtkSocMux *self, guint8 c)
{
    int rc;

    if (self->phase != ONLINE) {
        if (!self->budget)
            return EOVERFLOW;
        self->budget--;
    }
    if (self->phase == MODE || self->phase == SETTLE) {
        if (self->tx.length)
            return EPROTO;
        if (self->phase == SETTLE && c == CMUX_FLAG) {
            rc = open_link (self, 0);
            if (rc)
                return rc;
        } else if (c == '\r' || c == '\n') {
            self->pos = 0;
            return 0;
        } else {
            /* The readiness suffix may contain non-text bytes. Only
             * interpret the framing flag and explicit rejection tokens. */
            if (!c || (self->phase == MODE && !g_ascii_isprint (c)) ||
                self->pos == sizeof (self->line) - 1)
                return EPROTO;
            self->line[self->pos++] = c;
            self->line[self->pos] = 0;
            if (strstr (self->line, "ERROR") || self->line[0] == '?')
                return EPROTO;
            /* The firmware can omit the terminating CR/LF. Settle once,
             * without extending the deadline for trailing bytes. */
            if (self->phase == MODE && (g_str_equal (self->line, "+CMUX: READY") ||
                                        g_str_equal (self->line, "+CMUX:READY"))) {
                self->phase = SETTLE;
                self->deadline = after (750);
                self->pos = 0;
            }
            return 0;
        }
    }
    rc = cmux_feed (&self->rx, c);
    if (rc < 0)
        return -rc;
    if (!cmux_incomplete (&self->rx))
        self->partial = G_MAXINT64;
    else if (self->partial == G_MAXINT64) {
        /* A split frame may start before its supposed request is sent. */
        self->early_frame = self->tx.length != 0;
        self->partial = after (3000);
    }
    return rc == 1 ? frame (self, &self->rx.frame) : 0;
}

/* A stopped DLCI must never block traffic on the other bank. */
static Packet *
next_packet (MMMtkSocMux *self)
{
    guint i;

    if (self->n_control)
        return self->control;
    if (self->phase != ONLINE)
        return self->tx.length && !self->paused[self->channel] ? &self->tx : NULL;
    for (i = 0; i < G_N_ELEMENTS (self->ports); i++) {
        guint index = (self->cursor + i) % G_N_ELEMENTS (self->ports);
        Endpoint *port = &self->ports[index];

        if (port->tx.length && !self->paused[port->dlci]) {
            self->cursor = (index + 1) % G_N_ELEMENTS (self->ports);
            return &port->tx;
        }
    }
    return NULL;
}

/* Each WWAN write carries one complete frame. Retry EAGAIN only. A
 * positive short write makes the framing state uncertain. */
static int
flush (MMMtkSocMux *self)
{
    Packet *p;

    while ((p = next_packet (self))) {
        ssize_t n;

        n = write (self->fd, p->data, p->length);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
            if (self->drain == G_MAXINT64)
                self->drain = after (3000);
            return 0;
        }
        if (n != (ssize_t) p->length)
            return n < 0 ? errno : EIO;
        p->length = 0;
        if (self->n_control) {
            self->n_control--;
            memmove (p, p + 1, self->n_control * sizeof (*p));
            self->control[self->n_control].length = 0;
        }
    }
    self->drain = G_MAXINT64;
    return 0;
}

static int
step (MMMtkSocMux *self)
{
    const gint64 now = g_get_monotonic_time ();
    gint64 next;
    GIOCondition wire = g_source_query_unix_fd (&self->source, self->wire_tag);
    guint8 buf[2048];
    guint index;
    ssize_t n;
    int rc;

    if (wire & (G_IO_ERR | G_IO_HUP | G_IO_NVAL))
        return ECONNRESET;
    if (now >= self->partial || now >= self->drain)
        return ETIMEDOUT;
    if (now >= self->deadline && self->phase != SETTLE)
        return ETIMEDOUT;
    if (wire & G_IO_IN) {
        ssize_t i;

        n = read (self->fd, buf, sizeof (buf));
        if (!n)
            return ECONNRESET;
        if (n < 0 && errno != EAGAIN && errno != EINTR)
            return errno;
        for (i = 0; i < n; i++) {
            rc = receive (self, buf[i]);
            if (rc)
                return rc;
        }
    }
    if (self->phase == SETTLE && now >= self->deadline) {
        rc = open_link (self, 0);
        if (rc)
            return rc;
    }
    for (index = 0; self->published && index < G_N_ELEMENTS (self->ports); index++) {
        Endpoint *port = &self->ports[index];
        GIOCondition at;

        if (!port->dlci)
            continue;
        if (now >= port->blocked)
            return ETIMEDOUT;
        at = g_source_query_unix_fd (&self->source, port->tag);
        if (at & (G_IO_HUP | G_IO_ERR | G_IO_NVAL))
            return ECONNRESET;
        if (!(at & G_IO_IN))
            continue;
        if (index == MM_MTK_SOC_MUX_SELECTED_URC || index == MM_MTK_SOC_MUX_OTHER_URC ||
            index == MM_MTK_SOC_MUX_NET_URC)
            return ECONNRESET;
        if (self->paused[port->dlci] || port->tx.length)
            continue;
        n = read (port->pair[0], buf, CMUX_MRU);
        if (!n)
            return ECONNRESET;
        if (n < 0 && errno != EAGAIN && errno != EINTR)
            return errno;
        if (n > 0) {
            rc = queue_frame (&port->tx, port->dlci, CMUX_UIH, buf, n);
            if (rc)
                return rc;
        }
    }
    rc = flush (self);
    if (rc)
        return rc;
    next = MIN (MIN (self->deadline, self->partial), self->drain);
    for (index = 0; self->phase == ONLINE && index < G_N_ELEMENTS (self->ports); index++) {
        Endpoint *port = &self->ports[index];

        if (!port->dlci || index == MM_MTK_SOC_MUX_SELECTED_URC || index == MM_MTK_SOC_MUX_OTHER_URC ||
            index == MM_MTK_SOC_MUX_NET_URC)
            continue;
        if (!self->paused[port->dlci])
            port->blocked = G_MAXINT64;
        else if (port->blocked == G_MAXINT64)
            port->blocked = after (3000);
        next = MIN (next, port->blocked);
        g_source_modify_unix_fd (&self->source, port->tag,
                                 self->paused[port->dlci] || port->tx.length ? 0 : G_IO_IN);
    }
    g_source_modify_unix_fd (&self->source, self->wire_tag,
                             G_IO_IN | (self->drain < G_MAXINT64 ? G_IO_OUT : 0));
    g_source_set_ready_time (&self->source, next == G_MAXINT64 ? -1 : next);
    return 0;
}

static void
close_ports (MMMtkSocMux *self)
{
    guint i, j;

    self->phase = DEAD;
    self->bank = 0;
    for (i = 0; i < G_N_ELEMENTS (self->ports); i++) {
        for (j = 0; j < 2; j++) {
            if (self->ports[i].pair[j] >= 0)
                close (self->ports[i].pair[j]);
            self->ports[i].pair[j] = -1;
        }
    }
    if (self->fd >= 0)
        close (self->fd);
    self->fd = -1;
}

static gboolean
dispatch (GSource *source, GSourceFunc unused, gpointer data)
{
    MMMtkSocMux *self = (MMMtkSocMux *) source;
    int rc = step (self);

    (void) unused;
    (void) data;
    if (rc) {
        g_autoptr(GError) error = g_error_new (G_IO_ERROR, g_io_error_from_errno (rc),
                                                "MediaTek SoC CMUX phase %u: %s", self->phase, g_strerror (rc));

        g_source_destroy (source);
        close_ports (self);
        self->event (self, error, self->user_data);
        return G_SOURCE_REMOVE;
    }
    if (self->phase == ONLINE && !self->published) {
        self->published = TRUE;
        self->event (self, NULL, self->user_data);
    }
    return G_SOURCE_CONTINUE;
}

/* Each endpoint must be reachable and independently owned. Check once
 * before writing the mode command or indexing the channel state arrays. */
gboolean
mm_mtk_soc_mux_layout_valid (const MMMtkSocMuxLayout *layout)
{
    gboolean available[CMUX_DLCI_MAX + 1] = { FALSE };
    guint i;

    if (!layout || !layout->mode || !*layout->mode || strlen (layout->mode) > CMUX_FRAME_MAX ||
        !layout->channels || !layout->n_channels || layout->n_channels > CMUX_DLCI_MAX)
        return FALSE;
    for (i = 0; i < layout->n_channels; i++) {
        guint8 id = layout->channels[i];

        if (!id || id > CMUX_DLCI_MAX || available[id])
            return FALSE;
        available[id] = TRUE;
    }
    {
        const guint8 endpoints[] = {
            layout->commands[0], layout->commands[1], layout->indications[0], layout->indications[1],
            layout->voice[0], layout->voice[1], layout->packet[0], layout->packet[1],
            layout->power, layout->net_at, layout->net_urc
        };

        for (i = 0; i < G_N_ELEMENTS (endpoints); i++) {
            guint8 id = endpoints[i];

            if (id > CMUX_DLCI_MAX || !available[id])
                return FALSE;
            available[id] = FALSE;
        }
    }
    return TRUE;
}

MMMtkSocMux *
mm_mtk_soc_mux_new (const MMMtkSocMuxLayout *layout,
                    int fd, guint preferred, gboolean notifications,
                   MMMtkSocMuxEvent event, gpointer user_data, GError **error)
{
    static GSourceFuncs funcs = { .dispatch = dispatch };
    MMMtkSocMux *self;
    int flags = fcntl (fd, F_GETFL);
    guint i;

    if (!mm_mtk_soc_mux_layout_valid (layout) || flags < 0 || !(flags & O_NONBLOCK) || (flags & O_ACCMODE) != O_RDWR ||
        (preferred > 2 && preferred != MM_MTK_SOC_MUX_AUTO) || !event) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                             "Invalid AT descriptor, bank or event handler");
        return NULL;
    }
    self = (MMMtkSocMux *) g_source_new (&funcs, sizeof (*self));
    self->layout = layout;
    self->fd = fd;
    self->event = event;
    self->user_data = user_data;
    self->preferred = preferred;
    self->notifications = !!notifications;
    self->budget = 65536;
    self->partial = self->drain = G_MAXINT64;
    self->deadline = after (10000);
    for (i = 0; i < G_N_ELEMENTS (self->ports); i++) {
        self->ports[i].pair[0] = self->ports[i].pair[1] = -1;
        self->ports[i].blocked = G_MAXINT64;
    }
    self->tx.length = strlen (layout->mode);
    memcpy (self->tx.data, layout->mode, self->tx.length);
    self->wire_tag = g_source_add_unix_fd (&self->source, fd, G_IO_IN | G_IO_OUT);
    g_source_set_ready_time (&self->source, self->deadline);
    g_source_attach (&self->source, g_main_context_get_thread_default ());
    return self;
}

void
mm_mtk_soc_mux_request_network (MMMtkSocMux *self)
{
    g_return_if_fail (self->phase == MODE);
    self->network = TRUE;
}

void
mm_mtk_soc_mux_free (MMMtkSocMux *self)
{
    if (!self)
        return;
    g_source_destroy (&self->source);
    close_ports (self);
    g_source_unref (&self->source);
}

guint
mm_mtk_soc_mux_bank (MMMtkSocMux *self)
{
    return self->published && self->phase == ONLINE ? self->bank : 0;
}

MMMtkSocMuxCard
mm_mtk_soc_mux_card (MMMtkSocMux *self, guint bank)
{
    if (bank < 1 || bank > 2 || !mm_mtk_soc_mux_bank (self))
        return MM_MTK_SOC_MUX_UNKNOWN;
    return self->card[bank - 1];
}

int
mm_mtk_soc_mux_take_fd (MMMtkSocMux *self, guint endpoint)
{
    int fd;

    if (endpoint >= G_N_ELEMENTS (self->ports) || !mm_mtk_soc_mux_bank (self))
        return -1;
    fd = self->ports[endpoint].pair[1];
    self->ports[endpoint].pair[1] = -1;
    return fd;
}
