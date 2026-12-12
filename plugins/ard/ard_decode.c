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

#include "ard_decode.h"
#include "ard_avc.h"
#include "ard_internal.h"
#include <string.h>
#include <stdlib.h>
#include <libavcodec/avcodec.h>
#include <libavutil/pixfmt.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>

#define ARD_NAL_START_CODE 0x00000001u

/* ARD_DUMP=1 → append extradata + every fed NAL to /tmp/ard_dump.h264
 * (compile with -DARD_DEBUG_DECODE to include the dump path) */
#ifdef ARD_DEBUG_DECODE
static FILE *
ard_dump_fp(void)
{
	static FILE *fp = NULL;
	static int inited = 0;
	if (!inited)
	{
		inited = 1;
		if (g_getenv("ARD_DUMP") != NULL)
			fp = fopen("/tmp/ard_dump.h264", "wb");
	}
	return fp;
}
static void
ard_dump_bytes(const guint8 *p, gsize n)
{
	FILE *fp = ard_dump_fp();
	if (fp && p && n)
	{
		fwrite(p, 1, n, fp);
		fflush(fp);
	}
}
#endif

struct ArdDecoder
{
	AVCodecContext *ctx;
	AVFrame *frame;
	struct SwsContext *sws;

	GByteArray *sps;    /* cached, as received (unpatched) */
	GByteArray *pps;    /* cached (first PPS) */
	int have_params;
	int await_key;      /* armed at construction and after set_params */

	/* Codec family: 0 = AVC (extradata built from sps/pps), 1 = HEVC
	 * (Annex-B VPS+SPS+PPS extradata built by set_params_hevc — what
	 * libavcodec's HEVC decoder expects for raw-NALU init; reference
	 * iShareScreen hevc.py _build_extradata). */
	int is_hevc;
	GByteArray *hevc_extradata;

	int64_t pts;

	/* latched last emitted frame (BGRA, tight w*4 stride) */
	guint8 *bgra;
	gsize bgra_size;
	int fw, fh;
	int have_frame;
	int64_t latched_pts;  /* pts of the latched frame (media layer routes
			       * per-tile frames by it; -1 = none/legacy) */
	gint suppress_latch;  /* decode-only mode (burst DPB seed): receive
			       * + drain frames so libavcodec's DPB advances,
			       * but SKIP the expensive sws+memcpy latch — the
			       * reference's feed_burst decodes-only and the
			       * consumer publishes later via get_frame() */
	int last_corrupt;   /* set per feed: last emitted frame had decode_error_flags */

	/* Raw mode (multi-tile HEVC): skip the sws latch entirely; the
	 * decoded YUV frame stays in d->frame for ard_decoder_take_raw_pts
	 * and the YUV->BGRA conversion moves to the convert/publish thread
	 * (the decode worker must not pay the ~1 ms sws per AU — that put
	 * it at 7 ms/AU = 143/s, below the Mac's ~160/s, so it dropped
	 * frames -> flicker; reference keeps its worker decode-only). */
	int raw_mode;
	int have_raw;
	int raw_w, raw_h;
	int64_t raw_pts;
	/* Stable copy of the raw YUV planes (see the RAW branch): the next
	 * receive_frame EAGAIN unrefs d->frame and NULLs data[], so the raw
	 * frame must be copied out before that happens. */
	guint8 *raw_buf;
	gsize raw_buf_size;

	/* Timing telemetry: where the ~7 ms/task go (worker capped ~143
	 * AUs/s vs the Mac's ~163).  decode = send+receive loop (incl.
	 * latch); latch = the sws_scale portion; decode-only = dec-lat. */
	gint64 tm_decode_us;
	gint64 tm_latch_us;
	guint tm_frames;

	GRecMutex lock;
};

/* libavcodec reports "Could not find ref with POC" / "Error parsing NAL
 * unit" ONLY via av_log — the affected frames still come out with
 * decode_error_flags=0, so the media-layer quality gate never arms and
 * recovery waits for the slow FIR cadence (observed 2026-12-06 bad AP:
 * 154 missing-AU cascades × ~4 s flicker vs 11 FIRs per session).
 * Reference iShareScreen decodes HEVC through VideoToolbox, where
 * missing refs surface via the decoder API and its FIR path re-roots the
 * broken P-chain promptly (session.py _flush_group comment). Mirror that:
 * install an av_log callback that counts those two messages; the media
 * layer reads+resets the counter to arm the gate (→ fast FIR).
 *
 * NOTE: there is NO public av_log_get_callback() — using it produced an
 * UNDEF symbol that lazy binding deferred to connection time (crash,
 * 2026-12-06).  We therefore replace the callback WITHOUT chaining and
 * re-emit every message to stderr ourselves (the default callback's
 * audience); the two watched messages are counted, not re-emitted
 * twice.  The format STRINGS are scanned (libavcodec passes the template
 * as fmt), so `ap` stays untouched for the re-emission. */
static volatile gint ard_av_bad_nalu = 0;
static gint ard_av_log_installed = 0;

