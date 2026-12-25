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

#ifndef MM_MTK_GEN93_INVENTORY_H
#define MM_MTK_GEN93_INVENTORY_H

#include <glib.h>
#include <netinet/in.h>

/* Zero is a valid primary CID and CCMNI index. */
#define MM_MTK_GEN93_CID_UNKNOWN G_MAXUINT

typedef enum {
    MM_MTK_GEN93_CONTEXT_UNKNOWN,
    MM_MTK_GEN93_CONTEXT_INACTIVE,
    MM_MTK_GEN93_CONTEXT_ACTIVE,
} MMMtkGen93ContextState;

typedef enum {
    MM_MTK_GEN93_ROLE_DATA = 1,
    MM_MTK_GEN93_ROLE_IMS,
} MMMtkGen93ContextRole;

typedef struct {
    guint        cid;
    guint        ebi;
    gchar        apn[119]; /* Requested APN and optional operator suffix. */
} MMMtkGen93Primary;

/* Caller supplies the live bearer identity, the EIF transaction and
 * address, the address from CGPADDR and a fresh ccmni_id read from the
 * role's link. Use G_MAXUINT for unset numeric IDs. */
typedef struct {
    const gchar         *path;
    MMMtkGen93ContextRole  role;
    const gchar         *apn;
    guint                cid;
    guint                ebi;
    guint                transaction;
    guint                ccmni_id;
    const gchar         *mapped_address;
    const gchar         *local_address;
} MMMtkGen93ContextOwner;

typedef struct _MMMtkGen93Inventory MMMtkGen93Inventory;

/* Select the IPv4 data row from a CID-scoped CGCONTRDP response. */
gchar *mm_mtk_gen93_data_context (const gchar *contexts, guint cid);

/* Both inputs must be complete, successful, unfiltered AT responses.
 * A missing CGACT row is distinct from an explicitly inactive CID. */
MMMtkGen93Inventory       *mm_mtk_gen93_inventory_parse (const gchar *contexts,
                                                    const gchar *states);
gboolean                 mm_mtk_gen93_inventory_idle  (const gchar *states);
void                     mm_mtk_gen93_inventory_free  (MMMtkGen93Inventory *self);
MMMtkGen93ContextState     mm_mtk_gen93_inventory_state (const MMMtkGen93Inventory *self,
                                                    guint cid);
const MMMtkGen93Primary   *mm_mtk_gen93_inventory_peek  (const MMMtkGen93Inventory *self,
                                                    guint cid);

/* Check the entire expected active set. Optionally select one complete
 * row by bearer path for the existing DNS or P-CSCF reader. All results
 * are borrowed. A snapshot alone never authorizes deactivation. */
gboolean mm_mtk_gen93_inventory_match (const MMMtkGen93Inventory    *self,
                                    const MMMtkGen93ContextOwner *owners,
                                    guint                       n_owners,
                                    const gchar                *path,
                                    const gchar               **out_row);

const gchar *mm_mtk_gen93_inventory_candidate (const MMMtkGen93Inventory *self,
                                           const MMMtkGen93ContextOwner *peer);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (MMMtkGen93Inventory, mm_mtk_gen93_inventory_free)

gboolean mm_mtk_gen93_parse_ipv6  (const gchar *text, struct in6_addr *addr);
gchar   *mm_mtk_gen93_ims_address (const gchar *text);

#endif
