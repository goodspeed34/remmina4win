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
 * SRTP / SRTCP (AES-256-CTR + HMAC-SHA1-80).
 */

#include "ard_srtp.h"
#include <string.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/core_names.h>

/* ------------------------------------------------------------------ */
/*  helpers                                                            */
/* ------------------------------------------------------------------ */

static guint16
be16(const guint8 *p)
{
	return (guint16)((p[0] << 8) | p[1]);
}

static guint16
be16_put(guint8 *p, guint16 v)
{
	p[0] = (guint8)(v >> 8);
	p[1] = (guint8)v;
	return v;
}

static guint32
be32(const guint8 *p)
{
	return ((guint32)p[0] << 24) | ((guint32)p[1] << 16) |
		((guint32)p[2] << 8) | (guint32)p[3];
}

static void
be32_put(guint8 *p, guint32 v)
{
	p[0] = (guint8)(v >> 24);
	p[1] = (guint8)(v >> 16);
	p[2] = (guint8)(v >> 8);
	p[3] = (guint8)v;
}

/* AES-256-ECB over whole 16-byte blocks. */
static int
ard_aes256_ecb(const guint8 key[32], const guint8 *in, gsize nblocks, guint8 *out)
{
	EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
	int ok = 0;
	if (!ctx)
		return 0;
	if (EVP_EncryptInit_ex(ctx, EVP_aes_256_ecb(), NULL, key, NULL) == 1)
	{
		int outl = 0, total = 0;
		const guint8 *p = in;
		gsize i;
		ok = 1;
		for (i = 0; i < nblocks && ok; i++)
		{
			if (EVP_EncryptUpdate(ctx, out + total, &outl, p, 16) != 1 ||
					outl != 16)
			{
				ok = 0;
				break;
			}
			total += outl;
			p += 16;
		}
	}
	EVP_CIPHER_CTX_free(ctx);
	return ok;
}

/* AES-256-CTR with an explicit 16-byte IV. */
static int
ard_aes256_ctr(const guint8 key[32], const guint8 iv[16],
	const guint8 *in, gsize in_len, guint8 *out)
{
	EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
	int ok = 0;
	if (!ctx)
		return 0;
	if (EVP_EncryptInit_ex(ctx, EVP_aes_256_ctr(), NULL, key, iv) == 1)
	{
		int outl = 0, total = 0;
		ok = EVP_EncryptUpdate(ctx, out, &outl, in, (int)in_len) == 1;
		total += outl;
		if (ok)
		{
			if (EVP_EncryptFinal_ex(ctx, out + total, &outl) != 1)
				ok = 0;
		}
	}
	EVP_CIPHER_CTX_free(ctx);
	return ok;
}

/* HMAC-SHA1 over (in1,in1_len) then (in2,in2_len); writes first 10 bytes. */
static int
ard_hmac_sha1_10(const guint8 key[20],
	const guint8 *in1, gsize in1_len, const guint8 *in2, gsize in2_len,
	guint8 out10[10])
{
	EVP_MAC *mac = EVP_MAC_fetch(NULL, "HMAC", NULL);
	EVP_MAC_CTX *ctx;
	size_t out_len = 0;
	char md_name[] = "SHA1";
	int ok = 0;
	guint8 full[20];
	if (!mac)
		return 0;
	ctx = EVP_MAC_CTX_new(mac);
	if (!ctx)
	{
		EVP_MAC_free(mac);
		return 0;
	}
	{
		OSSL_PARAM params[2];
		params[0] = OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST,
			md_name, 0);
		params[1] = OSSL_PARAM_construct_end();
		/* EVP_MAC_final rejects maxout < MAC length (HMAC-SHA1 = 20), so
		 * finalize into the full digest and truncate to 10 bytes. */
		if (EVP_MAC_init(ctx, key, 20, params) == 1 &&
			EVP_MAC_update(ctx, in1, in1_len) == 1 &&
			(in2_len == 0 || EVP_MAC_update(ctx, in2, in2_len) == 1) &&
			EVP_MAC_final(ctx, full, &out_len, 20) == 1 &&
			out_len == 20)
		{
			memcpy(out10, full, 10);
			ok = 1;
		}
	}
	EVP_MAC_CTX_free(ctx);
	EVP_MAC_free(mac);
	return ok;
}

