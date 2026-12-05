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

/* ------------------------------------------------------------------ */
/*  ard_media.c — UDP media layer.                                     */
/*                                                                     */
/* ------------------------------------------------------------------ */

#define _GNU_SOURCE		/* pthread_timedjoin_np (bounded close) */

#include "ard_internal.h"
#include "ard_media.h"
#include "ard_srtp.h"
#include "ard_avc.h"
#include "ard_decode.h"
#include "ard_audio.h"
#include "ard_offers_gen.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>

/* Raw-stdio logging: vsnprintf + write(2) on fd 2.
 *
 * Bypasses both glib's global print lock and the C stdio FILE lock
 * for stderr.  A thread killed or wedged mid-g_print would orphan
 * one of those locks and freeze every later log line process-wide —
 * which looks exactly like the burst-install hang we chased.  With
 * raw write(2) a log line can only block if the kernel file write
 * itself blocks.  Torn lines under heavy concurrency are acceptable
 * for a debug channel.  Shared by ard_media.c and ard_protocol.c
 * (declared in ard_internal.h). */
void
ard_logv(const char *fmt, ...)
{
	va_list ap;
	char buf[2048];
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n <= 0)
		return;
	if ((size_t)n >= sizeof(buf))
		n = (int)sizeof(buf) - 1;
	buf[n] = '\n';
	(void)write(STDERR_FILENO, buf, (size_t)(n + 1));
}

/* Verbose logging gate: on when G_MESSAGES_DEBUG contains "ard" (or
 * is "all"), or ARD_DEBUG=1. Read once and cached — the env var is
 * only meaningful at process start. Matches ard.c's REMMINA_PLUGIN_DEBUG. */
gboolean
ard_debug_enabled(void)
{
	static int cached = -1;
	if (cached < 0) {
		const char *v = g_getenv("G_MESSAGES_DEBUG");
		if (v != NULL && v[0] != '\0') {
			/* Standard GLib gate: "all", or the "ard" domain anywhere
			 * in a comma/space-separated list. */
			cached = (g_strcmp0(v, "all") == 0 || strstr(v, "ard") != NULL)
					   ? 1 : 0;
		} else {
			/* Our own switch: any non-empty value that isn't "0". */
			const char *d = g_getenv("ARD_DEBUG");
			cached = (d != NULL && d[0] != '\0' && d[0] != '0') ? 1 : 0;
		}
	}
	return cached != 0;
}

/* ------------------------------------------------------------------ */
/*  Tuning constants (reference values, milliseconds)                  */
/* ------------------------------------------------------------------ */

#define M_NTP_EPOCH_DELTA 2208988800u
#define M_BURST_DRAIN_MS 2500	/* safety net (was 4000); early-exit on first decodable frame */
#define M_BURST_WAIT_MS 750	/* starved wait when < MIN_PKTS (was 2000) */
#define M_BURST_SETTLE_MS 120	/* post-drain settle (was 300) */
#define M_BURST_MIN_PKTS 400
#define M_REPAIR_WAIT_MS 75
#define M_PENDING_TTL_MS 200
#define M_FLUSHED_TTL_MS 2000
#define M_EVICT_THROTTLE_MS 20
#define M_NACK_MAX 32
#define M_ADOPT_STALL_MS 2000
#define M_ADOPT_MIN_COUNT 5
#define M_FIR_IDLE_GUARD_MS 1500
/* One-shot force-all escalation: armed on a confirmed DPB break and fired
 * 2.5 s after the LAST error if the gate is still armed (no IDR recovered).
 * Exempt from the idle guard (it can break a silent Apple encoder). One-shot:
 * disarms on firing or on recovery. (reference _DPB_FORCEALL_STALL_S) */
#define M_DPB_FORCEALL_STALL_MS 2500
#define M_FIR_RATE_MS 250
#define M_FIR_INTERVAL_MS 1000
#define M_FIR_SLOW_INTERVAL_MS 4000
#define M_FIR_SLOW_ATTEMPTS 8
#define M_POST_IDR_GRACE_MS 500
#define M_RCVBUF_TARGET (4 * 1024 * 1024)
#define M_RCVBUF_WARN (2 * 1024 * 1024)
#define M_PUNCH_PERIOD_MS 100
#define M_ANSWER_TIMEOUT_MS 5000
#define M_ANSWER_ATTEMPTS 16

/* Forward decl (defined below): wake the RTCP thread for early NACK drain. */
static void m_wake_rtcp(ArdMedia *m);

/* ------------------------------------------------------------------ */
/*  Small byte helpers                                                 */
/* ------------------------------------------------------------------ */

static void
m_put16(guint8 *p, guint16 v)
{
	p[0] = (guint8)(v >> 8);
	p[1] = (guint8)(v & 0xFF);
}

static void
m_put32(guint8 *p, guint32 v)
{
	p[0] = (guint8)(v >> 24);
	p[1] = (guint8)(v >> 16);
	p[2] = (guint8)(v >> 8);
	p[3] = (guint8)(v & 0xFF);
}

static guint16
m_get16(const guint8 *p)
{
	return (guint16)(((guint16)p[0] << 8) | p[1]);
}

static guint32
m_get32(const guint8 *p)
{
	return ((guint32)p[0] << 24) | ((guint32)p[1] << 16) |
		((guint32)p[2] << 8) | (guint32)p[3];
}

static gint64
m_now_ms(void)
{
	return g_get_monotonic_time() / 1000;	/* G_TIME_US_PER_MSEC (GLib≥2.72); literal for older GLib */
}

/* ------------------------------------------------------------------ */
/*  GHashTable key helpers: guint64 / guint32 by value (copied keys)   */
/* ------------------------------------------------------------------ */

/* Heap copies of by-value integer keys (tables use g_free as key-destroy). */
static gpointer
m_gint64_copy(gconstpointer v)
{
	gint64 *out = g_new(gint64, 1);
	*out = *(gint64 *)v;
	return out;
}

static gpointer
m_gint32_copy(gconstpointer v)
{
	gint *out = g_new(gint, 1);
	*out = *(gint *)v;
	return out;
}

static void
m_ht64_set(GHashTable *t, guint64 k, gpointer v)
{
	gint64 kk = (gint64)k;
	g_hash_table_insert(t, m_gint64_copy(&kk), v);
}

static gpointer
m_ht64_get(GHashTable *t, guint64 k)
{
	return g_hash_table_lookup(t, (gint64 *)&k);
}

static gpointer
m_ht64_steal(GHashTable *t, guint64 k)
{
	/* g_hash_table_steal() returns a gboolean (found?), NOT the value.
	 * Use steal_extended (GLib >= 2.58) which outputs the value without
	 * freeing it; the caller then owns it. We take ownership of the
	 * stolen key copy too and discard it (the key value is already known). */
	gpointer stolen_key = NULL, stolen_value = NULL;
	gboolean found = g_hash_table_steal_extended(
		t, (gconstpointer)&k, &stolen_key, &stolen_value);
	if (stolen_key != NULL)
		g_free(stolen_key);
	return found ? stolen_value : NULL;
}

static void
m_ht64_remove(GHashTable *t, guint64 k)
{
	g_hash_table_remove(t, (gint64 *)&k);
}

static void
m_ht32_set(GHashTable *t, guint32 k, gpointer v)
{
	gint kk = (gint)k;
	g_hash_table_insert(t, m_gint32_copy(&kk), v);
}

static gpointer
m_ht32_get(GHashTable *t, guint32 k)
{
	return g_hash_table_lookup(t, (gint *)&k);
}

static gpointer
m_ht32_steal(GHashTable *t, guint32 k)
{
	/* g_hash_table_steal() returns a gboolean (found?), NOT the value.
	 * Use steal_extended (GLib >= 2.58) to obtain the value; the caller
	 * then owns it. We discard the stolen key copy. */
	gpointer stolen_key = NULL, stolen_value = NULL;
	gboolean found = g_hash_table_steal_extended(
		t, (gconstpointer)&k, &stolen_key, &stolen_value);
	if (stolen_key != NULL)
		g_free(stolen_key);
	return found ? stolen_value : NULL;
}

static void
m_ht32_remove(GHashTable *t, guint32 k)
{
	g_hash_table_remove(t, (gint *)&k);
}

static void
m_ht32_add(GHashTable *t, guint32 k)
{
	gint kk = (gint)k;
	g_hash_table_add(t, m_gint32_copy(&kk));
}

/* ------------------------------------------------------------------ */
/*  Access-unit group (GPtrArray of MPkt*)                             */
/* ------------------------------------------------------------------ */

typedef struct {
	guint16 seq;
	gint marker;
	guint8 *payload;	/* g_malloc'd */
	gsize len;
} MPkt;

static void
m_mpkt_free(gpointer p)
{
	MPkt *mp = p;
	g_free(mp->payload);
	g_free(mp);
}

static void
m_group_free(gpointer p)
{
	GPtrArray *grp = p;
	g_ptr_array_free(grp, TRUE);	/* frees the MPkt elements */
}

static GPtrArray *
m_new_group(void)
{
	return g_ptr_array_new_with_free_func((GDestroyNotify)m_mpkt_free);
}

static void
m_gba_free(gpointer p)
{
	/* A NULL element must not trip g_byte_array_free's g_return_if_fail —
	 * that CRITICAL is emitted under GLib domain "GLib" and, in this
	 * WITH_PYTHONLIBS build, would route into CPython (see ard_internal.h). */
	if (p == NULL)
		return;
	g_byte_array_free((GByteArray *)p, TRUE);
}

/* Raw burst packet (length-tracked). */
typedef struct {
	guint8 *data;
	gsize len;
} RPKT;

static void
m_rpkt_free(gpointer p)
{
	RPKT *r = p;
	g_free(r->data);
	g_free(r);
}

/* ------------------------------------------------------------------ */
/*  Media state container                                              */
/* ------------------------------------------------------------------ */

struct _ArdMedia {
	ArdSession *s;

	/* Sockets (created in prepare, survive STARVED retries). */
	gint udp_video;
	gint udp_ctrl;
	struct in_addr host4;
	guint16 port_video;
	guint16 port_ctrl;

	/* Remote-audio pipeline (session scope; created in prepare when
	 * s->audio_playback, freed in stop).  NULL = audio off. */
	ArdAudio *audio;

	/* Per-attempt crypto/decode state. */
	ArdSRTPDecryptor *video_dec;
	ArdSRTPDecryptor *audio_dec;	/* audio RX (aks) — only when
					  * audio_playback; NULL otherwise */
	guint8 blobs[6][46];	/* akv, aks, vkv, vks, + video-offer[0:46]/[46:92] */
	ArdSRTPEncryptor *audio_enc;
	ArdSRTCP *srtcp_rx;
	ArdSRTCP *srtcp_tx;
	ArdDecoder *decoder;
	GByteArray *avc_sps;
	GByteArray *avc_pps;
	GByteArray *avc_cfg_sps;

	/* Quality gate (single tile) — guarded by lock. */
	gint gate_armed;
	gint gate_idr_observed;
	gint64 gate_idr_at_ms;
	gint64 gate_conceal_ms;
	gint64 gate_fir_last_ms;
	/* One-shot force-all escalation: >0 = armed (holds the ms timestamp of
	 * the last DPB error that armed/refreshed it). 0 = not pending. Armed in
	 * m_gate_mark_error, disarmed in m_gate_mark_clean (recovery) and on fire
	 * in m_drain_fir. (reference _dpb_forceall_pending + _last_dpb_error_t) */
	gint64 forceall_armed_ms;
	gint fir_attempts;
	gint fir_cap_warned;

	/* AU pipeline (RX thread only; tables recreated per attempt). */
	GHashTable *pending;
	GHashTable *arrival;
	GHashTable *repair;
	GHashTable *flushed;
	GHashTable *marker_map;
	GHashTable *nack_pending;	/* shared (lock) */
	GHashTable *max_seq;	/* shared (lock) */
	GHashTable *roc_map;	/* shared (lock) */
	GHashTable *blacklist;	/* shared (lock) */

	/* Shared state guarded by lock. */
	GMutex lock;
	guint32 active_ssrc;
	gint have_active;
	gint64 last_publish_ms;
	gint64 last_video_ms;
	gint have_sr;
	guint32 sr_ssrc;
	guint32 sr_lsr;
	gint64 sr_arrival_ms;

	/* Threads. */
	pthread_t punch_thread;
	gint punch_started;
	volatile gint punch_quit;	/* punch thread's OWN stop flag — must NOT
				      * reuse the shared `quit` (bug: setting
				      * `quit=1` to stop the punch thread also
				      * signalled the long-lived RTCP/RX threads
				      * to exit, so heartbeats/RR were never sent) */
	pthread_t rx_thread;
	gint rx_started;
	pthread_t rtcp_thread;
	gint rtcp_started;
	pthread_t jiggle_thread;
	gint jiggle_started;
	volatile gint jiggle_quit;
	volatile gint quit;
	gint wake_pipe[2];
	volatile guint32 tx_tick;

	gint64 last_evict_ms;
	gint64 last_fir_ms;
	gint64 last_stall_log_ms;
	gint64 last_stall_arm_ms;	/* last stall->FIR-arm (log throttle) */
	gint64 last_tick_ms;		/* RTCP tick throttle: heartbeat/RR/SR
					 * run at 2/s (500 ms), not once per
					 * incoming audio packet (~100/s) */

	/* Starve diagnostics (read by the connect wrapper). */
	gchar *starve_reason;
	guint32 starve_pkts;
	gint had_burst_idr;

	/* swscale (decoder dims != canvas dims). */
	struct SwsContext *sws_ctx;
	gint sws_w;
	gint sws_h;
	guint8 *scale_buf;
	gsize scale_len;

	guint64 recv_count;
};

/* Forward declarations (defined later in this file). */
static void m_send_fir(ArdMedia *m, gint64 now);
static void m_reharvest_avc(ArdMedia *m, GPtrArray *packets);
static void m_adopt_ssrc(ArdMedia *m, guint32 ssrc, gint64 now);
static void m_blit_frame(ArdMedia *m, const guint8 *bgra, int w, int h);
static void m_flush_ready_groups(ArdMedia *m, guint32 ssrc);
static void m_drop_incomplete_group(ArdMedia *m, guint64 key, const char *reason);
static void m_flush_group(ArdMedia *m, guint64 key, gint64 now);
static void m_queue_pkt(ArdMedia *m, guint32 ssrc, guint32 ts, guint16 seq,
	gint marker, const guint8 *payload, gsize len, gint64 now);
static void m_rx_evict(ArdMedia *m);

/* ================================================================== */
/*  Quality gate                         ( 1 tile)                    */
/* ================================================================== */

static void
m_gate_mark_error(ArdMedia *m, gint64 now)
{
	g_mutex_lock(&m->lock);
	m->gate_conceal_ms = now;
	if (m->gate_idr_at_ms > 0 && now - m->gate_idr_at_ms < M_POST_IDR_GRACE_MS) {
		g_mutex_unlock(&m->lock);
		return;
	}
	/* Refresh the force-all escalation timer on EVERY confirmed DPB break
	 * (reference _last_dpb_error_t = now): while errors keep arriving the 2.5 s
	 * window keeps resetting, so the escalation fires only once the stream
	 * goes quiet without an IDR recovering it. */
	m->forceall_armed_ms = now;
	if (!m->gate_armed) {
		m->gate_armed = 1;
		m->gate_idr_observed = 0;
		m->gate_idr_at_ms = 0;
		m->fir_attempts = 0;
		m->fir_cap_warned = 0;
	}
	g_mutex_unlock(&m->lock);
}

static void
m_gate_mark_idr(ArdMedia *m, gint64 now)
{
	g_mutex_lock(&m->lock);
	m->gate_idr_at_ms = now;
	if (m->gate_armed)
		m->gate_idr_observed = 1;
	g_mutex_unlock(&m->lock);
}

static void
m_gate_mark_clean(ArdMedia *m)
{
	g_mutex_lock(&m->lock);
	if (m->gate_armed && m->gate_idr_observed) {
		m->gate_armed = 0;
		m->forceall_armed_ms = 0;	/* recovered → drop the pending escalation */
	}
	g_mutex_unlock(&m->lock);
}

static gint
m_gate_consume_fir(ArdMedia *m, gint64 now)
{
	gint64 interval;
	gint rc;

	g_mutex_lock(&m->lock);
	if (!m->gate_armed) {
		g_mutex_unlock(&m->lock);
		return 0;
	}
	interval = (m->fir_attempts >= M_FIR_SLOW_ATTEMPTS) ?
		M_FIR_SLOW_INTERVAL_MS : M_FIR_INTERVAL_MS;
	if (m->gate_fir_last_ms > 0 && now - m->gate_fir_last_ms < interval) {
		g_mutex_unlock(&m->lock);
		return 0;
	}
	m->gate_fir_last_ms = now;
	m->fir_attempts++;
	rc = 1;
	g_mutex_unlock(&m->lock);
	return rc;
}

/* ================================================================== */
/*  RTCP builders                   (verbatim layouts)                */
/* ================================================================== */

static void
m_rt_u8(GByteArray *ga, guint8 v)
{
	if (ga == NULL)
		return;
	g_byte_array_append(ga, &v, 1);
}

static void
m_rt_u16(GByteArray *ga, guint16 v)
{
	if (ga == NULL)
		return;
	guint8 b[2];
	m_put16(b, v);
	g_byte_array_append(ga, b, 2);
}

static void
m_rt_u32(GByteArray *ga, guint32 v)
{
	if (ga == NULL)
		return;
	guint8 b[4];
	m_put32(b, v);
	g_byte_array_append(ga, b, 4);
}

/* 8 B empty receiver report (the compound_with_rr prefix). */
static GByteArray *
m_build_rr_empty(guint32 sender)
{
	GByteArray *ga = g_byte_array_new();
	m_rt_u8(ga, 0x80);
	m_rt_u8(ga, 201);
	m_rt_u16(ga, 1);
	m_rt_u32(ga, sender);
	return ga;
}

/* Per-source report block (reference build_rr packs one 6-word block per
 * ssrc). LSR/DLSR are only meaningful for the block matching the last SR. */
typedef struct {
	guint32 ssrc;
	guint32 max_seq;
	guint32 roc;
	guint32 lsr;
	guint32 dlsr;
} m_rr_block;

/* RR with N report blocks (reference build_rr): rc = min(N,31), length word
 * 1 + rc*6, v = 0x80 | rc. N==0 → the 1-word empty RR (0x80, 201, 1, sender). */
