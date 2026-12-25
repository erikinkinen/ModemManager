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

#ifndef MM_MTK_SOC_CMUX_H
#define MM_MTK_SOC_CMUX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* TS 27.010 basic mode with N1 = 512. Control octets include P/F. */
#define CMUX_MRU        512u
#define CMUX_FRAME_MAX  (CMUX_MRU + 7u)
#define CMUX_DLCI_MAX   61u
#define CMUX_FLAG       0xf9u
#define CMUX_PF         0x10u
#define CMUX_SABM       0x3fu
#define CMUX_UA         0x73u
#define CMUX_DISC       0x53u
#define CMUX_DM         0x1fu
#define CMUX_UIH        0xefu

struct cmux_frame {
    uint8_t dlci;
    bool cr;                /* Raw address C/R bit, independent of direction */
    uint8_t control;
    size_t length;
    uint8_t data[CMUX_MRU]; /* Binary, no terminator */
};

struct cmux_decoder {
    struct cmux_frame frame;
    size_t used;
    uint8_t state;
    uint8_t fcs;
};

/* Return byte count, or negative errno without writing any output. */
int cmux_encode (uint8_t *out, size_t cap, unsigned int dlci, bool cr,
                 uint8_t control, const void *data, size_t length);

/* Zero-initialize or reset before feeding bytes. 1 = complete frame, valid
 * until the next call. 0 = idle/partial, negative errno = reject this frame.
 * Enforce input and time limits outside this codec. */
void cmux_reset (struct cmux_decoder *rx);
bool cmux_incomplete (const struct cmux_decoder *rx);
int cmux_feed (struct cmux_decoder *rx, uint8_t byte);

#endif
