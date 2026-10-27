/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "remmina_screenshot.h"
#include <stdint.h>
#include <string.h>

static gboolean legacy;
static GtkWidget *window, *connection, *scrolled;

static gboolean draw_pattern(GtkWidget *widget, cairo_t *cr, gpointer data)
{
	gint width = gtk_widget_get_allocated_width(widget);
	gint height = gtk_widget_get_allocated_height(widget);
	cairo_set_source_rgb(cr, 1, 0, 0);
	cairo_paint(cr);
	cairo_set_source_rgb(cr, 0, 1, 0);
	cairo_rectangle(cr, width / 2, 0, width - width / 2, height);
	cairo_fill(cr);
	return TRUE;
}

static void check_image(void)
{
	cairo_surface_t *surface;
	GdkPixbuf *pixbuf;
	gint scale = gtk_widget_get_scale_factor(connection);
	gint width = gtk_widget_get_allocated_width(connection) * scale;
	gint height = gtk_widget_get_allocated_height(connection) * scale;

	if (legacy) {
		GdkWindow *source = gtk_widget_get_window(connection);
		pixbuf = gdk_pixbuf_get_from_window(source, 0, 0,
			gdk_window_get_width(source), gdk_window_get_height(source));
		g_assert_nonnull(pixbuf);
		g_object_unref(pixbuf);
		return;
	}
	surface = remmina_screenshot_render(connection);
	g_assert_nonnull(surface);
	g_assert_cmpint(cairo_image_surface_get_width(surface), ==, width);
	g_assert_cmpint(cairo_image_surface_get_height(surface), ==, height);
	cairo_surface_flush(surface);
	unsigned char *pixels = cairo_image_surface_get_data(surface);
	int stride = cairo_image_surface_get_stride(surface);
	/* Check both ends of the last row, far outside the visible viewport. */
	uint32_t *last_row = (uint32_t *)(pixels + (height - 1) * stride);
	g_assert_cmphex(last_row[0] & 0xffffff, ==, 0xff0000);
	g_assert_cmphex(last_row[width - 1] & 0xffffff, ==, 0x00ff00);
	/* Clipboard conversion must retain the full image, including HiDPI. */
	pixbuf = gdk_pixbuf_get_from_surface(surface, 0, 0, width, height);
	g_assert_nonnull(pixbuf);
	g_assert_cmpint(gdk_pixbuf_get_width(pixbuf), ==, width);
	g_assert_cmpint(gdk_pixbuf_get_height(pixbuf), ==, height);
	g_object_unref(pixbuf);
	cairo_surface_destroy(surface);
}

static gboolean capture(gpointer data)
{
	check_image();
	GtkAdjustment *h = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(scrolled));
	GtkAdjustment *v = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scrolled));
	gtk_adjustment_set_value(h, 500);
	gtk_adjustment_set_value(v, 400);
	check_image();
	gtk_widget_hide(connection);
	g_assert_null(remmina_screenshot_render(connection));
	g_print("PASS: oversized capture, scrolled capture, edge pixels, clipboard conversion, hidden widget (scale %d)\n",
		gtk_widget_get_scale_factor(connection));
	gtk_widget_destroy(window);
	gtk_main_quit();
	return G_SOURCE_REMOVE;
}

int main(int argc, char **argv)
{
	legacy = argc > 1 && strcmp(argv[1], "--legacy") == 0;
	gtk_init(&argc, &argv);
	window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
	gtk_window_set_title(GTK_WINDOW(window), "Remmina screenshot regression test");
	gtk_window_set_default_size(GTK_WINDOW(window), 320, 240);
	scrolled = gtk_scrolled_window_new(NULL, NULL);
	connection = gtk_event_box_new();
	GtkWidget *drawing = gtk_drawing_area_new();
	gtk_widget_set_size_request(connection, 6400, 2160);
	gtk_container_add(GTK_CONTAINER(connection), drawing);
	gtk_container_add(GTK_CONTAINER(scrolled), connection);
	gtk_container_add(GTK_CONTAINER(window), scrolled);
	g_signal_connect(drawing, "draw", G_CALLBACK(draw_pattern), NULL);
	gtk_widget_show_all(window);
	g_timeout_add(500, capture, NULL);
	gtk_main();
	return 0;
}
