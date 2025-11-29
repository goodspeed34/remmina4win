/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2024 macOS Enhancement Project
 *
 * Native macOS Spotlight Integration plugin
 * Uses Core Spotlight framework for searchable connection profiles
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "config.h"
#include "remmina_macos_spotlight.h"

#ifdef __APPLE__
#import <CoreSpotlight/CoreSpotlight.h>
#import <MobileCoreServices/MobileCoreServices.h>
#include <glib.h>
#include <remmina/plugin.h>
#include <remmina/remmina_file.h>

static RemminaPluginService *remmina_plugin_service = NULL;
#define REMMINA_PLUGIN_DEBUG(fmt, ...) remmina_plugin_service->_remmina_debug(__func__, fmt, ##__VA_ARGS__)

/* Core Spotlight item attribute keys */
static NSString *const REMMINA_DOMAIN = @"org.remmina.connection";
static NSString *const REMMINA_SERVER_KEY = @"server";
static NSString *const REMMINA_PROTOCOL_KEY = @"protocol";
static NSString *const REMMINA_GROUP_KEY = @"group";
static NSString *const REMMINA_NOTES_KEY = @"notes";

/* Convert RemminaFile to CSSearchableItem */
static CSSearchableItem* remmina_file_to_searchable_item(RemminaFile *file) {
    if (!file || !remmina_plugin_service) {
        return nil;
    }

    // Get profile information
    const gchar *name = remmina_plugin_service->file_get_string(file, "name");
    const gchar *protocol = remmina_plugin_service->file_get_string(file, "protocol");
    const gchar *server = remmina_plugin_service->file_get_string(file, "server");
    const gchar *group = remmina_plugin_service->file_get_string(file, "group");
    const gchar *notes = remmina_plugin_service->file_get_string(file, "notes");

    if (!name) {
        name = "Untitled Connection";
    }

    // Create unique identifier for the profile
    NSString *identifier = [NSString stringWithFormat:@"%@://profile/%s",
                           REMMINA_DOMAIN, name];

    // Create searchable attributes
    CSSearchableItemAttributeSet *attributeSet = [[CSSearchableItemAttributeSet alloc] init];

    // Basic attributes
    attributeSet.title = [NSString stringWithUTF8String:name];
    attributeSet.contentDescription = [NSString stringWithFormat:@"Connect to %@ (%@)",
                                     [NSString stringWithUTF8String:server ?: "Unknown"],
                                     [NSString stringWithUTF8String:protocol ?: "Unknown"]];

    // Content type - remote desktop connection
    attributeSet.contentType = kUTTypeData;

    // Remmina-specific attributes
    if (server) {
        [attributeSet setValue:[NSString stringWithUTF8String:server]
                forCustomKey:REMMINA_SERVER_KEY];
    }

    if (protocol) {
        [attributeSet setValue:[NSString stringWithUTF8String:protocol]
                forCustomKey:REMMINA_PROTOCOL_KEY];
    }

    if (group) {
        [attributeSet setValue:[NSString stringWithUTF8String:group]
                forCustomKey:REMMINA_GROUP_KEY];
    }

    if (notes) {
        [attributeSet setValue:[NSString stringWithUTF8String:notes]
                forCustomKey:REMMINA_NOTES_KEY];
    }

    // Search keywords
    NSMutableArray *keywords = [[NSMutableArray alloc] init];
    [keywords addObject:[NSString stringWithUTF8String:protocol]];
    [keywords addObject:@"remmina"];
    [keywords addObject:@"remote desktop"];
    [keywords addObject:@"connection"];

    if (server) {
        [keywords addObject:[NSString stringWithUTF8String:server]];
    }

    if (group) {
        [keywords addObject:[NSString stringWithUTF8String:group]];
    }

    // Extract keywords from notes
    if (notes) {
        NSString *notesString = [NSString stringWithUTF8String:notes];
        NSArray *words = [notesString componentsSeparatedByCharactersInSet:
                          [NSCharacterSet whitespaceAndNewlineCharacterSet]];
        for (NSString *word in words) {
            if (word.length > 2) { // Only include words longer than 2 characters
                [keywords addObject:word.lowercaseString];
            }
        }
    }

    attributeSet.keywords = keywords;

    // Last used/modified dates
    attributeSet.contentCreationDate = [NSDate date];
    attributeSet.contentModificationDate = [NSDate date];

    // Create searchable item
    CSSearchableItem *item = [[CSSearchableItem alloc] initWithUniqueIdentifier:identifier
                                                               domainIdentifier:REMMINA_DOMAIN
                                                                   attributeSet:attributeSet];

    [attributeSet release];
    [keywords release];

    return item;
}

