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

/* Feed one reassembled NAL. Returns 1 if the decoder emitted a frame as a
 * result (latched for ard_decoder_take_frame), 0 otherwise (skipped type,
 * waiting for keyframe, or no output). */
int ard_decoder_feed_nalu(ArdDecoder *d, const guint8 *nalu, gsize len);

/* Take the latched frame (BGRA, tight w*4 stride). Returns 1 and fills
 * pointers into an internal buffer (valid until the next feed), or 0 if
 * no frame is latched. */
int ard_decoder_take_frame(ArdDecoder *d,
	const guint8 **bgra, int *w, int *h);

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

#endif /* ARD_DECODE_H */
