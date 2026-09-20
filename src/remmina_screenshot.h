/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <gtk/gtk.h>

/* Returns an owned image surface, or NULL if the widget cannot be captured. */
cairo_surface_t *remmina_screenshot_render(GtkWidget *widget);