/* Index all Remmina connection profiles */
gboolean remmina_macos_spotlight_index_all_profiles(void) {
#ifndef __APPLE__
    return FALSE;
#else
    @autoreleasepool {
        if (@available(macOS 10.13, *)) {
            if (![remmina_plugin_service || !remmina_plugin_service->file_manager]) {
                REMMINA_PLUGIN_DEBUG("Plugin service not available for Spotlight indexing");
                return FALSE;
            }

            // Get all profile files
            GCancellable *cancellable = g_cancellable_new();
            GDir *dir;
            const gchar *filename;
            gchar *profiles_dir;
            NSMutableArray *searchableItems = [[NSMutableArray alloc] init];
            gint indexed_count = 0;

            // Get profiles directory
            profiles_dir = g_build_filename(g_get_home_dir(), ".config", "remmina", NULL);
            dir = g_dir_open(profiles_dir, 0, NULL);

            if (!dir) {
                REMMINA_PLUGIN_DEBUG("Could not open profiles directory: %s", profiles_dir);
                g_free(profiles_dir);
                g_object_unref(cancellable);
                [searchableItems release];
                return FALSE;
            }

            // Process each .remmina file
            while ((filename = g_dir_read_name(dir)) != NULL) {
                if (g_str_has_suffix(filename, ".remmina")) {
                    gchar *filepath = g_build_filename(profiles_dir, filename, NULL);
                    RemminaFile *file = remmina_plugin_service->file_load_file(filepath);

                    if (file) {
                        CSSearchableItem *item = remmina_file_to_searchable_item(file);
                        if (item) {
                            [searchableItems addObject:item];
                            [item release];
                            indexed_count++;
                        }

                        remmina_plugin_service->file_free(file);
                    }

                    g_free(filepath);
                }
            }

            g_dir_close(dir);
            g_free(profiles_dir);
            g_object_unref(cancellable);

            if (indexed_count == 0) {
                REMMINA_PLUGIN_DEBUG("No profiles found to index");
                [searchableItems release];
                return TRUE; // Not an error, just no profiles
            }

            // Index items in Core Spotlight
            NSError *error = nil;
            CSSearchableIndex *searchableIndex = [CSSearchableIndex defaultSearchableIndex];

            BOOL success = [searchableIndex indexSearchableItems:searchableItems
                                                         error:&error];

            [searchableItems release];

            if (!success) {
                REMMINA_PLUGIN_DEBUG("Spotlight indexing failed: %@", error.localizedDescription);
            } else {
                REMMINA_PLUGIN_DEBUG("Successfully indexed %d connection profiles in Spotlight", indexed_count);
            }

            return success;
        } else {
            REMMINA_PLUGIN_DEBUG("Spotlight integration requires macOS 10.13 or later");
            return FALSE;
        }
    }
#endif
}

/* Index a single connection profile */
gboolean remmina_macos_spotlight_index_profile(RemminaFile *file) {
#ifndef __APPLE__
    return FALSE;
#else
    @autoreleasepool {
        if (@available(macOS 10.13, *)) {
            CSSearchableItem *item = remmina_file_to_searchable_item(file);
            if (!item) {
                return FALSE;
            }

            CSSearchableIndex *searchableIndex = [CSSearchableIndex defaultSearchableIndex];
            NSError *error = nil;

            BOOL success = [searchableIndex indexSearchableItems:@[item]
                                                         error:&error];

            [item release];

            if (!success) {
                REMMINA_PLUGIN_DEBUG("Failed to index profile in Spotlight: %@", error.localizedDescription);
            } else {
                const gchar *name = remmina_plugin_service->file_get_string(file, "name");
                REMMINA_PLUGIN_DEBUG("Successfully indexed profile '%s' in Spotlight", name ? name : "Unnamed");
            }

            return success;
        } else {
            return FALSE;
        }
    }
#endif
}

/* Remove a profile from Spotlight index */
gboolean remmina_macos_spotlight_remove_profile(const gchar *profile_name) {
#ifndef __APPLE__
    return FALSE;
#else
    @autoreleasepool {
        if (@available(macOS 10.13, *)) {
            if (!profile_name) {
                return FALSE;
            }

            NSString *identifier = [NSString stringWithFormat:@"%@://profile/%s",
                                   REMMINA_DOMAIN, profile_name];

            CSSearchableIndex *searchableIndex = [CSSearchableIndex defaultSearchableIndex];
            NSError *error = nil;

            BOOL success = [searchableIndex deleteSearchableItemsWithIdentifiers:@[identifier]
                                                                            error:&error];

            if (!success) {
                REMMINA_PLUGIN_DEBUG("Failed to remove profile from Spotlight: %@", error.localizedDescription);
            } else {
                REMMINA_PLUGIN_DEBUG("Successfully removed profile '%s' from Spotlight", profile_name);
            }

            return success;
        } else {
            return FALSE;
        }
    }
#endif
}

