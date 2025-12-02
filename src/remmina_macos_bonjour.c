/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2024 macOS Enhancement Project
 *
 * Native macOS Bonjour Service Discovery plugin
 * Replaces Avahi with native Bonjour/Zeroconf
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "config.h"
#include "remmina_macos_bonjour.h"

#ifdef __APPLE__
#include <Cocoa/Cocoa.h>
#include <dns_sd.h>
#include <glib.h>
#include <gtk/gtk.h>
#include <remmina/plugin.h>

static RemminaPluginService *remmina_plugin_service = NULL;
#define REMMINA_PLUGIN_DEBUG(fmt, ...) remmina_plugin_service->_remmina_debug(__func__, fmt, ##__VA_ARGS__)

/* Bonjour service context */
typedef struct {
    DNSServiceRef service_ref;
    gboolean is_running;
    GSList *services;
    gint timeout_id;
} RemminaBonjourContext;

static RemminaBonjourContext bonjour_context = {0};

/* Service information structure */
typedef struct {
    gchar *name;
    gchar *host;
    gchar *type;
    guint16 port;
    gchar *protocol;
    gchar *full_service_name;
} RemminaBonjourService;

/* Callback for Bonjour service discovery */
static void bonjour_service_discovered_callback(DNSServiceRef service_ref,
                                                DNSServiceFlags flags,
                                                uint32_t interface_index,
                                                DNSServiceErrorType error_code,
                                                const char *service_name,
                                                const char *regtype,
                                                const char *reply_domain,
                                                void *context) {

    if (error_code != kDNSServiceErr_NoError) {
        REMMINA_PLUGIN_DEBUG("Bonjour discovery error: %d", error_code);
        return;
    }

    if (flags & kDNSServiceFlagsAdd) {
        RemminaBonjourService *new_service = g_new0(RemminaBonjourService, 1);
        new_service->name = g_strdup(service_name);
        new_service->type = g_strdup(regtype);
        new_service->protocol = g_strstr_len(regtype, -1, "_rdp._tcp") ? "RDP" :
                                  g_strstr_len(regtype, -1, "_vnc._tcp") ? "VNC" : "Unknown";

        bonjour_context.services = g_slist_append(bonjour_context.services, new_service);

        REMMINA_PLUGIN_DEBUG("Bonjour service found: %s (%s:%s)",
                            service_name, new_service->protocol, regtype);
    }
}

/* Callback for service resolution */
static void bonjour_resolve_callback(DNSServiceRef service_ref,
                                     DNSServiceFlags flags,
                                     uint32_t interface_index,
                                     DNSServiceErrorType error_code,
                                     const char *fullname,
                                     const char *hosttarget,
                                     uint16_t port,
                                     uint16_t txt_len,
                                     const unsigned char *txt_record,
                                     void *context) {

    RemminaBonjourService *service = (RemminaBonjourService *)context;

    if (error_code != kDNSServiceErr_NoError) {
        REMMINA_PLUGIN_DEBUG("Bonjour resolution error: %d", error_code);
        return;
    }

    service->host = g_strdup(hosttarget);
    service->port = ntohs(port);
    service->full_service_name = g_strdup(fullname);

    REMMINA_PLUGIN_DEBUG("Bonjour service resolved: %s -> %s:%d",
                        service->name, service->host, service->port);
}

/* Start Bonjour service discovery */
static gboolean remmina_macos_bonjour_start_discovery(void) {
#ifdef __APPLE__
    if (bonjour_context.is_running) {
        REMMINA_PLUGIN_DEBUG("Bonjour discovery already running");
        return TRUE;
    }

    DNSServiceErrorType error;

    // Browse for RDP services
    error = DNSServiceBrowse(&bonjour_context.service_ref,
                             0,                    // flags
                             0,                    // interface (0 = all)
                             "_rdp._tcp",         // service type
                             NULL,                 // domain (NULL = default)
                             bonjour_service_discovered_callback,
                             NULL);

    if (error != kDNSServiceErr_NoError) {
        REMMINA_PLUGIN_DEBUG("Failed to start RDP service discovery: %d", error);
        return FALSE;
    }

    // Integrate with GLib main loop
    gint socket_fd = DNSServiceRefSockFD(bonjour_context.service_ref);
    if (socket_fd < 0) {
        DNSServiceRefDeallocate(bonjour_context.service_ref);
        return FALSE;
    }

    bonjour_context.is_running = TRUE;
    REMMINA_PLUGIN_DEBUG("Bonjour service discovery started");

    return TRUE;
#else
    return FALSE;
#endif
}

