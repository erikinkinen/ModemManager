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

#include <libmm-glib.h>

static void
test_pcscf (void)
{
    const gchar *proxies[] = { "2001:db8::3", "2001:db8::2", NULL };
    const gchar *dns[] = { "2001:db8::1", NULL };
    g_autoptr(MMBearerIpConfig) config = mm_bearer_ip_config_new ();
    g_autoptr(MMBearerIpConfig) other = NULL;
    g_autoptr(GVariant) dict = NULL;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) wire = NULL;

    mm_bearer_ip_config_set_method (config, MM_BEARER_IP_METHOD_DHCP);
    mm_bearer_ip_config_set_dns (config, dns);
    mm_bearer_ip_config_set_pcscf (config, proxies);
    dict = mm_bearer_ip_config_get_dictionary (config);
    mm_bearer_ip_config_set_pcscf (config, NULL);
    g_assert_null (mm_bearer_ip_config_get_pcscf (config));
    g_assert_true (g_variant_lookup (dict, "pcscf", "^as", &wire));
    g_assert_nonnull (wire);
    g_assert_cmpstr (wire[0], ==, proxies[0]);
    g_assert_cmpstr (wire[1], ==, proxies[1]);
    g_assert_null (wire[2]);

    other = mm_bearer_ip_config_new_from_dictionary (dict, &error);
    g_assert_no_error (error);
    g_clear_pointer (&dict, g_variant_unref);
    g_assert_nonnull (mm_bearer_ip_config_get_pcscf (other));
    g_assert_cmpstr (mm_bearer_ip_config_get_pcscf (other)[0], ==, proxies[0]);
    g_assert_cmpstr (mm_bearer_ip_config_get_pcscf (other)[1], ==, proxies[1]);
    g_assert_null (mm_bearer_ip_config_get_pcscf (other)[2]);
    g_assert_nonnull (mm_bearer_ip_config_get_dns (other));
    g_assert_cmpstr (mm_bearer_ip_config_get_dns (other)[0], ==, dns[0]);
    g_assert_null (mm_bearer_ip_config_get_dns (other)[1]);

    dict = mm_bearer_ip_config_get_dictionary (config);
    g_assert_null (g_variant_lookup_value (dict, "pcscf", NULL));
}

static void
test_pcscf_optional (void)
{
    const gchar *cases[] = { "{'method': <uint32 2>}",
                             "{'method': <uint32 2>, 'pcscf': <@as []>}",
                             "{'method': <uint32 2>, 'pcscf': <'invalid'>}" };
    guint i;

    for (i = 0; i < G_N_ELEMENTS (cases); i++) {
        g_autoptr(GVariant) dict = g_variant_parse (G_VARIANT_TYPE_VARDICT, cases[i], NULL, NULL, NULL);
        g_autoptr(MMBearerIpConfig) config = NULL;
        g_autoptr(GError) error = NULL;

        config = mm_bearer_ip_config_new_from_dictionary (dict, &error);
        g_assert_no_error (error);
        g_assert_nonnull (config);
        g_assert_null (mm_bearer_ip_config_get_pcscf (config));
    }
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);
    g_test_add_func ("/MM/bearer-ip-config/pcscf", test_pcscf);
    g_test_add_func ("/MM/bearer-ip-config/pcscf/optional", test_pcscf_optional);
    return g_test_run ();
}
