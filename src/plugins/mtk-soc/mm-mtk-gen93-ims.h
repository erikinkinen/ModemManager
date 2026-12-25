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

#ifndef MM_MTK_GEN93_IMS_H
#define MM_MTK_GEN93_IMS_H

#include "mm-base-modem.h"
#include "mm-bearer-properties.h"

gboolean mm_mtk_gen93_ims_profile_allowed (MMBearerProperties *props);

/* Both entry points take ownership of the broadband bearer's task. */
void mm_mtk_gen93_ims_connect (MMBaseModem *modem, MMPortSerialAt *primary,
                            MMBearerProperties *props, GTask *task);
void mm_mtk_gen93_ims_disconnect (MMBaseModem *modem, GTask *task, MMPort *port, guint cid);

gboolean mm_mtk_gen93_ims_owns (MMBaseModem *modem, GObject *bearer, gboolean rollback);
gboolean mm_mtk_gen93_ims_active (MMBaseModem *modem);
GVariant *mm_mtk_gen93_ims_bearer (MMBaseModem *modem);
gchar *mm_mtk_gen93_ims_voice (MMBaseModem *modem);

#endif