static void
ard_av_log_cb(void *avcl, int level, const char *fmt, va_list ap)
{
	(void)avcl; (void)level;
	if (fmt != NULL &&
	    (strstr(fmt, "Could not find ref") != NULL ||
	     strstr(fmt, "Error parsing NAL unit") != NULL)) {
		char buf[512];
		va_list ap2;

		g_atomic_int_inc(&ard_av_bad_nalu);
		/* Re-emit the watched messages too (diagnostic): the POC
		 * values in "Could not find ref with POC N" distinguish
		 * LTRP-ack poisoning (same POC across tiles) from natural
		 * DPB blips (different POCs per tile) — the reference's
		 * two failure modes. */
		va_copy(ap2, ap);
		vsnprintf(buf, sizeof(buf), fmt, ap2);
		va_end(ap2);
		fputs(buf, stderr);
		fputc('\n', stderr);
		return;
	}
	if (fmt != NULL) {
		char buf[512];
		va_list ap2;
		va_copy(ap2, ap);
		vsnprintf(buf, sizeof(buf), fmt, ap2);
		va_end(ap2);
		fputs(buf, stderr);
		fputc('\n', stderr);
	}
}

/* Read-and-clear the missing-ref/bad-NAL counter (media layer). */
gint
ard_decoder_missing_ref_reset(void)
{
	return g_atomic_int_exchange(&ard_av_bad_nalu, 0);
}

/* Peek (no clear) — the media layer snapshots this around a feed to
 * detect "this frame came out with a missing ref" and HIDE it at the
 * publish boundary (reference get_frame(): show the previous-good
 * frame instead of grey/concealed fill — the flicker fix). */
gint
ard_decoder_missing_ref_peek(void)
{
	return g_atomic_int_get(&ard_av_bad_nalu);
}

/* Decode-only mode (burst DPB seed): receive + drain frames so
 * libavcodec's DPB advances, but skip the expensive sws+memcpy latch.
 * The reference's feed_burst decodes-only; the consumer publishes
 * later.  Set for the burst cache feed, clear after. */
void
ard_decoder_set_suppress_latch(ArdDecoder *d, gint on)
{
	if (d == NULL)
		return;
	g_rec_mutex_lock(&d->lock);
	d->suppress_latch = on ? 1 : 0;
	g_rec_mutex_unlock(&d->lock);
}

ArdDecoder *
ard_decoder_new(void)
{
	ArdDecoder *d = g_new0(ArdDecoder, 1);
	d->frame = av_frame_alloc();
	d->await_key = 1;
	d->pts = 0;
	g_rec_mutex_init(&d->lock);
	if (g_atomic_int_compare_and_exchange(&ard_av_log_installed, 0, 1))
		av_log_set_callback(ard_av_log_cb);
	return d;
}

void
ard_decoder_free(ArdDecoder *d)
{
	if (d == NULL)
		return;
	g_rec_mutex_lock(&d->lock);
	if (d->ctx)
		avcodec_free_context(&d->ctx);
	if (d->frame)
		av_frame_free(&d->frame);
	if (d->sws)
		sws_freeContext(d->sws);
	/* NULL-safe: d->sps/d->pps are NULL until set_params ran — a bare
	 * g_byte_array_free(NULL) would trip a glib CRITICAL → g_log, and
	 * in this CPython-embedded process that can deadlock (see
	 * ard_bafree in ard_internal.h). */
	ard_bafree(&d->sps);
	ard_bafree(&d->pps);
	ard_bafree(&d->hevc_extradata);
	g_free(d->bgra);
	g_free(d->raw_buf);
	g_rec_mutex_unlock(&d->lock);
	g_rec_mutex_clear(&d->lock);
	g_free(d);
}

/* ------------------------------------------------------------------ */
/*  SPS DPB patch                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
	const guint8 *bits;   /* 0/1 array */
	gsize nbits;
	gsize pos;
} SpsBits;

static int
sps_u(SpsBits *b, guint n, guint *val_out)
{
	guint v = 0, i;
	if (b->pos + n > b->nbits)
		return -1;
	for (i = 0; i < n; i++)
		v = (v << 1) | b->bits[b->pos + i];
	b->pos += n;
	*val_out = v;
	return 0;
}

static int
sps_ue(SpsBits *b, gsize *start_out, gsize *end_out, guint *val_out)
{
	gsize start = b->pos;
	guint z = 0;
	while (b->pos < b->nbits)
	{
		if (b->bits[b->pos])
			break;
		z++;
		b->pos++;
		if (z > 24)
			return -1;
	}
	if (b->pos >= b->nbits)
	{
		b->pos = start;
		return -1;
	}
	b->pos++;
	{
		guint v = (1u << z) - 1;
		if (z > 0)
		{
			guint rest;
			if (sps_u(b, z, &rest) != 0)
			{
				b->pos = start;
				return -1;
			}
			v += rest;
		}
		*val_out = v;
	}
	*start_out = start;
	*end_out = b->pos;
	return 0;
}

