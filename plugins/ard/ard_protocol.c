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
 * ard_protocol.c — the Apple Remote Desktop protocol engine, v1
 * (framebuffer profile):
 *
 *   - socket layer (non-blocking connect, timeout reads, MSG_PEEK)
 *   - the enc1103 record layer (AES-128-CBC + plain SHA-1 MAC,
 *     per-direction counters, rekey) — based on the
 *     iShareScreen reference implementation
 *   - SRP auth (primary) with the RSA1-credential path as fallback
 *   - ClientInit / ServerInit, Apple SessionSelect (share console /
 *     alternate session)
 *   - the plaintext prelude (ViewerInfo 0x21 + 0x12 followup +
 *     SetDisplayConfiguration 0x1d + SetEncodings)
 *   - steady-state S2C dispatch: 0x14 control, 0x1f clipboard,
 *     0x00 framebuffer updates (Raw / zlib / RawBE32 blits, cursor,
 *     display layout, rekey)
 *   - input: keyboard (0x04), pointer (0x05 plaintext / 0x10 record),
 *     clipboard out (0x1f), clipboard fetch (0x0b), 0x15 mode enable
 */

#include "ard_internal.h"
#include "ard_offers_gen.h"		/* ARD_VIDEO_OFFER / ARD_AUDIO_OFFER */
#include "ard_media.h"		/* media lifecycle: prepare / negotiate / stop */

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#include <openssl/bn.h>
#include <openssl/rand.h>

/* ------------------------------------------------------------------ */
/*  Logging                                                            */
/* ------------------------------------------------------------------ */

/*  ARD_LOG / ARD_WARN come from ard_internal.h: shared, gated logging
 *  (ARD_LOG only when G_MESSAGES_DEBUG=ard/"all" or ARD_DEBUG=1;
 *  ARD_WARN always). Both use the lock-free raw-stdio writer. */

/* Byte-level wire tracing (part of the verbose ARD_LOG channel).
 * Captures TX plaintext/wire bytes and RX bytes so the exact handshake
 * exchange can be diffed against the reference. */
static void
ard_hexdump(const char *tag, const guint8 *p, gsize n)
{
	GString *s;
	gsize i;

	if (!ard_debug_enabled() || p == NULL || n == 0)
		return;
	s = g_string_new(NULL);
	g_string_append_printf(s, "ard: %s %u B:", tag, (unsigned)n);
	for (i = 0; i < n && i < 384; i++)
		g_string_append_printf(s, " %02x", p[i]);
	if (n > 384)
		g_string_append(s, " …");
	ard_logv("%s", s->str);
	g_string_free(s, TRUE);
}

/* ------------------------------------------------------------------ */
/*  Big-endian byte helpers                                            */
/* ------------------------------------------------------------------ */

static guint16
rd16(const guint8 *p)
{
	return (guint16)((p[0] << 8) | p[1]);
}

static guint32
rd32(const guint8 *p)
{
	return ((guint32)p[0] << 24) | ((guint32)p[1] << 16) |
		((guint32)p[2] << 8) | (guint32)p[3];
}

static guint64
rd64(const guint8 *p)
{
	guint64 v = 0;
	int i;
	for (i = 0; i < 8; i++)
		v = (v << 8) | p[i];
	return v;
}

static void
wr16(guint8 *p, guint16 v)
{
	p[0] = (guint8)(v >> 8);
	p[1] = (guint8)(v & 0xFF);
}

static void
wr32(guint8 *p, guint32 v)
{
	p[0] = (guint8)(v >> 24);
	p[1] = (guint8)((v >> 16) & 0xFF);
	p[2] = (guint8)((v >> 8) & 0xFF);
	p[3] = (guint8)(v & 0xFF);
}

/* IEEE-754 fields are big-endian on the wire
 * Native memcpy on x86-64 emits little-endian, so go
 * through the integer bit pattern explicitly. */
static void
wrf32(guint8 *p, float v)
{
	guint32 bits;
	memcpy(&bits, &v, 4);
	wr32(p, bits);
}

static void
wrf64(guint8 *p, double v)
{
	guint64 bits;
	memcpy(&bits, &v, 8);
	guint32 hi = (guint32)(bits >> 32);
	guint32 lo = (guint32)(bits & 0xFFFFFFFF);
	wr32(p, hi);
	wr32(p + 4, lo);
}

/* ------------------------------------------------------------------ */
/*  Socket layer                                                       */
/* ------------------------------------------------------------------ */

static gint
ard_set_rcv_timeout(gint sock, int timeout_ms)
{
	struct timeval tv;
	tv.tv_sec = timeout_ms / 1000;
	tv.tv_usec = (timeout_ms % 1000) * 1000;
	return setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

/* Send timeout. Without SO_SNDTIMEO a blocked TCP send (a stalled /
 * half-dead peer that stopped acking) holds ard_send_all inside the
 * cipher lock, so the keepalive, the RTCP thread's RR/NACK/FIR, and every
 * other send stall behind it. Bound the send so a wedged peer cannot
 * silence the whole TX path (reference binds its socket both ways). */
static gint
ard_set_snd_timeout(gint sock, int timeout_ms)
{
	struct timeval tv;
	tv.tv_sec = timeout_ms / 1000;
	tv.tv_usec = (timeout_ms % 1000) * 1000;
	return setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

gint
ard_socket_connect_timeout(const gchar *host, gint port, int timeout_s,
		gchar *err, gsize err_len)
{
	struct addrinfo hints;
	struct addrinfo *res = NULL;
	struct addrinfo *ai;
	char portstr[16];
	int fd = -1;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	g_snprintf(portstr, sizeof(portstr), "%d", port);

	if (getaddrinfo(host, portstr, &hints, &res) != 0) {
		if (err && err_len)
			g_snprintf(err, err_len, "getaddrinfo(%s:%d) failed", host, port);
		return -1;
	}

	for (ai = res; ai != NULL; ai = ai->ai_next) {
		int flags = -1;
		fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (fd < 0)
			continue;
		flags = fcntl(fd, F_GETFL, 0);
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);
		if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
			goto ready;
		if (errno != EINPROGRESS) {
			close(fd);
			fd = -1;
			continue;
		}
		{
			GPollFD pfd = { fd, G_IO_OUT, 0 };
			if (g_poll(&pfd, 1, timeout_s * 1000) <= 0 ||
					!(pfd.revents & G_IO_OUT)) {
				close(fd);
				fd = -1;
				continue;
			}
		}
		{
			int soerr = 0;
			socklen_t sl = sizeof(soerr);
			getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
			if (soerr != 0) {
				close(fd);
				fd = -1;
				continue;
			}
		}
	ready:
		fcntl(fd, F_SETFL, flags);
		break;
	}

	freeaddrinfo(res);

	if (fd < 0) {
		if (err && err_len)
			g_snprintf(err, err_len, "cannot connect to %s:%d", host, port);
		return -1;
	}

	{
		int one = 1;
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	}
	ard_set_rcv_timeout(fd, 15000);
	ard_set_snd_timeout(fd, 5000);
	return fd;
}

gint
ard_send_all(gint sock, const void *buf, gsize len)
{
	const guint8 *p = (const guint8 *)buf;
	gsize off = 0;

	ard_hexdump("TX(raw)", p, len);
	while (off < len) {
		ssize_t n = send(sock, p + off, len - off, MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			ARD_WARN("send: %s", g_strerror(errno));
			return 0;
		}
		off += (gsize)n;
	}
	return 1;
}

gssize
ard_recv_exact(gint sock, void *buf, gsize len, int timeout_ms)
{
	guint8 *p = (guint8 *)buf;
	gsize got = 0;
	gint64 deadline = g_get_monotonic_time() / 1000 + (gint64)timeout_ms;

	while (got < len) {
		gint64 now;
		ssize_t n;
		now = g_get_monotonic_time() / 1000;
		if (now >= deadline)
			return (gssize)got;
		ard_set_rcv_timeout(sock, (int)(deadline - now));
		n = recv(sock, p + got, len - got, 0);
		if (n > 0) {
			got += (gsize)n;
			continue;
		}
		if (n == 0)
			return (gssize)got;	/* EOF — return what we have */
		if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
			continue;
		return -1;
	}
	return (gssize)len;
}

gssize
ard_recv_noread(gint sock, unsigned char *buf, gsize len, int timeout_ms)
{
	gssize n;

	ard_set_rcv_timeout(sock, timeout_ms);
	n = recv(sock, buf, len, MSG_PEEK);
	if (n > 0)
		return n;
	if (n == 0)
		return 0;
	/* timeout / EINTR → "no prompt"; real errors → -1 */
	if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
		return 0;
	return -1;
}

/* One recv() attempt, appended to a reassembly buffer (record layer). */
static int
rd_append(gint sock, GByteArray *rb, int timeout_ms)
{
	guint8 tmp[8192];
	ssize_t r;

	ard_set_rcv_timeout(sock, timeout_ms);
	r = recv(sock, tmp, sizeof(tmp), 0);
	if (r > 0) {
		ard_hexdump("RX(raw)", tmp, (gsize)r);
		g_byte_array_append(rb, tmp, (gsize)r);
		return 1;
	}
	if (r == 0) {
		ARD_LOG("rd_append: recv=0 (connection closed)");
		return -1;
	}
	if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
		return 0;
	}
	ARD_LOG("rd_append: recv=-1 errno=%d (%s)", errno, g_strerror(errno));
	return -1;
}

/* ------------------------------------------------------------------ */
/*  enc1103 record layer                                               */
/* ------------------------------------------------------------------ */

/*
 * Wire format (byte-exact per the reference implementation):
 *
 *   encrypt: framed = u16be(len(pt)) + pt + zeros(pad)
 *            mac    = SHA1(u32be(counter) + framed)      (plain SHA-1)
 *            block  = framed + mac                        (% 16 == 0)
 *            wire   = u16be(len(ct)) + ct, ct = CBC(block)
 *
 *   decrypt: CBC-dec the block (always consumes IV state), then find the
 *            counter c in [ctr_start-1, ctr_start+5] with
 *            mac == SHA1(u32be(c) + body); on a hit, the message is
 *            body[2 : 2 + u16be(body[0:2])]. Records with len(ct) <= 20
 *            carry the whole plaintext as the message (no MAC). A MAC
 *            miss drops the record; the wire position advances either way.
 */

int
ard_record_send(gint sock, ArdStreamCipher *c,
		const unsigned char *pt, gsize pt_len)
{
	gsize pad, framed_len, block_len, wire_len;
	unsigned char *block, *wire, *hb;
	unsigned char mac[20];
	guint32 counter;
	gint rc;

	if (c == NULL || pt_len > 0xFFFF)
		return 0;

	ard_hexdump("TX(rec-plaintext)", pt, pt_len);
	pthread_mutex_lock(&c->lock);
	counter = c->enc_ctr;
	pad = (16 - ((2 + pt_len + 20) % 16)) % 16;
	framed_len = 2 + pt_len + pad;
	block_len = framed_len + 20;
	block = g_malloc0(block_len);
	block[0] = (unsigned char)(pt_len >> 8);
	block[1] = (unsigned char)(pt_len & 0xFF);
	if (pt_len > 0)
		memcpy(block + 2, pt, pt_len);
	hb = g_malloc(4 + framed_len);
	wr32(hb, counter);
	memcpy(hb + 4, block, framed_len);
	ard_sha1(hb, (int)(4 + framed_len), mac);
	g_free(hb);
	memcpy(block + framed_len, mac, 20);
	ard_aes128_cbc(c, 1, block, block, (int)(block_len / 16));
	c->enc_ctr = counter + 1;
	wire_len = 2 + block_len;
	wire = g_malloc(wire_len);
	wire[0] = (unsigned char)(block_len >> 8);
	wire[1] = (unsigned char)(block_len & 0xFF);
	memcpy(wire + 2, block, block_len);
	rc = ard_send_all(sock, wire, wire_len);
	g_free(wire);
	g_free(block);
	pthread_mutex_unlock(&c->lock);
	return rc;
}

int
ard_record_recv(gint sock, ArdStreamCipher *c, GByteArray *rb,
		unsigned char **buf, gsize *buf_len, int timeout_ms)
{
	guint16 ct_len;
	unsigned char *pt;
	unsigned char *out = NULL;
	gsize out_len = 0;

	*buf = NULL;
	*buf_len = 0;
	if (c == NULL || rb == NULL)
		return -1;

	/* Record length (2 bytes), then the ciphertext body. */
	while (rb->len < 2) {
		int r = rd_append(sock, rb, timeout_ms);
		if (r < 0)
			return -1;
		if (r == 0)
			return 0;
	}
	ct_len = rd16(rb->data);
	if (ct_len == 0 || (ct_len % 16) != 0) {
		ARD_WARN("record: bad frame length %u — resetting buffer", ct_len);
		g_byte_array_set_size(rb, 0);
		return 0;
	}
	while (rb->len < 2 + (gsize)ct_len) {
		int r = rd_append(sock, rb, 15000);
		if (r < 0)
			return -1;
		if (r == 0)
			return 0;
	}

	pt = g_malloc((gsize)ct_len);
	ard_aes128_cbc(c, 0, rb->data + 2, pt, (int)(ct_len / 16));
	g_byte_array_remove_range(rb, 0, 2 + (gsize)ct_len);

	pthread_mutex_lock(&c->lock);
	if (ct_len <= 20) {
		/* Whole plaintext is the message: no MAC, no inner length. */
		out = g_memdup2(pt, ct_len);
		out_len = ct_len;
		ard_hexdump("RX(plaintext)", out, out_len);
		g_free(pt);
		pthread_mutex_unlock(&c->lock);
		*buf = out;
		*buf_len = out_len;
		return (int)out_len;
	}
	{
		const unsigned char *body = pt;
		const unsigned char *mac = pt + (gsize)ct_len - 20;
		gsize body_len = (gsize)ct_len - 20;
		guint16 inner_len = rd16(pt);
		guint32 ctr_start = c->dec_ctr;
		gint ret = 0;

		c->dec_ctr += 1;
		if (2 + (gsize)inner_len + 20 > (gsize)ct_len) {
			ARD_WARN("record: inner length %u truncated", inner_len);
		} else {
			unsigned char *hb = g_malloc(4 + body_len);
			guint32 lo = (ctr_start > 1) ? ctr_start - 1 : 0;
			guint32 cand;

			memcpy(hb + 4, body, body_len);
			for (cand = lo; cand < ctr_start + 6; cand++) {
				unsigned char calc[20];
				wr32(hb, cand);
				ard_sha1(hb, (int)(4 + body_len), calc);
				if (memcmp(calc, mac, 20) == 0) {
					c->dec_ctr = cand + 1;
					out = g_memdup2(pt + 2, inner_len);
					out_len = inner_len;
					ret = (int)inner_len;
					ard_hexdump("RX(plaintext)", out, out_len);
					break;
				}
			}
			g_free(hb);
		}
		if (ret == 0)
			ARD_LOG("record: MAC miss at counter %u — dropping", ctr_start);
		g_free(pt);
		pthread_mutex_unlock(&c->lock);
		if (ret == 0)
			return 0;
	}
	*buf = out;
	*buf_len = out_len;
	return (int)out_len;
}

