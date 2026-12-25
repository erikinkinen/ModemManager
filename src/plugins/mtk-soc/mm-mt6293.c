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

#include "mm-mt6293.h"

/* Firmware channel assignment on MT6763. Channels 7 and 44 can miss
 * indications unless the whole set is opened in this order. */
static const guint8 channels[] = {
    1, 2, 3, 4, 5, 26, 61, 60, 59, 58, 43,
    6, 7, 8, 9, 10, 27, 57, 56, 55, 54, 42, 45, 44
};

const MMMtkSocMuxLayout mm_mt6293_mux_layout = {
    .mode        = "AT+CMUX=0,0,5,512\r",
    .commands    = { 61, 57 },
    .voice       = { 4, 9 },
    .indications = { 2, 7 },
    .packet      = { 1, 6 },
    .power       = 59,
    .net_at      = 45,
    .net_urc     = 44,
    .channels    = channels,
    .n_channels  = G_N_ELEMENTS (channels),
};
