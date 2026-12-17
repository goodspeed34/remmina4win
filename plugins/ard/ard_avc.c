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

#include "ard_avc.h"
#include <string.h>


GPtrArray *
ard_reassemble_video(const ArdBuf *payloads, gint n_payloads,
	gint flush_partial, gint is_hevc, gint ap_donl, gint fu_donl)
{
	GPtrArray *out = NULL;
	GByteArray *fu_buf = NULL;   /* in-progress FU-A / FU-B reassembly */
	gint i;

	for (i = 0; i < n_payloads; i++)
	{
		const guint8 *p = payloads[i].data;
		gsize n = payloads[i].len;
		guint b0;
		guint t;

		if (p == NULL || n == 0)
			continue;
		b0 = p[0];
		if (b0 == ARD_APPLE_CONFIG_MARK)
			continue;   /* Apple config packet (0x92) — harvested separately */

		if (is_hevc)
		{
			/* Apple HEVC RTP — RFC 7798 with Apple's DONL deviations.
			 * Two layouts exist, per packet type (`ap_donl` for AP
			 * packets, `fu_donl` for FU/single — probed independently;
			 * 2026-12-05: the param AP had NO DONL while the slice FUs
			 * appeared to carry one):
			 *   donl=1 (reference format, LTRP ON — iShareScreen nalu.py):
			 *     AP (48): hdr(2) + DONL(2) + [size(2) + NALU]*
			 *     FU (49): hdr(2) + FU_hdr(1) + DONL(2) + payload
			 *     single:  hdr(2) + DONL(2) + data
			 *   donl=2 (no DONL — observed with LTRP OFF):
			 *     AP (48): hdr(2) + [size(2) + NALU]*
			 *     FU (49): hdr(2) + FU_hdr(1) + payload
			 *     single:  hdr(2) + data
			 * 2-byte NAL header: type = (p[0] >> 1) & 0x3F. */
			guint nt;
			gsize po;	/* FU payload offset */
			if (n < 2)
				continue;
			nt = (p[0] >> 1) & 0x3F;
			if (nt == 48)
			{				/* aggregation packet */
				gsize pos = (ap_donl == 2) ? 2 : 4;
				while (pos + 2 <= n) {
					guint16 size = (guint16)((p[pos] << 8) | p[pos + 1]);
					pos += 2;
					if (size == 0 || pos + size > n)
						break;
					if (out == NULL)
						out = g_ptr_array_new();
					{
						GByteArray *b = g_byte_array_new();
						g_byte_array_append(b, p + pos, size);
						g_ptr_array_add(out, b);
					}
					pos += size;
				}
			}
			else if (nt == 49)
			{				/* fragmentation unit */
				po = (fu_donl == 2) ? 3 : 5;
				if (n < po + 1)
					continue;
				{
					guint fu_hdr = p[2];
					guint inner = fu_hdr & 0x3F;
					if (fu_hdr & 0x80)
					{		/* start: reconstruct the 2-byte
						 * NAL header (F bit + bit0 from the FU
						 * indicator, type from the FU header) */
						guint hdr0 = (p[0] & 0x81) | (inner << 1);
						if (fu_buf == NULL)
							fu_buf = g_byte_array_new();
						g_byte_array_set_size(fu_buf, 0);
						g_byte_array_append(fu_buf,
							(const guint8 *)&hdr0, 1);
						g_byte_array_append(fu_buf, p + 1, 1);
						g_byte_array_append(fu_buf, p + po, n - po);
					}
					else if (fu_buf != NULL)
						g_byte_array_append(fu_buf, p + po, n - po);
					if (fu_hdr & 0x40)
					{		/* end */
						if (fu_buf != NULL) {
							if (out == NULL)
								out = g_ptr_array_new();
							g_ptr_array_add(out, fu_buf);
							fu_buf = NULL;
						}
					}
				}
			}
			else
			{				/* single NALU */
				if (fu_donl == 2) {
					/* no DONL: hdr(2) + data — whole packet */
					if (n >= 2) {
						if (out == NULL)
							out = g_ptr_array_new();
						{
							GByteArray *b = g_byte_array_new();
							g_byte_array_append(b, p, n);
							g_ptr_array_add(out, b);
						}
					}
				} else if (n >= 4) {
					/* strip the DONL */
					if (out == NULL)
						out = g_ptr_array_new();
					{
						GByteArray *b = g_byte_array_new();
						g_byte_array_append(b, p, 2);
						g_byte_array_append(b, p + 4, n - 4);
						g_ptr_array_add(out, b);
					}
				}
			}
			continue;
		}

		t = b0 & 0x1F;

		/* RFC 6184 FU header: S=0x80 (start), E=0x40 (end), R=0x20, Type=0x1F. */
		if (t == ARD_H264_NAL_FU_A && n >= 2)
		{
			guint fu_hdr = p[1];
			guint nal_hdr = (b0 & 0xE0) | (fu_hdr & 0x1F);
			if (fu_hdr & 0x80)          /* start */
			{
				if (fu_buf == NULL)
					fu_buf = g_byte_array_new();
				g_byte_array_set_size(fu_buf, 0);
				g_byte_array_append(fu_buf, (const guint8 *)&nal_hdr, 1);
				g_byte_array_append(fu_buf, p + 2, n - 2);
			}
			else if (fu_buf != NULL)    /* continuation (only while a FU is open) */
			{
				g_byte_array_append(fu_buf, p + 2, n - 2);
			}
			if (fu_hdr & 0x40)          /* end */
			{
				if (fu_buf != NULL)
				{
					if (out == NULL)
						out = g_ptr_array_new();
					g_ptr_array_add(out, fu_buf);
					fu_buf = NULL;
				}
			}
		}
		else if (t == ARD_H264_NAL_FU_B && n >= 4)
		{
			/* same shape as FU-A but carries a 2-byte DON after the FU hdr */
			guint fu_hdr = p[1];
			guint nal_hdr = (b0 & 0xE0) | (fu_hdr & 0x1F);
			if (fu_hdr & 0x80)
			{
				if (fu_buf == NULL)
					fu_buf = g_byte_array_new();
				g_byte_array_set_size(fu_buf, 0);
				g_byte_array_append(fu_buf, (const guint8 *)&nal_hdr, 1);
				g_byte_array_append(fu_buf, p + 4, n - 4);
			}
			else if (fu_buf != NULL)
			{
				g_byte_array_append(fu_buf, p + 4, n - 4);
			}
			if (fu_hdr & 0x40)
			{
				if (fu_buf != NULL)
				{
					if (out == NULL)
						out = g_ptr_array_new();
					g_ptr_array_add(out, fu_buf);
					fu_buf = NULL;
				}
			}
		}
		else if (t == ARD_H264_NAL_STAP_A && n >= 5)
		{
			/* STAP-A: 1 B indicator + 2 B DON, then repeated (u16 size, NAL) */
			gsize pos = 3;
			while (pos + 2 <= n)
			{
				guint16 size = (guint16)((p[pos] << 8) | p[pos + 1]);
				pos += 2;
				if (size == 0)
					break;
				if (size == 0 || pos + size > n)
					break;
				if (out == NULL)
					out = g_ptr_array_new();
				{
					GByteArray *b = g_byte_array_new();
					g_byte_array_append(b, p + pos, size);
					g_ptr_array_add(out, b);
					pos += size;
				}
			}
		}
		else if (t >= 1 && t <= 23)
		{
			/* single NAL, no DON */
			if (n >= 2)
			{
				if (out == NULL)
					out = g_ptr_array_new();
				{
					GByteArray *b = g_byte_array_new();
					g_byte_array_append(b, p, n);
					g_ptr_array_add(out, b);
				}
			}
		}
	}

	if (fu_buf != NULL)
	{
		/* Fragment still open — caller will see the next packet start a new AU;
		 * a dangling open fragment here means the AU was split: keep it so the
		 * media layer can merge (reference discards; we discard too).
		 * flush_partial (degraded-flush path only): the AU's TAIL was lost on
		 * the wire (E-bit packet gone), so the open FU buffer IS the partial
		 * NAL — emit it truncated instead of discarding, so the decoder gets
		 * an (incomplete) slice it can conceal from, and await_key clears. */
		if (flush_partial && fu_buf->len > 1)
		{
			if (out == NULL)
				out = g_ptr_array_new();
			g_ptr_array_add(out, fu_buf);
			fu_buf = NULL;
		}
		else
			g_byte_array_free(fu_buf, TRUE);
	}

	return out;   /* may be NULL */
}

