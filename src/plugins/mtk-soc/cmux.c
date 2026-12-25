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

#include "cmux.h"

#include <errno.h>
#include <string.h>

enum {
    SEARCH, ADDRESS, CONTROL, LENGTH, LONG_LENGTH, PAYLOAD, FCS, END_FLAG
};

static bool
is_uih (uint8_t control)
{
    return (control & ~CMUX_PF) == CMUX_UIH;
}

static bool
supported (uint8_t control)
{
    return is_uih (control) || control == CMUX_SABM || control == CMUX_UA ||
           control == CMUX_DISC || (control | CMUX_PF) == CMUX_DM;
}

/* Reflected x^8 + x^2 + x + 1. In basic mode with UIH this covers both
 * length octets when present. Data bytes never enter the header check. */
static uint8_t
advance_fcs (uint8_t fcs, uint8_t byte)
{
    unsigned int bit;

    fcs ^= byte;
    for (bit = 0; bit < 8; ++bit)
        fcs = (uint8_t) ((fcs >> 1) ^ ((fcs & 1u) ? 0xe0u : 0));
    return fcs;
}

int
cmux_encode (uint8_t *out, size_t cap, unsigned int dlci, bool cr,
             uint8_t control, const void *data, size_t length)
{
    size_t body = length < 128 ? 4 : 5;
    uint8_t fcs = 0xff;
    size_t i;

    if (length > CMUX_MRU)
        return -EMSGSIZE;
    if (!out || dlci > CMUX_DLCI_MAX || !supported (control) ||
        (length && (!data || !is_uih (control))))
        return -EINVAL;
    if (cap < body + length + 2)
        return -ENOSPC;

    if (length)
        memmove (out + body, data, length);
    out[0] = CMUX_FLAG;
    out[1] = (uint8_t) ((dlci << 2) | (cr ? 3u : 1u));
    out[2] = control;
    out[3] = (uint8_t) (((length & 127u) << 1) | (length < 128));
    if (length >= 128)
        out[4] = (uint8_t) (length >> 7);
    for (i = 1; i < body; ++i)
        fcs = advance_fcs (fcs, out[i]);
    out[body + length] = (uint8_t) ~fcs;
    out[body + length + 1] = CMUX_FLAG;
    return (int) (body + length + 2);
}

void
cmux_reset (struct cmux_decoder *rx)
{
    memset (rx, 0, sizeof (*rx));
}

bool
cmux_incomplete (const struct cmux_decoder *rx)
{
    return rx->state > ADDRESS;
}

static int
reject (struct cmux_decoder *rx, uint8_t byte, int error)
{
    cmux_reset (rx);
    if (byte == CMUX_FLAG)
        rx->state = ADDRESS;
    return -error;
}

int
cmux_feed (struct cmux_decoder *rx, uint8_t byte)
{
    struct cmux_frame *frame;

    if (!rx)
        return -EINVAL;
    frame = &rx->frame;
    switch (rx->state) {
    case SEARCH:
        if (byte == CMUX_FLAG)
            rx->state = ADDRESS;
        return 0;
    case ADDRESS:
        if (byte == CMUX_FLAG) /* Idle flags and shared frame boundaries. */
            return 0;
        if (!(byte & 1u) || byte >> 2 > CMUX_DLCI_MAX)
            return reject (rx, byte, EBADMSG);
        frame->dlci = byte >> 2;
        frame->cr = (byte & 2u) != 0;
        rx->fcs = advance_fcs (0xff, byte);
        rx->state = CONTROL;
        return 0;
    case CONTROL:
        if (!supported (byte))
            return reject (rx, byte, EBADMSG);
        frame->control = byte;
        rx->fcs = advance_fcs (rx->fcs, byte);
        rx->state = LENGTH;
        return 0;
    case LENGTH:
        rx->fcs = advance_fcs (rx->fcs, byte);
        frame->length = byte >> 1;
        if (!(byte & 1u)) {
            rx->state = LONG_LENGTH;
            return 0;
        }
        break;
    case LONG_LENGTH:
        if (!byte) /* Non-minimal two-octet encoding. */
            return reject (rx, byte, EBADMSG);
        rx->fcs = advance_fcs (rx->fcs, byte);
        frame->length |= (size_t) byte << 7;
        if (frame->length > CMUX_MRU)
            return reject (rx, byte, EMSGSIZE);
        break;
    case PAYLOAD:
        /* 0xf9 is unescaped data here, even across a read boundary. */
        frame->data[rx->used++] = byte;
        if (rx->used == frame->length)
            rx->state = FCS;
        return 0;
    case FCS:
        if (advance_fcs (rx->fcs, byte) != 0xcf)
            return reject (rx, byte, EBADMSG);
        rx->state = END_FLAG;
        return 0;
    case END_FLAG:
        if (byte != CMUX_FLAG)
            return reject (rx, byte, EBADMSG);
        rx->state = ADDRESS;
        return 1;
    default:
        return reject (rx, byte, EINVAL);
    }
    if (frame->length && !is_uih (frame->control))
        return reject (rx, byte, EBADMSG);
    rx->used = 0;
    rx->state = frame->length ? PAYLOAD : FCS;
    return 0;
}