static GByteArray *
m_build_rr_multi(guint32 sender, const m_rr_block *blocks, guint n)
{
	GByteArray *ga;
	guint i;

	if (n == 0)
		return m_build_rr_empty(sender);
	if (n > 31)
		n = 31;
	ga = g_byte_array_new();
	m_rt_u8(ga, 0x80 | (n & 0x1F));
	m_rt_u8(ga, 201);
	m_rt_u16(ga, 1 + n * 6);
	m_rt_u32(ga, sender);
	for (i = 0; i < n; i++) {
		m_rt_u32(ga, blocks[i].ssrc);
		m_rt_u32(ga, 0);	/* fraction lost + cumulative lost */
		m_rt_u32(ga, ((blocks[i].roc & 0xFFFF) << 16)
			| (blocks[i].max_seq & 0xFFFF));
		m_rt_u32(ga, 0);	/* jitter */
		m_rt_u32(ga, blocks[i].lsr);
		m_rt_u32(ga, blocks[i].dlsr);
	}
	return ga;
}

/* 20 B full intra request. */
static GByteArray *
m_build_fir(guint32 sender, guint32 target, guint8 seq)
{
	GByteArray *ga = g_byte_array_new();
	m_rt_u8(ga, 0x84);
	m_rt_u8(ga, 206);
	m_rt_u16(ga, 4);
	m_rt_u32(ga, sender);
	m_rt_u32(ga, 0);
	m_rt_u32(ga, target);
	m_rt_u8(ga, seq & 0xFF);
	m_rt_u8(ga, 0);
	m_rt_u8(ga, 0);
	m_rt_u8(ga, 0);
	return ga;
}

/* 8 B legacy FIR (PT=192). */
static GByteArray *
m_build_fir_legacy(guint32 target)
{
	GByteArray *ga = g_byte_array_new();
	m_rt_u8(ga, 0x80);
	m_rt_u8(ga, 192);
	m_rt_u16(ga, 1);
	m_rt_u32(ga, target);
	return ga;
}

/* 12 B picture loss indication. */
static GByteArray *
m_build_pli(guint32 sender, guint32 media)
{
	GByteArray *ga = g_byte_array_new();
	m_rt_u8(ga, 0x81);
	m_rt_u8(ga, 206);
	m_rt_u16(ga, 2);
	m_rt_u32(ga, sender);
	m_rt_u32(ga, media);
	return ga;
}

static gint
m_u16_cmp(const void *a, const void *b)
{
	guint16 x = *(const guint16 *)a;
	guint16 y = *(const guint16 *)b;
	return (x > y) - (x < y);
}

/* Sort (ssrc<<32)|ts group keys: ssrc-major, ts order. For a single SSRC
 * (Apple's common case) this is plain RTP-timestamp order == decode order;
 * for 4 tiles it matches the reference's per-tile feed order. GHashTable
 * iteration is non-deterministic, so the burst MUST sort before feeding —
 * the decoder needs NALs in frame_num (decode) order. */
static gint
m_u64_key_cmp(gconstpointer a, gconstpointer b)
{
	guint64 x = *(const guint64 *)a;
	guint64 y = *(const guint64 *)b;
	return (x > y) - (x < y);
}

/* NAK (PT=205) with FCI BLP coalescing (diffs 1..16). */
static GByteArray *
m_build_nack(guint32 sender, guint32 media, const guint16 *seqs, guint32 n)
{
	GByteArray *ga = g_byte_array_new();
	guint16 *fpi = NULL, *fbl = NULL;
	guint32 nfci = 0, i, j;

	if (n == 0)
		return NULL;
	/* g_sort_with_data() was removed from GLib; use the C-standard qsort
	 * (m_u16_cmp is a 2-arg comparator, matching qsort's signature). */
	qsort(seqs, n, sizeof(guint16), m_u16_cmp);
	fpi = g_new(guint16, n);
	fbl = g_new(guint16, n);
	i = 0;
	while (i < n) {
		guint16 pid = seqs[i];
		guint16 blp = 0;
		j = i + 1;
		while (j < n) {
			guint16 diff = (guint16)(seqs[j] - pid);
			if (diff >= 1 && diff <= 16) {
				blp |= (guint16)(1u << (diff - 1));
				j++;
			} else
				break;
		}
		fpi[nfci] = pid;
		fbl[nfci] = blp;
		nfci++;
		i = j;
	}
	m_rt_u8(ga, 0x81);
	m_rt_u8(ga, 205);
	m_rt_u16(ga, (guint16)(2 + nfci));
	m_rt_u32(ga, sender);
	m_rt_u32(ga, media);
	for (i = 0; i < nfci; i++) {
		m_rt_u16(ga, fpi[i]);
		m_rt_u16(ga, fbl[i]);
	}
	g_free(fpi);
	g_free(fbl);
	return ga;
}

/* 28 B empty sender report (wall clock, reference formula). */
static GByteArray *
m_build_empty_sr(guint32 sender)
{
	struct timespec ts;
	gdouble now;
	guint64 now_i;
	GByteArray *ga = g_byte_array_new();

	clock_gettime(CLOCK_REALTIME, &ts);
	now = (gdouble)ts.tv_sec + (gdouble)ts.tv_nsec / 1e9;
	now_i = (guint64)now;
	m_rt_u8(ga, 0x80);
	m_rt_u8(ga, 200);
	m_rt_u16(ga, 6);
	m_rt_u32(ga, sender);
	m_rt_u32(ga, (guint32)now_i + M_NTP_EPOCH_DELTA);
	m_rt_u32(ga, (guint32)((now - (gdouble)now_i) * 4294967296.0));
	m_rt_u32(ga, (guint32)(now * 90000.0));
	m_rt_u32(ga, 0);
	m_rt_u32(ga, 0);
	return ga;
}

/* Walk a compound RTCP for the last SR; extract (ssrc, ntp mid-32). */
static int
m_parse_sr_arrivals(const guint8 *pkt, gsize len,
		guint32 *ssrc_out, guint32 *lsr_out)
{
	gsize off = 0;
	gint found = 0;

	while (off + 8 <= len) {
		gsize pkt_len;
		guint8 pt;

		pkt_len = (gsize)(m_get16(pkt + off + 2) + 1) * 4;
		pt = pkt[off + 1] & 0x7F;
		if (pkt_len < 4)
			break;
		if (pt == 200 && pkt_len >= 28 && off + pkt_len <= len) {
			guint32 ntp_sec = m_get32(pkt + off + 8);
			guint32 ntp_frac = m_get32(pkt + off + 12);
			*ssrc_out = m_get32(pkt + off + 4);
			*lsr_out = ((ntp_sec & 0xFFFF) << 16) |
				((ntp_frac >> 16) & 0xFFFF);
			found = 1;
		}
		off += pkt_len;
	}
	return found;
}

/* ================================================================== */
/*  0x1c offer builder (negotiation)                                  */
/* ================================================================== */

static void
m_random_keys(guint8 keys[4][46])
{
	gint i, j;
	for (i = 0; i < 4; i++)
		for (j = 0; j < 46; j++)
			keys[i][j] = (guint8)(g_random_int() & 0xFF);
}

static guint8 *
m_build_0x1c(ArdSession *s,
		const guint8 akv[46], const guint8 aks[46],
		const guint8 vkv[46], const guint8 vks[46],
		gsize *out_len)
{
	/* Section sizes are DYNAMIC (reference negotiation.py): the ON audio
	 * offer is 1 byte longer than the muted one (f4 varint 3 B vs 2 B), so
	 * MS / the video offset must be computed from the offer actually sent. */
	gsize AS = s->audio_playback ?
		ARD_AUDIO_OFFER_ON_LEN : ARD_AUDIO_OFFER_MUTED_LEN;
	const guint8 *aoff = s->audio_playback ?
		ARD_AUDIO_OFFER_ON : ARD_AUDIO_OFFER_MUTED;
	gsize VS = ARD_VIDEO_OFFER_LEN;
	gsize MS = AS + VS + 0xD8;
	gsize vo = 0x80 + AS;
	guint8 *b = g_malloc0(MS + 4);
	guint8 cfg_flags = 3;

	if (s->alt_session)
		cfg_flags |= 1;
	if (s->curtain)
		cfg_flags |= 2;

	b[0] = 0x1C;
	m_put16(b + 2, MS);	/* MS — message size */
	m_put16(b + 4, 3);		/* version */
	m_put32(b + 6, cfg_flags);	/* BIG-endian u32 — reference byte order */
	m_put16(b + 10, AS);	/* audio section size */
	m_put16(b + 12, VS);	/* video section size */
	{
		/* Prefix GLib exposes only the *string* UUID API (no GUuid struct /
		 * g_uuid_generate), so generate a random UUID string and fold its 32
		 * hex digits into 16 raw bytes for the offer's UUID field. */
		gchar *us = g_uuid_string_random();
		guint8 *p = b + 0x14;
		int bi = 0, nib = 0;
		for (int i = 0; us[i] && bi < 16; i++) {
			char c = us[i];
			int d;
			if (c >= '0' && c <= '9')	d = c - '0';
			else if (c >= 'a' && c <= 'f')	d = c - 'a' + 10;
			else if (c >= 'A' && c <= 'F')	d = c - 'A' + 10;
			else	continue;	/* skip '-' */
			if (nib == 0)	p[bi] = (guint8)(d << 4);
			else		p[bi] |= (guint8)(d & 0x0F);
			nib ^= 1;
			if (nib == 0)	bi++;
		}
		g_free(us);
	}
	memcpy(b + 0x24, akv, 46);
	memcpy(b + 0x52, aks, 46);
	memcpy(b + 0x80, aoff, AS);
	memcpy(b + vo, vkv, 46);
	memcpy(b + vo + 46, vks, 46);
	memcpy(b + vo + 92, ARD_VIDEO_OFFER, VS);
	*out_len = MS + 4;
	return b;
}

/* ================================================================== */
/*  Canvas extraction (extract_canvas_dims)                           */
/* ================================================================== */

typedef struct {
	const guint8 *base;
	gsize len;
	guint8 offset_size;		/* trailer[6]: bytes per offset-table entry  */
	guint8 ref_size;		/* trailer[7]: bytes per object reference    */
	guint64 obj_count;		/* trailer[8..16): number of objects         */
	guint64 top_ref;		/* trailer[16..24): top-level object index   */
	guint64 offset_table_off;	/* trailer[24..32): byte offset of offset table */
} MBlist;

/* Portable memmem (avoids the GNU-only symbol). */
static const guint8 *
m_memmem(const guint8 *hay, gsize haylen, const guint8 *needle, gsize nlen)
{
	if (nlen == 0 || haylen < nlen)
		return NULL;
	for (gsize i = 0; i + nlen <= haylen; i++)
		if (memcmp(hay + i, needle, nlen) == 0)
			return hay + i;
	return NULL;
}

/* Parse the 32-byte trailer. The bplist00 trailer is laid out as
 * '>6xBBQQQ' (per plistlib): 6 reserved bytes, offset_size (1B),
 * ref_size (1B), then three 8-byte big-endian fields in the order
 * num_objects, top_object, offset_table_offset. Returns 0 if malformed. */
static int
m_bplist_init(MBlist *bl, const guint8 *base, gsize len)
{
	const guint8 *tr;

	if (len < 8u + 32u)
		return 0;
	if (memcmp(base, "bplist00", 8) != 0)
		return 0;
	bl->base = base;
	bl->len = len;
	tr = base + len - 32;
	bl->offset_size = tr[6];
	bl->ref_size = tr[7];
	if (bl->offset_size < 1 || bl->offset_size > 8)
		return 0;
	if (bl->ref_size < 1 || bl->ref_size > 8)
		return 0;
	bl->obj_count = 0;
	for (gsize j = 0; j < 8; j++)
		bl->obj_count = (bl->obj_count << 8) | tr[8 + j];
	bl->top_ref = 0;
	for (gsize j = 0; j < 8; j++)
		bl->top_ref = (bl->top_ref << 8) | tr[16 + j];
	bl->offset_table_off = 0;
	for (gsize j = 0; j < 8; j++)
		bl->offset_table_off = (bl->offset_table_off << 8) | tr[24 + j];
	if (bl->obj_count < 1 || bl->obj_count > (guint64)len)
		return 0;
	if (bl->top_ref >= bl->obj_count)
		return 0;
	if (bl->offset_table_off + bl->obj_count * (guint64)bl->offset_size > len)
		return 0;
	return 1;
}

/* Resolve an object index to its byte offset via the offset table.
 * Returns 0 on out-of-range index (a byte offset of 0 is impossible: the
 * first 10 header bytes are not addressable as object data). */
static gsize
m_bplist_obj_off(const MBlist *bl, guint64 ref)
{
	const guint8 *ot;
	gsize off;

	if (ref >= bl->obj_count)
		return 0;
	ot = bl->base + bl->offset_table_off + ref * bl->offset_size;
	off = 0;
	for (gsize j = 0; j < bl->offset_size; j++)
		off = (off << 8) | ot[j];
	return off;
}

/* Resolve the object "count/size" from a marker byte plus the bytes that
 * follow it. In bplist00 the low nibble holds the count when < 0x0F; when it
 * is 0x0F the count is extended: one size-class byte (0x10/0x11/0x12/0x13 →
 * 1/2/4/8-byte big-endian size) then the size itself.
 * Sets *count (resolved value) and *after (bytes consumed: marker [+ext]).
 * Returns 0 on malformed header. */
static int
m_bplist_ext_count(const guint8 *p, gsize avail, guint8 nibble,
		guint64 *count, gsize *after)
{
	if (nibble != 0x0F) {
		*count = nibble;
		*after = 1;
		return 1;
	}
	gsize szbytes = 0;
	switch (p[1]) {
	case 0x10: szbytes = 1; break;
	case 0x11: szbytes = 2; break;
	case 0x12: szbytes = 4; break;
	case 0x13: szbytes = 8; break;
	default:  return 0;
	}
	if (avail < 2 + szbytes)
		return 0;
	guint64 c = 0;
	for (gsize j = 0; j < szbytes; j++)
		c = (c << 8) | p[2 + j];
	*count = c;
	*after = 2 + szbytes;
	return 1;
}

/* Parse one object at byte offset `off`.
 *  *marker  = full marker byte (class in top nibble)
 *  *count   = resolved object count (byte-length for data/string, ref count
 *             for arrays/dicts, element count, etc.)
 *  *payload = pointer to the object body (data/string bytes, or the ref table
 *             for array/set/dict) or NULL for scalars
 * Returns 0 if the object header is malformed. */
static int
m_bplist_obj_hdr(const MBlist *bl, gsize off,
		guint8 *marker, guint64 *count, const guint8 **payload)
{
	const guint8 *p;
	guint8 m, cls;
	guint64 c;
	gsize avail, after;

	if (off == 0 || off + 1 > bl->len)
		return 0;
	avail = bl->len - off;
	p = bl->base + off;
	m = p[0];
	cls = m >> 4;
	if (!m_bplist_ext_count(p, avail, m & 0x0F, &c, &after))
		return 0;
	if (marker)
		*marker = m;
	if (count)
		*count = c;
	if (payload) {
		const guint8 *body = p + after;
		gsize body_avail = avail - after;
		switch (cls) {
		case 0x4:			/* data: c bytes immediately follow */
			if (body_avail < (gsize)c)
				return 0;
			*payload = body;
			break;
		case 0x5:			/* ASCII string: c bytes follow */
			if (body_avail < (gsize)c)
				return 0;
			*payload = body;
			break;
		case 0x6:			/* UTF-16 string: 2c bytes follow */
			if (body_avail < (gsize)c * 2)
				return 0;
			*payload = body;
			break;
		case 0xa:			/* array: c refs follow */
		case 0xc:			/* set: c refs follow */
			if (body_avail < (gsize)c * bl->ref_size)
				return 0;
			*payload = body;
			break;
		case 0xd:			/* dict: c key refs + c value refs follow */
			if (body_avail < (gsize)c * bl->ref_size * 2)
				return 0;
			*payload = body;
			break;
		default:
			*payload = NULL;	/* null/bool/int/real/date/UID */
			break;
		}
	}
	return 1;
}

/* Read an object reference (index) of ref_size bytes at `p`. */
static guint64
m_bplist_readref(const MBlist *bl, const guint8 *p)
{
	guint64 r = 0;
	for (gsize j = 0; j < bl->ref_size; j++)
		r = (r << 8) | p[j];
	return r;
}

/* Minimal bplist reader: top-level dict → named data value. */
static guint8 *
m_bplist_get_blob(const guint8 *base, gsize len, const char *key,
		gsize *out_len)
{
	MBlist bl;
	guint8 marker;
	guint64 nkeys, i;
	const guint8 *ref_table;
	gsize top_off, key_len;

	if (!m_bplist_init(&bl, base, len))
		return NULL;
	top_off = m_bplist_obj_off(&bl, bl.top_ref);
	if (!m_bplist_obj_hdr(&bl, top_off, &marker, &nkeys, &ref_table) ||
	    (marker & 0xF0) != 0xD0)	/* top-level must be a dict */
		return NULL;
	if ((gsize)(nkeys * bl.ref_size) * 2 > bl.len)
		return NULL;
	key_len = strlen(key);
	for (i = 0; i < nkeys; i++) {
		guint64 kref = m_bplist_readref(&bl, ref_table + i * bl.ref_size);
		gsize koff = m_bplist_obj_off(&bl, kref);
		guint8 km;
		guint64 kc;
		const guint8 *kdata;

		if (!m_bplist_obj_hdr(&bl, koff, &km, &kc, &kdata))
			continue;
		if ((km & 0xF0) != 0x50)	/* key must be an ASCII string */
			continue;
		if (kc != key_len || kdata == NULL ||
		    memcmp(kdata, key, key_len) != 0)
			continue;

		guint64 vref = m_bplist_readref(&bl,
				ref_table + (nkeys + i) * bl.ref_size);
		gsize voff = m_bplist_obj_off(&bl, vref);
		guint8 vm;
		guint64 vc;
		const guint8 *vdata;

		if (!m_bplist_obj_hdr(&bl, voff, &vm, &vc, &vdata))
			return NULL;
		if ((vm & 0xF0) != 0x40)	/* value must be data */
			return NULL;
		*out_len = (gsize)vc;
		return g_memdup2(vdata, (gsize)vc);
	}
	return NULL;
}

static int
m_pb_varint(const guint8 *d, gsize len, gsize *pos, guint64 *v)
{
	guint64 r = 0;
	guint32 shift = 0;

	for (;;) {
		guint8 b;
		if (*pos >= len)
			return 0;
		b = d[(*pos)++];
		r |= (guint64)(b & 0x7F) << shift;
		if (!(b & 0x80)) {
			*v = r;
			return 1;
		}
		shift += 7;
		if (shift >= 64)
			return 0;
	}
}

