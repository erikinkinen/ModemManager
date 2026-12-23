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

#ifndef MM_MODEM_MTK_SOC_H
#define MM_MODEM_MTK_SOC_H

#include <glib-object.h>
#include <ModemManager.h>

GType mm_modem_mtk_soc_get_type (void);

gboolean mm_mtk_soc_apn_valid            (const gchar                *apn);
gboolean mm_mtk_soc_registration_allowed (MMModem3gppRegistrationState state,
                                         gboolean                    allow_roaming);
gboolean mm_mtk_soc_apn_matches          (const gchar                *requested,
                                         const gchar                *reported);

#endif
