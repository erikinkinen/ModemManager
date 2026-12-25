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

/* All inputs are synthetic. Neither a modem nor a live bearer is needed. */
#include <string.h>
#include "mm-modem-mtk-soc.h"
#include "mm-mtk-gen93-inventory.h"

#define PATH_DATA MM_DBUS_BEARER_PREFIX "/0"
#define PATH_IMS  MM_DBUS_BEARER_PREFIX "/2"
#define CRLF      "\r\n"
#define SEP       CRLF CRLF
#define ACTIVE    "+CGACT: 0,1" SEP "+CGACT: 2,1"
#define DNS       "\"\",\"\",\"192.0.2.1\",\"192.0.2.2\""
#define DNS6      "\"32.1.13.184.0.0.0.0.0.0.0.0.0.0.0.1\",\"32.1.13.184.0.0.0.0.0.0.0.0.0.0.0.2\""
#define PRIMARY   "+CGCONTRDP: 0,5,\"Web.invalid.mnc001.mcc001.gprs\","
#define DATA      PRIMARY DNS ",\"\",\"\""
#define DATA4     DATA ",0,,0,,"
#define FIELDS6   "\"\",\"\"," DNS6 ",\"\",\"\",0,,0,,"
#define DATA6     PRIMARY FIELDS6
#define IMS       "+CGCONTRDP: 2,6,\"IMS.mnc001.mcc001.gprs\",\"\",\"\",\"2001:db8::1\",\"\",\"2001:db8::2\",\"2001:db8::3\",0,,0,,"

static const MMMtkGen93ContextOwner data = {
    PATH_DATA, MM_MTK_GEN93_ROLE_DATA, "web.invalid", 0, 5, 100, 0,
    "192.0.2.42", "192.0.2.42",
};
static const MMMtkGen93ContextOwner ims = {
    PATH_IMS, MM_MTK_GEN93_ROLE_IMS, "ims", 2, 6, 304, 4,
    "fe:80:00:00:00:00:00:00:00:00:00:00:00:00:00:42", "fe80::42",
};

static void
test_pair (void)
{
    MMMtkGen93ContextOwner owners[] = { ims, data };
    g_autoptr(MMMtkGen93Inventory) self = NULL;
    const MMMtkGen93Primary *primary;
    const gchar *row = NULL;

    self = mm_mtk_gen93_inventory_parse (DATA SEP IMS, ACTIVE CRLF "+CGACT: 10, 0");
    g_assert_nonnull (self);
    g_assert_cmpint (mm_mtk_gen93_inventory_state (self, 0), ==, MM_MTK_GEN93_CONTEXT_ACTIVE);
    g_assert_cmpint (mm_mtk_gen93_inventory_state (self, 1), ==, MM_MTK_GEN93_CONTEXT_UNKNOWN);
    g_assert_cmpint (mm_mtk_gen93_inventory_state (self, 10), ==, MM_MTK_GEN93_CONTEXT_INACTIVE);
    g_assert_cmpint (mm_mtk_gen93_inventory_state (self, MM_MTK_GEN93_CID_UNKNOWN), ==, MM_MTK_GEN93_CONTEXT_UNKNOWN);
    g_assert_null (mm_mtk_gen93_inventory_peek (self, 10));
    g_assert_null (mm_mtk_gen93_inventory_peek (self, MM_MTK_GEN93_CID_UNKNOWN));
    primary = mm_mtk_gen93_inventory_peek (self, 0);
    g_assert_nonnull (primary);
    g_assert_cmpuint (primary->cid, ==, 0);
    g_assert_cmpuint (primary->ebi, ==, 5);
    g_assert_cmpstr (primary->apn, ==, "Web.invalid.mnc001.mcc001.gprs");
    g_assert_true (mm_mtk_gen93_inventory_match (self, owners, 2, PATH_DATA, &row));
    g_assert_cmpstr (row, ==, DATA);
    g_assert_true (mm_mtk_gen93_inventory_match (self, owners, 2, PATH_IMS, &row));
    g_assert_cmpstr (row, ==, IMS);
    g_assert_false (mm_mtk_gen93_inventory_match (self, owners, 2, MM_DBUS_BEARER_PREFIX "/4", &row));
    g_assert_null (row);
    g_assert_false (mm_mtk_gen93_inventory_match (self, &data, 1, PATH_DATA, &row));
    g_assert_false (mm_mtk_gen93_inventory_match (self, NULL, 0, NULL, NULL));
    g_assert_false (mm_mtk_gen93_inventory_match (self, NULL, 2, NULL, NULL));
    g_clear_pointer (&self, mm_mtk_gen93_inventory_free);
    self = mm_mtk_gen93_inventory_parse (IMS CRLF DATA, "+CGACT: 2, 1" CRLF "+CGACT: 0,1");
    g_assert_true (mm_mtk_gen93_inventory_match (self, owners, 2, PATH_DATA, &row));
    g_assert_cmpstr (row, ==, DATA);
}