static void
m_pb_walk_sub(const guint8 *sub, gsize slen,
		guint32 *cw, guint32 *ch, guint32 *ct)
{
	gsize sp = 0;

	while (sp < slen) {
		guint64 tag, v;
		guint32 sf, sw;

		if (!m_pb_varint(sub, slen, &sp, &tag))
			break;
		sf = (guint32)(tag >> 3);
		sw = (guint32)(tag & 7);
		if (sw == 0) {
			if (!m_pb_varint(sub, slen, &sp, &v))
				break;
			if (sf == 4)
				*cw = (guint32)v;
			else if (sf == 5)
				*ch = (guint32)v;
			else if (sf == 6)
				*ct = (guint32)v;
			/* sf == 7: ltrpEnabled — diagnostic only */
		} else if (sw == 2) {
			if (!m_pb_varint(sub, slen, &sp, &v))
				break;
			sp += v;
			if (sp > slen)
				break;
		} else if (sw == 1) {
			sp += 8;
			if (sp > slen)
				break;
		} else if (sw == 5) {
			sp += 4;
			if (sp > slen)
				break;
		} else {
			break;
		}
	}
}

static int
m_pb_walk(const guint8 *dec, gsize len,
		guint32 *cw, guint32 *ch, guint32 *ct)
{
	gsize pos = 0;

	*cw = *ch = *ct = 0;
	while (pos < len) {
		guint64 tag, v;
		guint32 fn, wt;

		if (!m_pb_varint(dec, len, &pos, &tag))
			break;
		fn = (guint32)(tag >> 3);
		wt = (guint32)(tag & 7);
		if (wt == 0) {
			if (!m_pb_varint(dec, len, &pos, &v))
				break;
		} else if (wt == 2) {
			if (!m_pb_varint(dec, len, &pos, &v))
				break;
			if (fn == 5)
				m_pb_walk_sub(dec + pos, v, cw, ch, ct);
			pos += v;
			if (pos > len)
				break;
		} else if (wt == 1) {
			pos += 8;
			if (pos > len)
				break;
		} else if (wt == 5) {
			pos += 4;
			if (pos > len)
				break;
		} else {
			break;
		}
	}
	return (*cw && *ch) ? 1 : 0;
}

static int
m_extract_canvas_dims(const guint8 *msg, gsize len,
		guint32 *w, guint32 *h, guint32 *t)
{
	gsize idx = 0;

	*w = *h = *t = 0;
	if (len < 2 || (msg[0] != 0x00 && msg[0] != 0x1c))
		return 0;
	while (idx + 6 <= len) {
		const guint8 *hit = m_memmem(msg + idx, len - idx, "bplist", 6);
		gsize p;

		if (hit == NULL)
			return 0;
		p = (gsize)(hit - msg);
		/* The bplist may be shorter than the remaining message: grow the
		 * candidate length until it parses and yields canvas dims (the
		 * reference grows `end` the same way to locate the true boundary). */
		for (gsize e = 8; e <= len - p; e++) {
			gsize blob_len = 0;
			guint8 *blob;
			guchar *dec = NULL;
			gsize dec_len = 0;
			guint32 cw = 0, ch = 0, ct = 0;

			blob = m_bplist_get_blob(hit, e,
					"avcMediaStreamNegotiatorMediaBlob", &blob_len);
			if (blob == NULL)
				continue;
			if (ard_zlib_inflate(blob, blob_len, 4096, &dec, &dec_len) != 0) {
				g_free(blob);
				continue;
			}
			g_free(blob);
			m_pb_walk(dec, dec_len, &cw, &ch, &ct);
			g_free(dec);
			if (cw && ch) {
				*w = cw;
				*h = ch;
				*t = ct;
				return 1;
			}
		}
		idx = p + 6;
	}
	return 0;
}

/* ================================================================== */
/*  RTP access-unit pipeline                                          */
/* ================================================================== */

static gint
mpkt_seq_cmp(gconstpointer a, gconstpointer b)
{
	const MPkt *pa = *(const MPkt *const *)a;
	const MPkt *pb = *(const MPkt *const *)b;
	return (pa->seq > pb->seq) - (pa->seq < pb->seq);
}

/* Streaming sort: plain seq order; if wrapped (>0x8000), rotate after
 * the largest circular gap (ties → highest index). */
static GPtrArray *
m_sorted_group(GPtrArray *grp)
{
	guint32 n, i;
	GPtrArray *out;

	if (grp == NULL || (guintptr)grp < 0x1000) {
		ARD_WARN("m_sorted_group: bad grp=%p (pending-hash corruption) — empty",
			(gpointer)grp);
		return g_ptr_array_new_with_free_func(NULL);
	}
	n = grp->len;
	out = g_ptr_array_new_with_free_func(NULL);

	for (i = 0; i < n; i++)
		g_ptr_array_add(out, g_ptr_array_index(grp, i));
	if (n < 2)
		return out;
	g_ptr_array_sort(out, mpkt_seq_cmp);
	{
		guint16 first = ((MPkt *)g_ptr_array_index(out, 0))->seq;
		guint16 last = ((MPkt *)g_ptr_array_index(out, n - 1))->seq;
		if ((guint32)(last - first) > 0x8000) {
			guint16 best_gap = 0;
			guint32 best_i = 0;
			for (i = 0; i < n; i++) {
				guint16 cur =
					((MPkt *)g_ptr_array_index(out, i))->seq;
				guint16 nxt =
					((MPkt *)g_ptr_array_index(out, (i + 1) % n))
						->seq;
				guint16 gap = (guint16)(nxt - cur);
				if (gap > best_gap ||
				    (gap == best_gap && i > best_i)) {
					best_gap = gap;
					best_i = i;
				}
			}
			{
				guint32 start = (best_i + 1) % n;
				GPtrArray *rot =
					g_ptr_array_new_with_free_func(NULL);
				for (i = start; i < n; i++)
					g_ptr_array_add(rot,
						g_ptr_array_index(out, i));
				for (i = 0; i < start; i++)
					g_ptr_array_add(rot,
						g_ptr_array_index(out, i));
				g_ptr_array_free(out, FALSE);
				out = rot;
			}
		}
	}
	return out;
}

/* Burst sort: plain seq sort; if wrapped, (seq-min) & 0xFFFF. */
static gint
mpkt_burst_cmp(gconstpointer a, gconstpointer b, gpointer user)
{
	guint16 base = *(guint16 *)user;
	guint16 sa = ((const MPkt *)a)->seq;
	guint16 sb = ((const MPkt *)b)->seq;
	guint16 da = (guint16)(sa - base);
	guint16 db = (guint16)(sb - base);
	return (da > db) - (da < db);
}

static GPtrArray *
m_sorted_burst(GPtrArray *grp)
{
	guint32 n = grp->len, i;
	GPtrArray *out = g_ptr_array_new_with_free_func(NULL);

	for (i = 0; i < n; i++)
		g_ptr_array_add(out, g_ptr_array_index(grp, i));
	if (n < 2)
		return out;
	g_ptr_array_sort(out, mpkt_seq_cmp);
	{
		guint16 mn = G_MAXUINT16, mx = 0;
		for (i = 0; i < n; i++) {
			guint16 sq = ((MPkt *)g_ptr_array_index(out, i))->seq;
			if (sq < mn)
				mn = sq;
			if (sq > mx)
				mx = sq;
		}
		if ((guint32)(mx - mn) > 0x8000) {
			guint16 base = mn;
			g_ptr_array_sort_with_data(out, mpkt_burst_cmp, &base);
		}
	}
	return out;
}

/* 1 iff `sorted` (from m_sorted_burst / m_sorted_group) is a contiguous
 * sequence — every consecutive pair differs by exactly 1 (16-bit wrap-safe,
 * same test as m_group_complete). A gap means a middle RTP fragment of this
 * access unit was lost, so the reassembled NALs would carry a truncated
 * slice → the "flat green" concealment. */
static gint
m_seq_continuous(GPtrArray *sorted)
{
	guint32 n = sorted->len, i;

	if (n < 2)
		return 1;
	for (i = 0; i + 1 < n; i++) {
		guint16 a = ((MPkt *)g_ptr_array_index(sorted, i))->seq;
		guint16 b = ((MPkt *)g_ptr_array_index(sorted, i + 1))->seq;
		if ((guint16)(b - a) > 1)
			return 0;
	}
	return 1;
}

static gint
m_group_has_marker(GPtrArray *grp)
{
	guint32 i;
	if (grp == NULL)
		return 0;
	for (i = 0; i < grp->len; i++)
		if (((MPkt *)g_ptr_array_index(grp, i))->marker)
			return 1;
	return 0;
}

static gint
m_group_complete(ArdMedia *m, guint64 key, GPtrArray *grp)
{
	guint32 ssrc = (guint32)(key >> 32);
	const guint32 *anchor;
	GPtrArray *sorted;
	guint16 first_seq;
	guint32 i;
	gint ok;

	if (grp == NULL || grp->len == 0)
		return 0;
	if (!m_group_has_marker(grp))
		return 0;
	sorted = m_sorted_group(grp);
	if (!((MPkt *)g_ptr_array_index(sorted, sorted->len - 1))->marker) {
		g_ptr_array_free(sorted, FALSE);
		return 0;
	}
	ok = 1;
	for (i = 0; i + 1 < sorted->len && ok; i++) {
		guint16 a = ((MPkt *)g_ptr_array_index(sorted, i))->seq;
		guint16 b = ((MPkt *)g_ptr_array_index(sorted, i + 1))->seq;
		if ((guint16)(b - a) > 1)
			ok = 0;
	}
	if (!ok) {
		g_ptr_array_free(sorted, FALSE);
		return 0;
	}
	first_seq = ((MPkt *)g_ptr_array_index(sorted, 0))->seq;
	g_ptr_array_free(sorted, FALSE);
	anchor = m_ht32_get(m->marker_map, ssrc);
	return (anchor == NULL) || (first_seq == (guint16)(*anchor + 1));
}

typedef struct {
	ArdMedia *m;
	guint32 expected;	/* 0 → arrival order; else (first_seq-expected) */
} MOrderCtx;

static gint
m_key_order_cmp(gconstpointer a, gconstpointer b, gpointer user)
{
	const MOrderCtx *c = user;
	guint64 ka = *(const guint64 *)a;
	guint64 kb = *(const guint64 *)b;
	gint64 av = G_MAXINT64, bv = G_MAXINT64;
	gpointer pv;

	pv = m_ht64_get(c->m->arrival, ka);
	if (pv)
		av = *(gint64 *)pv;
	pv = m_ht64_get(c->m->arrival, kb);
	if (pv)
		bv = *(gint64 *)pv;
	if (!c->expected) {
		if (av != bv)
			return av < bv ? -1 : 1;
		return (ka > kb) - (ka < kb);
	}
	{
		guint16 da = 0, db = 0;
		GPtrArray *ga = (GPtrArray *)m_ht64_get(c->m->pending, ka);
		GPtrArray *gb = (GPtrArray *)m_ht64_get(c->m->pending, kb);
		if (ga && ga->len) {
			GPtrArray *s = m_sorted_group(ga);
			da = ((MPkt *)g_ptr_array_index(s, 0))->seq;
			g_ptr_array_free(s, FALSE);
			da = (guint16)(da - (guint16)c->expected);
		}
		if (gb && gb->len) {
			GPtrArray *s = m_sorted_group(gb);
			db = ((MPkt *)g_ptr_array_index(s, 0))->seq;
			g_ptr_array_free(s, FALSE);
			db = (guint16)(db - (guint16)c->expected);
		}
		if (da != db)
			return da < db ? -1 : 1;
	}
	if (av != bv)
		return av < bv ? -1 : 1;
	return (ka > kb) - (ka < kb);
}

/* _ordered_group_keys: pending keys for `ssrc`, in arrival/seq order. */
static GArray *
m_ordered_keys(ArdMedia *m, guint32 ssrc)
{
	GArray *keys = g_array_new(FALSE, FALSE, sizeof(guint64));
	GHashTableIter it;
	gpointer k, v;
	const guint32 *anchor = m_ht32_get(m->marker_map, ssrc);
	MOrderCtx ctx;

	g_hash_table_iter_init(&it, m->pending);
	while (g_hash_table_iter_next(&it, &k, &v)) {
		guint64 kv = *(guint64 *)k;
		if ((guint32)(kv >> 32) == ssrc)
			g_array_append_val(keys, kv);
	}
	ctx.m = m;
	ctx.expected = anchor ? (guint32)*anchor + 1 : 0;
	if (keys->len > 1)
		g_array_sort_with_data(keys, m_key_order_cmp, &ctx);
	return keys;
}

static void
m_track_seq(ArdMedia *m, guint32 ssrc, guint16 seq, gint64 now)
{
	const guint32 *prev_p;
	gint n, i;
	gint added = 0;

	g_mutex_lock(&m->lock);
	m->recv_count++;
	m->last_video_ms = now;

	prev_p = m_ht32_get(m->max_seq, ssrc);
	if (prev_p == NULL) {
		gint32 z = 0;
		gint32 seq32 = (gint32)seq;
		m_ht32_set(m->max_seq, ssrc, m_gint32_copy(&seq32));
		m_ht32_set(m->roc_map, ssrc, m_gint32_copy(&z));
		g_mutex_unlock(&m->lock);
		return;
	}
	{
		guint16 diff = (guint16)(seq - (guint16)(*prev_p));
		GHashTable *nacks = m_ht32_get(m->nack_pending, ssrc);

		if (diff == 0) {
			g_mutex_unlock(&m->lock);
			return;
		}
		if (diff > 0x8000) {
			/* Late retransmit — cancel a pending NACK for it. */
			if (nacks)
				g_hash_table_remove(nacks, (gint *)&seq);
			g_mutex_unlock(&m->lock);
			return;
		}
		if (nacks == NULL) {
			nacks = g_hash_table_new_full(
				g_int_hash, g_int_equal, g_free, NULL);
			m_ht32_set(m->nack_pending, ssrc, nacks);
		}
		/* Reference (_track_seq): range(1, min(diff, 32)) —
		 * NACK only the seqs SKIPPED between prev and this packet; the
		 * just-arrived seq (prev+diff) is present and must not be NACKed.
		 * The old `i <= n` NACKed every in-order packet (diff==1) as
		 * "lost", so every 500 ms TX tick asked the host to retransmit
		 * essentially the whole stream. */
		n = MIN((gint)diff, M_NACK_MAX);
		for (i = 1; i < n; i++) {
			guint16 missed = (guint16)((guint16)(*prev_p) + i);
			if (g_hash_table_add(nacks, m_gint32_copy((gint *)&missed)))
				added++;
		}
		if (seq < (guint16)(*prev_p)) {
			guint32 *rp = m_ht32_get(m->roc_map, ssrc);
			if (rp)
				(*rp)++;
		}
		gint32 seq32b = (gint32)seq;
		m_ht32_set(m->max_seq, ssrc, m_gint32_copy(&seq32b));
	}
	g_mutex_unlock(&m->lock);
	/* Reference: wake the RTCP thread on a real loss (early NACK). */
	if (added)
		m_wake_rtcp(m);
}

static void
m_drop_incomplete_group(ArdMedia *m, guint64 key, const char *reason)
{
	guint32 ssrc = (guint32)(key >> 32);
	gint64 now = m_now_ms();
	GPtrArray *grp = m_ht64_steal(m->pending, key);
	GPtrArray *packets;
	guint32 i, ms_cnt = 0, n_pkts = 0;
	guint16 last_ms = 0;

	m_ht64_remove(m->arrival, key);
	m_ht64_remove(m->repair, key);
	{
		gint64 v = now;
		m_ht64_set(m->flushed, key, m_gint64_copy(&v));
	}
	if (grp == NULL)
		return;
	if ((guintptr)grp < 0x1000)
		ARD_WARN("m_drop_incomplete_group: steal→grp=%p key=0x%llx ssrc=0x%08x (%s)",
			(gpointer)grp, (unsigned long long)key,
			(unsigned)(guint32)(key >> 32), reason);
	n_pkts = grp->len;
	packets = m_sorted_group(grp);
	for (i = 0; i < packets->len; i++) {
		MPkt *p = g_ptr_array_index(packets, i);
		if (p->marker) {
			last_ms = p->seq;
			ms_cnt++;
		}
	}
	g_ptr_array_free(packets, FALSE);
	g_ptr_array_free(grp, TRUE);
	if (ms_cnt) {
		guint32 v = last_ms;
		m_ht32_set(m->marker_map, ssrc, m_gint32_copy(&v));
	} else {
		m_ht32_remove(m->marker_map, ssrc);
	}
	{
		gint mapped = 0;
		g_mutex_lock(&m->lock);
		if (m->have_active && ssrc == m->active_ssrc)
			mapped = 1;
		g_mutex_unlock(&m->lock);
		if (mapped)
			ARD_WARN("RTP AU incomplete (%s; %u packets) — "
				"dropped, re-arming decoder gate",
				reason, n_pkts);
	}
	m_gate_mark_error(m, now);
}

