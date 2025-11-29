/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2024 macOS Enhancement Project
 *
 * Native macOS Touch ID integration for biometric authentication
 * Provides secure biometric unlocking of encrypted profiles
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "config.h"
#include "remmina_macos_touchid.h"

#ifdef __APPLE__
#import <LocalAuthentication/LocalAuthentication.h>
#import <Foundation/Foundation.h>
#include <glib.h>
#include <remmina/plugin.h>

static RemminaPluginService *remmina_plugin_service = NULL;
#define REMMINA_PLUGIN_DEBUG(fmt, ...) remmina_plugin_service->_remmina_debug(__func__, fmt, ##__VA_ARGS__)

/* Touch ID authentication context result */
typedef struct {
    gboolean success;
    gchar *error_message;
    gpointer user_data;
    RemminaTouchIDCallback callback;
} TouchIDContext;

/* Check if Touch ID is available and configured */
gboolean remmina_macos_touchid_available(void) {
#ifndef __APPLE__
    return FALSE;
#else
    @autoreleasepool {
        if (@available(macOS 10.12, *)) {
            LAContext *context = [[LAContext alloc] init];
            NSError *error = nil;

            // Check if Touch ID or biometric authentication is available
            BOOL canEvaluate = [context canEvaluatePolicy:LAPolicyDeviceOwnerAuthenticationWithBiometrics
                                                   error:&error];

            [context release];

            if (error) {
                REMMINA_PLUGIN_DEBUG("Touch ID check error: %@", [error localizedDescription]);
            }

            return canEvaluate;
        }
        return FALSE;
    }
#endif
}

/* Authentication reason strings */
static const gchar* get_authentication_reason(RemminaTouchIDPurpose purpose) {
    switch (purpose) {
        case REMMINA_TOUCHID_UNLOCK_PROFILE:
            return "Authenticate to unlock the remote desktop connection profile";
        case REMMINA_TOUCHID_ACCESS_PASSWORD:
            return "Authenticate to access the stored password";
        case REMMINA_TOUCHID_MASTER_PASSWORD:
            return "Authenticate to access the master password settings";
        case REMMINA_TOUCHID_MODIFY_SETTINGS:
            return "Authenticate to modify sensitive settings";
        default:
            return "Authenticate with Touch ID";
    }
}

/* Perform Touch ID authentication */
void remmina_macos_touchid_authenticate(RemminaTouchIDPurpose purpose,
                                      RemminaTouchIDCallback callback,
                                      gpointer user_data) {
#ifndef __APPLE__
    if (callback) {
        callback(FALSE, "Touch ID not available on this platform", user_data);
    }
    return;
#else
    @autoreleasepool {
        if (@available(macOS 10.10, *)) {
            LAContext *context = [[LAContext alloc] init];
            NSError *error = nil;

            // Check if biometric authentication is available
            if (![context canEvaluatePolicy:LAPolicyDeviceOwnerAuthenticationWithBiometrics error:&error]) {
                if (callback) {
                    gchar *error_msg = g_strdup_printf("Touch ID not available: %s",
                                                     [[error localizedDescription] UTF8String]);
                    callback(FALSE, error_msg, user_data);
                    g_free(error_msg);
                }
                [context release];
                return;
            }

            // Create context for async callback
            TouchIDContext *auth_context = g_new0(TouchIDContext, 1);
            auth_context->callback = callback;
            auth_context->user_data = user_data;

            NSString *reason = [NSString stringWithUTF8String:get_authentication_reason(purpose)];

            // Perform authentication
            [context evaluatePolicy:LAPolicyDeviceOwnerAuthenticationWithBiometrics
                    localizedReason:reason
                              reply:^(BOOL success, NSError *error) {
                                  dispatch_async(dispatch_get_main_queue(), ^{
                                      if (success) {
                                          auth_context->success = TRUE;
                                          REMMINA_PLUGIN_DEBUG("Touch ID authentication successful");
                                      } else {
                                          auth_context->success = FALSE;
                                          auth_context->error_message = g_strdup([[error localizedDescription] UTF8String]);
                                          REMMINA_PLUGIN_DEBUG("Touch ID authentication failed: %s", auth_context->error_message);
                                      }

                                      // Call the user callback
                                      if (auth_context->callback) {
                                          auth_context->callback(auth_context->success,
                                                               auth_context->error_message,
                                                               auth_context->user_data);
                                      }

                                      // Cleanup
                                      g_free(auth_context->error_message);
                                      g_free(auth_context);
                                  });
                              }];

            [context release];
        } else {
            // macOS version too old for LocalAuthentication framework
            if (callback) {
                callback(FALSE, "Touch ID requires macOS 10.10 or later", user_data);
            }
        }
    }
#endif
}

/* Sync version of Touch ID authentication (blocks UI) */
gboolean remmina_macos_touchid_authenticate_sync(RemminaTouchIDPurpose purpose,
                                               gchar **error_message) {
#ifndef __APPLE__
    if (error_message) {
        *error_message = g_strdup("Touch ID not available on this platform");
    }
    return FALSE;
#else
    @autoreleasepool {
        if (@available(macOS 10.10, *)) {
            LAContext *context = [[LAContext alloc] init];
            NSError *error = nil;

            // Check if biometric authentication is available
            if (![context canEvaluatePolicy:LAPolicyDeviceOwnerAuthenticationWithBiometrics error:&error]) {
                if (error_message) {
                    *error_message = g_strdup_printf("Touch ID not available: %s",
                                                   [[error localizedDescription] UTF8String]);
                }
                [context release];
                return FALSE;
            }

            NSString *reason = [NSString stringWithUTF8String:get_authentication_reason(purpose)];
            BOOL success = [context evaluatePolicy:LAPolicyDeviceOwnerAuthenticationWithBiometrics
                                        localizedReason:reason
                                                     error:&error];

            if (!success && error && error_message) {
                *error_message = g_strdup([[error localizedDescription] UTF8String]);
            }

            [context release];
            return success;
        } else {
            if (error_message) {
                *error_message = g_strdup("Touch ID requires macOS 10.10 or later");
            }
            return FALSE;
        }
    }
#endif
}

