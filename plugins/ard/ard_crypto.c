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
 * ard_crypto.c — OpenSSL + zlib helpers for the ARD plugin.
 *
 * Everything here is a small, auditable wrapper:
 *   - RSA PKCS#1 v1.5 encryption (DER SPKI public key)
 *   - AES-128 ECB one-shot blocks (credential slots, rekey blob)
 *   - the enc1103 record-layer stream cipher: two *persistent*
 *     AES-128-CBC contexts (encrypt / decrypt) sharing key + IV,
 *     with per-direction u32 counters that never reset
 *   - SHA-1/256/512 one-shots
 *   - PBKDF2-HMAC-SHA512 (SRP)
 *   - zlib inflate/deflate with Z_SYNC_FLUSH framing (Apple's
 *     cursor + clipboard payloads end in a sync flush, so a plain
 *     inflate(...) / deflate(...) pair is not enough)
 */

#include "ard_internal.h"

#include <string.h>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/err.h>

#define ARD_MAC_LEN 20   /* SHA-1, used by the record layer (protocol.c) */

/* ------------------------------------------------------------------ */
/*  One-shot primitives                                                */
/* ------------------------------------------------------------------ */

int
ard_rsa_pkcs1v15_encrypt(const unsigned char *der, int der_len,
	const unsigned char *in, int in_len,
	unsigned char *out, int out_max, int *out_len)
{
	EVP_PKEY *pkey = NULL;
	EVP_PKEY_CTX *ctx = NULL;
	size_t len = 0;
	int ret = -1;

	pkey = d2i_PUBKEY(NULL, &der, der_len);
	if (pkey == NULL)
		return -1;

	ctx = EVP_PKEY_CTX_new(pkey, NULL);
	if (ctx == NULL)
		goto out;

	if (EVP_PKEY_encrypt_init(ctx) <= 0)
		goto out;
	/* Default padding for an RSA key is EVP_PKEY_RSA_PKCS1_PADDING —
	 * exactly what the ARD auth expects. */
	if (EVP_PKEY_encrypt(ctx, NULL, &len, in, (size_t)in_len) <= 0)
		goto out;
	if ((int)len > out_max)
		goto out;
	if (EVP_PKEY_encrypt(ctx, out, &len, in, (size_t)in_len) <= 0)
		goto out;
	*out_len = (int)len;
	ret = 0;

out:
	EVP_PKEY_CTX_free(ctx);
	EVP_PKEY_free(pkey);
	return ret;
}

static int
ard_aes128_block(const unsigned char key[16], const unsigned char *in,
	unsigned char *out, int nblocks, int enc)
{
	EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
	int l = 0;
	int ret = -1;

	if (c == NULL)
		return -1;
	if (EVP_CipherInit_ex(c, EVP_aes_128_ecb(), NULL, key, NULL, enc) <= 0)
		goto out;
	EVP_CIPHER_CTX_set_padding(c, 0);
	if (EVP_CipherUpdate(c, out, &l, in, nblocks * 16) <= 0)
		goto out;
	ret = 0;

out:
	EVP_CIPHER_CTX_free(c);
	return ret;
}

void
ard_aes128_ecb(const unsigned char key[16], const unsigned char *in,
	unsigned char *out, int nblocks)
{
	ard_aes128_block(key, in, out, nblocks, 1);
}

static void
ard_aes128_ecb_dec(const unsigned char key[16], const unsigned char *in,
	unsigned char *out, int nblocks)
{
	ard_aes128_block(key, in, out, nblocks, 0);
}

int
ard_sha1(const unsigned char *d, int l, unsigned char out[20])
{
	unsigned int outl = 0;
	return EVP_Digest(d, (size_t)l, out, &outl, EVP_sha1(), NULL) == 1
		&& outl == 20;
}

int
ard_sha256(const unsigned char *d, int l, unsigned char out[32])
{
	unsigned int outl = 0;
	return EVP_Digest(d, (size_t)l, out, &outl, EVP_sha256(), NULL) == 1
		&& outl == 32;
}

int
ard_sha512(const unsigned char *d, int l, unsigned char out[64])
{
	unsigned int outl = 0;
	return EVP_Digest(d, (size_t)l, out, &outl, EVP_sha512(), NULL) == 1
		&& outl == 64;
}

void
ard_pbkdf2_hmac_sha512(const char *password,
	const unsigned char *salt, int salt_len, int iterations,
	unsigned char out[128])
{
	PKCS5_PBKDF2_HMAC(password, (int)strlen(password), salt,
		salt_len, iterations, EVP_sha512(), 128, out);
}

