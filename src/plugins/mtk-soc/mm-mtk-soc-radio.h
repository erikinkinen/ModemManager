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

#ifndef MM_MTK_SOC_RADIO_H
#define MM_MTK_SOC_RADIO_H

#include "mm-mtk-soc-mux.h"
#include "mm-plugin-common.h"
#include "mm-iface-modem.h"

typedef struct _MMMtkSocRadio MMMtkSocRadio;

/* Consumes the probe task. The driver owns the immutable layout. */
void mm_mtk_soc_radio_probe_start (GTask *task, MMPortSerialAt *port, const MMMtkSocMuxLayout *layout);
gboolean mm_mtk_soc_radio_enabled (void);
MMMtkSocRadio *mm_mtk_soc_radio_take (GList *probes);
void mm_mtk_soc_radio_unref (MMMtkSocRadio *self);
void mm_mtk_soc_radio_bind (MMBaseModem *modem, MMMtkSocRadio *self, gboolean other);
MMMtkSocMux *mm_mtk_soc_radio_mux (MMBaseModem *modem, gboolean *other);
MMBaseModem *mm_mtk_soc_radio_peek_peer (MMBaseModem *modem);
MMBaseModem *mm_mtk_soc_radio_peek_main (MMBaseModem *modem);
void mm_mtk_soc_radio_iface_init (MMIfaceModemInterface *iface);

#endif
