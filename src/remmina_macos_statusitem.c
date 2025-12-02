/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2024 macOS Enhancement Project
 *
 * Native macOS Status Item (System Tray) implementation
 * Replaces libappindicator for macOS NSStatusItem
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "config.h"
#include "macos_statusitem.h"

#ifdef __APPLE__
#include <Cocoa/Cocoa.h>
#include "remmina_plugin.h"
#include "remmina_widget_pool.h"
#include "remmina_pref.h"

static RemminaPluginService *remmina_plugin_service = NULL;
static NSStatusItem *status_item = NULL;
static GtkWidget *status_menu = NULL;

#define REMMINA_PLUGIN_DEBUG(fmt, ...) remmina_plugin_service->_remmina_debug(__func__, fmt, ##__VA_ARGS__)

/* Convert NSImage to GdkPixbuf */
static GdkPixbuf* nsimage_to_gdkpixbuf(NSImage *nsimage) {
    if (!nsimage) return NULL;
    
    CGImageRef cgImage = [nsimage CGImageForProposedRect:NULL context:nil hints:nil];
    if (!cgImage) return NULL;
    
    NSBitmapImageRep *bitmap = [[NSBitmapImageRep alloc] initWithCGImage:cgImage];
    NSData *pngData = [bitmap representationUsingType:NSBitmapImageFileTypePNG properties:nil];
    
    GdkPixbufLoader *loader = gdk_pixbuf_loader_new();
    gdk_pixbuf_loader_write(loader, [pngData bytes], [pngData length], NULL);
    gdk_pixbuf_loader_close(loader, NULL);
    GdkPixbuf *pixbuf = gdk_pixbuf_loader_get_pixbuf(loader);
    g_object_ref(pixbuf); // Take ownership
    g_object_unref(loader);
    [bitmap release];
    
    return pixbuf;
}

/* Menu action callbacks */
static void show_main_window_cb(GtkWidget *widget, gpointer data) {
    if (remmina_plugin_service) {
        remmina_plugin_service->main_show();
    }
}

static void preferences_cb(GtkWidget *widget, gpointer data) {
    if (remmina_plugin_service) {
        remmina_plugin_service->pref_dialog_show();
    }
}

static void about_cb(GtkWidget *widget, gpointer data) {
    if (remmina_plugin_service) {
        remmina_plugin_service->about_dialog_show();
    }
}

static void quit_cb(GtkWidget *widget, gpointer data) {
    if (remmina_plugin_service) {
        remmina_plugin_service->quit_application();
    }
}

/* Create status item menu */
static void create_status_menu(void) {
    status_menu = gtk_menu_new();
    
    GtkWidget *item;
    
    // Show Remmina
    item = gtk_menu_item_new_with_label("Show Remmina");
    gtk_menu_shell_append(GTK_MENU_SHELL(status_menu), item);
    g_signal_connect(item, "activate", G_CALLBACK(show_main_window_cb), NULL);
    
    gtk_separator_menu_item_new();
    gtk_menu_shell_append(GTK_MENU_SHELL(status_menu), gtk_separator_menu_item_new());
    
    // Preferences
    item = gtk_menu_item_new_with_label("Preferences");
    gtk_menu_shell_append(GTK_MENU_SHELL(status_menu), item);
    g_signal_connect(item, "activate", G_CALLBACK(preferences_cb), NULL);
    
    // About
    item = gtk_menu_item_new_with_label("About Remmina");
    gtk_menu_shell_append(GTK_MENU_SHELL(status_menu), item);
    g_signal_connect(item, "activate", G_CALLBACK(about_cb), NULL);
    
    gtk_separator_menu_item_new();
    gtk_menu_shell_append(GTK_MENU_SHELL(status_menu), gtk_separator_menu_item_new());
    
    // Quit
    item = gtk_menu_item_new_with_label("Quit");
    gtk_menu_shell_append(GTK_MENU_SHELL(status_menu), item);
    g_signal_connect(item, "activate", G_CALLBACK(quit_cb), NULL);
    
    gtk_widget_show_all(status_menu);
}

/* Show the status menu */
static void show_status_menu(void) {
    if (status_menu) {
        gtk_menu_popup_at_pointer(GTK_MENU(status_menu), NULL);
    }
}

/* Initialize macOS Status Item */
gboolean remmina_macos_statusitem_init(RemminaPluginService *service, GdkPixbuf *icon) {
    remmina_plugin_service = service;

#ifndef __APPLE__
    REMMINA_PLUGIN_DEBUG("macOS Status Item plugin only available on macOS");
    return FALSE;
#endif

    @autoreleasepool {
        // Create status bar item
        NSStatusBar *statusBar = [NSStatusBar systemStatusBar];
        status_item = [statusBar statusItemWithLength:NSSquareStatusItemLength];
        
        if (!status_item) {
            REMMINA_PLUGIN_DEBUG("Failed to create NSStatusItem");
            return FALSE;
        }
        
        [status_item retain];
        
        // Try to load the app icon first, fallback to title if fails
        NSString *bundlePath = [[NSBundle mainBundle] bundlePath];
        NSString *iconPath = [bundlePath stringByAppendingString:@"/Contents/Resources/remmina.icns"];
        NSImage *appIcon = [[NSImage alloc] initWithContentsOfFile:iconPath];
        if (appIcon && [appIcon isValid]) {
            [status_item setImage:appIcon];
            [appIcon release];
        } else {
            [status_item setTitle:@"R"];
            if (appIcon) [appIcon release];
        }
        
        // Create menu
        create_status_menu();
        
        // Set click handler - this will show our GTK menu
        [status_item setTarget:nil];
        [status_item setAction:@selector(showStatusMenu:)];
        [status_item setSendActionOn:YES];
        
        // Tool tip
        [status_item setToolTip:@"Remmina Remote Desktop Client"];
        
        REMMINA_PLUGIN_DEBUG("macOS Status Item initialized - Icon should appear in menu bar");
        g_print("REMMINA: macOS Status Item created successfully\n");
        return TRUE;
    }
}

/* Update status item visibility */
void remmina_macos_statusitem_set_visible(gboolean visible) {
#ifdef __APPLE__
    @autoreleasepool {
        if (status_item) {
            [status_item setVisible:visible];
        }
    }
#endif
}

/* Update status item icon */
void remmina_macos_statusitem_set_icon(GdkPixbuf *icon) {
#ifdef __APPLE__
    @autoreleasepool {
        if (status_item && icon) {
            // In practice, you'd convert the GdkPixbuf to NSImage
            // or load native macOS icons
            [status_item setImage:nil]; // Remove image temporarily
            [status_item setTitle:@"R"]; // Use single letter as fallback
        }
    }
#endif
}

/* Cleanup */
void remmina_macos_statusitem_cleanup(void) {
#ifdef __APPLE__
    @autoreleasepool {
        if (status_item) {
            [[NSStatusBar systemStatusBar] removeStatusItem:status_item];
            [status_item release];
            status_item = NULL;
        }
        
        if (status_menu) {
            gtk_widget_destroy(status_menu);
            status_menu = NULL;
        }
    }
#endif
}

/* NSAction method - called when status item is clicked */
@implementation NSObject (RemminaStatusItem)

+ (void)showStatusMenu:(id)sender {
    show_status_menu();
}

@end

#endif /* __APPLE__ */