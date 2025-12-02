/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2024 macOS Enhancement Project
 *
 * macOS Keychain Access plugin for secure credential storage
 * Native macOS Keychain Integration
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "config.h"
#include "macos_keychain_plugin.h"
#include <gtk/gtk.h>
#include <glib.h>
#include <glib/gi18n-lib.h>
#include <remmina/plugin.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <CoreFoundation/CFString.h>
#endif

static RemminaPluginService *remmina_plugin_service = NULL;
#define REMMINA_PLUGIN_DEBUG(fmt, ...) remmina_plugin_service->_remmina_debug(__func__, fmt, ##__VA_ARGS__)

/* Convert GString to CFString for macOS APIs */
static CFStringRef gstring_to_cfstring(const gchar* str) {
    return CFStringCreateWithCString(kCFAllocatorDefault, str, kCFStringEncodingUTF8);
}

/* Convert CFString to GString from macOS APIs */
static gchar* cfstring_to_gstring(CFStringRef cfstr) {
    if (cfstr == NULL) return NULL;
    
    CFIndex length = CFStringGetLength(cfstr);
    CFIndex maxSize = CFStringGetMaximumSizeForEncoding(length, kCFStringEncodingUTF8) + 1;
    gchar* buffer = (gchar*)malloc(maxSize);
    
    if (CFStringGetCString(cfstr, buffer, maxSize, kCFStringEncodingUTF8)) {
        return buffer;
    }
    
    free(buffer);
    return NULL;
}

/* Store password in macOS Keychain */
static gboolean remmina_macos_keychain_set_password(const gchar* server, const gchar* username, const gchar* password, const gchar* domain) {
#ifdef __APPLE__
    OSStatus status;
    SecKeychainItemRef item = NULL;
    
    CFStringRef cfServer = gstring_to_cfstring(server);
    CFStringRef cfUsername = gstring_to_cfstring(username);
    CFStringRef cfPassword = gstring_to_cfstring(password);
    CFStringRef cfDomain = domain ? gstring_to_cfstring(domain) : NULL;
    
    // Try to find existing item first
    status = SecKeychainFindInternetPassword(
        NULL,                           // keychain or NULL for default
        cfServer != NULL ? CFStringGetLength(cfServer) : 0,
        cfServer,
        cfDomain != NULL ? CFStringGetLength(cfDomain) : 0,
        cfDomain,
        cfUsername != NULL ? CFStringGetLength(cfUsername) : 0,
        cfUsername,
        0,                              // path length
        NULL,                           // path
        0,                              // port
        kSecProtocolTypeAny,
        kSecAuthenticationTypeAny,
        NULL,                           // passwordLength
        NULL,                           // passwordData
        &item
    );
    
    if (status == errSecItemNotFound) {
        // Create new item
        status = SecKeychainAddInternetPassword(
            NULL,
            cfServer != NULL ? CFStringGetLength(cfServer) : 0,
            cfServer,
            cfDomain != NULL ? CFStringGetLength(cfDomain) : 0,
            cfDomain,
            cfUsername != NULL ? CFStringGetLength(cfUsername) : 0,
            cfUsername,
            0,
            NULL,
            0,
            kSecProtocolTypeAny,
            kSecAuthenticationTypeAny,
            cfPassword != NULL ? CFStringGetLength(cfPassword) : 0,
            cfPassword,
            NULL
        );
    } else if (status == errSecSuccess) {
        // Update existing item
        status = SecKeychainItemModifyAttributesAndData(
            item,
            NULL,
            cfPassword != NULL ? CFStringGetLength(cfPassword) : 0,
            cfPassword
        );
    }
    
    // Cleanup
    if (cfServer) CFRelease(cfServer);
    if (cfUsername) CFRelease(cfUsername);
    if (cfPassword) CFRelease(cfPassword);
    if (cfDomain) CFRelease(cfDomain);
    if (item) CFRelease(item);
    
    REMMINA_PLUGIN_DEBUG("Keychain store operation status: %d", status);
    return status == errSecSuccess;
#else
    return FALSE;
#endif
}

