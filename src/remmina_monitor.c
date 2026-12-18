/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2016-2023 Antenore Gatta
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301, USA.
 *
 *  In addition, as a special exception, the copyright holders give
 *  permission to link the code of portions of this program with the
 *  OpenSSL library under certain conditions as described in each
 *  individual source file, and distribute linked combinations
 *  including the two.
 *  You must obey the GNU General Public License in all respects
 *  for all of the code used other than OpenSSL. *  If you modify
 *  file(s) with this exception, you may extend this exception to your
 *  version of the file(s), but you are not obligated to do so. *  If you
 *  do not wish to do so, delete this exception statement from your
 *  version. *  If you delete this exception statement from all source
 *  files in the program, then also delete it here.
 *
 */

#include "config.h"
#include "remmina_monitor.h"
#include "remmina_log.h"
#include "remmina_public.h"
#include "remmina/remmina_trace_calls.h"
#include <gdk/gdk.h>

#ifdef GDK_WINDOWING_X11
    #include <gdk/gdkx.h>
    #ifdef HAVE_XRANDR
        #include <X11/extensions/Xrandr.h>
    #endif
#endif

#ifdef GDK_WINDOWING_WAYLAND
    #ifdef HAVE_WAYLAND_CLIENT
        #include <gdk/gdkwayland.h>
        #include <wayland-client.h>
    #endif
#endif

RemminaMonitor *rm_monitor;

static void remmina_monitor_can_reach_cb (GNetworkMonitor *netmonitor, GAsyncResult *result, RemminaMonitor *monitor)
{
	g_autoptr (GError) error = NULL;

	gchar *status = NULL;

	gboolean is_reachable = g_network_monitor_can_reach_finish (netmonitor, result, &error);

	const gchar *addr_tostr = g_strdup(g_socket_connectable_to_string (monitor->addr));

	if (is_reachable) {

		REMMINA_DEBUG ("Network object %s is reachable", g_socket_connectable_to_string (monitor->addr));
		status = g_strdup ("online");

	} else {

		REMMINA_DEBUG ("Network object %s is not reachable", g_socket_connectable_to_string (monitor->addr));
		status = g_strdup ("offline");
	}

	if (g_hash_table_replace (monitor->server_status, g_strdup(addr_tostr), g_strdup(status))) {
		REMMINA_DEBUG ("Inserting %s -> %s", addr_tostr, status);
	} else {
		REMMINA_DEBUG ("Replacing %s -> %s", addr_tostr, status);
	}

	g_free (status);
}

gchar *remmina_monitor_can_reach(RemminaFile *remminafile, RemminaMonitor *monitor)
{
	TRACE_CALL(__func__);

	const gchar *server;
	const gchar *ssh_tunnel_server;
	const gchar *addr_tostr = NULL;
	gchar *status = NULL;
	gchar *ssh_tunnel_host, *srv_host;
	gint netmonit, srv_port, ssh_tunnel_port;
	const gchar *protocol;
	gint default_port = 0;


	if (!remminafile) {
		status = g_strdup ("I/O Error");
		REMMINA_DEBUG (status);
		return NULL;
	}

	netmonit = remmina_file_get_int(remminafile, "enable-netmonit", FALSE);

	if (!netmonit) {
		status = g_strdup ("Monitoring disabled");
		REMMINA_DEBUG (status);
		return NULL;
	}

	protocol = remmina_file_get_string (remminafile, "protocol");

	if (protocol && protocol[0] != '\0') {
		REMMINA_DEBUG ("Evaluating protocol %s for monitoring", protocol);
		if (g_strcmp0("RDP", protocol) == 0)
			default_port = 3389;
		if (g_strcmp0("VNC", protocol) == 0)
			default_port = 5900;
		if (g_strcmp0("GVNC", protocol) == 0)
			default_port = 5900;
		if (g_strcmp0("SPICE", protocol) == 0)
			default_port = 5900;
		if (g_strcmp0("WWW", protocol) == 0)
			default_port = 443;
		if (g_strcmp0("X2GO", protocol) == 0)
			default_port = 22;
		if (g_strcmp0("SSH", protocol) == 0)
			default_port = 22;
		if (g_strcmp0("SFTP", protocol) == 0)
			default_port = 22;
		if (g_strcmp0("EXEC", protocol) == 0)
			default_port = -1;

		if (default_port == 0) {
			status = g_strdup ("Unknown protocol");
			REMMINA_DEBUG (status);
			return NULL;
		}
		if (default_port < 0) {
			status = g_strdup ("Cannot monitor");
			REMMINA_DEBUG (status);
			return NULL;
		}

		ssh_tunnel_server = remmina_file_get_string(remminafile, "ssh_tunnel_server");
		if (remmina_file_get_int(remminafile, "ssh_tunnel_enabled", FALSE)) {
			remmina_public_get_server_port(ssh_tunnel_server, 22, &ssh_tunnel_host, &ssh_tunnel_port);
			monitor->addr = g_network_address_new (ssh_tunnel_host, ssh_tunnel_port);
			g_free(ssh_tunnel_host), ssh_tunnel_host = NULL;
		} else {
			server = remmina_file_get_string(remminafile, "server");
			remmina_public_get_server_port(server, default_port, &srv_host, &srv_port);
			monitor->addr = g_network_address_new (srv_host, srv_port);
			g_free(srv_host), srv_host = NULL;
		}
		addr_tostr = g_strdup(g_socket_connectable_to_string (monitor->addr));

		REMMINA_DEBUG ("addr is %s", addr_tostr);
		if (monitor->connected && netmonit) {
			REMMINA_DEBUG ("Testing for %s", addr_tostr);
			g_network_monitor_can_reach_async (
					monitor->netmonitor,
					monitor->addr,
					NULL,
					(GAsyncReadyCallback) remmina_monitor_can_reach_cb,
					monitor);
		}


		status = (gchar *)g_hash_table_lookup (monitor->server_status, addr_tostr);

	}

	if (!status) {
		return g_strdup(addr_tostr);
	} else
		return status;


}

