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

#ifndef MM_MTK_GEN93_RELEASE_H
#define MM_MTK_GEN93_RELEASE_H

#include "mm-base-modem.h"
#include "mm-mtk-gen93-inventory.h"

typedef gchar *(*MMMtkGen93ReadLocal) (guint cid, const gchar *str, gboolean explicit_at);

gboolean mm_mtk_gen93_select_peer (MMBaseModem *modem, GTask *task, MMMtkGen93ContextRole role);
gboolean mm_mtk_gen93_has_peer (GTask *task);
gboolean mm_mtk_gen93_peer_current (MMBaseModem *modem, GTask *task);
gboolean mm_mtk_gen93_match_contexts (MMBaseModem *modem, GTask *task, const MMMtkGen93Inventory *inventory,
                                    gboolean include_pending);

void mm_mtk_gen93_record_context (GTask               *task,
                               MMMtkGen93ContextRole  role,
                               const gchar         *device,
                               const gchar         *apn,
                               guint                cid,
                               guint                ebi,
                               guint                transaction,
                               const gchar         *mapped,
                               const gchar         *local,
                               gboolean             explicit_at,
                               MMMtkGen93ReadLocal    read_local);
void mm_mtk_gen93_commit_context (GTask *task);
void mm_mtk_gen93_release_context (MMBaseModem         *modem,
                                GTask               *operation,
                                MMMtkGen93ContextRole  role,
                                const gchar         *device,
                                guint                cid,
                                gboolean             rollback,
                                GAsyncReadyCallback  callback);

void mm_mtk_gen93_query_contexts (MMBaseModem *modem, GTask *operation,
                              gboolean first_ims_poll, GAsyncReadyCallback callback);
const gchar *mm_mtk_gen93_query_finish (MMBaseModem *modem, GTask *operation, GAsyncResult *res,
                                     MMMtkGen93Inventory **inventory, GError **error);

#endif
