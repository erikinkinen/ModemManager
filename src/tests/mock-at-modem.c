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
 * Copyright (C) 2025 Dan Williams <dan@ioncontrol.co>
 */

#include <config.h>
#include <gio/gunixsocketaddress.h>

#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-kernel-device-generic.h"
#include "mock-at-modem.h"

/* Make the linker happy */

#if defined WITH_QMI

typedef struct MMBroadbandModemQmi MMBroadbandModemQmi;
GType mm_broadband_modem_qmi_get_type (void);
MMPortQmi *mm_broadband_modem_qmi_peek_port_qmi (MMBroadbandModemQmi *self);

GType
mm_broadband_modem_qmi_get_type (void)
{
    return G_TYPE_INVALID;
}

MMPortQmi *
mm_broadband_modem_qmi_peek_port_qmi (MMBroadbandModemQmi *self)
{
    return NULL;
}

#endif /* WITH_QMI */

#if defined WITH_MBIM

typedef struct MMBroadbandModemMbim MMBroadbandModemMbim;
GType mm_broadband_modem_mbim_get_type (void);
MMPortMbim *mm_broadband_modem_mbim_peek_port_mbim (MMBroadbandModemMbim *self);

GType
mm_broadband_modem_mbim_get_type (void)
{
    return G_TYPE_INVALID;
}

MMPortMbim *
mm_broadband_modem_mbim_peek_port_mbim (MMBroadbandModemMbim *self)
{
    return NULL;
}

#endif /* WITH_MBIM */

MMBroadbandModem *
mock_at_modem_new (GSocket **out_peer)
{
    const gchar                       *drivers[] = { "virtual", NULL };
    g_autofree gchar                  *uuid = g_uuid_string_random ();
    g_autofree gchar                  *name = g_strconcat ("abstract:", uuid, NULL);
    g_autoptr(GSocketAddress)          address = NULL;
    g_autoptr(GSocket)                 listener = NULL;
    g_autoptr(GSocket)                 peer = NULL;
    g_autoptr(MMKernelEventProperties) properties = mm_kernel_event_properties_new ();
    g_autoptr(MMKernelDevice)          device = NULL;
    g_autoptr(MMBroadbandModem)        modem = NULL;
    g_autoptr(GError)                  error = NULL;
    MMPortSerial                      *port;

    address = g_unix_socket_address_new_with_type (name, -1, G_UNIX_SOCKET_ADDRESS_ABSTRACT);
    listener = g_socket_new (G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, &error);
    g_assert_no_error (error);
    g_assert_true (g_socket_bind (listener, address, FALSE, &error));
    g_assert_true (g_socket_listen (listener, &error));
    g_socket_set_blocking (listener, FALSE);

    mm_kernel_event_properties_set_action (properties, "add");
    mm_kernel_event_properties_set_subsystem (properties, "virtual");
    mm_kernel_event_properties_set_name (properties, name);
    device = mm_kernel_device_generic_new_with_rules (properties, NULL, &error);
    g_assert_no_error (error);
    modem = mm_broadband_modem_new ("test", "/virtual", drivers, "generic", 0, 0);
    g_assert_true (mm_base_modem_grab_port (MM_BASE_MODEM (modem), device, MM_PORT_GROUP_USED,
                                          MM_PORT_TYPE_AT, MM_PORT_SERIAL_AT_FLAG_PRIMARY, &error));
    g_assert_true (mm_base_modem_organize_ports (MM_BASE_MODEM (modem), &error));
    port = MM_PORT_SERIAL (mm_base_modem_peek_port_primary (MM_BASE_MODEM (modem)));
    g_assert_true (mm_port_serial_open (port, &error));
    peer = g_socket_accept (listener, NULL, &error);
    g_assert_no_error (error);
    g_socket_set_timeout (peer, 1);
    *out_peer = g_steal_pointer (&peer);
    return g_steal_pointer (&modem);
}
