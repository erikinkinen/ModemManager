/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */

#ifndef MM_UICC_CHANNEL_H
#define MM_UICC_CHANNEL_H

#if !defined (__LIBMM_GLIB_H_INSIDE__) && !defined (LIBMM_GLIB_COMPILATION)
#error "Only <libmm-glib.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

#define MM_TYPE_UICC_CHANNEL (mm_uicc_channel_get_type ())
G_DECLARE_FINAL_TYPE (MMUiccChannel, mm_uicc_channel, MM, UICC_CHANNEL, GObject)

const gchar *mm_uicc_channel_get_path (MMUiccChannel *self);
guint8       mm_uicc_channel_get_session_id (MMUiccChannel *self);
void         mm_uicc_channel_send_apdu (MMUiccChannel *self, GBytes *command, GCancellable *cancellable,
                                        GAsyncReadyCallback callback, gpointer user_data);
GBytes      *mm_uicc_channel_send_apdu_finish (MMUiccChannel *self, GAsyncResult *res, GError **error);
GBytes      *mm_uicc_channel_send_apdu_sync (MMUiccChannel *self, GBytes *command,
                                             GCancellable *cancellable, GError **error);
void         mm_uicc_channel_close (MMUiccChannel *self, GCancellable *cancellable,
                                    GAsyncReadyCallback callback, gpointer user_data);
gboolean     mm_uicc_channel_close_finish (MMUiccChannel *self, GAsyncResult *res, GError **error);
gboolean     mm_uicc_channel_close_sync (MMUiccChannel *self, GCancellable *cancellable, GError **error);

G_END_DECLS

#endif
