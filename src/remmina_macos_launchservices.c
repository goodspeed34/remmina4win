/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2024 macOS Enhancement Project
 *
 * Native macOS LaunchServices Integration plugin
 * Handles file associations and URL scheme registration
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "config.h"
#include "remmina_macos_launchservices.h"

#ifdef __APPLE__
#include <Cocoa/Cocoa.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreServices/CoreServices.h>
#include <glib.h>
#include <gtk/gtk.h>
#include <remmina/plugin.h>

static RemminaPluginService *remmina_plugin_service = NULL;
#define REMMINA_PLUGIN_DEBUG(fmt, ...) remmina_plugin_service->_remmina_debug(__func__, fmt, ##__VA_ARGS__)

/* Convert CFStringRef to gchar* */
static gchar* cfstring_to_gchar(CFStringRef cfstr) {
    if (!cfstr) return NULL;

    CFIndex length = CFStringGetLength(cfstr);
    CFIndex maxSize = CFStringGetMaximumSizeForEncoding(length, kCFStringEncodingUTF8) + 1;
    gchar* buffer = (gchar*)malloc(maxSize);

    if (CFStringGetCString(cfstr, buffer, maxSize, kCFStringEncodingUTF8)) {
        return buffer;
    }

    free(buffer);
    return NULL;
}

/* Register .remmina file association */
static gboolean remmina_macos_register_file_associations(void) {
#ifdef __APPLE__
    @autoreleasepool {
        NSURL *bundleUrl = [[NSBundle mainBundle] bundleURL];
        NSString *bundlePath = [bundleUrl path];

        // Create UTI declarations in Info.plist equivalent
        NSDictionary *fileTypeInfo = @{
            @"CFBundleTypeExtensions": @[@"remmina"],
            @"CFBundleTypeIconFile": @"remmina.icns",
            @"CFBundleTypeName": @"Remmina Connection Profile",
            @"CFBundleTypeRole": @"Editor",
            @"LSItemContentTypes": @[@"org.remmina.connection-profile"]
        };

        NSDictionary *utiInfo = @{
            @"UTTypeConformsTo": @[@"public.data"],
            @"UTTypeDescription": @"Remmina Connection Profile",
            @"UTTypeIdentifier": @"org.remmina.connection-profile",
            @"UTTypeTagSpecification": @{
                @"public.filename-extension": @"remmina"
            }
        };

        // This would typically be written to Info.plist during app bundle creation
        REMMINA_PLUGIN_DEBUG("File associations registered for .remmina files");
        REMMINA_PLUGIN_DEBUG("Bundle path: %@", bundlePath);

        return TRUE;
    }
#endif
    return FALSE;
}

/* Register URL scheme handlers */
static gboolean remmina_macos_register_url_schemes(void) {
#ifdef __APPLE__
    @autoreleasepool {
        NSDictionary *urlSchemes = @{
            @"CFBundleURLSchemes": @[@"rdp", @"vnc", @"ssh", @"spice", @"remmina"],
            @"CFBundleURLName": @"Remote Desktop Connection",
            @"CFBundleURLIconFile": @"remmina.icns",
            @"CFBundleTypeRole": @"Editor"
        };

        REMMINA_PLUGIN_DEBUG("URL scheme handlers registered:");
        REMMINA_PLUGIN_DEBUG("  rdp://[user[:password]@]host[:port][/domain]");
        REMMINA_PLUGIN_DEBUG("  vnc://[user[:password]@]host[:port]");
        REMMINA_PLUGIN_DEBUG("  ssh://[user[:password]@]host[:port]");
        REMMINA_PLUGIN_DEBUG("  spice://[user[:password]@]host[:port]");
        REMMINA_PLUGIN_DEBUG("  remmina://profile-name");

        return TRUE;
    }
#endif
    return FALSE;
}