/* ------------------------------------------------------------------ */
/*  KDF (RFC 3711 §4.3.1) — kid[7]=label, IV XOR salt, AES-ECB counter */
/* ------------------------------------------------------------------ */

void
ard_srtp_kdf(const guint8 master_key[32], const guint8 master_salt[14],
	int label, guint8 *out, gsize out_len)
{
	guint8 kid[14];
	guint8 iv0[14];
	gsize done = 0;
	guint32 counter = 0;
	guint i;

	memset(kid, 0, sizeof(kid));
	kid[7] = (guint8)label;
	for (i = 0; i < 14; i++)
		iv0[i] = kid[i] ^ master_salt[i];

	while (done < out_len)
	{
		guint8 block[16];
		guint8 enc[16];
		guint32 c = counter;
		gint k;

		memcpy(block, iv0, 14);
		block[14] = 0;
		block[15] = 0;
		/* big-endian counter added over the whole 16-byte block */
		for (k = 15; k >= 0; k--)
		{
			if (c == 0)
				break;
			c += block[k];
			block[k] = (guint8)(c & 0xFF);
			c >>= 8;
		}
		ard_aes256_ecb(master_key, block, 1, enc);
		memcpy(out + done, enc, (done + 16 > out_len) ? (out_len - done) : 16);
		done += 16;
		counter++;
	}
}

/* ------------------------------------------------------------------ */
/*  SRTP receiver                                                      */
/* ------------------------------------------------------------------ */

static ArdSRTPDecryptor *
srtp_decryptor_alloc(const guint8 blob[46])
{
	ArdSRTPDecryptor *d = g_malloc0(sizeof(ArdSRTPDecryptor));
	ard_srtp_kdf(blob, blob + 32, 0, d->cipher_key, 32);
	ard_srtp_kdf(blob, blob + 32, 1, d->auth_key, 20);
	ard_srtp_kdf(blob, blob + 32, 2, d->salt, 14);
	pthread_mutex_init(&d->lock, NULL);
	return d;
}

ArdSRTPDecryptor *
ard_srtp_decryptor_new(const guint8 blob[46])
{
	if (blob == NULL)
		return NULL;
	return srtp_decryptor_alloc(blob);
}

void
ard_srtp_decryptor_free(ArdSRTPDecryptor *d)
{
	if (d == NULL)
		return;
	pthread_mutex_destroy(&d->lock);
	g_free(d);
}

static gint
slot_find(ArdSRTPDecryptor *d, guint32 ssrc)
{
	gint i;
	for (i = 0; i < d->slot_count; i++)
	{
		if (d->slots[i].ssrc == ssrc)
			return i;
	}
	return -1;
}