gboolean remmina_network_monitor_status (RemminaMonitor *rm_monitor)
{
	TRACE_CALL(__func__);

	gboolean status = g_network_monitor_get_connectivity (rm_monitor->netmonitor);

	rm_monitor->server_status = g_hash_table_new_full(
			g_str_hash,
			g_str_equal,
			(GDestroyNotify)g_free,
			(GDestroyNotify)g_free);

	switch (status)
	{
		case G_NETWORK_CONNECTIVITY_LOCAL:
			REMMINA_DEBUG ("G_NETWORK_CONNECTIVITY_LOCAL");
			rm_monitor->connected = FALSE;
			break;

		case G_NETWORK_CONNECTIVITY_LIMITED:
			REMMINA_DEBUG ("G_NETWORK_CONNECTIVITY_LIMITED");
			rm_monitor->connected = FALSE;
			break;

		case G_NETWORK_CONNECTIVITY_PORTAL:
			REMMINA_DEBUG ("G_NETWORK_CONNECTIVITY_PORTAL");
			rm_monitor->connected = FALSE;
			break;

		case G_NETWORK_CONNECTIVITY_FULL:
			REMMINA_DEBUG ("G_NETWORK_CONNECTIVITY_FULL");
			rm_monitor->connected = TRUE;
			break;
	}

	return status;
}


RemminaMonitor *remmina_network_monitor_new (void)
{
	TRACE_CALL(__func__);

	rm_monitor = g_new0(RemminaMonitor, 1);

	rm_monitor->netmonitor = g_network_monitor_get_default ();

	return rm_monitor;
}

// monitor physical scale calculation
#if defined(GDK_WINDOWING_WAYLAND) && defined(HAVE_WAYLAND_CLIENT)

typedef struct _RemminaWaylandOutput {
	struct wl_output *	proxy;
	gint32			x;
	gint32			y;
	gint32			mode_width;
	gint32			mode_height;
	gint32			transform;
} RemminaWaylandOutput;

typedef struct _RemminaWaylandProbe {
	struct wl_event_queue * queue;
	struct wl_registry *	registry;
	GPtrArray *		outputs;
} RemminaWaylandProbe;

static void remmina_monitor_wl_geometry(void *data, struct wl_output *output, gint32 x, gint32 y,
					gint32 physical_width, gint32 physical_height, gint32 subpixel,
					const char *make, const char *model, gint32 transform)
{
	TRACE_CALL(__func__);
	RemminaWaylandOutput *wloutput = (RemminaWaylandOutput *)data;

	wloutput->x = x;
	wloutput->y = y;
	wloutput->transform = transform;
}

static void remmina_monitor_wl_mode(void *data, struct wl_output *output, guint32 flags,
				    gint32 width, gint32 height, gint32 refresh)
{
	TRACE_CALL(__func__);
	RemminaWaylandOutput *wloutput = (RemminaWaylandOutput *)data;

	if (flags & WL_OUTPUT_MODE_CURRENT) {
		wloutput->mode_width = width;
		wloutput->mode_height = height;
	}
}

static void remmina_monitor_wl_done(void *data, struct wl_output *output)
{
	TRACE_CALL(__func__);
}