static int
sps_profile_in_list(guint profile)
{
	static const guint profiles[] = {
		100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135
	};
	guint i;
	for (i = 0; i < G_N_ELEMENTS(profiles); i++)
	{
		if (profiles[i] == profile)
			return 1;
	}
	return 0;
}

/* Returns a new GByteArray: sps unchanged or patched. Never fails. */
static GByteArray *
patch_avc_sps_dpb(const guint8 *sps, gsize len)
{
	GByteArray *bits;      /* MSB-first bit list of sps[1:] */
	SpsBits b;
	gsize level_start = 0;
	gsize ms = 0, me = 0;
	guint v;
	int i;

	if (g_strcmp0(g_getenv("ISS_AVC_SPS_PATCH"), "0") == 0)
	{
		GByteArray *c = g_byte_array_new();
		g_byte_array_append(c, sps, len);
		return c;
	}
	if (len < 4 || (sps[0] & 0x1f) != 7)
	{
		GByteArray *c = g_byte_array_new();
		g_byte_array_append(c, sps, len);
		return c;
	}

	bits = g_byte_array_new();
	for (i = 1; i < (int)len; i++)
	{
		guint k;
		/* k is guint (unsigned) — "k >= 0" is always true, so the original
		 * "for (k=7; k>=0; k--)" loop never terminated and appended bits
		 * forever until g_byte_array len overflowed (SIGTRAP). Iterate
		 * 0..7 and extract bit (7-k): same MSB-first order, bounded. */
		for (k = 0; k < 8; k++)
		{
			guint8 bit = (sps[i] >> (7 - k)) & 1;
			g_byte_array_append(bits, &bit, 1);
		}
	}

	b.bits = bits->data;
	b.nbits = bits->len;
	b.pos = 0;

	if (sps_u(&b, 8, &v) != 0 ||           /* profile */
		sps_u(&b, 8, &v) != 0 ||           /* constraint flags */
		sps_u(&b, 8, &v) != 0 ||           /* level_idc (placeholder) */
		sps_ue(&b, &ms, &me, &v) != 0)     /* seq_parameter_set_id */
	{
		g_byte_array_free(bits, TRUE);
		goto unchanged;
	}
	level_start = b.pos - 8 - (me - ms);   /* recompute below instead */
	/* recompute level_start properly: it is the position BEFORE the level u8 */
	{
		/* we consumed profile(8)+flags(8); level starts right there */
		/* re-derive: level_start = pos after flags = 16 */
		level_start = 16;
	}

	if (sps_profile_in_list(sps[1]))
	{
		guint cfi;
		if (sps_ue(&b, &ms, &me, &cfi) != 0)
		{
			g_byte_array_free(bits, TRUE);
			goto unchanged;
		}
		if (cfi == 3 && sps_u(&b, 1, &v) != 0)
		{
			g_byte_array_free(bits, TRUE);
			goto unchanged;
		}
		if (sps_ue(&b, &ms, &me, &v) != 0 ||    /* bit_depth_luma_minus8 */
			sps_ue(&b, &ms, &me, &v) != 0 ||    /* bit_depth_chroma_minus8 */
			sps_u(&b, 1, &v) != 0 ||            /* qpprime */
			sps_u(&b, 1, &v) != 0)              /* scaling matrix present? */
		{
			g_byte_array_free(bits, TRUE);
			goto unchanged;
		}
		if (v)
		{
			/* scaling lists present — don't attempt surgery */
			g_byte_array_free(bits, TRUE);
			goto unchanged;
		}
	}

	if (sps_ue(&b, &ms, &me, &v) != 0)   /* log2_max_frame_num_minus4 */
	{
		g_byte_array_free(bits, TRUE);
		goto unchanged;
	}
	if (sps_ue(&b, &ms, &me, &v) != 0)   /* pic_order_cnt_type */
	{
		g_byte_array_free(bits, TRUE);
		goto unchanged;
	}
	{
		guint poc = v;
		if (poc == 0)
		{
			if (sps_ue(&b, &ms, &me, &v) != 0)
			{
				g_byte_array_free(bits, TRUE);
				goto unchanged;
			}
		}
		else if (poc == 1)
		{
			guint n;
			if (sps_u(&b, 1, &v) != 0 ||
				sps_ue(&b, &ms, &me, &v) != 0 ||
				sps_ue(&b, &ms, &me, &v) != 0 ||
				sps_ue(&b, &ms, &me, &n) != 0)
			{
				g_byte_array_free(bits, TRUE);
				goto unchanged;
			}
			{
				guint j;
				for (j = 0; j < n; j++)
				{
					if (sps_ue(&b, &ms, &me, &v) != 0)
					{
						g_byte_array_free(bits, TRUE);
						goto unchanged;
					}
				}
			}
		}
	}
	if (sps_ue(&b, &ms, &me, &v) != 0)   /* max_num_ref_frames */
	{
		g_byte_array_free(bits, TRUE);
		goto unchanged;
	}
	{
		guint mnrf = v;
		GArray *new_bits;

		new_bits = g_array_new(FALSE, FALSE, 1);
		if (mnrf < 16)
		{
			/* ue(16) = 9 bits: 0000 10001 */
			static const guint8 enc[9] = { 0, 0, 0, 0, 1, 0, 0, 0, 1 };
			g_array_append_vals(new_bits, bits->data, ms);
			g_array_append_vals(new_bits, enc, 9);
			g_array_append_vals(new_bits, bits->data + me, bits->len - me);
		}
		else
		{
			g_array_append_vals(new_bits, bits->data, bits->len);
		}

		/* level_idc → 60 at the 8 bits after the 16 profile+flags bits */
		{
			guint k;
			for (k = 0; k < 8; k++)
				new_bits->data[level_start + k] = (60 >> (7 - k)) & 1;
		}

		{
			GByteArray *out = g_byte_array_new();
			guint8 first = sps[0];
			g_byte_array_append(out, &first, 1);
			{
				gsize i2;
				for (i2 = 0; i2 < new_bits->len; i2 += 8)
				{
					guint8 byte = 0;
					gsize chunk = (new_bits->len - i2) < 8 ? (new_bits->len - i2) : 8;
					guint k;
					for (k = 0; k < chunk; k++)
						byte = (byte << 1) | new_bits->data[i2 + k];
					if (chunk < 8)
						byte <<= (8 - chunk);
					g_byte_array_append(out, &byte, 1);
				}
			}
			g_array_free(new_bits, TRUE);
			g_byte_array_free(bits, TRUE);
			return out;
		}
	}

unchanged:
	{
		GByteArray *c = g_byte_array_new();
		g_byte_array_append(c, sps, len);
		return c;
	}
}

