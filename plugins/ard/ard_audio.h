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

#ifndef ARD_AUDIO_H
#define ARD_AUDIO_H

#include <glib.h>
#include "ard_sink.h"

G_BEGIN_DECLS

typedef struct _ArdAudio ArdAudio;

typedef struct {
	guint64 au_received;	/* AUs pushed into the input queue */
	guint64 au_decoded;	/* AUs decoded to PCM successfully */
	guint64 au_silence;	/* decoded AUs that were the 4-zero-byte
				  * silence AU (reference convention) */
	guint64 au_decode_fail;	/* decode failures (dropped → sink
				  * underrun fills silence) */
	guint64 au_dropped;	/* input queue full at feed time */
} ArdAudioStats;

/* Create the decode pipeline (Fraunhofer libfdk-aac AAC-ELD-SBR decoder
 * + sink + audio thread).  libfdk-aac is loaded at RUN TIME with
 * dlopen() (libfdk-aac.so.2) and is an OPTIONAL dependency — never a
 * NEEDED entry — so the plugin builds and runs without it (video and GUI
 * unaffected); when it is present and is an ELD-SBR-capable build, remote
 * audio is enabled.  See plugins/ard/FDK_AAC.md for how to obtain the
 * library.
 * Returns NULL if libfdk-aac is unavailable, or it rejects the Mac's
 * AudioSpecificConfig (non-ELD build), or the decoder fails to start;
 * takes ownership of `sink` either way. */
ArdAudio *ard_audio_new(ArdSink *sink);

/* Stop the thread, drain the queue, close the decoder, release the
 * sink.  Idempotent. */
void ard_audio_free(ArdAudio *a);

/* Push one SRTP-unprotected PT=101 access unit (raw AAC-ELD, 480
 * samples / 20 ms; no AU-headers/RED; silence AU = 4 zero bytes).
 * Non-blocking — drops the AU if the input queue is full. */
void ard_audio_feed(ArdAudio *a, const guint8 *au, gsize au_len);

void ard_audio_stats(ArdAudio *a, ArdAudioStats *st);

/* Sink counters (see ard_sink_stats). */
void ard_audio_sink_stats(ArdAudio *a, guint64 *frames_pcm,
	guint64 *frames_silence);

/* Sink consumer-path diagnostics (see ard_sink_diag). */
void ard_audio_sink_diag(ArdAudio *a, guint64 *cb_calls, guint64 *ring_bytes,
	guint64 *write_skip, guint64 *write_fail, gint *cb_last_rc);

G_END_DECLS
#endif	/* ARD_AUDIO_H */