static void
test_paired_dns (void)
{
    static const gchar *pairs[] = { DATA4 SEP DATA6, DATA6 SEP DATA4 };
    MMMtkGen93ContextOwner owners[] = { data, ims };
    g_autofree gchar *single = mm_mtk_gen93_data_context (DATA, 0);
    guint i;

    g_assert_cmpstr (single, ==, DATA);
    for (i = 0; i < G_N_ELEMENTS (pairs); i++) {
        g_autofree gchar *selected = mm_mtk_gen93_data_context (pairs[i], 0);
        g_autofree gchar *both = g_strconcat (pairs[i], SEP, IMS, NULL);
        g_autoptr(MMMtkGen93Inventory) self = NULL;
        const gchar *row = NULL;

        /* Two address families describe a single active data primary. */
        g_assert_cmpstr (selected, ==, DATA4);
        self = mm_mtk_gen93_inventory_parse (pairs[i], "+CGACT: 0,1");
        g_assert_true (mm_mtk_gen93_inventory_match (self, &data, 1, PATH_DATA, &row));
        g_assert_cmpstr (row, ==, DATA4);
        g_assert_cmpstr (mm_mtk_gen93_inventory_candidate (self, &data), ==, "");
        g_clear_pointer (&self, mm_mtk_gen93_inventory_free);

        /* A CID-specific query cannot include the other primary. */
        g_assert_null (mm_mtk_gen93_data_context (both, 0));
        self = mm_mtk_gen93_inventory_parse (both, ACTIVE);
        g_assert_true (mm_mtk_gen93_inventory_match (self, owners, 2, PATH_DATA, &row));
        g_assert_cmpstr (row, ==, DATA4);
        g_assert_cmpstr (mm_mtk_gen93_inventory_candidate (self, &ims), ==, DATA4);
        g_assert_true (mm_mtk_gen93_inventory_match (self, owners, 2, PATH_IMS, &row));
        g_assert_cmpstr (row, ==, IMS);
        g_assert_cmpstr (mm_mtk_gen93_inventory_candidate (self, &data), ==, IMS);
    }
}