/* ------------------------------------------------------------------ */
/*  codec setup                                                       */
/* ------------------------------------------------------------------ */

static GByteArray *
build_extradata(const guint8 *sps, gsize sps_len,
	const guint8 *pps, gsize pps_len)
{
	GByteArray *e = g_byte_array_new();
	guint8 sc[4] = { 0x00, 0x00, 0x00, 0x01 };   /* Annex-B NAL start code */
	g_byte_array_append(e, sc, 4);
	{
		GByteArray *patched = patch_avc_sps_dpb(sps, sps_len);
		if (patched != NULL)
		{
			g_byte_array_append(e, patched->data, patched->len);
			g_byte_array_free(patched, TRUE);
		}
	}
	g_byte_array_append(e, sc, 4);
	if (pps != NULL && pps_len > 0)
		g_byte_array_append(e, pps, pps_len);
	return e;
}

static int
ensure_codec_locked(ArdDecoder *d)
{
	const AVCodec *codec;
	GByteArray *extradata;   /* data ownership → ctx (see below) */

	if (d->ctx != NULL)
		return 0;

	if (d->is_hevc)
	{
		if (d->hevc_extradata == NULL || d->hevc_extradata->len == 0)
			return -1;
		codec = avcodec_find_decoder(AV_CODEC_ID_HEVC);
		if (codec == NULL)
			return -1;
		extradata = g_byte_array_new();
		g_byte_array_append(extradata, d->hevc_extradata->data,
			d->hevc_extradata->len);
	}
	else
	{
		if (d->sps == NULL || d->pps == NULL ||
		    d->sps->len == 0 || d->pps->len == 0)
			return -1;
		codec = avcodec_find_decoder(AV_CODEC_ID_H264);
		if (codec == NULL)
			return -1;
		extradata = build_extradata(d->sps->data, d->sps->len,
			d->pps->data, d->pps->len);
	}

	{
		d->ctx = avcodec_alloc_context3(codec);
		if (d->ctx == NULL)
		{
			g_byte_array_free(extradata, TRUE);
			return -1;
		}
		/* data ownership → context (avcodec_free_context frees it via
		 * av_freep); free only the GByteArray wrapper. d->sps/d->pps
		 * (AVC) / d->hevc_extradata (HEVC) stay cached so ensure_codec
		 * can rebuild the context later. */
		d->ctx->extradata = extradata->data;
		d->ctx->extradata_size = (int)extradata->len;
#ifdef ARD_DEBUG_DECODE
		ard_dump_bytes(extradata->data, extradata->len);
#endif
		g_byte_array_free(extradata, FALSE);
		d->have_params = 1;
	}
	d->ctx->thread_type = FF_THREAD_SLICE;
	/* thread_count=0 (auto → ALL cores), matching the reference's
	 * _make_sw_context.  SLICE threading parallelises a frame's CTU rows
	 * across cores with NO frame reordering / no added latency (safe for
	 * Apple's cross-tile/cross-frame DPB refs).  The reference measured
	 * ~205 fps with SLICE-all-cores vs ~57 fps single-threaded on busy
	 * 4:4:4 content — single-thread "fell behind the stream → backlog →
	 * gray".  An earlier revision wrongly forced 1 here (misreading the
	 * ~5 ms as slice-sync overhead — it was contention), capping decode
	 * right at the arrival rate and causing the backlog spiral. */
	d->ctx->thread_count = 0;
	d->ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
	d->ctx->flags2 |= AV_CODEC_FLAG2_FAST;
	ARD_LOG("decode: avcodec_open2 begin (%s)", d->is_hevc ? "hevc" : "h264");
	if (avcodec_open2(d->ctx, codec, NULL) < 0)
	{
		ARD_WARN("decode: avcodec_open2 FAILED");
		avcodec_free_context(&d->ctx);
		return -1;
	}
	ARD_LOG("decode: avcodec_open2 done");
	return 0;
}

