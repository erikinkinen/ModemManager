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

#ifndef MM_IMS_PROVIDER_H
#define MM_IMS_PROVIDER_H

#include "mm-iface-modem-voice.h"

void     mm_ims_provider_watch   (MMIfaceModemVoice *modem);
void     mm_ims_provider_unwatch (MMIfaceModemVoice *modem);
gboolean mm_ims_provider_select  (MMIfaceModemVoice *modem,
                                  MMBaseCall        *call);
void     mm_ims_provider_set_held        (MMIfaceModemVoice   *modem,
                                          MMBaseCall          *call,
                                          gboolean             held,
                                          GAsyncReadyCallback  callback,
                                          gpointer             user_data);
gboolean mm_ims_provider_set_held_finish (MMBaseCall          *call,
                                          GAsyncResult        *res,
                                          GError             **error);

#endif