/* ------------------------------------------------------------------ */
/*  enc1103 stream cipher                                              */
/* ------------------------------------------------------------------ */

static int
ard_cbc_ctx(void **slot, const unsigned char *key, const unsigned char *iv,
	int enc)
{
	EVP_CIPHER_CTX *ctx = slot ? *slot : NULL;
	if (ctx == NULL)
		ctx = EVP_CIPHER_CTX_new();
	if (ctx == NULL)
		return -1;
	/* Re-Init with key+iv resets the IV state — exactly what a fresh
	 * setup or a rekey requires; the per-direction counters live in the
	 * struct and are deliberately NOT touched here. */
	if (EVP_CipherInit_ex(ctx, EVP_aes_128_cbc(), NULL, key, iv, enc) <= 0)
		return -1;
	/* Records are exact block multiples with no PKCS#7 padding. With the
	 * default padding on, EVP_DecryptUpdate withholds the last block of
	 * every call, which corrupts the stream. */
	EVP_CIPHER_CTX_set_padding(ctx, 0);
	*slot = ctx;
	return 0;
}

void
ard_stream_cipher_reset(ArdStreamCipher *c,
	const unsigned char key[16], const unsigned char iv[16])
{
	memcpy(c->cbc_key, key, 16);
	memcpy(c->iv_enc, iv, 16);
	memcpy(c->iv_dec, iv, 16);
	c->enc_ctr = 0;
	c->dec_ctr = 0;
	ard_cbc_ctx(&c->enc_ctx, key, iv, 1);
	ard_cbc_ctx(&c->dec_ctx, key, iv, 0);
	if (c->rx == NULL)
		c->rx = g_byte_array_new();
	else
		g_byte_array_set_size(c->rx, 0);
	pthread_mutex_init(&c->lock, NULL);
}

void
ard_stream_cipher_free(ArdStreamCipher *c)
{
	EVP_CIPHER_CTX_free((EVP_CIPHER_CTX *)c->enc_ctx);
	EVP_CIPHER_CTX_free((EVP_CIPHER_CTX *)c->dec_ctx);
	c->enc_ctx = NULL;
	c->dec_ctx = NULL;
	if (c->rx != NULL) {
		g_byte_array_free(c->rx, TRUE);
		c->rx = NULL;
	}
	pthread_mutex_destroy(&c->lock);
	c->cbc_key[0] = 0;
	c->iv_enc[0] = 0;
	c->iv_dec[0] = 0;
	c->enc_ctr = 0;
	c->dec_ctr = 0;
	c->wrap_key[0] = 0;
}

void
ard_stream_cipher_setup_from_blob(ArdStreamCipher *c,
	const unsigned char blob[36], const unsigned char ecb_key[16])
{
	unsigned char key[16];
	unsigned char iv[16];

	/* cbc_key  = AES-128-ECB-decrypt(ecb_key, blob[4..20])
	 * cbc_iv   = AES-128-ECB-decrypt(ecb_key, blob[20..36])
	 * (blob[0..4] is the generation counter, unused on the client.) */
	ard_aes128_ecb_dec(ecb_key, blob + 4, key, 1);
	ard_aes128_ecb_dec(ecb_key, blob + 20, iv, 1);

	memcpy(c->wrap_key, ecb_key, 16);
	ard_stream_cipher_reset(c, key, iv);
}

void
ard_stream_cipher_rekey(ArdStreamCipher *c, const unsigned char blob[36])
{
	unsigned char key[16];
	unsigned char iv[16];
	EVP_CIPHER_CTX *enc = (EVP_CIPHER_CTX *)c->enc_ctx;
	EVP_CIPHER_CTX *dec = (EVP_CIPHER_CTX *)c->dec_ctx;

	ard_aes128_ecb_dec(c->wrap_key, blob + 4, key, 1);
	ard_aes128_ecb_dec(c->wrap_key, blob + 20, iv, 1);

	/* Rotate: the new content key becomes the NEXT rekey's wrap key.
	 * The counters survive a rekey (daemon contract, RFC §6). */
	memcpy(c->wrap_key, key, 16);
	memcpy(c->cbc_key, key, 16);
	memcpy(c->iv_enc, iv, 16);
	memcpy(c->iv_dec, iv, 16);

	/* Re-Init resets the IV state of both directions. */
	if (enc != NULL) {
		EVP_CipherInit_ex(enc, EVP_aes_128_cbc(), NULL, key, iv, 1);
		EVP_CIPHER_CTX_set_padding(enc, 0);
	}
	if (dec != NULL) {
		EVP_CipherInit_ex(dec, EVP_aes_128_cbc(), NULL, key, iv, 0);
		EVP_CIPHER_CTX_set_padding(dec, 0);
	}
}

