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

#include <arpa/inet.h>
#include <string.h>

#include "mm-mtk-gen93.h"
#include "mm-modem-mtk-soc.h"
#include "mm-mtk-gen93-inventory.h"

#define MAX_RESPONSE 4096

typedef struct {
    MMMtkGen93Primary primary;
    gchar          *row;
    gchar          *data_suffix;
    gboolean        ipv6_dns;
} Record;

struct _MMMtkGen93Inventory {
    guint  seen;
    guint  active;
    Record records[MM_MT6293_MAX_CID + 1];
    guint  count;
    guint  ebis;
    guint  roles;
};

/* CGPADDR and CGCONTRDP use decimal octets. Gen93 EIF uses sixteen
 * colon-separated hex bytes, unlike standard IPv6 presentation. */
gboolean
mm_mtk_gen93_parse_ipv6 (const gchar *text, struct in6_addr *addr)
{
    g_auto(GStrv) octets = NULL;
    gboolean hex;
    guint i;

    if (!text || !*text)
        return FALSE;
    if (inet_pton (AF_INET6, text, addr) == 1)
        return TRUE;
    hex = strchr (text, ':') != NULL;
    octets = g_strsplit (text, hex ? ":" : ".", 17);
    if (g_strv_length (octets) != 16)
        return FALSE;
    for (i = 0; i < 16; i++) {
        const gchar *field = octets[i];
        guint n = 0;

        if (hex) {
            if (strlen (field) != 2 || !g_ascii_isxdigit (field[0]) || !g_ascii_isxdigit (field[1]))
                return FALSE;
            n = g_ascii_xdigit_value (field[0]) * 16 + g_ascii_xdigit_value (field[1]);
        } else {
            if (!*field || strlen (field) > 3)
                return FALSE;
            while (*field) {
                if (!g_ascii_isdigit (*field))
                    return FALSE;
                n = n * 10 + (*field++ - '0');
            }
            if (n > 255)
                return FALSE;
        }
        addr->s6_addr[i] = n;
    }
    return TRUE;
}

gchar *
mm_mtk_gen93_ims_address (const gchar *text)
{
    struct in6_addr addr;
    gchar canonical[INET6_ADDRSTRLEN];

    if (!mm_mtk_gen93_parse_ipv6 (text, &addr) ||
        !memcmp (addr.s6_addr, in6addr_any.s6_addr, 8) ||
        IN6_IS_ADDR_LINKLOCAL (&addr) || IN6_IS_ADDR_MULTICAST (&addr))
        return NULL;
    return g_strdup (inet_ntop (AF_INET6, &addr, canonical, sizeof (canonical)));
}

static gboolean
usable_ipv4 (const gchar *text)
{
    struct in_addr addr;

    return text && inet_pton (AF_INET, text, &addr) == 1 && addr.s_addr != INADDR_ANY;
}

/* The address and gateway are empty on Gen93. Validate even the fields
 * ignored by the selected consumer. An invalid second address must not
 * disappear behind a usable first one. */
static gboolean
endpoints_valid (GMatchInfo *info, gboolean ims)
{
    gboolean have_proxy = FALSE;
    guint i;

    /* Data replies end after both DNS or both P-CSCF fields. Only
     * IMS supports a single P-CSCF without a second field. */
    if (!ims && g_match_info_get_match_count (info) == 7)
        return FALSE;
    for (i = 4; i <= 7; i++) {
        g_autofree gchar *field = g_match_info_fetch (info, i);
        g_autofree gchar *address = NULL;

        if (!field || !*field) {
            if (!ims && i == 4)
                return FALSE;
            continue;
        }
        if (!ims || i <= 5) {
            if (usable_ipv4 (field))
                continue;
            if (!ims)
                return FALSE;
        }
        address = mm_mtk_gen93_ims_address (field);
        if (!address)
            return FALSE;
        if (i >= 6)
            have_proxy = TRUE;
    }
    return !ims || have_proxy;
}

/* A dual-stack data context can report its IPv6 DNS servers on a
 * separate line. A second primary or a P-CSCF must never be treated
 * as an additional DNS response. */
