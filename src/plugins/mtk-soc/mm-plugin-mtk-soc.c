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

#include <gmodule.h>

#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-plugin-common.h"
#include "mm-mt6293.h"
#include "mm-modem-mtk-soc.h"
#include "mm-mtk-soc-radio.h"
#include "mm-mt6293-session.h"

#define MM_TYPE_PLUGIN_MTK_SOC mm_plugin_mtk_soc_get_type ()
MM_DEFINE_PLUGIN (MTK_SOC, mtk_soc, MtkSoc)

static void
probe_start (MMPortProbe *probe, MMPortSerialAt *port, GCancellable *cancellable,
             GAsyncReadyCallback callback, gpointer data)
{
    GTask *task = g_task_new (probe, cancellable, callback, data);
    const gchar **drivers = mm_device_get_drivers (mm_port_probe_peek_device (probe));

    if (!mm_mt6293_matches (drivers) ||
        g_strcmp0 (mm_port_probe_get_port_subsys (probe), "wwan")) {
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    mm_mtk_soc_radio_probe_start (task, port, &mm_mt6293_mux_layout);
}

static gboolean
probe_finish (MMPortProbe *probe, GAsyncResult *res, GError **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static const MMAsyncMethod radio_probe = {
    .async = G_CALLBACK (probe_start),
    .finish = G_CALLBACK (probe_finish),
};

static MMBaseModem *
create_modem (MMPlugin     *self,
              const gchar  *uid,
              const gchar  *physdev,
              const gchar **drivers,
              guint16       vendor,
              guint16       product,
              guint16       subsystem_vendor,
              guint16       subsystem_device,
              GList        *probes,
              GError      **error)
{
    MMMtkSocRadio *radio = NULL;
    MMBaseModem *modem;

    if (!mm_mt6293_matches (drivers)) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                             "Unsupported MediaTek SoC modem driver");
        return NULL;
    }

    if (mm_mtk_soc_radio_enabled ()) {
        radio = mm_mtk_soc_radio_take (probes);
        if (!radio) {
            g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "No MediaTek SoC modem multiplexed session");
            return NULL;
        }
    }
    modem = g_object_new (mm_modem_mtk_soc_get_type (),
                         MM_BASE_MODEM_DEVICE, uid,
                         MM_BASE_MODEM_PHYSDEV, physdev,
                         MM_BASE_MODEM_DRIVERS, drivers,
                         MM_BASE_MODEM_PLUGIN, mm_plugin_get_name (self),
                         MM_BASE_MODEM_DATA_NET_SUPPORTED, TRUE,
                         MM_BASE_MODEM_DATA_TTY_SUPPORTED, FALSE,
                         NULL);
    if (radio) {
        MMMtkSocMux *mux;
        gboolean other;

        mm_mtk_soc_radio_bind (modem, radio, FALSE);
        mux = mm_mtk_soc_radio_mux (modem, &other);
        if (mm_mtk_soc_mux_card (mux, 3 - mm_mtk_soc_mux_bank (mux)) == MM_MTK_SOC_MUX_READY) {
            g_autoptr(MMBaseModem) sibling = NULL;

            sibling = g_object_new (mm_modem_mtk_soc_get_type (),
                                    MM_BASE_MODEM_DEVICE, uid,
                                    MM_BASE_MODEM_PHYSDEV, physdev,
                                    MM_BASE_MODEM_DRIVERS, drivers,
                                    MM_BASE_MODEM_PLUGIN, mm_plugin_get_name (self),
                                    MM_BASE_MODEM_DATA_NET_SUPPORTED, FALSE,
                                    MM_BASE_MODEM_DATA_TTY_SUPPORTED, FALSE,
                                    NULL);
            mm_mtk_soc_radio_bind (sibling, radio, TRUE);
            mm_base_modem_set_sibling (modem, sibling);
        }
        mm_mtk_soc_radio_unref (radio);
    }
    return modem;
}

MM_PLUGIN_NAMED_CREATOR_SCOPE MMPlugin *
mm_plugin_create_mtk_soc (void)
{
    static const gchar *subsystems[] = { "wwan", "net", NULL };
    static const gchar *drivers[] = { MM_MT6293_DRIVER, NULL };
    gboolean use_mux = mm_mtk_soc_radio_enabled ();

    MMPlugin *self = MM_PLUGIN (
        g_object_new (MM_TYPE_PLUGIN_MTK_SOC,
                      MM_PLUGIN_NAME,               MM_MODULE_NAME,
                      MM_PLUGIN_ALLOWED_SUBSYSTEMS, subsystems,
                      MM_PLUGIN_ALLOWED_DRIVERS,    drivers,
                      MM_PLUGIN_EXCLUSIVE_DRIVERS,  use_mux,
                      MM_PLUGIN_CUSTOM_INIT,        use_mux ? &radio_probe : NULL,
                      MM_PLUGIN_ALLOWED_AT,         TRUE,
                      NULL));

    return self;
}

static void
mm_plugin_mtk_soc_init (MMPluginMtkSoc *self)
{
    mm_mt6293_session_attach (G_OBJECT (self));
}

static void
mm_plugin_mtk_soc_class_init (MMPluginMtkSocClass *klass)
{
    MMPluginClass *plugin_class = MM_PLUGIN_CLASS (klass);

    plugin_class->create_modem = create_modem;
}