/* Handle Spotlight search result selection */
gboolean remmina_macos_spotlight_handle_search_result(const gchar *profile_identifier) {
#ifndef __APPLE__
    return FALSE;
#else
    @autoreleasepool {
        if (!remmina_plugin_service) {
            return FALSE;
        }

        // Parse identifier: org.remmina.connection://profile/ProfileName
        NSString *identifier = [NSString stringWithUTF8String:profile_identifier];
        NSString *prefix = [NSString stringWithFormat:@"%@://profile/", REMMINA_DOMAIN];

        if (![identifier hasPrefix:prefix]) {
            return FALSE;
        }

        NSString *profile_name = [identifier substringFromIndex:[prefix length]];

        // Find and open the profile
        gchar *profiles_dir = g_build_filename(g_get_home_dir(), ".config", "remmina", NULL);
        gchar *profile_path = g_strdup_printf("%s/%s.remmina", profiles_dir, [profile_name UTF8String]);

        RemminaFile *file = remmina_plugin_service->file_load_file(profile_path);

        if (file) {
            // Open the connection
            if (remmina_plugin_service->open_connection_from_file) {
                remmina_plugin_service->open_connection_from_file(file);
                remmina_plugin_service->file_free(file);
                g_free(profile_path);
                g_free(profiles_dir);
                return TRUE;
            }

            remmina_plugin_service->file_free(file);
        }

        g_free(profile_path);
        g_free(profiles_dir);

        REMMINA_PLUGIN_DEBUG("Could not find profile for Spotlight search result: %s", profile_identifier);
        return FALSE;
    }
#endif
}

/* Clear all Remmina items from Spotlight index */
gboolean remmina_macos_spotlight_clear_all(void) {
#ifndef __APPLE__
    return FALSE;
#else
    @autoreleasepool {
        if (@available(macOS 10.13, *)) {
            CSSearchableIndex *searchableIndex = [CSSearchableIndex defaultSearchableIndex];
            NSError *error = nil;

            BOOL success = [searchableIndex deleteSearchableItemsWithDomainIdentifiers:@[REMMINA_DOMAIN]
                                                                                 error:&error];

            if (!success) {
                REMMINA_PLUGIN_DEBUG("Failed to clear Remmina items from Spotlight: %@", error.localizedDescription);
            } else {
                REMMINA_PLUGIN_DEBUG("Successfully cleared all Remmina items from Spotlight");
            }

            return success;
        } else {
            return FALSE;
        }
    }
#endif
}

/* Check if Spotlight is available and enabled */
gboolean remmina_macos_spotlight_is_available(void) {
#ifndef __APPLE__
    return FALSE;
#else
    @autoreleasepool {
        if (@available(macOS 10.13, *)) {
            // Check if indexing is enabled (user may have disabled Spotlight for this app)
            CSSearchableIndex *searchableIndex = [CSSearchableIndex defaultSearchableIndex];
            return searchableIndex != nil;
        } else {
            return FALSE;
        }
    }
#endif
}

/* Initialize Spotlight plugin */
gboolean remmina_macos_spotlight_plugin_init(RemminaPluginService *service) {
    remmina_plugin_service = service;

#ifndef __APPLE__
    REMMINA_PLUGIN_DEBUG("macOS Spotlight plugin only available on macOS");
    return FALSE;
#endif

    // Schedule initial indexing after a short delay
    g_timeout_add_seconds(2, (GSourceFunc)remmina_macos_spotlight_index_all_profiles, NULL);

    REMMINA_PLUGIN_DEBUG("macOS Spotlight plugin initialized");
    REMMINA_PLUGIN_DEBUG("Spotlight availability: %s",
                        remmina_macos_spotlight_is_available() ? "available" : "unavailable");

    return TRUE;
}

/* Cleanup Spotlight plugin */
void remmina_macos_spotlight_plugin_cleanup(void) {
    remmina_macos_spotlight_clear_all();
    REMMINA_PLUGIN_DEBUG("macOS Spotlight plugin cleaned up");
}

/* Reindex all profiles (useful after profile changes) */
void remmina_macos_spotlight_reindex_all(void) {
    remmina_macos_spotlight_clear_all();
    remmina_macos_spotlight_index_all_profiles();
}

#endif /* __APPLE__ */