int
ard_srtp_decrypt(ArdSRTPDecryptor *d, const guint8 *pkt, gsize pkt_len,
	const guint8 **hdr, gsize *hdr_len, guint8 **payload, gsize *payload_len)
{
	gsize body_len;
	guint16 seq;
	guint32 ssrc;
	gint si;
	guint32 roc_guess;
	guint32 cands[4];
	guint n_cands = 0;
	guint ci;
	int rc = 0;

	if (d == NULL || pkt == NULL || pkt_len < 12 + ARD_SRTP_AUTH_TAG_LEN)
		return 0;

	body_len = pkt_len - ARD_SRTP_AUTH_TAG_LEN;
	seq = be16(pkt + 2);
	ssrc = be32(pkt + 8);

	pthread_mutex_lock(&d->lock);

	si = slot_find(d, ssrc);
	if (si < 0 || !d->slots[si].initialized)
	{
		roc_guess = 0;
	}
	else
	{
		gint diff = (gint)seq - (gint)d->slots[si].max_seq;
		if (diff > 0x7FFF)
			roc_guess = d->slots[si].roc > 0 ? d->slots[si].roc - 1 : 0;
		else if (diff < -0x7FFF)
			roc_guess = d->slots[si].roc + 1;
		else
			roc_guess = d->slots[si].roc;
	}

	/* guess, current, guess+1, guess-1 — dedupe preserving order */
	{
		guint32 r[4];
		guint i;
		guint j;
		r[0] = roc_guess;
		r[1] = (si >= 0) ? d->slots[si].roc : 0;
		r[2] = roc_guess + 1;
		r[3] = roc_guess > 0 ? roc_guess - 1 : 0;
		for (i = 0; i < 4; i++)
		{
			for (j = 0; j < n_cands; j++)
			{
				if (cands[j] == r[i])
					break;
			}
			if (j == n_cands)
				cands[n_cands++] = r[i];
		}
	}

	for (ci = 0; ci < n_cands; ci++)
	{
		guint32 roc = cands[ci];
		guint8 roc_be[4];
		guint8 mac10[10];
		guint first = pkt[0];
		guint cc;
		gsize hl;
		guint8 iv[16];
		guint64 index;
		guint8 *plain;
		gsize plain_len;
		guint i;

		be32_put(roc_be, roc);
		if (!ard_hmac_sha1_10(d->auth_key, pkt, body_len, roc_be, 4, mac10))
			continue;
		if (memcmp(mac10, pkt + body_len, ARD_SRTP_AUTH_TAG_LEN) != 0)
			continue;

		cc = first & 0x0F;
		hl = 12 + (gsize)cc * 4;
		if ((first >> 4) & 1)
		{
			guint16 ext_len;
			if (hl + 4 > body_len)
				continue;
			ext_len = be16(pkt + hl + 2);
			hl += 4 + (gsize)ext_len * 4;
		}
		if (hl > body_len)
			continue;

		if (hdr)
			*hdr = pkt;
		if (hdr_len)
			*hdr_len = hl;

		if (hl == body_len)
		{
			/* auth passed, empty payload */
			if (payload)
				*payload = NULL;
			if (payload_len)
				*payload_len = 0;
			rc = 1;
			goto state_update;
		}

		index = ((guint64)roc << 16) | seq;
		{
			/* 128-bit IV = (salt14 || 00 00) ^ (ssrc << 64) ^ (index << 16),
			 * big-endian (salt + b"\x00\x00").
			 * hi64 = salt[0..7] ^ ssrc; lo64 = (salt[8..13] << 16) ^ (index << 16). */
			guint64 hi64 = 0;
			guint64 lo64 = 0;
			for (i = 0; i < 8; i++)
				hi64 = (hi64 << 8) | d->salt[i];
			for (i = 8; i < 14; i++)
				lo64 = (lo64 << 8) | d->salt[i];
			hi64 ^= ssrc;
			lo64 = (lo64 << 16) ^ (index << 16);
			for (i = 0; i < 8; i++)
				iv[i] = (guint8)(hi64 >> (8 * (7 - i)));
			for (i = 0; i < 8; i++)
				iv[8 + i] = (guint8)(lo64 >> (8 * (7 - i)));
		}

		plain_len = body_len - hl;
		plain = g_malloc(plain_len);
		if (!ard_aes256_ctr(d->cipher_key, iv, pkt + hl, plain_len, plain))
		{
			g_free(plain);
			continue;
		}

		if (payload)
			*payload = plain;
		if (payload_len)
			*payload_len = plain_len;
		rc = 1;

state_update:
		{
			if (si < 0)
			{
				if (d->slot_count >= ARD_SRTP_MAX_SSRC)
				{
					/* table full — overwrite slot 0 (oldest in practice) */
					si = 0;
				}
				else
				{
					si = d->slot_count++;
				}
				d->slots[si].ssrc = ssrc;
				d->slots[si].roc = 0;
				d->slots[si].max_seq = 0;
				d->slots[si].initialized = 0;
				d->slots[si].count = 0;
			}
			if (!d->slots[si].initialized)
			{
				d->slots[si].roc = roc;
				d->slots[si].max_seq = seq;
				d->slots[si].initialized = 1;
			}
			else
			{
				guint64 new_full = ((guint64)roc << 16) | seq;
				guint64 cur_full = ((guint64)d->slots[si].roc << 16) |
					d->slots[si].max_seq;
				if (new_full > cur_full)
				{
					d->slots[si].roc = roc;
					d->slots[si].max_seq = seq;
				}
			}
			d->slots[si].count++;
		}
		goto out;
	}

out:
	pthread_mutex_unlock(&d->lock);
	return rc;
}


