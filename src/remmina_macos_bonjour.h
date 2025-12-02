/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2024 macOS Enhancement Project
 *
 * Native macOS Bonjour Service Discovery header
 */

#ifndef REMMINA_MACOS_BONJOUR_H
#define REMMINA_MACOS_BONJOUR_H

#include <glib.h>
#include <remmina/plugin.h>

G_BEGIN_DECLS

/* Service information structure */
typedef struct {
    gchar *name;
    gchar *host;
    gchar *type;
    guint16 port;
    gchar *protocol;
    gchar *full_service_name;
} RemminaBonjourService;

/* Plugin lifecycle functions */
gboolean remmina_macos_bonjour_plugin_init(RemminaPluginService *service);
void remmina_macos_bonjour_plugin_cleanup(void);

/* Service discovery functions */
gboolean remmina_macos_bonjour_start_discovery(void);
void remmina_macos_bonjour_stop_discovery(void);
GSList* remmina_macos_bonjour_get_services(void);

/* Service utility functions */
gboolean remmina_macos_bonjour_resolve_service(RemminaBonjourService *service);
void remmina_macos_bonjour_free_service(RemminaBonjourService *service);
void remmina_macos_bonjour_populate_services(void);

G_END_DECLS

#endif /* REMMINA_MACOS_BONJOUR_H */