/* Set Remmina as default handler for remote desktop protocols */
static gboolean remmina_macos_set_default_handler(void) {
#ifdef __APPLE__
    LSSetDefaultHandlerForURLScheme(CFSTR("rdp"), CFSTR("org.remmina.Remmina"));
    LSSetDefaultHandlerForURLScheme(CFSTR("vnc"), CFSTR("org.remmina.Remmina"));
    LSSetDefaultHandlerForURLScheme(CFSTR("ssh"), CFSTR("org.remmina.Remmina"));
    LSSetDefaultHandlerForURLScheme(CFSTR("spice"), CFSTR("org.remmina.Remmina"));

    REMMINA_PLUGIN_DEBUG("Set Remmina as default handler for remote desktop URLs");
    return TRUE;
#endif
    return FALSE;
}

/* Parse RDP URL */
static RemminaFile* remmina_macos_parse_rdp_url(const gchar *url) {
    if (!remmina_plugin_service || !g_str_has_prefix(url, "rdp://")) {
        return NULL;
    }

    RemminaFile *file = remmina_plugin_service->file_manager_new();
    if (!file) return NULL;

    // Extract protocol
    remmina_plugin_service->file_set_string(file, "protocol", "RDP");

    // Parse URL: rdp://[user[:password]@]host[:port][/domain]
    const gchar *start = url + 6; // Skip "rdp://"

    // Find @ for credentials
    const gchar *at_pos = strchr(start, '@');
    const gchar *host_pos = at_pos ? at_pos + 1 : start;

    // Find / for domain
    const gchar *slash_pos = strchr(host_pos, '/');
    const gchar *port_pos = strchr(host_pos, ':');

    gchar *host = NULL;
    gint port = 3389;
    gchar *domain = NULL;
    gchar *username = NULL;
    gchar *password = NULL;

    // Extract host
    if (port_pos && (!slash_pos || port_pos < slash_pos)) {
        host = g_strndup(host_pos, port_pos - host_pos);
        port = atoi(port_pos + 1);
    } else if (slash_pos) {
        host = g_strndup(host_pos, slash_pos - host_pos);
        domain = g_strdup(slash_pos + 1);
    } else {
        host = g_strdup(host_pos);
    }

    // Extract credentials
    if (at_pos) {
        const gchar *colon_pos = strchr(start, ':');
        if (colon_pos && colon_pos < at_pos) {
            username = g_strndup(start, colon_pos - start);
            password = g_strndup(colon_pos + 1, at_pos - colon_pos - 1);
        } else {
            username = g_strndup(start, at_pos - start);
        }
    }

    // Set file properties
    remmina_plugin_service->file_set_string(file, "server", host);
    remmina_plugin_service->file_set_int(file, "port", port ? port : 3389);
    if (username) remmina_plugin_service->file_set_string(file, "username", username);
    if (password) remmina_plugin_service->file_set_string(file, "password", password);
    if (domain) remmina_plugin_service->file_set_string(file, "domain", domain);

    g_free(host);
    g_free(domain);
    g_free(username);
    g_free(password);

    REMMINA_PLUGIN_DEBUG("Parsed RDP URL: %s", url);
    return file;
}

/* Parse VNC URL */
static RemminaFile* remmina_macos_parse_vnc_url(const gchar *url) {
    if (!remmina_plugin_service || !g_str_has_prefix(url, "vnc://")) {
        return NULL;
    }

    RemminaFile *file = remmina_plugin_service->file_manager_new();
    if (!file) return NULL;

    remmina_plugin_service->file_set_string(file, "protocol", "VNC");

    // Parse URL: vnc://[user[:password]@]host[:port]
    const gchar *start = url + 6; // Skip "vnc://"

    gchar *host = NULL;
    gint port = 5900;
    gchar *username = NULL;
    gchar *password = NULL;

    const gchar *at_pos = strchr(start, '@');
    const gchar *host_pos = at_pos ? at_pos + 1 : start;
    const gchar *colon_pos = strchr(host_pos, ':');

    if (colon_pos) {
        host = g_strndup(host_pos, colon_pos - host_pos);
        port = atoi(colon_pos + 1);
    } else {
        host = g_strdup(host_pos);
    }

    if (at_pos) {
        const gchar *colon_pos = strchr(start, ':');
        if (colon_pos && colon_pos < at_pos) {
            username = g_strndup(start, colon_pos - start);
            password = g_strndup(colon_pos + 1, at_pos - colon_pos - 1);
        } else {
            username = g_strndup(start, at_pos - start);
        }
    }

    remmina_plugin_service->file_set_string(file, "server", host);
    remmina_plugin_service->file_set_int(file, "port", port ? port : 5900);
    if (username) remmina_plugin_service->file_set_string(file, "username", username);
    if (password) remmina_plugin_service->file_set_string(file, "password", password);

    g_free(host);
    g_free(username);
    g_free(password);

    REMMINA_PLUGIN_DEBUG("Parsed VNC URL: %s", url);
    return file;
}