guint32
ard_srtp_primary_ssrc(ArdSRTPDecryptor *d, gint tier)
{
	/* First SSRC of the tier's consecutive group — delegates to
	 * ard_srtp_ssrc_group (the grouping lives in exactly one place;
	 * the previous inline copy had the same gi-bookkeeping bug that
	 * split every SSRC into its own group). */
	guint32 ssrc = 0;

	if (ard_srtp_ssrc_group(d, tier, &ssrc, 1) > 0)
		return ssrc;
	return 0;
}

/* The tier's consecutive-SSRC group members (reference:
 * get_primary_ssrc_group — Apple emits one SSRC per tile; group size =
 * the tilesPerFrame we offered).  Fills out[] (ascending ssrc), returns
 * the count (0 on error).  Same grouping rules as
 * ard_srtp_primary_ssrc: runs of consecutive ssrcs (diff <= 1), capped
 * at tiles_per_frame, best group = highest packet total. */
guint
ard_srtp_ssrc_group(ArdSRTPDecryptor *d, gint tier,
	guint32 *out, guint max)
{
	guint32 ssrcs[ARD_SRTP_MAX_SSRC];
	guint32 counts[ARD_SRTP_MAX_SSRC];
	guint n = 0, i, j;
	/* groups[g] = {first_ssrc, total, n_members, member_start_idx} —
	 * members live in ssrcs[] (sorted), so a member list is a slice. */
	guint groups[ARD_SRTP_MAX_SSRC][4];
	guint n_groups = 0;

	if (d == NULL || out == NULL || max == 0)
		return 0;
	pthread_mutex_lock(&d->lock);
	for (i = 0; i < d->slot_count; i++)
	{
		if (d->slots[i].count > 0)
		{
			ssrcs[n] = d->slots[i].ssrc;
			counts[n] = d->slots[i].count;
			n++;
		}
	}
	pthread_mutex_unlock(&d->lock);
	if (n == 0)
		return 0;

	for (i = 1; i < n; i++)
	{
		guint32 s = ssrcs[i], c = counts[i];
		for (j = i; j > 0 && ssrcs[j - 1] > s; j--)
		{
			ssrcs[j] = ssrcs[j - 1];
			counts[j] = counts[j - 1];
		}
		ssrcs[j] = s;
		counts[j] = c;
	}

	/* Grouping — reference get_primary_ssrc_group, translated literally:
	 * seed group 0 with the smallest ssrc; EXTEND THE LAST GROUP while
	 * consecutive (diff <= 1) and below the tiles_per_frame cap; else
	 * start a new group.  (The previous gi-bookkeeping version created a
	 * new group on every iteration — invisible with one SSRC, fatal with
	 * the 4-tile stream: only 1 of 4 tiles got adopted.) */
	{
		gint grp = d->tiles_per_frame > 0 ? d->tiles_per_frame : 1;
		guint gi = 0;
		guint cur_size = 1, cur_total = counts[0];
		guint32 cur_last = ssrcs[0];

		groups[0][0] = ssrcs[0];
		groups[0][1] = counts[0];
		groups[0][2] = 1;
		groups[0][3] = 0;
		n_groups = 1;
		for (i = 1; i < n; i++)
		{
			if (ssrcs[i] - cur_last <= 1 &&
			    cur_size < (guint)grp)
			{
				cur_size++;
				cur_total += counts[i];
				cur_last = ssrcs[i];
				groups[gi][1] = cur_total;
				groups[gi][2] = cur_size;
			}
			else
			{
				gi = n_groups++;
				groups[gi][0] = ssrcs[i];
				groups[gi][1] = counts[i];
				groups[gi][2] = 1;
				groups[gi][3] = i;
				cur_size = 1;
				cur_total = counts[i];
				cur_last = ssrcs[i];
			}
		}
	}

	/* pick groups[tier] by highest total (selection sort, tiny n) */
	{
		guint t = (tier >= (gint)n_groups) ? (guint)(n_groups - 1) : (guint)tier;
		for (i = 0; i + 1 < n_groups; i++)
		{
			for (j = i + 1; j < n_groups; j++)
			{
				if (groups[j][1] > groups[i][1])
				{
					guint32 tmp4[4];
					memcpy(tmp4, groups[i], sizeof(tmp4));
					memcpy(groups[i], groups[j], sizeof(tmp4));
					memcpy(groups[j], tmp4, sizeof(tmp4));
				}
			}
		}
		{
			guint start = groups[t][3];
			guint cnt = groups[t][2];
			guint k;
			for (k = 0; k < cnt && k < max; k++)
				out[k] = ssrcs[start + k];
			return k;
		}
	}
}