static void remmina_monitor_wl_scale(void *data, struct wl_output *output, gint32 factor)
{
	TRACE_CALL(__func__);
}

/* The registry is bound to version 2 at most, so the name/description events
 * introduced by version 4 can never be delivered here. */
static const struct wl_output_listener remmina_monitor_wl_output_listener = {
	.geometry	= remmina_monitor_wl_geometry,
	.mode		= remmina_monitor_wl_mode,
	.done		= remmina_monitor_wl_done,
	.scale		= remmina_monitor_wl_scale,
};

static void remmina_monitor_wl_global(void *data, struct wl_registry *registry, guint32 name,
				      const char *interface, guint32 version)
{
	TRACE_CALL(__func__);
	RemminaWaylandProbe *probe = (RemminaWaylandProbe *)data;
	RemminaWaylandOutput *wloutput;

	if (g_strcmp0(interface, "wl_output") != 0)
		return;

	wloutput = g_new0(RemminaWaylandOutput, 1);
	wloutput->proxy = wl_registry_bind(registry, name, &wl_output_interface, MIN(version, 2u));
	if (!wloutput->proxy) {
		g_free(wloutput);
		return;
	}
	wl_output_add_listener(wloutput->proxy, &remmina_monitor_wl_output_listener, wloutput);
	g_ptr_array_add(probe->outputs, wloutput);
}

static void remmina_monitor_wl_global_remove(void *data, struct wl_registry *registry, guint32 name)
{
	TRACE_CALL(__func__);
}

static const struct wl_registry_listener remmina_monitor_wl_registry_listener = {
	.global		= remmina_monitor_wl_global,
	.global_remove	= remmina_monitor_wl_global_remove,
};

static void remmina_monitor_wl_output_free(gpointer data)
{
	TRACE_CALL(__func__);
	RemminaWaylandOutput *wloutput = (RemminaWaylandOutput *)data;

	if (wloutput->proxy)
		wl_output_destroy(wloutput->proxy);
	g_free(wloutput);
}

static void remmina_monitor_wl_probe_free(RemminaWaylandProbe *probe)
{
	TRACE_CALL(__func__);

	if (!probe)
		return;
	if (probe->outputs)
		g_ptr_array_free(probe->outputs, TRUE);
	if (probe->registry)
		wl_registry_destroy(probe->registry);
	if (probe->queue)
		wl_event_queue_destroy(probe->queue);
	g_free(probe);
}


static RemminaWaylandProbe *remmina_monitor_wl_probe_new(struct wl_display *display)
{
	TRACE_CALL(__func__);
	RemminaWaylandProbe *probe;
	struct wl_display *wrapper;

	probe = g_new0(RemminaWaylandProbe, 1);
	probe->outputs = g_ptr_array_new_with_free_func(remmina_monitor_wl_output_free);
	probe->queue = wl_display_create_queue(display);
	if (!probe->queue) {
		remmina_monitor_wl_probe_free(probe);
		return NULL;
	}

	wrapper = wl_proxy_create_wrapper(display);
	if (!wrapper) {
		remmina_monitor_wl_probe_free(probe);
		return NULL;
	}
	wl_proxy_set_queue((struct wl_proxy *)wrapper, probe->queue);
	probe->registry = wl_display_get_registry(wrapper);
	wl_proxy_wrapper_destroy(wrapper);
	if (!probe->registry) {
		remmina_monitor_wl_probe_free(probe);
		return NULL;
	}

	wl_registry_add_listener(probe->registry, &remmina_monitor_wl_registry_listener, probe);
	/* First round trip collects the globals, the second one the events sent
	 * by each bound output. */
	if (wl_display_roundtrip_queue(display, probe->queue) < 0 ||
	    wl_display_roundtrip_queue(display, probe->queue) < 0) {
		remmina_monitor_wl_probe_free(probe);
		return NULL;
	}

	return probe;
}

static double remmina_monitor_scale_wayland(GdkDisplay *display, GdkRectangle *geom)
{
	TRACE_CALL(__func__);
	struct wl_display *wl_display = gdk_wayland_display_get_wl_display(display);
	RemminaWaylandProbe *probe;
	double scale = 1.0;
	guint i;

	if (!wl_display)
		return 1.0;

	probe = remmina_monitor_wl_probe_new(wl_display);
	if (!probe)
		return 1.0;

	// finds matching wayland output
	for (i = 0; i < probe->outputs->len; i++) {
		RemminaWaylandOutput *wloutput = (RemminaWaylandOutput *)g_ptr_array_index(probe->outputs, i);
		gint32 physical_width;

		if (wloutput->x != geom->x || wloutput->y != geom->y)
			continue;
		if (wloutput->mode_width <= 0 || wloutput->mode_height <= 0)
			continue;

		// ensures calculation is compatible with screen orient
		physical_width = (wloutput->transform & 1) ? wloutput->mode_height : wloutput->mode_width;
		scale = (double)physical_width / (double)geom->width;
		break;
	}

	remmina_monitor_wl_probe_free(probe);

	return scale;
}
#endif /* GDK_WINDOWING_WAYLAND && HAVE_WAYLAND_CLIENT */

