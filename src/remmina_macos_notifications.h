/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2024 macOS Enhancement Project
 *
 * Native macOS Notifications header
 */

#ifndef REMMINA_MACOS_NOTIFICATIONS_H
#define REMMINA_MACOS_NOTIFICATIONS_H

#include <glib.h>
#include <remmina/plugin.h>

G_BEGIN_DECLS

/* Notification types */
typedef enum {
    REMMINA_NOTIFICATION_INFO,
    REMMINA_NOTIFICATION_WARNING,
    REMMINA_NOTIFICATION_ERROR,
    REMMINA_NOTIFICATION_SUCCESS
} RemminaNotificationType;

/* Notification icons */
typedef enum {
    REMMINA_ICON_NONE,
    REMMINA_ICON_NETWORK,
    REMMINA_ICON_COMPUTER,
    REMMINA_ICON_SERVER,
    REMMINA_ICON_SECURITY,
    REMMINA_ICON_CONNECTED,
    REMMINA_ICON_DISCONNECTED,
    REMMINA_ICON_REMOTINA
} RemminaNotificationIcon;

/* Callback type for action notifications */
typedef void (*RemminaNotificationCallback)(const gchar *action_id, gpointer user_data);

/* Plugin lifecycle functions */
gboolean remmina_macos_notifications_plugin_init(RemminaPluginService *service);
void remmina_macos_notifications_plugin_cleanup(void);

/* Basic notification functions */
gboolean remmina_macos_show_notification(const gchar *title,
                                       const gchar *body,
                                       RemminaNotificationType type,
                                       RemminaNotificationIcon icon,
                                       const gchar *subtitle);

/* Notification with actions */
gboolean remmina_macos_show_notification_with_actions(const gchar *title,
                                                    const gchar *body,
                                                    RemminaNotificationType type,
                                                    RemminaNotificationIcon icon,
                                                    const gchar **actions,
                                                    gint action_count,
                                                    RemminaNotificationCallback callback,
                                                    gpointer user_data);

/* Persistent notifications */
gboolean remmina_macos_show_persistent_notification(const gchar *title,
                                                  const gchar *body,
                                                  RemminaNotificationType type,
                                                  RemminaNotificationIcon icon,
                                                  const gchar *notification_id);

gboolean remmina_macos_dismiss_notification(const gchar *notification_id);

/* Notification management */
gboolean remmina_macos_notifications_enabled(void);
gboolean remmina_macos_request_notification_permissions(void);

G_END_DECLS

#endif /* REMMINA_MACOS_NOTIFICATIONS_H */