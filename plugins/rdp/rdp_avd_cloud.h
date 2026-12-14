/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2026 Stephen Trotter
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301, USA.
 *
 *  In addition, as a special exception, the copyright holders give
 *  permission to link the code of portions of this program with the
 *  OpenSSL library under certain conditions as described in each
 *  individual source file, and distribute linked combinations
 *  including the two.
 *  You must obey the GNU General Public License in all respects
 *  for all of the code used other than OpenSSL. *  If you modify
 *  file(s) with this exception, you may extend this exception to your
 *  version of the file(s), but you are not obligated to do so. *  If you
 *  do not wish to do so, delete this exception statement from your
 *  version. *  If you delete this exception statement from all source
 *  files in the program, then also delete it here.
 *
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/*
 * The public OAuth constants of the Azure clouds whose Azure Virtual Desktop
 * gateways this client authenticates to: gateway_suffix is the public gateway
 * namespace that identifies the cloud, and authority, scope and
 * redirect_format are the values FreeRDP's AVD token path reads from
 * FreeRDP_GatewayAzureActiveDirectory, FreeRDP_GatewayAvdScope and
 * FreeRDP_GatewayAvdAccessAadFormat. Nothing here comes from a profile.
 *
 * redirect_format is a winpr_asprintf() format string that is passed the
 * authority and the tenant, in that order; keep every entry a literal using
 * at most those two %s conversions, in that order, and no other conversion,
 * so that no setting can reach a format argument.
 */
typedef struct {
	const char *	gateway_suffix;
	const char *	authority;
	const char *	scope;
	const char *	redirect_format;
} RemminaAvdCloud;

/* FreeRDP's default redirect format, accepted in every cloud. */
#define REMMINA_AVD_REDIRECT_DYNAMIC "https%%3A%%2F%%2F%s%%2F%s%%2Foauth2%%2Fnativeclient"

/*
 * Every supported cloud. The first entry is the commercial cloud FreeRDP
 * defaults to and has no gateway suffix of its own: it is what a profile gets
 * when no other cloud claims its gateway host.
 */
static inline const RemminaAvdCloud *remmina_avd_clouds(gsize *count)
{
	static const RemminaAvdCloud clouds[] = {
		{
			NULL,
			"login.microsoftonline.com",
			"https%3A%2F%2Fwww.wvd.microsoft.com%2F.default%20openid%20profile%20offline_access",
			REMMINA_AVD_REDIRECT_DYNAMIC
		},
		{
			".wvd.azure.us",
			"login.microsoftonline.us",
			"https%3A%2F%2Fwww.wvd.azure.us%2F.default%20openid%20profile%20offline_access",
			"https%%3A%%2F%%2Flogin.microsoftonline.com%%2Fcommon%%2Foauth2%%2Fnativeclient"
		},
		{
			".wvd.microsoft.com",
			"login.microsoftonline.com",
			"https%3A%2F%2Fwww.wvd.microsoft.com%2F.default%20openid%20profile%20offline_access",
			REMMINA_AVD_REDIRECT_DYNAMIC
		}
	};

	if (count)
		*count = G_N_ELEMENTS(clouds);
	return clouds;
}

/* The commercial cloud, which FreeRDP configures a fresh rdpSettings with. */
static inline const RemminaAvdCloud *remmina_avd_default_cloud(void)
{
	return remmina_avd_clouds(NULL);
}

/* The cloud whose public gateway namespace holds host, or NULL. */
static inline const RemminaAvdCloud *remmina_avd_cloud_for_gateway(const char *host)
{
	gsize count = 0;
	const RemminaAvdCloud *clouds = remmina_avd_clouds(&count);

	if (!host)
		return NULL;
	gchar *lower = g_ascii_strdown(host, -1);
	/* A gateway host is a bare DNS name; reject anything else before matching. */
	for (const gchar *c = lower; *c; c++)
		if (!g_ascii_isalnum(*c) && *c != '.' && *c != '-') {
			g_free(lower);
			return NULL;
		}
	const RemminaAvdCloud *match = NULL;
	for (gsize i = 0; i < count; i++)
		if (clouds[i].gateway_suffix && g_str_has_suffix(lower, clouds[i].gateway_suffix)) {
			match = &clouds[i];
			break;
		}
	g_free(lower);
	return match;
}

/* The cloud served by an OAuth authority, or NULL. Authorities are host
 * names, so they are compared without regard to case. */
static inline const RemminaAvdCloud *remmina_avd_cloud_for_authority(const char *authority)
{
	gsize count = 0;
	const RemminaAvdCloud *clouds = remmina_avd_clouds(&count);

	if (!authority)
		return NULL;
	for (gsize i = 0; i < count; i++)
		if (g_ascii_strcasecmp(authority, clouds[i].authority) == 0)
			return &clouds[i];
	return NULL;
}

G_END_DECLS
