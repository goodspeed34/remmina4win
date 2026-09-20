/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "remmina_screenshot.h"

cairo_surface_t *remmina_screenshot_render(GtkWidget *widget)
{
	cairo_surface_t *surface;
	cairo_t *cr;
	cairo_status_t status;
	gint width, height, scale;

	g_return_val_if_fail(GTK_IS_WIDGET(widget), NULL);
	if (!gtk_widget_is_drawable(widget))
		return NULL;

	width = gtk_widget_get_allocated_width(widget);
	height = gtk_widget_get_allocated_height(widget);
	scale = gtk_widget_get_scale_factor(widget);
	if (width <= 0 || height <= 0 || scale <= 0 ||
	    width > G_MAXINT / scale || height > G_MAXINT / scale)
		return NULL;

	surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, width * scale, height * scale);
	if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(surface);
		return NULL;
	}
	cairo_surface_set_device_scale(surface, scale, scale);
	cr = cairo_create(surface);
	/* A scrolled child can exceed its native window's backing buffer. Draw
	 * the widget instead of reading pixels from that window, especially on
	 * Wayland where the child shares the toplevel's backing surface. */
	gtk_widget_draw(widget, cr);
	status = cairo_status(cr);
	cairo_destroy(cr);
	if (status != CAIRO_STATUS_SUCCESS ||
	    cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(surface);
		return NULL;
	}
	return surface;
}
