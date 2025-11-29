/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2024 macOS Enhancement Project
 *
 * Native macOS Spotlight Integration header
 */

#ifndef REMMINA_MACOS_SPOTLIGHT_H
#define REMMINA_MACOS_SPOTLIGHT_H

#include <glib.h>
#include <remmina/plugin.h>

G_BEGIN_DECLS

/* Plugin lifecycle functions */
gboolean remmina_macos_spotlight_plugin_init(RemminaPluginService *service);
void remmina_macos_spotlight_plugin_cleanup(void);

/* Profile indexing functions */
gboolean remmina_macos_spotlight_index_all_profiles(void);
gboolean remmina_macos_spotlight_index_profile(RemminaFile *file);
gboolean remmina_macos_spotlight_remove_profile(const gchar *profile_name);
void remmina_macos_spotlight_reindex_all(void);

/* Search result handling */
gboolean remmina_macos_spotlight_handle_search_result(const gchar *profile_identifier);

/* Management functions */
gboolean remmina_macos_spotlight_clear_all(void);
gboolean remmina_macos_spotlight_is_available(void);

G_END_DECLS

#endif /* REMMINA_MACOS_SPOTLIGHT_H */