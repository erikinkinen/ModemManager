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

#ifndef MM_MTK_SOC_SLOTS_H
#define MM_MTK_SOC_SLOTS_H

#include "mm-iface-modem.h"
#include "mm-mtk-soc-mux.h"

/* In the selected WWAN AT factory only. The returned endpoint still needs to be grabbed and organized
 * as primary by MMBaseModem before load_sim_slots can publish anything. */
MMPort   *mm_mtk_soc_slots_create_primary (MMBaseModem *self, GError **error);
gboolean mm_mtk_soc_slots_exclusive (MMBaseModem *self, gboolean check_sim);
gboolean mm_mtk_soc_slots_dual (MMBaseModem *self, gboolean check_sim);
MMPortSerialAt *mm_mtk_soc_slots_packet (MMBaseModem *self);
MMPortSerialAt *mm_mtk_soc_slots_network (MMBaseModem *self);
MMPortSerialAt *mm_mtk_soc_slots_voice (MMBaseModem *self);
void      mm_mtk_soc_slots_iface_init     (MMIfaceModemInterface *iface);
gboolean  mm_mtk_soc_slots_empty          (MMIfaceModem *self);
gboolean  mm_mtk_soc_slots_require_primary (MMIfaceModem *self, GError **error);
void      mm_mtk_soc_slots_revoke         (MMBaseModem *self);

#endif