static void
m_flush_group(ArdMedia *m, guint64 key, gint64 now)
{
	guint32 ssrc = (guint32)(key >> 32);
	GPtrArray *grp;
	GPtrArray *packets;
	gint incomplete = 0;
	GPtrArray *nalus = NULL;
	guint32 i;

	if (m->decoder == NULL)
		return;
	grp = m_ht64_steal(m->pending, key);
	m_ht64_remove(m->arrival, key);
	m_ht64_remove(m->repair, key);
	if (grp == NULL)
		return;
	if ((guintptr)grp < 0x1000) {
		/* Hash returned a sentinel/error value, not a real GPtrArray —
		 * freeing it below segfaults. Bail before touching ->len. */
		ARD_WARN("m_flush_group: steal→grp=%p key=0x%llx ssrc=0x%08x (corruption, dropping)",
			(gpointer)grp, (unsigned long long)key,
			(unsigned)(guint32)(key >> 32));
		return;
	}

	{
		gint64 v = now;
		m_ht64_set(m->flushed, key, m_gint64_copy(&v));
	}

	packets = m_sorted_group(grp);

	/* Marker anchor — stamped even for an unmapped SSRC. */
	{
		guint32 ms_cnt = 0;
		guint16 last_ms = 0;
		for (i = 0; i < packets->len; i++) {
			MPkt *p = g_ptr_array_index(packets, i);
			if (p->marker) {
				last_ms = p->seq;
				ms_cnt++;
			}
		}
		if (ms_cnt) {
			guint32 v = last_ms;
			m_ht32_set(m->marker_map, ssrc, m_gint32_copy(&v));
		}
	}
	/* NOTE: `packets` is a view sharing MPkt objects owned by `grp`;
	 * defer g_ptr_array_free(grp, TRUE) until after all `packets` uses. */

	/* SSRC not our active tile — drop (reference: ti is None). */
	{
		gint keep = 0;
		g_mutex_lock(&m->lock);
		keep = !m->have_active || (m->active_ssrc == ssrc);
		g_mutex_unlock(&m->lock);
		if (!keep) {
			g_ptr_array_free(packets, FALSE);
			g_ptr_array_free(grp, TRUE);
			return;
		}
	}

	for (i = 0; i + 1 < packets->len; i++) {
		guint16 a = ((MPkt *)g_ptr_array_index(packets, i))->seq;
		guint16 b = ((MPkt *)g_ptr_array_index(packets, i + 1))->seq;
		if ((guint16)(b - a) > 1) {
			incomplete = 1;
			break;
		}
	}

	/* Reharvest 0x92 config NALs (C v1: always scan; self-healing). */
	m_reharvest_avc(m, packets);

	{
		ArdBuf *bufs = g_new0(ArdBuf, MAX(packets->len, 1));
		for (i = 0; i < packets->len; i++) {
			MPkt *p = g_ptr_array_index(packets, i);
			bufs[i].data = p->payload;
			bufs[i].len = p->len;
		}
		nalus = ard_reassemble_h264(bufs, (gint)packets->len);
		g_free(bufs);
	}
	g_ptr_array_free(packets, FALSE);
	/* `packets` view is done — now the sole owner of the MPkt objects
	 * is `grp`; free it (frees each MPkt via m_mpkt_free). */
	g_ptr_array_free(grp, TRUE);

	if (incomplete || nalus == NULL) {
		if (nalus != NULL)
			g_ptr_array_free(nalus, TRUE);
		return;
	}

	{
		for (i = 0; i < nalus->len; i++) {
			GByteArray *nb = g_ptr_array_index(nalus, i);
			if (nb->len == 0)
				continue;
			if ((nb->data[0] & 0x1F) == 5)
				m_gate_mark_idr(m, m_now_ms());
			if (ard_decoder_feed_nalu(m->decoder, nb->data,
						   nb->len) == 1) {
				const guint8 *bgra;
				int w, h;
				if (ard_decoder_take_frame(m->decoder,
							   &bgra, &w, &h)) {
					m_blit_frame(m, bgra, w, h);
					m_gate_mark_clean(m);
				}
			}
			/* A decoded frame reported decode_error_flags (truncated
			 * slice / bad reference): the decoder froze on the last
			 * good frame — arm the loss-recovery gate so a FIR /
			 * force-all brings a clean IDR. (reference quality_gate.) */
			if (ard_decoder_last_corrupt(m->decoder))
				m_gate_mark_error(m, m_now_ms());
		}
	}
	g_ptr_array_free(nalus, TRUE);
}

static void
m_flush_ready_groups(ArdMedia *m, guint32 ssrc)
{
	for (;;) {
		GArray *keys = m_ordered_keys(m, ssrc);
		guint64 key;
		GPtrArray *grp;

		if (keys->len == 0) {
			g_array_free(keys, TRUE);
			return;
		}
		key = g_array_index(keys, guint64, 0);
		grp = (GPtrArray *)m_ht64_get(m->pending, key);
		if (!m_group_complete(m, key, grp)) {
			if (m_ht64_get(m->repair, key) == NULL) {
				gint64 now = m_now_ms();
				gint64 v = now + M_REPAIR_WAIT_MS;
				m_ht64_set(m->repair, key, m_gint64_copy(&v));
			}
			g_array_free(keys, TRUE);
			return;
		}
		g_array_free(keys, TRUE);
		m_ht64_remove(m->repair, key);
		m_flush_group(m, key, m_now_ms());
	}
}

/* _queue_video_group_packet: queue one packet, then try to unblock. */
static void
m_queue_pkt(ArdMedia *m, guint32 ssrc, guint32 ts, guint16 seq,
		gint marker, const guint8 *payload, gsize len, gint64 now)
{
	guint64 key = ((guint64)ssrc << 32) | ts;
	GPtrArray *grp;
	guint32 i, idx_of_key = 0;
	gint any_marker = 0;
	GArray *ordered;
	gint earlier_block = 0;

	if (m_ht64_get(m->flushed, key) != NULL)
		return;

	grp = (GPtrArray *)m_ht64_get(m->pending, key);
	if (grp == NULL) {
		grp = m_new_group();
		m_ht64_set(m->pending, key, grp);
		REMMINA_PLUGIN_DEBUG("m_queue_pkt: NEW grp=%p key=0x%llx ssrc=0x%08x ts=0x%x seq=%u",
			(gpointer)grp, (unsigned long long)key, (unsigned)ssrc, (unsigned)ts, (unsigned)seq);
	} else {
		REMMINA_PLUGIN_DEBUG("m_queue_pkt: EXIST grp=%p key=0x%llx ssrc=0x%08x ts=0x%x seq=%u len=%u",
			(gpointer)grp, (unsigned long long)key, (unsigned)ssrc, (unsigned)ts, (unsigned)seq, (unsigned)grp->len);
	}
	if (m_ht64_get(m->arrival, key) == NULL) {
		gint64 v = now;
		m_ht64_set(m->arrival, key, m_gint64_copy(&v));
	}

	/* Dedupe by seq; append. */
	{
		gint found = 0;
		for (i = 0; i < grp->len; i++) {
			MPkt *p = g_ptr_array_index(grp, i);
			if (p->seq == seq)
				found = 1;
		}
		if (!found) {
			MPkt *mp = g_new0(MPkt, 1);
			mp->seq = seq;
			mp->marker = marker;
			mp->payload = g_memdup2(payload, len);
			mp->len = len;
			g_ptr_array_add(grp, mp);
		}
	}
	for (i = 0; i < grp->len; i++)
		if (((MPkt *)g_ptr_array_index(grp, i))->marker) {
			any_marker = 1;
			break;
		}
	if (!any_marker)
		return;

	ordered = m_ordered_keys(m, ssrc);
	for (i = 0; i < ordered->len; i++)
		if (g_array_index(ordered, guint64, i) == key) {
			idx_of_key = i;
			break;
		}
	for (i = 0; i < idx_of_key; i++) {
		guint64 other = g_array_index(ordered, guint64, i);
		GPtrArray *og = (GPtrArray *)m_ht64_get(m->pending, other);
		if (!m_group_has_marker(og)) {
			if (m_ht64_get(m->repair, other) == NULL) {
				gint64 v = now + M_REPAIR_WAIT_MS;
				m_ht64_set(m->repair, other, m_gint64_copy(&v));
			}
		}
	}
	for (i = 0; i < idx_of_key; i++) {
		guint64 other = g_array_index(ordered, guint64, i);
		if (m_ht64_get(m->repair, other) != NULL) {
			earlier_block = 1;
			break;
		}
	}
	g_array_free(ordered, TRUE);
	if (earlier_block)
		return;

	if (!m_group_complete(m, key, grp)) {
		if (m_ht64_get(m->repair, key) == NULL) {
			gint64 v = now + M_REPAIR_WAIT_MS;
			m_ht64_set(m->repair, key, m_gint64_copy(&v));
		}
		return;
	}
	m_ht64_remove(m->repair, key);
	m_flush_group(m, key, now);
	m_flush_ready_groups(m, ssrc);
}

static void
m_note_affected(GArray *affected, guint32 ssrc)
{
	guint32 i;
	for (i = 0; i < affected->len; i++)
		if (g_array_index(affected, guint32, i) == ssrc)
			return;
	g_array_append_val(affected, ssrc);
}

/* _evict_stale_groups: 4-step sweep (RX-thread tail, ≥20 ms throttle).
 *
 * IMPORTANT: m_drop_incomplete_group() modifies m->repair, m->arrival,
 * and m->flushed, so we must NOT call it while iterating any of those
 * tables (GLib invalidates the iterator version on modification →
 * "g_hash_table_iter_next: assertion 'ri->version == …' failed").
 * Pattern: collect keys first, then process them after the loop. */
static void
m_evict_stale_groups(ArdMedia *m)
{
	gint64 now = m_now_ms();
	GHashTableIter it;
	gpointer k, v;
	GArray *affected = g_array_new(FALSE, FALSE, sizeof(guint32));
	GArray *to_drop = g_array_new(FALSE, FALSE, sizeof(guint64));
	GArray *to_prune = g_array_new(FALSE, FALSE, sizeof(guint64));
	guint32 i;

	/* 1) repair deadlines expired — collect keys. */
	g_hash_table_iter_init(&it, m->repair);
	while (g_hash_table_iter_next(&it, &k, &v)) {
		guint64 key = *(guint64 *)k;
		if (now >= *(gint64 *)v)
			g_array_append_val(to_drop, key);
	}
	/* 2) arrival TTL (only groups not under repair) — collect keys. */
	g_hash_table_iter_init(&it, m->arrival);
	while (g_hash_table_iter_next(&it, &k, &v)) {
		guint64 key = *(guint64 *)k;
		if (m_ht64_get(m->repair, key) != NULL)
			continue;
		if (now - *(gint64 *)v > M_PENDING_TTL_MS)
			g_array_append_val(to_drop, key);
	}
	/* 3) process collected drops (may modify m->repair/m->arrival/m->flushed). */
	for (i = 0; i < to_drop->len; i++) {
		guint64 key = g_array_index(to_drop, guint64, i);
		m_note_affected(affected, (guint32)(key >> 32));
		m_drop_incomplete_group(m, key, "NACK/reorder timeout");
	}
	g_array_free(to_drop, TRUE);
	/* 4) try to unblock affected SSRCs. */
	for (i = 0; i < affected->len; i++)
		m_flush_ready_groups(m, g_array_index(affected, guint32, i));
	g_array_free(affected, TRUE);
	/* 5) prune the flushed tombstone table — collect then remove. */
	g_hash_table_iter_init(&it, m->flushed);
	while (g_hash_table_iter_next(&it, &k, &v)) {
		if (now - *(gint64 *)v > M_FLUSHED_TTL_MS)
			g_array_append_val(to_prune, *(guint64 *)k);
	}
	for (i = 0; i < to_prune->len; i++) {
		gint64 key = (gint64)g_array_index(to_prune, guint64, i);
		g_hash_table_remove(m->flushed, &key);
	}
	g_array_free(to_prune, TRUE);
}

/* ================================================================== */
/*  Reharvest + FIR + adoption                                         */
/* ================================================================== */

static void
m_sendto_ctrl(ArdMedia *m, const guint8 *buf, gsize len)
{
	struct sockaddr_in dst;
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_addr = m->host4;
	dst.sin_port = htons(m->port_ctrl);
	{
		ssize_t r = sendto(m->udp_ctrl, buf, len, 0,
			(struct sockaddr *)&dst, sizeof(dst));
		if (r < 0) {
			static int snd_fail = 0;
			if (snd_fail++ < 5)
				ARD_WARN("sendto_ctrl: r=%zd errno=%d (%s) fd=%d",
					r, errno, g_strerror(errno), m->udp_ctrl);
		}
	}
}

static void
m_send_fir(ArdMedia *m, gint64 now)
{
	GByteArray *compound, *rr8, *fir, *pli, *legacy;
	gsize out_len = 0;
	guint8 *prot = NULL;
	guint32 target;
	gint have;
	guint8 seq;

	g_mutex_lock(&m->lock);
	if (!m->have_active) {
		g_mutex_unlock(&m->lock);
		return;
	}
	if (m->last_fir_ms > 0 && now - m->last_fir_ms < M_FIR_RATE_MS) {
		g_mutex_unlock(&m->lock);
		return;
	}
	m->last_fir_ms = now;
	target = m->active_ssrc;
	seq = (guint8)(m->tx_tick & 0xFF);
	have = (m->srtcp_tx != NULL && m->udp_ctrl >= 0);
	g_mutex_unlock(&m->lock);

	if (!have)
		return;

	compound = g_byte_array_new();
	rr8 = m_build_rr_empty(ARD_VIDEO_SSRC);
	fir = m_build_fir(ARD_VIDEO_SSRC, target, seq);
	pli = m_build_pli(ARD_VIDEO_SSRC, target);
	legacy = m_build_fir_legacy(target);
	g_byte_array_append(compound, rr8->data, rr8->len);
	g_byte_array_free(rr8, TRUE);
	g_byte_array_append(compound, fir->data, fir->len);
	g_byte_array_free(fir, TRUE);
	g_byte_array_append(compound, pli->data, pli->len);
	g_byte_array_free(pli, TRUE);
	g_byte_array_append(compound, legacy->data, legacy->len);
	g_byte_array_free(legacy, TRUE);

	prot = ard_srtcp_protect(m->srtcp_tx, compound->data,
		compound->len, &out_len);
	g_byte_array_free(compound, TRUE);
	if (prot == NULL)
		return;
	m_sendto_ctrl(m, prot, out_len);
	g_free(prot);
	ARD_LOG("FIR sent (tick %" G_GUINT32_FORMAT ")", m->tx_tick);
}

static void
m_reharvest_avc(ArdMedia *m, GPtrArray *packets)
{
	guint32 i;

	for (i = 0; i < packets->len; i++) {
		MPkt *p = g_ptr_array_index(packets, i);
		GByteArray *sps = NULL, *pps = NULL;
		gint ok;

		if (p->len == 0 || p->payload[0] != ARD_APPLE_CONFIG_MARK)
			continue;
		ok = ard_parse_avc_config(p->payload, p->len, &sps, &pps);
		if (!ok || sps == NULL) {
			ard_bafree(&sps);
			ard_bafree(&pps);
			continue;
		}
		{
			gint same = (m->avc_cfg_sps != NULL &&
				sps->len == m->avc_cfg_sps->len &&
				memcmp(sps->data, m->avc_cfg_sps->data,
					sps->len) == 0);
			if (same) {
				ard_bafree(&sps);
				ard_bafree(&pps);
				continue;
			}
			/* Re-root the decoder on the new config (NULL-safe frees). */
			ard_bafree(&m->avc_sps);
			m->avc_sps = sps;
			sps = NULL;
			ard_bafree(&m->avc_pps);
			m->avc_pps = (pps != NULL) ? pps : g_byte_array_new();
			pps = NULL;
			ard_bafree(&m->avc_cfg_sps);
			m->avc_cfg_sps = g_byte_array_new();
			g_byte_array_append(m->avc_cfg_sps,
				m->avc_sps->data, m->avc_sps->len);
			ard_decoder_set_params(m->decoder,
				m->avc_sps->data, m->avc_sps->len,
				m->avc_pps->data, m->avc_pps->len);
			{
				gint64 now = m_now_ms();
				m_gate_mark_error(m, now);
				m_send_fir(m, now);
			}
			ARD_LOG("AVC config re-rooted: SPS %u B, PPS %u B",
				m->avc_sps->len, m->avc_pps->len);
		}
	}
}

static void
m_adopt_ssrc(ArdMedia *m, guint32 ssrc, gint64 now)
{
	gint adopt = 1;

	g_mutex_lock(&m->lock);
	if (m->have_active && m->active_ssrc == ssrc)
		adopt = 0;
	if (adopt && m->have_active && m->last_publish_ms > 0 &&
	    now - m->last_publish_ms < M_ADOPT_STALL_MS)
		adopt = 0;
	if (adopt && m->video_dec != NULL &&
	    ard_srtp_ssrc_count(m->video_dec, ssrc) < M_ADOPT_MIN_COUNT)
		adopt = 0;
	if (adopt && m_ht32_get(m->blacklist, ssrc) != NULL)
		adopt = 0;
	if (adopt) {
		if (m->have_active)
			m_ht32_add(m->blacklist, m->active_ssrc);
		m->active_ssrc = ssrc;
		m->have_active = 1;
		m->last_publish_ms = now;
	}
	g_mutex_unlock(&m->lock);

	if (!adopt)
		return;
	ARD_LOG("adopted video SSRC 0x%08x", ssrc);
	if (m->avc_sps != NULL && m->avc_pps != NULL)
		ard_decoder_set_params(m->decoder,
			m->avc_sps->data, m->avc_sps->len,
			m->avc_pps->data, m->avc_pps->len);
	m_send_fir(m, now);
}

/* ================================================================== */
/*  Blit (decoder BGRA → session ARGB canvas)                         */
/* ================================================================== */

/* Publish a decoded frame. The pixel copy targets the STAGING canvas
 * (argb_stage) with NO render lock held — the video RX thread must
 * never block on it, or a slow UI paint (on_draw holds it for the whole
 * cairo fill) would stall UDP RX and the kernel would drop the next RTP
 * packets. Only the pointer swap takes buffer_mutex (a few
 * instructions), serialized with on_draw and with the canvas realloc in
 * ard_cb_geometry, which retires the old pair only after s->publishing
 * drains. */