/* ------------------------------------------------------------------ */
/*  Clipboard: reassembler + 0x1f text extraction                      */
/* ------------------------------------------------------------------ */

void
ard_clip_reassembler_init(ArdClipReassembler *r)
{
	memset(r, 0, sizeof(*r));
}

void
ard_clip_reassembler_free(ArdClipReassembler *r)
{
	g_free(r->buf);
	memset(r, 0, sizeof(*r));
}

guint8 *
ard_clip_reassembler_feed(ArdClipReassembler *r,
		const guint8 *frame, gsize frame_len, gsize *full_len)
{
	*full_len = 0;
	if (frame_len == 0)
		return NULL;
	if (r->expect == 0) {
		/* Only the first frame carries the 16-byte header. */
		if (frame_len < 16)
			return NULL;
		r->expect = 16 + rd32(frame + 12);
	}
	if (r->len + frame_len > r->cap) {
		gsize ncap = r->len + frame_len;
		if (ncap < 4096)
			ncap = 4096;
		r->buf = g_realloc(r->buf, ncap);
		r->cap = ncap;
	}
	memcpy(r->buf + r->len, frame, frame_len);
	r->len += frame_len;
	if (r->len < r->expect)
		return NULL;
	{
		gsize done = r->expect;
		guint8 *out = g_memdup2(r->buf, done);
		r->expect = 0;
		r->len = 0;
		*full_len = done;
		return out;
	}
}

gchar *
ard_clipboard_text_from_0x1f(const guint8 *msg, gsize msg_len)
{
	guint32 clen, inner_size;
	unsigned char *inner = NULL;
	gchar *text = NULL;
	gsize off = 0, item_count, inner_len = 0;
	gint i;

	if (msg == NULL || msg_len < 16)
		return NULL;

	clen = rd32(msg + 12);
	inner_size = rd32(msg + 8);
	if (msg_len < 16 + (gsize)clen)
		return NULL;

	if (ard_zlib_inflate(msg + 16, clen, inner_size,
			(unsigned char **)&inner, &inner_len) != 0 || inner == NULL) {
		ARD_WARN("clipboard: decompress failed");
		return NULL;
	}

	if (inner_len < 4) {
		g_free(inner);
		return NULL;	/* empty clipboard */
	}
	item_count = rd32(inner + off);
	off += 4;
	if (item_count > 64) {
		ARD_WARN("clipboard: implausible item count %u",
				(unsigned)item_count);
		item_count = 64;
	}

	for (i = 0; i < (gint)item_count; i++) {
		gsize name_len, reserved, alias_count, data_len, k;
		const guint8 *uti;
		const guint8 *data;

		if (off + 4 > inner_len)
			break;
		name_len = rd32(inner + off);
		off += 4;
		if (off + name_len > inner_len)
			break;
		uti = inner + off;
		off += name_len;
		if (off + 8 > inner_len)
			break;
		reserved = rd32(inner + off);
		alias_count = rd32(inner + off + 4);
		off += 8;
		for (k = 0; k < alias_count && k < 16; k++) {
			gsize an, av;
			if (off + 4 > inner_len)
				goto short_read;
			an = rd32(inner + off);
			off += 4;
			if (off + an + 4 > inner_len)
				goto short_read;
			off += an;
			av = rd32(inner + off);
			off += 4;
			if (off + av > inner_len)
				goto short_read;
			off += av;
		}
		if (off + 4 > inner_len)
			break;
		data_len = rd32(inner + off);
		off += 4;
		if (off + data_len > inner_len)
			break;
		data = inner + off;
		off += data_len;

		{
			gchar *uti_str = g_strndup((const gchar *)uti, name_len);
			gint hit =
				g_strcmp0(uti_str, "public.utf8-plain-text") == 0 ||
				(g_str_has_prefix(uti_str, "public.") &&
				 strstr(uti_str, "text") != NULL) ||
				g_strcmp0(uti_str, "com.apple.traditional-mac-plain-text") == 0;
			if (hit && text == NULL) {
				if (g_strcmp0(uti_str, "public.utf8-plain-text") == 0)
					text = g_strndup((const gchar *)data, data_len);
				else if (strstr(uti_str, "utf16") != NULL)
					text = g_convert((const gchar *)data, (gssize)data_len,
							"UTF-8",
							strstr(uti_str, "external") != NULL ?
							"UTF-16BE" : "UTF-16LE", NULL, NULL, NULL);
				else if (g_strcmp0(uti_str,
						"com.apple.traditional-mac-plain-text") == 0)
					text = g_convert((const gchar *)data, (gssize)data_len,
							"UTF-8", "ISO-8859-1", NULL, NULL, NULL);
				else
					text = g_strndup((const gchar *)data, data_len);
			}
			g_free(uti_str);
		}
		(void)reserved;
	}

short_read:
	g_free(inner);
	if (text != NULL)
		ARD_LOG("clipboard recv: text=%d chars", (gint)g_utf8_strlen(text, -1));
	return text;
}

/* ------------------------------------------------------------------ */
/*  Builders (client → server)                                         */
/* ------------------------------------------------------------------ */

/* Handshake list: byte-identical to the reference (HP_ENCODINGS_FULL), sent
 * before enc1103 so the server still announces the 1103 rekey. -223 is a
 * signed 32-bit pseudo-encoding (0xFFFFFF21 on the wire). Exposed to
 * ard_media.c (the 0x1c media-offer phase re-sends it as the first
 * record of the negotiation). */
const gint32 HP_ENCODINGS_FULL[] = {
	1010, 1011, 1002, 6, 16, 1104, 1100, -223, 1101, 1105, 1107, 1109, 1110
};

#define HP_ENC_COUNT (guint16)(sizeof(HP_ENCODINGS_FULL) / sizeof(HP_ENCODINGS_FULL[0]))

/* Explicit count for callers outside this translation unit (the local
 * #define over sizeof is not portable across TUs). */
const guint16 ARD_HP_ENC_COUNT = HP_ENC_COUNT;