void
ard_srtp_forget_ssrcs_except(ArdSRTPDecryptor *d,
	const guint32 *keep, gint n_keep)
{
	gint i, j;
	if (d == NULL)
		return;
	pthread_mutex_lock(&d->lock);
	for (i = 0; i < d->slot_count; i++)
	{
		gint found = 0;
		for (j = 0; j < n_keep; j++)
		{
			if (keep[j] == d->slots[i].ssrc)
			{
				found = 1;
				break;
			}
		}
		if (!found)
		{
			d->slots[i] = d->slots[d->slot_count - 1];
			d->slot_count--;
			i--;
		}
	}
	pthread_mutex_unlock(&d->lock);
}

void
ard_srtp_state_snapshot(ArdSRTPDecryptor *d,
	guint32 **ssrcs, guint32 **rocs, guint32 **max_seqs, gint *n)
{
	guint32 *s_out = NULL, *r_out = NULL, *m_out = NULL;
	gint count = 0, i;

	if (d == NULL || n == NULL)
		return;
	pthread_mutex_lock(&d->lock);
	for (i = 0; i < d->slot_count; i++)
	{
		if (d->slots[i].initialized)
			count++;
	}
	if (count > 0)
	{
		s_out = g_malloc0(sizeof(guint32) * count);
		r_out = g_malloc0(sizeof(guint32) * count);
		m_out = g_malloc0(sizeof(guint32) * count);
		{
			gint k = 0;
			for (i = 0; i < d->slot_count; i++)
			{
				if (d->slots[i].initialized)
				{
					s_out[k] = d->slots[i].ssrc;
					r_out[k] = d->slots[i].roc;
					m_out[k] = d->slots[i].max_seq;
					k++;
				}
			}
		}
	}
	pthread_mutex_unlock(&d->lock);
	if (ssrcs)
		*ssrcs = s_out;
	if (rocs)
		*rocs = r_out;
	if (max_seqs)
		*max_seqs = m_out;
	*n = count;
}

guint32
ard_srtp_ssrc_count(ArdSRTPDecryptor *d, guint32 ssrc)
{
	guint32 n = 0;
	gint i;

	if (d == NULL)
		return 0;
	pthread_mutex_lock(&d->lock);
	for (i = 0; i < d->slot_count; i++)
	{
		if (d->slots[i].ssrc == ssrc && d->slots[i].initialized)
		{
			n = d->slots[i].count;
			break;
		}
	}
	pthread_mutex_unlock(&d->lock);
	return n;
}

/* ------------------------------------------------------------------ */
/*  SRTP sender                                                        */
/* ------------------------------------------------------------------ */

ArdSRTPEncryptor *
ard_srtp_encryptor_new(const guint8 blob[46], guint32 ssrc)
{
	ArdSRTPEncryptor *e = g_malloc0(sizeof(ArdSRTPEncryptor));
	ard_srtp_kdf(blob, blob + 32, 0, e->cipher_key, 32);
	ard_srtp_kdf(blob, blob + 32, 1, e->auth_key, 20);
	ard_srtp_kdf(blob, blob + 32, 2, e->salt, 14);
	e->ssrc = ssrc;
	pthread_mutex_init(&e->lock, NULL);
	return e;
}

