/* SPDX-License-Identifier: GPL-2.0-or-later */
/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */

#ifndef MM_SIM_UICC_H
#define MM_SIM_UICC_H

#include <gio/gio.h>

typedef struct _MMBaseSim MMBaseSim;
typedef struct _MMUiccService MMUiccService;
typedef void (*MMUiccDispatch) (MMBaseSim *sim, GTask *task);

typedef enum {
    MM_UICC_OPEN,
    MM_UICC_SEND,
    MM_UICC_CLOSE,
} MMUiccOperation;

/* Backend task data. Open sets channel and returns the SELECT response;
 * send returns a response APDU (including SW1 and SW2). */
typedef struct {
    MMUiccOperation operation;
    guint           channel;
    guint8          p2;
    GBytes         *data;
    GBytes         *response;
} MMUiccCommand;

typedef enum {
    MM_UICC_GET_ATR,
    MM_UICC_GET_CAPABILITIES,
    MM_UICC_SET_CAPABILITIES,
    MM_UICC_GET_PASSTHROUGH,
    MM_UICC_SET_PASSTHROUGH,
} MMUiccControlOperation;

#define MM_UICC_CONTROL_MASK(operation) (1u << (operation))

typedef struct {
    MMUiccControlOperation operation;
    GVariant *argument;
} MMUiccControl;

MMUiccService *mm_sim_uicc_export   (MMBaseSim *sim, GDBusConnection *connection, const gchar *path);
void           mm_sim_uicc_unexport (MMUiccService *service);

gboolean mm_uicc_validate_apdu (GBytes *command, guint channel, GError **error);
gboolean mm_uicc_status_success (guint8 sw1, guint8 sw2);
gboolean mm_sim_uicc_resolve_usim (MMBaseSim *sim, GTask *task, MMUiccDispatch dispatch);
gboolean mm_uicc_is_usim_aid (const guint8 *data, gsize len);
GBytes  *mm_uicc_channel_apdu  (GBytes *command, guint channel);
GBytes  *mm_uicc_response      (const guint8 *data, gsize len, guint8 sw1, guint8 sw2);
void     mm_sim_uicc_at_command (MMBaseSim *sim, GTask *task);
void     mm_sim_uicc_at_load_usim_aid (MMBaseSim *sim, GTask *task);
void     mm_sim_uicc_at_load_usim_aid_full (MMBaseSim *sim, GTask *task, gboolean padded_read);
void     mm_sim_uicc_at_forget_channels (MMBaseSim *sim, GCancellable *card, guint channel);

#endif
