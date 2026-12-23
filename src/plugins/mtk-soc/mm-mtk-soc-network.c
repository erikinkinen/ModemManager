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

#include <string.h>

#include "mm-modem-mtk-soc.h"

gboolean
mm_mtk_soc_apn_valid (const gchar *apn)
{
    /* The APN is interpolated into a quoted Gen93 AT field. */
    return apn && g_regex_match_simple ("\\A[a-zA-Z0-9][a-zA-Z0-9.-]{0,98}\\z", apn, 0, 0);
}

gboolean
mm_mtk_soc_registration_allowed (MMModem3gppRegistrationState state,
                                gboolean                    allow_roaming)
{
    switch (state) {
    case MM_MODEM_3GPP_REGISTRATION_STATE_HOME:
    case MM_MODEM_3GPP_REGISTRATION_STATE_HOME_CSFB_NOT_PREFERRED:
        return TRUE;
    case MM_MODEM_3GPP_REGISTRATION_STATE_ROAMING:
    case MM_MODEM_3GPP_REGISTRATION_STATE_ROAMING_CSFB_NOT_PREFERRED:
        return allow_roaming;
    case MM_MODEM_3GPP_REGISTRATION_STATE_IDLE:
    case MM_MODEM_3GPP_REGISTRATION_STATE_SEARCHING:
    case MM_MODEM_3GPP_REGISTRATION_STATE_DENIED:
    case MM_MODEM_3GPP_REGISTRATION_STATE_UNKNOWN:
    case MM_MODEM_3GPP_REGISTRATION_STATE_HOME_SMS_ONLY:
    case MM_MODEM_3GPP_REGISTRATION_STATE_ROAMING_SMS_ONLY:
    case MM_MODEM_3GPP_REGISTRATION_STATE_ATTACHED_RLOS:
    case MM_MODEM_3GPP_REGISTRATION_STATE_EMERGENCY_ONLY:
    default:
        return FALSE;
    }
}

gboolean
mm_mtk_soc_apn_matches (const gchar *requested,
                       const gchar *reported)
{
    gsize len;

    if (!requested || !*requested || !reported)
        return FALSE;
    len = strlen (requested);
    if (g_ascii_strncasecmp (requested, reported, len))
        return FALSE;

    /* With home routing, a visited network can report the home operator's
     * APN suffix. Require a complete operator identifier if present. */
    return !reported[len] ||
           g_regex_match_simple ("\\A\\.mnc[0-9]{3}\\.mcc(?!000)[0-9]{3}\\.gprs\\z",
                                 reported + len, G_REGEX_CASELESS, 0);
}
