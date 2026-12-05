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

#ifndef ARD_SINK_H
#define ARD_SINK_H

#include <glib.h>

G_BEGIN_DECLS

typedef struct _ArdSink ArdSink;

/* Open the best available local audio sink (S16LE 48 kHz stereo):
 * PulseAudio when present (per-app volume/mixer integration), else
 * ALSA (dlopen'd libasound — the universal kernel audio path that
 * works even when PulseAudio is not installed).  The backend is chosen
 * internally; the user only sees an on/off "Play remote audio" switch.
 * Returns NULL if neither is usable — the caller treats that as "remote
 * audio off" and continues without it.  This is the preferred
 * constructor; ard_sink_pulse_new() is the PulseAudio-only variant. */
ArdSink *ard_sink_new(void);

/* Open a "remmina-ard" stream (S16LE 48 kHz stereo) on the default
 * PulseAudio server and start the mainloop's own thread.
 * Returns NULL (after ~2 s) if PulseAudio is unavailable — the caller
 * treats that as "remote audio off" and continues without it. */
ArdSink *ard_sink_pulse_new(void);

/* Release the sink (stop the consumer thread; for Pulse disconnect
 * stream/context, for ALSA close the PCM device and drop the dlopen'd
 * libasound). Idempotent. */
void ard_sink_free(ArdSink *s);

/* Append interleaved stereo int16 PCM (48 kHz) to the internal ring and
 * nudge the active consumer (Pulse write callback, or the ALSA drain
 * thread).  Non-blocking; on overflow the OLDEST frames are dropped
 * (lowest latency).  Underruns are recovered/filled by the backend —
 * reference behaviour (iShareScreen audio worklet). */
void ard_sink_write(ArdSink *s, const gint16 *pcm, gsize n_frames);

/* frames_pcm / frames_silence: 48 kHz stereo frames written to the
 * stream (either real PCM or silence-fill). */
void ard_sink_stats(ArdSink *s, guint64 *frames_pcm, guint64 *frames_silence);

/* Consumer-path diagnostics:
 *  cb_calls   — Pulse write-callback invocations (0 = server never asked
 *               for data → buffer not consumed);
 *  ring_bytes — PCM bytes the producer appended to the internal ring;
 *  write_skip — producer writes dropped because the stream was not READY;
 *  write_fail — pa_stream_write() error returns;
 *  cb_last_rc — last pa_stream_write() return (0 = OK). */
void ard_sink_diag(ArdSink *s, guint64 *cb_calls, guint64 *ring_bytes,
	guint64 *write_skip, guint64 *write_fail, gint *cb_last_rc);

G_END_DECLS
#endif	/* ARD_SINK_H */