/* Stop Bonjour service discovery */
static void remmina_macos_bonjour_stop_discovery(void) {
#ifdef __APPLE__
    if (!bonjour_context.is_running) {
        return;
    }

    if (bonjour_context.service_ref) {
        DNSServiceRefDeallocate(bonjour_context.service_ref);
        bonjour_context.service_ref = NULL;
    }

    if (bonjour_context.timeout_id > 0) {
        g_source_remove(bonjour_context.timeout_id);
        bonjour_context.timeout_id = 0;
    }

    bonjour_context.is_running = FALSE;
    REMMINA_PLUGIN_DEBUG("Bonjour service discovery stopped");
#endif
}

/* Get discovered services list */
static GSList* remmina_macos_bonjour_get_services(void) {
    return bonjour_context.services;
}

/* Free service record */
static void remmina_macos_bonjour_free_service(RemminaBonjourService *service) {
    if (service) {
        g_free(service->name);
        g_free(service->host);
        g_free(service->type);
        g_free(service->protocol);
        g_free(service->full_service_name);
        g_free(service);
    }
}

/* Resolve service details */
static gboolean remmina_macos_bonjour_resolve_service(RemminaBonjourService *service) {
#ifdef __APPLE__
    if (!service || !bonjour_context.service_ref) {
        return FALSE;
    }

    DNSServiceRef resolve_ref;
    DNSServiceErrorType error = DNSServiceResolve(&resolve_ref,
                                                  0,
                                                  0,
                                                  service->name,
                                                  service->type,
                                                  NULL,
                                                  bonjour_resolve_callback,
                                                  service);

    if (error != kDNSServiceErr_NoError) {
        REMMINA_PLUGIN_DEBUG("Failed to resolve service: %d", error);
        return FALSE;
    }

    // Process resolution synchronously for simplicity
    // In production, this should be async with proper event handling
    DNSServiceProcessResult(resolve_ref);
    DNSServiceRefDeallocate(resolve_ref);

    return TRUE;
#else
    return FALSE;
#endif
}

/* Initialize Bonjour plugin */
gboolean remmina_macos_bonjour_plugin_init(RemminaPluginService *service) {
    remmina_plugin_service = service;

#ifndef __APPLE__
    REMMINA_PLUGIN_DEBUG("macOS Bonjour plugin only available on macOS");
    return FALSE;
#endif

    REMMINA_PLUGIN_DEBUG("macOS Bonjour plugin initialized");
    return TRUE;
}

/* Cleanup Bonjour plugin */
void remmina_macos_bonjour_plugin_cleanup(void) {
    remmina_macos_bonjour_stop_discovery();

    g_slist_free_full(bonjour_context.services, (GDestroyNotify)remmina_macos_bonjour_free_service);
    bonjour_context.services = NULL;

    REMMINA_PLUGIN_DEBUG("macOS Bonjour plugin cleaned up");
}

/* GLib integration for main loop */
static gboolean bonjour_socket_callback(GIOChannel *source, GIOCondition condition, gpointer data) {
#ifdef __APPLE__
    if (condition & G_IO_IN) {
        DNSServiceErrorType error = DNSServiceProcessResult(bonjour_context.service_ref);
        if (error != kDNSServiceErr_NoError) {
            REMMINA_PLUGIN_DEBUG("Bonjour processing error: %d", error);
            return FALSE;
        }
    }
    return TRUE;
#else
    return FALSE;
#endif
}

/* Create Remmina service entries from discovered services */
static void remmina_macos_bonjour_populate_services(void) {
    GSList *iter;
    for (iter = bonjour_context.services; iter; iter = g_slist_next(iter)) {
        RemminaBonjourService *service = (RemminaBonjourService *)iter->data;

        // Resolve the service to get host and port
        if (remmina_macos_bonjour_resolve_service(service)) {
            // Create a Remmina server entry
            if (remmina_plugin_service && remmina_plugin_service->file_manager_new) {
                RemminaFile *file = remmina_plugin_service->file_manager_new();
                if (file) {
                    remmina_plugin_service->file_set_string(file, "name", service->name);
                    remmina_plugin_service->file_set_string(file, "server", service->host);
                    remmina_plugin_service->file_set_string(file, "protocol", service->protocol);
                    remmina_plugin_service->file_set_int(file, "port", service->port);

                    REMMINA_PLUGIN_DEBUG("Created server entry for: %s (%s)",
                                        service->name, service->protocol);
                }
            }
        }
    }
}