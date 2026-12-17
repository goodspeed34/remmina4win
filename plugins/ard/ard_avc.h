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

#ifndef ARD_AVCS_H
#define ARD_AVCS_H

#include <glib.h>

/* One RTP payload / NAL: a pointer + length (not NUL-terminated). */
typedef struct {
	const guint8 *data;
	gsize len;
} ArdBuf;

#define ARD_H264_NAL_NON_IDR  1
#define ARD_H264_NAL_IDR      5
#define ARD_H264_NAL_SPS      7
#define ARD_H264_NAL_PPS      8
#define ARD_H264_NAL_STAP_A   24
#define ARD_H264_NAL_FU_A     28
#define ARD_H264_NAL_FU_B     29
#define ARD_APPLE_CONFIG_MARK 0x92

/* HEVC (Apple's RTP: RFC 7798 + DONL deviations — see ard_avc.c).
 * NAL types live in the 2-byte header: type = (b0 >> 1) & 0x3F. */
#define ARD_HEVC_NAL_VPS      32
#define ARD_HEVC_NAL_SPS      33
#define ARD_HEVC_NAL_PPS      34
#define ARD_HEVC_NAL_AGGREGATION 48
#define ARD_HEVC_NAL_FRAGMENTATION 49
#define ARD_HEVC_NAL_IRAP_LO  16	/* BLA_W_LP .. CRA_NUT = keyframes */
#define ARD_HEVC_NAL_IRAP_HI  21

/* Reassemble an access unit (RTP payloads, in arrival order) into complete
 * NALs — AVC (RFC 6184) or HEVC (Apple DONL deviations; is_hevc). Returns
 * a GPtrArray of GByteArray, or NULL if no NAL was produced. Caller frees
 * the array and its elements. flush_partial: emit a still-open FU buffer as
 * a truncated NAL (degraded-flush path — tail lost on the wire).
 * ap_donl / fu_donl (HEVC only, per packet type): 1 = reference format
 * (DONL present — LTRP on), 2 = no-DONL layout, 0 = treat as 1. */
GPtrArray *ard_reassemble_video(const ArdBuf *payloads, gint n_payloads,
	gint flush_partial, gint is_hevc, gint ap_donl, gint fu_donl);

/* True if a single NAL re-roots the DPB (type 5, or type 1 with
 * slice_type ∈ {2,7} after EPB-stripping). */
int ard_nal_is_keyframe(const guint8 *nalu, gsize len);

/* HEVC counterpart: IRAP types 16..21 (BLA_W_LP .. CRA_NUT). */
int ard_nal_is_keyframe_hevc(const guint8 *nalu, gsize len);

/* True if any NAL in the array is a keyframe. */
int ard_au_is_keyframe(const GPtrArray *nals);
int ard_au_is_keyframe_hevc(const GPtrArray *nals);

/* True if the AU carries an in-band SPS (type 7) — then SPS/PPS must NOT
 * be re-prepended by the decoder (macOS sends in-band keyframes). */
int ard_au_has_sps(const GPtrArray *nals);

/* Parse a 0x92 config packet: avc1 sample entry → avcC box → first SPS and
 * first PPS. Output GByteArrays are newly allocated (caller frees).
 * Returns 1 on success. */
int ard_parse_avc_config(const guint8 *payload, gsize len,
	GByteArray **sps_out, GByteArray **pps_out);

#endif /* ARD_AVCS_H */