static void
m_blit_frame(ArdMedia *m, const guint8 *bgra, int w, int h)
{
	ArdSession *s = m->s;
	guint8 *stage;
	guint32 tw, th;
	gsize canvas;

	if (w <= 0 || h <= 0)
		return;
	/* Flag + staging-pointer read under the render lock, so they are
	 * ATOMIC with ard_cb_geometry's check-and-free: that callback retires
	 * the old (argb, surface) pair while holding this same (non-recursive)
	 * lock, spinning until s->publishing drains. Reading argb_stage and
	 * setting the flag lock-free (the old code) let a canvas realloc pass
	 * its publishing==0 check, free the buffer, and have this thread
	 * memcpy into freed/NULL memory (a 0x451 resize = the random crash).
	 * Holding the lock here is safe: the copy itself stays lock-free
	 * below, and the flag is cleared before the lock is re-taken, so the
	 * geometry spin and this thread cannot deadlock. Snapshot the canvas
	 * dimensions under the same lock — the 0x451 handler updates
	 * s->server_w/h before the geometry callback, so a lock-free read
	 * could mix a new size with the old buffer. */
	pthread_mutex_lock(&s->buffer_mutex);
	if (s->argb_stage == NULL) {
		pthread_mutex_unlock(&s->buffer_mutex);
		return;
	}
	g_atomic_int_set(&s->publishing, 1);
	stage = s->argb_stage;
	tw = s->server_w;
	th = s->server_h;
	pthread_mutex_unlock(&s->buffer_mutex);

	canvas = (gsize)tw * (gsize)th * 4;

	if ((guint32)w == tw && (guint32)h == th) {
		memcpy(stage, bgra, canvas);
	} else {
		if (m->sws_ctx == NULL || m->sws_w != w || m->sws_h != h) {
			if (m->sws_ctx != NULL)
				sws_freeContext(m->sws_ctx);
			m->sws_ctx = sws_getContext(w, h, AV_PIX_FMT_BGRA,
				tw, th, AV_PIX_FMT_BGRA,
				SWS_BICUBIC, NULL, NULL, NULL);
			m->sws_w = w;
			m->sws_h = h;
		}
		if (m->sws_ctx == NULL) {
			g_atomic_int_set(&s->publishing, 0);
			return;
		}
		if (m->scale_buf == NULL || m->scale_len < canvas) {
			g_free(m->scale_buf);
			m->scale_len = canvas;
			m->scale_buf = g_malloc(m->scale_len);
		}
		{
			const guint8 *src[1] = { bgra };
			guint8 *dst[1] = { m->scale_buf };
			int src_stride[1] = { w * 4 };
			int dst_stride[1] = { (int)tw * 4 };
			sws_scale(m->sws_ctx, src, src_stride, 0, h, dst,
				dst_stride);
		}
		memcpy(stage, m->scale_buf, canvas);
	}
	/* Copy done. Clear the flag BEFORE taking the render lock: the
	 * canvas realloc holds that lock and spins on this flag, so this
	 * ordering is what keeps the two from deadlocking. */
	g_atomic_int_set(&s->publishing, 0);

	pthread_mutex_lock(&s->buffer_mutex);
	if (s->argb_stage == stage) {
		/* Nobody retired the staging canvas under us — publish by
		 * swapping the (argb, surface) pair. */
		guint8 *ta = s->argb;
		cairo_surface_t *ts = s->surface;
		s->argb = stage;
		s->surface = s->surface_stage;
		s->argb_stage = ta;
		s->surface_stage = ts;
		if (s->surface != NULL)
			cairo_surface_mark_dirty(s->surface);
		s->dirty = 1;
	}
	pthread_mutex_unlock(&s->buffer_mutex);
}

/* ================================================================== */
/*  TX path: heartbeat, RR, NACK, FIR (TX group)                      */
/* ================================================================== */

static void
m_send_heartbeat(ArdMedia *m)
{
	const guint8 payload[4] = { 0x00, 0x68, 0x34, 0x00 };
	gsize out_len = 0;
	guint8 *pkt;

	if (m->audio_enc == NULL || m->udp_ctrl < 0)
		return;
	pkt = ard_srtp_encrypt(m->audio_enc, payload, 4, 101, 0, &out_len);
	if (pkt == NULL) {
		static int hb_enc_null = 0;
		if (hb_enc_null++ < 3)
			ARD_WARN("hb: ard_srtp_encrypt NULL (enc=%p udp_ctrl=%d)",
				(void *)m->audio_enc, m->udp_ctrl);
		return;
	}
	{
		static int hb_n = 0;
		if (++hb_n == 1)
			ARD_LOG("hb: FIRST heartbeat sent len=%zu (akv key, ssrc=%u)",
				out_len,
				m->s->audio_playback ?
				ARD_AUDIO_SSRC_ON : ARD_AUDIO_SSRC_MUTED);
	}
	m_sendto_ctrl(m, pkt, out_len);
	g_free(pkt);
}

static void
m_send_rr(ArdMedia *m)
{
	guint32 sender = ARD_VIDEO_SSRC;
	GByteArray *rr;
	gsize out_len = 0;
	guint8 *prot;

	{
		m_rr_block blocks[31];
		guint n = 0;
		gint have = 0;
		gint64 now = m_now_ms();

		g_mutex_lock(&m->lock);
		have = m->have_active;
		/* Report on EVERY source we have seen (reference
		 * _send_rr_and_maybe_sr iterates _ssrc_to_tile), not just the
		 * active SSRC. The max_seq table is keyed per-SSRC, so its keys
		 * are the known sources. LSR/DLSR are only meaningful for the
		 * block matching the last SR. */
		if (have) {
			GHashTableIter it;
			gpointer k, v;
			g_hash_table_iter_init(&it, m->max_seq);
			while (g_hash_table_iter_next(&it, &k, &v) && n < 31) {
				guint32 ssrc = *(guint32 *)k;
				const guint32 *pseq = m_ht32_get(m->max_seq, ssrc);
				const guint32 *proc = m_ht32_get(m->roc_map, ssrc);
				blocks[n].ssrc = ssrc;
				blocks[n].max_seq = pseq ? *pseq : 0;
				blocks[n].roc = proc ? *proc : 0;
				blocks[n].lsr = 0;
				blocks[n].dlsr = 0;
				if (m->have_sr && m->sr_ssrc == ssrc) {
					blocks[n].lsr = m->sr_lsr;
					blocks[n].dlsr = (guint32)((gint64)
						(now - m->sr_arrival_ms) *
						65536 / 1000);
				}
				n++;
			}
		}
		g_mutex_unlock(&m->lock);

		rr = m_build_rr_multi(sender, blocks, n);
	}
	if ((m->tx_tick % 10) == 0) {
		GByteArray *sr = m_build_empty_sr(sender);
		GByteArray *out = g_byte_array_new();
		g_byte_array_append(out, sr->data, sr->len);
		g_byte_array_free(sr, TRUE);
		g_byte_array_append(out, rr->data, rr->len);
		g_byte_array_free(rr, TRUE);
		rr = out;
	}
	prot = ard_srtcp_protect(m->srtcp_tx, rr->data, rr->len, &out_len);
	g_byte_array_free(rr, TRUE);
	if (prot == NULL)
		return;
	m_sendto_ctrl(m, prot, out_len);
	g_free(prot);
}

static void
m_drain_nack(ArdMedia *m)
{
	guint32 ssrcs[16];
	guint32 nssrc = 0, i;

	if (m->srtcp_tx == NULL)
		return;

	g_mutex_lock(&m->lock);
	{
		GHashTableIter it;
		gpointer k, v;
		g_hash_table_iter_init(&it, m->nack_pending);
		while (g_hash_table_iter_next(&it, &k, &v) && nssrc < 16)
			ssrcs[nssrc++] = *(guint32 *)k;
	}
	g_mutex_unlock(&m->lock);

	for (i = 0; i < nssrc; i++) {
		guint32 ssrc = ssrcs[i];
		GHashTable *seqs = NULL;
		GArray *arr;
		GByteArray *nack = NULL, *compound, *rr8;
		gsize out_len = 0;
		guint8 *prot;
		GHashTableIter sit;
		gpointer sk, sv;

		g_mutex_lock(&m->lock);
		seqs = m_ht32_steal(m->nack_pending, ssrc);
		g_mutex_unlock(&m->lock);
		if (seqs == NULL)
			continue;
		if ((guintptr)seqs < 0x1000) {
			/* Sentinel/error value, not a real GHashTable — iterating it
			 * segfaults (see m_flush_group's matching guard). Drop it. */
			ARD_WARN("m_drain_nack: steal→seqs=%p ssrc=0x%08x "
				"(corruption, dropping)", (gpointer)seqs,
				(unsigned)ssrc);
			continue;
		}

		guint16 first_seq = 0, last_seq = 0;
		guint16 nseqs = 0;

		arr = g_array_new(FALSE, FALSE, sizeof(guint16));
		g_hash_table_iter_init(&sit, seqs);
		while (g_hash_table_iter_next(&sit, &sk, &sv)) {
			guint16 k = *(guint16 *)sk;	/* key is a guint16 by value */
			if (nseqs == 0)
				first_seq = k;
			last_seq = k;
			nseqs++;
			g_array_append_val(arr, k);
		}
		g_hash_table_destroy(seqs);
		if (arr->len == 0) {
			g_array_free(arr, TRUE);
			continue;
		}
		ARD_LOG("nack: sending %u seqs ssrc=0x%08x (first=0x%04x "
			"last=0x%04x)", (unsigned)nseqs, (unsigned)ssrc,
			(unsigned)first_seq, (unsigned)last_seq);
		nack = m_build_nack(ARD_VIDEO_SSRC, ssrc,
			(const guint16 *)arr->data, arr->len);
		g_array_free(arr, TRUE);
		if (nack == NULL)
			continue;

		compound = g_byte_array_new();
		rr8 = m_build_rr_empty(ARD_VIDEO_SSRC);
		g_byte_array_append(compound, rr8->data, rr8->len);
		g_byte_array_free(rr8, TRUE);
		g_byte_array_append(compound, nack->data, nack->len);
		g_byte_array_free(nack, TRUE);

		prot = ard_srtcp_protect(m->srtcp_tx, compound->data,
			compound->len, &out_len);
		g_byte_array_free(compound, TRUE);
		if (prot == NULL)
			continue;
		m_sendto_ctrl(m, prot, out_len);
		g_free(prot);
	}
}

static void
m_drain_fir(ArdMedia *m)
{
	gint64 now = m_now_ms();
	gint gate_armed = 0, quiet = 0, forceall_due = 0;

	g_mutex_lock(&m->lock);
	gate_armed = m->gate_armed;

	/* (a) One-shot force-all escalation (reference _dpb_forceall_pending):
	 * armed by m_gate_mark_error on a confirmed DPB break and EXEMPT from the
	 * idle guard below (it can break a silent Apple encoder). Fires 2.5 s after
	 * the last error if the gate is still armed — i.e. the stream went quiet
	 * without an IDR recovering it — then disarms. Single-tile ARD force-all
	 * (request_fir(None)) is payload-identical to the per-tile FIR, so the
	 * send is m_send_fir(). */
	if (m->forceall_armed_ms > 0) {
		if (!gate_armed)
			m->forceall_armed_ms = 0;	/* recovered → disarm */
		else if (now - m->forceall_armed_ms >= M_DPB_FORCEALL_STALL_MS) {
			m->forceall_armed_ms = 0;	/* one-shot: fire + disarm */
			forceall_due = 1;
		}
	}

	/* (b) Apple-idle guard (reference M_FIR_IDLE_GUARD_MS): the encoder goes
	 * silent on a static screen, so a per-tile FIR has nothing to act on —
	 * skip it and KEEP the gate armed for the next packet. (The one removed
	 * earlier was inverted: it suppressed FIR exactly when we needed it;
	 * this one only fires while a packet actually arrived recently.) */
	if (!forceall_due && gate_armed && m->have_active && m->last_video_ms > 0)
		quiet = (now - m->last_video_ms) >= M_FIR_IDLE_GUARD_MS;
	g_mutex_unlock(&m->lock);

	if (forceall_due) {
		ARD_LOG("FIR: force-all escalation (one-shot, idle-exempt) — gate still armed, forcing fresh IDR");
		m_send_fir(m, now);
		return;
	}
	if (quiet)
		return;	/* Apple idle: keep gate armed, re-arm on the next packet */

	/* Reference : re-emit FIR on the
	 * re-arm cadence as long as a keyframe is still required. The gate
	 * (m_gate_consume_fir) owns the re-arm cooldown. */
	if (m_gate_consume_fir(m, now))
		m_send_fir(m, now);
}

/* ================================================================== */
/*  RX path: video drain, ctrl drain                                   */
/* ================================================================== */

/* vfd is the caller's CACHED video fd: the socket may be closed (and
 * m->udp_video set to -1) by ard_media_stop between our select and the
 * re-reads here — using the cached value keeps every fd_set/select/recv
 * in this loop consistent (a re-read of -1 aborts in glibc's FORTIFY
 * __fdelt_chk inside select()). */
static void
m_rx_video_drain(ArdMedia *m, int vfd)
{
	guint8 buf[65536];

	for (;;) {
		if (m->quit)
			break;
		/* Enforce the 75 ms repair deadline WHILE the socket is busy: during
		 * continuous motion this drain never hits its 20 ms idle break, so
		 * m_rx_evict (only called after it returns) would be starved and an
		 * incomplete group would sit unresolved, holding every later frame
		 * behind it (m_queue_pkt). m_rx_evict is throttled (20 ms), so this
		 * is cheap. (reference: run eviction inside the drain loop.) */
		m_rx_evict(m);
		/* Non-blocking drain (same rationale as m_rx_ctrl_drain). */
		fd_set rfds;
		struct timeval tv = { 0, 20000 }; /* 20 ms */
		FD_ZERO(&rfds);
		FD_SET(vfd, &rfds);
		if (select(vfd + 1, &rfds, NULL, NULL, &tv) <= 0)
			break;
		ssize_t n = recv(vfd, buf, sizeof(buf), 0);
		const guint8 *hdr = NULL; guint8 *payload = NULL;
		gsize hdr_len = 0, payload_len = 0;
		gint dec_ok;
		gint64 now = m_now_ms();

		if (n <= 0)
			break;
		if (m->video_dec == NULL)
			continue;
		dec_ok = ard_srtp_decrypt(m->video_dec, buf, (gsize)n, &hdr,
			&hdr_len, &payload, &payload_len);
		if (!dec_ok || hdr == NULL || payload == NULL) {
			if (payload != NULL)
				g_free((guint8 *)payload);
			continue;
		}
		{
			guint16 seq = (guint16)((hdr[2] << 8) | hdr[3]);
			guint32 ts = m_get32(hdr + 4);
			guint32 ssrc = m_get32(hdr + 8);
			gint marker = (hdr[1] & 0x80) != 0;

			m_track_seq(m, ssrc, seq, now);
			m_adopt_ssrc(m, ssrc, now);
			m_queue_pkt(m, ssrc, ts, seq, marker,
				payload, payload_len, now);
		}
		g_free((guint8 *)payload);
	}
}

/* cfd is the caller's CACHED ctrl fd (same rationale as
 * m_rx_video_drain: never re-read m->udp_ctrl after a blocking call —
 * stop() may have closed it and set the field to -1). */
static void
m_rx_ctrl_drain(ArdMedia *m, int cfd)
{
	guint8 buf[65536];
	/* Diagnostics (single-threaded: only the RTCP thread calls this):
	 * what actually arrives on the control socket — PT distribution +
	 * decrypt-failure counts.  Answers "does the Mac send audio at all?". */
	static guint32 n_total, n_audio, n_srtcp, n_other;
	static guint32 n_audfail, n_srtcpf;

	/* Time-box the whole drain to a few ms.  With audio enabled, PT=101
	 * arrives ~100 pps (every 10 ms < the old 20 ms "quiet" timeout), so
	 * "drain until 20 ms quiet" barely returns and the RTCP tick block
	 * (heartbeat/RR/NACK/FIR) is starved — video retransmit and keyframe
	 * requests are delayed (the green-frame / video-lag regression with
	 * audio on).  Leftover packets stay in the socket for the next pass.
	 * The short select also keeps us from hanging in recv() after the
	 * socket is closed from the teardown thread. */
	gint64 start = g_get_monotonic_time();
	gint64 deadline = start + 4000;	/* 4 ms budget */

	for (;;) {
		if (m->quit)
			break;
		if (g_get_monotonic_time() > deadline)
			break;

		fd_set rfds;
		struct timeval tv = { 0, 1000 };	/* 1 ms inner select */
		FD_ZERO(&rfds);
		FD_SET(cfd, &rfds);
		if (select(cfd + 1, &rfds, NULL, NULL, &tv) <= 0)
			break;
		ssize_t n = recv(cfd, buf, sizeof(buf), 0);

		if (n < 2)
			break;
		n_total++;
		{
			guint8 pt = buf[1] & 0x7F;
			if (n_total <= 5)
				ARD_LOG("ctrl[diag] pkt#%u: pt=%u len=%zu ssrc=0x%08x",
					n_total, pt, (gsize)n,
					n >= 12 ?
					(guint32)((guint32)buf[8] << 24 |
						(guint32)buf[9] << 16 |
						(guint32)buf[10] << 8 |
						(guint32)buf[11]) : 0);
			if (n_total % 200 == 0)
				ARD_LOG("ctrl[diag] total=%u audio=%u srtcp=%u other=%u audfail=%u srtcpf=%u",
					n_total, n_audio, n_srtcp, n_other,
					n_audfail, n_srtcpf);
			/* Audio RTP (PT=101, RTCP-muxed on the control socket) —
			 * reference _handle_audio_rtp: SRTP-unprotect with the
			 * AUDIO RX key (aks), hand the raw AAC-ELD AU to the
			 * audio pipeline.  Without audio_playback (or before
			 * key setup) it is simply dropped, as before. */
			if (pt == 101) {
				n_audio++;
				if (m->audio != NULL && m->audio_dec != NULL) {
					guint8 *plain = NULL;
					gsize plain_len = 0;
					if (ard_srtp_decrypt(m->audio_dec, buf, (gsize)n,
						    NULL, NULL,
						    &plain, &plain_len)
					    && plain != NULL) {
						ard_audio_feed(m->audio,
							plain, plain_len);
					} else {
						if (n_audfail < 3)
							ARD_LOG("ctrl[diag] pt=101 decrypt fail #%u (len=%zu)",
								n_audfail + 1, (gsize)n);
						n_audfail++;
					}
					g_free(plain);
				}
				continue;
			}
			/* Documented deviation: 64..95 = SRTCP (working
			 * drain heuristic). */
			if (pt < 64 || pt > 95) {
				n_other++;
				continue;
			}
			n_srtcp++;
			if (m->srtcp_rx == NULL)
				continue;
			{
				guint8 *out = NULL;
				gsize out_len = 0;
				if (ard_srtcp_unprotect(m->srtcp_rx, buf,
					(gsize)n, &out, &out_len)) {
					guint32 ssrc = 0, lsr = 0;
					if (m_parse_sr_arrivals(out, out_len,
						&ssrc, &lsr)) {
						gint64 now = m_now_ms();
						g_mutex_lock(&m->lock);
						m->have_sr = 1;
						m->sr_ssrc = ssrc;
						m->sr_lsr = lsr;
						m->sr_arrival_ms = now;
						g_mutex_unlock(&m->lock);
						ARD_LOG("SR captured: ssrc "
							"0x%08x"
							" lsr 0x%08x",
							ssrc, lsr);
					}
					g_free(out);
				} else {
					if (n_srtcpf < 3)
						ARD_LOG("ctrl[diag] srtcp unprotect fail #%u (len=%zu pt=%u)",
							n_srtcpf + 1, (gsize)n, pt);
					n_srtcpf++;
				}
			}
		}
	}
}

/* ================================================================== */
/*  Threads: punch, RX, TX                                             */
/* ================================================================== */

