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

#ifndef MM_MTK_SOC_EAIC_H
#define MM_MTK_SOC_EAIC_H

#include "mm-iface-modem-voice.h"
#include "mm-mtk-soc-voice.h"

const MMMtkSocProgress *mm_mtk_soc_eaic_progress (MMBaseModem *modem, gboolean claim);

void mm_mtk_soc_eaic_setup_port (MMBaseModem *modem);
void mm_mtk_soc_eaic_voice_init (MMIfaceModemVoiceInterface *iface);

#endif