void
ard_srtp_encryptor_free(ArdSRTPEncryptor *e)
{
	if (e == NULL)
		return;
	pthread_mutex_destroy(&e->lock);
	g_free(e);
}

guint8 *
ard_srtp_encrypt(ArdSRTPEncryptor *e, const guint8 *payload, gsize len,
	gint pt, gint marker, gsize *out_len)
{
	guint32 seq_now, roc_now, ts_now;
	guint8 hdr[12];
	guint8 *ct, *body, *tag, *out;
	guint8 iv[16];
	guint64 index;
	guint i;
	gsize body_len;

	if (e == NULL || out_len == NULL)
		return NULL;

	pthread_mutex_lock(&e->lock);
	seq_now = e->seq & 0xFFFF;
	roc_now = e->roc;
	ts_now = e->ts;
	e->seq += 1;
	if (e->seq > 0xFFFF)
	{
		e->seq = 0;
		e->roc += 1;
	}
	e->ts += 480;
	pthread_mutex_unlock(&e->lock);

	hdr[0] = 0x80;
	hdr[1] = (guint8)((pt & 0x7F) | (marker ? 0x80 : 0));
	be16_put(hdr + 2, seq_now);
	be32_put(hdr + 4, ts_now);
	be32_put(hdr + 8, e->ssrc);

	index = ((guint64)roc_now << 16) | seq_now;
	{
		/* 128-bit IV = (salt14 || 00 00) ^ (ssrc << 64) ^ (index << 16) */
		guint64 hi64 = 0;
		guint64 lo64 = 0;
		for (i = 0; i < 8; i++)
			hi64 = (hi64 << 8) | e->salt[i];
		for (i = 8; i < 14; i++)
			lo64 = (lo64 << 8) | e->salt[i];
		hi64 ^= e->ssrc;
		lo64 = (lo64 << 16) ^ (index << 16);
		for (i = 0; i < 8; i++)
			iv[i] = (guint8)(hi64 >> (8 * (7 - i)));
		for (i = 0; i < 8; i++)
			iv[8 + i] = (guint8)(lo64 >> (8 * (7 - i)));
	}

	ct = g_malloc(len ? len : 1);
	if (!ard_aes256_ctr(e->cipher_key, iv, payload, len, ct))
	{
		g_free(ct);
		return NULL;
	}

	body_len = 12 + len;
	body = g_malloc(body_len);
	memcpy(body, hdr, 12);
	if (len)
		memcpy(body + 12, ct, len);

	out = g_malloc(body_len + ARD_SRTP_AUTH_TAG_LEN);
	memcpy(out, body, body_len);
	tag = out + body_len;
	{
		guint8 roc_be[4];
		be32_put(roc_be, roc_now);
		if (!ard_hmac_sha1_10(e->auth_key, out, body_len, roc_be, 4, tag))
		{
			g_free(out);
			g_free(body);
			g_free(ct);
			return NULL;
		}
	}
	g_free(body);
	g_free(ct);
	*out_len = body_len + ARD_SRTP_AUTH_TAG_LEN;
	return out;
}

/* ------------------------------------------------------------------ */
/*  SRTCP                                                              */
/* ------------------------------------------------------------------ */

ArdSRTCP *
ard_srtcp_new(const guint8 blob[46])
{
	ArdSRTCP *x = g_malloc0(sizeof(ArdSRTCP));
	ard_srtp_kdf(blob, blob + 32, 3, x->cipher_key, 32);
	ard_srtp_kdf(blob, blob + 32, 4, x->auth_key, 20);
	ard_srtp_kdf(blob, blob + 32, 5, x->salt, 14);
	pthread_mutex_init(&x->lock, NULL);
	return x;
}

void
ard_srtcp_free(ArdSRTCP *x)
{
	if (x == NULL)
		return;
	pthread_mutex_destroy(&x->lock);
	g_free(x);
}

