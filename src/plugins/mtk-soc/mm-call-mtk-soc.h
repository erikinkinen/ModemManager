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

#ifndef MM_CALL_MTK_SOC_H
#define MM_CALL_MTK_SOC_H

#include "mm-iface-modem-voice.h"

GType mm_call_mtk_soc_get_type (void);

MMBaseCall *mm_call_mtk_soc_new (MMIfaceModemVoice *self,
                                MMCallDirection    direction,
                                const gchar       *number,
                                guint              dtmf_tone_duration);

#endif
