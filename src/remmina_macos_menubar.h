/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2024 macOS Enhancement Project
 *
 * Native macOS Menu Bar Integration header
 */

#ifndef REMMINA_MACOS_MENUBAR_H
#define REMMINA_MACOS_MENUBAR_H

#include <glib.h>
#include <remmina/plugin.h>

G_BEGIN_DECLS

/* Menu setup and management */
gboolean remmina_macos_menubar_setup(RemminaPluginService *service);
void remmina_macos_menubar_cleanup(void);
gboolean remmina_macos_menubar_is_available(void);

/* Menu item manipulation */
void remmina_macos_menubar_enable_item(const gchar *menu_path, gboolean enabled);
void remmina_macos_menubar_set_item_text(const gchar *menu_path, const gchar *text);
void remmina_macos_menubar_set_shortcut(const gchar *menu_path, const gchar *key, guint modifiers);

G_END_DECLS

#endif /* REMMINA_MACOS_MENUBAR_H */