/* ------------------------------------------------------------------ */
/*  RBSP bit reading (keyframe detection)                              */
/* ------------------------------------------------------------------ */

typedef struct {
	const guint8 *data;
	gsize len;
	gsize pos;    /* in bits */
} BitReader;

static int
br_ue(BitReader *br, guint32 *val_out)
{
	gsize start;
	guint z = 0;

	if (br->pos >= br->len * 8)
		return -1;
	start = br->pos;
	while (br->pos < br->len * 8)
	{
		gint bit = (br->data[br->pos / 8] >> (7 - br->pos % 8)) & 1;
		if (bit)
			break;
		z++;
		br->pos++;
		if (z > 32)
			return -1;
	}
	if (br->pos >= br->len * 8)
	{
		br->pos = start;
		return -1;
	}
	br->pos++;   /* the 1 bit */
	{
		guint32 v = (1u << z) - 1;
		if (z > 0)
		{
			if (br->pos + z > br->len * 8)
			{
				br->pos = start;
				return -1;
			}
			{
				guint32 rest = 0;
				guint i;
				for (i = 0; i < z; i++)
				{
					rest = (rest << 1) |
						((br->data[br->pos / 8] >> (7 - br->pos % 8)) & 1);
					br->pos++;
				}
				v += rest;
			}
		}
		*val_out = v;
	}
	return 0;
}