static void
test_invalid_paired_dns (void)
{
    static const gchar *invalid[] = {
        DATA6,
        DATA4 SEP DATA4,
        DATA6 SEP DATA6,
        DATA4 SEP DATA6 SEP DATA6,
        DATA6 SEP DATA4 SEP DATA4,
        DATA4 SEP PRIMARY "\"\",\"\",\"2001:db8::1\",\"192.0.2.2\",\"\",\"\",0,,0,,",
        DATA4 SEP PRIMARY "\"\",\"\",\"192.0.2.1\",\"2001:db8::2\",\"\",\"\",0,,0,,",
        DATA4 SEP PRIMARY "\"\",\"\",\"::\",\"\",\"\",\"\",0,,0,,",
        DATA4 SEP PRIMARY "\"\",\"\",\"::ffff:192.0.2.1\",\"\",\"\",\"\",0,,0,,",
        DATA4 SEP "+CGCONTRDP: 0,7,\"Web.invalid.mnc001.mcc001.gprs\"," FIELDS6,
        DATA4 SEP "+CGCONTRDP: 0,5,\"other.invalid\"," FIELDS6,
        DATA4 SEP PRIMARY "\"\",\"\"," DNS6 ",\"\",\"\",1,,0,,",
        DATA4 SEP PRIMARY "\"\",\"\"," DNS6 ",\"\",\"\",0,,1,,",
        DATA4 SEP PRIMARY "\"\",\"\"," DNS6 ",\"2001:db8::3\",\"\",0,,0,,",
        DATA4 SEP PRIMARY "\"2001:db8::1\",\"\"," DNS6 ",\"\",\"\",0,,0,,",
        DATA4 SEP PRIMARY "\"\",\"2001:db8::1\"," DNS6 ",\"\",\"\",0,,0,,",
        DATA4 SEP PRIMARY "\"\",\"\",\"32.1.13.184.0.0.0.0.0.0.0.0.0.0.0.256\","
                          "\"32.1.13.184.0.0.0.0.0.0.0.0.0.0.0.2\",\"\",\"\",0,,0,,",
        DATA4 SEP DATA6 "junk",
    };
    static const gchar unrelated[] = DATA4 SEP DATA6 SEP "+CGCONTRDP: 1,7,\"other.invalid\"," DNS;
    static const gchar wrong_cid[] = DATA4 SEP "+CGCONTRDP: 1,5,\"Web.invalid.mnc001.mcc001.gprs\"," FIELDS6;
    guint i;

    for (i = 0; i < G_N_ELEMENTS (invalid); i++) {
        g_assert_null (mm_mtk_gen93_data_context (invalid[i], 0));
        g_assert_null (mm_mtk_gen93_inventory_parse (invalid[i], "+CGACT: 0,1"));
    }
    g_assert_null (mm_mtk_gen93_data_context (DATA4 SEP DATA6, 1));
    g_assert_null (mm_mtk_gen93_data_context (IMS, 2));
    g_assert_null (mm_mtk_gen93_data_context (unrelated, 0));
    g_assert_null (mm_mtk_gen93_data_context (wrong_cid, 0));
    g_assert_null (mm_mtk_gen93_inventory_parse (unrelated, "+CGACT: 0,1" SEP "+CGACT: 1,1"));
    g_assert_null (mm_mtk_gen93_inventory_parse (wrong_cid, "+CGACT: 0,1" SEP "+CGACT: 1,1"));
    g_assert_null (mm_mtk_gen93_inventory_parse (DATA4 SEP DATA6, "+CGACT: 0,0"));
    g_assert_null (mm_mtk_gen93_inventory_parse (DATA4 SEP DATA6 SEP IMS, "+CGACT: 2,1"));
    g_assert_null (mm_mtk_gen93_inventory_parse (DATA4 SEP DATA6 SEP IMS SEP IMS, ACTIVE));
}

static void
test_lifecycle (void)
{
    g_autoptr(MMMtkGen93Inventory) self = NULL;
    const gchar *row = NULL;

    self = mm_mtk_gen93_inventory_parse ("", "");
    g_assert_true (mm_mtk_gen93_inventory_match (self, NULL, 0, NULL, NULL));
    g_assert_cmpint (mm_mtk_gen93_inventory_state (self, 0), ==, MM_MTK_GEN93_CONTEXT_UNKNOWN);
    g_clear_pointer (&self, mm_mtk_gen93_inventory_free);
    self = mm_mtk_gen93_inventory_parse ("", "+CGACT: 0,0" SEP "+CGACT: 2,0");
    g_assert_true (mm_mtk_gen93_inventory_match (self, NULL, 0, NULL, NULL));
    g_assert_false (mm_mtk_gen93_inventory_match (self, &data, 1, NULL, NULL));
    g_clear_pointer (&self, mm_mtk_gen93_inventory_free);
    self = mm_mtk_gen93_inventory_parse (IMS, "+CGACT: 0,0" SEP "+CGACT: 2,1");
    g_assert_true (mm_mtk_gen93_inventory_match (self, &ims, 1, PATH_IMS, &row));
    g_assert_cmpstr (row, ==, IMS);
    g_assert_cmpint (mm_mtk_gen93_inventory_state (self, 0), ==, MM_MTK_GEN93_CONTEXT_INACTIVE);
    g_clear_pointer (&self, mm_mtk_gen93_inventory_free);
    self = mm_mtk_gen93_inventory_parse (DATA, "+CGACT: 0,1" CRLF "+CGACT: 2,0");
    g_assert_true (mm_mtk_gen93_inventory_match (self, &data, 1, PATH_DATA, &row));
    g_assert_cmpstr (row, ==, DATA);
    g_assert_cmpint (mm_mtk_gen93_inventory_state (self, 2), ==, MM_MTK_GEN93_CONTEXT_INACTIVE);
}