static void *
m_punch_thread(void *arg)
{
	ArdMedia *m = arg;
	guint8 z = 0x00;

	while (m->punch_quit == 0) {
		struct sockaddr_in dst;
		memset(&dst, 0, sizeof(dst));
		dst.sin_family = AF_INET;
		dst.sin_addr = m->host4;
		if (m->udp_video >= 0) {
			dst.sin_port = htons(m->port_video);
			sendto(m->udp_video, &z, 1, 0,
				(struct sockaddr *)&dst, sizeof(dst));
		}
		if (m->udp_ctrl >= 0) {
			dst.sin_port = htons(m->port_ctrl);
			sendto(m->udp_ctrl, &z, 1, 0,
				(struct sockaddr *)&dst, sizeof(dst));
		}
		g_usleep((gulong)M_PUNCH_PERIOD_MS * 1000);

	}
	return NULL;
}

static void
m_rx_evict(ArdMedia *m)
{
	if (m_now_ms() - m->last_evict_ms >= M_EVICT_THROTTLE_MS) {
		m->last_evict_ms = m_now_ms();
		m_evict_stale_groups(m);
	}
}

/* Video RX thread: owns udp_video ONLY — recv, SRTCP-decrypt, AU
 * reassembly, decode, publish. The ctrl socket (SRTCP RX + TX) lives on
 * the RTCP thread, so this path never touches RTCP state and the
 * RTCP thread's sends never wait on the video path. */
static void *
m_rx_thread(void *arg)
{
	ArdMedia *m = arg;

	while (m->quit == 0) {
		fd_set rfds;
		struct timeval tv = { 1, 0 };
		int rc, vfd;

		/* Cache the fd ONCE and use that value for the whole
		 * select/FD_ISSET/drain sequence. ard_media_stop (another
		 * thread) closes the socket and sets m->udp_video = -1;
		 * if we re-read the field after select() returns, the
		 * FORTIFY __fdelt_chk inside select()/FD_ISSET aborts on
		 * the negative fd ("bit out of range ... on fd_set"). */
		vfd = m->udp_video;
		if (vfd < 0)
			break;
		FD_ZERO(&rfds);
		FD_SET(vfd, &rfds);
		rc = select(vfd + 1, &rfds, NULL, NULL, &tv);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (rc == 0) {
			m_rx_evict(m);
			continue;
		}
		if (m->quit || m->udp_video != vfd)
			break;	/* closed under us — exit via the loop test */
		if (FD_ISSET(vfd, &rfds))
			m_rx_video_drain(m, vfd);
		m_rx_evict(m);
	}
	return NULL;
}

/* RTCP thread: owns the ctrl socket in BOTH directions — SRTCP RX
 * (SRTCP unprotect + SR arrival parse, m_rx_ctrl_drain) and SRTCP TX
 * (pt=101 heartbeat, RR, NACK, FIR). Consolidating both onto one thread
 * (reference: the ctrl socket has its own reader+writer tasks) keeps the
 * video RX thread free of RTCP state and leaves every SRTP context
 * (srtcp_rx / srtcp_tx / audio_enc) to this thread — the adopt/reharvest
 * paths that still call m_send_fir from the video thread go through the
 * internally locked ard_srtcp_protect, so no cipher lock is shared. */
static void *
m_rtcp_thread(void *arg)
{
	ArdMedia *m = arg;

	while (m->quit == 0) {
		fd_set rfds;
		int maxfd;
		struct timeval tv = { 0, 500000 };
		gchar tmp[64];
		int sret, wfd, cfd;

		/* Snapshot the fds ONCE (same TOCTOU as m_rx_thread: stop()
		 * sets m->udp_video/m->udp_ctrl = -1 and closes them; a
		 * re-read after select() would feed -1 into select()/
		 * FD_ISSET's FORTIFY __fdelt_chk → abort). */
		wfd = m->wake_pipe[0];
		cfd = m->udp_ctrl;
		if (wfd < 0)
			break;	/* pipe create failed in prepare — nothing to do */
		FD_ZERO(&rfds);
		maxfd = wfd;
		FD_SET(wfd, &rfds);
		if (cfd >= 0) {
			FD_SET(cfd, &rfds);
			if (cfd > maxfd)
				maxfd = cfd;
		}
		sret = select(maxfd + 1, &rfds, NULL, NULL, &tv);
		gboolean wake_fired = (sret > 0) && FD_ISSET(wfd, &rfds);
		if (sret > 0) {
			/* wake_pipe[0] is non-blocking (see prepare): the drain
			 * loop exits on EAGAIN, it never parks the thread. */
			if (FD_ISSET(wfd, &rfds))
				while (read(wfd, tmp, sizeof(tmp)) > 0)
					;
			if (cfd >= 0 && FD_ISSET(cfd, &rfds))
				m_rx_ctrl_drain(m, cfd);
		}
		if (m->quit)
			break;
		/* Throttle the tick to 2/s (500 ms). With audio on, every incoming
		 * AU wakes select and the ~4 ms drain returns fast, so the tick
		 * used to run once per packet: ~100 heartbeats, ~100 RRs and ~10
		 * SRs a second (reference: 2 a second). Fire early only when the
		 * wake pipe fired (teardown / manual wake). */
		{
			gint64 now = m_now_ms();
			if (!wake_fired && m->last_tick_ms > 0 &&
			    now - m->last_tick_ms < 500)
				continue;
			m->last_tick_ms = now;
		}
		/* Tick (reference order: heartbeat, RR, NACK, [stall->FIR
		 * arm], FIR). */
		m->tx_tick++;
		m_send_heartbeat(m);
		m_send_rr(m);
		m_drain_nack(m);
		/* Layout-change FIR (reference _needs_post_layout_fir → request_fir):
		 * a 0x451 geometry change stops the server's encoder until we both
		 * re-offer the 0x1c (done in the 0x451 handler) and request a key
		 * frame.  Force a single FIR here, bypassing the rate-limit so a
		 * recent FIR can't suppress the one the new canvas needs. */
		if (m->s != NULL && m->s->pending_layout_fir) {
			m->s->pending_layout_fir = 0;
			g_mutex_lock(&m->lock);
			m->last_fir_ms = 0;	/* bypass m_send_fir's rate-limit */
			g_mutex_unlock(&m->lock);
			m_send_fir(m, m_now_ms());
			ARD_LOG("post-layout: keyframe FIR sent (canvas re-arm)");
		}
		{
			gint64 silent_ms = 0;
			gint64 now = m_now_ms();
			gint gate_was_armed = 0;

			g_mutex_lock(&m->lock);
			if (m->have_active && m->last_video_ms > 0)
				silent_ms = now - m->last_video_ms;
			gate_was_armed = m->gate_armed;
			g_mutex_unlock(&m->lock);

			/* Stall recovery (reference _check_stall -> FIR
			 * storm at 3 s): when the Mac stops sending RTP
			 * cleanly (no loss, no decode error) our loss-based
			 * FIR gate never arms, so the video stays black.
			 * Arm the gate on sustained silence so m_drain_fir
			 * re-arms the Mac's sender. Disarms automatically
			 * once an IDR lands (m_gate_mark_clean). */
			if (silent_ms >= 3000 && !gate_was_armed) {
				if (now - m->last_stall_arm_ms >= 3000) {
					m->last_stall_arm_ms = now;
					ARD_LOG("stall: silent %" G_GINT64_FORMAT
						" s -> arming FIR recovery",
						silent_ms / 1000);
				}
				m_gate_mark_error(m, now);
			} else if (silent_ms >= 5000 &&
			   now - m->last_stall_log_ms >= 5000) {
				m->last_stall_log_ms = now;
				ARD_LOG("stall: video silent for %"
					G_GINT64_FORMAT " s (tx_tick=%u)",
					silent_ms / 1000, m->tx_tick);
			}
		}
		m_drain_fir(m);
		/* No keepalive here: the 1x1 0x03 poll (reference
		 * _maybe_poll_cursor) is sent from the worker's rx_step at
		 * 2/s — adding one here doubled it to 4/s. */

	}
	return NULL;
}

/* ARD_MOUSE_JIGGLE=1: send a pointer-move to the Mac every 2 s (coords
 * alternate). Test harness for the "Mac ends idle login-screen sessions"
 * hypothesis: if the ~30 s blackout disappears with real input flowing,
 * the Mac-side idle policy is the killer, not our keepalives. */
static void *
m_jiggle_thread(void *arg)
{
	ArdMedia *m = (ArdMedia *)arg;
	ArdSession *s = m->s;
	int flip = 0, n = 0;

	ARD_LOG("jiggle: thread started (ARD_MOUSE_JIGGLE)");
	while (m->jiggle_quit == 0) {
		g_usleep(2000000);
		if (m->jiggle_quit)
			break;
		if (s->cipher_active && s->have_cipher) {
			guint16 x = flip ? 412 : 398;
			guint16 y = flip ? 305 : 295;
			ard_send_pointer(s, 0, x, y);
			n++;
			ARD_LOG("jiggle: #%d pointer → %d,%d", n, x, y);
		} else {
			ARD_LOG("jiggle: skip (cipher_active=%d have_cipher=%d)",
				(int)s->cipher_active, (int)s->have_cipher);
		}
		flip = !flip;
	}
	ARD_LOG("jiggle: thread done (%d sends)", n);
	return NULL;
}

static void
m_wake_rtcp(ArdMedia *m)
{
	if (m->wake_pipe[1] >= 0) {
		guint8 z = 1;
		(void)write(m->wake_pipe[1], &z, 1);
	}
}

/* ================================================================== */
/*  Initial burst                                                     */
/* ================================================================== */

static gint
m_burst(ArdMedia *m)
{
	/* 1 = OK, 0 = starved (reason/pkts set), -1 = transport error. */
	GPtrArray *pkts =
		g_ptr_array_new_with_free_func((GDestroyNotify)m_rpkt_free);
	GPtrArray *tile_nalus = NULL;
	GByteArray *sps = NULL, *pps = NULL;
	gint64 now = m_now_ms();
	guint32 i;

	m->had_burst_idr = 0;
	m->last_publish_ms = 0;

	gint bf_conf = 0, bf_mark = 0;	/* first-frame-ready flags (step 1) */

	/* 1) Drain the video socket up to M_BURST_DRAIN_MS; early-exit on
	 *    50 ms silence once at least one packet arrived, AND (new) as
	 *    soon as the first decodable frame is present — the SPS/PPS
	 *    config packet plus a marker (end-of-frame) packet. The Apple
	 *    client paints within ~2 s; waiting for the whole 4 s backlog
	 *    (196 frames we then all decode) is pure startup latency. The
	 *    remaining backlog stays in the UDP socket and the steady-state
	 *    RX thread (spawned right after m_burst) drains it live. */
	{
		gint64 deadline = now + M_BURST_DRAIN_MS;
		gint64 last_recv = 0;
		struct timeval tv = { 0, 50000 };
		int fd = m->udp_video;

		if (fd >= 0)
			setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		while (fd >= 0 && m->quit == 0 && m_now_ms() < deadline &&
		       !(bf_conf && bf_mark)) {
			guint8 tmp[65536];
			ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
			if (n > 0) {
				RPKT *r = g_new0(RPKT, 1);
				r->data = g_memdup2(tmp, (gsize)n);
				r->len = (gsize)n;
				g_ptr_array_add(pkts, r);
				last_recv = m_now_ms();
				if (!(bf_conf && bf_mark) &&
				    m->video_dec != NULL) {
					/* Per-packet first-frame-ready
					 * probe. ard_srtp_decrypt is
					 * idempotent (ROC derived from
					 * the packet's own seq), so the
					 * later scan re-decrypting the
					 * same packet is safe. */
					const guint8 *ph = NULL;
					guint8 *pp = NULL;
					gsize phl = 0, ppl = 0;
					if (ard_srtp_decrypt(m->video_dec,
							tmp, (gsize)n,
							&ph, &phl,
							&pp, &ppl)) {
						if (pp != NULL && ppl > 0 &&
						    pp[0] == ARD_APPLE_CONFIG_MARK)
							bf_conf = 1;
						if (ph != NULL && (ph[1] & 0x80))
							bf_mark = 1;
						if (pp != NULL)
							g_free(pp);
					}
				}
			} else if (n == 0 ||
				   (errno != EAGAIN && errno != EWOULDBLOCK)) {
				break;
			} else if (pkts->len >= 1 &&
				   m_now_ms() - last_recv >= 50) {
				break;
			}
		}
		if (bf_conf && bf_mark)
			ARD_LOG("burst: first-frame ready at %u pkts — "
				"early drain exit", (unsigned)pkts->len);
	}

	/* 2) Starved wait + settle — skipped when the first-frame-ready
	 *    early-exit fired (the backlog already covers a full frame). */
	if (pkts->len < M_BURST_MIN_PKTS && !(bf_conf && bf_mark))
		g_usleep((gulong)M_BURST_WAIT_MS * 1000);
	if (!(bf_conf && bf_mark))
		g_usleep((gulong)M_BURST_SETTLE_MS * 1000);

	ARD_LOG("burst: drained %u packets", (unsigned)pkts->len);

	/* 3) Scan: group by (ssrc, ts); AVC config + reassemble. */
	{
		GHashTable *groups = g_hash_table_new_full(
			g_int64_hash, g_int64_equal, g_free, m_group_free);
		GArray *pending_keys =
			g_array_new(FALSE, FALSE, sizeof(guint64));
		guint32 primary;
		guint dec_ok_n = 0, dec_fail_n = 0, first_payload_logs = 0;

		/* Unconditional: raw header of packet 0 (pre-decrypt). */
		if (pkts->len > 0) {
			const RPKT *r0 = g_ptr_array_index(pkts, 0);
			char hx[128]; gint off = 0;
			for (int q = 0; q < 12 && q < (int)r0->len; q++)
				off += g_snprintf(hx + off, sizeof(hx) - off,
					"%02x ", r0->data[q]);

		}

		for (i = 0; i < pkts->len; i++) {
			const RPKT *r = g_ptr_array_index(pkts, i);
			const guint8 *hdr = NULL; guint8 *payload = NULL;
			gsize hdr_len = 0, payload_len = 0;
			gint dec_ok;

			if (m->video_dec == NULL)
				break;
			dec_ok = ard_srtp_decrypt(m->video_dec, r->data,
				r->len, &hdr, &hdr_len, &payload, &payload_len);
			if (!dec_ok || hdr == NULL || payload == NULL) {
				if (payload != NULL)
					g_free((guint8 *)payload);
				dec_fail_n++;
				if (dec_fail_n == 1) {
					char hx[128]; gint off = 0;
					for (int q = 0; q < 12 && q < (int)r->len; q++)
						off += g_snprintf(hx + off,
							sizeof(hx) - off, "%02x ",
							r->data[q]);
					ARD_WARN("burst: first decrypt FAIL (i=%u len=%u) hdr=[%s] — skipped (foreign ssrc/seq)",
						(unsigned)i, (unsigned)r->len, hx);
				}
				continue;
			}
			dec_ok_n++;
			if (first_payload_logs < 8) {
				char hx[128]; gint off = 0;
				int q;
				for (q = 0; q < 16 && q < (int)payload_len; q++)
					off += g_snprintf(hx + off,
						sizeof(hx) - off, "%02x ",
						payload[q]);

				first_payload_logs++;
			}
			if (payload_len >= 8 && payload[0] == ARD_APPLE_CONFIG_MARK) {
				char cfx[768]; gint coff = 0; int q;
				for (q = 0; q < (int)payload_len && q < 480; q++) {
					coff += g_snprintf(cfx + coff, sizeof(cfx) - coff,
						"%02x", (int)payload[q]);
					if (q + 1 < (int)payload_len && q + 1 < 480)
						coff += g_snprintf(cfx + coff, sizeof(cfx) - coff,
							((q & 15) == 15) ? "\n  " : " ");
				}
				ARD_LOG("burst: CONFIG(%u bytes):\n  %s",
					(unsigned)payload_len, cfx);
			}
			{
				guint16 seq = (guint16)((hdr[2] << 8) | hdr[3]);
				guint32 ts = m_get32(hdr + 4);
				guint32 ssrc = m_get32(hdr + 8);
				gint marker = (hdr[1] & 0x80) != 0;
				guint64 key = ((guint64)ssrc << 32) | ts;
				GPtrArray *grp;

				grp = (GPtrArray *)m_ht64_get(groups, key);
				if (grp == NULL) {
					grp = m_new_group();
					m_ht64_set(groups, key, grp);
				}
				{
					MPkt *mp = g_new0(MPkt, 1);
					mp->seq = seq;
					mp->marker = marker;
					mp->payload = g_memdup2(payload,
						payload_len);
					mp->len = payload_len;
					g_ptr_array_add(grp, mp);
				}
			}
			g_free((guint8 *)payload);
		}

		/* SSRC map (reference: get_primary_ssrc_group, tier 0). */
		ARD_LOG("burst: scan done (decrypt ok=%u fail=%u, raw pkts=%u)",
			(unsigned)dec_ok_n, (unsigned)dec_fail_n,
			(unsigned)pkts->len);
		primary = (m->video_dec != NULL) ?
			ard_srtp_primary_ssrc(m->video_dec, 0) : 0;
		if (primary != 0) {
			g_mutex_lock(&m->lock);
			m->active_ssrc = primary;
			m->have_active = 1;
			g_mutex_unlock(&m->lock);
			ARD_LOG("SSRC group (tier 0): 0x%08x", primary);
		}

		/* Process groups: marker groups → AVC scan + reassemble;
		 * marker-less → seed into the live pipeline. */
		tile_nalus = g_ptr_array_new_with_free_func(
			(GDestroyNotify)m_gba_free);
		{
			GArray *bkeys = g_array_new(FALSE, FALSE, sizeof(guint64));
			GHashTableIter it;
			gpointer k, v;
			guint gn = 0;
			g_hash_table_iter_init(&it, groups);
			while (g_hash_table_iter_next(&it, &k, &v))
				g_array_append_val(bkeys, *(guint64 *)k);
			if (bkeys->len > 1)
				g_array_sort(bkeys, m_u64_key_cmp);
			REMMINA_PLUGIN_DEBUG("burst: sorted %u group keys into decode order",
				(unsigned)bkeys->len);
			for (gn = 0; gn < (guint)bkeys->len; gn++) {
				guint64 key = g_array_index(bkeys, guint64, gn);
				GPtrArray *grp = (GPtrArray *)g_hash_table_lookup(groups, &key);
				if (grp == NULL)
					continue;
				guint32 ssrc = (guint32)(key >> 32);
				gint mapped;

				REMMINA_PLUGIN_DEBUG("burst: grp[%u] ssrc=0x%08x pkts=%u marker=%d",
					(unsigned)gn, ssrc, (unsigned)grp->len,
					m_group_has_marker(grp));
				if (!m_group_has_marker(grp)) {
					g_array_append_val(pending_keys, key);
					continue;
				}
				g_mutex_lock(&m->lock);
				mapped = !m->have_active ||
					(m->active_ssrc == ssrc);
				g_mutex_unlock(&m->lock);
				if (!mapped)
					continue;	/* dropped (reference) */
				{
					GPtrArray *packets = m_sorted_burst(grp);
					gint have_sps = 0;
					/* Contiguity parity with the live path (m_group_complete): a
					 * sequence gap means a middle fragment of this AU is missing →
					 * the reassembled NALs would carry a truncated slice → flat-green
					 * concealment. Drop this group's slices (the SPS/PPS below are
					 * still harvested) and arm the recovery gate so a FIR brings a
					 * clean IDR instead of painting a half-picture. */
					gint contiguous = m_seq_continuous(packets);
					if (!contiguous) {
						ARD_WARN("burst: grp[%u] RTP sequence gap (%u pkts) — dropping group's slices, arming recovery FIR",
							(unsigned)gn, (unsigned)packets->len);
						m_gate_mark_error(m, m_now_ms());
					}
					/* Config scan (sorted payloads). */
					for (i = 0; i < packets->len; i++) {
						MPkt *p =
							g_ptr_array_index(packets,
								i);
						GByteArray *cs = NULL, *cp =
							NULL;
						gint ok;

						if (p->len == 0 ||
						    p->payload[0] !=
						    ARD_APPLE_CONFIG_MARK)
							continue;
						ok = ard_parse_avc_config(
							p->payload, p->len,
							&cs, &cp);
						if (!ok || cs == NULL) {
							ard_bafree(&cs);
							ard_bafree(&cp);
							continue;
						}
						ard_bafree(&sps);
						sps = cs;
						ard_bafree(&pps);
						pps = cp;	/* may be NULL */
						have_sps = 1;
					}
					(void)have_sps;
					REMMINA_PLUGIN_DEBUG("burst: grp[%u] config: sps=%u B pps=%u B",
						(unsigned)gn,
						sps ? (unsigned)sps->len : 0,
						pps ? (unsigned)pps->len : 0);
					/* Reassemble → NALs (IDR resets) — skipped when the group
					 * has a sequence gap (a lost middle fragment). */
					if (contiguous) {
						ArdBuf *bufs = g_new0(ArdBuf,
							MAX(packets->len, 1));
						for (i = 0;
						    i < packets->len;
						    i++) {
							MPkt *p =
								g_ptr_array_index(
									packets,
									i);
							bufs[i].data =
								p->payload;
							bufs[i].len =
								p->len;
						}
						{
							GPtrArray *nalus = NULL;
							REMMINA_PLUGIN_DEBUG("burst: grp[%u] reassemble begin (%u pkts)",
								(unsigned)gn,
								(unsigned)packets->len);
							nalus =
								ard_reassemble_h264(
									bufs,
									(gint)
									packets->len);
							REMMINA_PLUGIN_DEBUG("burst: grp[%u] reassemble done: %d NALs",
								(unsigned)gn,
								nalus ? (int)nalus->len : -1);
							if (nalus != NULL) {
								for (i = 0;
								    i < nalus->len;
								    i++) {
									GByteArray *nb =
										g_ptr_array_index(
											nalus,
											i);
									guint8 t;
									if (nb->
										len ==
										0)
										continue;
									t =
										nb->data[0] &
										0x1F;
									if (t ==
										5) {
										g_ptr_array_set_size(
											tile_nalus,
											0);
										m->
										had_burst_idr =
											1;
										g_ptr_array_add(
											tile_nalus,
											g_byte_array_ref(nb));
									} else if (t >=
									1 && t <=
									5) {
										g_ptr_array_add(
											tile_nalus,
											g_byte_array_ref(nb));
									}
								}
							}
							g_ptr_array_free(nalus,
								TRUE);
						}
						g_free(bufs);
					}
					g_ptr_array_free(packets, FALSE);
				}
			}
			g_array_free(bkeys, TRUE);
		}

		/* Seed marker-less AUs into the live pipeline. */
		for (i = 0; i < pending_keys->len; i++) {
			guint64 key =
				g_array_index(pending_keys, guint64, i);
			GPtrArray *grp = m_ht64_steal(groups, key);
			if (grp == NULL)
				continue;
			if ((guintptr)grp < 0x1000 || grp->len > 65536) {
				/* Hash returned a sentinel/corrupted value, not a real
				 * GPtrArray — dereferencing it segfaults (crash at
				 * si_addr=0x9 on grp->len). Drop it, like
				 * m_drop_incomplete_group / m_flush_group do. */
				ARD_WARN("burst_seed: steal→grp=%p key=0x%llx (corruption, dropping)",
					(gpointer)grp, (unsigned long long)key);
				continue;
			}
			REMMINA_PLUGIN_DEBUG("burst_seed: grp=%p key=0x%llx len=%u",
				(gpointer)grp, (unsigned long long)key, (unsigned)grp->len);
			m_ht64_set(m->pending, key, grp);
			if (m_ht64_get(m->arrival, key) == NULL) {
				gint64 v = now;
				m_ht64_set(m->arrival, key, m_gint64_copy(&v));
			}
		}
		g_array_free(pending_keys, TRUE);
		g_hash_table_destroy(groups);
	}
	ARD_LOG("burst: groups done (tile_nalus=%u, had_idr=%d)",
		(unsigned)tile_nalus->len, (int)m->had_burst_idr);

	if (sps == NULL) {
		m->starve_pkts = pkts->len;
		g_free(m->starve_reason);
		m->starve_reason = g_strdup(
			pkts->len < 20 ? "no-video-rtp" :
			"missing-param-sets");
		ARD_WARN("burst starved: %s (%u packets)",
			m->starve_reason, (unsigned)pkts->len);
		g_ptr_array_free(pkts, TRUE);
		g_ptr_array_free(tile_nalus, TRUE);
		ard_bafree(&sps);
		ard_bafree(&pps);
		return 0;
	}

	/* 4) Install params + feed the burst NALs. */
	{
		ARD_LOG("burst: install begin sps=%u pps=%u decoder=%p avc_sps=%p avc_pps=%p avc_cfg_sps=%p",
			sps ? (unsigned)sps->len : 0,
			pps ? (unsigned)pps->len : 0,
			(gpointer)m->decoder,
			(gpointer)m->avc_sps,
			(gpointer)m->avc_pps,
			(gpointer)m->avc_cfg_sps);
		/* NULL-safe: on first install m->avc_* are still NULL — a bare
		 * g_byte_array_free(NULL) trips a glib CRITICAL → g_log → (gi)
		 * CPython, which deadlocked the worker in the hang probes. */
		ard_bafree(&m->avc_sps);
		m->avc_sps = sps;
		sps = NULL;
		ard_bafree(&m->avc_pps);
		m->avc_pps = pps;
		pps = NULL;
		ard_bafree(&m->avc_cfg_sps);
		m->avc_cfg_sps = g_byte_array_new();

		g_byte_array_append(m->avc_cfg_sps,
			m->avc_sps->data, m->avc_sps->len);


		ard_decoder_set_params(m->decoder,
			m->avc_sps->data, m->avc_sps->len,
			(m->avc_pps != NULL ? m->avc_pps->data : NULL),
			(m->avc_pps != NULL ? m->avc_pps->len : 0));
	}
	for (i = 0; i < tile_nalus->len; i++) {
		GByteArray *nb = g_ptr_array_index(tile_nalus, i);
		if (nb->len == 0)
			continue;
		{
			guint nt = nb->data[0] & 0x1F;
			gint emitted = 0, fw = 0, fh = 0;

			if (nt == 5)
				m_gate_mark_idr(m, m_now_ms());
			emitted = ard_decoder_feed_nalu(m->decoder, nb->data,
							 nb->len);
			if (emitted == 1) {
				const guint8 *bgra;
				int w, h;
				if (ard_decoder_take_frame(m->decoder, &bgra,
							   &w, &h)) {
					fw = w;
					fh = h;

					m_blit_frame(m, bgra, w, h);
					m_gate_mark_clean(m);
				}
			}
			/* A decoded frame reported decode_error_flags (truncated slice /
			 * bad reference): the decoder froze on the last good frame — arm
			 * the loss-recovery gate so a FIR / force-all brings a clean IDR.
			 * (reference quality_gate.) */
			if (ard_decoder_last_corrupt(m->decoder))
				m_gate_mark_error(m, m_now_ms());

		}
	}
	{
		guint32 nnal = tile_nalus->len;
		g_ptr_array_free(tile_nalus, TRUE);
		g_ptr_array_free(pkts, TRUE);
		ard_bafree(&sps);
		ard_bafree(&pps);
		m->last_publish_ms = m_now_ms();
		ARD_LOG("burst: %u NALs fed%s",
			(unsigned)nnal,
			m->had_burst_idr ? " (IDR present)" :
			" (no IDR — FIR pending)");
	}
	return 1;
}