/* ViewerInfo 0x21 (66 B, empty extra) + the 12-byte 0x12 followup. */
static void
ard_build_plaintext_prelude(guint8 *out)
{
	/* 0x21 ViewerInfo: BBHHIIIIIII + 32 B command mask. */
	const guint8 mask[32] = { 0xb0, 0, 0x0c, 0x03, 0x90, 0, 0, 0, 0, 0, 0x40,
		0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

	out[0] = 0x21;
	out[1] = 0x00;
	wr16(out + 2, 0x3E);		/* msg size after this field: 62 */
	wr16(out + 4, 1);
	wr32(out + 6, 2);		/* app_id */
	wr32(out + 10, 6);
	wr32(out + 14, 1);
	wr32(out + 18, 0);		/* app version (6,1,0) */
	wr32(out + 22, 15);
	wr32(out + 26, 3);
	wr32(out + 30, 0);		/* OS version (15,3,0) */
	memcpy(out + 34, mask, 32);
	/* 0x12 followup (12 B) — all-1s fields are load-bearing. */
	out[66] = 0x12;
	out[67] = 0x00;
	wr16(out + 68, 1);
	wr16(out + 70, 1);
	wr16(out + 72, 1);
	wr32(out + 74, 1);
}

void
ard_build_set_encodings(guint8 *out, const gint32 *list, guint16 n)
{
	guint16 i;

	out[0] = 0x02;
	out[1] = 0x00;
	wr16(out + 2, n);
	for (i = 0; i < n; i++)
		wr32(out + 4 + i * 4, (guint32)list[i]);
}

/* 0x1d SetDisplayConfiguration.
 *
 * Byte-for-byte port of the reference `build_virtual_display`
 * logical 1920×1080, hidpi_scale 2.0 (Retina backing), hdr=False,
 * the 5-mode heterogeneous table scaled from the native kModes
 * template. Callers pass the logical (point) w/h; the default call
 * site uses 1920×1080 regardless of ServerInit dims — the daemon
 * picks the encoder canvas from the 0x451 layout answer, not here.
 *
 * `reserved` at di+0x96 is always 7 (native Screen Sharing value);
 * its low byte (di+0x99 = 0x07) was earlier read as the alt-user
 * login hint, but decompilation shows +0x96 is forwarded verbatim as
 * `rotations` and nothing branches on it — the alt path and the
 * console path emit byte-identical 0x1d */
#define ARD_VDISPLAY_MODE_COUNT 5
static const guint32 ard_native_mode_pts[ARD_VDISPLAY_MODE_COUNT][2] = {
	{ 1920, 1080 }, { 1440, 900 }, { 1920, 1080 }, { 1440, 810 },
	{ 1312, 848 }
};

static void
ard_build_virtual_display(guint8 *out, guint16 w, guint16 h, const gchar *name)
{
	const gsize di_size = 0x9C + 28 * ARD_VDISPLAY_MODE_COUNT;
	gsize name_len;
	guint8 *di = out + 12;	/* 0x1d header (8 B) + displayInfo */
	float fx = 369.4545593261719f;
	float fy = 207.81817626953125f;
	double refresh = 60.0;
	double sx = (w > 0) ? (double)w / 1920.0 : 1.0;
	double sy = (h > 0) ? (double)h / 1080.0 : 1.0;
	int i;

	name_len = strlen(name);
	if (name_len > 119)
		name_len = 119;

	/* header = pack(">BBHHHI", 0x1d, 0, 8+di_size, 1, 1, 0). */
	out[0] = 0x1d;
	out[1] = 0x00;
	wr16(out + 2, (guint16)(8 + di_size));
	wr16(out + 4, 1);
	wr16(out + 6, 1);
	wr32(out + 8, 0);

	wr16(di, (guint16)di_size);
	memcpy(di + 2, name, name_len);
	memset(di + 2 + name_len, 0, 0x7A - 2 - name_len);
	wr32(di + 0x7A, 1);	/* display_flags: DYNAMIC_RESOLUTION */
	wr32(di + 0x7E, 4);	/* display_type: virtual display */
	wrf32(di + 0x82, fx);	/* physical panel mm (native capture, BE) */
	wrf32(di + 0x86, fy);
	wr32(di + 0x8A, 3840);	/* max_width — native constant */
	wr32(di + 0x8E, 2160);	/* max_height — native constant */
	wr16(di + 0x92, 0);	/* current_mode_index */
	wr16(di + 0x94, 0);	/* preferred_mode_index */
	wr32(di + 0x96, 7);	/* reserved — native sends 7 */
	wr16(di + 0x9A, ARD_VDISPLAY_MODE_COUNT);

	/* Heterogeneous mode table (native kModes scaled to the target):
	 * point dims = template × sx/sy, pixel dims = points × 2 (Retina). */
	for (i = 0; i < ARD_VDISPLAY_MODE_COUNT; i++) {
		guint32 msw = (guint32)(ard_native_mode_pts[i][0] * sx + 0.5);
		guint32 msh = (guint32)(ard_native_mode_pts[i][1] * sy + 0.5);
		guint32 mw = (guint32)(msw * 2.0 + 0.5);
		guint32 mh = (guint32)(msh * 2.0 + 0.5);
		guint8 *m = di + 0x9C + 28 * i;
		wr32(m, mw);
		wr32(m + 4, mh);
		wr32(m + 8, msw);
		wr32(m + 12, msh);
		wrf64(m + 16, refresh);
		wr32(m + 24, 0);	/* mode_flags: hdr off (reference default) */
	}
}

void
ard_build_fbu_request(guint8 *out, guint8 inc, guint16 x, guint16 y,
		guint16 w, guint16 h)
{
	out[0] = 0x03;
	out[1] = inc;
	wr16(out + 2, x);
	wr16(out + 4, y);
	wr16(out + 6, w);
	wr16(out + 8, h);
}

static void
ard_build_auto_pasteboard(guint8 *out)
{
	out[0] = 0x15;
	out[1] = 0x00;
	wr16(out + 2, 1);	/* mode=1: start monitoring pasteboard */
	memset(out + 4, 0, 4);
}

static void
ard_build_clipboard_fetch(guint8 *out)
{
	out[0] = 0x0b;
	out[1] = 0x00;	/* full-data fetch (bit0 = 0) */
	memset(out + 2, 0, 6);
}

/* 0x1f clipboard send: 16-byte header + Z_SYNC_FLUSH deflate of the
 * inner NSPasteboard archive (single utf-8 text item). */
static gboolean
ard_build_clipboard_send(guint8 **out, gsize *out_len, const gchar *text)
{
	const gchar *uti = "public.utf8-plain-text";
	gsize uti_len = strlen(uti);
	gsize text_len = strlen(text);
	gsize inner_len = 4 + 4 + uti_len + 4 + 4 + 4 + text_len;
	guint8 *inner;
	unsigned char *comp = NULL;
	gsize comp_len = 0;

	inner = g_malloc(inner_len);
	{
		gsize p = 0;
		wr32(inner + p, 1);
		p += 4;
		wr32(inner + p, (guint32)uti_len);
		p += 4;
		memcpy(inner + p, uti, uti_len);
		p += uti_len;
		wr32(inner + p, 0);	/* reserved */
		p += 4;
		wr32(inner + p, 0);	/* alias_count */
		p += 4;
		wr32(inner + p, (guint32)text_len);
		p += 4;
		memcpy(inner + p, text, text_len);
	}

	if (ard_zlib_deflate_syncflush(inner, inner_len, &comp, &comp_len) != 0) {
		g_free(inner);
		return FALSE;
	}
	g_free(inner);

	*out = g_malloc(16 + comp_len);
	(*out)[0] = 0x1f;
	(*out)[1] = 0x00;
	(*out)[2] = 0x00;	/* promise = 0: full data */
	(*out)[3] = 0x00;
	(*out)[4] = 0;	/* reserved */
	(*out)[5] = 0;
	(*out)[6] = 0;
	(*out)[7] = 0;
	wr32(*out + 8, (guint32)inner_len);	/* uncompressed size, u32 BE */
	wr32(*out + 12, (guint32)comp_len);	/* compressed size, u32 BE */
	memcpy(*out + 16, comp, comp_len);
	g_free(comp);
	*out_len = 16 + comp_len;
	return TRUE;
}

/* ------------------------------------------------------------------ */
/*  Auth helpers                                                       */
/* ------------------------------------------------------------------ */

/*
 * RSA1 init: send 15 B, receive u32be len + packet; the packet carries
 * key_len = u32be(pkt[2:6]) and a DER SPKI public key at pkt[6].
 */
#define ARD_RSA1_INIT "\x21\x00\x00\x00\x0a\x01\x00RSA1\x00\x00\x00\x00"

static int
ard_rsa1_init2(gint sock, guint8 **der, gsize *der_len)
{
	guint8 hdr[4];
	guint32 pkt_len;
	guint8 *pkt;
	gsize key_len;
	gsize got;

	*der = NULL;
	*der_len = 0;
	if (ard_send_all(sock, ARD_RSA1_INIT, 15) != 1)
		return -1;
	got = ard_recv_exact(sock, hdr, 4, 15000);
	if (got < 4)
		return -1;
	pkt_len = rd32(hdr);
	if (pkt_len < 8 || pkt_len > (1u << 20)) {
		ARD_WARN("auth: implausible RSA1 packet size %u", pkt_len);
		return -1;
	}
	pkt = g_malloc(pkt_len);
	if (ard_recv_exact(sock, pkt, pkt_len, 15000) < (gssize)pkt_len) {
		g_free(pkt);
		return -1;
	}
	key_len = rd32(pkt + 2);
	if (key_len < 64 || key_len > (gsize)(pkt_len - 6)) {
		g_free(pkt);
		return -1;
	}
	*der = g_memdup2(pkt + 6, key_len);
	*der_len = key_len;
	g_free(pkt);
	return 0;
}

typedef int (*ard_auth_fn)(ArdSession *s, gint sock, const guint8 *der,
		gsize der_len);

/* ------------------------------------------------------------------ */
/*  SRP math                                                           */
/* ------------------------------------------------------------------ */

static int
ard_srp_srp_solve(const guint8 *N, const guint8 *salt, gsize salt_len,
		guint64 iterations, const gchar *password,
		const guint8 *B, gsize B_len,
		guint8 *A_out, guint8 *M1_out, guint8 *K_out)
{
	BIGNUM *bN = NULL, *bg = NULL, *bx = NULL, *a = NULL, *x_raw = NULL,
		*x = NULL, *gx = NULL, *k = NULL, *kgx = NULL, *base = NULL,
		*exp = NULL, *ux = NULL, *S = NULL;
	BN_CTX *bnctx = NULL;
	unsigned char dk[128];
	unsigned char inner[64];
	unsigned char x64[64];
	unsigned char k64[64];
	unsigned char u64[64];
	unsigned char K[64];
	unsigned char hn[64], hg[64], hempty[64];
	gchar *pw = NULL;
	int ret = -1;

	bnctx = BN_CTX_new();
	if (bnctx == NULL)
		return -1;

	/* x = int(SHA512(salt || SHA512(b":" || PBKDF2(pw, salt, iter, 128)))) */
	ard_pbkdf2_hmac_sha512(password, salt, (int)salt_len, (int)iterations, dk);
	{
		/* inner = SHA512(":" || dk) — 129-byte buffer starting with ':'
		 * (Apple's SASL srp.so prepends the empty-username separator). */
		guchar *innerbuf = g_malloc(1 + 128);
		innerbuf[0] = ':';
		memcpy(innerbuf + 1, dk, 128);
		if (ard_sha512(innerbuf, 129, inner) != 1) {
			g_free(innerbuf);
			goto out;
		}
		g_free(innerbuf);
	}
	{
		guchar *si = g_malloc(salt_len + 64);
		memcpy(si, salt, salt_len);
		memcpy(si + salt_len, inner, 64);
		if (ard_sha512(si, (int)(salt_len + 64), x64) != 1) {
			g_free(si);
			goto out;
		}
		g_free(si);
	}

	/* k = int(SHA512(N_512 || g_512)) — g = 5, padded to 512 bytes. */
	{
		guchar *ng = g_malloc(512 + 512);
		memcpy(ng, N, 512);
		memset(ng + 512, 0, 511);
		ng[1023] = 5;
		if (ard_sha512(ng, 1024, k64) != 1) {
			g_free(ng);
			goto out;
		}
		g_free(ng);
	}

	/* a = random in [1, N-1] */
	a = BN_new();
	x_raw = BN_bin2bn(x64, 64, NULL);
	bN = BN_bin2bn(N, 512, NULL);
	bg = BN_new();
	BN_set_word(bg, 5);
	k = BN_bin2bn(k64, 64, NULL);
	if (a == NULL || x_raw == NULL || bN == NULL || bg == NULL || k == NULL)
		goto out;
	{
		unsigned char rb[64];
		BIGNUM *rn = NULL, *Nm1 = NULL;
		if (RAND_bytes(rb, 64) != 1)
			goto out;
		rn = BN_bin2bn(rb, 64, NULL);
		Nm1 = BN_new();
		if (rn == NULL || Nm1 == NULL)
			goto out;
		BN_copy(Nm1, bN);
		BN_sub_word(Nm1, 1);
		if (!BN_nnmod(a, rn, Nm1, bnctx) || BN_is_zero(a))
			BN_add_word(a, 1);	/* keep a in [1, N-1] */
		BN_free(Nm1);
		BN_free(rn);
	}

	/* A = g^a mod N */
	{
		BIGNUM *A = BN_new();
		if (A == NULL || !BN_mod_exp(A, bg, a, bN, bnctx)) {
			BN_free(A);
			goto out;
		}
		/* pad to 512 (bn2bin strips leading zeros) */
		{
			guchar tmp[512];
			int bl = BN_num_bytes(A);
			memset(tmp, 0, 512);
			BN_bn2bin(A, tmp + (512 - bl));
			memcpy(A_out, tmp, 512);
		}
		BN_free(A);
	}

	/* u = int(SHA512(A_512 || B)) */
	{
		guchar *ab = g_malloc(512 + B_len);
		memcpy(ab, A_out, 512);
		memcpy(ab + 512, B, B_len);
		if (ard_sha512(ab, (int)(512 + B_len), u64) != 1) {
			g_free(ab);
			goto out;
		}
		g_free(ab);
	}

	/* x = x_raw mod N */
	x = BN_new();
	if (x == NULL || !BN_nnmod(x, x_raw, bN, bnctx))
		goto out;

	/* S = (B - k·g^x mod N)^(a + u·x) mod N */
	gx = BN_new();
	kgx = BN_new();
	bx = BN_new();
	if (gx == NULL || kgx == NULL || bx == NULL ||
			!BN_mod_exp(gx, bg, x, bN, bnctx) ||
			!BN_mod_mul(kgx, k, gx, bN, bnctx))
		goto out;
	{
		BIGNUM *bB = BN_bin2bn(B, (int)B_len, NULL);
		BN_sub(bx, bB, kgx);
		if (BN_is_negative(bx))
			BN_add(bx, bN, bx);
		BN_free(bB);
	}
	ux = BN_new();
	{
		BIGNUM *bu = BN_bin2bn(u64, 64, NULL);
		if (ux == NULL || bu == NULL)
			goto out;
		if (!BN_mul(ux, bu, x, bnctx)) {
			BN_free(bu);
			goto out;
		}
		BN_free(bu);
	}
	exp = BN_new();
	if (exp == NULL || !BN_add(exp, a, ux))
		goto out;
	S = BN_new();
	if (S == NULL || !BN_mod_exp(S, bx, exp, bN, bnctx))
		goto out;

	/* K = SHA512(S_512) */
	{
		guchar s512[512];
		int bl = BN_num_bytes(S);
		memset(s512, 0, 512);
		BN_bn2bin(S, s512 + (512 - bl));
		if (ard_sha512(s512, 512, K) != 1)
			goto out;
	}

	/* M1 = SHA512(xor(hN,hG) || SHA512("") || salt || A || B || K) */
	{
		guchar *m1buf;
		gsize m1len;
		guchar *xorhg;
		int i2;

		if (ard_sha512(N, 512, hn) != 1)
			goto out;
		{
			guchar gp[512];
			memset(gp, 0, 511);
			gp[511] = 5;
			if (ard_sha512(gp, 512, hg) != 1)
				goto out;
		}
		if (ard_sha512((const guchar *)"", 0, hempty) != 1)
			goto out;
		xorhg = g_malloc(64);
		for (i2 = 0; i2 < 64; i2++)
			xorhg[i2] = hn[i2] ^ hg[i2];
		m1len = 64 + 64 + salt_len + 512 + B_len + 64;
		m1buf = g_malloc(m1len);
		memcpy(m1buf, xorhg, 64);
		memcpy(m1buf + 64, hempty, 64);
		memcpy(m1buf + 128, salt, salt_len);
		memcpy(m1buf + 128 + salt_len, A_out, 512);
		memcpy(m1buf + 128 + salt_len + 512, B, B_len);
		memcpy(m1buf + m1len - 64, K, 64);
		if (ard_sha512(m1buf, (int)m1len, M1_out) != 1) {
			g_free(m1buf);
			g_free(xorhg);
			goto out;
		}
		g_free(m1buf);
		g_free(xorhg);
	}

	if (K_out != NULL)
		memcpy(K_out, K, 64);

	ret = 0;
out:
	BN_free(bN);
	BN_free(bg);
	BN_free(bx);
	BN_free(a);
	BN_free(x_raw);
	BN_free(x);
	BN_free(gx);
	BN_free(k);
	BN_free(kgx);
	BN_free(base);
	BN_free(exp);
	BN_free(ux);
	BN_free(S);
	BN_CTX_free(bnctx);
	g_free(pw);
	return ret;
}

/*
 * SRP auth (primary). Returns 0 on success and stashes the 16-byte
 * master key (SHA256(K)[:16]) in *master.
 */
static int
ard_auth_srp(ArdSession *s, gint sock, const guint8 *der, gsize der_len)
{
	guint8 enc[256];
	guint8 *c2s1, *inner, *payload;
	guint8 hdr[4];
	guint32 s2c1_len;
	guint8 *s2c1;
	gsize salt_len, B_len;
	const guint8 *salt, *B;
	guint64 iterations;
	guint16 cap_len;
	const guint8 *cap;
	guchar *cap_copy = NULL;
	guint8 A[512], M1[64];
	guint8 K[64];
	guint8 *sd, *pay;
	gsize sd_len, pay_len;
	guint8 m2len_hdr[4];
	guint8 result[4];
	gssize got;

	/* c2s1: u16le(1) "RSA1\0\2" u16be(256) RSA(user) + 384 pad */
	{
		gsize user_len = strlen(s->username);
		gsize inner_len = 4 + user_len + 3;
		gsize payload_len = 4 + inner_len;
		gsize enc_len = 0;
		gsize pad;

		inner = g_malloc(inner_len);
		wr32(inner, (guint32)user_len);
		memcpy(inner + 4, s->username, user_len);
		/* trailing 3 zero bytes */
		payload = g_malloc(payload_len);
		wr32(payload, (guint32)inner_len);
		memcpy(payload + 4, inner, inner_len);
		g_free(inner);

		if (ard_rsa_pkcs1v15_encrypt(der, (int)der_len, payload,
				(int)payload_len, enc, (int)sizeof(enc), (int *)&enc_len) != 0
				|| enc_len != 256) {
			g_free(payload);
			ARD_WARN("auth: SRP RSA encrypt of c2s1 failed");
			return -1;
		}
		g_free(payload);
		pad = ARD_SRP_C2S1_SIZE - (2 + 6 + 2 + 256);
		c2s1 = g_malloc0(ARD_SRP_C2S1_SIZE);
		c2s1[0] = 0x01;	/* u16 LE type=1 */
		memcpy(c2s1 + 2, "RSA1\x00\x02", 6);
		wr16(c2s1 + 8, 256);
		memcpy(c2s1 + 10, enc, 256);
		(void)pad;
	}
	{
		guint8 len_hdr[4];
		wr32(len_hdr, ARD_SRP_C2S1_SIZE);
		if (ard_send_all(sock, len_hdr, 4) != 1 ||
				ard_send_all(sock, c2s1, ARD_SRP_C2S1_SIZE) != 1) {
			g_free(c2s1);
			return -1;
		}
	}
	g_free(c2s1);

	/* s2c1 */
	got = ard_recv_exact(sock, hdr, 4, 15000);
	if (got < 4) {
		ARD_WARN("auth: SRP s2c1 header recv failed (got=%d)", (int)got);
		return -1;
	}
	s2c1_len = rd32(hdr);
	if (s2c1_len < 1000) {
		ARD_LOG("auth: s2c1 size %u < 1000 — server fell back",
				(unsigned)s2c1_len);
		return -1;	/* caller reopens with non-SRP */
	}
	if (s2c1_len > (1u << 20)) {
		ARD_WARN("auth: SRP s2c1 too large (%u)", (unsigned)s2c1_len);
		return -1;
	}
	s2c1 = g_malloc(s2c1_len);
	if (ard_recv_exact(sock, s2c1, s2c1_len, 15000) < (gssize)s2c1_len) {
		g_free(s2c1);
		ARD_WARN("auth: SRP s2c1 body recv failed (want=%u)", (unsigned)s2c1_len);
		return -1;
	}

	/* Fixed 1165-B layout (defensive checks). */
	if (s2c1_len < 570 || s2c1[12] != 0x00) {
		g_free(s2c1);
		ARD_WARN("auth: malformed s2c1 (DER marker)");
		return -1;
	}
	{
		const guint8 *N = s2c1 + 13;	/* 512 B */
		gsize pos = 525;
		gsize salt_off;

		if (rd16(s2c1 + 525) != 1 || s2c1[527] != 5) {
			g_free(s2c1);
			ARD_WARN("auth: unexpected SRP g");
			return -1;
		}
		salt_len = s2c1[528];
		salt_off = 529;
		pos = salt_off + salt_len;
		if (pos + 2 > s2c1_len) {
			g_free(s2c1);
			return -1;
		}
		B_len = rd16(s2c1 + pos);
		pos += 2;
		if (pos + B_len + 8 + 2 + 64 > s2c1_len) {
			g_free(s2c1);
			return -1;
		}
		B = s2c1 + pos;
		pos += B_len;
		iterations = rd64(s2c1 + pos);
		pos += 8;
		cap_len = rd16(s2c1 + pos);
		pos += 2;
		if (cap_len > 0 && pos + cap_len > s2c1_len) {
			g_free(s2c1);
			return -1;
		}
		cap = s2c1 + pos;
		if (cap_len > 0)
			cap_copy = g_memdup2(cap, cap_len);
		if (iterations > 1000000) {
			ARD_WARN("auth: SRP iteration count %lu too high",
					(unsigned long)iterations);
			g_free(s2c1);
			g_free(cap_copy);
			return -1;
		}
		salt = s2c1 + salt_off;

		if (ard_srp_srp_solve(N, salt, salt_len, iterations, s->password,
				B, B_len, A, M1, K) != 0) {
			g_free(s2c1);
			g_free(cap_copy);
			ARD_WARN("auth: SRP solve failed");
			return -1;
		}
	}
	g_free(s2c1);

	/* c2s2 (1076 B) */
	{
		gsize cap_len2 = cap_len;	/* echo the server's capability list */
		guint8 civ[16];
		if (RAND_bytes(civ, 16) != 1) {
			g_free(cap_copy);
			return -1;
		}
		sd_len = 2 + 512 + 1 + 64 + 2 + cap_len2 + 1 + 16;
		sd = g_malloc(sd_len);
		{
			gsize p = 0;
			wr16(sd + p, 512);
			p += 2;
			memcpy(sd + p, A, 512);
			p += 512;
			sd[p++] = 64;
			memcpy(sd + p, M1, 64);
			p += 64;
			wr16(sd + p, (guint16)cap_len2);
			p += 2;
			if (cap_len2 > 0) {
				memcpy(sd + p, cap_copy, cap_len2);
				p += cap_len2;
			}
			sd[p++] = 16;
			memcpy(sd + p, civ, 16);
			p += 16;
		}
		pay_len = 2 + 6 + 2 + 4 + sd_len;
		if (pay_len > ARD_SRP_C2S2_SIZE) {
			g_free(sd);
			g_free(cap_copy);
			return -1;
		}
		pay = g_malloc0(ARD_SRP_C2S2_SIZE);
		pay[0] = 0x01;	/* u16 LE type=1 */
		memcpy(pay + 2, "RSA1\x00\x02", 6);
		wr16(pay + 8, (guint16)(sd_len + 4));
		wr32(pay + 10, (guint32)sd_len);
		memcpy(pay + 14, sd, sd_len);
		/* remainder is zero (already malloc0'd) */
		g_free(sd);
		g_free(cap_copy);
	}
	{
		guint8 len_hdr[4];
		wr32(len_hdr, ARD_SRP_C2S2_SIZE);
		if (ard_send_all(sock, len_hdr, 4) != 1 ||
				ard_send_all(sock, pay, ARD_SRP_C2S2_SIZE) != 1) {
			g_free(pay);
			return -1;
		}
	}
	g_free(pay);

	/* m2 (unverified in v1) + result */
	got = ard_recv_exact(sock, m2len_hdr, 4, 15000);
	if (got < 4)
		return -1;
	{
		guint32 m2_len = rd32(m2len_hdr);
		guint8 *m2;
		if (m2_len > (1u << 20))
			return -1;
		m2 = g_malloc(m2_len ? m2_len : 1);
		if (m2_len > 0 &&
				ard_recv_exact(sock, m2, m2_len, 15000) < (gssize)m2_len) {
			g_free(m2);
			return -1;
		}
		g_free(m2);
	}
	got = ard_recv_exact(sock, result, 4, 15000);
	if (got < 4)
		return -1;
	if (rd32(result) != 0) {
		ARD_WARN("auth: SRP rejected (code %u)", rd32(result));
		return -1;
	}

	/* wrap key = SHA256(K)[:16] where K = SHA512(S) (64 B, from solve) —
	 * the same 16 B that non-SRP uses (its random AES key). Feeds both
	 * the cmd2 credential ECB and the enc1103 blob unwrapping. */
	{
		guint8 d32[32];
		if (ard_sha256(K, 64, d32) != 1) {
			ARD_WARN("auth: SHA256(K) failed");
			return -1;
		}
		memcpy(s->cipher.wrap_key, d32, 16);
	}
	return 0;
}

/*
 * Non-SRP auth (fallback): AES-128-ECB credential slots + RSA-wrapped
 * AES key. Master key = the random AES key itself.
 */
static int
ard_auth_nonsrp(ArdSession *s, gint sock, const guint8 *der, gsize der_len)
{
	unsigned char aes_key[16];
	unsigned char user64[64], pass64[64];
	unsigned char creds[128], enc_creds[128];
	unsigned char enc_key[256];
	int enc_key_len = 0;
	gsize ulen = strlen(s->username);
	gsize plen = strlen(s->password);
	guint8 auth_blob[6 + 2 + 128 + 2 + 256];
	gsize blob_len = sizeof(auth_blob);
	guint8 pad[4], code[4];
	gssize got;

	if (RAND_bytes(aes_key, 16) != 1)
		return -1;

	/* credential slot: value + NUL, then RANDOM pad to 64 (auth only —
	 * the SessionSelect cmd=2 padding is zero-filled). */
	if (ulen > 63)
		ulen = 63;
	if (plen > 63)
		plen = 63;
	memcpy(user64, s->username, ulen);
	user64[ulen] = 0;
	if (RAND_bytes(user64 + ulen + 1, 64 - ulen - 1) != 1)
		return -1;
	memcpy(pass64, s->password, plen);
	pass64[plen] = 0;
	if (RAND_bytes(pass64 + plen + 1, 64 - plen - 1) != 1)
		return -1;
	memcpy(creds, user64, 64);
	memcpy(creds + 64, pass64, 64);
	ard_aes128_ecb(aes_key, creds, enc_creds, 8);

	if (ard_rsa_pkcs1v15_encrypt(der, (int)der_len, aes_key, 16, enc_key,
			(int)sizeof(enc_key), &enc_key_len) != 0 || enc_key_len != 256) {
		ARD_WARN("auth: non-SRP RSA wrap failed");
		return -1;
	}

	memcpy(auth_blob, "\x01\x00RSA1", 6);
	memcpy(auth_blob + 6, "\x00\x01", 2);
	memcpy(auth_blob + 8, enc_creds, 128);
	memcpy(auth_blob + 136, "\x00\x01", 2);
	memcpy(auth_blob + 138, enc_key, 256);
	{
		guint8 len_hdr[4];
		wr32(len_hdr, (guint32)blob_len);
		if (ard_send_all(sock, len_hdr, 4) != 1 ||
				ard_send_all(sock, auth_blob, blob_len) != 1)
			return -1;
	}

	got = ard_recv_exact(sock, pad, 4, 15000);
	if (got < 4)
		return -1;
	got = ard_recv_exact(sock, code, 4, 15000);
	if (got < 4)
		return -1;
	if (rd32(code) != 0) {
		ARD_WARN("auth: non-SRP rejected (code %u)", rd32(code));
		return -1;
	}
	/* non-SRP: wrap key IS the random AES key (reference: do_nonsrp_auth
	 * returns aes_key) — same 16 B used for cmd2 ECB + enc1103 unwrap. */
	memcpy(s->cipher.wrap_key, aes_key, 16);
	return 0;
}

/* ------------------------------------------------------------------ */
/*  ClientInit / ServerInit                                            */
/* ------------------------------------------------------------------ */

static int
ard_phase_client_init(ArdSession *s, gint sock)
{
	guint8 hdr[24];
	gssize got;
	guint32 name_len;

	if (ard_send_all(sock, "\xc1", 1) != 1)
		return -1;
	got = ard_recv_exact(sock, hdr, 24, 15000);
	if (got < 24)
		return -1;
	s->server_w = rd16(hdr);
	s->server_h = rd16(hdr + 2);
	name_len = rd32(hdr + 20);
	if (name_len > 0) {
		guint8 *name;
		if (name_len > 1024) {
			ARD_LOG("ServerInit name truncated (%u)", name_len);
			name_len = 1024;
		}
		name = g_malloc(name_len);
		if (ard_recv_exact(sock, name, name_len, 15000) < (gssize)name_len) {
			g_free(name);
			return -1;
		}
		s->screen_name = g_strndup((const gchar *)name, name_len);
		g_free(name);
	}
	ARD_LOG("ServerInit: %ux%u name=%s", s->server_w, s->server_h,
			s->screen_name ? s->screen_name : "(none)");
	return 0;
}

/* ------------------------------------------------------------------ */
/*  SessionSelect                                                      */
/* ------------------------------------------------------------------ */

#define ARD_SS_MAGIC "\x00\x4a\x00\x01"

static void
ard_send_clipboard_fetch(ArdSession *s)
{
	guint8 b[8];
	ard_build_clipboard_fetch(b);
	if (s->cipher_active && s->have_cipher)
		ard_record_send(s->sock, &s->cipher, b, 8);
	else
		ard_send_all(s->sock, b, 8);
}

/* Public: re-issue a full-frame FBU request (the "Refresh" tool). */
void
ard_session_request_full_fbu(ArdSession *s)
{
	guint8 req[10];
	ard_build_fbu_request(req, 0, 0, 0, 0xFFFF, 0xFFFF);
	if (s->cipher_active && s->have_cipher)
		ard_record_send(s->sock, &s->cipher, req, 10);
	else
		ard_send_all(s->sock, req, 10);
}

static int
ard_phase_session_select(ArdSession *s, gint sock)
{
	guint8 magic[4];
	gssize got;

	got = ard_recv_noread(sock, magic, 4, 2000);
	if (got < 4)
		return 0;	/* no prompt — continue (bytes stay buffered) */
	if (memcmp(magic, ARD_SS_MAGIC, 4) != 0) {
		/* Not the SS prompt: those 4 bytes are the start of something
		 * else; they were peeked, so re-read them below as normal data. */
		ARD_LOG("SS prompt peek: not magic — ignoring");
		return 0;
	}

	{
		guint8 ssi[76];
		guint32 flags;
		guint8 console_user[64];
		gsize cu_len = 0;

		got = ard_recv_exact(sock, ssi, 76, 500);
		if (got < 76) {
			ARD_LOG("SS prompt: partial read (%d) — treating as no prompt",
					(int)got);
			return 0;
		}
		flags = rd32(ssi + 4);
		/* console_user = NUL-terminated string at offset 0xc. */
		{
			gsize i;
			for (i = 0xc; i < sizeof(ssi); i++) {
				if (ssi[i] == 0)
					break;
				console_user[cu_len++] = ssi[i];
			}
			console_user[cu_len] = 0;
		}
		ARD_LOG("SS prompt: flags=0x%x console_user=%s", (unsigned)flags,
				console_user);

		if (s->alt_session) {
			/* cmd=2: alternate session — two-TCP flow. The caller has
			 * already (re)authenticated on a fresh socket for conn2;
			 * here we only build + send the 200-B body. */
			guint8 body[200];
			unsigned char enc_user[64], enc_pass[64];
			gsize ulen = strlen(s->username);
			gsize plen = strlen(s->password);
			if (ulen > 64)
				ulen = 64;
			if (plen > 64)
				plen = 64;
			memcpy(enc_user, s->username, ulen);
			memset(enc_user + ulen, 0, 64 - ulen);
			memcpy(enc_pass, s->password, plen);
			memset(enc_pass + plen, 0, 64 - plen);
			ard_aes128_ecb(s->cipher.wrap_key, enc_user, enc_user, 4);
			ard_aes128_ecb(s->cipher.wrap_key, enc_pass, enc_pass, 4);
			memset(body, 0, sizeof(body));
			wr16(body, 2);	/* version=2, reserved=0 */
			wr16(body + 2, 0);
			body[6] = 0x02;	/* cmd=2 (reference: bytes([2]) + b"\x00") */
			body[7] = 0x00;
			/* enc_user @ 0x48, enc_pass @ 0x88 */
			memcpy(body + 0x48, enc_user, 64);
			memcpy(body + 0x88, enc_pass, 64);
			{
				guint8 len_hdr[2];
				wr16(len_hdr, (guint16)sizeof(body));
				if (ard_send_all(sock, len_hdr, 2) != 1 ||
						ard_send_all(sock, body, sizeof(body)) != 1) {
					ARD_WARN("SS: cmd=2 send failed");
					return -1;
				}
			}
			{
				guint8 ack[65536];
				ard_set_rcv_timeout(sock, 60000);
				got = recv(sock, ack, sizeof(ack), 0);
				ard_set_rcv_timeout(sock, 15000);
				if (got < 0) {
					ARD_WARN("SS: alt-session timed out after 60s waiting "
							"for server ack");
					return -1;
				}
				if (got == 0) {
					ARD_WARN("SS: server closed before responding");
					return -1;
				}
			}
			return 1;	/* SS prompt was handled */
		}
		else {
			/* cmd=0: share console — single TCP, 72-B body. */
			guint8 body[72];
			gsize clen = cu_len;
			memset(body, 0, sizeof(body));
			wr16(body, 2);
			wr16(body + 2, 0);
			body[6] = 0x00;
			body[7] = 0x00;
			if (clen > sizeof(body) - 10)
				clen = sizeof(body) - 10;
			memcpy(body + 8, console_user, clen);
			{
				guint8 len_hdr[2];
				wr16(len_hdr, (guint16)sizeof(body));
				if (ard_send_all(sock, len_hdr, 2) != 1 ||
						ard_send_all(sock, body, sizeof(body)) != 1) {
					ARD_WARN("SS: cmd=0 send failed");
					return -1;
				}
			}
			{
				guint8 ack[65536];
				ard_set_rcv_timeout(sock, 60000);
				got = recv(sock, ack, sizeof(ack), 0);
				ard_set_rcv_timeout(sock, 15000);
				if (got < 0) {
					ARD_WARN("SS: share-console timed out after 60s waiting "
							"for server ack");
					return -1;
				}
				if (got == 0) {
					ARD_WARN("SS: server closed before responding");
					return -1;
				}
			}
			return 1;
		}
	}
}

/* ------------------------------------------------------------------ */
/*  enc1103 scan + post-toggle                                         */
/* ------------------------------------------------------------------ */

/* ard_dispatch_message() (defined below; declared in ard_media.h) is what
 * the enc1103 scan replays leftover records through. */

/* Feed a run of ciphertext frames through the stream cipher (reference
 * StreamCipher.decrypt_stream): walk u16be-len + ct frames, CBC-decrypt
 * each one (the IV advance IS the state — decryption must run even when
 * the message is discarded), verify the trailing SHA1 MAC against the
 * candidate window [max(0, ctr-1) .. ctr+5] and settle dec_ctr on a hit
 * (else ctr+1). A zero/odd-length/incomplete frame ends the scan and the
 * remainder is discarded — the steady rx loop re-syncs from the socket
 * boundary on the next read.
 * When @dispatch is set, each valid message body is handed to
 * ard_dispatch_message (called OUTSIDE the cipher lock — handlers may
 * themselves send, which re-takes it). Returns bytes consumed. */
static gsize
ard_feed_cipher_tail(ArdSession *s, const guint8 *data, gsize len,
		gboolean dispatch)
{
	gsize off = 0;

	while (off + 2 <= len) {
		guint16 ct_len = rd16(data + off);
		unsigned char *pt;

		if (ct_len == 0 || (ct_len % 16) != 0 ||
				off + 2 + (gsize)ct_len > len)
			break;
		pt = g_malloc(ct_len);
		ard_aes128_cbc(&s->cipher, 0, data + off + 2, pt,
				(int)(ct_len / 16));
		if (ct_len > 20) {
			const unsigned char *body = pt;
			const unsigned char *mac = pt + ct_len - 20;
			gsize body_len = (gsize)ct_len - 20;
			guint16 inner_len = rd16(pt);
			guint32 ctr_start = s->cipher.dec_ctr;
			gint hit = 0;

			pthread_mutex_lock(&s->cipher.lock);
			s->cipher.dec_ctr += 1;
			if (2 + (gsize)inner_len + 20 <= (gsize)ct_len) {
				unsigned char *hb = g_malloc(4 + body_len);
				guint32 lo = (ctr_start > 1) ? ctr_start - 1 : 0;
				guint32 cand;

				memcpy(hb + 4, body, body_len);
				for (cand = lo; cand < ctr_start + 6; cand++) {
					unsigned char calc[20];
					wr32(hb, cand);
					ard_sha1(hb, (int)(4 + body_len), calc);
					if (memcmp(calc, mac, 20) == 0) {
						s->cipher.dec_ctr = cand + 1;
						hit = 1;
						break;
					}
				}
				g_free(hb);
			}
			pthread_mutex_unlock(&s->cipher.lock);
			if (!hit)
				ARD_LOG("cipher: MAC mismatch (frame len %u)",
						(unsigned)ct_len);
		}
		else {
			pthread_mutex_lock(&s->cipher.lock);
			s->cipher.dec_ctr += 1;
			pthread_mutex_unlock(&s->cipher.lock);
		}
		if (dispatch) {
			if (ct_len > 20) {
				guint16 inner_len = rd16(pt);
				if (2 + (gsize)inner_len + 20 <= (gsize)ct_len)
					ard_dispatch_message(s, pt + 2, inner_len);
			}
			else {
				ard_dispatch_message(s, pt, ct_len);
			}
		}
		g_free(pt);
		off += 2 + (gsize)ct_len;
	}
	return off;
}

static int
ard_read_until_enc1103(ArdSession *s, gint sock, const guint8 *ecb_key)
{
	GByteArray *init = g_byte_array_new();
	guint8 *blob = NULL;
	gsize pos = 0;
	gint64 deadline = g_get_monotonic_time() / 1000 + 10000;

	while (g_get_monotonic_time() / 1000 < deadline) {
		int r;
		ard_set_rcv_timeout(sock, 250);
		r = rd_append(sock, init, 250);
		if (r < 0)
			break;
		if (init->len > 0 && r == 0)
			break;
	}
	ard_set_rcv_timeout(sock, 15000);

	if (init->len == 0) {
		ARD_WARN("enc1103: no data from server");
		return -1;
	}

	pos = 0;
	while (pos < init->len) {
		guint8 b = init->data[pos];
		if (b == 0x14 && pos + 8 <= init->len) {
			pos += 8;
			continue;
		}
		if (b == 0x00 && pos + 4 <= init->len) {
			guint16 n_rects = rd16(init->data + pos + 2);
			gsize p = pos + 4;
			guint16 i;
			gboolean found = FALSE;
			for (i = 0; i < n_rects && !found; i++) {
				gint32 enc;
				if (p + 12 > init->len)
					break;
				enc = (gint32)rd32(init->data + p + 8);
				p += 12;
				if (enc == ARD_ENC_REKEY && p + 36 <= init->len) {
					blob = g_memdup2(init->data + p, 36);
					p += 36;
					found = TRUE;
				}
				else if ((enc == 1010 || enc == 1011) && p + 2 <= init->len) {
					guint16 sz = rd16(init->data + p);
					p += 2 + sz;
				}
				else {
					break;
				}
			}
			pos = p;
			break;
		}
		break;
	}

	if (blob == NULL) {
		ARD_WARN("server did not advertise enc1103. Most often this is "
				"rate-limiting on the server — wait 10-15 seconds and retry.");
		g_byte_array_free(init, TRUE);
		return -1;
	}

	ard_stream_cipher_setup_from_blob(&s->cipher, blob, ecb_key);
	g_free(blob);
	s->have_cipher = TRUE;
	ARD_LOG("enc1103 OK");

	/* TAIL: bytes after the 1103 blob are already CIPHERTEXT — feed
	 * them through the cipher walker to advance the recv counter (the
	 * messages themselves are discarded; reference: decrypt_stream on
	 * the tail, "we only want the side-effect of advancing the recv
	 * counter"). */
	if (pos < init->len)
		ard_feed_cipher_tail(s, init->data + pos, init->len - pos, FALSE);
	g_byte_array_free(init, TRUE);
	return 0;
}

/* ------------------------------------------------------------------ */
/*  Framebuffer blit + cursor                                          */
/* ------------------------------------------------------------------ */

typedef struct {
	guint8 *rgba;
	guint16 w, h;
} ArdCursorImage;

void
ard_blit_rect(ArdSession *s, guint16 x, guint16 y, guint16 w, guint16 h,
		const guint8 *src)
{
	guint8 *dst;
	gsize row_bytes;
	guint16 i;

	if (s == NULL || s->argb == NULL || w == 0 || h == 0)
		return;
	if ((gsize)x >= (gsize)s->server_w || (gsize)y >= (gsize)s->server_h)
		return;
	/* Self-locking: this is the single choke point for pixel writes into
	 * s->argb, so serialize it with on_draw (main thread) and with the
	 * canvas realloc in ard_cb_geometry via the session render lock.
	 * Callers must NOT hold s->buffer_mutex (it is non-recursive). */
	pthread_mutex_lock(&s->buffer_mutex);
	dst = s->argb;
	row_bytes = (gsize)w * 4;
	for (i = 0; i < h; i++) {
		gsize sx = (gsize)(x + i * 0);	/* src row stride = w*4 */
		(void)sx;
		if ((gsize)(y + i) >= (gsize)s->server_h)
			break;
		if ((gsize)x + row_bytes > (gsize)s->server_w * 4)
			break;
		memcpy(dst + ((gsize)(y + i) * s->server_w + x) * 4,
				src + (gsize)i * row_bytes, row_bytes);
	}
	s->dirty = 1;
	pthread_mutex_unlock(&s->buffer_mutex);
}

static void
ard_cursor_image_free(gpointer p)
{
	ArdCursorImage *img = (ArdCursorImage *)p;
	if (img == NULL)
		return;
	g_free(img->rgba);
	g_free(img);
}

static void
ard_cursor_cache_drop_oldest(ArdSession *s)
{
	gpointer key;

	if (s->cursor_order == NULL || s->cursor_order->length == 0)
		return;
	key = s->cursor_order->head->data;
	g_queue_delete_link(s->cursor_order, s->cursor_order->head);
	/* g_hash_table_remove invokes the value destructor (ard_cursor_image_free).
	 * Do NOT free the image here — it would be freed twice. */
	g_hash_table_remove(s->cursor_cache, key);
}

static void
ard_handle_cursor_rect(ArdSession *s, const guint8 *rect_hdr, gsize msg_len,
		gsize *consumed)
{
	guint16 hot_x, hot_y, cw, ch;
	guint32 cache_id, comp_size;
	const guint8 *body;
	gsize body_off;

	if (msg_len < 12)
		return;
	hot_x = rd16(rect_hdr + 0);
	hot_y = rd16(rect_hdr + 2);
	cw = rd16(rect_hdr + 4);
	ch = rd16(rect_hdr + 6);
	body = rect_hdr + 12;
	body_off = 12;
	if (body_off + 8 > msg_len)
		return;
	cache_id = rd32(body);
	comp_size = rd32(body + 4);
	body_off += 8;

	if (comp_size == 0) {
		/* Cache reference: hit → cached image, miss → local default. */
		gpointer key = GUINT_TO_POINTER(cache_id);
		ArdCursorImage *img =
			(ArdCursorImage *)g_hash_table_lookup(s->cursor_cache, key);
		if (img != NULL && s->cb.cursor != NULL)
			s->cb.cursor(s->cb.user_data, cache_id, img->rgba, img->w,
					img->h, hot_x, hot_y);
		else if (s->cb.cursor != NULL)
			s->cb.cursor(s->cb.user_data, cache_id, NULL, 0, 0, hot_x, hot_y);
		*consumed = body_off;
		return;
	}

	if (body_off + comp_size > msg_len)
		return;
	{
		guint8 *decomp = NULL;
		gsize decomp_len = 0;
		gsize need = (gsize)cw * ch * 4 + (gsize)cw * ch;

		{
			gint rc = ard_zlib_inflate(body + body_off, comp_size, need,
					(unsigned char **)&decomp, &decomp_len);
			if (rc != 0 || decomp_len < need) {
				ARD_WARN("cursor: inflate failed (need %zu got %zu "
					"comp=%u cw=%u ch=%u rc=%d)",
					need, decomp_len, comp_size,
					(unsigned)cw, (unsigned)ch, rc);
				g_free(decomp);
				*consumed = body_off + comp_size;
				return;
			}
		}
		/* Combine the inflated BGRA plane + separate 1-B alpha mask into
		 * w*h*4 bytes of wire BGRA order with A = mask. (cairo ARGB32
		 * surfaces store B,G,R,A in memory — byte-identical to the wire
		 * order — so no channel swap; the plugin hands these straight to
		 * cairo_image_surface_for_data.) */
		{
			guint8 *rgba = g_malloc(need);
			gsize i;
			const guint8 *bgra = decomp;
			const guint8 *mask = decomp + (gsize)cw * ch * 4;
			memcpy(rgba, bgra, (gsize)cw * ch * 4);
			for (i = 0; i < (gsize)cw * ch; i++)
				rgba[i * 4 + 3] = mask[i];
			g_free(decomp);
			decomp = rgba;
		}
		if (cache_id == 0) {
			/* Anonymous cursor: apply directly, no caching. */
			if (s->cb.cursor != NULL)
				s->cb.cursor(s->cb.user_data, cache_id, decomp, cw, ch,
						hot_x, hot_y);
			g_free(decomp);
			*consumed = body_off + comp_size;
			return;
		}
		/* Cache it. */
		{
			ArdCursorImage *img;
			gpointer key = GUINT_TO_POINTER(cache_id);
			ArdCursorImage *old =
				(ArdCursorImage *)g_hash_table_lookup(s->cursor_cache, key);
			if (old != NULL) {
				/* g_hash_table_remove invokes the value destructor (frees old).
				 * Do NOT free old here — it would be freed twice. */
				g_hash_table_remove(s->cursor_cache, key);
				g_queue_remove(s->cursor_order, key);
			}
			img = g_new0(ArdCursorImage, 1);
			img->rgba = decomp;
			img->w = cw;
			img->h = ch;
			g_hash_table_insert(s->cursor_cache, key, img);
			g_queue_push_tail(s->cursor_order, key);
			while (s->cursor_order->length > 64)
				ard_cursor_cache_drop_oldest(s);
			if (s->cb.cursor != NULL)
				s->cb.cursor(s->cb.user_data, cache_id, img->rgba, cw, ch,
						hot_x, hot_y);
		}
		*consumed = body_off + comp_size;
	}
}

/* ------------------------------------------------------------------ */
/*  FBU walker                                                         */
/* ------------------------------------------------------------------ */

static void
ard_walk_fbu(ArdSession *s, const guint8 *msg, gsize msg_len)
{
	guint16 n_rects;
	gsize offset;
	gboolean saw_cursor = FALSE;

	if (msg_len < 4)
		return;
	n_rects = rd16(msg + 2);
	offset = 4;

	while (offset + 12 <= msg_len) {
		guint16 rx = rd16(msg + offset);
		guint16 ry = rd16(msg + offset + 2);
		guint16 rw = rd16(msg + offset + 4);
		guint16 rh = rd16(msg + offset + 6);
		gint32 enc = (gint32)rd32(msg + offset + 8);
		gsize p = offset + 12;

		(void)rx;
		(void)ry;

		if (enc == ARD_ENC_CURSOR) {
			gsize consumed = 0;
			ard_handle_cursor_rect(s, msg + offset, msg_len, &consumed);
			if (consumed == 0)
				return;	/* cursor rect incomplete — drop rest */
			offset += consumed;
			saw_cursor = TRUE;
			continue;
		}

		if (enc == 1010 || enc == 1011 || enc == 1107 || enc == 1109 ||
				enc == 1110 || enc == 0x3f2 || enc == 0x3f3 || enc == 0x3ea ||
				enc == 0x453 || enc == 0x455 || enc == 0x456) {
			guint16 sz;
			if (p + 2 > msg_len)
				return;
			sz = rd16(msg + p);
			offset = p + 2 + sz;
			continue;
		}

		if (enc == ARD_ENC_DISPLAY_LAYOUT) {
			/* u16 prefix_len + prefix_len B of layout payload
			 * : ver u16, then scaled_w/h and
			 * backing_w/h u16s at +4..+10 relative to the payload start;
			 * the rest is opaque trailing fields (56 B display entries on
			 * multi-monitor hosts — v1 uses the combined canvas only).
			 * Geometry is readable when prefix_len >= 10. */
			guint16 prefix_len;
			gboolean geom_changed = FALSE;
			if (p + 2 > msg_len)
				return;
			prefix_len = rd16(msg + p);
			if (p + 2 + (gsize)prefix_len > msg_len)
				return;
			if (prefix_len >= 10) {
				guint16 sw = rd16(msg + p + 4);
				guint16 sh = rd16(msg + p + 6);
				guint16 bw = rd16(msg + p + 8);
				guint16 bh = rd16(msg + p + 10);
				/* Backing (pixel) dims drive the canvas; trust them only
				 * when both are present — never substitute the scaled
				 * (logical) size. */
				if (bw != 0 && bh != 0) {
					if (bw != s->server_w || bh != s->server_h) {
						ARD_LOG("AppleDisplayLayout: scaled=%ux%u "
								"backing=%ux%u (canvas %ux%u → %ux%u)",
								sw, sh, bw, bh,
								s->server_w, s->server_h, bw, bh);
						/* Canvas swap must be serialized with on_draw:
						 * the callback destroys + recreates s->surface /
						 * s->argb (cairo is not thread-safe). */
						pthread_mutex_lock(&s->buffer_mutex);
						s->server_w = bw;
						s->server_h = bh;
						if (s->cb.geometry != NULL)
							s->cb.geometry(s->cb.user_data, bw, bh);
						pthread_mutex_unlock(&s->buffer_mutex);
						geom_changed = TRUE;
					}
				}
			}
			offset = p + 2 + prefix_len;
			/* ALWAYS re-arm the cursor (enc 1104) sender with a single
			 * non-incremental FBU request (no 0x09), even without a
			 * geometry change — done on EVERY 0x451 so cursor SELECTs
			 * keep flowing across a login/lock switch. */
			{
				guint8 req[10];
				ard_build_fbu_request(req, 0, 0, 0, 0xFFFF, 0xFFFF);
				if (s->cipher_active && s->have_cipher)
					ard_record_send(s->sock, &s->cipher, req, 10);
				else
					ard_send_all(s->sock, req, 10);
			}
			if (geom_changed) {
				/* Canvas rescale: the server stops encoding after a geometry
				 * change and will not resume without a fresh media-stream
				 * configuration.  Re-offer the 0x1c (same SRTP keys) so the
				 * encoder restarts at the new canvas — skipping this leaves
				 * the video dead/frozen (reference: _schedule_post_layout_arm,
				 * "MUST run for AVC too").  The full-FBU re-arm above already
				 * went out, so only the 0x1c is needed here. */
				ard_media_reoffer(s);
			}
			/* Layout transitions re-request key frames on the HP video
			 * stream (reference: FIR after 0x451). The media TX tick
			 * clears the flag and sends the compound FIR to all tiles. */
			s->pending_layout_fir = TRUE;
			continue;
		}

		if (enc == ARD_ENC_REKEY) {
			if (p + 36 > msg_len)
				return;
			ard_stream_cipher_rekey(&s->cipher, msg + p);
			offset = p + 36;
			continue;
		}

		if (enc == ARD_ENC_RAW) {
			gsize need = (gsize)rw * rh * 4;
			if (p + need > msg_len)
				return;
			ard_blit_rect(s, rx, ry, rw, rh, msg + p);
			offset = p + need;
			continue;
		}

		if (enc == ARD_ENC_ZLIB) {
			/* zlib rect payload = u32be
			 * compressed_len followed by the compressed bytes; inflate to
			 * rw*rh*4 BGRA. (NOT a u16 — that was the 2x2 inflate failure.) */
			guint32 sz;
			if (p + 4 > msg_len)
				return;
			sz = rd32(msg + p);
			if (p + 4 + (gsize)sz > msg_len)
				return;
			{
				guint8 *decomp = NULL;
				gsize decomp_len = 0;
				gsize need = (gsize)rw * rh * 4;
				if (ard_zlib_inflate(msg + p + 4, sz, need,
						(unsigned char **)&decomp, &decomp_len) != 0
						|| decomp_len < need) {
					ARD_WARN("FBU: zlib rect %ux%u inflate failed "
							"(sz=%u need=%zu)", rw, rh, sz, need);
					g_free(decomp);
					return;
				}
				ard_blit_rect(s, rx, ry, rw, rh, decomp);
				g_free(decomp);
			}
			offset = p + 4 + (gsize)sz;
			continue;
		}

		/* Unknown encoding: abort the walk (safety signal). */
		ARD_LOG("FBU: unknown encoding %d — aborting walk", enc);
		return;
	}

	if (saw_cursor) {
		/* After a cursor-containing FBU: one 1x1 incremental request. */
		guint8 req[10];
		ard_build_fbu_request(req, 1, 0, 0, 1, 1);
		if (s->cipher_active && s->have_cipher)
			ard_record_send(s->sock, &s->cipher, req, 10);
		else
			ard_send_all(s->sock, req, 10);
	}
}

/* ------------------------------------------------------------------ */
/*  Dispatch                                                           */
/* ------------------------------------------------------------------ */

static void
ard_handle_clipboard(ArdSession *s, const guint8 *msg, gsize msg_len)
{
	gsize full_len = 0;
	guint8 *full;

	if (msg[0] != 0x1f)
		return;
	full = ard_clip_reassembler_feed(&s->clip, msg, msg_len, &full_len);
	if (full == NULL)
		return;
	{
		gchar *text = ard_clipboard_text_from_0x1f(full, full_len);
		g_free(full);
		if (text == NULL)
			return;
		/* Loopback guard: ignore echoes of our own sends. */
		if (s->last_local_text != NULL &&
				g_strcmp0(text, s->last_local_text) == 0) {
			g_free(text);
			return;
		}
		if (s->last_local_text != NULL) {
			g_free(s->last_local_text);
			s->last_local_text = NULL;
		}
		if (s->cb.clipboard_text != NULL)
			s->cb.clipboard_text(s->cb.user_data, text);
		g_free(text);
	}
}

/* Steady-state S2C dispatcher. Exposed to ard_media.c: the media
 * answer read replays leftover messages (FBU/0x14/0x1f) through the
 * regular path instead of dropping them. */
void
ard_dispatch_message(ArdSession *s, const guint8 *msg, gsize len)
{
	if (msg == NULL || len == 0)
		return;
	switch (msg[0]) {
	case 0x14:	/* UserSessionChanged / heartbeat */
		if (len >= 8) {
			guint16 cmd = rd16(msg + 6);
			switch (cmd) {
			case 2:
				ard_send_clipboard_fetch(s);
				break;
			case 12:
				break;	/* heartbeat — nothing to do */
			case 11:
				ARD_LOG("user session changed");
				break;
			default: {
				/* Dump the payload — cmd 4/5 meanings are undocumented;
				 * we need the exact bytes to identify the state push. */
				gchar hex[64] = { 0 };
				gsize hi = 0, hx;
				for (hx = 0; hx < len && hx < 16; hx++)
					hi += g_snprintf(hex + hi, sizeof(hex) - hi,
						"%02x ", msg[hx]);
				ARD_LOG("0x14 cmd %u (noted) payload=%s", cmd, hex);
				break;
			}
			}
		}
		break;
	case 0x1f:	/* clipboard send */
		ard_handle_clipboard(s, msg, len);
		break;
	case 0x00:	/* framebuffer update */
		if (len >= 4)
			ard_walk_fbu(s, msg, len);
		break;
	default:
		ARD_LOG("dispatch: unhandled 0x%02x (%zu bytes)", msg[0], len);
		break;
	}
}

/* ------------------------------------------------------------------ */
/*  Input                                                              */
/* ------------------------------------------------------------------ */

void
ard_send_pointer(ArdSession *s, guint8 buttons, guint16 x, guint16 y)
{
	if (s->cipher_active && s->have_cipher) {
		/* msg 0x10: 18 B = 0x10 0x00 + AES-128-ECB(cbc_key) of 16 B,
		 * THEN wrapped in the record layer (CBC + counter-SHA1 MAC).
		 * The reference (InputController._send) routes EVERY control
		 * message — pointer included — through cipher.encrypt_and_send.
		 * Sending these 18 B raw (ard_send_all) interleaves an unframed
		 * record into the Mac's record-layer stream and desynchronises
		 * its parser, so the following msg 0x04 key events get dropped:
		 * the "moving the mouse spoils keyboard input" bug. */
		unsigned char pt[16];
		unsigned char ct[16];
		guint8 wire[18];
		memset(pt, 0, 16);
		pt[10] = 0xff;	/* sentinel — daemon drops the event without it */
		pt[11] = buttons & 0xFF;
		wr16(pt + 12, x);
		wr16(pt + 14, y);
		ard_aes128_ecb(s->cipher.cbc_key, pt, ct, 1);
		wire[0] = 0x10;
		wire[1] = 0x00;
		memcpy(wire + 2, ct, 16);
		ard_record_send(s->sock, &s->cipher, wire, 18);
	}
	else {
		/* plaintext msg 0x05 (pre-enc1103 window) */
		guint8 wire[6];
		wire[0] = 0x05;
		wire[1] = buttons & 0xFF;
		wr16(wire + 2, x);
		wr16(wire + 4, y);
		ard_send_all(s->sock, wire, 6);
	}
}

static void
ard_send_key(ArdSession *s, guint8 down, guint32 keysym)
{
	/* msg 0x04: >BBxxI = 04 down 00 00 keysym(4B). wire[2..3] are
	 * padding and MUST be zero (reference build_key_event); uninit
	 * stack garbage there made the Mac drop most key events. */
	guint8 wire[8] = { 0 };
	wire[0] = 0x04;
	wire[1] = down;
	wr32(wire + 4, keysym);
	if (s->cipher_active && s->have_cipher)
		ard_record_send(s->sock, &s->cipher, wire, 8);
	else
		ard_send_all(s->sock, wire, 8);
}

static void
ard_send_clipboard_local(ArdSession *s, const gchar *text)
{
	guint8 *out = NULL;
	gsize out_len = 0;
	if (!ard_build_clipboard_send(&out, &out_len, text))
		return;
	if (s->cipher_active && s->have_cipher)
		ard_record_send(s->sock, &s->cipher, out, out_len);
	else
		ard_send_all(s->sock, out, out_len);
	g_free(out);
	if (s->last_local_text != NULL)
		g_free(s->last_local_text);
	s->last_local_text = g_strdup(text);
}

static void
ard_handle_input_event(ArdSession *s, ArdEvent ev)
{
	switch (ev.type) {
	case ARD_EV_KEY:
		ARD_LOG("input: KEY down=%u keysym=0x%08x (cipher_active=%d have_cipher=%d)",
			ev.u.key.down, ev.u.key.keysym, s->cipher_active, s->have_cipher);
		ard_send_key(s, ev.u.key.down, ev.u.key.keysym);
		break;
	case ARD_EV_POINTER:
		ARD_LOG("input: POINTER buttons=0x%02x (%d,%d) (cipher_active=%d have_cipher=%d)",
			ev.u.pointer.buttons, ev.u.pointer.x, ev.u.pointer.y,
			s->cipher_active, s->have_cipher);
		ard_send_pointer(s, ev.u.pointer.buttons, ev.u.pointer.x,
				ev.u.pointer.y);
		break;
	case ARD_EV_SCROLL:
		{
			gint dy = ev.u.scroll.dy;
			gint i;
			if (dy == 0)
				break;
			{
				guint8 bit = dy > 0 ? ARD_BTN_SCROLL_UP : ARD_BTN_SCROLL_DOWN;
				for (i = 0; i < (dy > 0 ? dy : -dy); i++) {
					ard_send_pointer(s, bit, ev.u.scroll.x, ev.u.scroll.y);
					ard_send_pointer(s, 0, ev.u.scroll.x, ev.u.scroll.y);
				}
			}
		}
		break;
	case ARD_EV_CLIPBOARD:
		/* Ownership: the producer transfers u.clipboard into the queue
		 * via ard_queue_event(); we consume it and free it here. */
		if (ev.u.clipboard != NULL) {
			ard_send_clipboard_local(s, ev.u.clipboard);
			g_free(ev.u.clipboard);
		}
		break;
	case ARD_EV_QUIT:
		/* Main thread asked to stop: flag the session and wake any
		 * blocked recv; the worker loop breaks on ARD_ERR_CANCELLED. */
		s->quit = 1;
		shutdown(s->sock, SHUT_RDWR);
		close(s->sock);
		s->sock = -1;
		break;
	}
}

void
ard_queue_event(ArdSession *s, ArdEvent ev)
{
	if (s == NULL)
		return;
	pthread_mutex_lock(&s->ev_mutex);
	g_queue_push_tail(s->ev_queue, g_slice_dup(ArdEvent, &ev));
	pthread_mutex_unlock(&s->ev_mutex);
	{
		ssize_t r = write(s->ev_pipe[1], "e", 1);
		(void)r;
	}
}

void
ard_session_process_input(ArdSession *s)
{
	GArray *evs;
	guint i;

	/* Drain the wake pipe FIRST (best effort). A main-thread event queued
	 * DURING the dispatch below writes its wake byte after this drain, so it
	 * stays in the pipe and the worker's g_poll (rx_step) sees it — re-running
	 * this function immediately. Draining AFTER the dequeue (the old order)
	 * read that new byte away, so the event sat for the full 20 ms recv
	 * timeout. */
	if (s->ev_pipe[0] >= 0) {
		char tmp[256];
		ssize_t r;
		while ((r = read(s->ev_pipe[0], tmp, sizeof(tmp))) > 0)
			;
	}

	/* Copy the queue out under ev_mutex, RELEASE it, THEN dispatch.
	 * Dispatching (ard_handle_input_event → ard_send_* → network / GTK)
	 * must NOT run while ev_mutex is held: the main-thread input path takes
	 * the same mutex in ard_queue_event(), so holding it across a slow send
	 * froze the UI (the input-event freeze chain). Copying values out keeps
	 * the queue lock held only for the dequeue, and the clipboard
	 * value-pointer ownership still transfers here exactly once (freed by
	 * the dispatcher on ARD_EV_CLIPBOARD). */
	evs = g_array_new(FALSE, FALSE, sizeof(ArdEvent));
	pthread_mutex_lock(&s->ev_mutex);
	while (s->ev_queue->length > 0) {
		ArdEvent *e = (ArdEvent *)s->ev_queue->head->data;
		g_queue_delete_link(s->ev_queue, s->ev_queue->head);
		g_array_append_val(evs, *e);
		g_slice_free(ArdEvent, e);
	}
	pthread_mutex_unlock(&s->ev_mutex);

	for (i = 0; i < evs->len; i++)
		ard_handle_input_event(s, g_array_index(evs, ArdEvent, i));
	g_array_free(evs, TRUE);
}

/* ------------------------------------------------------------------ */
/*  Steady-state RX step                                               */
/* ------------------------------------------------------------------ */

ArdError
ard_session_rx_step(ArdSession *s)
{
	unsigned char *msg = NULL;
	gsize len = 0;
	int rc;

	if (s->quit)
		return ARD_ERR_CANCELLED;

	/* Steady-state keepalive (reference _maybe_poll_cursor): a 1x1
	 * incremental FBU request at ~2/s. This worker is the SOLE sender —
	 * the RTCP thread used to add a second one (4/s total, double the
	 * reference). The daemon re-arms its sender per rect it answers and
	 * goes quiet without ongoing requests, so a 1x1 region re-arms the
	 * pipeline without pulling full-screen video over TCP. */
	if (s->cipher_active) {
		gint64 now = g_get_monotonic_time() / 1000;
		if (now - s->last_keepalive_ms > 500) {
			guint8 req[10];
			ard_build_fbu_request(req, 1, 0, 0, 1, 1);
			/* A failed send leaves the cipher's encrypt counter advanced
			 * (ard_record_send bumps it before the write) while the bytes
			 * never reached the peer: the next record then fails its MAC
			 * check and the host drops us. SO_SNDTIMEO (5 s) is what makes
			 * a wedged peer fail fast instead of blocking forever. Treat a
			 * short send as a transport error and let the worker close. */
			if (ard_record_send(s->sock, &s->cipher, req, 10) != 1) {
				ARD_WARN("keepalive send failed — transport error, closing");
				return ARD_ERR_TRANSPORT;
			}
			s->last_keepalive_ms = now;
		}
	}

	/* Wait on BOTH the socket and the input event pipe. A main-thread
	 * keypress / pointer / scroll is queued via ard_queue_event → ev_pipe,
	 * and previously had to wait out the 20 ms recv timeout before the
	 * worker drained it — part of the key/pointer lag vs RDP. ev_pipe
	 * readable → return now so the worker drains it this tick; socket
	 * readable → recv below (data is present, so the read is fast); a pure
	 * 20 ms timeout → return and the loop re-checks. (20 ms keeps the
	 * previous cadence: smooth video while leaving the 500 ms keepalive
	 * room to fire.) */
	if (s->sock >= 0 && s->ev_pipe[0] >= 0) {
		GPollFD fds[2] = {
			{ s->sock, G_IO_IN, 0 },
			{ s->ev_pipe[0], G_IO_IN, 0 },
		};
		int pr = g_poll(fds, 2, 20);
		if (pr > 0 && (fds[1].revents & (G_IO_IN | G_IO_ERR | G_IO_HUP)))
			return ARD_OK;
		if (pr <= 0)
			return ARD_OK;
	}
	rc = ard_record_recv(s->sock, &s->cipher, s->rxbuf, &msg, &len, 20);
	if (rc < 0) {
		ARD_WARN("rx: transport error — closing");
		return ARD_ERR_TRANSPORT;
	}
	if (rc == 0)
		return ARD_OK;
	ard_dispatch_message(s, msg, len);
	g_free(msg);
	return ARD_OK;
}

/* ------------------------------------------------------------------ */
/*  Session connect (the whole handshake)                              */
/* ------------------------------------------------------------------ */

static void
ard_session_free_state(ArdSession *s)
{
	/* Surfaces FIRST, under the render lock: s->surface / s->surface_stage
	 * are cairo_image_surface_create_for_data() views OVER s->argb /
	 * s->argb_stage (created in ard_cb_geometry).  Freeing the pixel
	 * buffers while the main thread's on_draw can still pick up the
	 * surface dereferences freed memory — the SIGSEGV in XPutImage
	 * observed on the re-handshake path (2026-12-05: media starved →
	 * ard_session_reset_handshake → free_state freed argb, the surface
	 * survived → on_draw painted the dangling view → crash).  on_draw
	 * holds buffer_mutex for its whole draw, so locking here serializes
	 * against it; NULL-ing the surfaces also sends on_draw down its
	 * "surface is NULL" path until the next geometry callback recreates
	 * them.  (The destroy block in ard_session_free below stays as a
	 * NULL-safe no-op on this path.) */
	pthread_mutex_lock(&s->buffer_mutex);
	if (s->surface != NULL) {
		cairo_surface_destroy(s->surface);
		s->surface = NULL;
	}
	if (s->surface_stage != NULL) {
		cairo_surface_destroy(s->surface_stage);
		s->surface_stage = NULL;
	}
	pthread_mutex_unlock(&s->buffer_mutex);
	if (s->argb != NULL) {
		g_free(s->argb);
		s->argb = NULL;
	}
	if (s->argb_stage != NULL) {
		g_free(s->argb_stage);
		s->argb_stage = NULL;
	}
	if (s->rxbuf != NULL) {
		g_byte_array_free(s->rxbuf, TRUE);
		s->rxbuf = NULL;
	}
	if (s->cursor_cache != NULL) {
		g_hash_table_destroy(s->cursor_cache);
		s->cursor_cache = NULL;
	}
	if (s->cursor_order != NULL) {
		g_queue_free(s->cursor_order);
		s->cursor_order = NULL;
	}
	if (s->screen_name != NULL) {
		g_free(s->screen_name);
		s->screen_name = NULL;
	}
	if (s->last_local_text != NULL) {
		g_free(s->last_local_text);
		s->last_local_text = NULL;
	}
	ard_clip_reassembler_free(&s->clip);
	if (s->sock >= 0) {
		shutdown(s->sock, SHUT_RDWR);
		close(s->sock);
		s->sock = -1;
	}
}

ArdSession *
ard_session_new(void)
{
	ArdSession *s = g_new0(ArdSession, 1);

	/* Defaults:
	 * curtain ON — send the 0x1d VirtualDisplay in the prelude to blank
	 * the console; clipboard enabled. Set s->curtain = FALSE before
	 * ard_session_connect() to keep the console visible. */
	s->curtain = TRUE;
	s->enable_clipboard = TRUE;
	s->sock = -1;
	s->ev_pipe[0] = -1;	/* "no pipe" sentinel; ard.c creates one */
	s->ev_pipe[1] = -1;
	s->ev_queue = g_queue_new();
	/* Persistent record-receive accumulator, shared by the media-offer
	 * answer read (ard_media_offer) and the steady rx loop
	 * (ard_session_rx_step). Must exist before the first ard_record_recv
	 * — a NULL here made the first rx step return -1 ("transport error")
	 * before any byte was even read. */
	s->rxbuf = g_byte_array_new();
	/* Cursor cache (cache_id → ArdCursorImage) + FIFO order, capped at 64.
	 * Must exist before ard_handle_cursor_rect: a NULL here made the
	 * cache-ref / cache-insert paths do g_hash_table_lookup(NULL, …) and
	 * deref s->cursor_order->length (CRITICAL assertion + SIGSEGV risk). */
	/* Key = GUINT_TO_POINTER(cache_id) (not owned → key_destroy NULL);
	 * value = ArdCursorImage (owned → freed by ard_cursor_image_free). */
	s->cursor_cache = g_hash_table_new_full(g_direct_hash, g_direct_equal,
		NULL, ard_cursor_image_free);
	s->cursor_order = g_queue_new();
	pthread_mutex_init(&s->ev_mutex, NULL);
	pthread_mutex_init(&s->buffer_mutex, NULL);
	return s;
}

/* Free everything, including the session struct. Call AFTER the worker
 * thread has been joined (it owns the queue/cipher); ard.c drives the
 * shutdown order. */
void
ard_session_free(ArdSession *s)
{
	if (s == NULL)
		return;
	/* First: stop the media (join punch/RX/RTCP, close the UDP sockets,
	 * free SRTP/decoder). Idempotent — safe whether prepare, negotiate,
	 * or neither ran. Must precede the free_state below so the UDP close
	 * and thread joins happen before we drop the rest of the session. */
	ard_media_stop(s);
	ard_session_free_state(s);
	if (s->surface != NULL) {
		cairo_surface_destroy(s->surface);
		s->surface = NULL;
	}
	if (s->surface_stage != NULL) {
		cairo_surface_destroy(s->surface_stage);
		s->surface_stage = NULL;
	}
	if (s->ev_queue != NULL) {
		/* Drop any events the worker never consumed, freeing any
		 * clipboard strings whose ownership we took on queueing. */
		while (s->ev_queue->length > 0) {
			ArdEvent *e = (ArdEvent *)s->ev_queue->head->data;
			if (e->type == ARD_EV_CLIPBOARD)
				g_free(e->u.clipboard);
			g_queue_delete_link(s->ev_queue, s->ev_queue->head);
			g_slice_free(ArdEvent, e);
		}
		g_queue_free(s->ev_queue);
		s->ev_queue = NULL;
	}
	if (s->ev_pipe[0] >= 0)
		close(s->ev_pipe[0]);
	if (s->ev_pipe[1] >= 0)
		close(s->ev_pipe[1]);
	ard_stream_cipher_free(&s->cipher);
	g_free(s->host);
	g_free(s->username);
	g_free(s->password);
	g_free(s->keymap);
	pthread_mutex_destroy(&s->ev_mutex);
	pthread_mutex_destroy(&s->buffer_mutex);
	g_free(s);
}

/* One full handshake attempt: warmup → auth → ClientInit → SessionSelect →
 * plaintext prelude → enc1103 (record layer) → steady state → media offer
 * (0x1c + initial burst + decoder start). Returns ARD_OK on success or an
 * ArdError. ARD_ERR_MEDIA_STARVED is retryable — the public
 * ard_session_connect() wrapper RSTs the TCP and re-runs this up to 3×. */
static ArdError
ard_session_connect_once(ArdSession *s, gchar **errmsg)
{
	gchar err[256];
	int fd;
	guint8 banner[12];
	guint8 *types = NULL;
	guint8 *der = NULL;
	gsize der_len = 0;
	guint8 nt;
	gssize got;
	int rc;
	guint8 prelude[78];
	guint8 enc[4 + 4 * (size_t)HP_ENC_COUNT];
	guint8 vb[8];
	gboolean ss_handled = FALSE;
	gboolean ss_prompt_seen = FALSE;

	*errmsg = NULL;

	/* Defensive: both auth paths strlen() the credentials (SRP →
	 * PBKDF2; non-SRP → credential slots). The plugin prompts when the
	 * profile has no password; this normalizes a NULL that still got
	 * through, so the failure is "auth failed", not a core dump. */
	if (s->password == NULL)
		s->password = g_strdup("");
	if (s->username == NULL)
		s->username = g_strdup("");

	/* (0) Media prepare: bind the UDP control (port) + video (port+1)
	 * sockets and start the NAT-punch thread BEFORE the TCP handshake, so
	 * the punch is already in flight when the 0x1c offer (sent below,
	 * after enc1103) carries the SRTP keys. Idempotent — a retry re-runs
	 * this after ard_session_reset_handshake() re-arms the sockets. */
	ARD_LOG("connect: (0) starting media prepare (host=%s port=%d)",
		s->host, (int)s->port);
	ard_media_prepare(s);

	/* (1) Warmup TCP: register the session with screensharingd. */
	{
		int wf;

		wf = ard_socket_connect_timeout(s->host, s->port, 10, err, sizeof(err));
		if (wf >= 0) {
			guint8 wb[12];
			if (ard_recv_exact(wf, wb, 12, 10000) == 12 &&
					ard_send_all(wf, "RFB 003.889\n", 12) == 1) {
				guint8 wnt;
				if (ard_recv_exact(wf, &wnt, 1, 10000) == 1 && wnt > 0) {
					guint8 *wt = g_malloc(wnt);
					ard_recv_exact(wf, wt, wnt, 10000);
					g_free(wt);
				}
			}
			shutdown(wf, SHUT_RDWR);
			close(wf);
		}
		else {
			ARD_WARN("warmup: %s", err);
		}
		g_usleep(500 * 1000);	/* 0.5 s dwell (was 1.4 s; punch already in flight) */
	}

	/* (2) Real TCP. */

	fd = ard_socket_connect_timeout(s->host, s->port, 15, err, sizeof(err));
	if (fd < 0) {
		*errmsg = g_strdup(err);
		return ARD_ERR_TRANSPORT;
	}
	s->sock = fd;

	got = ard_recv_exact(fd, banner, 12, 15000);
	if (got < 12) {
		ard_session_free_state(s);
		*errmsg = g_strdup("banner read failed");
		return ARD_ERR_TRANSPORT;
	}
	if (ard_send_all(fd, "RFB 003.889\n", 12) != 1) {
		ard_session_free_state(s);
		*errmsg = g_strdup("version send failed");
		return ARD_ERR_TRANSPORT;
	}
	got = ard_recv_exact(fd, &nt, 1, 15000);
	if (got < 1 || nt == 0) {
		ard_session_free_state(s);
		*errmsg = g_strdup("no auth types offered");
		return ARD_ERR_PROTO;
	}
	if (nt > 0) {
		types = g_malloc((gsize)nt);
		if (ard_recv_exact(fd, types, (gsize)nt, 15000) < (gsize)nt) {
			g_free(types);
			ard_session_free_state(s);
			*errmsg = g_strdup("auth types read failed");
			return ARD_ERR_TRANSPORT;
		}
	}
	g_free(types);

	/* (3) Auth: SRP (primary) — Apple's SRP-RFC5054-4096-SHA512-PBKDF2 is
	 * the preferred method; the RSA1-cred non-SRP path is the fallback on a
	 * fresh socket (the daemon may still reject SRP, in which case we retry
	 * the credential path). */
	rc = -1;
	if (ard_rsa1_init2(fd, &der, &der_len) == 0 && der != NULL) {
		rc = ard_auth_srp(s, fd, der, der_len);
		if (rc != 0)
			ARD_LOG("auth: SRP path failed — falling back to non-SRP");
	}
	else {
		ARD_WARN("auth: RSA1 init failed — trying non-SRP directly");
	}
	g_free(der);
	der = NULL;

	if (rc != 0) {
		/* Fresh TCP for the fallback. */
		shutdown(fd, SHUT_RDWR);
		close(fd);
		s->sock = -1;
		fd = ard_socket_connect_timeout(s->host, s->port, 15, err, sizeof(err));
		if (fd < 0) {
			ARD_WARN("auth: fallback TCP connect failed: %s", err);
			ard_session_free_state(s);
			*errmsg = g_strdup(err);
			return ARD_ERR_TRANSPORT;
		}
		s->sock = fd;
		if (ard_recv_exact(fd, banner, 12, 15000) < 12 ||
				ard_send_all(fd, "RFB 003.889\n", 12) != 1) {
			ard_session_free_state(s);
			*errmsg = g_strdup("fallback handshake failed");
			return ARD_ERR_TRANSPORT;
		}
		if (ard_recv_exact(fd, &nt, 1, 15000) < 1 || nt == 0) {
			ard_session_free_state(s);
			*errmsg = g_strdup("fallback: no auth types");
			return ARD_ERR_PROTO;
		}
		types = g_malloc(nt);
		if (ard_recv_exact(fd, types, nt, 15000) < (gsize)nt) {
			g_free(types);
			ard_session_free_state(s);
			*errmsg = g_strdup("fallback: auth types read failed");
			return ARD_ERR_TRANSPORT;
		}
		g_free(types);
		if (ard_rsa1_init2(fd, &der, &der_len) != 0 || der == NULL) {
			g_free(der);
			ard_session_free_state(s);
			*errmsg = g_strdup("fallback: RSA1 init failed");
			return ARD_ERR_PROTO;
		}
		if (ard_auth_nonsrp(s, fd, der, der_len) != 0) {
			g_free(der);
			ard_session_free_state(s);
			*errmsg = g_strdup("authentication failed (both paths)");
			return ARD_ERR_AUTH;
		}
		g_free(der);
		der = NULL;
	}
	ARD_LOG("auth OK");

	/* (4) ClientInit / ServerInit. */
	if (ard_phase_client_init(s, fd) != 0) {
		ard_session_free_state(s);
		*errmsg = g_strdup("ServerInit failed");
		return ARD_ERR_PROTO;
	}

	/* (5) SessionSelect prompt (peek, 0.3 s — was 2 s; the prompt, if
	 * sent at all, arrives immediately after ServerInit). */
	{
		guint8 magic[4];
		gssize mg = ard_recv_noread(fd, magic, 4, 300);
		if (mg == 4 && memcmp(magic, ARD_SS_MAGIC, 4) == 0) {
			ss_prompt_seen = TRUE;
			if (s->alt_session) {
				/* conn2: fresh auth + ClientInit on a new socket, then
				 * the SS cmd=2 body on that socket. */
				ARD_LOG("SS: alt-session — opening conn2");
				/* close conn1 */
				shutdown(fd, SHUT_RDWR);
				close(fd);
				s->sock = -1;
				fd = ard_socket_connect_timeout(s->host, s->port, 15,
						err, sizeof(err));
				if (fd < 0) {
					ard_session_free_state(s);
					*errmsg = g_strdup(err);
					return ARD_ERR_TRANSPORT;
				}
				s->sock = fd;
				if (ard_recv_exact(fd, banner, 12, 15000) < 12 ||
						ard_send_all(fd, "RFB 003.889\n", 12) != 1 ||
						ard_recv_exact(fd, &nt, 1, 15000) < 1) {
					ard_session_free_state(s);
					*errmsg = g_strdup("conn2 handshake failed");
					return ARD_ERR_TRANSPORT;
				}
				if (nt > 0) {
					types = g_malloc(nt);
					ard_recv_exact(fd, types, nt, 15000);
					g_free(types);
				}
				/* conn2 auth: reuse _phase_auth verbatim — SRP primary,
				 * non-SRP fallback on a FRESH TCP (the daemon wants a
				 * clean K-derived cryptor per socket). conn2 derives its
				 * OWN fresh wrap key; the SS cmd=2 creds below are
				 * ECB-encrypted under that fresh key, not conn1's. */
				{
					int rc2 = -1;
					if (ard_rsa1_init2(fd, &der, &der_len) == 0 && der != NULL) {
						rc2 = ard_auth_srp(s, fd, der, der_len);
						if (rc2 != 0)
							ARD_LOG("conn2: SRP failed — falling back");
					}
					else {
						ARD_WARN("conn2: RSA1 init failed — non-SRP directly");
					}
					g_free(der);
					der = NULL;
					if (rc2 != 0) {
						shutdown(fd, SHUT_RDWR);
						close(fd);
						s->sock = -1;
						fd = ard_socket_connect_timeout(s->host, s->port, 15,
								err, sizeof(err));
						if (fd < 0) {
							ard_session_free_state(s);
							*errmsg = g_strdup(err);
							return ARD_ERR_TRANSPORT;
						}
						s->sock = fd;
						if (ard_recv_exact(fd, banner, 12, 15000) < 12 ||
								ard_send_all(fd, "RFB 003.889\n", 12) != 1) {
							ard_session_free_state(s);
							*errmsg = g_strdup("conn2 fallback handshake failed");
							return ARD_ERR_TRANSPORT;
						}
						if (ard_recv_exact(fd, &nt, 1, 15000) < 1 || nt == 0) {
							ard_session_free_state(s);
							*errmsg = g_strdup("conn2 fallback: no auth types");
							return ARD_ERR_PROTO;
						}
						types = g_malloc(nt);
						if (ard_recv_exact(fd, types, nt, 15000) < (gsize)nt) {
							g_free(types);
							ard_session_free_state(s);
							*errmsg = g_strdup("conn2 fallback: auth types read failed");
							return ARD_ERR_TRANSPORT;
						}
						g_free(types);
						if (ard_rsa1_init2(fd, &der, &der_len) != 0 || der == NULL) {
							g_free(der);
							ard_session_free_state(s);
							*errmsg = g_strdup("conn2 fallback: RSA1 init failed");
							return ARD_ERR_PROTO;
						}
						if (ard_auth_nonsrp(s, fd, der, der_len) != 0) {
							g_free(der);
							ard_session_free_state(s);
							*errmsg = g_strdup("conn2: auth failed (both paths)");
							return ARD_ERR_AUTH;
						}
						g_free(der);
						der = NULL;
					}
				}
				if (ard_phase_client_init(s, fd) != 0) {
					ard_session_free_state(s);
					*errmsg = g_strdup("conn2: ServerInit failed");
					return ARD_ERR_PROTO;
				}
			}
			{
				gint ss = ard_phase_session_select(s, fd);
				if (ss < 0) {
					ard_session_free_state(s);
					*errmsg = g_strdup("SessionSelect failed");
					return ARD_ERR_PROTO;
				}
				ss_handled = TRUE;
			}
		}
	}
	(void)ss_handled;
	(void)ss_prompt_seen;

	/* (6) Plaintext prelude. */
	ard_build_plaintext_prelude(prelude);
	if (ard_send_all(fd, prelude, sizeof(prelude)) != 1) {
		ard_session_free_state(s);
		*errmsg = g_strdup("prelude send failed");
		return ARD_ERR_TRANSPORT;
	}
	g_usleep(50 * 1000);	/* 0.05 s settle (was 0.1 s) */

	/* Reference: the alt (cmd=2) path ALWAYS sends SetDisplayConfiguration
	 * ; the console path sends it only when
	 * curtain=True (L524). Both use the fixed 1920×1080 @2x advertise
	 * default (AdvertiseDims) — NOT the ServerInit
	 * dims. */
	if (s->alt_session || s->curtain) {
		guint8 vdb[512];
		ard_build_virtual_display(vdb, 1920, 1080,
				s->screen_name ? s->screen_name : "ARD");
		{
			/* Full wire message = 12 B (0x1d header) + displayInfo. The
			 * displayInfo size is the u16 at vdb+12 (di+0), NOT the msg_size
			 * field at vdb+2 (= 8 + di_size = 304). Reference
			 * build_virtual_display() = 308 B total (4 + msg_size, msg_size =
			 * 8 + di_size). 12 + 296 = 308. */
			guint16 di_size = rd16(vdb + 12);
			gint send_len = 12 + di_size;
			if (getenv("ARD_DEBUG_VDB")) {
				gint k;
				for (k = 0; k < send_len; k += 16) {
					gint j;
					gchar line[128];
					gint o = 0;
					g_snprintf(line + o, sizeof(line) - o, "%04x ", k);
					o += 5;
					for (j = 0; j < 16 && k + j < send_len; j++) {
						g_snprintf(line + o, sizeof(line) - o,
								"%02x ", vdb[k + j]);
						o += 3;
					}
					ARD_LOG("0x1d vdb: %s", line);
				}
			}
			ard_send_all(fd, vdb, send_len);
		}
	}
	else {
		ARD_LOG("curtain=off — skipping SetDisplayConfiguration; "
				"host's physical screen will mirror the stream");
	}

	ard_build_set_encodings(enc, HP_ENCODINGS_FULL, HP_ENC_COUNT);
	ard_send_all(fd, enc, 4 + HP_ENC_COUNT * 4);

	/* (7) enc1103 scan. */
	if (ard_read_until_enc1103(s, fd, s->cipher.wrap_key) != 0) {
		ard_session_free_state(s);
		*errmsg = g_strdup("enc1103 not established");
		return ARD_ERR_PROTO;
	}
	ARD_LOG("connect: (7) enc1103 done, cipher_active=TRUE");
	s->cipher_active = TRUE;

	/* (7a) Post-encryption toggle (8 B, plaintext) — tells screensharingd
	 * we're ready for the 0x1c media offer. MUST precede the offer
	 * (reference _phase_enable_enc1103: toggle → 0.2 s settle → drain). */
	{
		static const guint8 toggle[8] = { 0x12, 0x00, 0x00, 0x02,
			0x00, 0x01, 0x00, 0x00 };
		ard_send_all(fd, toggle, 8);
		g_usleep(100 * 1000);	/* 0.1 s settle (was 0.2 s) */
	}

	/* (7a.1) Drain through the cipher (0.5 s), dispatch leftovers. */
	{
		guint8 drain[65536];
		gsize total = 0;
		ard_set_rcv_timeout(fd, 250);
		while (total < sizeof(drain)) {
			ssize_t n = recv(fd, drain + total, sizeof(drain) - total, 0);
			if (n <= 0)
				break;
			total += (size_t)n;
		}
		ard_set_rcv_timeout(fd, 15000);
		ard_hexdump("DRAIN", drain, total);
		if (total > 0)
			ard_feed_cipher_tail(s, drain, total, TRUE);
	}

	/* (7b) Media offer — reference step 9, immediately after the record
	 * layer is active. ard_media_negotiate() sends SetEncodings(HP) + the
	 * 0x1c (carrying the SRTP master keys) + an FBU wake, reads the 0x1c
	 * answer (canvas dims), gathers the initial RTP burst, starts the
	 * H.264 decoder, and spawns the RX/RTCP threads. MEDIA_STARVED (burst
	 * never produced SPS/PPS — encoder still warming up) is retryable:
	 * propagate it and the public wrapper RSTs the TCP + re-arms the
	 * media, then re-runs this attempt. */
	{
		ArdError merr = ard_media_negotiate(s);
		ARD_LOG("connect: (7b) media negotiate returned merr=%d", (int)merr);
		if (merr != ARD_OK) {
			if (merr == ARD_ERR_MEDIA_STARVED) {
				*errmsg = NULL;
				return ARD_ERR_MEDIA_STARVED;
			}
			ARD_WARN("media negotiation failed (rc=%d)", merr);
			ard_media_stop(s);		/* idempotent; join punch, free SRTP */
			ard_session_free_state(s);
			*errmsg = g_strdup("media stream negotiation failed");
			return merr;
		}
	}

	/* (8) Post-media steady state.
	 * The iShareScreen reference does NOT re-send SetEncodings, 0x09, or a
	 * full-frame 0x03 after the 0x1c — doing so drops the HP encodings
	 * (1010/1011) from the live session and arms the daemon's free-run
	 * TCP frame pump, which competes with the UDP media path.
	 * We only keep the clipboard enable (0x15) + fetch (0x0b), which
	 * the reference also sends. The FBU wake (0x03) is already sent
	 * inside ard_media_negotiate() during the 0x1c phase. */
	if (s->enable_clipboard) {
		ard_build_auto_pasteboard(vb);
		ard_record_send(fd, &s->cipher, vb, 8);
		ard_send_clipboard_fetch(s);	/* 0x0b, 8 B */
	}
	s->last_keepalive_ms = g_get_monotonic_time() / 1000;

	ARD_LOG("session established — entering steady state");
	return ARD_OK;
}

/* Tear down a failed handshake for a fresh retry (the MEDIA_STARVED path):
 * stop the media (join the punch thread, free SRTP/decoder, close the UDP
 * sockets), close the TCP socket and free the per-connection buffers, and
 * re-create the record-receive accumulator the next attempt relies on. The
 * session struct itself (host/port/creds/callbacks) is preserved. */
static void
ard_session_reset_handshake(ArdSession *s)
{
	ard_media_stop(s);
	ard_session_free_state(s);
	if (s->rxbuf == NULL)
		s->rxbuf = g_byte_array_new();
}

/* Public handshake: drive ard_session_connect_once(), retrying a starved
 * media burst with a fresh TCP + re-armed media up to 3 times (reference:
 * "on degenerate canvas, re-query"; a full re-handshake is the stronger
 * variant for a burst that never lands at all). */
ArdError
ard_session_connect(ArdSession *s, gchar **errmsg)
{
	const int MAX_STARVED_RETRY = 3;
	int attempt = 0;
	ArdError err;

	*errmsg = NULL;
	for (;;) {
		err = ard_session_connect_once(s, errmsg);
		if (err != ARD_ERR_MEDIA_STARVED)
			return err;
		attempt++;
		if (attempt > MAX_STARVED_RETRY) {
			ARD_WARN("media starved after %d re-handshakes — giving up",
					MAX_STARVED_RETRY);
			if (*errmsg == NULL)
				*errmsg = g_strdup("video stream did not start (encoder "
						"starved); the screen may be black — retry");
			return err;
		}
		ARD_WARN("media starved — re-handshake %d/%d",
				attempt, MAX_STARVED_RETRY);
		g_free(*errmsg);
		*errmsg = NULL;
		ard_session_reset_handshake(s);
	}
}

void
ard_session_send_clipboard_fetch(ArdSession *s)
{
	ard_send_clipboard_fetch(s);
}