static void
test_layouts (void)
{
    g_autoptr(MMMtkGen93Inventory) self = NULL;
    MMMtkGen93ContextOwner owner = data;

    owner.cid = 10;
    owner.ebi = 15;
    self = mm_mtk_gen93_inventory_parse ("+CGCONTRDP: 10,15,\"web.invalid\"," DNS, "+CGACT: 10,1");
    g_assert_true (mm_mtk_gen93_inventory_match (self, &owner, 1, NULL, NULL));
    g_clear_pointer (&self, mm_mtk_gen93_inventory_free);
    self = mm_mtk_gen93_inventory_parse ("+CGCONTRDP: 2,6,\"ims\",\"\",\"\",\"\",\"\",\"\",\"2001:db8::3\"",
                                      "+CGACT: 2,1");
    g_assert_true (mm_mtk_gen93_inventory_match (self, &ims, 1, NULL, NULL));
    g_clear_pointer (&self, mm_mtk_gen93_inventory_free);
    self = mm_mtk_gen93_inventory_parse ("+CGCONTRDP: 2,6,\"ims\",\"\",\"\",\"\",\"\",\"32.1.13.184.0.0.0.0.0.0.0.0.0.0.0.2\"",
                                      "+CGACT: 2,1");
    g_assert_true (mm_mtk_gen93_inventory_match (self, &ims, 1, NULL, NULL));
    g_clear_pointer (&self, mm_mtk_gen93_inventory_free);
    self = mm_mtk_gen93_inventory_parse ("+CGCONTRDP: 0,5,\"web.invalid.example\"," DNS, "+CGACT: 0,1");
    g_assert_nonnull (self);
    g_assert_false (mm_mtk_gen93_inventory_match (self, &data, 1, NULL, NULL));
}

