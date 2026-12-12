/*
 * remmina-plugin-ard - a plugin for The Remmina GTK+ Remote Desktop Client
 *
 * Copyright (C) 2026 Remmina ARD plugin authors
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
 * In addition, as a special exception, the copyright holders give
 * permission to link the code of portions of this program with the
 * OpenSSL library under certain conditions as described in each
 * individual source file, and distribute linked combinations
 * including the two.
 *
 * This plugin is based on the work, uses concepts and findings of the iShareScreen
 * project (https://github.com/renegadelink/iShareScreen)
 */

/*
 * ard_media.h — 0x1c AVCMediaStream negotiation + UDP/SRTP H.264 media (single-tile subset).
 */

#ifndef ARD_MEDIA_H
#define ARD_MEDIA_H

#include "ard_internal.h"

/* ------------------------------------------------------------------ */
/*  Cross-TU symbols provided by ard_protocol.c (not in the internal   */
/*  header)                                                            */
/* ------------------------------------------------------------------ */

extern const gint32 HP_ENCODINGS_FULL[];
extern const guint16 ARD_HP_ENC_COUNT;

void ard_build_set_encodings(guint8 *out, const gint32 *list, guint16 n);
void ard_build_fbu_request(guint8 *out, guint8 inc, guint16 x, guint16 y,
		guint16 w, guint16 h);
void ard_dispatch_message(ArdSession *s, const guint8 *msg, gsize len);

/* ------------------------------------------------------------------ */
/*  Media lifecycle                                                    */
/* ------------------------------------------------------------------ */

/* Idempotent. Bind the UDP control (server port) + video (port+1)
 * sockets INADDR_ANY with SO_REUSEADDR and a 4 MB receive buffer,
 * resolve the server IPv4 address, and start the 100 ms NAT-punch
 * thread. Called once, before ard_session_connect(). */
void ard_media_prepare(ArdSession *s);

/* fix-1: the MAIN-THREAD commit — called from ard_redraw_poll (GTK main
 * loop, every 16 ms) immediately before drawing.  Consumes the convert
 * thread's per-tile strip rings into the canvas under ONE buffer_mutex
 * hold + ONE dirty, choosing the commit timestamp from ACTIVE tiles only
 * (produced a frame in the last 100 ms), so commit + paint run on one
 * display cadence (no beat) and tiles stay timestamp-coherent.  Safe to
 * call when no media is attached (no-op). */
void ard_media_commit_strips(ArdSession *s);

/* The full 0x1c offer/answer + initial-burst + decoder startup, run on
 * the negotiation TCP (record layer already active). Returns
 * ARD_OK, ARD_ERR_TRANSPORT, or ARD_ERR_MEDIA_STARVED (retryable:
 * the caller RSTs the TCP and re-handshakes). */
ArdError ard_media_negotiate(ArdSession *s);

/* Idempotent. Stop punch/RX/TX threads, close the UDP sockets, free
 * SRTP/decoder state. Safe from ard_session_free() regardless of how
 * far negotiate got. */
void ard_media_stop(ArdSession *s);

/* Re-offer the media session (0x1c) with the SAME SRTP keys after a
 * 0x451 geometry change, so the server restarts its encoder at the new
 * canvas. Returns 1
 * on a successful send, 0 otherwise.  Safe to call when media is not
 * active (it then no-ops). */
int ard_media_reoffer(ArdSession *s);

#endif /* ARD_MEDIA_H */