static void
srtcp_build_iv(const guint8 salt[14], guint32 ssrc, guint32 index, guint8 iv[16])
{
	guint8 idx_be[4];
	memcpy(iv, salt, 14);
	iv[14] = 0;
	iv[15] = 0;
	be32_put(idx_be, ssrc);
	iv[4] ^= idx_be[0];
	iv[5] ^= idx_be[1];
	iv[6] ^= idx_be[2];
	iv[7] ^= idx_be[3];
	be32_put(idx_be, index);
	iv[10] ^= idx_be[0];
	iv[11] ^= idx_be[1];
	iv[12] ^= idx_be[2];
	iv[13] ^= idx_be[3];
}

guint8 *
ard_srtcp_protect(ArdSRTCP *x, const guint8 *pkt, gsize len, gsize *out_len)
{
	guint32 index, ssrc;
	guint8 iv[16];
	guint8 idx_be[4];
	gsize pt_len, out_len2;
	guint8 *pt, *out;

	if (x == NULL || pkt == NULL || len < 8 + 4 || out_len == NULL)
		return NULL;

	pthread_mutex_lock(&x->lock);
	index = x->index;
	x->index += 1;
	pthread_mutex_unlock(&x->lock);

	ssrc = be32(pkt + 4);
	srtcp_build_iv(x->salt, ssrc, index, iv);

	pt_len = len - 8;
	out_len2 = len + 4 + ARD_SRTP_AUTH_TAG_LEN;
	pt = g_malloc(pt_len ? pt_len : 1);
	if (!ard_aes256_ctr(x->cipher_key, iv, pkt + 8, pt_len, pt))
	{
		g_free(pt);
		return NULL;
	}

	out = g_malloc(out_len2);
	memcpy(out, pkt, 8);
	if (pt_len)
		memcpy(out + 8, pt, pt_len);
	be32_put(idx_be, 0x80000000u | index);
	memcpy(out + 8 + pt_len, idx_be, 4);
	if (!ard_hmac_sha1_10(x->auth_key, out, 8 + pt_len + 4, NULL, 0,
			out + 8 + pt_len + 4))
	{
		g_free(out);
		g_free(pt);
		return NULL;
	}
	g_free(pt);
	*out_len = out_len2;
	return out;
}

int
ard_srtcp_unprotect(ArdSRTCP *x, const guint8 *pkt, gsize len,
	guint8 **out, gsize *out_len)
{
	guint32 e_index, ssrc;
	guint8 mac10[10];
	guint8 iv[16];
	gsize ct_len, out_len2;
	guint8 *plain, *o;

	if (x == NULL || pkt == NULL || len < 8 + 4 + ARD_SRTP_AUTH_TAG_LEN)
		return 0;
	if (out == NULL || out_len == NULL)
		return 0;

	e_index = be32(pkt + len - 4 - ARD_SRTP_AUTH_TAG_LEN);
	if (!ard_hmac_sha1_10(x->auth_key, pkt, len - ARD_SRTP_AUTH_TAG_LEN,
			NULL, 0, mac10))
	{
		return 0;
	}
	if (memcmp(mac10, pkt + len - ARD_SRTP_AUTH_TAG_LEN, ARD_SRTP_AUTH_TAG_LEN))
	{
		return 0;
	}

	ssrc = be32(pkt + 4);
	ct_len = len - 8 - 4 - ARD_SRTP_AUTH_TAG_LEN;
	out_len2 = 8 + ct_len;

	if ((e_index & 0x80000000u) == 0)
	{
		o = g_malloc(out_len2);
		memcpy(o, pkt, 8);
		if (ct_len)
			memcpy(o + 8, pkt + 8, ct_len);
		*out = o;
		*out_len = out_len2;
		return 1;
	}

	{
		guint32 index = e_index & 0x7FFFFFFFu;
		srtcp_build_iv(x->salt, ssrc, index, iv);
		plain = g_malloc(ct_len ? ct_len : 1);
		if (!ard_aes256_ctr(x->cipher_key, iv, pkt + 8, ct_len, plain))
		{
			g_free(plain);
			return 0;
		}
		o = g_malloc(out_len2);
		memcpy(o, pkt, 8);
		if (ct_len)
			memcpy(o + 8, plain, ct_len);
		g_free(plain);
		*out = o;
		*out_len = out_len2;
		return 1;
	}
}