int
ard_nal_is_keyframe(const guint8 *nalu, gsize len)
{
	if (len < 2)
		return 0;
	{
		guint t = nalu[0] & 0x1F;
		if (t == 5)
			return 1;
		if (t == 1)
		{
			/* strip emulation-prevention bytes from nalu[1:], then
			 * ue(first_mb_in_slice), ue(slice_type) ∈ {2,7} */
			GByteArray *rbsp = g_byte_array_new();
			BitReader br;
			guint32 slice_type = 0;
			int ok = 0;
			gsize i = 1;

			while (i < len)
			{
				if (i + 2 < len && nalu[i] == 0 && nalu[i + 1] == 0 &&
						nalu[i + 2] == 1)
				{
					g_byte_array_append(rbsp, nalu + i, 2);
					i += 3;
				}
				else
				{
					g_byte_array_append(rbsp, nalu + i, 1);
					i++;
				}
			}

			br.data = rbsp->data;
			br.len = rbsp->len;
			br.pos = 0;
			{
				/* br_ue returns 0 on success, -1 on failure. */
				guint32 first_mb = 0;
				int r1 = br_ue(&br, &first_mb);
				int r2 = (r1 == 0) ? br_ue(&br, &slice_type) : -1;
				ok = (r1 == 0 && r2 == 0);
			}
			g_byte_array_free(rbsp, TRUE);
			return ok && (slice_type == 2 || slice_type == 7);
		}
	}
	return 0;
}

