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
 * H.264 decode (libavcodec, software path) 
 *   set_params / _build_extradata / _ensure_codec_locked
 *   feed_nalu (await-key gate, direct Annex-B packet, no parser)
 *   _patch_avc_sps_dpb (max_num_ref_frames → 16, level_idc → 6.0)
 *
 * Single-tile v1: feed NALs of one access unit, then take the last frame
 * emitted (ard_decoder_take_frame).
 */

#ifndef ARD_DECODE_H
#define ARD_DECODE_H

#include <glib.h>

typedef struct ArdDecoder ArdDecoder;

ArdDecoder *ard_decoder_new(void);
void ard_decoder_free(ArdDecoder *d);

/* Install SPS/PPS (from a 0x92 avcC config) and restart: drops the codec
 * context, re-arms the await-key gate. */
void ard_decoder_set_params(ArdDecoder *d,
	const guint8 *sps, gsize sps_len, const guint8 *pps, gsize pps_len);

/* HEVC: VPS + SPS + all PPS (in-band NALUs, 2-byte headers as received).
 * Builds the Annex-B extradata and re-roots the decoder on HEVC. */
void ard_decoder_set_params_hevc(ArdDecoder *d,
	const guint8 *vps, gsize vps_len,
	const guint8 *sps, gsize sps_len,
	const guint8 *const *ppss, const gsize *pps_lens, gint n_pps);

/* Feed one reassembled NAL. Returns 1 if the decoder emitted a frame as a
 * result (latched for ard_decoder_take_frame), 0 otherwise (skipped type,
 * waiting for keyframe, or no output). */
int ard_decoder_feed_nalu(ArdDecoder *d, const guint8 *nalu, gsize len);

/* Caller-assigned pts (multi-tile routing: the media layer maps the
 * decoded frame's pts back to its tile). pts < 0 = legacy internal
 * counter. */
int ard_decoder_feed_nalu_pts(ArdDecoder *d, const guint8 *nalu, gsize len,
	int64_t pts);

/* Take the latched frame (BGRA, tight w*4 stride). Returns 1 and fills
 * pointers into an internal buffer (valid until the next feed), or 0 if
 * no frame is latched. */
int ard_decoder_take_frame(ArdDecoder *d,
	const guint8 **bgra, int *w, int *h);

/* take_frame + the latched frame's pts (-1 = none/legacy). */
int ard_decoder_take_frame_pts(ArdDecoder *d,
	const guint8 **bgra, int *w, int *h, int64_t *pts_out);

/* Timing telemetry: accumulated send+receive (decode) time, latch
 * (sws_scale) time, and emitted-frame count (stop-time averages). */
void ard_decoder_timing_get(ArdDecoder *d, gint64 *decode_us,
	gint64 *latch_us, guint *frames);

/* Raw mode (multi-tile HEVC): skip the sws latch; the decoded YUV frame
 * stays available via ard_decoder_take_raw_pts for the convert/publish
 * thread.  Keeps the decode worker decode-only (~4.5 ms/AU). */
void ard_decoder_set_raw_mode(ArdDecoder *d, int on);

/* Take the last decoded frame in native (YUV) form: plane pointers +
 * linesizes (valid until the next feed), w, h, pts.  Consumes the frame
 * (a second call before the next feed returns 0). */
int ard_decoder_take_raw_pts(ArdDecoder *d, const guint8 **data,
	int *linesize, int *w, int *h, int64_t *pts_out);

/* Non-zero while the decoder is still waiting for its first keyframe
 * (armed at construction and after every set_params). The media layer
 * uses this to decide whether a post-burst FIR is owed. */
int ard_decoder_awaiting_key(ArdDecoder *d);

/* Non-zero if the most recent ard_decoder_feed_nalu decoded a frame whose
 * AVFrame.decode_error_flags were set (a truncated slice / bad reference —
 * the "flat green" concealment). In that case the decoder re-armed its
 * await-key gate and did NOT emit the frame. The media layer reads this
 * after each feed to arm the loss-recovery gate (FIR / force-all). */
int ard_decoder_last_corrupt(ArdDecoder *d);

/* Read-and-clear the libavcodec missing-ref / bad-NAL counter (see
 * ard_decode.c: those errors surface only via av_log, frames come out
 * with err=0 — the media layer polls this to arm the FIR gate). */
gint ard_decoder_missing_ref_reset(void);

/* Peek (no clear) — snapshot around a feed to detect a concealed
 * frame and hide it at the publish boundary. */
gint ard_decoder_missing_ref_peek(void);

/* Decode-only mode (burst DPB seed): receive + drain frames so the
 * DPB advances, but skip the sws+memcpy latch.  Set for the burst
 * cache feed, clear after. */
void ard_decoder_set_suppress_latch(ArdDecoder *d, gint on);

#endif /* ARD_DECODE_H */
