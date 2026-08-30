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

/* A protected connection file is read once and never mapped or streamed. */
#define REMMINA_RDPW_MAX_SIZE (1024 * 1024)

typedef enum {
	/* No ARM resource provider: an ordinary connection file. */
	REMMINA_RDPW_GENERIC = 0,
	/* ARM resource provider and a gateway host: an AVD connection file. */
	REMMINA_RDPW_AVD,
	/* ARM resource provider without a gateway host: unusable. */
	REMMINA_RDPW_AVD_WITHOUT_GATEWAY
} RemminaRdpwKind;

gchar *remmina_rdpw_read_file(const gchar *path, gsize *length, GError **error);
gchar *remmina_rdpw_to_utf8(const gchar *contents, gsize length);
gchar **remmina_rdpw_split_lines(const gchar *utf8);
RemminaRdpwKind remmina_rdpw_classify(const gchar *utf8);
gchar *remmina_rdpw_filter_native_settings(const gchar *utf8, gsize *filtered_length);

G_END_DECLS
