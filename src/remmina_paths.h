/*
 * Remmina - The GTK+ Remote Desktop Client
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 */

#pragma once

#include "config.h"
#include <glib.h>
#include <string.h>

static inline gchar *remmina_get_runtime_path(const gchar *path)
{
#ifdef G_OS_WIN32
	const gsize prefix_len = strlen(REMMINA_INSTALL_PREFIX);
	if (g_str_has_prefix(path, REMMINA_INSTALL_PREFIX) && G_IS_DIR_SEPARATOR(path[prefix_len])) {
		g_autofree gchar *prefix = g_win32_get_package_installation_directory_of_module(NULL);
		if (prefix)
			return g_build_filename(prefix, path + prefix_len + 1, NULL);
	}
#endif
	return g_strdup(path);
}
