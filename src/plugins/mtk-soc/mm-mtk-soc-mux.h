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

#ifndef MM_MTK_SOC_MUX_H
#define MM_MTK_SOC_MUX_H

#include <gio/gio.h>

/* The immutable layout must outlive the session. */
typedef struct {
    const gchar  *mode;
    guint8        commands[2];
    guint8        voice[2];
    guint8        indications[2];
    guint8        packet[2];
    guint8        power;
    guint8        net_at;
    guint8        net_urc;
    const guint8 *channels;
    guint         n_channels;
} MMMtkSocMuxLayout;

typedef struct _MMMtkSocMux MMMtkSocMux;

typedef enum {
    MM_MTK_SOC_MUX_UNKNOWN,
    MM_MTK_SOC_MUX_ABSENT,
    MM_MTK_SOC_MUX_LOCKED,
    MM_MTK_SOC_MUX_READY,
} MMMtkSocMuxCard;

/* Stable descriptor indices relative to the selected logical bank.
 * The other pair exists only when both cards are present. */
typedef enum {
    MM_MTK_SOC_MUX_SELECTED_AT,
    MM_MTK_SOC_MUX_SELECTED_URC,
    MM_MTK_SOC_MUX_POWER_AT,
    MM_MTK_SOC_MUX_OTHER_AT,
    MM_MTK_SOC_MUX_OTHER_URC,
    MM_MTK_SOC_MUX_NET_AT,
    MM_MTK_SOC_MUX_NET_URC,
    MM_MTK_SOC_MUX_SELECTED_VOICE_AT,
    MM_MTK_SOC_MUX_OTHER_VOICE_AT,
    MM_MTK_SOC_MUX_SELECTED_PACKET_AT,
    MM_MTK_SOC_MUX_OTHER_PACKET_AT,
    MM_MTK_SOC_MUX_N_ENDPOINTS,
} MMMtkSocMuxEndpoint;

/* On success each available descriptor can be taken once. Notification
 * streams are read-only. A later error invalidates all ports. Errors borrowed
 * for the callback. Freeing the mux also cancels all future callbacks. */
typedef void (*MMMtkSocMuxEvent) (MMMtkSocMux *self, const GError *error, gpointer user_data);

/* AUTO also accepts two present or two confirmed absent cards. It chooses
 * the control port only, never the owner of the shared packet interface. */
#define MM_MTK_SOC_MUX_AUTO G_MAXUINT

gboolean mm_mtk_soc_mux_layout_valid (const MMMtkSocMuxLayout *layout);

/* Takes the exclusively owned, nonblocking WWAN fd on success. Use in
 * the creating main context. preferred is logical bank 1 or 2, 0 for
 * the sole populated bank, or AUTO. No in-session changes are permitted. */
MMMtkSocMux *mm_mtk_soc_mux_new        (const MMMtkSocMuxLayout *layout,
                                       int fd,
                                       guint preferred,
                                       gboolean notifications,
                                       MMMtkSocMuxEvent event,
                                       gpointer user_data,
                                       GError **error);
void         mm_mtk_soc_mux_request_network (MMMtkSocMux *self);
void         mm_mtk_soc_mux_free       (MMMtkSocMux *self);
guint        mm_mtk_soc_mux_bank       (MMMtkSocMux *self);
MMMtkSocMuxCard mm_mtk_soc_mux_card    (MMMtkSocMux *self, guint bank);
int          mm_mtk_soc_mux_take_fd    (MMMtkSocMux *self, guint endpoint);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (MMMtkSocMux, mm_mtk_soc_mux_free)

#endif
