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
 *
 * Key derivation labels (RFC 3711 §4.3):
 *     0/1/2  →  RTP  cipher / auth / salt
 *     3/4/5  →  RTCP cipher / auth / salt
 *
 * Apple Screen Sharing hands us a 46-byte key blob per direction:
 * 32 bytes master key + 14 bytes master salt.
 */

#ifndef ARD_SRTP_H
#define ARD_SRTP_H

#include <glib.h>
#include <pthread.h>

#define ARD_SRTP_KEY_BLOB_LEN    46
#define ARD_SRTP_MASTER_KEY_LEN  32
#define ARD_SRTP_MASTER_SALT_LEN 14
#define ARD_SRTP_AUTH_TAG_LEN    10

/* ------------------------------------------------------------------ */
/*  KDF (RFC 3711 §4.3.1)                                              */
/* ------------------------------------------------------------------ */

void ard_srtp_kdf(const guint8 master_key[32], const guint8 master_salt[14],
	int label, guint8 *out, gsize out_len);

/* ------------------------------------------------------------------ */
/*  SRTP receiver                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
	guint8 cipher_key[32];
	guint8 auth_key[20];
	guint8 salt[14];

	/* Per-SSRC ROC tracking (independent seq spaces per SSRC).
	 * Bounded table: the video stream uses a handful of SSRCs. */
#define ARD_SRTP_MAX_SSRC 32
	struct {
		guint32 ssrc;
		guint32 roc;
		guint32 max_seq;
		gint initialized;
		guint32 count;   /* ssrc_counts (drives primary-group + RR) */
	} slots[ARD_SRTP_MAX_SSRC];
	gint slot_count;
	gint tiles_per_frame;   /* group size for get_primary_ssrc_group */
	pthread_mutex_t lock;
} ArdSRTPDecryptor;

ArdSRTPDecryptor *ard_srtp_decryptor_new(const guint8 blob[46]);
void ard_srtp_decryptor_free(ArdSRTPDecryptor *d);

/* Decrypt one SRTP packet. On success returns 1, sets:
 *   *hdr / *hdr_len      — the (plaintext) RTP header (points into pkt)
 *   *payload / *payload_len — CTR-decrypted payload (malloc, caller frees)
 * Returns 0 if the auth tag fails for every candidate ROC. */
int ard_srtp_decrypt(ArdSRTPDecryptor *d, const guint8 *pkt, gsize pkt_len,
	const guint8 **hdr, gsize *hdr_len, guint8 **payload, gsize *payload_len);

/* Highest-count SSRC group (tier 0 = most packets); 0 if no packets seen.
 * Groups: consecutive-SSRC runs (s - prev <= 1, capped at tiles_per_frame),
 * sorted by total packet count descending; returns the first member SSRC of
 * groups[tier] (the representative we send FIR/PLI to). */
guint32 ard_srtp_primary_ssrc(ArdSRTPDecryptor *d, gint tier);

/* The tier's consecutive-SSRC group members (one SSRC per tile; Apple
 * emits tilesPerFrame consecutive SSRCs).  Fills out[] ascending,
 * returns the count.  Reference: get_primary_ssrc_group. */
guint ard_srtp_ssrc_group(ArdSRTPDecryptor *d, gint tier,
	guint32 *out, guint max);

void ard_srtp_forget_ssrcs_except(ArdSRTPDecryptor *d,
	const guint32 *keep, gint n_keep);

/* Per-SSRC {roc, max_seq} for initialized states (RTCP receiver reports).
 * Output arrays are malloc'd; caller frees. *n = number of states. */
void ard_srtp_state_snapshot(ArdSRTPDecryptor *d,
	guint32 **ssrcs, guint32 **rocs, guint32 **max_seqs, gint *n);

/* Per-SSRC packet count (0 if the SSRC is unknown). */
guint32 ard_srtp_ssrc_count(ArdSRTPDecryptor *d, guint32 ssrc);

/* ------------------------------------------------------------------ */
/*  SRTP sender (audio heartbeat PT=101 etc.)                          */
/* ------------------------------------------------------------------ */

typedef struct {
	guint8 cipher_key[32];
	guint8 auth_key[20];
	guint8 salt[14];
	guint32 ssrc;
	guint32 seq;
	guint32 roc;
	guint32 ts;
	pthread_mutex_t lock;
} ArdSRTPEncryptor;

ArdSRTPEncryptor *ard_srtp_encryptor_new(const guint8 blob[46], guint32 ssrc);
void ard_srtp_encryptor_free(ArdSRTPEncryptor *e);

/* Encrypt one RTP payload → full SRTP packet (malloc, caller frees).
 * ts advances by 480 per packet (48 kHz × 10 ms), matching the reference. */
guint8 *ard_srtp_encrypt(ArdSRTPEncryptor *e, const guint8 *payload,
	gsize len, gint pt, gint marker, gsize *out_len);

/* ------------------------------------------------------------------ */
/*  SRTCP (both directions share labels 3/4/5)                         */
/* ------------------------------------------------------------------ */

typedef struct {
	guint8 cipher_key[32];
	guint8 auth_key[20];
	guint8 salt[14];
	guint32 index;          /* sender-side SRTCP index (protect only) */
	pthread_mutex_t lock;
} ArdSRTCP;

ArdSRTCP *ard_srtcp_new(const guint8 blob[46]);
void ard_srtcp_free(ArdSRTCP *x);

/* Protect (send): encrypts pkt[8:], appends e_index + tag.
 * Input must be >= 8 + 4 bytes (RTCP header + at least one word). */
guint8 *ard_srtcp_protect(ArdSRTCP *x, const guint8 *pkt, gsize len,
	gsize *out_len);

/* Unprotect (receive): verify tag, strip e_index, CTR-decrypt if set. */
int ard_srtcp_unprotect(ArdSRTCP *x, const guint8 *pkt, gsize len,
	guint8 **out, gsize *out_len);

#endif /* ARD_SRTP_H */