int
ard_nal_is_keyframe_hevc(const guint8 *nalu, gsize len)
{
	/* HEVC IRAP types: BLA_W_LP(16) .. CRA_NUT(21) — reference
	 * iShareScreen nalu.py IDR_RANGE = range(16, 22). 2-byte NAL
	 * header: type = (b0 >> 1) & 0x3F. */
	if (nalu == NULL || len < 2)
		return 0;
	{
		guint t = (nalu[0] >> 1) & 0x3F;
		return (t >= 16 && t <= 21) ? 1 : 0;
	}
}

int
ard_au_is_keyframe_hevc(const GPtrArray *nals)
{
	guint i;
	if (nals == NULL)
		return 0;
	for (i = 0; i < nals->len; i++)
	{
		GByteArray *b = nals->pdata[i];
		if (b != NULL && b->len > 0 &&
		    ard_nal_is_keyframe_hevc(b->data, b->len))
			return 1;
	}
	return 0;
}

int
ard_au_is_keyframe(const GPtrArray *nals)
{
	guint i;
	if (nals == NULL)
		return 0;
	for (i = 0; i < nals->len; i++)
	{
		GByteArray *b = nals->pdata[i];
		if (b != NULL && b->len > 0 && ard_nal_is_keyframe(b->data, b->len))
			return 1;
	}
	return 0;
}

int
ard_au_has_sps(const GPtrArray *nals)
{
	guint i;
	if (nals == NULL)
		return 0;
	for (i = 0; i < nals->len; i++)
	{
		GByteArray *b = nals->pdata[i];
		if (b != NULL && b->len > 0 && (b->data[0] & 0x1F) == 7)
			return 1;
	}
	return 0;
}

int
ard_parse_avc_config(const guint8 *payload, gsize len,
	GByteArray **sps_out, GByteArray **pps_out)
{
	gsize a1 = G_MAXSIZE, idx = G_MAXSIZE;
	gsize p;
	guint8 num_sps, num_pps;
	guint i;
	GByteArray *sps = NULL, *pps = NULL;

	if (sps_out)
		*sps_out = NULL;
	if (pps_out)
		*pps_out = NULL;
	if (payload == NULL || len < 8)
		return 0;

	/* find "avc1" */
	for (a1 = 0; a1 < len - 4; a1++)
	{
		if (memcmp(payload + a1, "avc1", 4) == 0)
			break;
	}
	if (a1 >= len - 4)
		return 0;

	/* find "avcC" from there */
	for (idx = a1; idx + 4 <= len; idx++)
	{
		if (memcmp(payload + idx, "avcC", 4) == 0)
			break;
	}
	if (idx + 4 > len)
		return 0;

	p = idx + 4;
	/* avcC: 4 bytes config/profile/level + 0xFC + 0xE0|numSPS */
	if (p + 6 > len)
		return 0;
	num_sps = payload[p + 5] & 0x1F;
	p += 6;
	for (i = 0; i < num_sps; i++)
	{
		guint16 l;
		if (p + 2 > len)
			goto fail;
		l = (guint16)((payload[p] << 8) | payload[p + 1]);
		p += 2;
		if (p + l > len)
			goto fail;
		if (i == 0 && l > 0)
		{
			sps = g_byte_array_new();
			g_byte_array_append(sps, payload + p, l);
		}
		p += l;
	}
	if (p >= len)
		goto fail;
	num_pps = payload[p];
	p += 1;
	for (i = 0; i < num_pps; i++)
	{
		guint16 l;
		if (p + 2 > len)
			goto fail;
		l = (guint16)((payload[p] << 8) | payload[p + 1]);
		p += 2;
		if (p + l > len)
			goto fail;
		if (i == 0 && l > 0)
		{
			pps = g_byte_array_new();
			g_byte_array_append(pps, payload + p, l);
		}
		p += l;
	}

	if (sps == NULL || pps == NULL)
		goto fail;

	if (sps_out)
		*sps_out = sps;
	if (pps_out)
		*pps_out = pps;
	return 1;

fail:
	if (sps)
		g_byte_array_free(sps, TRUE);
	if (pps)
		g_byte_array_free(pps, TRUE);
	return 0;
}