/* ------------------------------------------------------------------ */
/*  feed                                                              */
/* ------------------------------------------------------------------ */

static int
latch_frame(ArdDecoder *d)
{
	int w = d->frame->width, h = d->frame->height;
	if (w <= 0 || h <= 0)
		return 0;

	if (d->sws == NULL || d->fw != w || d->fh != h)
	{
		if (d->sws)
			sws_freeContext(d->sws);
		d->sws = sws_getContext(w, h, (enum AVPixelFormat)d->frame->format,
			w, h, AV_PIX_FMT_BGRA, SWS_BILINEAR, NULL, NULL, NULL);
		/* Colorspace (gap 5): Apple screen-content HEVC is BT.709
		 * FULL-range (reference gpu.py: "BT.709 full-range YUV->RGB").
		 * swscale's default assumes BT.601 limited-range -> washed-out /
		 * shifted colors.  Ranges per swscale.h: 1=jpeg(full), 0=mpeg
		 * (limited).  Brightness 0, contrast/saturation 1.0 (16.16). */
		if (d->sws != NULL)
			sws_setColorspaceDetails(d->sws,
				sws_getCoefficients(SWS_CS_ITU709), 1,
				sws_getCoefficients(SWS_CS_DEFAULT), 1,
				0, 1 << 16, 1 << 16);
		d->fw = w;
		d->fh = h;
	}
	if (d->sws == NULL)
		return 0;

	{
		gsize need = (gsize)w * 4 * (gsize)h;
		if (d->bgra == NULL || d->bgra_size < need)
		{
			g_free(d->bgra);
			d->bgra = g_malloc(need);
			d->bgra_size = need;
		}
	}

	{
		uint8_t *dst_data[1] = { d->bgra };
		int dst_stride[1] = { w * 4 };
		if (sws_scale(d->sws,
				(const uint8_t *const *)d->frame->data,
				(const int *)d->frame->linesize,
				0, h,
				(uint8_t *const *)dst_data,
				dst_stride) < 0)
		{
			return 0;
		}
	}

	d->fw = w;
	d->fh = h;
	d->have_frame = 1;
	d->latched_pts = (d->frame->pts != AV_NOPTS_VALUE)
		? (int64_t)d->frame->pts : -1;
	return 1;
}

int
ard_decoder_feed_nalu(ArdDecoder *d, const guint8 *nalu, gsize len)
{
	return ard_decoder_feed_nalu_pts(d, nalu, len, -1);
}

/* pts >= 0: caller-assigned presentation timestamp (multi-tile routing —
 * the media layer maps frame->pts back to the tile).  pts < 0: legacy
 * internal counter. */
