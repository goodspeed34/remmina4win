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

	int64_t pts;

	/* latched last emitted frame (BGRA, tight w*4 stride) */
	guint8 *bgra;
	gsize bgra_size;
	int fw, fh;
	int have_frame;
	int last_corrupt;   /* set per feed: last emitted frame had decode_error_flags */

	GRecMutex lock;
};

ArdDecoder *
ard_decoder_new(void)
{
	ArdDecoder *d = g_new0(ArdDecoder, 1);
	d->frame = av_frame_alloc();
	d->await_key = 1;
	d->pts = 0;
	g_rec_mutex_init(&d->lock);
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
	g_free(d->bgra);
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
	if (d->ctx != NULL)
		return 0;
	if (d->sps == NULL || d->pps == NULL || d->sps->len == 0 || d->pps->len == 0)
		return -1;

	{
		const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
		if (codec == NULL)
			return -1;
		d->ctx = avcodec_alloc_context3(codec);
		if (d->ctx == NULL)
			return -1;
		{
			GByteArray *extradata = build_extradata(d->sps->data, d->sps->len,
				d->pps->data, d->pps->len);
			/* data ownership → context (avcodec_free_context frees it via
			 * av_freep); free only the GByteArray wrapper. d->sps/d->pps
			 * stay cached so ensure_codec can rebuild the context later. */
			d->ctx->extradata = extradata->data;
			d->ctx->extradata_size = (int)extradata->len;
#ifdef ARD_DEBUG_DECODE
			ard_dump_bytes(extradata->data, extradata->len);
#endif
			g_byte_array_free(extradata, FALSE);
			d->have_params = 1;
		}
		d->ctx->thread_type = FF_THREAD_SLICE;
		d->ctx->thread_count = 0;    /* → 1 thread (init_threads); deterministic */
		d->ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
		d->ctx->flags2 |= AV_CODEC_FLAG2_FAST;
		ARD_LOG("decode: avcodec_open2 begin");
		if (avcodec_open2(d->ctx, codec, NULL) < 0)
		{
			ARD_WARN("decode: avcodec_open2 FAILED");
			avcodec_free_context(&d->ctx);
			return -1;
		}
		ARD_LOG("decode: avcodec_open2 done");
		return 0;
	}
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
	return 1;
}

int
ard_decoder_feed_nalu(ArdDecoder *d, const guint8 *nalu, gsize len)
{
	guint emitted = 0;

	if (d == NULL || nalu == NULL || len < 2)
		return 0;
	g_rec_mutex_lock(&d->lock);

	{
		guint t = nalu[0] & 0x1F;
		if (t == 7 || t == 8)
		{
			/* SPS/PPS arrive out-of-band (0x92 avcC) — verified: no type-7
			 * slices arrive on resize; the session re-harvests the config. */
			ARD_LOG("decode: feed type=%u — skipped (param set)",
				t);
			g_rec_mutex_unlock(&d->lock);
			return 0;
		}

		if (d->await_key && !ard_nal_is_keyframe(nalu, len))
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
		nalu[0] & 0x1F, len);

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
		pkt->pts = d->pts++;

		d->last_corrupt = 0;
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
				if (flags != 0) {
					/* A frame that decoded with errors (truncated slice / bad
					 * reference — the "flat green" concealment). Freeze on the
					 * last GOOD frame: re-arm the await-key gate so the P-frames
					 * that would build on this bad picture are dropped until a
					 * clean IDR, and skip emitting this one. The media layer
					 * reads ard_decoder_last_corrupt() and arms the FIR.
					 * (reference iShareScreen quality_gate: watch
					 * AVFrame.decode_error_flags.) */
					ARD_WARN("decode: frame err=%u (pict=%d) — corrupt, re-arming keyframe gate",
						(unsigned)flags, (int)d->frame->pict_type);
					d->await_key = 1;
				} else if (latch_frame(d)) {
					emitted = 1;
				}
				nf++;
			}
			ARD_LOG("decode: receive done (%d frames, last rc=%d)",
				nf, rr);
		}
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
	d->await_key = 1;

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
