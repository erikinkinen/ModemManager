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

#ifndef MM_MTK_SOC_MUX_PORT_H
#define MM_MTK_SOC_MUX_PORT_H

#include "mm-mtk-soc-mux.h"
#include "mm-port-serial-at.h"

/* Returns a pinned, open port. Close once when the session is over,
 * then discard the port. Never reopen it or reuse it for another SIM. */
MMPortSerialAt *mm_mtk_soc_mux_open_port (MMMtkSocMux *mux,
                                         guint endpoint,
                                         GError **error);

#endif
