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

#include <config.h>

#include "mm-mtk-soc-mux-port.h"
#include "mm-serial-parsers.h"

/* Keep the original MT6293 port names for existing deployments. */
MMPortSerialAt *
mm_mtk_soc_mux_open_port (MMMtkSocMux *mux, guint endpoint, GError **error)
{
    g_autoptr(MMPortSerialAt) port = NULL;
    g_autofree char *name = NULL;
    static const char *names[] = { "at", "urc", "power", "at", "urc", "net", "net-urc",
                                   "voice", "voice", "packet", "packet" };
    guint bank;
    int fd;

    G_STATIC_ASSERT (G_N_ELEMENTS (names) == MM_MTK_SOC_MUX_N_ENDPOINTS);
    fd = mm_mtk_soc_mux_take_fd (mux, endpoint);
    if (fd < 0) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED,
                             "Logical MediaTek SoC modem endpoint unavailable");
        return NULL;
    }
    bank = mm_mtk_soc_mux_bank (mux);
    if (endpoint == MM_MTK_SOC_MUX_OTHER_AT || endpoint == MM_MTK_SOC_MUX_OTHER_URC ||
        endpoint == MM_MTK_SOC_MUX_OTHER_VOICE_AT || endpoint == MM_MTK_SOC_MUX_OTHER_PACKET_AT)
        bank = 3 - bank;
    name = g_strdup_printf ("mt6293-cmux-%u-%s", bank, names[endpoint]);
    port = g_object_new (MM_TYPE_PORT_SERIAL_AT,
                         MM_PORT_DEVICE, name,
                         MM_PORT_SUBSYS, MM_PORT_SUBSYS_WWAN,
                         MM_PORT_GROUP, MM_PORT_GROUP_USED,
                         MM_PORT_TYPE, MM_PORT_TYPE_AT,
                         MM_PORT_SERIAL_FD, fd,
                         MM_PORT_SERIAL_AT_INIT_SEQUENCE_ENABLED, FALSE,
                         NULL);
    mm_port_serial_at_disable_trace (port);
    mm_port_serial_at_set_response_parser (port, mm_serial_parser_v1_parse,
                                           mm_serial_parser_v1_remove_echo,
                                           mm_serial_parser_v1_new (), mm_serial_parser_v1_destroy);
    if (!mm_port_serial_open (MM_PORT_SERIAL (port), error))
        return NULL;
    return g_steal_pointer (&port);
}