static void
test_invalid_snapshots (void)
{
    static const struct {
        const gchar *contexts;
        const gchar *states;
    } invalid[] = {
        { NULL, "" }, { "", NULL },
        { "", "+CGACT: 0,1" },
        { DATA, "" },
        { DATA, "+CGACT: 0,0" },
        { DATA, ACTIVE },
        { DATA SEP IMS, "+CGACT: 0,1" CRLF "+CGACT: 2,0" },
        { DATA SEP IMS, ACTIVE CRLF "+CGACT: 1,1" },
        { DATA SEP IMS, ACTIVE SEP "+CGACT: 2,1" },
        { DATA SEP IMS, ACTIVE SEP "+CGACT: 2,0" },
        { DATA SEP IMS, ACTIVE CRLF "+CGACT: 1,0" SEP "+CGACT: 1,0" },
        { DATA SEP IMS, ACTIVE CRLF "truncated" },
        { DATA SEP IMS, ACTIVE SEP "+CGACT: 4," },
        { DATA SEP IMS, ACTIVE SEP "+CGACT: 4,0junk" },
        { "", "+CGACT: 00,0" }, { "", "+CGACT: 11,0" },
        { "", "+CGACT: 4294967296,0" }, { "", "+CGACT: -1,0" },
        { "", "+CGACT: 1,2" }, { "", "+CGACT: 1,01" },
        { "", "+CGACT: 1,0\n+CGACT: 2,0" },
        { "", "+CGACT: 1,0" SEP CRLF "+CGACT: 2,0" },
        { "", "+CGACT: 1,0\r" }, { "", "+CGACT: 1,0" CRLF },
        { "", CRLF "+CGACT: 1,0" }, { "", " " },
        { DATA CRLF IMS CRLF IMS, ACTIVE },
        { DATA CRLF IMS CRLF "OK", ACTIVE },
        { DATA CRLF IMS CRLF "+CGCONTRDP:", ACTIVE },
        { DATA CRLF IMS SEP, ACTIVE },
        { DATA "\n" IMS, ACTIVE },
        { DATA SEP CRLF IMS, ACTIVE },
        { DATA "x", "+CGACT: 0,1" },
        { DATA ",0,,0,", "+CGACT: 0,1" },
        { DATA ",0,,0,,0", "+CGACT: 0,1" },
        { DATA ",\",,0,,", "+CGACT: 0,1" },
        { IMS ",", "+CGACT: 2,1" },
        { IMS "junk", "+CGACT: 2,1" },
        { DATA CRLF "+CGCONTRDP: 2,5,\"ims\",\"\",\"\",\"\",\"\",\"2001:db8::1\"", ACTIVE },
        { DATA CRLF "+CGCONTRDP: 2,6,\"other\"," DNS, ACTIVE },
        { DATA CRLF "+CGCONTRDP: 0,6,\"other\"," DNS, ACTIVE },
        { "+CGCONTRDP: 0,6,\"ims\",\"\",\"\",\"\",\"\",\"2001:db8::1\"", "+CGACT: 0,1" },
        { "+CGCONTRDP: 00,5,\"web.invalid\"," DNS, "+CGACT: 0,1" },
        { "+CGCONTRDP: 0,4,\"web.invalid\"," DNS, "+CGACT: 0,1" },
        { "+CGCONTRDP: 0,16,\"web.invalid\"," DNS, "+CGACT: 0,1" },
        { "+CGCONTRDP: 0,5,\"web.invalid\"," DNS ",\"broken", "+CGACT: 0,1" },
        { "+CGCONTRDP: 0,5,\"web.invalid\",\"\",\"\",\"192.0.2.1\",\"999.0.0.2\"", "+CGACT: 0,1" },
        { "+CGCONTRDP: 0,5,\"web.invalid\",\"\",\"\",\"0.0.0.0\",\"\"", "+CGACT: 0,1" },
        { "+CGCONTRDP: 0,5,\"web.invalid\",\"10.0.0.1\",\"\",\"192.0.2.1\",\"\"", "+CGACT: 0,1" },
        { "+CGCONTRDP: 2,6,\"ims\"," DNS ",\"\",\"\"", "+CGACT: 2,1" },
        { "+CGCONTRDP: 2,6,\"ims.mnc001.mcc000.gprs\"," DNS, "+CGACT: 2,1" },
        { "+CGCONTRDP: 2,6,\"ims\"," DNS ",\"fe80::2\",\"\"", "+CGACT: 2,1" },
        { "+CGCONTRDP: 2,6,\"ims\"," DNS ",\"2001:db8::2\",\"0::\"", "+CGACT: 2,1" },
        { "+CGCONTRDP: 2,6,\"ims\"," DNS ",\"2001:db8::2\",\"2.3.4\"", "+CGACT: 2,1" },
        { "+CGCONTRDP: 2,6,\"ims\"," DNS ",\"2001:db8::2\",\"2001::3::\"", "+CGACT: 2,1" },
    };
    g_autofree gchar *large = g_strnfill (4097, ' ');
    g_autofree gchar *states = g_strconcat ("+CGACT:", large, "0,0", NULL);
    g_autofree gchar *contexts = g_strconcat ("+CGCONTRDP:", large, "0,5,\"web.invalid\"," DNS, NULL);
    guint i;

    for (i = 0; i < G_N_ELEMENTS (invalid); i++)
        g_assert_null (mm_mtk_gen93_inventory_parse (invalid[i].contexts, invalid[i].states));
    g_assert_null (mm_mtk_gen93_inventory_parse ("", states));
    g_assert_null (mm_mtk_gen93_inventory_parse (contexts, "+CGACT: 0,1"));
}

static void
test_prefixes (void)
{
    static const gchar *inputs[] = { DATA SEP IMS, IMS CRLF DATA };
    static const gchar *short_forms[] = {
        DATA SEP "+CGCONTRDP: 2,6,\"IMS.mnc001.mcc001.gprs\",\"\",\"\",\"2001:db8::1\",\"\",\"2001:db8::2\"",
        DATA SEP "+CGCONTRDP: 2,6,\"IMS.mnc001.mcc001.gprs\",\"\",\"\",\"2001:db8::1\",\"\",\"2001:db8::2\",\"2001:db8::3\"",
        IMS CRLF "+CGCONTRDP: 0,5,\"Web.invalid.mnc001.mcc001.gprs\"," DNS,
        NULL
    };
    guint i, len;

    for (i = 0; i < G_N_ELEMENTS (inputs); i++) {
        for (len = 0; len < strlen (inputs[i]); len++) {
            g_autofree gchar *prefix = g_strndup (inputs[i], len);
            g_autoptr(MMMtkGen93Inventory) self = mm_mtk_gen93_inventory_parse (prefix, ACTIVE);

            /* A prefix at a complete short-form boundary is itself a
             * valid reply. Only the AT transport can prove completion. */
            g_assert_cmpint (!!self, ==, g_strv_contains (short_forms, prefix));
        }
    }
    for (len = 0; len < strlen (ACTIVE); len++) {
        g_autofree gchar *prefix = g_strndup (ACTIVE, len);

        g_assert_null (mm_mtk_gen93_inventory_parse (DATA SEP IMS, prefix));
    }
}