/* Retrieve password from macOS Keychain */
static gchar* remmina_macos_keychain_get_password(const gchar* server, const gchar* username, const gchar* domain) {
#ifdef __APPLE__
    OSStatus status;
    UInt32 passwordLength = 0;
    void* passwordData = NULL;
    gchar* result = NULL;
    
    CFStringRef cfServer = gstring_to_cfstring(server);
    CFStringRef cfUsername = gstring_to_cfstring(username);
    CFStringRef cfDomain = domain ? gstring_to_cfstring(domain) : NULL;
    
    status = SecKeychainFindInternetPassword(
        NULL,
        cfServer != NULL ? CFStringGetLength(cfServer) : 0,
        cfServer,
        cfDomain != NULL ? CFStringGetLength(cfDomain) : 0,
        cfDomain,
        cfUsername != NULL ? CFStringGetLength(cfUsername) : 0,
        cfUsername,
        0,
        NULL,
        0,
        kSecProtocolTypeAny,
        kSecAuthenticationTypeAny,
        &passwordLength,
        &passwordData,
        NULL
    );
    
    if (status == errSecSuccess && passwordData && passwordLength > 0) {
        // Convert to null-terminated string
        result = g_malloc(passwordLength + 1);
        memcpy(result, passwordData, passwordLength);
        result[passwordLength] = '\0';
        
        // Secure memory cleanup
        SecKeychainItemFreeContent(NULL, passwordData);
    }
    
    // Cleanup
    if (cfServer) CFRelease(cfServer);
    if (cfUsername) CFRelease(cfUsername);
    if (cfDomain) CFRelease(cfDomain);
    
    REMMINA_PLUGIN_DEBUG("Keychain retrieve operation status: %d", status);
    return result;
#else
    return NULL;
#endif
}

/* Delete password from macOS Keychain */
static gboolean remmina_macos_keychain_delete_password(const gchar* server, const gchar* username, const gchar* domain) {
#ifdef __APPLE__
    OSStatus status;
    SecKeychainItemRef item = NULL;
    
    CFStringRef cfServer = gstring_to_cfstring(server);
    CFStringRef cfUsername = gstring_to_cfstring(username);
    CFStringRef cfDomain = domain ? gstring_to_cfstring(domain) : NULL;
    
    status = SecKeychainFindInternetPassword(
        NULL,
        cfServer != NULL ? CFStringGetLength(cfServer) : 0,
        cfServer,
        cfDomain != NULL ? CFStringGetLength(cfDomain) : 0,
        cfDomain,
        cfUsername != NULL ? CFStringGetLength(cfUsername) : 0,
        cfUsername,
        0,
        NULL,
        0,
        kSecProtocolTypeAny,
        kSecAuthenticationTypeAny,
        NULL,
        NULL,
        &item
    );
    
    if (status == errSecSuccess && item) {
        status = SecKeychainItemDelete(item);
        CFRelease(item);
    }
    
    // Cleanup
    if (cfServer) CFRelease(cfServer);
    if (cfUsername) CFRelease(cfUsername);
    if (cfDomain) CFRelease(cfDomain);
    
    REMMINA_PLUGIN_DEBUG("Keychain delete operation status: %d", status);
    return status == errSecSuccess || status == errSecItemNotFound;
#else
    return FALSE;
#endif
}

/* Plugin entry functions */
static RemminaSecretPlugin remmina_macos_keychain_plugin = {
    .set_password = remmina_macos_keychain_set_password,
    .get_password = remmina_macos_keychain_get_password,
    .delete_password = remmina_macos_keychain_delete_password,
};

gboolean remmina_macos_keychain_plugin_init(RemminaPluginService *service) {
    remmina_plugin_service = service;
    
#ifndef __APPLE__
    REMMINA_PLUGIN_DEBUG("macOS Keychain plugin only available on macOS");
    return FALSE;
#endif
    
    REMMINA_PLUGIN_DEBUG("macOS Keychain plugin initialized");
    return TRUE;
}

const RemminaSecretPlugin* remmina_macos_keychain_plugin_get_secret_plugin(void) {
    return &remmina_macos_keychain_plugin;
}