/* SPDX-License-Identifier: GPL-2.0-or-later */
/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */

#ifndef MMCLI_SIM_UICC_H
#define MMCLI_SIM_UICC_H

#include <libmm-glib.h>

gboolean mmcli_sim_uicc_run (MMSim *sim, const gchar *apdu_sequence, const gchar *usim_aid, GError **error);
void     mmcli_sim_uicc_add_control_options (GOptionGroup *group);
guint    mmcli_sim_uicc_control_actions (void);
gboolean mmcli_sim_uicc_run_control (MMSim *sim, GError **error);

#endif