static gboolean
ipv6_dns_row (GMatchInfo *info)
{
    guint i;

    if (g_match_info_get_match_count (info) == 7)
        return FALSE;
    for (i = 4; i <= 7; i++) {
        g_autofree gchar *field = g_match_info_fetch (info, i);
        struct in6_addr addr;

        if (i > 4 && (!field || !*field))
            continue;
        if (i > 5 || !mm_mtk_gen93_parse_ipv6 (field, &addr) ||
            IN6_IS_ADDR_UNSPECIFIED (&addr) || IN6_IS_ADDR_LOOPBACK (&addr) ||
            IN6_IS_ADDR_LINKLOCAL (&addr) || IN6_IS_ADDR_MULTICAST (&addr) ||
            IN6_IS_ADDR_V4MAPPED (&addr))
            return FALSE;
    }
    return TRUE;
}

/* The regexps bound each number before conversion. */
static guint
number (GMatchInfo *info, guint index)
{
    g_autofree gchar *field = g_match_info_fetch (info, index);

    return (guint) g_ascii_strtoull (field, NULL, 10);
}

static gboolean
read_context (MMMtkGen93Inventory *self, const gchar *line, GMatchInfo *info)
{
    g_autofree gchar *apn = g_match_info_fetch (info, 3);
    guint cid = number (info, 1);
    guint ebi = number (info, 2);
    gboolean ims = mm_mtk_soc_apn_matches ("ims", apn);
    MMMtkGen93ContextRole role = ims ? MM_MTK_GEN93_ROLE_IMS : MM_MTK_GEN93_ROLE_DATA;
    Record *record = &self->records[cid];
    gboolean ipv6_dns = FALSE;
    gint end;

    if (!(self->active & (1u << cid)) || (ims && !cid) ||
        (!ims && !g_ascii_strncasecmp (apn, "ims.mnc", 7)))
        return FALSE;
    if (!endpoints_valid (info, ims)) {
        if (ims || !ipv6_dns_row (info))
            return FALSE;
        ipv6_dns = TRUE;
    }

    /* Accept either order, once per family. Fields after the two DNS
     * servers must agree. Keep the IPv4 row for the CCMNI consumer. */
    if (!g_match_info_fetch_pos (info, 5, NULL, &end))
        return FALSE;
    if (record->row || record->ipv6_dns) {
        if (ims || record->primary.ebi != ebi ||
            g_ascii_strcasecmp (record->primary.apn, apn) ||
            g_strcmp0 (record->data_suffix, line + end) ||
            (ipv6_dns ? record->ipv6_dns : !!record->row))
            return FALSE;
    } else {
        if ((self->ebis & (1u << ebi)) || (self->roles & (1u << role)))
            return FALSE;
        record->primary.cid = cid;
        record->primary.ebi = ebi;
        g_strlcpy (record->primary.apn, apn, sizeof (record->primary.apn));
        if (!ims)
            record->data_suffix = g_strdup (line + end);
        self->roles |= 1u << role;
        self->ebis |= 1u << ebi;
        self->count++;
    }
    if (ipv6_dns)
        record->ipv6_dns = TRUE;
    else
        record->row = g_strdup (line);
    return TRUE;
}

static gboolean
read_state (MMMtkGen93Inventory *self, GMatchInfo *info)
{
    guint bit = 1u << number (info, 1);

    if (self->seen & bit)
        return FALSE;
    self->seen |= bit;
    if (number (info, 2))
        self->active |= bit;
    return TRUE;
}

/* MM strips the outer framing before delivery. Only the gap between
 * successive records may contain an extra CRLF pair. The long form has
 * all five trailing fields, including the final empty ones. */
