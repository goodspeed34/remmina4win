/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2024 macOS Enhancement Project
 *
 * Native macOS Status Item (System Tray) header
 */

#ifndef REMMINA_MACOS_STATUSITEM_H
#define REMMINA_MACOS_STATUSITEM_H

#include <glib.h>
#include <gtk/gtk.h>
#include <remmina/plugin.h>

G_BEGIN_DECLS

gboolean remmina_macos_statusitem_init(RemminaPluginService *service, GdkPixbuf *icon);
void remmina_macos_statusitem_set_visible(gboolean visible);
void remmina_macos_statusitem_set_icon(GdkPixbuf *icon);
void remmina_macos_statusitem_cleanup(void);

G_END_DECLS

#endif /* REMMINA_MACOS_STATUSITEM_H */