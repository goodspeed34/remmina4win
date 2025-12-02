/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2024 macOS Enhancement Project
 *
 * Native macOS Menu Bar Integration
 * Provides native macOS application menu and keyboard shortcuts
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "config.h"
#include "remmina_macos_menubar.h"

#ifdef __APPLE__
#include <Cocoa/Cocoa.h>
#include <gtk/gtk.h>
#include <gdk/gdkquartz.h>
#include <remmina/plugin.h>

static RemminaPluginService *remmina_plugin_service = NULL;
static gboolean menubar_initialized = FALSE;

#define REMMINA_PLUGIN_DEBUG(fmt, ...) remmina_plugin_service->_remmina_debug(__func__, fmt, ##__VA_ARGS__)

/* Menu action callbacks */
static void show_about_remmina(NSMenuItem *sender) {
    if (remmina_plugin_service && remmina_plugin_service->about_dialog_show) {
        remmina_plugin_service->about_dialog_show();
    }
}

static void show_preferences(NSMenuItem *sender) {
    if (remmina_plugin_service && remmina_plugin_service->pref_dialog_show) {
        remmina_plugin_service->pref_dialog_show();
    }
}

static void new_connection(NSMenuItem *sender) {
    if (remmina_plugin_service && remmina_plugin_service->main_show) {
        remmina_plugin_service->main_show();
        // Trigger new connection dialog
        // This would typically be accessed through the main window
    }
}

static void show_main_window(NSMenuItem *sender) {
    if (remmina_plugin_service && remmina_plugin_service->main_show) {
        remmina_plugin_service->main_show();
    }
}

static void quit_application(NSMenuItem *sender) {
    if (remmina_plugin_service && remmina_plugin_service->quit_application) {
        remmina_plugin_service->quit_application();
    }
}

static void hide_application(NSMenuItem *sender) {
    [NSApp hide:nil];
}

static void hide_other_applications(NSMenuItem *sender) {
    [NSApp hideOtherApplications:nil];
}

static void show_all_applications(NSMenuItem *sender) {
    [NSApp unhideAllApplications:nil];
}

/* Help menu callbacks */
static void show_documentation(NSMenuItem *sender) {
    NSURL *doc_url = [NSURL URLWithString:@"https://www.remmina.org/walkthrough"];
    [[NSWorkspace sharedWorkspace] openURL:doc_url];
}

static void show_website(NSMenuItem *sender) {
    NSURL *web_url = [NSURL URLWithString:@"https://www.remmina.org"];
    [[NSWorkspace sharedWorkspace] openURL:web_url];
}

static void show_bug_report(NSMenuItem *sender) {
    NSURL *bug_url = [NSURL URLWithString:@"https://gitlab.com/Remmina/Remmina/-/issues"];
    [[NSWorkspace sharedWorkspace] openURL:bug_url];
}

static void show_donate(NSMenuItem *sender) {
    NSURL *donate_url = [NSURL URLWithString:@"https://www.remmina.org/donate"];
    [[NSWorkspace sharedWorkspace] openURL:donate_url];
}

/* Window menu callbacks */
static void minimize_window(NSMenuItem *sender) {
    NSWindow *window = [NSApp keyWindow];
    if (window) {
        [window performMiniaturize:sender];
    }
}

static void zoom_window(NSMenuItem *sender) {
    NSWindow *window = [NSApp keyWindow];
    if (window) {
        [window performZoom:sender];
    }
}

static void bring_all_to_front(NSMenuItem *sender) {
    [NSApp arrangeInFront:sender];
}

