/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2024 macOS Enhancement Project
 *
 * Native macOS LaunchServices Integration header
 */

#ifndef REMMINA_MACOS_LAUNCHSERVICES_H
#define REMMINA_MACOS_LAUNCHSERVICES_H

#include <glib.h>
#include <remmina/plugin.h>

G_BEGIN_DECLS

/* Plugin lifecycle functions */
gboolean remmina_macos_launchservices_plugin_init(RemminaPluginService *service);
void remmina_macos_launchservices_plugin_cleanup(void);

/* Registration functions */
gboolean remmina_macos_register_file_associations(void);
gboolean remmina_macos_register_url_schemes(void);
gboolean remmina_macos_set_default_handler(void);
gboolean remmina_macos_setup_quicklook(void);

/* URL handling functions */
gboolean remmina_macos_handle_url(const gchar *url);
RemminaFile* remmina_macos_parse_rdp_url(const gchar *url);
RemminaFile* remmina_macos_parse_vnc_url(const gchar *url);

/* Default handler management */
gboolean remmina_macos_get_default_handler(const gchar *scheme, gchar **handler_name);
gboolean remmina_macos_is_default_handler(const gchar *scheme);

G_END_DECLS

#endif /* REMMINA_MACOS_LAUNCHSERVICES_H */