/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2024 macOS Enhancement Project
 *
 * macOS Keychain Access plugin header
 */

#ifndef MACOS_KEYCHAIN_PLUGIN_H
#define MACOS_KEYCHAIN_PLUGIN_H

#include <glib.h>
#include <remmina/plugin.h>

G_BEGIN_DECLS

gboolean remmina_macos_keychain_plugin_init(RemminaPluginService *service);
const RemminaSecretPlugin* remmina_macos_keychain_plugin_get_secret_plugin(void);

G_END_DECLS

#endif /* MACOS_KEYCHAIN_PLUGIN_H */