#if defined(GDK_WINDOWING_X11) && defined(HAVE_XRANDR)
static double remmina_monitor_scale_x11(GdkDisplay *display, GdkMonitor *monitor, GdkRectangle *geom)
{
	TRACE_CALL(__func__);
	Display *xdisplay = gdk_x11_display_get_xdisplay(display);
	GdkScreen *screen = gdk_display_get_default_screen(display);
	XRRScreenResources *res = NULL;
	XRROutputInfo *out_info = NULL;
	XRRCrtcInfo *crtc = NULL;
	RROutput output;
	double scale = 1.0;
	gint i, n, monitor_num = -1;

	n = gdk_display_get_n_monitors(display);
	for (i = 0; i < n; i++)
		if (gdk_display_get_monitor(display, i) == monitor) {
			monitor_num = i;
			break;
		}
	if (monitor_num < 0)
		return 1.0;

	output = gdk_x11_screen_get_monitor_output(screen, monitor_num);
	if (output == None)
		return 1.0;

	res = XRRGetScreenResourcesCurrent(xdisplay, DefaultRootWindow(xdisplay));
	if (!res)
		return 1.0;

	out_info = XRRGetOutputInfo(xdisplay, res, output);
	if (out_info && out_info->crtc != None)
		crtc = XRRGetCrtcInfo(xdisplay, res, out_info->crtc);

	if (crtc && crtc->mode != None) {
		for (i = 0; i < res->nmode; i++) {
			if (res->modes[i].id != crtc->mode)
				continue;
			// ensures calculation is compatible with screen orient
			if (crtc->rotation & (RR_Rotate_90 | RR_Rotate_270))
				scale = (double)res->modes[i].height / (double)geom->width;
			else
				scale = (double)res->modes[i].width / (double)geom->width;
			break;
		}
	}

	if (crtc)
		XRRFreeCrtcInfo(crtc);
	if (out_info)
		XRRFreeOutputInfo(out_info);
	XRRFreeScreenResources(res);

	return scale;
}
#endif /* GDK_WINDOWING_X11 && HAVE_XRANDR */

/**
 * returns physical scale of the monitor. In GTK4, this will be replaced by gdk_monitor_get_scale (unvailable in GTK3)
 */
double remmina_get_monitor_phys_scale(GdkMonitor *monitor)
{
	TRACE_CALL(__func__);
	GdkRectangle geom;
	GdkDisplay *display = gdk_monitor_get_display(monitor);

	gdk_monitor_get_geometry(monitor, &geom);
	if (geom.width <= 0 || geom.height <= 0)
		return 1;

	double scale = 1;
#if defined(GDK_WINDOWING_WAYLAND) && defined(HAVE_WAYLAND_CLIENT)
	if (GDK_IS_WAYLAND_DISPLAY(display)) {
		scale = remmina_monitor_scale_wayland(display, &geom);

		REMMINA_DEBUG("Monitor physical scale (Wayland): %d %%", (int)(scale* 100.0 + 0.5));
	}
#endif

#if defined(GDK_WINDOWING_X11) && defined(HAVE_XRANDR)
	if (GDK_IS_X11_DISPLAY(display)) {
		scale = remmina_monitor_scale_x11(display, monitor, &geom);

		REMMINA_DEBUG("Monitor physical scale (X11): %d %%", (int)(scale* 100.0 + 0.5));
	}
#endif

	return scale;
}

/**
 * returns physical scale of the widget. In GTK4, this will be replaced by gdk_monitor_get_scale (unvailable in GTK3)
 */
double remmina_protocol_widget_get_widget_scale(RemminaProtocolWidget *gp)
{
	TRACE_CALL(__func__);
	GtkWidget *widget = GTK_WIDGET(gp);
	GdkDisplay *display = gtk_widget_get_display(widget);
	GdkWindow *window = gtk_widget_get_window(widget);
	GdkMonitor *monitor;

	if (!display || !window)
		return 1.0;

	monitor = gdk_display_get_monitor_at_window(display, window);

	if (!monitor)
		return 1.0;

	return remmina_get_monitor_phys_scale(monitor);
}