int
ard_decoder_feed_nalu_pts(ArdDecoder *d, const guint8 *nalu, gsize len,
	int64_t pts)
{
	guint emitted = 0;

	if (d == NULL || nalu == NULL || len < 2)
		return 0;
	g_rec_mutex_lock(&d->lock);

	{
		/* NAL type: AVC = low 5 bits of the 1-byte header; HEVC = bits
		 * 1..6 of the 2-byte header. */
		guint t = d->is_hevc ? ((nalu[0] >> 1) & 0x3F) : (nalu[0] & 0x1F);
		if (!d->is_hevc && (t == 7 || t == 8))
		{
			/* SPS/PPS arrive out-of-band (0x92 avcC) — verified: no type-7
			 * slices arrive on resize; the session re-harvests the config. */
			ARD_LOG("decode: feed type=%u — skipped (param set)",
				t);
			g_rec_mutex_unlock(&d->lock);
			return 0;
		}
		/* HEVC param sets (VPS/SPS/PPS = 32/33/34) ARE fed: they ride
		 * in-band (Apple's HEVC stream carries them as NALUs; reference
		 * gather_initial_burst) and libavcodec accepts them for
		 * init/reconfig. */

		if (d->await_key &&
		    !(d->is_hevc ? ard_nal_is_keyframe_hevc(nalu, len)
				: ard_nal_is_keyframe(nalu, len)))
		{
			/* freeze on the last good frame until an intra picture */
			ARD_LOG("decode: feed type=%u — awaiting keyframe, dropped",
				t);
			g_rec_mutex_unlock(&d->lock);
			return 0;
		}
		if (d->await_key)
			d->await_key = 0;

		if (ensure_codec_locked(d) != 0)
		{
			ARD_WARN("decode: ensure_codec FAILED");
			g_rec_mutex_unlock(&d->lock);
			return 0;
		}
	}
	ARD_LOG("decode: feed type=%u len=%zu → avcodec",
		d->is_hevc ? ((nalu[0] >> 1) & 0x3F) : (nalu[0] & 0x1F), len);

	{
		AVPacket *pkt = av_packet_alloc();
		guint8 *pd;
		int r;

		pd = g_malloc(4 + len);
		memcpy(pd, "\x00\x00\x00\x01", 4);
		memcpy(pd + 4, nalu, len);
#ifdef ARD_DEBUG_DECODE
		ard_dump_bytes(pd, 4 + len);
#endif
		pkt->data = pd;
		pkt->size = (int)(4 + len);
		pkt->pts = (pts >= 0) ? pts : d->pts++;

		d->last_corrupt = 0;
		gint64 t_dec0 = g_get_monotonic_time();
		r = avcodec_send_packet(d->ctx, pkt);
		ARD_LOG("decode: send_packet rc=%d", r);
		if (r == 0)
		{
			int rr;
			gint nf = 0;
			while ((rr = avcodec_receive_frame(d->ctx, d->frame)) == 0)
			{
				guint flags = d->frame->decode_error_flags;
				ARD_LOG("decode: frame out %d (w=%d h=%d fmt=%d err=%u)",
					nf, d->frame->width, d->frame->height,
					(int)d->frame->format, (unsigned)flags);
				d->last_corrupt = (flags != 0) ? 1 : 0;
				{
					static int dg = 0;
					dg++;
					if (dg <= 6 || (dg % 500) == 0) {
						ARD_LOG("rx-diag: frame#%d err=%u raw_mode=%d suppress=%d await_key=%d d=%p",
							dg, flags, d->raw_mode,
							d->suppress_latch,
							d->await_key, (void *)d);
					}
				}
				if ((flags & (FF_DECODE_ERROR_INVALID_BITSTREAM |
					    FF_DECODE_ERROR_MISSING_REFERENCE)) != 0) {
					/* Hard error (garbage bitstream / reference
					 * picture absent).  Reference model (hevc.py
					 * _tiles_await_idr): PUBLISH the concealed
					 * frame — motion continues with a transient
					 * artifact instead of an all-tile freeze —
					 * and let the MEDIA layer mark the tile
					 * awaiting (ard_decoder_last_corrupt()
					 * reports the error) so that tile's P-frames
					 * are dropped until the re-root IDR.  The
					 * old global await_key freeze here dropped
					 * EVERY tile's NALs until the next tile-0
					 * IRAP (~1.4 s) — the visible multi-second
					 * stalls on lossy links.  await_key stays
					 * for cold start / set_params / restart. */
					ARD_WARN("decode: frame err=%u (pict=%d) — corrupt, publishing concealed",
						(unsigned)flags, (int)d->frame->pict_type);
				}
				/* Pixel-format guard (gap 4): the raw path copies three
				 * FULL-SIZE planes (8-bit 4:4:4 assumption).  A 4:2:0 or
				 * 10-bit frame (mid-stream SPS change / encoder restart)
				 * would read past the chroma planes.  Such frames fall
				 * through to the latch branch (swscale handles any fmt;
				 * the latched BGRA is not consumed by the raw publish
				 * path, so the frame is dropped — safe, no OOB). */
				if (d->raw_mode &&
				    d->frame->format != AV_PIX_FMT_YUV444P) {
					static gint fmt_warn = 0;
					if (fmt_warn++ < 3)
						ARD_WARN("decode: raw_mode but frame fmt=%d (!= YUV444P) — dropping frame (format guard)",
							(int)d->frame->format);
				}
				if (d->suppress_latch) {
					{
						static int dg = 0;
						if (dg < 4) {
							dg++;
							ARD_LOG("rx-diag: SUPPRESS branch (drain, NO emit) #%d raw_mode=%d d=%p",
								dg, d->raw_mode, (void *)d);
						}
					}
					/* decode-only (burst DPB seed): drain
					 * the frame so libavcodec's DPB
					 * advances, but skip the expensive
					 * sws+memcpy latch — the media layer
					 * does not publish from the burst. */
				} else if (d->raw_mode &&
					   d->frame->format == AV_PIX_FMT_YUV444P) {
					{
						static int dg = 0;
						if (dg < 4) {
							dg++;
							ARD_LOG("rx-diag: RAW branch (emit, have_raw=1) #%d d=%p",
								dg, (void *)d);
						}
					}
					/* Raw mode (multi-tile HEVC): copy the YUV planes
					 * into a STABLE buffer right now.  The receive
					 * loop calls receive_frame AGAIN after this
					 * branch; that call returns EAGAIN and
					 * libavcodec unrefs d->frame (data[] -> NULL),
					 * so a pointer into d->frame would be invalid by
					 * the time take_raw_pts runs (the black screen:
					 * data0=nil).  The copy is a cheap memcpy
					 * (~0.2 ms); the expensive sws conversion stays
					 * off this thread (convert/publish thread). */
					{
						int rw = d->frame->width;
						int rh = d->frame->height;
						gsize rplane, rneed;
						int p, r;
						if (rw > 0 && rh > 0 &&
						    d->frame->data[0] != NULL &&
						    d->frame->data[1] != NULL &&
						    d->frame->data[2] != NULL) {
							rplane = (gsize)rw * rh;
							rneed = rplane * 3;
							if (d->raw_buf == NULL ||
							    d->raw_buf_size < rneed) {
								g_free(d->raw_buf);
								d->raw_buf = g_malloc(rneed);
								d->raw_buf_size = rneed;
							}
							for (p = 0; p < 3; p++)
								for (r = 0; r < rh; r++)
									memcpy(d->raw_buf +
									       (gsize)p * rplane + (gsize)r * rw,
									       d->frame->data[p] +
									       (gsize)r * d->frame->linesize[p],
									       rw);
							d->have_raw = 1;
							d->raw_w = rw;
							d->raw_h = rh;
							d->raw_pts = (d->frame->pts != AV_NOPTS_VALUE)
								? (int64_t)d->frame->pts : -1;
							emitted = 1;
						}
					}
				} else {
					gint64 t_l0 = g_get_monotonic_time();
					gint latched = latch_frame(d);
					d->tm_latch_us += g_get_monotonic_time() - t_l0;
					{
						static int dg = 0;
						if (dg < 4) {
							dg++;
							ARD_LOG("rx-diag: LATCH branch latched=%d #%d d=%p raw_mode=%d",
								dg, latched, (void *)d, d->raw_mode);
						}
					}
					if (latched) {
						/* Clean — or concealed-but-VALID: flags limited to
						 * DECODE_SLICES/CONCEALMENT_ACTIVE mean the frame
						 * decoded with hidden artifacts (e.g. a keyframe
						 * truncated by tail loss on a lossy link — the host
						 * does not retransmit video RTP).  EMIT it: freezing
						 * on those means no frame is EVER displayed when
						 * every keyframe arrives truncated (observed
						 * 2026-12-05: 6 truncated IDRs → 6 re-arms → 698
						 * deltas dropped → black screen, while a commercial
						 * ARD client on the same link looked fine).  The
						 * gate still hunts a clean keyframe: last_corrupt=1
						 * arms FIR above, and the normal path disarms on a
						 * clean IDR decode. */
						if (flags != 0)
							ARD_LOG("decode: frame err=%u (pict=%d) — concealed, emitting (FIR keeps hunting a clean IDR)",
								(unsigned)flags, (int)d->frame->pict_type);
						emitted = 1;
					}
				}
				nf++;
				d->tm_frames++;
			}
			ARD_LOG("decode: receive done (%d frames, last rc=%d)",
				nf, rr);
		}
		d->tm_decode_us += g_get_monotonic_time() - t_dec0;
		g_free(pd);
		av_packet_unref(pkt);
		av_packet_free(&pkt);
	}

	g_rec_mutex_unlock(&d->lock);
	return (int)emitted;
}