/* Create native macOS Application menu */
static NSMenu* create_application_menu(void) {
    NSMenu *app_menu = [[NSMenu alloc] init];

    // About Remmina
    NSMenuItem *about_item = [[NSMenuItem alloc] initWithTitle:@"About Remmina"
                                                         action:@selector(show_about_remmina:)
                                                  keyEquivalent:@""];
    [about_item setTarget:app_menu];
    [app_menu addItem:about_item];
    [about_item release];

    [app_menu addItem:[NSMenuItem separatorItem]];

    // Preferences...
    NSMenuItem *preferences_item = [[NSMenuItem alloc] initWithTitle:@"Preferences..."
                                                              action:@selector(show_preferences:)
                                                       keyEquivalent:@","];
    [preferences_item setKeyEquivalentModifierMask:NSEventModifierFlagCommand];
    [preferences_item setTarget:app_menu];
    [app_menu addItem:preferences_item];
    [preferences_item release];

    [app_menu addItem:[NSMenuItem separatorItem]];

    // Services
    NSMenuItem *services_item = [[NSMenuItem alloc] initWithTitle:@"Services"
                                                           action:nil
                                                    keyEquivalent:@""];
    NSMenu *services_menu = [[NSMenu alloc] init];
    [services_item setSubmenu:services_menu];
    [app_menu addItem:services_item];
    [services_item release];
    [services_menu release];

    [app_menu addItem:[NSMenuItem separatorItem]];

    // Hide Remmina
    NSMenuItem *hide_item = [[NSMenuItem alloc] initWithTitle:@"Hide Remmina"
                                                       action:@selector(hide_application:)
                                                keyEquivalent:@"h"];
    [hide_item setKeyEquivalentModifierMask:NSEventModifierFlagCommand];
    [hide_item setTarget:app_menu];
    [app_menu addItem:hide_item];
    [hide_item release];

    // Hide Others
    NSMenuItem *hide_others_item = [[NSMenuItem alloc] initWithTitle:@"Hide Others"
                                                              action:@selector(hide_other_applications:)
                                                       keyEquivalent:@"h"];
    [hide_others_item setKeyEquivalentModifierMask:(NSEventModifierFlagCommand | NSEventModifierFlagOption)];
    [hide_others_item setTarget:app_menu];
    [app_menu addItem:hide_others_item];
    [hide_others_item release];

    // Show All
    NSMenuItem *show_all_item = [[NSMenuItem alloc] initWithTitle:@"Show All"
                                                          action:@selector(show_all_applications:)
                                                   keyEquivalent:@""];
    [show_all_item setTarget:app_menu];
    [app_menu addItem:show_all_item];
    [show_all_item release];

    [app_menu addItem:[NSMenuItem separatorItem]];

    // Quit Remmina
    NSMenuItem *quit_item = [[NSMenuItem alloc] initWithTitle:@"Quit Remmina"
                                                       action:@selector(quit_application:)
                                                keyEquivalent:@"q"];
    [quit_item setKeyEquivalentModifierMask:NSEventModifierFlagCommand];
    [quit_item setTarget:app_menu];
    [app_menu addItem:quit_item];
    [quit_item release];

    return app_menu;
}

/* Create File menu */
static NSMenu* create_file_menu(void) {
    NSMenu *file_menu = [[NSMenu alloc] initWithTitle:@"File"];

    // New Connection
    NSMenuItem *new_item = [[NSMenuItem alloc] initWithTitle:@"New Connection"
                                                      action:@selector(new_connection:)
                                               keyEquivalent:@"n"];
    [new_item setKeyEquivalentModifierMask:NSEventModifierFlagCommand];
    [new_item setTarget:file_menu];
    [file_menu addItem:new_item];
    [new_item release];

    [file_menu addItem:[NSMenuItem separatorItem]];

    // Show Main Window
    NSMenuItem *show_main_item = [[NSMenuItem alloc] initWithTitle:@"Show Main Window"
                                                            action:@selector(show_main_window:)
                                                     keyEquivalent:@"0"];
    [show_main_item setKeyEquivalentModifierMask:NSEventModifierFlagCommand];
    [show_main_item setTarget:file_menu];
    [file_menu addItem:show_main_item];
    [show_main_item release];

    return file_menu;
}

/* Create Window menu */
static NSMenu* create_window_menu(void) {
    NSMenu *window_menu = [[NSMenu alloc] initWithTitle:@"Window"];

    // Minimize
    NSMenuItem *minimize_item = [[NSMenuItem alloc] initWithTitle:@"Minimize"
                                                           action:@selector(minimize_window:)
                                                    keyEquivalent:@"m"];
    [minimize_item setKeyEquivalentModifierMask:NSEventModifierFlagCommand];
    [minimize_item setTarget:window_menu];
    [window_menu addItem:minimize_item];
    [minimize_item release];

    // Zoom
    NSMenuItem *zoom_item = [[NSMenuItem alloc] initWithTitle:@"Zoom"
                                                        action:@selector(zoom_window:)
                                                 keyEquivalent:@""];
    [zoom_item setTarget:window_menu];
    [window_menu addItem:zoom_item];
    [zoom_item release];

    [window_menu addItem:[NSMenuItem separatorItem]];

    // Bring All to Front
    NSMenuItem *bring_all_item = [[NSMenuItem alloc] initWithTitle:@"Bring All to Front"
                                                            action:@selector(bring_all_to_front:)
                                                     keyEquivalent:@""];
    [bring_all_item setTarget:window_menu];
    [window_menu addItem:bring_all_item];
    [bring_all_item release];

    return window_menu;
}