static gboolean
read_rows (MMMtkGen93Inventory *self, const gchar *str, gboolean contexts)
{
    const gchar *pattern = contexts ?
        "\\A\\+CGCONTRDP: *([0-9]|10),([5-9]|1[0-5]),\"([a-zA-Z0-9][a-zA-Z0-9.-]{0,117})\","
        "\"\",\"\",\"([0-9a-fA-F:.]{0,63})\",\"([0-9a-fA-F:.]{0,63})\""
        "(?:,\"([0-9a-fA-F:.]{0,63})\"(?:,\"([0-9a-fA-F:.]{0,63})\"(?:,[01],,[01],,)?)?)?\\z" :
        "\\A\\+CGACT: *([0-9]|10), *([01])\\z";
    g_autoptr(GRegex) regex = NULL;
    g_auto(GStrv) lines = NULL;
    guint i;

    if (!str || strnlen (str, MAX_RESPONSE + 1) > MAX_RESPONSE)
        return FALSE;
    regex = g_regex_new (pattern, G_REGEX_RAW, 0, NULL);
    lines = g_strsplit (str, "\r\n", -1);
    for (i = 0; lines[i]; i++) {
        g_autoptr(GMatchInfo) info = NULL;

        if (!*lines[i] && i && lines[i + 1])
            i++;
        if (!g_regex_match (regex, lines[i], 0, &info) ||
            !(contexts ? read_context (self, lines[i], info) : read_state (self, info)))
            return FALSE;
    }
    return TRUE;
}

MMMtkGen93Inventory *
mm_mtk_gen93_inventory_parse (const gchar *contexts, const gchar *states)
{
    g_autoptr(MMMtkGen93Inventory) self = g_new0 (MMMtkGen93Inventory, 1);
    guint cid;

    if (!read_rows (self, states, FALSE) || !read_rows (self, contexts, TRUE))
        return NULL;
    for (cid = 0; cid <= MM_MT6293_MAX_CID; cid++) {
        if ((self->active & (1u << cid)) && !self->records[cid].row)
            return NULL;
    }
    return g_steal_pointer (&self);
}

/* A CID-scoped CGCONTRDP query has no accompanying CGACT list. The
 * activation event supplies the only permitted CID for this reply. */
gchar *
mm_mtk_gen93_data_context (const gchar *contexts, guint cid)
{
    g_autoptr(MMMtkGen93Inventory) self = NULL;

    if (cid > MM_MT6293_MAX_CID)
        return NULL;
    self = g_new0 (MMMtkGen93Inventory, 1);
    self->active = 1u << cid;
    if (!read_rows (self, contexts, TRUE) || self->roles != (1u << MM_MTK_GEN93_ROLE_DATA))
        return NULL;
    return g_steal_pointer (&self->records[cid].row);
}

/* The standby subscription must explicitly report inactive contexts.
 * A missing CGACT response cannot establish that the bank is idle. */
gboolean
mm_mtk_gen93_inventory_idle (const gchar *states)
{
    g_autoptr(MMMtkGen93Inventory) self = NULL;

    if (!states || !*states)
        return FALSE;
    self = mm_mtk_gen93_inventory_parse ("", states);
    return mm_mtk_gen93_inventory_match (self, NULL, 0, NULL, NULL);
}

void
mm_mtk_gen93_inventory_free (MMMtkGen93Inventory *self)
{
    guint cid;

    if (!self)
        return;
    for (cid = 0; cid <= MM_MT6293_MAX_CID; cid++) {
        g_free (self->records[cid].row);
        g_free (self->records[cid].data_suffix);
    }
    g_free (self);
}

MMMtkGen93ContextState
mm_mtk_gen93_inventory_state (const MMMtkGen93Inventory *self, guint cid)
{
    if (!self || cid > MM_MT6293_MAX_CID || !(self->seen & (1u << cid)))
        return MM_MTK_GEN93_CONTEXT_UNKNOWN;
    return (self->active & (1u << cid)) ? MM_MTK_GEN93_CONTEXT_ACTIVE : MM_MTK_GEN93_CONTEXT_INACTIVE;
}

const MMMtkGen93Primary *
mm_mtk_gen93_inventory_peek (const MMMtkGen93Inventory *self, guint cid)
{
    if (mm_mtk_gen93_inventory_state (self, cid) != MM_MTK_GEN93_CONTEXT_ACTIVE)
        return NULL;
    return &self->records[cid].primary;
}