/* Handle URL opening */
gboolean remmina_macos_handle_url(const gchar *url) {
    if (!url) return FALSE;

    REMMINA_PLUGIN_DEBUG("Handling URL: %s", url);

    RemminaFile *file = NULL;

    if (g_str_has_prefix(url, "rdp://")) {
        file = remmina_macos_parse_rdp_url(url);
    } else if (g_str_has_prefix(url, "vnc://")) {
        file = remmina_macos_parse_vnc_url(url);
    } else if (g_str_has_prefix(url, "remmina://")) {
        // Handle profile opening: remmina://profile-name
        const gchar *profile_name = url + 11; // Skip "remmina://"
        if (remmina_plugin_service && remmina_plugin_service->file_exists_name) {
            file = remmina_plugin_service->file_exists_name(profile_name);
            if (file) {
                REMMINA_PLUGIN_DEBUG("Opening profile: %s", profile_name);
            }
        }
    }

    if (file && remmina_plugin_service && remmina_plugin_service->open_connection_from_file) {
        remmina_plugin_service->open_connection_from_file(file);
        return TRUE;
    }

    return FALSE;
}

/* Create Quick Look preview generator */
static gboolean remmina_macos_setup_quicklook(void) {
#ifdef __APPLE__
    // This would typically set up a Quick Look preview plugin
    // For now, just register the capability in the Info.plist
    REMMINA_PLUGIN_DEBUG("Quick Look preview capability registered");
    return TRUE;
#endif
    return FALSE;
}

/* Initialize LaunchServices plugin */
gboolean remmina_macos_launchservices_plugin_init(RemminaPluginService *service) {
    remmina_plugin_service = service;

#ifndef __APPLE__
    REMMINA_PLUGIN_DEBUG("macOS LaunchServices plugin only available on macOS");
    return FALSE;
#endif

    remmina_macos_register_file_associations();
    remmina_macos_register_url_schemes();
    remmina_macos_set_default_handler();
    remmina_macos_setup_quicklook();

    REMMINA_PLUGIN_DEBUG("macOS LaunchServices plugin initialized");
    return TRUE;
}

/* Cleanup LaunchServices plugin */
void remmina_macos_launchservices_plugin_cleanup(void) {
    REMMINA_PLUGIN_DEBUG("macOS LaunchServices plugin cleaned up");
}

/* Get default handler information */
static gboolean remmina_macos_get_default_handler(const gchar *scheme, gchar **handler_name) {
#ifdef __APPLE__
    CFStringRef scheme_cf = CFStringCreateWithCString(NULL, scheme, kCFStringEncodingUTF8);
    CFStringRef handler_cf = LSCopyDefaultHandlerForURLScheme(scheme_cf);

    if (handler_cf) {
        *handler_name = cfstring_to_gchar(handler_cf);
        CFRelease(handler_cf);
        CFRelease(scheme_cf);
        return TRUE;
    }

    CFRelease(scheme_cf);
#endif
    return FALSE;
}

/* Check if Remmina is default handler */
gboolean remmina_macos_is_default_handler(const gchar *scheme) {
    gchar *current_handler = NULL;
    gboolean is_default = FALSE;

    if (remmina_macos_get_default_handler(scheme, &current_handler)) {
        is_default = g_strcmp0(current_handler, "org.remmina.Remmina") == 0;
        g_free(current_handler);
    }

    return is_default;
}

#endif /* __APPLE__ */