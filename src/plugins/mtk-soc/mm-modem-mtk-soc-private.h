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

#ifndef MM_MODEM_MTK_SOC_PRIVATE_H
#define MM_MODEM_MTK_SOC_PRIVATE_H

#include "mm-broadband-modem.h"

typedef struct {
    MMBroadbandModem parent;
    gboolean sim_initialized;
    gboolean packet_mutation;
    gchar *initial_apn;
    MMBearerAllowedAuth initial_auth;
} MMModemMtkSoc;

#define MM_MTK_SOC_MUTATION_MODEM "mtk-soc-packet-mutation"

gboolean mm_mtk_soc_begin_mutation (MMBaseModem *modem, GTask *task, gboolean require_idle);

void mm_mtk_soc_select_packet (MMBaseModem *modem, GTask *task);

gboolean mm_mtk_soc_packet_available (MMBaseModem *modem);

#endif