/* One block-multiple update on the persistent context. The context
 * carries the IV state across calls, which is the whole point. */
void
ard_aes128_cbc(ArdStreamCipher *c, int direction,
	const unsigned char *in, unsigned char *out, int nblocks)
{
	EVP_CIPHER_CTX *ctx;
	int l = 0;

	if (direction == 1) {
		ctx = (EVP_CIPHER_CTX *)c->enc_ctx;
		EVP_EncryptUpdate(ctx, out, &l, in, nblocks * 16);
	} else {
		ctx = (EVP_CIPHER_CTX *)c->dec_ctx;
		EVP_DecryptUpdate(ctx, out, &l, in, nblocks * 16);
	}
}

/* ------------------------------------------------------------------ */
/*  zlib with Z_SYNC_FLUSH framing                                     */
/* ------------------------------------------------------------------ */

/* Fill `out` (cap bytes) from the whole input stream.
 * Returns 0 on success, -1 on error or output overflow. */
static int
ard_inflate_to(const unsigned char *in, gsize in_len,
	unsigned char *out, gsize cap, gsize *out_len)
{
	z_stream strm;
	int rc;

	memset(&strm, 0, sizeof(strm));
	if (inflateInit(&strm) != Z_OK)
		return -1;

	strm.next_in = (unsigned char *)in;
	strm.avail_in = (uInt)in_len;
	strm.next_out = out;
	strm.avail_out = (uInt)cap;

	for (;;) {
		if (strm.avail_in == 0) {
			/* Input exhausted. A Z_SYNC_FLUSH-terminated stream needs
			 * one more call to finalise the sync point. */
			rc = inflate(&strm, Z_SYNC_FLUSH);
			if (rc == Z_STREAM_END || rc == Z_OK || rc == Z_BUF_ERROR)
				break;
			inflateEnd(&strm);
			return -1;
		}
		rc = inflate(&strm, Z_NO_FLUSH);
		if (rc == Z_STREAM_END)
			break;
		if (rc == Z_OK)
			continue;
		inflateEnd(&strm);
		return -1;
	}

	*out_len = (gsize)(cap - strm.avail_out);
	inflateEnd(&strm);
	return 0;
}

gint
ard_zlib_inflate(const unsigned char *in, gsize in_len,
	guint32 expected_out, guchar **out, gsize *out_len)
{
	gsize cap = expected_out > 0 ? expected_out : 4096;
	guchar *buf;
	int rc;

	for (int attempt = 0; attempt < 4; attempt++) {
		buf = g_malloc(cap + 1);
		rc = ard_inflate_to(in, in_len, buf, cap, out_len);
		if (rc == 0) {
			*out = buf;
			return 0;
		}
		/* Either a real error or the buffer was too small. We cannot
		 * distinguish them from zlib's status codes here, so a couple
		 * of retry attempts with a larger buffer are harmless. */
		g_free(buf);
		cap *= 2;
	}
	/* buf was already freed on the last failed iteration (above). */
	return -1;
}

/* Deflate `in` and terminate the stream with Z_SYNC_FLUSH (Apple's
 * clipboard payload framing). */
gint
ard_zlib_deflate_syncflush(const unsigned char *in, gsize in_len,
	unsigned char **out, gsize *out_len)
{
	z_stream strm;
	unsigned char *buf;
	gsize cap = in_len + (in_len >> 2) + 256 + 64;
	int rc;

	for (int attempt = 0; attempt < 4; attempt++) {
		buf = g_malloc(cap + 1);
		memset(&strm, 0, sizeof(strm));
		if (deflateInit(&strm, Z_DEFAULT_COMPRESSION) != Z_OK) {
			g_free(buf);
			return -1;
		}
		strm.next_in = (unsigned char *)in;
		strm.avail_in = (uInt)in_len;
		strm.next_out = buf;
		strm.avail_out = (uInt)cap;

		rc = -1;
		while (strm.avail_in > 0) {
			rc = deflate(&strm, Z_NO_FLUSH);
			if (rc != Z_OK)
				break;
		}
		if (rc == Z_OK)
			rc = deflate(&strm, Z_SYNC_FLUSH);
		if (rc == Z_OK || rc == Z_BUF_ERROR) {
			*out_len = (gsize)(cap - strm.avail_out);
			deflateEnd(&strm);
			*out = buf;
			return 0;
		}
		deflateEnd(&strm);
		g_free(buf);
		cap *= 2;
	}
	g_free(buf);
	return -1;
}