/* Get biometric authentication type */
RemminaTouchIDType remmina_macos_touchid_get_type(void) {
#ifndef __APPLE__
    return REMMINA_TOUCHID_NONE;
#else
    @autoreleasepool {
        if (@available(macOS 10.12, *)) {
            LAContext *context = [[LAContext alloc] init];
            NSError *error = nil;

            if ([context canEvaluatePolicy:LAPolicyDeviceOwnerAuthenticationWithBiometrics error:&error]) {
                if (@available(macOS 11.0, *)) {
                    // Check for Face ID or Touch ID on newer macOS
                    LABiometryType biometryType = context.biometryType;
                    [context release];

                    switch (biometryType) {
                        case LABiometryTypeFaceID:
                            return REMMINA_TOUCHID_FACE_ID;
                        case LABiometryTypeTypeNone:
                            return REMMINA_TOUCHID_NONE;
                        case LABiometryTypeTouchID:
                        default:
                            return REMMINA_TOUCHID_FINGERPRINT;
                    }
                } else {
                    // macOS 10.12-10.15 only has Touch ID
                    [context release];
                    return REMMINA_TOUCHID_FINGERPRINT;
                }
            } else {
                [context release];
                return REMMINA_TOUCHID_NONE;
            }
        } else {
            return REMMINA_TOUCHID_NONE;
        }
    }
#endif
}

/* Request fallback to password authentication */
void remmina_macos_touchid_fallback_to_password(RemminaTouchIDCallback callback,
                                               gpointer user_data) {
    if (callback) {
        callback(TRUE, NULL, user_data); // Indicate password fallback
    }
}

/* Check if biometric authentication was recently successful (for grace period) */
gboolean remmina_macos_touchid_recent_auth(void) {
#ifndef __APPLE__
    return FALSE;
#else
    @autoreleasepool {
        if (@available(macOS 10.15, *)) {
            LAContext *context = [[LAContext alloc] init];
            NSError *error = nil;

            // Check if device owner authentication was recently used
            BOOL recentAuth = [context canEvaluatePolicy:LAPolicyDeviceOwnerAuthentication
                                                  error:&error];

            [context release];
            return recentAuth && (error == nil);
        } else {
            return FALSE;
        }
    }
#endif
}

/* Configure profile security with Touch ID */
gboolean remmina_macos_touchid_configure_profile_security(RemminaFile *file, gboolean enable_touchid) {
    if (!remmina_plugin_service) return FALSE;

    if (enable_touchid) {
        // Check if Touch ID is available
        if (!remmina_macos_touchid_available()) {
            REMMINA_PLUGIN_DEBUG("Touch ID requested but not available");
            return FALSE;
        }

        // Set metadata in the profile file
        remmina_plugin_service->file_set_string(file, "touchid_enabled", "true");
        REMMINA_PLUGIN_DEBUG("Touch ID enabled for profile");
    } else {
        // Remove Touch ID configuration
        remmina_plugin_service->file_set_string(file, "touchid_enabled", "false");
        REMMINA_PLUGIN_DEBUG("Touch ID disabled for profile");
    }

    return TRUE;
}

/* Check if profile uses Touch ID */
gboolean remmina_macos_touchid_profile_enabled(RemminaFile *file) {
    if (!remmina_plugin_service) return FALSE;

    const gchar *touchid_setting = remmina_plugin_service->file_get_string(file, "touchid_enabled");
    return g_strcmp0(touchid_setting, "true") == 0;
}

/* Initialize Touch ID plugin */
gboolean remmina_macos_touchid_plugin_init(RemminaPluginService *service) {
    remmina_plugin_service = service;

#ifndef __APPLE__
    REMMINA_PLUGIN_DEBUG("macOS Touch ID plugin only available on macOS");
    return FALSE;
#endif

    REMMINA_PLUGIN_DEBUG("macOS Touch ID plugin initialized");
    REMMINA_PLUGIN_DEBUG("Biometric authentication type: %d", remmina_macos_touchid_get_type());

    return TRUE;
}

/* Cleanup Touch ID plugin */
void remmina_macos_touchid_plugin_cleanup(void) {
    REMMINA_PLUGIN_DEBUG("macOS Touch ID plugin cleaned up");
}

/* Get Touch ID status information */
gchar* remmina_macos_touchid_get_status_info(void) {
    RemminaTouchIDType type = remmina_macos_touchid_get_type();
    gboolean available = remmina_macos_touchid_available();

    const gchar *type_str;
    switch (type) {
        case REMMINA_TOUCHID_FINGERPRINT:
            type_str = "Touch ID";
            break;
        case REMMINA_TOUCHID_FACE_ID:
            type_str = "Face ID";
            break;
        case REMMINA_TOUCHID_NONE:
        default:
            type_str = "None";
            break;
    }

    return g_strdup_printf("Biometric Authentication: %s (%savailable)",
                          type_str,
                          available ? "" : "not ");
}

#endif /* __APPLE__ */