int
ard_decoder_take_frame(ArdDecoder *d,
	const guint8 **bgra, int *w, int *h)
{
	return ard_decoder_take_frame_pts(d, bgra, w, h, NULL);
}

int
ard_decoder_take_frame_pts(ArdDecoder *d,
	const guint8 **bgra, int *w, int *h, int64_t *pts_out)
{
	int got = 0;
	if (d == NULL)
		return 0;
	g_rec_mutex_lock(&d->lock);
	if (d->have_frame)
	{
		got = 1;
		if (bgra)
			*bgra = d->bgra;
		if (w)
			*w = d->fw;
		if (h)
			*h = d->fh;
		if (pts_out)
			*pts_out = d->latched_pts;
	}
	g_rec_mutex_unlock(&d->lock);
	return got;
}

/* Timing telemetry (diagnosis 2026-12-07): accumulated decode/latch time
 * + frame count, for the stop-time averages. */
void
ard_decoder_timing_get(ArdDecoder *d, gint64 *decode_us, gint64 *latch_us,
	guint *frames)
{
	if (d == NULL)
		return;
	if (decode_us)
		*decode_us = d->tm_decode_us;
	if (latch_us)
		*latch_us = d->tm_latch_us;
	if (frames)
		*frames = d->tm_frames;
}

void
ard_decoder_set_raw_mode(ArdDecoder *d, int on)
{
	if (d == NULL)
		return;
	g_rec_mutex_lock(&d->lock);
	d->raw_mode = on;
	d->have_raw = 0;
	/* raw mode and decode-only suppress are MUTUALLY EXCLUSIVE, and the
	 * receive loop tests suppress_latch BEFORE raw_mode — so if a stale
	 * suppress=1 survived from the burst, the raw branch would never run
	 * and every live frame would be drained (black screen).  Clearing it
	 * here guarantees the live path emits. */
	if (on)
		d->suppress_latch = 0;
	g_rec_mutex_unlock(&d->lock);
}

/* Take the last decoded frame in its NATIVE (YUV) form — no sws conversion.
 * Returns the plane pointers + linesizes (valid only until the next feed)
 * plus w/h/pts.  Used by the multi-tile HEVC path: the decode worker
 * copies the planes and hands them to the convert/publish thread. */