static gboolean
mapping_matches (const MMMtkGen93ContextOwner *owner)
{
    struct in6_addr local, mapped;

    if (!mm_mtk_gen93_ccmni_matches (owner->transaction, owner->ccmni_id))
        return FALSE;
    if (owner->role == MM_MTK_GEN93_ROLE_DATA)
        return usable_ipv4 (owner->local_address) &&
               !g_strcmp0 (owner->local_address, owner->mapped_address);

    /* The existing IMS parser converts the explicit activation IID to
     * link-local form before comparing it with the address from EIF. */
    if (!mm_mtk_gen93_parse_ipv6 (owner->local_address, &local) ||
        !mm_mtk_gen93_parse_ipv6 (owner->mapped_address, &mapped) ||
        memcmp (&local, &mapped, sizeof (local)) ||
        !memcmp (local.s6_addr, in6addr_any.s6_addr, 8) || IN6_IS_ADDR_MULTICAST (&local))
        return FALSE;
    return !IN6_IS_ADDR_LINKLOCAL (&local) ||
           memcmp (local.s6_addr + 8, in6addr_any.s6_addr, 8);
}

static gboolean
owner_matches (const MMMtkGen93Primary *primary, const MMMtkGen93ContextOwner *owner)
{
    if (!primary || owner->ebi != primary->ebi ||
        !owner->path || !g_regex_match_simple ("\\A" MM_DBUS_BEARER_PREFIX "/(0|[1-9][0-9]*)\\z",
                                                owner->path, G_REGEX_RAW, 0) ||
        !mm_mtk_soc_apn_valid (owner->apn) ||
        !mm_mtk_soc_apn_matches (owner->apn, primary->apn))
        return FALSE;
    switch (owner->role) {
    case MM_MTK_GEN93_ROLE_DATA:
        if (mm_mtk_soc_apn_matches ("ims", primary->apn))
            return FALSE;
        break;
    case MM_MTK_GEN93_ROLE_IMS:
        if (g_ascii_strcasecmp (owner->apn, "ims"))
            return FALSE;
        break;
    default:
        return FALSE;
    }
    return mapping_matches (owner);
}

gboolean
mm_mtk_gen93_inventory_match (const MMMtkGen93Inventory    *self,
                           const MMMtkGen93ContextOwner *owners,
                           guint                       n_owners,
                           const gchar                *path,
                           const gchar               **out_row)
{
    const gchar *selected = NULL;
    guint i;

    if (out_row)
        *out_row = NULL;
    if (!self || self->count != n_owners || (n_owners && !owners) || (!!path != !!out_row))
        return FALSE;

    /* There is at most one primary per role. Validate the peer even
     * when the selected bearer was the first one in the list. */
    for (i = 0; i < n_owners; i++) {
        const MMMtkGen93ContextOwner *owner = &owners[i];

        if (!owner_matches (mm_mtk_gen93_inventory_peek (self, owner->cid), owner))
            return FALSE;
        if (i && (owner->cid == owners[0].cid || owner->ccmni_id == owners[0].ccmni_id ||
                  g_str_equal (owner->path, owners[0].path)))
            return FALSE;
        if (path && g_str_equal (owner->path, path))
            selected = self->records[owner->cid].row;
    }
    if (out_row)
        *out_row = selected;
    return !path || selected;
}

/* During activation the second primary has no MM owner yet. Only expose
 * its row if the other primary still matches the connected peer. Validate
 * the complete pair again once the modem has supplied the new address. */
const gchar *
mm_mtk_gen93_inventory_candidate (const MMMtkGen93Inventory *self, const MMMtkGen93ContextOwner *peer)
{
    guint cid;

    if (!self || !peer || !owner_matches (mm_mtk_gen93_inventory_peek (self, peer->cid), peer))
        return NULL;
    if (self->count == 1)
        return "";
    for (cid = 0; cid <= MM_MT6293_MAX_CID; cid++) {
        if (cid != peer->cid && self->records[cid].row)
            return self->records[cid].row;
    }
    return NULL;
}