static void
test_wrong_owner (void)
{
    g_autoptr(MMMtkGen93Inventory) self = mm_mtk_gen93_inventory_parse (DATA SEP IMS, ACTIVE);
    MMMtkGen93ContextOwner owners[] = { data, ims };
    const gchar *row = NULL;

    g_assert_nonnull (self);
#define REJECT(index, member, value) G_STMT_START { \
    owners[index].member = value; \
    row = DATA; \
    g_assert_false (mm_mtk_gen93_inventory_match (self, owners, 2, PATH_DATA, &row)); \
    g_assert_null (row); \
    owners[index] = (index) ? ims : data; \
} G_STMT_END
    REJECT (0, cid, MM_MTK_GEN93_CID_UNKNOWN);
    REJECT (1, cid, 0);
    REJECT (1, ebi, G_MAXUINT);
    REJECT (0, ebi, 6);
    REJECT (1, role, MM_MTK_GEN93_ROLE_DATA);
    REJECT (0, role, MM_MTK_GEN93_ROLE_IMS);
    REJECT (0, role, 0);
    REJECT (1, path, PATH_DATA);
    REJECT (1, path, "/");
    REJECT (1, path, NULL);
    REJECT (1, apn, NULL);
    REJECT (0, apn, "web");
    REJECT (0, apn, "web.invalid.mnc002.mcc001.gprs");
    REJECT (1, apn, "ims.mnc001.mcc001.gprs");
    REJECT (1, transaction, G_MAXUINT);
    REJECT (0, transaction, 65600);
    REJECT (0, ccmni_id, G_MAXUINT);
    REJECT (1, ccmni_id, 5);
    REJECT (0, local_address, "192.0.2.43");
    REJECT (1, mapped_address, NULL);
    REJECT (1, mapped_address, "fe80::43");
#undef REJECT

    owners[1].transaction = 300;
    owners[1].ccmni_id = 0;
    g_assert_false (mm_mtk_gen93_inventory_match (self, owners, 2, NULL, NULL));
    owners[1] = data;
    owners[1].path = PATH_IMS;
    owners[1].transaction = 301;
    owners[1].ccmni_id = 1;
    g_assert_false (mm_mtk_gen93_inventory_match (self, owners, 2, NULL, NULL));
}

static void
test_standby (void)
{
    g_assert_true (mm_mtk_gen93_inventory_idle ("+CGACT: 0,0"));
    g_assert_true (mm_mtk_gen93_inventory_idle ("+CGACT: 1, 0" SEP "+CGACT: 10,0"));
    g_assert_false (mm_mtk_gen93_inventory_idle (NULL));
    g_assert_false (mm_mtk_gen93_inventory_idle (""));
    g_assert_false (mm_mtk_gen93_inventory_idle ("+CGACT: 0,0" SEP "+CGACT: 1,1"));
    g_assert_false (mm_mtk_gen93_inventory_idle ("+CGACT: 1,0" CRLF "+CGACT: 1,0"));
    g_assert_false (mm_mtk_gen93_inventory_idle ("+CGACT: 0,0" CRLF "+CGACT: 1,"));
    g_assert_false (mm_mtk_gen93_inventory_idle (DATA));
}

void register_inventory_tests (void);

void
register_inventory_tests (void)
{
    g_test_add_func ("/mtk-soc/inventory/standby", test_standby);
    g_test_add_func ("/mtk-soc/inventory/pair", test_pair);
    g_test_add_func ("/mtk-soc/inventory/paired-dns", test_paired_dns);
    g_test_add_func ("/mtk-soc/inventory/invalid-paired-dns", test_invalid_paired_dns);
    g_test_add_func ("/mtk-soc/inventory/lifecycle", test_lifecycle);
    g_test_add_func ("/mtk-soc/inventory/layouts", test_layouts);
    g_test_add_func ("/mtk-soc/inventory/invalid-snapshots", test_invalid_snapshots);
    g_test_add_func ("/mtk-soc/inventory/prefixes", test_prefixes);
    g_test_add_func ("/mtk-soc/inventory/wrong-owner", test_wrong_owner);
}