int
ard_decoder_take_raw_pts(ArdDecoder *d, const guint8 **data, int *linesize,
	int *w, int *h, int64_t *pts_out)
{
	int got = 0;
	if (d == NULL)
		return 0;
	g_rec_mutex_lock(&d->lock);
	{
		static int dg = 0;
		if (dg < 4) {
			dg++;
			ARD_LOG("take-raw-diag: #%d have_raw=%d raw_buf=%p w=%d h=%d d=%p",
				dg, d->have_raw, (void *)d->raw_buf,
				d->raw_w, d->raw_h, (void *)d);
		}
	}
	if (d->have_raw && d->raw_buf != NULL)
	{
		gsize rplane = (gsize)d->raw_w * d->raw_h;
		got = 1;
		if (data != NULL) {
			data[0] = d->raw_buf;
			data[1] = d->raw_buf + rplane;
			data[2] = d->raw_buf + 2 * rplane;
		}
		if (linesize != NULL) {
			linesize[0] = linesize[1] = linesize[2] = d->raw_w;
		}
		if (w != NULL)
			*w = d->raw_w;
		if (h != NULL)
			*h = d->raw_h;
		if (pts_out != NULL)
			*pts_out = d->raw_pts;
		d->have_raw = 0;	/* consume — the buffer is copied by the caller */
	}
	g_rec_mutex_unlock(&d->lock);
	return got;
}

void
ard_decoder_set_params(ArdDecoder *d,
	const guint8 *sps, gsize sps_len, const guint8 *pps, gsize pps_len)
{
	if (d == NULL)
		return;
	ARD_LOG("decode: set_params sps=%zu pps=%zu", sps_len, pps_len);
	g_rec_mutex_lock(&d->lock);

	d->is_hevc = 0;		/* AVC family (may re-root from HEVC) */
	/* first set_params: d->sps/d->pps are still NULL — NULL-safe free */
	ard_bafree(&d->sps);
	ard_bafree(&d->pps);
	d->sps = g_byte_array_new();
	d->pps = g_byte_array_new();
	g_byte_array_append(d->sps, sps, sps_len);
	g_byte_array_append(d->pps, pps, pps_len);
	d->have_params = 1;

	/* restart: drop the codec context, re-arm the await-key gate */
	if (d->ctx)
		avcodec_free_context(&d->ctx);
	if (d->sws)
	{
		sws_freeContext(d->sws);
		d->sws = NULL;
	}
	d->have_frame = 0;
	d->have_raw = 0;
	d->await_key = 1;

	g_rec_mutex_unlock(&d->lock);
}

/* HEVC param sets: VPS + SPS + all PPS (in-band NALUs, 2-byte headers,
 * harvested from the stream — reference gather_initial_burst). Extradata =
 * Annex-B concatenation (start code + each NALU), what libavcodec's HEVC
 * decoder expects for raw-NALU init. Caller keeps ownership of the inputs. */
void
ard_decoder_set_params_hevc(ArdDecoder *d,
	const guint8 *vps, gsize vps_len,
	const guint8 *sps, gsize sps_len,
	const guint8 *const *ppss, const gsize *pps_lens, gint n_pps)
{
	GByteArray *e;
	gint i;

	if (d == NULL || vps == NULL || sps == NULL)
		return;
	ARD_LOG("decode: set_params_hevc vps=%zu sps=%zu pps=%d",
		vps_len, sps_len, n_pps);
	g_rec_mutex_lock(&d->lock);

	d->is_hevc = 1;
	e = g_byte_array_new();
	{
		guint8 sc[4] = { 0x00, 0x00, 0x00, 0x01 };
		g_byte_array_append(e, sc, 4);
		g_byte_array_append(e, vps, vps_len);
		g_byte_array_append(e, sc, 4);
		g_byte_array_append(e, sps, sps_len);
		for (i = 0; i < n_pps; i++) {
			if (ppss == NULL || ppss[i] == NULL || pps_lens[i] == 0)
				continue;
			g_byte_array_append(e, sc, 4);
			g_byte_array_append(e, ppss[i], pps_lens[i]);
		}
	}
	ard_bafree(&d->hevc_extradata);
	d->hevc_extradata = e;

	/* restart: drop the codec context, re-arm the await-key gate */
	if (d->ctx)
		avcodec_free_context(&d->ctx);
	if (d->sws)
	{
		sws_freeContext(d->sws);
		d->sws = NULL;
	}
	d->have_frame = 0;
	d->have_raw = 0;
	d->await_key = 1;
	d->have_params = 1;

	g_rec_mutex_unlock(&d->lock);
}

int
ard_decoder_awaiting_key(ArdDecoder *d)
{
	if (d == NULL)
		return 0;
	g_rec_mutex_lock(&d->lock);
	{
		int v = d->await_key;
		g_rec_mutex_unlock(&d->lock);
		return v;
	}
}

int
ard_decoder_last_corrupt(ArdDecoder *d)
{
	if (d == NULL)
		return 0;
	g_rec_mutex_lock(&d->lock);
	{
		int v = d->last_corrupt;
		g_rec_mutex_unlock(&d->lock);
		return v;
	}
}
