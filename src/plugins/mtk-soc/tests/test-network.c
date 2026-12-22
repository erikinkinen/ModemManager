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

/* Synthetic replies only. No modem, network or filesystem operations. */

#include "mm-mt6293.h"
#include "mm-mtk-gen93.h"
#include "mm-modem-mtk-soc.h"

static void
test_registration (void)
{
    g_assert_true (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_HOME, FALSE));
    g_assert_true (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_HOME_CSFB_NOT_PREFERRED, TRUE));
    g_assert_false (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_ROAMING, FALSE));
    g_assert_true (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_ROAMING, TRUE));
    g_assert_false (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_ROAMING_CSFB_NOT_PREFERRED, FALSE));
    g_assert_true (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_ROAMING_CSFB_NOT_PREFERRED, TRUE));
    g_assert_false (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_ROAMING_SMS_ONLY, TRUE));
    g_assert_false (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_HOME_SMS_ONLY, TRUE));
    g_assert_false (mm_mtk_soc_registration_allowed (MM_MODEM_3GPP_REGISTRATION_STATE_SEARCHING, TRUE));
}

static void
test_apn (void)
{
    g_assert_true (mm_mtk_soc_apn_matches ("ims", "IMS"));
    g_assert_true (mm_mtk_soc_apn_matches ("ims", "ims.mnc001.mcc001.gprs"));
    g_assert_true (mm_mtk_soc_apn_matches ("ims", "IMS.MNC123.MCC999.GPRS"));
    g_assert_true (mm_mtk_soc_apn_matches ("ip.test", "ip.test.mnc000.mcc001.gprs"));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", NULL));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", "ims2"));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", "ip.mnc001.mcc001.gprs"));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", "ims.mnc01.mcc001.gprs"));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", "ims.mnc001.mcc000.gprs"));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", "ims.mnc001.mcc00X.gprs"));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", "ims.mnc001.mcc001.gprs.extra"));
    g_assert_false (mm_mtk_soc_apn_matches ("ims", "ims.mnc001.mcc001.gprs\n"));
}

static void
test_platform (void)
{
    const gchar *soc[] = { "mt6763-md1", NULL };
    const gchar *other[] = { "mtk_t7xx", "unknown", NULL };

    g_assert_true (mm_mt6293_matches (soc));
    g_assert_false (mm_mt6293_matches (other));
    g_assert_false (mm_mt6293_matches (NULL));
    g_assert_true (mm_mtk_gen93_ccmni_matches (0, 0));
    g_assert_true (mm_mtk_gen93_ccmni_matches (65520, 20));
    g_assert_false (mm_mtk_gen93_ccmni_matches (65521, 21));
    g_assert_false (mm_mtk_gen93_ccmni_matches (65600, 0));
    g_assert_false (mm_mtk_gen93_ccmni_matches (101, 2));
    g_assert_false (mm_mtk_gen93_ccmni_matches (G_MAXUINT, G_MAXUINT));
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);
    g_test_add_func ("/mtk-soc/platform", test_platform);
    g_test_add_func ("/mtk-soc/network/registration", test_registration);
    g_test_add_func ("/mtk-soc/network/apn", test_apn);
    return g_test_run ();
}