/* ================================================================== */
/*  Per-attempt state (freed/recreated on STARVED retry)              */
/* ================================================================== */

static void
m_state_reset(ArdMedia *m)
{
	ard_srtp_decryptor_free(m->video_dec);
	m->video_dec = NULL;
	ard_srtp_decryptor_free(m->audio_dec);
	m->audio_dec = NULL;
	ard_srtp_encryptor_free(m->audio_enc);
	m->audio_enc = NULL;
	ard_srtcp_free(m->srtcp_rx);
	m->srtcp_rx = NULL;
	ard_srtcp_free(m->srtcp_tx);
	m->srtcp_tx = NULL;
	ard_decoder_free(m->decoder);
	m->decoder = NULL;

	if (m->avc_sps) {
		g_byte_array_free(m->avc_sps, TRUE);
		m->avc_sps = NULL;
	} else {
	}
	if (m->avc_pps) {
		g_byte_array_free(m->avc_pps, TRUE);
		m->avc_pps = NULL;
	} else {
	}
	if (m->avc_cfg_sps) {
		g_byte_array_free(m->avc_cfg_sps, TRUE);
		m->avc_cfg_sps = NULL;
	} else {
	}

	/* AU tables. */
	if (m->pending)
		g_hash_table_destroy(m->pending);
	m->pending = g_hash_table_new_full(
		g_int64_hash, g_int64_equal, g_free, m_group_free);
	if (m->arrival)
		g_hash_table_destroy(m->arrival);
	m->arrival = g_hash_table_new_full(
		g_int64_hash, g_int64_equal, g_free, g_free);
	if (m->repair)
		g_hash_table_destroy(m->repair);
	m->repair = g_hash_table_new_full(
		g_int64_hash, g_int64_equal, g_free, g_free);
	if (m->flushed)
		g_hash_table_destroy(m->flushed);
	m->flushed = g_hash_table_new_full(
		g_int64_hash, g_int64_equal, g_free, g_free);
	if (m->marker_map)
		g_hash_table_destroy(m->marker_map);
	m->marker_map = g_hash_table_new_full(
		g_int_hash, g_int_equal, g_free, g_free);
	if (m->nack_pending)
		g_hash_table_destroy(m->nack_pending);
	m->nack_pending = g_hash_table_new_full(
		g_int_hash, g_int_equal, g_free,
		(GDestroyNotify)g_hash_table_destroy);
	if (m->max_seq)
		g_hash_table_destroy(m->max_seq);
	m->max_seq = g_hash_table_new_full(
		g_int_hash, g_int_equal, g_free, g_free);
	if (m->roc_map)
		g_hash_table_destroy(m->roc_map);
	m->roc_map = g_hash_table_new_full(
		g_int_hash, g_int_equal, g_free, g_free);
	if (m->blacklist)
		g_hash_table_destroy(m->blacklist);
	m->blacklist = g_hash_table_new_full(
		g_int_hash, g_int_equal, g_free, NULL);

	/* Gate + adoption + SR + bookkeeping. */
	m->gate_armed = 0;
	m->gate_idr_observed = 0;
	m->gate_idr_at_ms = 0;
	m->gate_conceal_ms = 0;
	m->gate_fir_last_ms = 0;
	m->forceall_armed_ms = 0;
	m->fir_attempts = 0;
	m->fir_cap_warned = 0;
	m->active_ssrc = 0;
	m->have_active = 0;
	m->last_publish_ms = 0;
	m->last_video_ms = 0;
	m->have_sr = 0;
	m->sr_ssrc = 0;
	m->sr_lsr = 0;
	m->sr_arrival_ms = 0;
	m->last_evict_ms = 0;
	m->last_fir_ms = 0;
	m->last_stall_log_ms = 0;
	m->last_stall_arm_ms = 0;
	m->recv_count = 0;
	m->tx_tick = 0;
	m->had_burst_idr = 0;
}

/* ================================================================== */
/*  Public API                                                         */
/* ================================================================== */

static gint
m_bind_udp(guint16 port)
{
	gint fd = socket(AF_INET, SOCK_DGRAM, 0);
	gint one = 1;
	gint rcvbuf = M_RCVBUF_TARGET;
	struct sockaddr_in sa;

	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf,
		       sizeof(rcvbuf)) != 0) {
		/* best-effort (reference: except OSError: pass) */
	}
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_ANY);
	sa.sin_port = htons(port);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		ARD_WARN("UDP bind :%u failed: %s", port, g_strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

static void
m_check_rmem(ArdMedia *m)
{
	gint fd = m->udp_video >= 0 ? m->udp_video : m->udp_ctrl;
	socklen_t slen = sizeof(gint);
	gint actual = 0;

	if (fd < 0)
		return;
	if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &actual, &slen) == 0 &&
	    actual < M_RCVBUF_WARN) {
		/* Loud, always-on (this runs once, at prepare). The kernel caps
		 * SO_RCVBUF at net.core.rmem_max, which on many systems is far
		 * below our 4 MiB target (~208 KB). Under load that tiny RX
		 * buffer drops RTP frames → the "flat green" concealment. Report
		 * the actual cap and the one-line fix to the user. */
		gchar *rmem_max = NULL;
		{
			int rfd = open("/proc/sys/net/core/rmem_max", O_RDONLY);
			char rb[32] = { 0 };
			ssize_t rn;
			if (rfd >= 0) {
				rn = read(rfd, rb, sizeof(rb) - 1);
				close(rfd);
				if (rn > 0) {
					while (rn > 0 &&
					       (rb[rn - 1] == '\n' ||
					        rb[rn - 1] == '\r'))
						rb[--rn] = '\0';
					rmem_max = g_strndup(rb, rn);
				}
			}
		}
		if (rmem_max != NULL) {
			ARD_WARN("SO_RCVBUF readback %d < 2 MiB (kernel cap "
				"net.core.rmem_max=%s): under load this tiny RX "
				"buffer drops RTP frames (green artifacts). Fix: "
				"sudo sysctl -w net.core.rmem_max=33554432",
				actual, rmem_max);
		} else {
			ARD_WARN("SO_RCVBUF readback %d < 2 MiB — the kernel caps "
				"net.core.rmem_max (drops under load cause green "
				"artifacts). Fix: sudo sysctl -w "
				"net.core.rmem_max=33554432", actual);
		}
		g_free(rmem_max);
	}
}

void
ard_media_prepare(ArdSession *s)
{
	ArdMedia *m;

	ARD_LOG("prepare[1]: enter (host=%s port=%d)",
		s ? s->host : "(null)", s ? (int)s->port : 0);
	if (s == NULL || s->media != NULL) {

		return;		/* idempotent */
	}
	m = g_new0(ArdMedia, 1);
	m->s = s;
	m->udp_video = -1;
	m->udp_ctrl = -1;
	m->port_video = (guint16)(s->port + 1);
	m->port_ctrl = (guint16)s->port;
	g_mutex_init(&m->lock);
	{
		struct addrinfo hints;
		struct addrinfo *res = NULL;
		memset(&hints, 0, sizeof(hints));
		hints.ai_family = AF_INET;
		hints.ai_socktype = SOCK_DGRAM;
		if (getaddrinfo(s->host, NULL, &hints, &res) == 0 &&
		    res != NULL) {
			m->host4 = ((struct sockaddr_in *)res->ai_addr)->
				sin_addr;
			freeaddrinfo(res);
		}
	}
	m->udp_video = m_bind_udp(m->port_video);
	m->udp_ctrl = m_bind_udp(m->port_ctrl);
	m_check_rmem(m);
	if (pipe(m->wake_pipe) != 0) {
		ARD_WARN("wake pipe create failed: %s", g_strerror(errno));
		m->wake_pipe[0] = m->wake_pipe[1] = -1;
	} else {
		/* Non-blocking READ end: the RTCP thread drains it with a
		 * `while (read(...) > 0)` loop. On a blocking pipe the read
		 * AFTER the last byte would park the thread in the drain loop
		 * (heartbeat/RR/ctrl-RX all stall until the next wake or stop).
		 * Non-blocking: the loop exits on EAGAIN (-1); EOF (write end
		 * closed at stop) still reads 0. */
		int fl = fcntl(m->wake_pipe[0], F_GETFL, 0);
		if (fl >= 0)
			(void)fcntl(m->wake_pipe[0], F_SETFL, fl | O_NONBLOCK);
	}
	m_state_reset(m);
	m->quit = 0;
	m->punch_quit = 0;
	m->punch_started = 1;
	{
		int prc = pthread_create(&m->punch_thread, NULL, m_punch_thread, m);
		if (prc != 0)
			ARD_WARN("prepare: pthread_create punch failed: %s", g_strerror(prc));
	}
	if (g_getenv("ARD_MOUSE_JIGGLE") != NULL) {
		int jrc = pthread_create(&m->jiggle_thread, NULL,
				m_jiggle_thread, m);
		if (jrc != 0) {
			ARD_WARN("prepare: pthread_create jiggle failed: %s",
				g_strerror(jrc));
			m->jiggle_started = 0;
		} else {
			m->jiggle_started = 1;
		}
	}
	/* Remote-audio pipeline (session scope): local audio sink
	 * (PulseAudio, else ALSA — chosen by ard_sink_new) + libfdk-aac
	 * (dlopen'd, optional) AAC-ELD-SBR decode thread.  Any failure leaves
	 * m->audio NULL — video and GUI are unaffected; the audio RTP is simply
	 * dropped. */
	if (s->audio_playback) {
		ArdSink *sink = ard_sink_new();
		if (sink != NULL)
			m->audio = ard_audio_new(sink);	/* owns sink */
		ARD_LOG("prepare: audio_playback requested → %s",
			m->audio != NULL ? "pipeline ready"
			: "off (sink/decoder unavailable)");
	}
	s->media = m;
	ARD_LOG("media prepared: UDP ctrl=:%u video=:%u → %s",
		m->port_ctrl, m->port_video, s->host);
}

