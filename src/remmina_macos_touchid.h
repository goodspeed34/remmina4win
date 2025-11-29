/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2024 macOS Enhancement Project
 *
 * Native macOS Touch ID integration header
 */

#ifndef REMMINA_MACOS_TOUCHID_H
#define REMMINA_MACOS_TOUCHID_H

#include <glib.h>
#include <remmina/plugin.h>

G_BEGIN_DECLS

/* Touch ID authentication purposes */
typedef enum {
    REMMINA_TOUCHID_UNLOCK_PROFILE,
    REMMINA_TOUCHID_ACCESS_PASSWORD,
    REMMINA_TOUCHID_MASTER_PASSWORD,
    REMMINA_TOUCHID_MODIFY_SETTINGS,
    REMMINA_TOUCHID_CUSTOM
} RemminaTouchIDPurpose;

/* Biometric authentication types */
typedef enum {
    REMMINA_TOUCHID_NONE,
    REMMINA_TOUCHID_FINGERPRINT,  // Touch ID
    REMMINA_TOUCHID_FACE_ID      // Face ID (newer Macs)
} RemminaTouchIDType;

/* Callback type for authentication results */
typedef void (*RemminaTouchIDCallback)(gboolean success, const gchar *error_message, gpointer user_data);

/* Plugin lifecycle */
gboolean remmina_macos_touchid_plugin_init(RemminaPluginService *service);
void remmina_macos_touchid_plugin_cleanup(void);

/* Authentication functions */
gboolean remmina_macos_touchid_available(void);
void remmina_macos_touchid_authenticate(RemminaTouchIDPurpose purpose,
                                      RemminaTouchIDCallback callback,
                                      gpointer user_data);
gboolean remmina_macos_touchid_authenticate_sync(RemminaTouchIDPurpose purpose,
                                               gchar **error_message);

/* Configuration and status */
RemminaTouchIDType remmina_macos_touchid_get_type(void);
gboolean remmina_macos_touchid_recent_auth(void);
gchar* remmina_macos_touchid_get_status_info(void);

/* Profile management */
gboolean remmina_macos_touchid_configure_profile_security(RemminaFile *file, gboolean enable_touchid);
gboolean remmina_macos_touchid_profile_enabled(RemminaFile *file);

/* Fallback methods */
void remmina_macos_touchid_fallback_to_password(RemminaTouchIDCallback callback,
                                               gpointer user_data);

G_END_DECLS

#endif /* REMMINA_MACOS_TOUCHID_H */