/* Create Help menu */
static NSMenu* create_help_menu(void) {
    NSMenu *help_menu = [[NSMenu alloc] initWithTitle:@"Help"];

    // Documentation
    NSMenuItem *doc_item = [[NSMenuItem alloc] initWithTitle:@"Remmina Documentation"
                                                      action:@selector(show_documentation:)
                                               keyEquivalent:@"?"];
    [doc_item setTarget:help_menu];
    [help_menu addItem:doc_item];
    [doc_item release];

    // Website
    NSMenuItem *web_item = [[NSMenuItem alloc] initWithTitle:@"Remmina Website"
                                                      action:@selector(show_website:)
                                               keyEquivalent:@""];
    [web_item setTarget:help_menu];
    [help_menu addItem:web_item];
    [web_item release];

    [help_menu addItem:[NSMenuItem separatorItem]];

    // Report a Bug
    NSMenuItem *bug_item = [[NSMenuItem alloc] initWithTitle:@"Report a Bug"
                                                      action:@selector(show_bug_report:)
                                               keyEquivalent:@""];
    [bug_item setTarget:help_menu];
    [help_menu addItem:bug_item];
    [bug_item release];

    // Donate
    NSMenuItem *donate_item = [[NSMenuItem alloc] initWithTitle:@"Donate"
                                                         action:@selector(show_donate:)
                                                  keyEquivalent:@""];
    [donate_item setTarget:help_menu];
    [help_menu addItem:donate_item];
    [donate_item release];

    return help_menu;
}

/* Set up native macOS menu bar */
gboolean remmina_macos_menubar_setup(RemminaPluginService *service) {
    remmina_plugin_service = service;

#ifndef __APPLE__
    REMMINA_PLUGIN_DEBUG("macOS menubar only available on macOS");
    return FALSE;
#endif

    if (menubar_initialized) {
        REMMINA_PLUGIN_DEBUG("MacOS menubar already initialized");
        return TRUE;
    }

    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];

        // Set application name
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        [[NSApp dockTile] setBadgeLabel:@""];

        // Set up main menu bar
        NSMenu *main_menu = [[NSMenu alloc] init];

        // Application menu
        NSMenuItem *app_menu_item = [[NSMenuItem alloc] init];
        NSMenu *app_menu = create_application_menu();
        [app_menu_item setSubmenu:app_menu];
        [main_menu addItem:app_menu_item];

        // File menu
        NSMenuItem *file_menu_item = [[NSMenuItem alloc] init];
        NSMenu *file_menu = create_file_menu();
        [file_menu_item setSubmenu:file_menu];
        [main_menu addItem:file_menu_item];

        // Window menu
        NSMenuItem *window_menu_item = [[NSMenuItem alloc] init];
        NSMenu *window_menu = create_window_menu();
        [window_menu_item setSubmenu:window_menu];
        [main_menu addItem:window_menu_item];

        // Help menu
        NSMenuItem *help_menu_item = [[NSMenuItem alloc] init];
        NSMenu *help_menu = create_help_menu();
        [help_menu_item setSubmenu:help_menu];
        [main_menu addItem:help_menu_item];

        [NSApp setMainMenu:main_menu];
        [main_menu release];
        [app_menu_item release];
        [file_menu_item release];
        [window_menu_item release];
        [help_menu_item release];

        menubar_initialized = TRUE;

        REMMINA_PLUGIN_DEBUG("Native macOS menu bar initialized");
        return TRUE;
    }
}

/* Enable/disable specific menu items */
void remmina_macos_menubar_enable_item(const gchar *menu_path, gboolean enabled) {
#ifndef __APPLE__
    return;
#endif

    @autoreleasepool {
        NSMenu *main_menu = [NSApp mainMenu];
        NSArray *path_components = [NSString stringWithUTF8String:menu_path];

        // Parse path like "File/New Connection"
        NSMenuItem *item = [main_menu itemWithTitle:[path_components lastObject]];

        if (item) {
            [item setEnabled:enabled];
        }
    }
}

/* Update menu item text */
void remmina_macos_menubar_set_item_text(const gchar *menu_path, const gchar *text) {
#ifndef __APPLE__
    return;
#endif

    @autoreleasepool {
        NSMenu *main_menu = [NSApp mainMenu];
        NSString *title = [NSString stringWithUTF8String:text];

        NSMenuItem *item = [main_menu itemWithTitle:title];
        if (item) {
            [item setTitle:title];
        }
    }
}

/* Set keyboard shortcut for menu item */
void remmina_macos_menubar_set_shortcut(const gchar *menu_path, const gchar *key, guint modifiers) {
#ifndef __APPLE__
    return;
#endif

    @autoreleasepool {
        NSMenu *main_menu = [NSApp mainMenu];
        NSString *key_str = [NSString stringWithUTF8String:key];

        NSMenuItem *item = [main_menu itemWithTitle:key_str];
        if (item) {
            [item setKeyEquivalent:key_str];
            [item setKeyEquivalentModifierMask:modifiers];
        }
    }
}

/* Cleanup menu bar */
void remmina_macos_menubar_cleanup(void) {
    menubar_initialized = FALSE;
    REMMINA_PLUGIN_DEBUG("MacOS menubar cleaned up");
}

/* Check if menubar is available */
gboolean remmina_macos_menubar_is_available(void) {
    return menubar_initialized;
}

#endif /* __APPLE__ */