/* Read one record; classify canvas vs leftover (port of
 * _read_video_answer). 1 = canvas found, 0 = window ended, -1 = dead. */
static gint
m_read_video_answer(ArdSession *s, guint32 *cw, guint32 *ch, guint32 *ct)
{
	gint iter = 0;
	for (;;) {
		guint8 *buf = NULL;
		gsize len = 0;
		gint rc = ard_record_recv(s->sock, &s->cipher, s->rxbuf,
			(unsigned char **)&buf, &len, M_ANSWER_TIMEOUT_MS);

		if (rc < 0) {
			return -1;
		}
		if (rc == 0) {
			return 0;
		}
		if (buf != NULL && (buf[0] == 0x00 || buf[0] == 0x1c) &&
		    m_extract_canvas_dims(buf, len, cw, ch, ct)) {
			ARD_LOG("read_answer[iter %d]: CANVAS FOUND 0x%02x msg %ux%u (%u tiles)",
				iter, buf[0], *cw, *ch, *ct);
			g_free(buf);
			return 1;
		}
		/* Leftover metadata (w=h=0 rects etc.) — dispatch as usual. */
		ARD_LOG("read_answer[iter %d]: non-canvas msg 0x%02x (%u bytes), dispatching",
			iter, buf ? buf[0] : 0, (unsigned)len);
		if (buf != NULL) {
			ard_dispatch_message(s, buf, len);
			g_free(buf);
		}
		iter++;
	}
}

static gint
m_attempt_setup_keys(ArdMedia *m, const guint8 *akv, const guint8 *aks,
		const guint8 *vkv, const guint8 *vks)
{
	/* Wire the four key blobs (reference key wiring, verbatim):
	 *   video RX  ← vks
	 *   SRTCP RX  ← vks
	 *   SRTCP TX  ← vkv   @ ARD_VIDEO_SSRC   (RR/SR feedback)
	 *   audio RX  ← aks   (PT=101 decode path, only when audio_playback)
	 *   audio TX  ← akv   @ ARD_AUDIO_SSRC_* (heartbeat pt=101)
	 * The reference uses the AUDIO key blob for the pt=101 heartbeat
     * and the VIDEO key blob
	 * for RTCP (keys.video_key_v). We previously used vkv for BOTH, so
	 * the heartbeat carried a video-key auth tag the host could not
	 * verify -> it was dropped -> noRemotePacketsTimeout -> RST ~72s.
	 * The heartbeat SSRC must match the audio-offer variant actually
	 * sent (ON and MUTED carry different session_ids). */
	{
		guint32 a_ssrc = m->s->audio_playback ?
			ARD_AUDIO_SSRC_ON : ARD_AUDIO_SSRC_MUTED;
		m->video_dec = ard_srtp_decryptor_new(vks);
		m->srtcp_rx = ard_srtcp_new(vks);
		m->srtcp_tx = ard_srtcp_new(vkv);
		/* Audio RX decryptor only when we will actually decode audio;
		 * when muted the audio RTP is still dropped in m_rx_ctrl_drain. */
		if (m->s->audio_playback)
			m->audio_dec = ard_srtp_decryptor_new(aks);
		m->audio_enc = ard_srtp_encryptor_new(akv, a_ssrc);
		m->decoder = ard_decoder_new();
		if (m->video_dec == NULL || m->srtcp_rx == NULL ||
		    m->srtcp_tx == NULL || m->audio_enc == NULL ||
		    m->decoder == NULL ||
		    (m->s->audio_playback && m->audio_dec == NULL)) {
			ARD_WARN("media key/decoder setup failed");
			return 0;
		}
		return 1;
	}
}

/* Re-offer the media session (0x1c) with the SAME SRTP keys so the server
 * restarts its encoder at the (possibly new) canvas size after a 0x451
 * AppleDisplayLayout geometry change.  Without the re-offer the server
 * stops encoding and the video goes dead/frozen Reuses the stored key blobs; no
 * re-negotiation, no answer read (the 0x451 already told us the canvas). */
int
ard_media_reoffer(ArdSession *s)
{
	ArdMedia *m = s->media;
	gsize len = 0;
	guint8 *msg;
	int rc;

	if (m == NULL)
		return 0;
	msg = m_build_0x1c(s, m->blobs[0], m->blobs[1],
		m->blobs[2], m->blobs[3], &len);
	if (msg == NULL)
		return 0;
	if (s->cipher_active && s->have_cipher)
		rc = ard_record_send(s->sock, &s->cipher,
			(const unsigned char *)msg, len);
	else
		rc = ard_send_all(s->sock, msg, len);
	g_free(msg);
	ARD_LOG("post-layout: 0x1c re-offer sent (%u bytes) rc=%d",
		(unsigned)len, rc);
	return rc;
}

ArdError
ard_media_negotiate(ArdSession *s)
{
	ArdMedia *m = s->media;
	guint8 *msg_1c = NULL;
	gsize msg_1c_len = 0;
	guint8 keys[4][46];
	guint32 cw = 0, ch = 0, ct = 0;
	gint answer_rc = 0;
	int attempt;

	if (m == NULL)
		return ARD_ERR_TRANSPORT;

	/* ① SetEncodings (HP full list) — record layer. */
	{
		guint8 enc[4 + 4 * 256];
		gsize enc_len;
		ard_build_set_encodings(enc, HP_ENCODINGS_FULL,
			ARD_HP_ENC_COUNT);
		enc_len = 4 + 4 * (gsize)ARD_HP_ENC_COUNT;
		if (ard_record_send(s->sock, &s->cipher,
			(const unsigned char *)enc, enc_len) != 1) {
			ARD_WARN("SetEncodings (HP) record send failed");
			return ARD_ERR_TRANSPORT;
		}
	}

	/* ② 0x1c media offer — build once, resend unchanged on retry. */
	m_random_keys(keys);
	msg_1c = m_build_0x1c(s, keys[0], keys[1], keys[2], keys[3],
		&msg_1c_len);

	/* Fresh attempt state (SRTP/decoder/AU tables). */
	m_state_reset(m);
	memcpy(m->blobs, keys, 4 * 46);
	/* Diag: agent parser may read 6 key blobs — with video2 len=0 the
	 * "video2 keys" land inside the video offer itself. Probe those too. */
	memcpy(m->blobs[4], ARD_VIDEO_OFFER, 46);
	memcpy(m->blobs[5], ARD_VIDEO_OFFER + 46, 46);
	if (!m_attempt_setup_keys(m, keys[0], keys[1], keys[2], keys[3])) {
		ARD_WARN("negotiate: m_attempt_setup_keys failed");
		return ARD_ERR_CRYPTO;
	}

	/* Initial 0x1c send (reference step ②). */
	ARD_LOG("negotiate[3]: sending 0x1c offer (%u bytes)", msg_1c_len);
	if (ard_record_send(s->sock, &s->cipher,
		(const unsigned char *)msg_1c, msg_1c_len) != 1) {
		ARD_WARN("0x1c offer record send failed");
		g_free(msg_1c);
		return ARD_ERR_TRANSPORT;
	}

	/* ③ FBU wake (full-frame) — warn-only on failure. */
	{
		guint8 fbu[10];
		ard_build_fbu_request(fbu, 0, 0, 0, 0xFFFF, 0xFFFF);
		if (ard_record_send(s->sock, &s->cipher,
			(const unsigned char *)fbu, sizeof(fbu)) != 1) {
			ARD_WARN("FBU wake record send failed (continuing)");
		}
	}

	/* ④ Answer loop: first read + up to 16 resends (same message),
	 * 0.2 s pre-sleep between attempts. */
	answer_rc = m_read_video_answer(s, &cw, &ch, &ct);
	ARD_LOG("negotiate[8]: answer read rc=%d (cw=%u ch=%u ct=%u)",
		answer_rc, cw, ch, ct);
	for (attempt = 0;
	     answer_rc != 1 && attempt < M_ANSWER_ATTEMPTS;
	     attempt++) {
		gint rc2;

		g_usleep(200 * 1000);
		if (ard_record_send(s->sock, &s->cipher,
			(const unsigned char *)msg_1c,
			msg_1c_len) != 1) {
			ARD_WARN("0x1c resend failed (giving up)");
			break;
		}
		rc2 = m_read_video_answer(s, &cw, &ch, &ct);
		if (rc2 == -1)
			break;
		answer_rc = rc2;
	}
	g_free(msg_1c);

	if (answer_rc == -1) {
		ARD_WARN("negotiate: answer_rc == -1 (transport error) — proceeding to burst anyway");
		/* Host may RST TCP after sending answer over UDP; don't bail. */
	}
	/* answer_rc == 0: window ended without canvas — proceed with
	 * (0,0,0) exactly like the reference (encoder not ready). */
	if (cw > 0 && ch > 0)
		ARD_LOG("canvas negotiated: %u×%u (%u tiles)", cw, ch, ct);
	else
		ARD_WARN("no canvas in answer — continuing (0,0,0)");

	/* ④½ Apply canvas BEFORE the burst feed (this was ⑥, after m_burst —
	 * which made the burst the very thing that painted into a canvas that
	 * did not exist yet: m_blit_frame bailed on s->argb == NULL, ~200
	 * decoded frames were dropped, and the window then showed the
	 * zero-initialized (black) surface created moments later.  The canvas
	 * dims are known from the answer, so create the argb buffer + surface
	 * now; the feed below blits straight into it.  ard_cb_geometry is
	 * main-thread-safe (it queues the GTK resize via the default main
	 * context). */
	if (cw > 0 && ch > 0) {
		s->stream_w = cw;
		s->stream_h = ch;
		s->stream_tiles = ct;
		if (s->cb.geometry != NULL) {
			pthread_mutex_lock(&s->buffer_mutex);
			s->server_w = (guint16)cw;
			s->server_h = (guint16)ch;
			s->cb.geometry(s->cb.user_data, (int)cw, (int)ch);
			pthread_mutex_unlock(&s->buffer_mutex);
		}
		/* Present the window NOW: the burst below blocks this worker
		 * for seconds; delaying the connect signal until after it kept
		 * the user staring at nothing (observed ~16 s pre-burst). */
		if (s->cb.connect != NULL)
			s->cb.connect(s->cb.user_data);
	}

	/* ⑤ Burst gather. */
	{
		gint brc = m_burst(m);
		if (brc == 0)
			return ARD_ERR_MEDIA_STARVED;
		if (brc < 0) {
			ARD_WARN("negotiate: burst transport error (brc=%d)", brc);
			return ARD_ERR_TRANSPORT;
		}
	}

	/* ⑥ Re-apply canvas only if it CHANGED during the burst (a 0x451
	 * layout message with different backing dims).  Re-running the
	 * geometry callback with the same dims would destroy + recreate the
	 * surface and wipe the frame the burst feed just blitted. */
	if (cw > 0 && ch > 0 &&
	    (s->server_w != (guint16)cw || s->server_h != (guint16)ch)) {
		s->stream_w = cw;
		s->stream_h = ch;
		s->stream_tiles = ct;
		if (s->cb.geometry != NULL) {
			pthread_mutex_lock(&s->buffer_mutex);
			s->server_w = (guint16)cw;
			s->server_h = (guint16)ch;
			s->cb.geometry(s->cb.user_data, (int)cw, (int)ch);
			pthread_mutex_unlock(&s->buffer_mutex);
		}
	}

	/* ⑦ Spawn RX + RTCP. */

	if (!m->rx_started && m->udp_video >= 0) {
		m->rx_started = 1;
		pthread_create(&m->rx_thread, NULL, m_rx_thread, m);
	}
	if (!m->rtcp_started) {
		m->rtcp_started = 1;
		pthread_create(&m->rtcp_thread, NULL, m_rtcp_thread, m);
	}

	/* ⑧ Missing-IDR → inline FIR (reference: after spawn). Also arm the
	 * FIR gate so the RTCP thread re-emits FIR on the re-arm cadence until a
	 * keyframe lands (reference quality_gate consume_fir_request). Without
	 * this the one-shot FIR above is the only one Apple ever sees. */
	if (!m->had_burst_idr) {
		gint64 now14 = m_now_ms();
		ARD_LOG("negotiate[14]: no burst IDR — arming FIR gate + sending FIR");
		m_gate_mark_error(m, now14);
		m_send_fir(m, now14);
		ARD_LOG("negotiate[15]: FIR sent (gate armed, TX will re-emit)");
	}

	/* ⑨ Punch stop — LAST action of a successful negotiate.
	 *
	 * Use the punch thread's OWN stop flag, NOT the shared `quit`:
	 * `quit` is the quit flag for the long-lived RTCP and RX threads
	 * (spawned above at negotiate[13]). Setting it here to stop the
	 * punch thread made those threads' `while (quit == 0)` loops see
	 * a non-zero quit and exit — so the PT=101 heartbeat and RTCP RR
	 * were never sent and the host timed the session out (noRemote-
	 * PacketsTimeout) and RST. The punch thread is short-lived
	 * (burst window only) and must not share a flag with TX/RX. */

	m->punch_quit = 1;
	if (m->punch_started) {
		pthread_join(m->punch_thread, NULL);
		m->punch_started = 0;
	}


	ARD_LOG("media negotiated — %" G_GUINT64_FORMAT
		" packets observed, entering live RTP", m->recv_count);
	return ARD_OK;
}

/* Join a media worker thread with a bounded wait.  If it has not exited
 * within `timeout_sec`, cancel it and join again.  These threads use the
 * default DEFERRED cancel type, so the cancel is delivered at a syscall
 * boundary — no lock is orphaned and no allocation torn mid-flight.
 * Bounding these joins is what keeps ard_media_stop — and therefore the
 * whole close path — from hanging the UI when a UDP thread is wedged. */
static void
ard_media_join_timed(pthread_t t, int timeout_sec, const char *name)
{
	struct timespec deadline;
	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec += timeout_sec;
	if (pthread_timedjoin_np(t, NULL, &deadline) != 0) {
		ARD_WARN("join: %s did not exit in %ds, cancelling", name, timeout_sec);
		pthread_cancel(t);
		clock_gettime(CLOCK_REALTIME, &deadline);
		deadline.tv_sec += 2;
		pthread_timedjoin_np(t, NULL, &deadline);
	}
}

void
ard_media_stop(ArdSession *s)
{
	ArdMedia *m;

	if (s == NULL)
		return;
	m = s->media;
	if (m == NULL)
		return;		/* never prepared — tolerate */

	/* Quit all threads. The punch thread uses its own stop flag; the
	 * RTCP/RX threads use the shared `quit`. */
	m->quit = 1;
	m->punch_quit = 1;
	m->jiggle_quit = 1;
	m_wake_rtcp(m);
	ARD_LOG("stop: quit flags set (punch=%d jiggle=%d rx=%d rtcp=%d) -> joining",
		m->punch_started, m->jiggle_started, m->rx_started, m->rtcp_started);

	/* Close the wake-pipe write end so the RTCP thread (select on
	 * wake_pipe[0] + udp_ctrl) exits at its next loop iteration
	 * without relying on pthread_cancel.  Also close the UDP ctrl
	 * socket (wakes its select) and the video socket (wakes the RX
	 * thread's select).  Safe: any subsequent read/recv in those
	 * threads just returns EOF/EAGAIN/EBADF, which they tolerate on
	 * the quit path. */
	if (m->wake_pipe[1] >= 0) {
		close(m->wake_pipe[1]);
		m->wake_pipe[1] = -1;
	}
	if (m->udp_ctrl >= 0) {
		close(m->udp_ctrl);
		m->udp_ctrl = -1;
	}
	if (m->udp_video >= 0) {
		close(m->udp_video);
		m->udp_video = -1;
	}
	if (m->punch_started) {
		ard_media_join_timed(m->punch_thread, 5, "punch");
		m->punch_started = 0;
	}
	if (m->jiggle_started) {
		ard_media_join_timed(m->jiggle_thread, 5, "jiggle");
		m->jiggle_started = 0;
	}
	if (m->rx_started) {
		ard_media_join_timed(m->rx_thread, 5, "rx");
		m->rx_started = 0;
	}
	if (m->rtcp_started) {
		ard_media_join_timed(m->rtcp_thread, 5, "rtcp");
		m->rtcp_started = 0;
	}
	/* Remote audio: the RTCP thread was the sole feeder, so it is safe
	 * to stop the decode thread and release the sink now.  Log the
	 * session counters (verification hook). */
	if (m->audio != NULL) {
		ArdAudioStats ast;
		guint64 fp = 0, fs = 0;
		guint64 cbc = 0, rb = 0, ws = 0, wf = 0;
		gint rc = 0;
		ard_audio_stats(m->audio, &ast);
		ard_audio_sink_stats(m->audio, &fp, &fs);
		ard_audio_sink_diag(m->audio, &cbc, &rb, &ws, &wf, &rc);
		ARD_LOG("audio: session stats — au received=%lu decoded=%lu "
			"silence=%lu decode-fail=%lu dropped=%lu; sink "
			"pcm-frames=%lu silence-frames=%lu; sinkdiag "
			"write_cb_calls=%lu ring-bytes=%lu write-skip=%lu "
			"write-fail=%lu last-rc=%d",
			(unsigned long)ast.au_received,
			(unsigned long)ast.au_decoded,
			(unsigned long)ast.au_silence,
			(unsigned long)ast.au_decode_fail,
			(unsigned long)ast.au_dropped,
			(unsigned long)fp, (unsigned long)fs,
			(unsigned long)cbc, (unsigned long)rb,
			(unsigned long)ws, (unsigned long)wf, (int)rc);
		ard_audio_free(m->audio);
		m->audio = NULL;
	}
	ARD_LOG("stop: all threads joined");

	/* Close UDP + wake pipe. */
	if (m->udp_video >= 0) {
		close(m->udp_video);
		m->udp_video = -1;
	}
	if (m->udp_ctrl >= 0) {
		close(m->udp_ctrl);
		m->udp_ctrl = -1;
	}
	if (m->wake_pipe[0] >= 0) {
		close(m->wake_pipe[0]);
		m->wake_pipe[0] = -1;
	}
	if (m->wake_pipe[1] >= 0) {
		close(m->wake_pipe[1]);
		m->wake_pipe[1] = -1;
	}

	/* Free per-attempt state + tables. */
	m_state_reset(m);
	if (m->sws_ctx != NULL) {
		sws_freeContext(m->sws_ctx);
		m->sws_ctx = NULL;
	}
	g_free(m->scale_buf);
	m->scale_buf = NULL;
	g_free(m->starve_reason);
	m->starve_reason = NULL;
	g_mutex_clear(&m->lock);
	g_free(m);
	s->media = NULL;
	ARD_LOG("media stopped");
}
