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
	char out[2176];
	int n, m;
	static gint64 t0 = 0;
	gint64 now = g_get_monotonic_time();

	/* Item 1 (goal 1): relative-ms timestamp on EVERY line, measured
	 * from the first log call — the startup timeline (drain, seed,
	 * first FIR, first frame) can finally be measured instead of
	 * inferred from line order.  Single composed buffer + one write(2)
	 * keeps it atomic across threads.  The t0 init race is benign
	 * (both threads write the same value). */
	if (t0 == 0)
		t0 = now;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n <= 0)
		return;
	if ((size_t)n >= sizeof(buf))
		n = (int)sizeof(buf) - 1;
	m = g_snprintf(out, sizeof(out), "[+%6" G_GINT64_FORMAT "ms] ",
		(gint64)((now - t0) / 1000));
	if (m <= 0 || (size_t)(m + n + 1) >= sizeof(out))
		m = 0;
	if (m > 0) {
		memcpy(out + m, buf, (size_t)n);
		out[m + n] = '\n';
		(void)write(STDERR_FILENO, out, (size_t)(m + n + 1));
	} else {
		buf[n] = '\n';
		(void)write(STDERR_FILENO, buf, (size_t)(n + 1));
	}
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
/* Item 4: cap on the HEVC readiness wait after the early FIR — the fresh
 * per-tile IDRs normally land within ~1 RTT + encode; if they haven't by
 * now, stop waiting and drain-exit (the gate/FIR machinery recovers). */
#define M_BURST_READY_MS 600
#define M_BURST_WAIT_MS 750	/* starved wait when < MIN_PKTS (was 2000) */
#define M_BURST_SETTLE_MS 120	/* post-drain settle (was 300) */
#define M_BURST_MIN_PKTS 400
#define M_REPAIR_WAIT_MS 300	/* was 75: on lossy APs the host's NACK
				 * retransmit lands later than 75 ms, so the
				 * AU was dropped + tombstoned and the
				 * retransmit silently discarded → every FIR
				 * keyframe died the same way (artifact loop,
				 * observed 2026-12-05).  300 ms only delays
				 * the drop of genuinely-lost AUs; complete
				 * groups still flush immediately. */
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
/* Item 6: was 1000 — during a startup drop storm the gate stayed armed
 * ~70 times but only 8 FIRs went out (ticks 0,1,8,17,18,27): the 1 s
 * consume interval + escalation to 4 s after 8 attempts left the storm
 * unrecovered for seconds.  400 ms keeps the re-root pull tight while
 * the gate is armed; fir_attempts now RESETS on every new error, so the
 * 4 s slow interval only applies once errors stop arriving (idle gate). */
#define M_FIR_INTERVAL_MS 400
#define M_FIR_SLOW_INTERVAL_MS 4000
#define M_FIR_SLOW_ATTEMPTS 8
#define M_POST_IDR_GRACE_MS 500
/* Display gate: hold the FIRST screen until the P-chain re-roots on a clean
 * IDR (or this safety timeout elapses, so we can never black-screen forever).
 * Presenting into a broken chain showed ~2.5 s of concealed grey (log
 * 2026-12-10: first blit at line 8886, re-root keyframe only at 11982). */
#define M_DISPLAY_GATE_TIMEOUT_MS 3000
/* Stall telemetry rings (periodic-stall diagnosis): power-of-two circular
 * buffers of monotonic ms timestamps — one for accumulation blit completions
 * (convert thread), one for video RTP arrivals (rx thread).  qtick reports
 * gap stats: arrival gaps spike = network/Mac side; smooth arrivals + blit
 * gaps = internal pipeline stall. */
#define M_RING_CAP 1024
/* Post-seed drain retention (item 1): the burst seed takes seconds to
 * feed and live AUs pile into pending the whole time.  Feeding the WHOLE
 * backlog overflows the flush queue and silently breaks P-chains (196 cap
 * drops, log 2026-12-11).  The backlog is stale display content anyway
 * (the YUV slots are latest-wins); keep the newest N groups per tile —
 * 4×10 = 40 < cap, so the drain itself never overflows. */
#define M_DRAIN_KEEP_PER_TILE 10
/* Flush-queue (MFlushTask) cap — separate from the YUV slots (frames are
 * 1.75 MB each).  The Mac delivers AUs in bursts; at live start ~220 AUs
 * pile up (startup burst + login/window activity).  The worker decodes
 * FIFO, so the AUs carrying the user's mouse movement (the NEWEST) sit
 * behind the whole backlog -> ~0.7-1 s of cursor lag while it drains.
 * Bounding the queue keeps the worker on the newest frames: 48 AUs ≈
 * ~144 ms at the worker's ~333/s.  Dropped older AUs leave P-chain gaps,
 * but the gate's FIR pulls a keyframe within ~0.2-0.5 s to re-root (brief
 * startup grey — the user prioritised cursor responsiveness over it,
 * 2026-12-10).  Steady state unaffected: the worker out-runs the ~150/s
 * arrival, so the queue stays empty and nothing drops once the startup
 * burst is past. */
#define M_FLUSHQ_CAP 48
/* Reference _RECOVERY_QUIET_S: recovery clears only after this long
 * WITHOUT a "Could not find ref" — while the screen is silently gray
 * the av_log concealment keeps firing, so the gate stays armed (FIR
 * keeps re-arming) until a real IDR lands. */
#define M_RECOVERY_QUIET_MS 1500

/* TEST switch (ARD_BURST_RETAIN=1): retain (latch) the burst's decoded
 * frames instead of discarding them (decode-only).  The reference's
 * feed_burst keeps each decoded frame (per-tile slots); this isolates
 * whether retaining them changes DPB retention of the long-term refs. */
static gint
ard_burst_retain_on(void)
{
	static gint cached = -1;
	const gchar *e;

	if (cached < 0) {
		e = g_getenv("ARD_BURST_RETAIN");
		cached = (e != NULL && g_strcmp0(e, "0") != 0) ? 1 : 0;
	}
	return cached;
}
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

/* A reassembled HEVC access unit awaiting decode on the worker thread.
 * The RX thread must NOT block on decoding: a synchronous libavcodec
 * call stalls it 50-100 ms per keyframe, the 208 KB socket rmem (rmem_max)
 * overflows in ~83 ms at 20 Mbps, and keyframes get dropped before the
 * decoder ever sees them (pcap-confirmed 2026-12-07: 5 of 9 keyframes
 * never reached m_queue_pkt).  The reference avoids this by decoding on
 * a worker thread (feed_nalu "enqueues to the decoder worker"). */
typedef struct {
	GPtrArray *nalus;	/* GByteArray* — owned by the task */
	guint64 key;
	guint32 ssrc;
	gint tile;
	guint32 au_donl;	/* for the LTRP ack (-1 = none) */
	gint64 now;
} MFlushTask;

/* A decoded YUV frame awaiting conversion + publish on the convert/publish
 * thread.  The decode worker copies the native (YUV444P) planes tightly
 * (stride w) so THIS thread does the sws YUV->BGRA + canvas blit — the
 * worker stays decode-only (~4.5 ms/AU), outpacing the Mac's ~160 AUs/s
 * (the old worker did the sws inline -> 7 ms/AU -> 143/s -> dropped
 * frames -> flicker; reference keeps its worker decode-only too). */
typedef struct {
	guint8 *buf;	/* 3 planes (Y, U, V), each w*h, tight stride w */
	gint w, h;
	gint tile;
	gint32 rtp_ts;	/* item 3: the AU's RTP timestamp (low 32 bits) —
			 * carried from the flush task through to the convert
			 * step so the commit can group tiles by timestamp */
} MYuvFrame;

/* Per-tile slot — the reference's latest-wins model.  The decode worker
 * stores the latest decoded YUV frame for a tile here, OVERWRITING any
 * stale pending frame; the convert thread drains the slots.  No FIFO
 * backlog: when a burst out-runs the convert thread the stale frames are
 * simply replaced (the display shows the latest), so the convert thread
 * never falls behind into a dropping queue.  (The old FIFO yuv_q hit its
 * cap and dropped 824 frames during the 2026-12-08 startup burst.) */
typedef struct {
	MYuvFrame *frame;	/* owned latest frame for this tile, or NULL */
} MYuvSlot;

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

/* fix-1/2: per-tile strip ring.  The convert thread pushes converted
 * BGRA strips here (tagged with their RTP timestamp); the MAIN-thread
 * commit (ard_media_commit_strips, called from ard_redraw_poll every
 * 16 ms) consumes them — commit + paint on ONE display cadence, which
 * removes the beat between them.  Depth STRIP_RING_DEPTH absorbs
 * jitter; a FULL ring drops the incoming frame (counted) instead of
 * clobbering an uncommitted strip. */
#define STRIP_RING_DEPTH 3

typedef struct {
	guint8 *bgra;		/* ring-owned buffer (recycled across frames) */
	gsize cap;
	gint32 rtp_ts;
	gint state;		/* 0=free, 1=converting, 2=valid (commit-ready) */
	gint64 pushed_ms;	/* wall-ms when pushed (fix-5 oldest-age counter) */
} ArdStripSlot;

typedef struct {
	ArdStripSlot slots[STRIP_RING_DEPTH];
	gint64 last_frame_ms;	/* last time this tile produced a frame (fix-3
				 * active test: produced within the last 100 ms) */
	gint32 prev_ts;	/* previous strip's RTP ts (ts-step estimate) */
	gint have_prev_ts;
} ArdTileRing;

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

	/* HEVC (Apple's DONL-deviating RTP): stream codec detection +
	 * in-band param-set cache (VPS/SPS/PPS NALUs, 2-byte headers). */
	gint is_hevc;		/* 0=unknown, 1=AVC, 2=HEVC */
	gint hevc_ap_donl;	/* HEVC AP layout: 0=unprobed,
				 * 1=DONL present (reference/LTRP-on),
				 * 2=no DONL (LTRP off — probed from the
				 * first AP packet's sub-NALU sizes) */
	gint hevc_fu_donl;	/* HEVC FU/single layout: follows the AP
				 * probe unless ARD_HEVC_FU_DONL overrides
				 * (2026-12-05: AP had no DONL while slice
				 * FUs appeared to carry one — the DONL
				 * acks access units, params are not AUs) */
	gint hevc_kf_dumped;	/* ARD_HEVC_DUMP: first keyframe written */
	GByteArray *hevc_vps;
	GByteArray *hevc_sps;
	GPtrArray *hevc_pps;	/* GByteArray* elements (owned) */
	gint hevc_params_ok;	/* installed into the decoder */

	/* Quality gate (single tile) — guarded by lock. */
	gint gate_armed;
	gint gate_idr_observed;
	gint64 gate_idr_at_ms;
	gint display_gated;		/* 1: hold the first screen until a clean IDR */
	gint64 display_gate_deadline_ms;	/* safety timeout: show anyway after this */
	guint tile_blit_count[8];	/* cumulative blits per tile (diag desync) */
	guint tile_enq_count[8];	/* cumulative worker enqueues per tile */
	/* Per-tile re-root gate (fix 1, reference hevc._tiles_await_idr):
	 * bit t set = tile t's last picture was hard-corrupt; its P-frames
	 * are dropped (cheap, no decode) until ANY IRAP re-roots the shared
	 * DPB.  Healthy tiles keep decoding/publishing — the old global
	 * await_key freeze stalled ALL tiles until the next tile-0 IDR. */
	guint tile_await_mask;
	guint fl_telem_await_drop;	/* AUs dropped by the await gate */
	gint64 last_frame_ms;		/* last blit (any tile) — stall watchdog
					 * + fresh-group adoption discriminator
					 * (reference _last_publish_t) */
	gint64 last_decoder_restart_ms;	/* restart watchdog rate-limit (fix 2) */
	guint burst_idr_tiles;		/* bitmask: tiles whose IDR landed in
					 * the startup burst (gap 7 per-tile gate) */
	guint rx_video_pkts;		/* video RTP packets received (diag black) */
	gint64 blit_ring[M_RING_CAP];	/* monotonic ms of recent blits */
	guint blit_ring_n, blit_ring_w;
	gint64 pkt_ring[M_RING_CAP];	/* monotonic ms of recent rx pkts */
	guint pkt_ring_n, pkt_ring_w;
	guint32 seen_ssrcs[8];		/* distinct video SSRCs seen (diag) */
	guint ssrc_pkts[8];		/* packets per SSRC (mapping vs content) */
	gint n_seen_ssrcs;
	gint64 gate_conceal_ms;
	gint64 gate_last_missing_ref_ms; /* last "Could not find ref" (the
					  * UNRELIABLE concealment signal —
					  * libavcodec emits gray frames with
					  * no decode_error_flags).  The
					  * recovery-quiet window keys off
					  * THIS (reference _RECOVERY_QUIET_S),
					  * not gate_conceal_ms (which also
					  * takes reliable decode_error_flags
					  * post-IDR drain noise). */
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
	guint32 tile_ssrcs[8];	/* tier-0 SSRC group — Apple emits one SSRC
				 * per tile (tilesPerFrame=4 offer → 4
				 * consecutive SSRCs; reference
				 * get_primary_ssrc_group).  Empty = legacy
				 * single-ssrc mode (active_ssrc only). */
	gint n_tile_ssrcs;
	gint64 last_publish_ms;
	/* Multi-tile (tilesPerFrame=4) display routing: the decoder emits
	 * ONE frame per tile (e.g. 1920×304 strips of a 1920×1200 canvas —
	 * Apple pads each tile up to a CTU boundary: 304 rows, not 300;
	 * reference frontend/desktop/gpu.py upload_tile).  Each fed NAL gets
	 * a monotonic pts; the ring maps pts → tile index so a decoded frame
	 * can be composited at its canvas strip.  tile_slot_h = the encoder's
	 * actual tile height (refined on the first tile frame). */
	guint64 feed_pts;
	gint pts_ring[1024];
	gint tile_slot_h;
	/* Async burst cache (multi-tile HEVC): the burst collects the FULL
	 * cache (every POC from the keyframe — the stream's long-term
	 * reference pictures live in the early POCs and are referenced from
	 * far in the past) and the video RX thread feeds it AFTER
	 * establishment, interleaved with live-packet draining, so the
	 * handshake stays inside the Mac's ~5 s timeout (a synchronous
	 * ~600-decode feed takes 6-10 s and the Mac closes TCP mid-burst).
	 * Live AUs group into pending while feeding (m_queue_pkt gates the
	 * flush); after the cache, pending flushes in ts order so POC order
	 * holds. */
	GPtrArray *burst_cache_nalus;	/* owned; GByteArray elements */
	GArray *burst_cache_tiles;	/* parallel per-NAL tile indices */
	GArray *burst_cache_ts;		/* parallel per-NAL frame times */
	guint burst_cache_idx;
	gint burst_feeding;		/* 1 = async cache feed in progress */
	gint need_pending_flush;	/* 1 = flush pending after the cache */
	/* LTRP ack (reference _send_ltr_ack): Apple's encoder keys its
	 * long-term-reference ring on the per-frame DONL; the client acks
	 * the last cleanly-decoded tile-0 DONL via an RTCP APP (PT=204) on
	 * the video RTCP-mux port so the encoder uses it as a long-term
	 * reference (single-RTT recovery).  Without the ack the encoder
	 * falls back to full-IDR recovery = the persistent gray/flicker. */
	struct sockaddr_in video_src;	/* Mac's video source (RTCP-mux target) */
	gint have_video_src;
	guint32 ltr_last_acked;		/* last DONL acked (dedup; 0=none) */
	guint32 ltr_acks_sent;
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
	/* Async decode worker (HEVC): the RX thread reassembles AUs and
	 * enqueues them; this thread decodes/publishes so the RX thread
	 * never blocks on libavcodec (socket-overflow keyframe drops). */
	pthread_t flush_thread;
	gint flush_started;
	GQueue *flush_q;	/* MFlushTask* elements */
	GMutex flush_q_lock;
	GCond flush_q_cond;
	/* Worker telemetry (diagnosis 2026-12-07: 728 flushes -> 245 feeds). */
	guint fl_telem_enq;
	guint fl_telem_proc;
	guint fl_telem_drop_nodec;
	guint fl_telem_empty;		/* tasks that fed 0 NALs */
	guint fl_telem_qmax;		/* max queue depth */
	guint fl_telem_nalus_null;	/* reassembly produced no NALs */
	guint fl_telem_dropped;		/* tasks dropped by the queue cap */
	/* Per-task timing (find the 13.5 ms/task that caps the worker at
	 * ~74 AUs/s vs the Mac's ~156 AUs/s). */
	guint64 fl_time_total_us;
	guint64 fl_time_feed_us;
	guint64 fl_time_ack_us;
	guint64 fl_time_max_us;
	guint fl_time_n;
	gint64 fl_time_blit_us;		/* take_frame + m_blit_frame portion */
	/* Convert/publish thread (multi-tile HEVC): the decode worker hands
	 * raw YUV frames here; this thread does the sws YUV->BGRA + the
	 * canvas blit/swap.  Pipeline: the worker decodes frame N+1 while
	 * this converts frame N -> throughput 1/max(decode, convert). */
	pthread_t yuv_thread;
	gint yuv_started;
	MYuvSlot yuv_slots[8];	/* per-tile latest-wins (reference model) */
	gint yuv_rr;		/* convert-thread round-robin cursor */
	GMutex yuv_q_lock;	/* guards yuv_slots (name kept for history) */
	GCond yuv_q_cond;
	struct SwsContext *yuv_sws;	/* YUV444P->BGRA (convert thread only) */
	int yuv_sws_w, yuv_sws_h;
	guint8 *yuv_bgra;		/* conversion output (convert thread only) */
	gsize yuv_bgra_size;
	guint yuv_q_max;	/* max pending slots seen */
	guint yuv_dropped;	/* stale frames overwritten (latest-wins) */
	guint yuv_drain_n;	/* final-drain frame counter (teardown, item 8a) */
	guint64 yuv_conv_us;	/* item 1b: total YUV->BGRA convert time (µs) */
	guint yuv_conv_n;	/* item 1b: convert count */
	gint64 yuv_conv_max_us;	/* item 1b: worst single convert (µs) */

	/* fix-1/2: per-tile strip rings (see ArdTileRing above).  Convert
	 * thread pushes; the main-thread commit (ard_media_commit_strips)
	 * pops.  strip_lock guards the rings (convert pushes, commit pops);
	 * the commit nests buffer_mutex INSIDE strip_lock (consistent order —
	 * no path takes buffer_mutex -> strip_lock, so no inversion). */
	gint32 pts_rtp[1024];	/* feed pts -> RTP ts (parallel to pts_ring) */
	gint32 cur_feed_rtp_ts;	/* RTP ts of the AU being fed (flush task) */
	ArdTileRing tile_rings[8];
	GMutex strip_lock;
	gint strip_w, strip_h;		/* strip dims (uniform across tiles) */
	gint32 ts_step_est;		/* estimated RTP ts per frame (fix-3 lag) */
	/* fix-5 counters */
	guint strip_overwritten;	/* incoming frames dropped: ring full */
	guint64 commit_count;		/* commits performed */
	guint64 commit_tiles_total;	/* total tiles committed */
	gint commit_max_tiles;		/* max tiles in one commit */
	gint64 oldest_uncommitted_ms;	/* age of the oldest uncommitted strip */
	guint64 telem_last_commits;	/* baseline for the per-tick commit delta */
	/* Reconnect diagnostics: the legacy (single-tile / AVC) blit path
	 * bypasses the strip-ring/commit counters, so track it separately —
	 * a frozen lblit while vpkt climbs means frames decode but never
	 * reach the canvas (render path), vs vpkt frozen = Mac stopped. */
	guint64 legacy_blits;		/* legacy-path blits performed */
	gint64 last_legacy_blit_ms;	/* monotonic ms of the last legacy blit */
	gint raw_armed;		/* decoder raw_mode armed for this session */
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

	/* Late-retransmit diagnostics: RTP packets arriving for an AU that
	 * was already dropped + tombstoned — i.e. NACK retransmits landing
	 * after the repair window expired.  RX-thread-only (m_queue_pkt). */
	guint late_rt_pkts;
	guint64 late_rt_last_key;

	/* swscale (decoder dims != canvas dims). */
	struct SwsContext *sws_ctx;
	gint sws_w;
	gint sws_h;
	guint8 *scale_buf;
	gsize scale_len;

	guint64 recv_count;
};

/* Is this SSRC part of the adopted tier-0 tile group?  Callers hold
 * m->lock.  Multi-tile (tilesPerFrame=4): the group holds up to 4
 * consecutive SSRCs (one per tile).  Legacy single-tile: active_ssrc. */
static gint
m_ssrc_active_locked(ArdMedia *m, guint32 ssrc)
{
	gint i;

	if (!m->have_active)
		return 1;
	if (m->n_tile_ssrcs > 0) {
		for (i = 0; i < m->n_tile_ssrcs; i++)
			if (m->tile_ssrcs[i] == ssrc)
				return 1;
		return 0;
	}
	return m->active_ssrc == ssrc;
}

/* Tile index of an SSRC within the adopted group (position among the
 * sorted consecutive SSRCs = the reference's tile_idx).  -1 = single-
 * tile mode or unknown SSRC (→ legacy full-frame blit).  Locks internally
 * (tile_ssrcs is mutated by m_adopt_ssrc on the RX thread). */
static gint
m_ssrc_tile_idx(ArdMedia *m, guint32 ssrc)
{
	gint i, idx = -1;

	if (m->n_tile_ssrcs <= 1)
		return -1;
	g_mutex_lock(&m->lock);
	for (i = 0; i < m->n_tile_ssrcs; i++)
		if (m->tile_ssrcs[i] == ssrc) {
			idx = i;
			break;
		}
	g_mutex_unlock(&m->lock);
	return idx;
}

/* Forward declarations (defined later in this file). */
static void m_send_fir(ArdMedia *m, gint64 now);
static void m_detect_codec(ArdMedia *m, const guint8 *pay, gsize len);
static void m_probe_donl(ArdMedia *m, const guint8 *p, gsize n);
static void m_log_group_state(ArdMedia *m, guint64 key, const char *why);
static void m_harvest_hevc_params(ArdMedia *m, GPtrArray *nalus);
static void m_reharvest_avc(ArdMedia *m, GPtrArray *packets);
static void m_adopt_ssrc(ArdMedia *m, guint32 ssrc, gint64 now);
static void m_blit_frame(ArdMedia *m, const guint8 *bgra, int w, int h,
	gint tile);
static gint m_feed_nalu_tile(ArdMedia *m, const guint8 *nalu, gsize len,
	gint tile);
static guint32 m_first_donl(ArdMedia *m, GPtrArray *packets);
static void m_send_ltr_ack(ArdMedia *m, guint32 donl);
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
	/* Item 6: a NEW error means the storm is active — reset the FIR
	 * attempt counter so the consume cadence stays at the fast interval
	 * (the 4 s slow interval is for an idle, still-armed gate). */
	m->fir_attempts = 0;
	if (!m->gate_armed) {
		m->gate_armed = 1;
		m->gate_idr_observed = 0;
		m->gate_idr_at_ms = 0;
		m->fir_attempts = 0;
		m->fir_cap_warned = 0;
	}
	g_mutex_unlock(&m->lock);
}

/* Await-episode helpers (fix 2 + fix 5a/5b).
 * Fix 2: ALL tiles share one decoded-picture buffer (the DPB).  When
 * libavcodec hits a missing reference it inserts a grey stand-in picture
 * and logs it ONCE — another tile that references that picture later
 * finds the stand-in and decodes against it SILENTLY, inheriting the
 * grey with nothing flagging it until the next IDR ("a tile goes grey
 * and stays that way").  So missing-ref / corrupt / AU-drop events mark
 * ALL tiles awaiting re-root, not just the fed one.
 * Fix 5a: fl_telem_await_drop counts AUs dropped during the CURRENT
 * await episode (reset when the mask is first set; reported + reset on
 * clear) — the old cumulative value printed forever ("204 twice").
 * Fix 5b: one log point per episode — the first mark logs the reason,
 * the first clear logs the dropped count. */
static void
m_await_mark_all(ArdMedia *m, const char *reason)
{
	guint want;

	if (m->n_tile_ssrcs >= 8)
		want = 0xFFu;
	else if (m->n_tile_ssrcs > 1)
		want = (1u << m->n_tile_ssrcs) - 1u;
	else
		want = 1u;	/* single-tile / pre-adoption */

	if (m->tile_await_mask == 0) {
		m->fl_telem_await_drop = 0;	/* new episode */
		ARD_LOG("await: all tiles — %s", reason);
	}
	m->tile_await_mask = want;
}

static void
m_await_clear_log(ArdMedia *m, const char *reason)
{
	if (m->tile_await_mask == 0)
		return;
	ARD_LOG("await: %s — mask cleared (%u AUs dropped during await)",
		reason, m->fl_telem_await_drop);
	m->fl_telem_await_drop = 0;
	m->tile_await_mask = 0;
}

static void
m_gate_mark_idr(ArdMedia *m, gint64 now)
{
	g_mutex_lock(&m->lock);
	m->gate_idr_at_ms = now;
	if (m->gate_armed)
		m->gate_idr_observed = 1;
	g_mutex_unlock(&m->lock);
	/* An IDR landed -> the P-chain re-rooted; release the display gate so
	 * the first screen may present (clean). */
	m->display_gated = 0;
}

static void
m_gate_mark_clean(ArdMedia *m)
{
	gint64 now = m_now_ms();

	g_mutex_lock(&m->lock);
	/* Reference mark_clean: clearing recovery requires THREE things —
	 * an IDR observed, a frame published since, AND no "Could not find
	 * ref" concealment for _RECOVERY_QUIET_MS.  While the screen is
	 * silently gray the av_log concealment keeps firing, so the window
	 * never goes quiet until a real IDR lands.  Disarming on the first
	 * clean-after-keyframe frame (the old behavior) stopped the FIR
	 * while missing refs persisted -> permanent flicker. */
	if (m->gate_armed && m->gate_idr_observed &&
	    (m->gate_last_missing_ref_ms == 0 ||
	     now - m->gate_last_missing_ref_ms >= M_RECOVERY_QUIET_MS)) {
		m->gate_armed = 0;
		m->forceall_armed_ms = 0;	/* recovered → drop the pending escalation */
	}
	/* Display gate: release the first-screen hold only once an IDR has
	 * landed AND concealment has gone quiet, so the startup drop-induced
	 * grey frames never reach the screen (log 2026-12-10: flicker right
	 * after the first frame).  The 3 s timeout in m_blit_frame is the
	 * fallback if this never goes quiet. */
	if (m->display_gated && m->gate_idr_at_ms > 0 &&
	    (m->gate_last_missing_ref_ms == 0 ||
	     now - m->gate_last_missing_ref_ms >= M_RECOVERY_QUIET_MS))
		m->display_gated = 0;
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

/* Sort (ssrc<<32)|ts group keys: ts-major, ssrc order within one frame
 * time — the reference's (timestamp_index, tile_idx) feed order. For a
 * single SSRC this is plain RTP-timestamp order == decode order; for the
 * 4-tile mode all tiles of one frame time are fed consecutively, so
 * cross-tile P-references resolve against pictures already fed.
 * GHashTable iteration is non-deterministic, so the burst MUST sort
 * before feeding — the decoder needs NALs in frame_num (decode) order. */
static gint
m_u64_key_cmp(gconstpointer a, gconstpointer b)
{
	guint64 x = *(const guint64 *)a;
	guint64 y = *(const guint64 *)b;
	guint32 xt = (guint32)x, yt = (guint32)y;
	guint32 xs, ys;

	/* ts-major (reference feed order: (timestamp_index, tile_idx)):
	 * all tiles of one frame time first, then the next frame time.
	 * Cross-tile P-references then always resolve against pictures
	 * already fed. */
	if (xt != yt)
		return (xt > yt) - (xt < yt);
	xs = (guint32)(x >> 32);
	ys = (guint32)(y >> 32);
	return (xs > ys) - (xs < ys);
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
	/* Video offer by "video-mode": HEVC 4-tile (default) / HEVC 1-tile /
	 * AVC (single-tile forced).  All three share ARD_VIDEO_SSRC, so the
	 * SRTCP sender SSRC echoed below is valid for any mode. */
	gsize VS;
	const guint8 *voff;
	switch (s->video_mode) {
	case ARD_VIDEO_MODE_AVC:
		VS = ARD_VIDEO_OFFER_AVC_LEN;
		voff = ARD_VIDEO_OFFER_AVC;
		break;
	case ARD_VIDEO_MODE_HEVC_1T:
		VS = ARD_VIDEO_OFFER_1T_LEN;
		voff = ARD_VIDEO_OFFER_1T;
		break;
	case ARD_VIDEO_MODE_HEVC:
	default:
		VS = ARD_VIDEO_OFFER_LEN;
		voff = ARD_VIDEO_OFFER;
		break;
	}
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
	memcpy(b + vo + 92, voff, VS);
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
	GPtrArray *sorted;
	guint32 i;
	gint ok;

	(void)m; (void)key;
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
	g_ptr_array_free(sorted, FALSE);
	/* Anchor check REMOVED (first_seq == last_marker_seq+1): the
	 * degraded/TTL paths stamped marker_map in hash-iteration order, so
	 * once one AU took the evict path the anchor desynced and EVERY
	 * following AU failed completeness → 300 ms repair → evict →
	 * degraded → random anchor again … = permanent degraded mode
	 * (observed 2026-12-05 on a clean AP: 742 degraded AUs vs 132
	 * normal flushes, "entry_point_offset table is corrupted" flicker).
	 * Reference iShareScreen has no such check: AUs are fed as they
	 * complete (marker + internal contiguity) and libavcodec absorbs
	 * the ordering.  Strict ordering around genuinely damaged AUs is
	 * still enforced by earlier_block + repair deadlines. */
	return 1;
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
	/* Item 4 + fix 2: tie recovery to the drop — mark ALL tiles awaiting
	 * (the dropped AU's gap can propagate through the shared DPB to any
	 * tile) and pull a fresh IDR immediately (the normal 250 ms FIR
	 * rate-limit applies — an IDR already in flight covers the rest).
	 * Non-tile SSRCs (legacy/blacklisted) skip the FIR: nothing to
	 * re-root. */
	{
		gchar *rsn = g_strdup_printf("AU dropped (%s; %u packets)",
			reason, n_pkts);
		m_await_mark_all(m, rsn);
		g_free(rsn);
		if (m_ssrc_tile_idx(m, ssrc) >= 0)
			m_send_fir(m, m_now_ms());
	}
}

/* Degraded flush: an AU whose repair window expired WITHOUT completing,
 * but whose received packets are internally CONTIGUOUS (no seq holes) —
 * the signature of TAIL loss.  Observed 2026-12-05 on a lossy AP: every
 * keyframe >~160 pkts lost its last 34-52 pkts (incl. the marker pkt)
 * in one burst, and the host never retransmits video RTP (0 retransmits
 * in 11383 pkts — NACK is decorative there).  The old policy (drop any
 * incomplete AU) broke the decoder's DPB permanently on that link: every
 * following delta undecodable → frozen picture → FIR → next keyframe
 * loses its tail the same way → permanent artifacts ("can't do much
 * after login").
 * Instead: feed the reassembled (truncated) NALs — the decoder renders
 * an ~80% frame with edge concealment, refreshes the DPB, and the
 * deltas after it decode again.  Arm the gate afterwards so FIR keeps
 * pulling for a CLEAN keyframe; a complete AU flushes through the
 * normal path and disarms it on clean decode.  AUs with internal holes
 * (the flat-green risk the drop policy existed for) are NOT consumed
 * here — the caller drops them as before.
 * Returns 1 if the group was consumed (fed, or dropped-as-unmapped),
 * 0 if untouched (caller must m_drop_incomplete_group). */
static gint
m_degraded_flush_group(ArdMedia *m, guint64 key, gint64 now)
{
	guint32 ssrc = (guint32)(key >> 32);
	GPtrArray *grp, *packets;
	guint32 i;
	gint contiguous = 1, keep = 0;

	/* HEVC: marker-less AUs are permanent holes — drop, never feed
	 * (reference session.py: HEVC has no repair/degraded path; feeding
	 * stray fragments corrupts the decoder — "entry_point_offset table
	 * is corrupted" at session start, 2026-12-06).  With flush-at-marker
	 * the only HEVC groups reaching the evict sweep are marker-less. */
	if (m->is_hevc == 2)
		return 0;

	if (m->decoder == NULL)
		return 0;
	grp = (GPtrArray *)m_ht64_get(m->pending, key);
	if (grp == NULL)
		return 0;
	if ((guintptr)grp < 0x1000) {
		ARD_WARN("m_degraded_flush_group: peek→grp=%p key=0x%llx (corruption, skipping)",
			(gpointer)grp, (unsigned long long)key);
		return 0;
	}
	/* Tail-loss signature: no internal seq holes. */
	packets = m_sorted_group(grp);
	for (i = 0; i + 1 < packets->len; i++) {
		guint16 a = ((MPkt *)g_ptr_array_index(packets, i))->seq;
		guint16 b = ((MPkt *)g_ptr_array_index(packets, i + 1))->seq;
		if ((guint16)(b - a) > 1) {
			contiguous = 0;
			break;
		}
	}
	g_ptr_array_free(packets, FALSE);
	if (!contiguous)
		return 0;	/* internal hole → caller drops (flat-green risk) */

	/* Active-tile check (same policy as m_flush_group). */
	g_mutex_lock(&m->lock);
	keep = m_ssrc_active_locked(m, ssrc);
	g_mutex_unlock(&m->lock);
	if (!keep) {
		/* Unmapped SSRC: consume + drop silently (like flush does). */
		GPtrArray *g2 = m_ht64_steal(m->pending, key);
		if (g2 != NULL && (guintptr)g2 >= 0x1000)
			g_ptr_array_free(g2, TRUE);
		m_ht64_remove(m->arrival, key);
		m_ht64_remove(m->repair, key);
		{
			gint64 v = now;
			m_ht64_set(m->flushed, key, m_gint64_copy(&v));
		}
		return 1;
	}

	/* Consume + tombstone (late stragglers are then ignored). */
	grp = m_ht64_steal(m->pending, key);
	m_ht64_remove(m->arrival, key);
	m_ht64_remove(m->repair, key);
	{
		gint64 v = now;
		m_ht64_set(m->flushed, key, m_gint64_copy(&v));
	}
	if (grp == NULL || (guintptr)grp < 0x1000)
		return 0;

	packets = m_sorted_group(grp);
	ARD_LOG("AU degraded (%u pkts, tail lost, no marker) — feeding partial, DPB refresh",
		(unsigned)packets->len);
	/* Marker anchor self-heal (mirror m_drop_incomplete_group): no
	 * marker → REMOVE the anchor, else the next complete AU's
	 * first_seq==anchor+1 check fails forever and the stream would
	 * degrade-flush every AU from here on. */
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
		} else {
			m_ht32_remove(m->marker_map, ssrc);
		}
	}
	m_reharvest_avc(m, packets);
	{
		ArdBuf *bufs = g_new0(ArdBuf, MAX(packets->len, 1));
		GPtrArray *nalus;
		for (i = 0; i < packets->len; i++) {
			MPkt *p = g_ptr_array_index(packets, i);
			bufs[i].data = p->payload;
			bufs[i].len = p->len;
		}
		nalus = ard_reassemble_video(bufs, (gint)packets->len, 1,
			m->is_hevc == 2, (m->hevc_ap_donl == 2) ? 2 : 1, (m->hevc_fu_donl == 2) ? 2 : 1);
		g_free(bufs);
		if (nalus != NULL) {
			m_harvest_hevc_params(m, nalus);
			for (i = 0; i < nalus->len; i++) {
				GByteArray *nb = g_ptr_array_index(nalus, i);
				if (nb->len == 0)
					continue;
				REMMINA_PLUGIN_DEBUG("degraded: nalu[%u/%u] type=%u len=%u",
					i, (unsigned)nalus->len,
					(m->is_hevc == 2)
						? ((nb->data[0] >> 1) & 0x3F)
						: (nb->data[0] & 0x1F),
					(unsigned)nb->len);
				ard_decoder_feed_nalu(m->decoder, nb->data,
						      nb->len);
				/* Blit whatever the decoder produced — an
				 * ~80% frame beats a frozen screen.  NO gate
				 * calls here: a truncated IDR must not count
				 * as recovery (no mark_idr/mark_clean); the
				 * unconditional mark_error below keeps FIR
				 * pulling a CLEAN keyframe, and the normal
				 * complete-AU path disarms it on clean
				 * decode. */
				{
					/* Multi-tile pts routing WITHOUT the
					 * helper's mark_clean (a truncated IDR
					 * must not count as recovery — see
					 * above). */
					gint tile = m_ssrc_tile_idx(m, ssrc);
					gint multi = (m->is_hevc == 2 &&
						     m->n_tile_ssrcs > 1);
					const guint8 *bgra;
					int w, h;
					int64_t out_pts = -1;
					gint out_tile = -1;

					if (multi) {
						gint64 pts =
							(gint64)(++m->feed_pts);
						m->pts_ring[pts & 1023] = tile;
						ard_decoder_feed_nalu_pts(
							m->decoder, nb->data,
							nb->len, pts);
					} else {
						ard_decoder_feed_nalu(
							m->decoder, nb->data,
							nb->len);
					}
					if (ard_decoder_take_frame_pts(
						    m->decoder, &bgra, &w, &h,
						    &out_pts)) {
						if (multi && out_pts >= 0)
							out_tile =
								m->pts_ring[out_pts & 1023];
						m_blit_frame(m, bgra, w, h,
							    out_tile);
					}
				}
			}
			g_ptr_array_free(nalus, TRUE);
		}
	}
	g_ptr_array_free(packets, FALSE);
	g_ptr_array_free(grp, TRUE);
	m_gate_mark_error(m, now);
	return 1;
}

/* Extract the DONL (HEVC Decoding Order Number, 16-bit) from the first
 * packet of an AU carrying a usable one — the reference's nalu.first_donl.
 * Apple stamps every access unit with a DONL (+1 per frame in decode
 * order) and the encoder keys its long-term-reference ring on exactly this
 * value, so the LTRP ack must echo it.  Per Apple's RFC 7798 deviation the
 * DONL sits after the 2-byte NAL header (AP / single) or after the 1-byte
 * FU header (FU) — payload offsets 2 / 3.  Layout-gated on the probed
 * hevc_ap_donl / hevc_fu_donl (2 = no DONL).  Returns (guint32)-1 if none. */
static guint32
m_first_donl(ArdMedia *m, GPtrArray *packets)
{
	guint i;

	for (i = 0; i < packets->len; i++) {
		MPkt *mp = g_ptr_array_index(packets, i);
		const guint8 *pay = mp->payload;
		gsize n = mp->len;
		guint nt;

		if (n < 2)
			continue;
		nt = (pay[0] >> 1) & 0x3F;
		if (nt == 49) {		/* FU: hdr(2)+FU_hdr(1)+DONL(2) */
			if (m->hevc_fu_donl != 2 && n >= 5)
				return ((guint32)pay[3] << 8) | pay[4];
		} else if (nt == 48) {	/* AP: hdr(2)+DONL(2)+... */
			if (m->hevc_ap_donl != 2 && n >= 4)
				return ((guint32)pay[2] << 8) | pay[3];
		} else {		/* single NALU: hdr(2)+DONL(2)+data */
			if (m->hevc_fu_donl != 2 && n >= 4)
				return ((guint32)pay[2] << 8) | pay[3];
		}
	}
	return (guint32)-1;
}

/* LTRP ack (reference _send_ltr_ack): RTCP APP (PT=204) carrying the last
 * cleanly-decoded tile-0 DONL, SRTCP-protected on the video RTCP-mux port
 * (the Mac's video source).  Apple's encoder maps the acked DONL to a
 * long-term-reference token and uses it for single-RTT recovery on loss;
 * without it (or with a non-DONL value) the encoder falls back to full-IDR
 * recovery — the persistent gray/flicker.  Dedup on change (DONL is 16-bit
 * and wraps ~18 min at 60 fps; ack on any change so acks resume after the
 * wrap). */
static void
m_send_ltr_ack(ArdMedia *m, guint32 donl)
{
	guint8 pkt[16];
	guint8 *prot = NULL;
	gsize out_len = 0;
	static gint ltr_ack_enabled = -1;

	/* TEST switch (ARD_LTR_ACK=0): the ack flips the Mac to LTR-based
	 * recovery (it stops sending keyframes).  If our DPB does not retain
	 * the long-term refs, that recovery fails — this isolates the ack's
	 * effect on the missing-ref count. */
	if (ltr_ack_enabled < 0) {
		const gchar *e = g_getenv("ARD_LTR_ACK");
		ltr_ack_enabled = (e == NULL || g_strcmp0(e, "0") != 0) ? 1 : 0;
	}
	if (!ltr_ack_enabled)
		return;
	if (m->srtcp_tx == NULL || m->udp_video < 0 || !m->have_video_src)
		return;
	if (donl == m->ltr_last_acked)
		return;
	m->ltr_last_acked = donl;

	/* [0]=0x80 V=2 P=0 RC=0; [1]=0xcc PT=204 (APP); [2:4]=len=3 words;
	 * [4:8]=sender ssrc; [8:12]=5 (APP name/subtype); [12:16]=DONL. */
	pkt[0] = 0x80;
	pkt[1] = 0xcc;
	pkt[2] = 0x00; pkt[3] = 0x03;
	pkt[4] = (guint8)((ARD_VIDEO_SSRC >> 24) & 0xff);
	pkt[5] = (guint8)((ARD_VIDEO_SSRC >> 16) & 0xff);
	pkt[6] = (guint8)((ARD_VIDEO_SSRC >> 8) & 0xff);
	pkt[7] = (guint8)(ARD_VIDEO_SSRC & 0xff);
	pkt[8] = 0x00; pkt[9] = 0x00; pkt[10] = 0x00; pkt[11] = 0x05;
	pkt[12] = (guint8)((donl >> 24) & 0xff);
	pkt[13] = (guint8)((donl >> 16) & 0xff);
	pkt[14] = (guint8)((donl >> 8) & 0xff);
	pkt[15] = (guint8)(donl & 0xff);

	prot = ard_srtcp_protect(m->srtcp_tx, pkt, sizeof(pkt), &out_len);
	if (prot == NULL)
		return;
	/* MSG_DONTWAIT: udp_video is a BLOCKING socket; on a congested AP
	 * the send buffer can fill and sendto would stall the decode worker
	 * (best-effort ack — drop it instead). */
	sendto(m->udp_video, prot, out_len, MSG_DONTWAIT,
	       (struct sockaddr *)&m->video_src, sizeof(m->video_src));
	g_free(prot);
	m->ltr_acks_sent++;
	if ((m->ltr_acks_sent & 0x3F) == 1)
		ARD_LOG("ltr: ack #%u DONL=%u -> %s (video mux port)",
			m->ltr_acks_sent, donl,
			inet_ntoa(m->video_src.sin_addr));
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

	/* Missing-ref recovery — AVC-only here.  The HEVC async path does
	 * this on the decode worker (m_flush_task_run), where the av_log
	 * counter accumulates from that thread's own feeds. */
	if (m->is_hevc != 2) {
		gint nbad = ard_decoder_missing_ref_reset();
		if (nbad > 0) {
			ARD_LOG("decoder: %d missing-ref/bad-NAL event(s) — arming recovery gate (FIR)",
				nbad);
			/* Key the recovery-quiet window off THIS (the
			 * unreliable "Could not find ref" signal) — reference
			 * mark_clean / _RECOVERY_QUIET_S. */
			m->gate_last_missing_ref_ms = m_now_ms();
			m_gate_mark_error(m, m_now_ms());
		}
	}

	/* Diagnostic: normal-path flush attribution (HEVC flicker hunt —
	 * pairs with the evict[...] lines from m_log_group_state). */
	if (packets->len > 0) {
		guint32 i;
		guint16 lo = 0xffff, hi = 0;
		for (i = 0; i < packets->len; i++) {
			MPkt *p = g_ptr_array_index(packets, i);
			if (p->seq < lo)
				lo = p->seq;
			if (p->seq > hi)
				hi = p->seq;
		}
		REMMINA_PLUGIN_DEBUG("flushed: ssrc=0x%08x ts=0x%x seq=%u..%u pkts=%u",
			(guint32)(key >> 32), (guint32)(key & 0xFFFFFFFFu),
			(unsigned)lo, (unsigned)hi, (unsigned)packets->len);
	}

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
		keep = m_ssrc_active_locked(m, ssrc);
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

	/* Item 3: HEVC marker-time INCOMPLETE — a REORDERED fragment may
	 * still be in flight (observed 2026-12-11: tile 2's late packet
	 * arrived 0 ms after the drop decision).  HOLD the group for a
	 * short window instead of dropping: it was stolen + tombstoned at
	 * entry, so restore it into pending and put it under a short repair
	 * deadline.  The seq tracker already NACKed the missing fragments.
	 * If a late packet completes it, that packet's m_queue_pkt re-flushes
	 * the group (any_marker still set, repair entry removed); otherwise
	 * evict's repair-expiry drops it through the normal path. */
	/* Marker-time INCOMPLETE hold — DISABLED for HEVC (user log
	 * 2026-12-11: 10 holds, ZERO repairs).  The Mac does NOT retransmit
	 * video RTP, so a marker-time gap is real loss, not reorder: holding
	 * the AU 25 ms only delays the drop and never repairs it.  Incomplete
	 * HEVC groups therefore fall through to the normal reassemble + drop
	 * path below (which carries the item-4 per-tile await + FIR
	 * recovery).  The hold machinery is removed; re-add it only if a
	 * repair (late original fragment) is ever observed on the wire. */

	/* Reharvest 0x92 config NALs (C v1: always scan; self-healing). */
	m_reharvest_avc(m, packets);

	{
		ArdBuf *bufs = g_new0(ArdBuf, MAX(packets->len, 1));
		for (i = 0; i < packets->len; i++) {
			MPkt *p = g_ptr_array_index(packets, i);
			bufs[i].data = p->payload;
			bufs[i].len = p->len;
		}
		nalus = ard_reassemble_video(bufs, (gint)packets->len, 0,
			m->is_hevc == 2, (m->hevc_ap_donl == 2) ? 2 : 1, (m->hevc_fu_donl == 2) ? 2 : 1);
		g_free(bufs);
	}
	/* Extract the AU's DONL NOW: `packets` (and `grp`, the sole owner of
	 * the MPkt objects) are freed immediately below, but the LTRP-ack
	 * hook after the feed loop needs this value.  (Reading `packets`
	 * there was a use-after-free — the 2026-12-06 core dump.) */
	guint32 au_donl = (m->is_hevc == 2) ? m_first_donl(m, packets)
					   : (guint32)-1;
	g_ptr_array_free(packets, FALSE);
	/* `packets` view is done — now the sole owner of the MPkt objects
	 * is `grp`; free it (frees each MPkt via m_mpkt_free). */
	g_ptr_array_free(grp, TRUE);

	if (incomplete || nalus == NULL) {
		/* Diagnostic: a group whose marker arrived while fragments
		 * were still missing (reorder) or never fully arrived (loss)
		 * — dropped here. Counted to tell reorder-drops from
		 * tail-loss-drops (2026-12-06 flicker hunt). */
		if (incomplete)
			REMMINA_PLUGIN_DEBUG("flush: INCOMPLETE group at marker — dropped (ts=0x%x)",
				(guint32)(key & 0xFFFFFFFFu));
		else {
			m->fl_telem_nalus_null++;
			if (m->fl_telem_nalus_null <= 5)
				ARD_LOG("flush: reassemble produced NO NALs — dropped (ssrc=0x%08x ts=0x%x)",
					(guint32)(key >> 32), (guint32)(key & 0xFFFFFFFFu));
		}
		if (nalus != NULL)
			g_ptr_array_free(nalus, TRUE);
		return;
	}

	if (m->is_hevc == 2) {
		/* Async decode: hand the reassembled AU to the worker thread.
		 * The RX thread must NOT block on libavcodec — a synchronous
		 * keyframe decode stalls it 50-100 ms, the 208 KB socket rmem
		 * overflows in ~83 ms at 20 Mbps, and keyframes are dropped
		 * before the decoder sees them (pcap-confirmed 2026-12-07). */
		MFlushTask *t = g_new0(MFlushTask, 1);
		t->nalus = nalus;
		t->key = key;
		t->ssrc = ssrc;
		t->tile = m_ssrc_tile_idx(m, ssrc);
		t->au_donl = au_donl;
		t->now = now;
		/* Telemetry: what did reassembly actually produce? (first 20
		 * + every 100th — cheap; answers "empty NALs vs worker
		 * backlog" for the 728-flushes/245-feeds gap). */
		m->fl_telem_enq++;
		{
			guint qd = g_queue_get_length(m->flush_q);
			if (qd > m->fl_telem_qmax)
				m->fl_telem_qmax = qd;
			if (m->fl_telem_enq <= 20 || (m->fl_telem_enq % 100) == 0) {
				GString *nl = g_string_new(NULL);
				guint k;
				for (k = 0; k < nalus->len && k < 6; k++) {
					GByteArray *nb = g_ptr_array_index(nalus, k);
					if (nb == NULL || nb->len == 0 || nb->data == NULL) {
						g_string_append(nl, k ? ",0:0" : "0:0");
						continue;
					}
					g_string_append_printf(nl, "%s%u:%u",
						k ? "," : "",
						((nb->data[0] >> 1) & 0x3F),
						(unsigned)nb->len);
				}
				ARD_LOG("flush: ENQ #%u ssrc=0x%08x ts=0x%x nalus=%u q=%u nals=[%s]",
					m->fl_telem_enq, ssrc,
					(guint32)(key & 0xFFFFFFFFu),
					nalus->len, qd, nl->str);
				g_string_free(nl, TRUE);
			}
		}
		g_mutex_lock(&m->flush_q_lock);
		{
			gint dropped = 0;
			gint pre_len = (gint)g_queue_get_length(m->flush_q);
			while ((gint)g_queue_get_length(m->flush_q) >= M_FLUSHQ_CAP) {
				MFlushTask *old = g_queue_pop_head(m->flush_q);
				if (old != NULL) {
					if (old->nalus != NULL)
						g_ptr_array_free(old->nalus, TRUE);
					g_free(old);
					dropped++;
				}
			}
			g_queue_push_tail(m->flush_q, t);
			{
				guint qd = g_queue_get_length(m->flush_q);
				if (qd > m->fl_telem_qmax)
					m->fl_telem_qmax = qd;
			}
			g_cond_signal(&m->flush_q_cond);
			g_mutex_unlock(&m->flush_q_lock);
			if (dropped > 0) {
				m->fl_telem_dropped += (guint)dropped;
				ARD_LOG("flush: queue cap — dropped %d (pre-len=%d total=%u) — re-root: all tiles await + FIR",
					dropped, pre_len, m->fl_telem_dropped);
				/* Item 2: a dropped AU silently breaks its tile's
				 * P-chain — and every tile that references it.
				 * Instead of only arming the (rate-limited, slow)
				 * gate: mark ALL tiles awaiting — their P-frames are
				 * dropped, not fed into the broken chain — and pull a
				 * fresh IDR.  The await mask clears when the IRAP
				 * lands (shared DPB).
				 * FIR rate-limit NOT bypassed: the post-seed socket
				 * dump can overflow the queue dozens of times in a
				 * row (196 drops observed 2026-12-11) — bypassing
				 * would spam the Mac with one FIR per drop.  The
				 * 250 ms limiter still makes the FIRST drop's FIR
				 * immediate, and the gate's 400 ms consume cadence
				 * keeps re-pulling while the storm lasts.
				 * Outside the queue lock (gate takes m->lock). */
				m_await_mark_all(m,
					"queue cap overflow (oldest AU dropped)");
				m_gate_mark_error(m, m_now_ms());
				m_send_fir(m, m_now_ms());
			}
		}
		return;
	}
	m_harvest_hevc_params(m, nalus);	/* no-op for AVC */
	{
		/* All NALs of this AU belong to the group's tile. */
		gint tile = m_ssrc_tile_idx(m, ssrc);
		gint clean_blitted = 0;
		for (i = 0; i < nalus->len; i++) {
			GByteArray *nb = g_ptr_array_index(nalus, i);
			if (nb->len == 0)
				continue;
			REMMINA_PLUGIN_DEBUG("flush: nalu[%u/%u] type=%u len=%u",
				i, (unsigned)nalus->len,
				(m->is_hevc == 2)
					? ((nb->data[0] >> 1) & 0x3F)
					: (nb->data[0] & 0x1F),
				(unsigned)nb->len);
			if ((m->is_hevc == 2)
				? ard_nal_is_keyframe_hevc(nb->data, nb->len)
				: ((nb->data[0] & 0x1F) == 5))
				m_gate_mark_idr(m, m_now_ms());
			if (m_feed_nalu_tile(m, nb->data, nb->len, tile) == 1)
				clean_blitted = 1;
			/* A decoded frame reported decode_error_flags (truncated
			 * slice / bad reference): the decoder froze on the last
			 * good frame — arm the loss-recovery gate so a FIR /
			 * force-all brings a clean IDR. (reference quality_gate.) */
			if (ard_decoder_last_corrupt(m->decoder))
				m_gate_mark_error(m, m_now_ms());
		}
		/* LTRP ack (reference _send_ltr_ack): tile 0 is the anchor
		 * SSRC carrying IDRs; ack its last cleanly-decoded DONL so
		 * Apple's encoder uses it as a long-term reference
		 * (single-RTT recovery instead of the full-IDR fallback =
		 * the persistent gray/flicker).  Only on a clean blit —
		 * concealment-suppressed frames are not acked. */
		if (m->is_hevc == 2 && tile == 0 && clean_blitted &&
		    au_donl != (guint32)-1)
			m_send_ltr_ack(m, au_donl);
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

	{
		gint64 *ft = (gint64 *)m_ht64_get(m->flushed, key);
		if (ft != NULL) {
			/* Packet for an already-dropped + tombstoned AU — almost
			 * certainly a NACK retransmit that landed after the repair
			 * window (M_REPAIR_WAIT_MS) expired.  Log the FIRST late
			 * packet of each AU with its delay-since-drop: ground truth
			 * for whether the host retransmits video RTP at all, and
			 * how late it is relative to our repair window. */
			m->late_rt_pkts++;
			if (key != m->late_rt_last_key) {
				m->late_rt_last_key = key;
				ARD_LOG("rt: late packet for flushed AU key=0x%llx "
					"seq=%u +%lld ms after drop (total late=%u)",
					(unsigned long long)key, (unsigned)seq,
					(long long)(now - *ft),
					(unsigned)m->late_rt_pkts);
			}
			return;
		}
	}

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

	/* HEVC: flush at marker — reference architecture (session.py
	 * _queue_video_group_packet: `if self._video_codec != "avc":
	 * self._flush_group(key); return`).  The anchor/repair/earlier_block
	 * machinery below is AVC-ONLY: it holds healthy AUs behind damaged
	 * ones waiting for a NACK repair that never succeeds (the host does
	 * not retransmit video RTP), then TTL-releases them late and out of
	 * order — "Could not find ref with POC" ×3430 + "Duplicate POC"
	 * flicker (observed 2026-12-06, bad AP).  libavcodec absorbs the
	 * ordering; marker-less HEVC groups are evicted as permanent holes
	 * and never fed (m_degraded_flush_group is AVC-only). */
	if (m->is_hevc == 2) {
		m_ht64_remove(m->repair, key);
		/* Async burst-cache feed in progress: leave the group in
		 * pending (do NOT flush) — the cache must finish first so
		 * POC order holds; m_flush_pending_all drains pending in
		 * ts order afterwards. */
		if (!m->burst_feeding) {
			m_flush_group(m, key, now);
			m_flush_ready_groups(m, ssrc);
		}
		return;
	}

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
		if (now >= *(gint64 *)v) {
			g_array_append_val(to_drop, key);
			m_log_group_state(m, key, "repair-expired");
		}
	}
	/* 2) arrival TTL (only groups not under repair) — collect keys. */
	g_hash_table_iter_init(&it, m->arrival);
	while (g_hash_table_iter_next(&it, &k, &v)) {
		guint64 key = *(guint64 *)k;
		if (m_ht64_get(m->repair, key) != NULL)
			continue;
		if (now - *(gint64 *)v > M_PENDING_TTL_MS) {
			g_array_append_val(to_drop, key);
			m_log_group_state(m, key, "arrival-TTL");
		}
	}
	/* 3) process collected drops (may modify m->repair/m->arrival/m->flushed).
	 * Internally-contiguous incomplete AUs (TAIL loss — a burst overflowed
	 * the path and the host does not retransmit video RTP) are fed as
	 * degraded partials instead of dropped, so the DPB refreshes and the
	 * following deltas decode again (m_degraded_flush_group).  Holey AUs
	 * fall through to the normal drop. */
	for (i = 0; i < to_drop->len; i++) {
		guint64 key = g_array_index(to_drop, guint64, i);
		m_note_affected(affected, (guint32)(key >> 32));
		/* Complete-but-stale group: it was BLOCKED (earlier_block behind
		 * a repairing/marker-less earlier group) and never got its own
		 * completeness check run — its data is fine. Flush it through
		 * the normal path instead of degrading it. (2026-12-05: 711
		 * healthy AUs were arrival-TTL-collected and degraded-flushed
		 * purely because of this.) */
		{
			GPtrArray *cgrp = (GPtrArray *)m_ht64_get(m->pending, key);
			if (cgrp != NULL && (guintptr)cgrp >= 0x1000 &&
			    m_group_complete(m, key, cgrp)) {
				REMMINA_PLUGIN_DEBUG("evict: complete group "
					"(was blocked) — normal flush ts=0x%x",
					(guint32)(key & 0xFFFFFFFFu));
				m_flush_group(m, key, now);
				continue;
			}
		}
		if (!m_degraded_flush_group(m, key, now))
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

/* Send FIR/PLI/legacy-FIR compounds to an EXPLICIT target SSRC list.
 * Extracted from m_send_fir so the initial burst can fire a FIR DURING
 * the drain (item 4) — before tiles are adopted / have_active is set.
 * One compound per target: the daemon reads the FIR's media-SSRC field
 * and multi-FCI packets are unproven on the wire. */
static void
m_send_fir_targets(ArdMedia *m, const guint32 *targets, gint n_targets,
	guint32 seq)
{
	GByteArray *compound, *rr8, *fir, *pli, *legacy;
	gsize out_len = 0;
	guint8 *prot = NULL;
	gint ti;

	if (m->srtcp_tx == NULL || m->udp_ctrl < 0)
		return;
	for (ti = 0; ti < n_targets; ti++) {
		guint32 target = targets[ti];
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
			continue;
		m_sendto_ctrl(m, prot, out_len);
		g_free(prot);
	}
}

static void
m_send_fir(ArdMedia *m, gint64 now)
{
	guint32 targets[8];
	gint n_targets = 1, ti;
	guint32 seq;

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
	/* Multi-tile: FIR/PLI EVERY tile SSRC.  Tiles 1-3 are P-only — the
	 * host only re-roots the SSRC a FIR names, so a primary-only FIR
	 * leaves the other strips' reference chains broken forever (the
	 * reference documents exactly this: "tiles 1-3 are P-only; the host
	 * won't send them their own IDR" ... and its force-IDR-ALL action
	 * "ALWAYS clears the persistent gray, where the targeted auto-FIR
	 * (tile 0 / bad tiles only) doesn't"). */
	if (m->n_tile_ssrcs > 1) {
		n_targets = m->n_tile_ssrcs;
		if (n_targets > 8)
			n_targets = 8;
		for (ti = 0; ti < n_targets; ti++)
			targets[ti] = m->tile_ssrcs[ti];
	} else {
		targets[0] = m->active_ssrc;
	}
	seq = (guint32)(m->tx_tick & 0xFF);
	g_mutex_unlock(&m->lock);

	m_send_fir_targets(m, targets, n_targets, seq);
	ARD_LOG("FIR sent (tick %" G_GUINT32_FORMAT ", %d target(s))",
		m->tx_tick, n_targets);
}

/* HEVC stream dump facility (ARD_HEVC_DUMP=<path>): section 1 = first
 * raw FU fragment payloads (hex — settles the DONL question offline:
 * identical p[3:5] across fragments of one AU ⇒ DONL present), section 2
 * = first reassembled keyframe NAL (raw Annex-B — feed straight to
 * ffmpeg/hevc decoder). Diagnostic only; env unset = no-op. */
static void
m_hevc_dump(const gchar *tag, const guint8 *data, gsize len, gint raw)
{
	const gchar *path = g_getenv("ARD_HEVC_DUMP");
	static gint inited = 0;
	FILE *f;

	if (path == NULL)
		return;
	f = fopen(path, inited ? "a" : "w");
	if (f == NULL)
		return;
	inited = 1;
	if (tag != NULL)
		fprintf(f, "== %s (%zu bytes)\n", tag, len);
	if (raw) {
		fwrite(data, 1, len, f);
		fputc('\n', f);
	} else {
		gsize i;
		for (i = 0; i < len && i < 64; i++)
			fprintf(f, "%02x ", data[i]);
		fputc('\n', f);
	}
	fclose(f);
}

/* Diagnostic: dump one pending group's state at evict collection — which
 * AUs take the degraded/drop path and why (2026-12-05 HEVC flicker hunt:
 * 67% of good-AP AUs were degraded-flushed). */
static void
m_log_group_state(ArdMedia *m, guint64 key, const char *why)
{
	guint32 ssrc = (guint32)(key >> 32);
	GPtrArray *grp = (GPtrArray *)m_ht64_get(m->pending, key);

	if (grp == NULL || (guintptr)grp < 0x1000) {
		REMMINA_PLUGIN_DEBUG("evict[%s]: key=0x%llx (no group)", why,
			(unsigned long long)key);
		return;
	}
	{
		GPtrArray *sp = m_sorted_group(grp);
		guint32 i;
		guint16 lo = 0xffff, hi = 0;
		gint markers = 0;
		for (i = 0; i < sp->len; i++) {
			MPkt *p = g_ptr_array_index(sp, i);
			if (p->seq < lo)
				lo = p->seq;
			if (p->seq > hi)
				hi = p->seq;
			if (p->marker)
				markers++;
		}
		REMMINA_PLUGIN_DEBUG("evict[%s]: ssrc=0x%08x ts=0x%x seq=%u..%u pkts=%u markers=%d complete=%d",
			why, ssrc, (guint32)(key & 0xFFFFFFFFu),
			(unsigned)lo, (unsigned)hi, (unsigned)grp->len, markers,
			m_group_complete(m, key, grp));
		g_ptr_array_free(sp, FALSE);
	}
}

/* Stream codec detection: the first unambiguous video packet tells AVC
 * (FU-A/FU-B indicator types 28/29) from HEVC (Apple's AP/FU types 48/49
 * under the 2-byte-header interpretation). 0x92 CONFIG packets and
 * single-NAL packets are skipped (ambiguous / not fragmentation).
 * Tri-state: 0=unknown, 1=AVC, 2=HEVC. */
static void
m_detect_codec(ArdMedia *m, const guint8 *pay, gsize len)
{
	if (m->is_hevc != 0 || pay == NULL || len < 2)
		return;
	if (pay[0] == ARD_APPLE_CONFIG_MARK)
		return;
	{
		guint t_avc = pay[0] & 0x1F;
		guint t_hevc = (pay[0] >> 1) & 0x3F;
		if (t_avc == ARD_H264_NAL_FU_A || t_avc == ARD_H264_NAL_FU_B) {
			m->is_hevc = 1;
			ARD_LOG("codec: stream = AVC (FU indicator %u)", t_avc);
		} else if (t_hevc == ARD_HEVC_NAL_AGGREGATION ||
			   t_hevc == ARD_HEVC_NAL_FRAGMENTATION) {
			m->is_hevc = 2;
			ARD_LOG("codec: stream = HEVC (Apple AP/FU %u)",
				t_hevc);
		}
	}
}

/* HEVC AP/FU layout probe.  Apple's HEVC RTP carries a 2-byte DONL after
 * the NAL header (reference format) when LTRP is ON — the DONL exists to
 * ack long-term references.  Current Apple streams carry DONL (the probe
 * latches "DONL + sizes, LTRP on") and we ack via m_send_ltr_ack.  A
 * sizes-only layout (no DONL) was observed once (2026-12-05: the first AP
 * packet was  60 01 | 00 17 | 40 01 ... i.e. size(2)=23 at p[2:4] + VPS
 * header (40 01) at p[4]); reading it as DONL parsed a bogus 16385 "size"
 * at p[4:6] and dropped the whole param AP → starve: missing-param-sets.
 * The AP's sub-NALU sizes are self-validating, so probe the first AP
 * packet once and latch the layout for the whole stream (FU/single follow
 * it).  ARD_HEVC_DONL=1|2 overrides. */
static void
m_probe_donl(ArdMedia *m, const guint8 *p, gsize n)
{
	static gint env_ap = -1, env_fu = -1;

	if (m->hevc_ap_donl != 0 || p == NULL || n < 8)
		return;
	{
		guint nt = (p[0] >> 1) & 0x3F;
		guint16 s_donl, s_nodonl;

		if (env_ap < 0) {
			const gchar *e = g_getenv("ARD_HEVC_AP_DONL");
			env_ap = (e != NULL) ? atoi(e) : 0;
			e = g_getenv("ARD_HEVC_FU_DONL");
			env_fu = (e != NULL) ? atoi(e) : 0;
		}
		if (env_ap == 1 || env_ap == 2)
			m->hevc_ap_donl = env_ap;
		else if (nt == 48) {
			/* only AP packets are self-describing */
			s_donl = (n >= 6)
				? (guint16)((p[4] << 8) | p[5]) : 0;
			s_nodonl = (guint16)((p[2] << 8) | p[3]);
			/* Valid layout: size > 0 and header + size fits
			 * the packet. DONL layout checked first (reference
			 * default). */
			if (s_donl > 0 && 6 + s_donl <= n) {
				m->hevc_ap_donl = 1;
				ARD_LOG("hevc: AP layout = DONL + sizes "
					"(reference format, LTRP on)");
			} else if (s_nodonl > 0 && 4 + s_nodonl <= n) {
				m->hevc_ap_donl = 2;
				ARD_LOG("hevc: AP layout = sizes only, "
					"NO DONL (LTRP off?)");
			} else {
				m->hevc_ap_donl = 1;
				ARD_LOG("hevc: AP layout ambiguous "
					"(donl-size=%u nodonl-size=%u n=%u) "
					"— defaulting to DONL",
					(unsigned)s_donl,
					(unsigned)s_nodonl, (unsigned)n);
			}
		} else {
			return;	/* not an AP yet — probe later packets */
		}
		/* FU layout: env override, else follow the AP probe. */
		if (env_fu == 1 || env_fu == 2)
			m->hevc_fu_donl = env_fu;
		else
			m->hevc_fu_donl = m->hevc_ap_donl;
		ARD_LOG("hevc: layouts latched ap=%d fu=%d",
			m->hevc_ap_donl, m->hevc_fu_donl);
	}
}

/* In-band HEVC param sets (VPS/SPS/PPS NALUs from reassembled AUs —
 * reference iShareScreen gather_initial_burst; Apple's HEVC stream
 * carries them in-band, NOT via 0x92 avcC). First-of-each cache; an SPS
 * change re-roots the decoder (reconfig). Installs via
 * ard_decoder_set_params_hevc once VPS+SPS are present. */
static void
m_harvest_hevc_params(ArdMedia *m, GPtrArray *nalus)
{
	guint32 i;

	if (m->is_hevc != 2 || nalus == NULL || m->hevc_pps == NULL)
		return;
	for (i = 0; i < nalus->len; i++) {
		GByteArray *nb = g_ptr_array_index(nalus, i);
		guint t;

		if (nb == NULL || nb->len < 2)
			continue;
		t = (nb->data[0] >> 1) & 0x3F;
		if (t == ARD_HEVC_NAL_VPS) {
			/* Replace on content change (gap 7): the old code
			 * kept the FIRST VPS forever — a re-configured encoder
			 * (new resolution / curtain change) leaves a stale VPS
			 * in the extradata. */
			gint vsame = (m->hevc_vps != NULL &&
				m->hevc_vps->len == nb->len &&
				memcmp(m->hevc_vps->data, nb->data,
					nb->len) == 0);
			if (!vsame) {
				ARD_LOG("hevc: VPS harvested (%u B%s)",
					(unsigned)nb->len,
					m->hevc_vps != NULL ? ", replaced" : "");
				ard_bafree(&m->hevc_vps);
				m->hevc_vps = g_byte_array_ref(nb);
				if (m->hevc_sps != NULL)
					m->hevc_params_ok = 0;	/* re-install */
			}
		} else if (t == ARD_HEVC_NAL_SPS) {
			gint same = (m->hevc_sps != NULL &&
				m->hevc_sps->len == nb->len &&
				memcmp(m->hevc_sps->data, nb->data,
					nb->len) == 0);
			if (!same) {
				ARD_LOG("hevc: SPS harvested (%u B%s)",
					(unsigned)nb->len,
					m->hevc_sps != NULL ? ", reconfig" : "");
				ard_bafree(&m->hevc_sps);
				m->hevc_sps = g_byte_array_ref(nb);
				if (m->hevc_vps != NULL)
					m->hevc_params_ok = 0;	/* re-root */
			}
		} else if (t == ARD_HEVC_NAL_PPS && nb->len >= 3) {
			/* Key by pps_id (gap 7, reference): a re-sent PPS
			 * with the same id but NEW content must REPLACE the
			 * stale entry — byte-dedup would keep the old one and
			 * the decoder would parse slices with stale params.
			 * HEVC PPS: 2-byte NAL header; pps_id = the low 12
			 * bits after the 6-bit nal_unit_type. */
			gint pps_id = (gint)((((guint32)nb->data[0] & 0x01) << 11) |
					     ((guint32)nb->data[1] >> 5));
			gint found = 0;
			guint32 k;
			for (k = 0; k < m->hevc_pps->len; k++) {
				GByteArray *pp =
					g_ptr_array_index(m->hevc_pps, k);
				gint pid;
				if (pp == NULL || pp->len < 3)
					continue;
				pid = (gint)((((guint32)pp->data[0] & 0x01) << 11) |
					     ((guint32)pp->data[1] >> 5));
				if (pid != pps_id)
					continue;
				found = 1;
				if (pp->len == nb->len &&
				    memcmp(pp->data, nb->data, nb->len) == 0)
					break;	/* identical — keep */
				ARD_LOG("hevc: PPS id=%d re-sent with new content — replacing",
					pps_id);
				g_byte_array_unref(pp);
				g_ptr_array_index(m->hevc_pps, k) =
					g_byte_array_ref(nb);
				m->hevc_params_ok = 0;	/* re-install */
				break;
			}
			if (!found && m->hevc_pps->len < 8)
				g_ptr_array_add(m->hevc_pps,
					g_byte_array_ref(nb));
		}
	}
	if (m->hevc_params_ok || m->hevc_vps == NULL ||
	    m->hevc_sps == NULL || m->decoder == NULL)
		return;
	{
		const guint8 *pp[8];
		gsize pl[8];
		gint n = 0;
		guint32 k;
		for (k = 0; k < m->hevc_pps->len && n < 8; k++) {
			GByteArray *pb = g_ptr_array_index(m->hevc_pps, k);
			pp[n] = pb->data;
			pl[n] = pb->len;
			n++;
		}
		ard_decoder_set_params_hevc(m->decoder,
			m->hevc_vps->data, m->hevc_vps->len,
			m->hevc_sps->data, m->hevc_sps->len,
			pp, pl, n);
		m->hevc_params_ok = 1;
		ARD_LOG("hevc: params installed (vps=%u sps=%u pps=%d)",
			(unsigned)m->hevc_vps->len,
			(unsigned)m->hevc_sps->len, n);
	}
}

static void
m_reharvest_avc(ArdMedia *m, GPtrArray *packets)
{
	guint32 i;

	if (m->is_hevc == 2)
		return;	/* HEVC: param sets ride in-band (m_harvest_hevc_params) */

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
	gint i, is_tile = 0, add_tile = 0;

	g_mutex_lock(&m->lock);
	/* Already an adopted tile? */
	for (i = 0; i < m->n_tile_ssrcs; i++)
		if (m->tile_ssrcs[i] == ssrc) {
			is_tile = 1;
			break;
		}
	if (is_tile) {
		g_mutex_unlock(&m->lock);
		return;
	}
	/* Multi-tile group active: adopt SSRCs ADJACENT to the group (a tile
	 * whose packets started arriving late — Apple emits the tiles' SSRCs
	 * consecutively).  A FULLY new group (non-adjacent SSRCs) is handled
	 * by m_check_fresh_group() from the rx tick (fix 3) — it needs the
	 * whole candidate picture (a consecutive run) before swapping. */
	if (m->n_tile_ssrcs > 0) {
		gint adj = 0;
		for (i = 0; i < m->n_tile_ssrcs; i++)
			if ((guint32)(ssrc - m->tile_ssrcs[i]) == 1 ||
			    (guint32)(m->tile_ssrcs[i] - ssrc) == 1) {
				adj = 1;
				break;
			}
		if (!adj || m->n_tile_ssrcs >= 8) {
			g_mutex_unlock(&m->lock);
			return;
		}
		if (m->video_dec != NULL &&
		    ard_srtp_ssrc_count(m->video_dec, ssrc) < M_ADOPT_MIN_COUNT) {
			g_mutex_unlock(&m->lock);
			return;
		}
		add_tile = 1;
		/* Sorted insert (gap 7, reference sorts): tile index =
		 * position in ascending SSRC order = canvas strip order.
		 * Appending a late tile whose SSRC is LOWER than existing
		 * ones would map it to the wrong strip. */
		{
			gint pos = m->n_tile_ssrcs;
			for (i = 0; i < m->n_tile_ssrcs; i++)
				if (ssrc < m->tile_ssrcs[i]) {
					pos = i;
					break;
				}
			for (i = m->n_tile_ssrcs; i > pos; i--)
				m->tile_ssrcs[i] = m->tile_ssrcs[i - 1];
			m->tile_ssrcs[pos] = ssrc;
			m->n_tile_ssrcs++;
		}
		g_mutex_unlock(&m->lock);
		ARD_LOG("adopted late tile SSRC 0x%08x (group now %d, sorted)",
			ssrc, m->n_tile_ssrcs);
		return;
	}
	/* Legacy single-SSRC adoption. */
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
/*  Stall telemetry rings                                             */
/* ================================================================== */

static void
m_ring_push(gint64 *ring, guint *n, guint *w, gint64 ts)
{
	ring[*w] = ts;
	*w = (*w + 1) & (M_RING_CAP - 1);
	if (*n < M_RING_CAP)
		(*n)++;
}

/* Gap stats over the ring, chronological order.  Span = first→last ts. */
static void
m_ring_gaps(const gint64 *ring, guint n, guint w,
		gint64 *max_gap, gint64 *span, guint *g50, guint *g150, guint *g400)
{
	guint i;
	gint64 prev = 0;

	*max_gap = 0;
	*span = 0;
	*g50 = 0;
	*g150 = 0;
	*g400 = 0;
	if (n == 0)
		return;
	for (i = 0; i < n; i++) {
		gint64 ts = ring[(w - n + i) & (M_RING_CAP - 1)];
		if (i > 0) {
			gint64 gap = ts - prev;
			if (gap > *max_gap)
				*max_gap = gap;
			if (gap > 50)
				(*g50)++;
			if (gap > 150)
				(*g150)++;
			if (gap > 400)
				(*g400)++;
		}
		prev = ts;
	}
	*span = prev - ring[(w - n) & (M_RING_CAP - 1)];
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
/* Item 3: copy a tile's BGRA strip into the active canvas.  The caller
 * MUST hold buffer_mutex — the coherent commit copies several tiles under
 * ONE lock hold (+ ONE dirty), the legacy single-tile blit for one.
 * Returns 1 if the strip was copied. */
static gint
m_blit_strip_locked(ArdMedia *m, gint tile, const guint8 *bgra, int w, int h)
{
	ArdSession *s = m->s;

	if (s->argb == NULL || w <= 0 || h <= 0 || w != (int)s->server_w)
		return 0;
	{
		guint32 atw = s->server_w, ath = s->server_h;
		gint slot_h = m->tile_slot_h;
		gint origin_y, rows, r;
		if (slot_h <= 0) {
			slot_h = h;
			m->tile_slot_h = slot_h;
		}
		origin_y = tile * slot_h;
		if (origin_y < (gint)ath) {
			rows = h;
			if (rows > slot_h)
				rows = slot_h;
			if (origin_y + rows > (gint)ath)
				rows = (gint)ath - origin_y;
			for (r = 0; r < rows; r++)
				memcpy(s->argb +
				       ((gsize)(origin_y + r) * atw * 4),
				       bgra + ((gsize)r * w * 4),
				       (gsize)w * 4);
		}
		{
			gint64 bnow = m_now_ms();
			m->tile_blit_count[tile]++;
			m_ring_push(m->blit_ring, &m->blit_ring_n,
				&m->blit_ring_w, bnow);
			/* Stall watchdog / adoption discriminator: ANY
			 * published frame counts as "flowing". */
			m->last_frame_ms = bnow;
		}
		/* Present fidelity (fix b): record WHICH tiles changed so
		 * ard_redraw_poll exposes only their band. */
		if (tile >= 0 && tile < 8)
			s->dirty_tiles |= (1u << tile);
		s->dirty_slot_h = slot_h;
		return 1;
	}
}

static void
m_blit_frame(ArdMedia *m, const guint8 *bgra, int w, int h, gint tile)
{
	ArdSession *s = m->s;
	guint8 *stage;
	guint32 tw, th;
	gsize canvas;

	if (w <= 0 || h <= 0)
		return;
	/* Display gate: while gated, hold the first screen (don't blit) until a
	 * clean IDR lands (m_gate_mark_idr clears it) or the safety timeout
	 * elapses (show anyway).  Avoids presenting concealed/grey frames. */
	if (m->display_gated) {
		if (m_now_ms() > m->display_gate_deadline_ms)
			m->display_gated = 0;
		else
			return;
	}
	/* Reconnect diagnostics: count legacy (single-tile/AVC, tile<0)
	 * blits that actually pass the gate.  Frozen legacy_blits while
	 * vpkt climbs => frames decode but never reach the canvas; a
	 * gate=1 in qtick while legacy_blits is frozen => the gate is
	 * holding them. */
	if (tile < 0) {
		m->legacy_blits++;
		m->last_legacy_blit_ms = m_now_ms();
	}
	/* Multi-tile accumulation path (HEVC 4 tiles): write the tile strip
	 * DIRECTLY into the ACTIVE canvas (s->argb) under the render lock, so
	 * tiles ACCUMULATE into one canvas — the reference's persistent-texture
	 * model (gpu.py upload_tile writes each tile into the one texture).
	 * The old staging+swap path ping-ponged the two canvases per tile, so
	 * the canvas on_draw read only ever held HALF the tiles (alternating
	 * {0,2}/{1,3}) = the flicker (log-confirmed 2026-12-08: the blit-diag
	 * staging pointer alternated 0x..6a010 / 0x..735010 per blit).
	 *
	 * No swap and NO publishing flag: the strip copy holds buffer_mutex for
	 * its whole (short, ~0.3 ms) duration, so ard_cb_geometry's realloc —
	 * which runs under the SAME lock — is serialized against it, and
	 * geometry's publishing spin sees 0 (we never set it) = no deadlock.
	 * on_draw is serialized by the same lock (no tearing), and
	 * ard_redraw_poll marks the surface dirty before each repaint (no
	 * stale cairo cache). */
	if (tile >= 0) {
		pthread_mutex_lock(&s->buffer_mutex);
		if (m_blit_strip_locked(m, tile, bgra, w, h))
			s->dirty = 1;
		pthread_mutex_unlock(&s->buffer_mutex);
		return;
	}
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
		static int dg = 0;
		if (dg++ < 3)
			ARD_LOG("blit-diag: BAIL argb_stage NULL (tile=%d w=%d h=%d)",
				tile, w, h);
		pthread_mutex_unlock(&s->buffer_mutex);
		return;
	}
	{
		static int dg = 0;
		if (dg < 3) {
			dg++;
			ARD_LOG("blit-diag: BLIT #%d tile=%d w=%d h=%d stage=%p tw=%u th=%u",
				dg, tile, w, h, (void *)s->argb_stage,
				s->server_w, s->server_h);
		}
	}
	g_atomic_int_set(&s->publishing, 1);
	stage = s->argb_stage;
	tw = s->server_w;
	th = s->server_h;
	pthread_mutex_unlock(&s->buffer_mutex);

	canvas = (gsize)tw * (gsize)th * 4;

	if (tile >= 0 && w == (int)tw) {
		/* Multi-tile: composite this tile's strip at
		 * origin_y = tile * slot_h (reference gpu.py upload_tile:
		 * the first tiles fill slot_h rows, the last is bounded by
		 * the canvas height).  slot_h = the encoder's CTU-padded
		 * tile height (e.g. 304 for 1920×1200/4 — NOT 300), refined
		 * on the first tile frame.  The rest of the staging canvas
		 * keeps the previous publish; tiles of one frame time arrive
		 * within milliseconds, so the mixed-display window is
		 * negligible (same model as the reference's per-tile GPU
		 * upload). */
		gint slot_h = m->tile_slot_h;
		gint origin_y, rows, r;

		if (slot_h <= 0) {
			slot_h = h;
			m->tile_slot_h = slot_h;
		}
		origin_y = tile * slot_h;
		if (origin_y < (gint)th) {
			rows = h;
			if (rows > slot_h)
				rows = slot_h;
			if (origin_y + rows > (gint)th)
				rows = (gint)th - origin_y;
			for (r = 0; r < rows; r++)
				memcpy(stage +
				       ((gsize)(origin_y + r) * tw * 4),
				       bgra + ((gsize)r * w * 4),
				       (gsize)w * 4);
		}
	} else if ((guint32)w == tw && (guint32)h == th) {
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
		s->dirty_tiles = 0;	/* whole-canvas swap → full repaint */
		m->last_frame_ms = m_now_ms();
	}
	pthread_mutex_unlock(&s->buffer_mutex);
}

/* Copy a decoded YUV444P frame's planes (tightly, stride w) and enqueue
 * for the convert/publish thread.  Oldest-dropped over the cap (bounded
 * latency — same policy as the flush queue). */
static void
m_enqueue_yuv(ArdMedia *m, const guint8 *const *data, const int *ls,
	int w, int h, gint tile, gint32 rts)
{
	MYuvFrame *f;
	gsize plane;
	gint p, r;
	gint stale = 0;

	if (w <= 0 || h <= 0 || tile < 0 || tile >= 8)
		return;
	m->tile_enq_count[tile]++;
	if (data[0] == NULL || data[1] == NULL || data[2] == NULL)
		return;
	plane = (gsize)w * (gsize)h;
	f = g_new0(MYuvFrame, 1);
	f->buf = g_malloc(plane * 3);	/* YUV444P: Y + U + V, full-res chroma */
	f->w = w;
	f->h = h;
	f->tile = tile;
	f->rtp_ts = rts;	/* item 3: carry the AU's RTP timestamp through */
	for (p = 0; p < 3; p++)
		for (r = 0; r < h; r++)
			memcpy(f->buf + (gsize)p * plane + (gsize)r * w,
			       data[p] + (gsize)r * ls[p], w);
	g_mutex_lock(&m->yuv_q_lock);
	{
		MYuvSlot *slot = &m->yuv_slots[tile];
		if (slot->frame != NULL) {
			/* Stale frame for this tile still pending — REPLACE it
			 * (latest-wins; the display shows the newest decoded
			 * frame).  This is the reference's per-tile-slot model:
			 * a burst out-running the convert thread never builds a
			 * dropping backlog. */
			g_free(slot->frame->buf);
			g_free(slot->frame);
			stale = 1;
		}
		slot->frame = f;
		{
			gint pend = 0, i;
			for (i = 0; i < 8; i++)
				if (m->yuv_slots[i].frame != NULL)
					pend++;
			if (pend > (gint)m->yuv_q_max)
				m->yuv_q_max = (guint)pend;
		}
		g_cond_signal(&m->yuv_q_cond);
	}
	g_mutex_unlock(&m->yuv_q_lock);
	if (stale)
		m->yuv_dropped++;
}

/* Item 2: hand-written BT.709 FULL-range YUV444P -> BGRA.
 * swscale has no good SIMD path for 4:4:4->BGRA (the single convert
 * thread running sws 4x/frame @60fps was the bottleneck behind the
 * latest-wins drops / tile desync).  This integer loop auto-vectorises
 * (GCC -O3 -> SSE2/AVX2) and is a fraction of the sws cost.
 * Full-range BT.709 (Y,U,V in 0..255, U/V centred on 128):
 *   R = Y + 1.574812*Cr
 *   G = Y - 0.187338*Cb - 0.468124*Cr
 *   B = Y + 1.855616*Cb
 * 16-bit fixed point (coeff << 16), +32768 round, clamp 0..255.
 * Output byte order B,G,R,A (cairo ARGB32), alpha 255.
 * fix-4: target_clones builds an AVX2 version + a scalar/default
 * fallback and dispatches at load (IFUNC) — the 16-bit fixed-point
 * inner loop auto-vectorises to well under 1 ms per 1920x304 strip. */
__attribute__((target_clones("avx2", "default")))
static void
m_yuv444_to_bgra(const guint8 *yp, const guint8 *up, const guint8 *vp,
	guint8 *dst, gint w, gint h)
{
	const gint c_r = 103203;	/* 1.574812 << 16 */
	const gint c_b = 121610;	/* 1.855616 << 16 */
	const gint c_gu = 12277;	/* 0.187338 << 16 */
	const gint c_gv = 30679;	/* 0.468124 << 16 */
	gint x, yy;

	for (yy = 0; yy < h; yy++) {
		const guint8 *yr = yp + (gsize)yy * w;
		const guint8 *ur = up + (gsize)yy * w;
		const guint8 *vr = vp + (gsize)yy * w;
		guint8 *dr = dst + (gsize)yy * w * 4;
		for (x = 0; x < w; x++) {
			gint Y = yr[x];
			gint Cb = (gint)ur[x] - 128;
			gint Cr = (gint)vr[x] - 128;
			gint R = Y + ((c_r * Cr + 32768) >> 16);
			gint G = Y + ((32768 - c_gu * Cb - c_gv * Cr) >> 16);
			gint B = Y + ((c_b * Cb + 32768) >> 16);
			dr[x * 4 + 0] = (guint8)(B < 0 ? 0 : (B > 255 ? 255 : B));
			dr[x * 4 + 1] = (guint8)(G < 0 ? 0 : (G > 255 ? 255 : G));
			dr[x * 4 + 2] = (guint8)(R < 0 ? 0 : (R > 255 ? 255 : R));
			dr[x * 4 + 3] = 255;
		}
	}
}

/* Item 3: convert one raw YUV frame (item 2: hand-written BT.709
 * full-range YUV444P->BGRA) into this tile's BGRA STAGING STRIP — no
 * canvas write here; m_yuv_commit does that atomically for the whole
 * batch.  Runs ONLY on the convert thread (strips are thread-local). */
static void
m_yuv_convert(ArdMedia *m, MYuvFrame *f)
{
	gsize plane, need;
	gint tile = f->tile;
	ArdStripSlot *sl = NULL;

	if (f->w <= 0 || f->h <= 0 || tile < 0 || tile >= 8)
		goto out;
	plane = (gsize)f->w * f->h;
	need = plane * 4;

	/* fix-2: reserve a free slot in this tile's ring — two-phase
	 * (reserve under lock -> convert WITHOUT lock -> publish under lock)
	 * so strip_lock is held only briefly and the main-thread commit is
	 * never blocked for a conversion's duration.  A FULL ring drops the
	 * incoming frame (counted) — it never clobbers an uncommitted strip. */
	g_mutex_lock(&m->strip_lock);
	{
		gint j;
		for (j = 0; j < STRIP_RING_DEPTH; j++)
			if (m->tile_rings[tile].slots[j].state == 0) {
				sl = &m->tile_rings[tile].slots[j];
				break;
			}
	}
	if (sl == NULL) {
		m->strip_overwritten++;
		g_mutex_unlock(&m->strip_lock);
		goto out;
	}
	if (sl->bgra == NULL || sl->cap < need) {
		g_free(sl->bgra);
		sl->bgra = g_malloc(need);
		sl->cap = need;
	}
	sl->state = 1;		/* converting — commit + other converts skip it */
	m->strip_w = f->w;
	m->strip_h = f->h;
	g_mutex_unlock(&m->strip_lock);

	/* Convert WITHOUT strip_lock (the state=1 slot is private to this
	 * thread until published).  fix-4: target_clones AVX2/default. */
	{
		gint64 c0 = g_get_monotonic_time();
		m_yuv444_to_bgra(f->buf, f->buf + plane, f->buf + 2 * plane,
				 sl->bgra, f->w, f->h);
		gint64 cu = g_get_monotonic_time() - c0;	/* µs */
		m->yuv_conv_us += (guint64)cu;
		m->yuv_conv_n++;
		if (cu > m->yuv_conv_max_us)
			m->yuv_conv_max_us = cu;
	}

	/* Publish the converted strip. */
	g_mutex_lock(&m->strip_lock);
	{
		ArdTileRing *tr = &m->tile_rings[tile];
		sl->rtp_ts = f->rtp_ts;
		sl->pushed_ms = m_now_ms();
		sl->state = 2;		/* valid / commit-ready */
		tr->last_frame_ms = sl->pushed_ms;
		/* fix-3: estimate the RTP ts-per-frame step from consecutive
		 * strips of this tile (for the lag safety valve). */
		if (tr->have_prev_ts) {
			gint32 d = tr->prev_ts - f->rtp_ts;
			if (d > 0 && d < 100000) {
				if (m->ts_step_est <= 0)
					m->ts_step_est = d;
				else
					m->ts_step_est =
						(m->ts_step_est * 3 + d) / 4;
			}
		}
		tr->prev_ts = f->rtp_ts;
		tr->have_prev_ts = 1;
	}
	g_mutex_unlock(&m->strip_lock);
out:
	g_free(f->buf);
	g_free(f);
}

/* fix-1/3/5: the MAIN-THREAD commit — called from ard_redraw_poll every
 * 16 ms immediately before drawing, so commit + paint run on ONE display
 * cadence (the beat between them is gone).  The convert thread only
 * produces strips; this consumes them.
 *
 * fix-3: the commit timestamp comes from ACTIVE tiles only (a tile is
 * active if it produced a frame in the last 100 ms).  X = the minimum,
 * over active tiles, of that tile's newest strip ts; each tile commits
 * its newest strip with ts <= X (newer strips wait for the next tick).
 * If the active tiles span more than ~3 frames, commit each tile's newest
 * and log it — a single slow active tile never holds the others, and
 * static tiles never hold anything up.  The commit is atomic (ONE
 * buffer_mutex hold + ONE dirty), so no repaint lands mid-frame. */
void
ard_media_commit_strips(ArdSession *s)
{
	ArdMedia *m = (s != NULL) ? s->media : NULL;
	gint ntiles, i, j, did = 0;
	gint32 X = 0, max_newest = 0;
	gint have_active = 0, commit_newest = 0;
	gint64 now, oldest = 0;
	gint oldest_found = 0;

	if (m == NULL)
		return;
	ntiles = (m->n_tile_ssrcs > 1) ? m->n_tile_ssrcs : 1;
	if (ntiles > 8)
		ntiles = 8;
	now = m_now_ms();

	/* Display gate: hold the first screen until a clean IDR (or timeout). */
	if (m->display_gated) {
		if (now > m->display_gate_deadline_ms)
			m->display_gated = 0;
		else
			return;
	}

	g_mutex_lock(&m->strip_lock);

	/* fix-3: newest valid strip ts + the active set. */
	{
		gint32 newest[8];
		for (i = 0; i < 8; i++)
			newest[i] = 0;
		for (i = 0; i < ntiles; i++) {
			ArdTileRing *tr = &m->tile_rings[i];
			if (tr->last_frame_ms > 0 &&
			    now - tr->last_frame_ms <= 100) {
				gint32 nw = 0;
				gint found = 0;
				for (j = 0; j < STRIP_RING_DEPTH; j++)
					if (tr->slots[j].state == 2) {
						if (!found ||
						    tr->slots[j].rtp_ts > nw) {
							nw = tr->slots[j].rtp_ts;
							found = 1;
						}
					}
				if (found) {
					newest[i] = nw;
					if (!have_active || nw < X)
						X = nw;
					if (nw > max_newest)
						max_newest = nw;
					have_active = 1;
				}
			}
		}
		if (!have_active) {
			g_mutex_unlock(&m->strip_lock);
			return;	/* nothing active — nothing to commit */
		}
		/* fix-3 lag safety valve: active tiles spanning > ~3 frames
		 * → commit each tile's newest (don't let one slow active
		 * tile hold the others). */
		{
			gint32 step = (m->ts_step_est > 0) ? m->ts_step_est
							   : 400;
			if (max_newest - X > 3 * step) {
				commit_newest = 1;
				ARD_LOG("commit: active tiles spread %d ts (>3 frames, step~%d) — committing newest per tile",
					(int)(max_newest - X), (int)step);
			}
		}
	}

	/* Commit the chosen strips under ONE buffer_mutex hold + ONE dirty.
	 * Lock order strip_lock -> buffer_mutex is consistent (no path takes
	 * buffer_mutex -> strip_lock), so no inversion. */
	pthread_mutex_lock(&m->s->buffer_mutex);
	for (i = 0; i < ntiles; i++) {
		ArdTileRing *tr = &m->tile_rings[i];
		gint32 pick_ts = 0;
		gint pick_i = -1;
		for (j = 0; j < STRIP_RING_DEPTH; j++) {
			ArdStripSlot *sl = &tr->slots[j];
			if (sl->state != 2)
				continue;
			if (commit_newest) {
				if (pick_i < 0 || sl->rtp_ts > pick_ts) {
					pick_ts = sl->rtp_ts;
					pick_i = j;
				}
			} else if (sl->rtp_ts <= X &&
				   (pick_i < 0 || sl->rtp_ts > pick_ts)) {
				pick_ts = sl->rtp_ts;
				pick_i = j;
			}
		}
		if (pick_i >= 0) {
			gint j2;
			if (m_blit_strip_locked(m, i, tr->slots[pick_i].bgra,
						m->strip_w, m->strip_h))
				did++;
			/* Recycle EVERY slot of this tile with ts <= the
			 * picked one: older strips are superseded (the canvas
			 * now shows pick_ts), so leaving them state=2 only
			 * inflated oldest_uncommitted (876 ms observed) and
			 * wasted ring slots the next frames need.  Newer
			 * strips (ts > pick_ts) stay for the next tick. */
			for (j2 = 0; j2 < STRIP_RING_DEPTH; j2++) {
				ArdStripSlot *s2 = &tr->slots[j2];
				if (s2->state == 2 && s2->rtp_ts <= pick_ts)
					s2->state = 0;
			}
		}
	}
	pthread_mutex_unlock(&m->s->buffer_mutex);

	/* fix-5 counters. */
	if (did > 0) {
		m->s->dirty = 1;
		m->commit_count++;
		m->commit_tiles_total += (guint64)did;
		if (did > m->commit_max_tiles)
			m->commit_max_tiles = did;
	}
	/* fix-5: age of the oldest uncommitted strip (state >= 1). */
	for (i = 0; i < ntiles; i++)
		for (j = 0; j < STRIP_RING_DEPTH; j++) {
			ArdStripSlot *sl = &m->tile_rings[i].slots[j];
			if (sl->state >= 1 &&
			    (!oldest_found || sl->pushed_ms < oldest)) {
				oldest = sl->pushed_ms;
				oldest_found = 1;
			}
		}
	m->oldest_uncommitted_ms = oldest_found ? (now - oldest) : 0;

	g_mutex_unlock(&m->strip_lock);
}

/* Convert thread (fix-1): dequeue raw YUV frames, convert each
 * into its tile's strip ring.  It does NOT commit — the main-thread
 * commit (ard_media_commit_strips, from ard_redraw_poll) consumes the
 * rings on the display cadence, so commit + paint are one step on one
 * clock.  (Historical note: this thread used to commit inline; the
 * beat between convert-thread commits and the 16 ms paint poll is what
 * desynced the tiles.)  Exits on m->quit (ard_media_stop signals
 * yuv_q_cond); a bounded final drain converts the remainder and does one
 * last commit so a tile's last update is not lost. */
static void *
m_yuv_thread(void *arg)
{
	ArdMedia *m = arg;

	for (;;) {
		MYuvFrame *f = NULL;
		g_mutex_lock(&m->yuv_q_lock);
		/* Re-check the slots on EVERY wakeup: `any` must be recomputed
		 * inside the loop.  Hoisting it above a `while (!any)` re-tested
		 * the STALE any=0 after every signal and re-waited forever — the
		 * convert thread never drained the slots (black screen,
		 * 2026-12-10: yuv_pend pinned at 4, stale_replaced=1422, 0 blits). */
		while (!m->quit) {
			gint any = 0, i;
			for (i = 0; i < 8; i++)
				if (m->yuv_slots[i].frame != NULL) {
					any = 1;
					break;
				}
			if (any)
				break;
			g_cond_wait(&m->yuv_q_cond, &m->yuv_q_lock);
		}
		if (m->quit) {
			/* FINAL DRAIN: convert the remainder into the rings
			 * (bounded: <= 16 frames), then one last commit. */
			gint i2, idx2;
			for (i2 = 0; i2 < 8; i2++) {
				idx2 = (m->yuv_rr + i2) % 8;
				if (m->yuv_slots[idx2].frame != NULL) {
					f = m->yuv_slots[idx2].frame;
					m->yuv_slots[idx2].frame = NULL;
					m->yuv_rr = (idx2 + 1) % 8;
					break;
				}
			}
			if (f == NULL || ++m->yuv_drain_n > 16) {
				g_mutex_unlock(&m->yuv_q_lock);
				ard_media_commit_strips(m->s);
				break;
			}
			g_mutex_unlock(&m->yuv_q_lock);
			m_yuv_convert(m, f);
			continue;
		}
		/* Round-robin: take the next pending frame (fair across tiles). */
		{
			gint i, idx;
			for (i = 0; i < 8; i++) {
				idx = (m->yuv_rr + i) % 8;
				if (m->yuv_slots[idx].frame != NULL) {
					f = m->yuv_slots[idx].frame;
					m->yuv_slots[idx].frame = NULL;
					m->yuv_rr = (idx + 1) % 8;
					break;
				}
			}
		}
		g_mutex_unlock(&m->yuv_q_lock);
		if (f != NULL)
			m_yuv_convert(m, f);
	}
	return NULL;
}

/* Feed one NAL with multi-tile pts routing; blit the produced frame to
 * its canvas strip.  Multi-tile (HEVC, >1 adopted SSRC): assign the
 * next monotonic pts, record it in the pts→tile ring, feed with that
 * pts; the frame that comes out carries the same pts and is composited
 * at its tile strip (reference: per-tile frames routed by PTS).
 * Single-tile: legacy feed/blit.  Returns 1 if a frame was blitted. */
static gint
m_feed_nalu_tile(ArdMedia *m, const guint8 *nalu, gsize len, gint tile)
{
	gint multi = (m->is_hevc == 2 && m->n_tile_ssrcs > 1);
	gint emitted;
	gint nbad0 = 0;

	/* Arm the decoder's raw mode on the FIRST multi-tile feed (lazy —
	 * robust to SSRC adoption timing: n_tile_ssrcs is set during the
	 * burst scan, but may instead be adopted live by the RX thread).
	 * Raw mode = decode-only worker (no sws latch); the convert/publish
	 * thread does the YUV->BGRA. */
	if (multi && !m->raw_armed && m->decoder != NULL) {
		ard_decoder_set_raw_mode(m->decoder, 1);
		m->raw_armed = 1;
		ARD_LOG("multi-tile HEVC: raw mode armed (decode-only worker, "
			"convert/publish thread does YUV->BGRA)");
	}
	if (multi) {
		gint64 pts = (gint64)(++m->feed_pts);
		m->pts_ring[pts & 1023] = tile;
		/* Item 3: map this feed's pts to the AU's RTP timestamp so
		 * the decoded frame (which comes out under this pts) carries
		 * it through to the convert/commit step. */
		m->pts_rtp[pts & 1023] = m->cur_feed_rtp_ts;
		/* Stage A (point 7, reduced): snapshot the missing-ref
		 * counter BEFORE the feed — libav logs the missing ref
		 * during send_packet, before the output frame is taken, so
		 * the counter is already updated when the frame is handled. */
		nbad0 = ard_decoder_missing_ref_peek();
		emitted = ard_decoder_feed_nalu_pts(m->decoder, nalu, len,
						    pts);
	} else {
		/* fix 2: snapshot the missing-ref counter before the feed so
		 * the legacy (single-tile / AVC) path can discard a concealed
		 * output frame below. */
		nbad0 = ard_decoder_missing_ref_peek();
		emitted = ard_decoder_feed_nalu(m->decoder, nalu, len);
	}
	if (emitted == 1) {
		if (multi) {
			/* Stage A: if this feed triggered a missing-ref, the
			 * decoder's output is a grey stand-in / concealed
			 * frame — libav put it in the DPB and logged it ONCE;
			 * other tiles referencing it later decode against it
			 * SILENTLY and inherit the grey.  DISCARD the frame
			 * (consume it so the DPB/pipeline advances): the last
			 * good strip stays on the canvas instead of showing
			 * the concealed artifact until the next IDR.  Mark ALL
			 * tiles awaiting (shared DPB — a broken ref can
			 * propagate to any tile); the gate's FIR pulls the
			 * re-root IDR. */
			if (ard_decoder_missing_ref_peek() > nbad0) {
				const guint8 *dd[3] = { NULL, NULL, NULL };
				int dl[3] = { 0, 0, 0 };
				int dw = 0, dh = 0;
				int64_t dpts = -1;
				if (!ard_decoder_take_raw_pts(m->decoder, dd,
					      dl, &dw, &dh, &dpts)) {
					const guint8 *dbgra;
					int bw = 0, bh = 0;
					int64_t bpts = -1;
					ard_decoder_take_frame_pts(m->decoder,
							&dbgra, &bw, &bh, &bpts);
				}
				{
					gchar *rsn = g_strdup_printf(
						"missing-ref during feed (tile %d) — concealed frame discarded",
						tile);
					m_await_mark_all(m, rsn);
					g_free(rsn);
				}
				return 0;
			}
			/* Raw path (multi-tile HEVC): take the decoded YUV
			 * frame — NO sws on this thread — and hand it to the
			 * convert/publish thread.  Keeps the worker
			 * decode-only (~4.5 ms/AU) so it outpaces the Mac's
			 * ~160 AUs/s instead of dropping frames. */
			const guint8 *data[3] = { NULL, NULL, NULL };
			int ls[3] = { 0, 0, 0 };
			int w, h;
			int64_t out_pts = -1;
			gint out_tile = -1;
			gint32 out_rts = 0;

			if (ard_decoder_take_raw_pts(m->decoder, data, ls,
					&w, &h, &out_pts)) {
				if (out_pts >= 0) {
					out_tile = m->pts_ring[out_pts & 1023];
					out_rts = m->pts_rtp[out_pts & 1023];
				}
				m_enqueue_yuv(m, data, ls, w, h, out_tile,
					      out_rts);
				m_gate_mark_clean(m);
				return 1;
			}
			/* FALLBACK: raw frame not available (e.g. the decoder
			 * latched instead because raw_mode was not set) — use
			 * the latched BGRA frame so the screen is never left
			 * black.  The rx-diag log says why raw was missed. */
			{
				const guint8 *bgra;
				int fw, fh;
				int64_t fpts = -1;
				if (ard_decoder_take_frame_pts(m->decoder,
						&bgra, &fw, &fh, &fpts)) {
					gint ftile = (fpts >= 0)
						? m->pts_ring[fpts & 1023] : -1;
					static int dg = 0;
					if (dg < 5) {
						dg++;
						ARD_LOG("blit-diag: FALLBACK to latched BGRA #%d tile=%d %dx%d",
							dg, ftile, fw, fh);
					}
					m_blit_frame(m, bgra, fw, fh, ftile);
					m_gate_mark_clean(m);
					return 1;
				}
			}
			return 0;
		}
		/* Single-tile / AVC: BGRA latch + blit (legacy path). */
		const guint8 *bgra;
		int w, h;
		int64_t out_pts = -1;
		gint out_tile = -1;

		if (ard_decoder_take_frame_pts(m->decoder, &bgra, &w, &h,
					       &out_pts)) {
			/* fix 2: if THIS feed produced a missing-ref, the
			 * frame is a grey stand-in (libavcodec concealment) —
			 * publishing it is the "screen gets gray for a moment"
			 * glitch seen in single-tile mode (its huge full-frame
			 * keyframe is far more loss-prone than 4 tiles').
			 * Discard it (already consumed; the DPB holds it as a
			 * stand-in ref either way) and the canvas keeps the
			 * last good frame.  The task-start gate arm fires a FIR
			 * that re-roots with a clean keyframe shortly.  The old
			 * "publish concealed" policy here was for the MULTI-tile
			 * stale-tile flicker (one tile stale beside fresh
			 * ones) — it does not apply to a single full frame,
			 * where holding the last good frame beats a grey flash.
			 * Multi-tile does the same via Stage A. */
			if (ard_decoder_missing_ref_peek() > nbad0)
				return 0;
			{
				gint64 t_b0 = g_get_monotonic_time();
				m_blit_frame(m, bgra, w, h, out_tile);
				m->fl_time_blit_us += g_get_monotonic_time() - t_b0;
			}
			m_gate_mark_clean(m);
			return 1;
		}
	}
	return 0;
}

/* ================================================================== */
/*  Recovery machinery (fixes 1-3): decoder restart, queue drain,     */
/*  fresh-group adoption, per-tile burst gate.                        */
/* ================================================================== */

/* Drop all pending flush-queue tasks.  Used on fresh-group adoption: the
 * old encoder group's AUs are useless (new SSRCs, possibly new params).
 * The flush thread only pops under the same lock — safe from the rx
 * thread. */
static void
m_drain_flush_queue(ArdMedia *m)
{
	gint n = 0;

	if (m->flush_q == NULL)
		return;
	g_mutex_lock(&m->flush_q_lock);
	for (;;) {
		MFlushTask *old = g_queue_pop_head(m->flush_q);
		if (old == NULL)
			break;
		if (old->nalus != NULL)
			g_ptr_array_free(old->nalus, TRUE);
		g_free(old);
		n++;
	}
	g_mutex_unlock(&m->flush_q_lock);
	if (n > 0) {
		m->fl_telem_dropped += (guint)n;
		ARD_LOG("flush: drained %d stale task(s)", n);
	}
}

/* Decoder restart (fixes 2/3, reference decoder.restart()): free the
 * codec context and re-arm the await_key gate via set_params_hevc, so
 * P-frames are dropped until the re-root IDR (the FIR below pulls one).
 * The harvested param sets may be STALE (encoder restart / resolution
 * change): hevc_params_ok=0 forces re-install from the next AU's in-band
 * VPS/SPS/PPS (the reference defers the restart until the new burst's
 * params are harvested — we re-install as soon as they arrive). */
static void
m_decoder_restart(ArdMedia *m)
{
	if (m->decoder == NULL)
		return;
	if (m->is_hevc == 2 && m->hevc_vps != NULL && m->hevc_sps != NULL) {
		const guint8 *pp[8];
		gsize pl[8];
		gint n = 0;
		guint32 k;
		for (k = 0; k < m->hevc_pps->len && n < 8; k++) {
			GByteArray *pb = g_ptr_array_index(m->hevc_pps, k);
			if (pb == NULL)
				continue;
			pp[n] = pb->data;
			pl[n] = pb->len;
			n++;
		}
		ard_decoder_set_params_hevc(m->decoder,
			m->hevc_vps->data, m->hevc_vps->len,
			m->hevc_sps->data, m->hevc_sps->len,
			pp, pl, n);
	}
	m->hevc_params_ok = 0;	/* re-install on next harvest if stale */
	m->tile_await_mask = 0;
	m->tile_slot_h = 0;	/* item 8b: re-derive from the first blit
				 * (the new group's strip geometry may
				 * differ) */
	ard_decoder_missing_ref_reset();	/* clean slate */
}

/* Fresh SSRC-group adoption (fix 3, reference _note_unknown_ssrc): Apple
 * sometimes restarts its encoder mid-session (resize, curtain change,
 * quality switch) and streams on a NEW group of consecutive SSRCs.  The
 * old code only adopted SSRCs ADJACENT to the active group, so a fully
 * new group was ignored → frozen video until reconnect.
 * Conditions (reference): the current group stopped publishing for
 * M_ADOPT_STALL_MS (2 s) AND >= n_tile_ssrcs unknown, non-blacklisted
 * SSRCs each have >= M_ADOPT_MIN_COUNT packets forming a CONSECUTIVE run
 * of that length.  Action: blacklist the old group, adopt the run
 * (sorted → strip order), drain the old backlog, restart the decoder,
 * FIR everything.  Runs on the rx thread (same as the tick). */
static void
m_check_fresh_group(ArdMedia *m, gint64 now)
{
	guint32 cand[8];
	guint32 run[8];
	gint ncand = 0;
	gint i, j, want, run_start = -1;
	gint64 frame_gap;

	if (m->n_tile_ssrcs <= 0 || m->n_tile_ssrcs >= 8)
		return;	/* no group to replace (initial adoption is separate) */
	want = m->n_tile_ssrcs;

	g_mutex_lock(&m->lock);
	frame_gap = (m->last_frame_ms > 0) ?
		now - m->last_frame_ms : G_MAXINT64;
	if (frame_gap < M_ADOPT_STALL_MS) {
		g_mutex_unlock(&m->lock);
		return;	/* current group still publishing — don't switch */
	}
	for (i = 0; i < m->n_seen_ssrcs && ncand < 8; i++) {
		guint32 ss = m->seen_ssrcs[i];
		gint known = 0;
		for (j = 0; j < m->n_tile_ssrcs; j++)
			if (m->tile_ssrcs[j] == ss) {
				known = 1;
				break;
			}
		if (known)
			continue;
		if (m_ht32_get(m->blacklist, ss) != NULL)
			continue;
		if (m->ssrc_pkts[i] < M_ADOPT_MIN_COUNT)
			continue;
		cand[ncand++] = ss;
	}
	g_mutex_unlock(&m->lock);
	if (ncand < want)
		return;

	/* Sort candidates, find the first consecutive run of `want`. */
	for (i = 0; i < ncand; i++)
		for (j = i + 1; j < ncand; j++)
			if (cand[j] < cand[i]) {
				guint32 tmp = cand[i];
				cand[i] = cand[j];
				cand[j] = tmp;
			}
	for (i = 0; i + want <= ncand; i++) {
		gint ok = 1;
		for (j = 1; j < want; j++)
			if ((guint32)(cand[i + j] - cand[i]) != (guint32)j) {
				ok = 0;
				break;
			}
		if (ok) {
			run_start = i;
			break;
		}
	}
	if (run_start < 0)
		return;	/* no consecutive run yet — wait for more SSRCs */
	for (i = 0; i < want; i++)
		run[i] = cand[run_start + i];

	/* Swap: blacklist the old group, adopt the run. */
	g_mutex_lock(&m->lock);
	{
		gint nold = m->n_tile_ssrcs;
		for (i = 0; i < nold; i++)
			m_ht32_add(m->blacklist, m->tile_ssrcs[i]);
		m->n_tile_ssrcs = want;
		for (i = 0; i < want; i++)
			m->tile_ssrcs[i] = run[i];
		m->tile_await_mask = 0;
		m->tile_slot_h = 0;	/* re-derive from the first blit */
		m->last_frame_ms = now;	/* grace window (reference) */
	}
	g_mutex_unlock(&m->lock);

	ARD_LOG("adopt: FRESH SSRC group 0x%08x..0x%08x (%d tiles) — old group blacklisted, decoder restart + FIR",
		run[0], run[want - 1], want);

	m_drain_flush_queue(m);	/* old group's AUs are useless */
	m_decoder_restart(m);
	g_mutex_lock(&m->lock);
	m->last_fir_ms = 0;	/* bypass the FIR rate-limit */
	g_mutex_unlock(&m->lock);
	m_send_fir(m, now);
}

/* Per-tile burst gate (gap 7, reference: FIR for any tile without an IDR
 * in the burst): had_burst_idr only catches "no IDR at all" — tiles 1-3
 * can still wait for the periodic FIR.  Returns the count of active
 * tiles whose IDR never landed in the startup burst. */
static gint
m_burst_tiles_missing_idr(ArdMedia *m)
{
	gint missing = 0, b;

	if (m->n_tile_ssrcs <= 1)
		return 0;
	for (b = 0; b < m->n_tile_ssrcs && b < 8; b++)
		if (!(m->burst_idr_tiles & (1u << b)))
			missing++;
	return missing;
}

/* ================================================================== */
/*  Decode worker (async HEVC decode — keeps the RX thread off the
   *  libavcodec stall so the 208 KB socket rmem never overflows and
   *  keyframes are not dropped; pcap-confirmed 2026-12-07).          */
/* ================================================================== */

/* Run one flushed HEVC access unit — the decode half of m_flush_group,
 * moved off the RX thread.  Everything here touches the decoder / gate /
 * LTRP-ack path (lock-protected); the hash tables
 * (pending/arrival/repair/flushed) stay RX-thread-only. */
static void
m_flush_task_run(ArdMedia *m, MFlushTask *t)
{
	GPtrArray *nalus = t->nalus;
	guint32 i;
	gint64 t0, t_feed0, t_feed1, t_ack0 = 0, t_ack1 = 0;

	if (m->decoder == NULL || nalus == NULL) {
		m->fl_telem_drop_nodec++;
		if (nalus != NULL)
			g_ptr_array_free(nalus, TRUE);
		g_free(t);
		return;
	}
	m->fl_telem_proc++;
	/* Item 3: the AU's RTP timestamp (low 32 bits of the group key) —
	 * stamped onto every frame this task produces so the convert/commit
	 * step can group tiles by timestamp. */
	m->cur_feed_rtp_ts = (gint32)(t->key & 0xFFFFFFFFu);
	t0 = g_get_monotonic_time();
	/* Missing-ref recovery — the av_log counter accumulates from this
	 * thread's own feeds; check before each AU (the "Could not find
	 * ref" signal arms the FIR gate; reference quality_gate). */
	{
		gint nbad = ard_decoder_missing_ref_reset();
		if (nbad > 0) {
			gchar *rsn;
			ARD_LOG("decoder: %d missing-ref/bad-NAL event(s) — arming recovery gate (FIR)",
				nbad);
			m->gate_last_missing_ref_ms = m_now_ms();
			m_gate_mark_error(m, m_now_ms());
			/* Fix 2: shared DPB — mark ALL tiles. */
			rsn = g_strdup_printf(
				"%d missing-ref event(s) since last task", nbad);
			m_await_mark_all(m, rsn);
			g_free(rsn);
		}
	}
	/* Per-tile await gate (fix 1, reference hevc._tiles_await_idr): this
	 * tile's last picture was hard-corrupt — its P-frames build on a
	 * broken DPB.  Drop them HERE (cheap, no decode work) until an IRAP
	 * re-roots the shared DPB.  An IDR inside this AU clears the whole
	 * mask; healthy tiles keep decoding/publishing. */
	if (t->tile >= 0 && t->tile < 8 &&
	    (m->tile_await_mask & (1u << t->tile))) {
		gint has_idr = 0;
		for (i = 0; i < nalus->len; i++) {
			GByteArray *nb = g_ptr_array_index(nalus, i);
			if (nb != NULL && nb->len > 0 &&
			    ard_nal_is_keyframe_hevc(nb->data, nb->len)) {
				has_idr = 1;
				break;
			}
		}
		if (has_idr) {
			m_await_clear_log(m, "IDR landed (task-start check)");
		} else {
			m->fl_telem_await_drop++;
			if ((m->fl_telem_await_drop & 0x1F) == 1)
				ARD_LOG("await: tile %d dropping P-AU (#%u) until re-root IDR",
					t->tile, m->fl_telem_await_drop);
			g_ptr_array_free(nalus, TRUE);
			g_free(t);
			return;
		}
	}
	m_harvest_hevc_params(m, nalus);
	t_feed0 = g_get_monotonic_time();
	{
		gint clean_blitted = 0;
		gint fed = 0;
		/* LTR-ack guard (gap 6): snapshot the bad-NAL counter; if it
		 * grows during this feed, the AU's output was concealed — do
		 * NOT ack its DONL (the reference gates the ack on every
		 * referenced picture being present; a poisoned ack makes the
		 * encoder trust a broken long-term reference). */
		gint nbad0 = ard_decoder_missing_ref_peek();
		gint nbad_prev = nbad0;
		for (i = 0; i < nalus->len; i++) {
			GByteArray *nb = g_ptr_array_index(nalus, i);
			if (nb->len == 0)
				continue;
			if (ard_nal_is_keyframe_hevc(nb->data, nb->len)) {
				m_gate_mark_idr(m, m_now_ms());
				/* ANY IRAP re-roots the shared DPB — every
				 * awaiting tile resumes (reference: IDR
				 * arrival clears _tiles_await_idr). */
				m_await_clear_log(m, "IRAP re-rooted shared DPB");
			}
			if (m_feed_nalu_tile(m, nb->data, nb->len, t->tile) == 1)
				clean_blitted = 1;
			if (ard_decoder_last_corrupt(m->decoder)) {
				m_gate_mark_error(m, m_now_ms());
				/* Fix 2: the corrupt picture is IN the shared
				 * DPB — other tiles referencing it would
				 * silently inherit the damage, so mark ALL
				 * tiles awaiting (their P-frames drop until
				 * the re-root IDR). */
				m_await_mark_all(m,
					"corrupt frame (decode_error_flags) during feed");
			}
			/* Item 5 + fix 2: attribute missing-ref events
			 * immediately — the av_log counter fires during this
			 * very feed — and mark ALL tiles: libav inserts a grey
			 * stand-in for the missing ref and logs it ONCE; other
			 * tiles referencing that stand-in decode against it
			 * SILENTLY and inherit the grey until the next IDR. */
			{
				gint nbad_now = ard_decoder_missing_ref_peek();
				if (nbad_now > nbad_prev) {
					nbad_prev = nbad_now;
					{
						gchar *rsn = g_strdup_printf(
							"missing-ref during feed (#%d)",
							nbad_now);
						m_await_mark_all(m, rsn);
						g_free(rsn);
					}
				}
			}
			fed++;
		}
		if (fed == 0)
			m->fl_telem_empty++;
		t_feed1 = g_get_monotonic_time();
		/* LTRP ack (reference _send_ltr_ack): tile 0 is the anchor
		 * SSRC carrying IDRs; ack its last cleanly-decoded DONL so
		 * the encoder uses it as a long-term reference.  Gap-6 guard:
		 * skip the ack when this AU's feed produced missing-ref /
		 * concealed output (the ack would poison the encoder's
		 * long-term reference with a broken picture). */
		if (t->tile == 0 && clean_blitted &&
		    t->au_donl != (guint32)-1 &&
		    ard_decoder_missing_ref_peek() == nbad0) {
			t_ack0 = g_get_monotonic_time();
			m_send_ltr_ack(m, t->au_donl);
			t_ack1 = g_get_monotonic_time();
		}
		/* Timing telemetry: where do the ~13.5 ms/task go (worker
		 * capped ~74 AUs/s vs the Mac's ~156)?  First 20 tasks
		 * individually + averages at stop. */
		{
			gint64 t_end = g_get_monotonic_time();
			guint64 tot = (guint64)(t_end - t0);
			guint64 fd = (guint64)(t_feed1 - t_feed0);
			guint64 ak = t_ack0 ? (guint64)(t_ack1 - t_ack0) : 0;
			m->fl_time_total_us += tot;
			m->fl_time_feed_us += fd;
			m->fl_time_ack_us += ak;
			m->fl_time_n++;
			if (tot > m->fl_time_max_us)
				m->fl_time_max_us = tot;
			if (m->fl_time_n <= 20)
				ARD_LOG("flush: TASK #%u tile=%d fed=%d total=%llums feed=%llums ack=%llums",
					m->fl_time_n, t->tile, fed,
					(unsigned long long)(tot / 1000),
					(unsigned long long)(fd / 1000),
					(unsigned long long)(ak / 1000));
		}
	}
	g_ptr_array_free(nalus, TRUE);
	g_free(t);
}

/* Decode worker thread: dequeue flushed AUs and decode them in order.
 * Exits on m->quit (ard_media_stop signals flush_q_cond to wake it). */
static void *
m_flush_thread(void *arg)
{
	ArdMedia *m = arg;
	gint64 lock_us = 0, cond_us = 0, task_us = 0;
	guint ntasks = 0;

	for (;;) {
		MFlushTask *t;
		gint64 t0 = g_get_monotonic_time();
		g_mutex_lock(&m->flush_q_lock);
		gint64 t1 = g_get_monotonic_time();
		lock_us += (t1 - t0);
		while (g_queue_is_empty(m->flush_q) && !m->quit)
			g_cond_wait(&m->flush_q_cond, &m->flush_q_lock);
		gint64 t2 = g_get_monotonic_time();
		cond_us += (t2 - t1);
		if (m->quit) {
			g_mutex_unlock(&m->flush_q_lock);
			break;
		}
		t = g_queue_pop_head(m->flush_q);
		g_mutex_unlock(&m->flush_q_lock);
		if (t != NULL) {
			gint64 t3 = g_get_monotonic_time();
			m_flush_task_run(m, t);
			task_us += (g_get_monotonic_time() - t3);
			ntasks++;
		}
	}
	ARD_LOG("worker-telem: tasks=%u avg_lock=%llums avg_cond=%llums avg_task=%llums sum=%.1fs",
		ntasks,
		ntasks ? (unsigned long long)(lock_us / ntasks / 1000) : 0,
		ntasks ? (unsigned long long)(cond_us / ntasks / 1000) : 0,
		ntasks ? (unsigned long long)(task_us / ntasks / 1000) : 0,
		(double)(lock_us + cond_us + task_us) / 1e6);
	return NULL;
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

/* Flush all pending groups in ts-major order (the reference's
 * (timestamp_index, tile_idx) feed order).  Used after the async
 * burst-cache feed so the buffered live AUs decode in POC order. */
static void
m_flush_pending_all(ArdMedia *m)
{
	GArray *keys = g_array_new(FALSE, FALSE, sizeof(guint64));
	GHashTableIter it;
	gpointer k, v;

	g_hash_table_iter_init(&it, m->pending);
	while (g_hash_table_iter_next(&it, &k, &v))
		g_array_append_val(keys, *(guint64 *)k);
	g_array_sort(keys, m_u64_key_cmp);
	/* Item 1: per-tile newest retention.  The burst seed took seconds to
	 * feed and live AUs piled into pending the whole time; flushing the
	 * WHOLE backlog overflows the flush queue and silently breaks P-chains
	 * (196 cap drops, log 2026-12-11).  The backlog is stale display
	 * content anyway — the YUV slots are latest-wins.  Keep the newest
	 * M_DRAIN_KEEP_PER_TILE groups per tile (keys are (ssrc<<32)|ts, so
	 * walking newest-first counts per tile correctly); drop the rest,
	 * tombstoned so late stragglers are ignored.  4×10 = 40 < cap, so the
	 * drain itself never overflows; any residual overflow hits the
	 * explicit all-tile re-root in the cap path. */
	{
		gint keep[8];
		gint dropped = 0;
		gint i;
		gint64 now = m_now_ms();

		memset(keep, 0, sizeof(keep));
		for (i = (gint)keys->len - 1; i >= 0; i--) {
			guint64 key = g_array_index(keys, guint64, i);
			guint32 ssrc = (guint32)(key >> 32);
			gint tile = m_ssrc_tile_idx(m, ssrc);

			if (tile < 0 || tile >= 8) {
				/* Legacy/unmapped: unchanged behavior. */
				m_flush_group(m, key, now);
				continue;
			}
			if (keep[tile] < M_DRAIN_KEEP_PER_TILE) {
				keep[tile]++;
				m_flush_group(m, key, now);
			} else {
				GPtrArray *g2 = m_ht64_steal(m->pending, key);
				if (g2 != NULL && (guintptr)g2 >= 0x1000)
					g_ptr_array_free(g2, TRUE);
				m_ht64_remove(m->arrival, key);
				m_ht64_remove(m->repair, key);
				m_ht64_set(m->flushed, key, m_gint64_copy(&now));
				dropped++;
			}
		}
		if (dropped > 0)
			ARD_LOG("burst: drain retention — kept newest %d/tile, dropped %d stale pending AUs",
				M_DRAIN_KEEP_PER_TILE, dropped);
	}
	g_array_free(keys, TRUE);
}

/* Async burst-cache feed phase (multi-tile HEVC): feed the stashed
 * FULL cache interleaved with live-packet draining.  The handshake is
 * already complete (fast), so the Mac's establishment timeout is not
 * hit; draining live packets each iteration keeps the socket from
 * overflowing while the ~6 s software decode runs.  Live AUs group into
 * pending (m_queue_pkt gates the flush while burst_feeding); when the
 * cache is exhausted it is freed and need_pending_flush set — the
 * caller then flushes pending in ts order so POC order holds. */
static void
m_burst_cache_feed_phase(ArdMedia *m, int vfd)
{
	guint8 buf[65536];

	while (m->burst_feeding && !m->quit) {
		GByteArray *nb;
		gint tile = -1;

		if (m->burst_cache_nalus == NULL ||
		    m->burst_cache_idx >= m->burst_cache_nalus->len) {
			m->burst_feeding = 0;
			break;
		}
		nb = g_ptr_array_index(m->burst_cache_nalus,
				       m->burst_cache_idx);
		if (m->burst_cache_idx < m->burst_cache_tiles->len)
			tile = g_array_index(m->burst_cache_tiles, gint,
					     m->burst_cache_idx);
		m->burst_cache_idx++;
		if (nb->len > 0 &&
		    ard_nal_is_keyframe_hevc(nb->data, nb->len))
			m_gate_mark_idr(m, m_now_ms());
		if (nb->len > 0)
			m_feed_nalu_tile(m, nb->data, nb->len, tile);
		if (ard_decoder_last_corrupt(m->decoder))
			m_gate_mark_error(m, m_now_ms());

		/* Drain available live packets (bounded, non-blocking) so
		 * the socket does not overflow during the decode. */
		{
			int k;
			for (k = 0; k < 64; k++) {
				fd_set rfds;
				struct timeval tv0 = { 0, 0 };
				ssize_t n;
				const guint8 *hdr = NULL;
				guint8 *payload = NULL;
				gsize hdr_len = 0, payload_len = 0;

				FD_ZERO(&rfds);
				FD_SET(vfd, &rfds);
				if (select(vfd + 1, &rfds, NULL, NULL,
					   &tv0) <= 0)
					break;
				n = recv(vfd, buf, sizeof(buf), 0);
				if (n <= 0)
					break;
				if (m->video_dec == NULL)
					continue;
				if (!ard_srtp_decrypt(m->video_dec, buf,
						      (gsize)n, &hdr,
						      &hdr_len, &payload,
						      &payload_len) ||
				    hdr == NULL || payload == NULL) {
					if (payload != NULL)
						g_free((guint8 *)payload);
					continue;
				}
				m_detect_codec(m, payload, payload_len);
				m_probe_donl(m, payload, payload_len);
				{
					guint16 seq =
						(guint16)((hdr[2] << 8) |
							   hdr[3]);
					guint32 ts = m_get32(hdr + 4);
					guint32 ssrc = m_get32(hdr + 8);
					gint marker = (hdr[1] & 0x80) != 0;
					gint64 now = m_now_ms();

					m_track_seq(m, ssrc, seq, now);
					m_adopt_ssrc(m, ssrc, now);
					m_queue_pkt(m, ssrc, ts, seq, marker,
						    payload, payload_len,
						    now);
				}
				g_free((guint8 *)payload);
			}
		}
	}
	if (!m->burst_feeding && m->burst_cache_nalus != NULL) {
		ARD_LOG("burst: async cache feed done (%u NALs)",
			m->burst_cache_idx);
		g_ptr_array_free(m->burst_cache_nalus, TRUE);
		m->burst_cache_nalus = NULL;
		g_array_free(m->burst_cache_tiles, TRUE);
		m->burst_cache_tiles = NULL;
		g_array_free(m->burst_cache_ts, TRUE);
		m->burst_cache_ts = NULL;
		m->need_pending_flush = 1;
	}
}

/* vfd is the caller's CACHED video fd: the socket may be closed (and
 * m->udp_video set to -1) by ard_media_stop between our select and the
 * re-reads here — using the cached value keeps every fd_set/select/recv
 * in this loop consistent (a re-read of -1 aborts in glibc's FORTIFY
 * __fdelt_chk inside select()). */
static void
m_rx_video_drain(ArdMedia *m, int vfd)
{
	guint8 buf[65536];

	/* Async burst-cache feed (multi-tile): runs once after the burst
	 * stashed the cache — feeds it interleaved with live-packet
	 * draining, then flushes the buffered live AUs in POC order. */
	if (m->burst_feeding)
		m_burst_cache_feed_phase(m, vfd);
	if (m->need_pending_flush && !m->quit) {
		m->need_pending_flush = 0;
		m_flush_pending_all(m);
		ARD_LOG("burst: flushed pending live AUs after cache feed");
	}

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
		struct sockaddr_in vsrc;
		socklen_t vsrc_len = sizeof(vsrc);
		ssize_t n = recvfrom(vfd, buf, sizeof(buf), 0,
				     (struct sockaddr *)&vsrc, &vsrc_len);
		const guint8 *hdr = NULL; guint8 *payload = NULL;
		gsize hdr_len = 0, payload_len = 0;
		gint dec_ok;
		gint64 now = m_now_ms();

		if (n <= 0)
			break;
		m->rx_video_pkts++;
		m_ring_push(m->pkt_ring, &m->pkt_ring_n,
			&m->pkt_ring_w, now);
		if (m->video_dec == NULL)
			continue;
		dec_ok = ard_srtp_decrypt(m->video_dec, buf, (gsize)n, &hdr,
			&hdr_len, &payload, &payload_len);
		if (!dec_ok || hdr == NULL || payload == NULL) {
			if (payload != NULL)
				g_free((guint8 *)payload);
			continue;
		}
		/* Per-SSRC packet tally: distinguishes "the Mac sends the bottom
		 * tile more" (content) from "our tile mapping collapses streams
		 * onto one tile" (bug).  Even per-SSRC counts but skewed per-tile
		 * enq = mapping bug; skewed per-SSRC = content. */
		if (hdr_len >= 12) {
			guint32 ss = ((guint32)hdr[8] << 24) |
				     ((guint32)hdr[9] << 16) |
				     ((guint32)hdr[10] << 8) | hdr[11];
			gint k, si = -1;
			for (k = 0; k < m->n_seen_ssrcs; k++)
				if (m->seen_ssrcs[k] == ss) { si = k; break; }
			if (si < 0 && m->n_seen_ssrcs < 8) {
				si = m->n_seen_ssrcs++;
				m->seen_ssrcs[si] = ss;
			}
			if (si >= 0)
				m->ssrc_pkts[si]++;
		}
		/* Capture the Mac's video source (RTCP-muxed port) — the
		 * LTRP ack target (reference _send_ltr_ack sends there).
		 * First successfully decrypted packet = the real video
		 * source (stray/foreign packets fail decryption above). */
		if (!m->have_video_src) {
			m->video_src = vsrc;
			m->have_video_src = 1;
			ARD_LOG("rx: video source %s:%u captured (LTRP ack target)",
				inet_ntoa(vsrc.sin_addr),
				(unsigned)ntohs(vsrc.sin_port));
		}
		m_detect_codec(m, payload, payload_len);
		m_probe_donl(m, payload, payload_len);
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
			/* Idle screen (few video packets): kick the async
			 * burst-cache feed even without an incoming packet so
			 * it does not stall on a lock screen. */
			if ((m->burst_feeding || m->need_pending_flush) &&
			    !m->quit && m->udp_video == vfd)
				m_rx_video_drain(m, vfd);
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
		{
			guint fq = m->flush_q != NULL ?
				g_queue_get_length(m->flush_q) : 0;
			gint yq = 0, i;
			for (i = 0; i < 8; i++)
				if (m->yuv_slots[i].frame != NULL)
					yq++;
			ARD_LOG("qtick: flush_q=%u yuv_pend=%d vpkt=%u nsrc=%d ssrc=%u/%u/%u/%u enq=%u/%u/%u/%u blit=%u/%u/%u/%u gate=%d lblit=%" G_GUINT64_FORMAT " lframe=%lldms",
				fq, yq, m->rx_video_pkts, m->n_tile_ssrcs,
				m->ssrc_pkts[0], m->ssrc_pkts[1],
				m->ssrc_pkts[2], m->ssrc_pkts[3],
				m->tile_enq_count[0], m->tile_enq_count[1],
				m->tile_enq_count[2], m->tile_enq_count[3],
				m->tile_blit_count[0], m->tile_blit_count[1],
				m->tile_blit_count[2], m->tile_blit_count[3],
				m->display_gated, m->legacy_blits,
				(long long)(m->last_legacy_blit_ms > 0 ?
					m_now_ms() - m->last_legacy_blit_ms : -1));
			/* Stall telemetry: blit-cadence vs arrival-cadence gap stats
			 * over the last ~1024 events (≈4-7 s at full rate). */
			{
				gint64 bmax, bspan, pmax, pspan;
				guint b50, b150, b400, p50, p150, p400;
				m_ring_gaps(m->blit_ring, m->blit_ring_n,
					m->blit_ring_w, &bmax, &bspan,
					&b50, &b150, &b400);
				m_ring_gaps(m->pkt_ring, m->pkt_ring_n,
					m->pkt_ring_w, &pmax, &pspan,
					&p50, &p150, &p400);
				ARD_LOG("stall-telem: blit n=%u span=%lldms max=%lldms >50=%u >150=%u >400=%u | pkt n=%u span=%lldms max=%lldms >50=%u >150=%u >400=%u | conv_avg=%llums conv_max=%lldms conv_n=%u stale=%u",
					m->blit_ring_n, (long long)bspan,
					(long long)bmax, b50, b150, b400,
					m->pkt_ring_n, (long long)pspan,
					(long long)pmax, p50, p150, p400,
					m->yuv_conv_n ? (unsigned long long)
						(m->yuv_conv_us / m->yuv_conv_n / 1000) : 0,
					(long long)(m->yuv_conv_max_us / 1000),
					m->yuv_conv_n, m->yuv_dropped);
			}
			/* fix-5: commit telemetry — commits per tick, tiles per
			 * commit, strips overwritten (ring full), and the age of the
			 * oldest uncommitted strip. */
			{
				guint64 dc = m->commit_count - m->telem_last_commits;
				m->telem_last_commits = m->commit_count;
				ARD_LOG("commit-telem: commits/tick=%" G_GUINT64_FORMAT
					" tiles/commit=%.2f max_tiles=%d overwritten=%u oldest_uncommitted=%lldms",
					dc,
					m->commit_count ?
						(double)m->commit_tiles_total /
						(double)m->commit_count : 0.0,
					m->commit_max_tiles, m->strip_overwritten,
					(long long)m->oldest_uncommitted_ms);
			}
		}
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
		/* Fresh SSRC-group adoption (fix 3): the current group stopped
		 * publishing >= 2 s ago and a fresh consecutive group is
		 * accumulating — swap to it (blacklist + restart + FIR). */
		m_check_fresh_group(m, m_now_ms());
		/* Decoder-restart watchdog (fix 2, reference _check_stall):
		 * FIR escalation alone cannot clear a WEDGED decoder context
		 * (packets arrive, no frames out).  Two paths:
		 *  - wedge: no frame >= 8 s, packets flowing, NO recent
		 *    loss-driven error (a loss stall uses the no-flush FIR
		 *    recovery — a restart would orphan healthy tiles' DPB);
		 *  - long stall: no frame >= 15 s while packets still arrive
		 *    (no packets at all = Apple isn't encoding; restart
		 *    can't help — the existing 3 s arm + FIR covers that).
		 * Restart = fresh codec context from harvested params + the
		 * await_key gate (P-frames drop until the FIR'd IDR). */
		{
			gint64 now2 = m_now_ms();
			gint64 frame_gap = 0, pkt_quiet = G_MAXINT64;
			gint64 last_rst, last_err;
			gint do_restart = 0;
			gint have_frames = 0;

			g_mutex_lock(&m->lock);
			/* No frame EVER published yet (cold start / burst):
			 * frame_gap would be nonsense — the display gate + the
			 * existing 3 s silence-arm own that window, not this
			 * watchdog (it fired at connect with G_MAXINT64 before
			 * the first blit). */
			if (m->last_frame_ms > 0) {
				have_frames = 1;
				frame_gap = now2 - m->last_frame_ms;
			}
			if (m->last_video_ms > 0)
				pkt_quiet = now2 - m->last_video_ms;
			last_rst = m->last_decoder_restart_ms;
			last_err = m->gate_last_missing_ref_ms;
			g_mutex_unlock(&m->lock);

			if (have_frames &&
			    frame_gap >= 8000 && pkt_quiet < 500 &&
			    (last_err == 0 || now2 - last_err >= 8000) &&
			    now2 - last_rst >= 3000) {
				do_restart = 1;
				ARD_WARN("restart: no frame for %" G_GINT64_FORMAT
					" ms, packets flowing, no recent loss — decoder restart + FIR (wedge path)",
					frame_gap);
			} else if (have_frames &&
				   frame_gap >= 15000 && pkt_quiet < 1500 &&
				   now2 - last_rst >= 8000) {
				do_restart = 1;
				ARD_WARN("restart: no frame for %" G_GINT64_FORMAT
					" ms, packets flowing — decoder restart + FIR (long-stall path)",
					frame_gap);
			}
			if (do_restart) {
				m->last_decoder_restart_ms = now2;
				m_decoder_restart(m);
				g_mutex_lock(&m->lock);
				m->last_fir_ms = 0;	/* bypass rate-limit */
				g_mutex_unlock(&m->lock);
				m_send_fir(m, now2);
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

/* Lightweight HEVC IRAP detector for the single-tile burst-drain early
 * exit: does this RTP payload deliver an IRAP NALU (type 16..21)?  No
 * full reassembly — AP (48): walk the size-table sub-NALUs checking each
 * 2-byte NAL header; FU (49): the FU header byte's low 6 bits are the
 * inner NAL type (a START bit with an IRAP type begins an IRAP fragment).
 * ap_donl follows the probed layout (default 1 = DONL present).  Best
 * effort: a miss just falls back to the drain deadline. */
static gint
m_hevc_payload_has_irap(const guint8 *p, gsize n, gint ap_donl)
{
	guint nt;
	gsize pos;

	if (n < 3)
		return 0;
	nt = (p[0] >> 1) & 0x3F;
	if (nt == 48) {				/* aggregation packet */
		pos = (ap_donl == 2) ? 2 : 4;
		while (pos + 2 <= n) {
			guint16 size = (guint16)((p[pos] << 8) | p[pos + 1]);
			pos += 2;
			if (size == 0 || pos + size > n)
				break;
			if (size >= 2) {
				guint t = (p[pos] >> 1) & 0x3F;
				if (t >= 16 && t <= 21)
					return 1;
			}
			pos += size;
		}
	} else if (nt == 49) {			/* fragmentation unit */
		guint fu_hdr = p[2];
		guint inner = fu_hdr & 0x3F;
		if ((fu_hdr & 0x80) && inner >= 16 && inner <= 21)
			return 1;
	}
	return 0;
}

static gint
m_burst(ArdMedia *m)
{
	/* 1 = OK, 0 = starved (reason/pkts set), -1 = transport error. */
	GPtrArray *pkts =
		g_ptr_array_new_with_free_func((GDestroyNotify)m_rpkt_free);
	GPtrArray *tile_nalus = NULL;
	GArray *burst_tiles = NULL;	/* parallel per-NAL tile indices */
	GArray *burst_ts = NULL;	/* parallel per-NAL frame times */
	GByteArray *sps = NULL, *pps = NULL;
	gint64 now = m_now_ms();
	guint32 i;

	m->had_burst_idr = 0;
	m->burst_idr_tiles = 0;
	m->last_publish_ms = 0;

	gint bf_conf = 0, bf_mark = 0;	/* first-frame-ready flags (step 1) */
	gint hevc_ready = 0;		/* item 4: early-FIR re-rooted all tiles
					 * (hoisted: the starved-wait below must
					 * skip when the drain exited early) */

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
		/* Item 4: early-FIR + HEVC readiness tracking. */
		guint32 d_ssrcs[8];		/* distinct SSRCs seen */
		guint32 d_post_fir[8];		/* marked AUs per SSRC after FIR */
		gint n_d_ssrcs = 0;
		gint fir_sent = 0;
		gint64 fir_sent_ms = 0;
		gint unrooted = 0;
		/* HEVC single-tile early exit: the multi-tile readiness above
		 * needs >= 4 SSRCs, so a 1-tile HEVC stream would otherwise drain
		 * the FULL M_BURST_DRAIN_MS (2.5 s) — a long black+cursor window
		 * before the first frame.  Exit as soon as the first COMPLETE
		 * keyframe AU is collected (an IRAP NALU seen, then the AU's
		 * marker): the seed can then paint immediately.  (AVC does not use
		 * this IRAP probe — its keyframe is NAL type 5, and the
		 * config-packet+marker probe (bf_conf && bf_mark) below already
		 * exits its drain early.) */
		gint st_idr_seen = 0;
		gint st_done = 0;
		gint hevc_1t = (m->s != NULL) ?
			(m->s->video_mode == ARD_VIDEO_MODE_HEVC_1T) : 0;

		if (fd >= 0)
			setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		while (fd >= 0 && m->quit == 0 && m_now_ms() < deadline &&
		       !(bf_conf && bf_mark) && !hevc_ready && !st_done) {
			guint8 tmp[65536];
			ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
			if (n > 0) {
				RPKT *r = g_new0(RPKT, 1);
				r->data = g_memdup2(tmp, (gsize)n);
				r->len = (gsize)n;
				g_ptr_array_add(pkts, r);
				last_recv = m_now_ms();
				if (m->video_dec != NULL) {
					/* Per-packet probe. ard_srtp_decrypt
					 * is idempotent (ROC derived from the
					 * packet's own seq), so the later scan
					 * re-decrypting the same packet is
					 * safe. */
					const guint8 *ph = NULL;
					guint8 *pp = NULL;
					gsize phl = 0, ppl = 0;
					if (ard_srtp_decrypt(m->video_dec,
							tmp, (gsize)n,
							&ph, &phl,
							&pp, &ppl)) {
						/* AVC first-frame-ready probe. */
						if (!bf_mark && pp != NULL &&
						    ppl > 0 &&
						    pp[0] == ARD_APPLE_CONFIG_MARK)
							bf_conf = 1;
						/* Item 4: track SSRCs + markers
						 * for the early FIR + readiness
						 * (HEVC multi-tile). */
						if (ph != NULL && phl >= 12) {
							guint32 ss = m_get32(ph + 8);
							gint marker = (ph[1] & 0x80) != 0;
							gint k, si = -1;
							if (marker && !bf_mark)
								bf_mark = 1;
							/* Single-tile early exit: IRAP seen,
							 * then the AU's marker → the first
							 * keyframe AU is complete. */
							if (hevc_1t && !st_done) {
								if (!st_idr_seen &&
								    pp != NULL && ppl > 0 &&
								    m_hevc_payload_has_irap(pp,
									    ppl,
									    m->hevc_ap_donl))
									st_idr_seen = 1;
								if (st_idr_seen && marker) {
									st_done = 1;
									hevc_ready = 1;
									ARD_LOG("burst: single-tile keyframe AU complete at %u pkts — early drain exit",
										(unsigned)pkts->len);
								}
							}
							for (k = 0; k < n_d_ssrcs; k++)
								if (d_ssrcs[k] == ss) {
									si = k;
									break;
								}
							if (si < 0 && n_d_ssrcs < 8) {
								si = n_d_ssrcs++;
								d_ssrcs[si] = ss;
								d_post_fir[si] = 0;
							}
							/* Readiness signal: a
							 * post-FIR MARKED AU per
							 * SSRC.  (IRAP-based
							 * readiness was tried and
							 * reverted: the Mac does
							 * NOT answer a mid-burst
							 * FIR with per-tile IDRs —
							 * it ignores it until the
							 * session is established —
							 * so waiting for IRAPs only
							 * ever burned the 600 ms
							 * cap.  Markers exit the
							 * drain in ~3 ms; the
							 * picture comes from the
							 * rx-start FIR + live IDR,
							 * which is fast.) */
							if (si >= 0 && fir_sent && marker)
								d_post_fir[si]++;
							/* Early FIR: fire as soon as
							 * the tile SSRCs are known
							 * (>= 4 distinct = the
							 * 4-tile HEVC group).  This
							 * puts a fresh IDR for EVERY
							 * tile into the burst itself. */
							if (!fir_sent && n_d_ssrcs >= 4) {
								fir_sent = 1;
								fir_sent_ms = m_now_ms();
								m_send_fir_targets(m, d_ssrcs,
									n_d_ssrcs, 0);
								ARD_LOG("burst: early FIR to %d SSRC(s) at %u pkts — readiness wait <= %d ms",
									n_d_ssrcs,
									(unsigned)pkts->len,
									M_BURST_READY_MS);
							}
							/* Readiness: every SSRC has
							 * a post-FIR marked AU, capped
							 * at M_BURST_READY_MS. */
							if (fir_sent) {
								gint all = 1;
								unrooted = 0;
								for (k = 0; k < n_d_ssrcs; k++)
									if (d_post_fir[k] == 0) {
										all = 0;
										unrooted++;
									}
								if (all)
									hevc_ready = 1;
								else if (m_now_ms() - fir_sent_ms >= M_BURST_READY_MS) {
									hevc_ready = 1;	/* cap */
									ARD_LOG("burst: readiness cap %d ms — drain exit with %d SSRC(s) unre-rooted",
										M_BURST_READY_MS,
										unrooted);
								}
							}
						}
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
		if (hevc_ready && !st_done)
			ARD_LOG("burst: HEVC ready at %u pkts — early drain exit (early FIR re-rooted tiles)",
				(unsigned)pkts->len);
		else if (bf_conf && bf_mark)
			ARD_LOG("burst: first-frame ready at %u pkts — "
				"early drain exit", (unsigned)pkts->len);
		/* st_done (single-tile keyframe complete) already logged in the
		 * probe — no extra post-loop line. */
	}

	/* 2) Starved wait + settle — skipped when an early-exit fired
	 *    (AVC first-frame-ready OR item-4 HEVC readiness: the backlog
	 *    already covers a full re-rooted frame; waiting longer is pure
	 *    startup latency — the 750 ms starved wait was firing right
	 *    after the early drain exit). */
	if (pkts->len < M_BURST_MIN_PKTS && !(bf_conf && bf_mark) &&
	    !hevc_ready)
		g_usleep((gulong)M_BURST_WAIT_MS * 1000);
	if (!(bf_conf && bf_mark) && !hevc_ready)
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
		guint fu_dump_n = 0;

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
			m_detect_codec(m, payload, payload_len);
			m_probe_donl(m, payload, payload_len);
			/* Dump facility: first raw FU fragments (hex) — identical
			 * p[3:5] across fragments of one AU ⇒ DONL present. */
			if (m->is_hevc == 2 && fu_dump_n < 4 &&
			    payload_len >= 3 &&
			    ((payload[0] >> 1) & 0x3F) == 49) {
				gchar dtag[32];
				g_snprintf(dtag, sizeof(dtag),
					"FU[%u] raw payload", fu_dump_n);
				m_hevc_dump(dtag, payload,
					payload_len < 24 ? payload_len : 24,
					0);
				fu_dump_n++;
			}
			if (first_payload_logs < 8) {
				char hx[320]; gint off = 0;
				int q;
				/* AP packets get the full dump (param-set
				 * hunting — layout probe); others 32 B. */
				gint lim = (payload_len >= 8 &&
				    ((payload[0] >> 1) & 0x3F) == 48)
					? (gint)payload_len : 32;
				if (lim > 100)
					lim = 100;
				for (q = 0; q < lim && q < (int)payload_len; q++)
					off += g_snprintf(hx + off,
						sizeof(hx) - off, "%02x ",
						payload[q]);
				ARD_LOG("burst: first payload[%d] len=%u: %s",
					first_payload_logs,
					(unsigned)payload_len, hx);
				first_payload_logs++;
			}
			if (payload_len >= 8 && payload[0] == ARD_APPLE_CONFIG_MARK) {
				char cfx[768]; gint coff = 0; int q;
				GByteArray *cs = NULL, *cp = NULL;
				for (q = 0; q < (int)payload_len && q < 480; q++) {
					coff += g_snprintf(cfx + coff, sizeof(cfx) - coff,
						"%02x", (int)payload[q]);
					if (q + 1 < (int)payload_len && q + 1 < 480)
						coff += g_snprintf(cfx + coff, sizeof(cfx) - coff,
							((q & 15) == 15) ? "\n  " : " ");
				}
				ARD_LOG("burst: CONFIG(%u bytes):\n  %s",
					(unsigned)payload_len, cfx);
				/* Harvest the param sets HERE, marker-independently: the
				 * per-group scan below only looks inside MARKER groups, but
				 * loss on a flaky AP can strand the CONFIG packet in a
				 * marker-less (ssrc,ts) group (observed 2026-12-05: 160-pkt
				 * marker-less group + 3-pkt marker group; CONFIG landed in
				 * the former → sps stayed NULL → false "missing-param-sets"
				 * starvation → re-handshake loop → "stream did not start").
				 * Any CONFIG packet carries a valid avcC for this stream. */
				{
					gint ok = ard_parse_avc_config(payload,
						payload_len, &cs, &cp);
					if (ok && cs != NULL) {
						ard_bafree(&sps);
						sps = cs;
						ard_bafree(&pps);
						pps = cp;	/* may be NULL */
						ARD_LOG("burst: CONFIG harvested in scan "
							"(sps=%u B, pps=%u B)",
							(unsigned)sps->len,
							pps ? (unsigned)pps->len : 0);
					} else {
						ard_bafree(&cs);
						ard_bafree(&cp);
					}
				}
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
			gint ntiles = 0;
			g_mutex_lock(&m->lock);
			m->active_ssrc = primary;
			m->have_active = 1;
			m->n_tile_ssrcs = 0;
			/* tier-0 group: one SSRC per tile (tilesPerFrame=4 offer
			 * → 4 consecutive SSRCs; reference get_primary_ssrc_group) */
			if (m->video_dec != NULL)
				ntiles = (gint)ard_srtp_ssrc_group(
					m->video_dec, 0, m->tile_ssrcs, 8);
			m->n_tile_ssrcs = ntiles;
			g_mutex_unlock(&m->lock);
			ARD_LOG("SSRC group (tier 0): %d ssrc(s), first=0x%08x",
				ntiles, primary);
		}

		/* Process groups: marker groups → AVC scan + reassemble;
		 * marker-less → seed into the live pipeline. */
		tile_nalus = g_ptr_array_new_with_free_func(
			(GDestroyNotify)m_gba_free);
		burst_tiles = g_array_new(FALSE, FALSE, sizeof(gint));
		burst_ts = g_array_new(FALSE, FALSE, sizeof(guint32));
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

				REMMINA_PLUGIN_DEBUG("burst: grp[%u] ssrc=0x%08x ts=0x%x pkts=%u marker=%d",
					(unsigned)gn, ssrc,
					(guint32)(key & 0xFFFFFFFFu),
					(unsigned)grp->len,
					m_group_has_marker(grp));
				if (!m_group_has_marker(grp)) {
					g_array_append_val(pending_keys, key);
					continue;
				}
				g_mutex_lock(&m->lock);
				mapped = m_ssrc_active_locked(m, ssrc);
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
								ard_reassemble_video(
									bufs,
									(gint)
									packets->len,
									0,
									m->is_hevc == 2,
									(m->hevc_ap_donl == 2)
										? 2 : 1,
									(m->hevc_fu_donl == 2)
										? 2 : 1);
							REMMINA_PLUGIN_DEBUG("burst: grp[%u] reassemble done: %d NALs",
								(unsigned)gn,
								nalus ? (int)nalus->len : -1);
							m_harvest_hevc_params(m, nalus);
							if (nalus != NULL) {
								/* Diagnostic: dump the first reassembled
								 * keyframe NAL (Annex-B) for offline
								 * decode analysis (ARD_HEVC_DUMP). */
								if (m->is_hevc == 2 &&
								    !m->hevc_kf_dumped) {
									guint32 q;
									for (q = 0; q < nalus->len; q++) {
										GByteArray *nb3 =
											g_ptr_array_index(nalus, q);
										if (nb3->len >= 2 &&
										    ard_nal_is_keyframe_hevc(nb3->data, nb3->len)) {
											GByteArray *ab = g_byte_array_new();
											guint8 sc[4] = { 0, 0, 0, 1 };
											g_byte_array_append(ab, sc, 4);
											g_byte_array_append(ab, nb3->data, nb3->len);
											m_hevc_dump("keyframe-nal (annexb)",
												ab->data, ab->len, 1);
											g_byte_array_free(ab, TRUE);
											m->hevc_kf_dumped = 1;
											ARD_LOG("hevc: keyframe NAL dumped (%u B)",
												(unsigned)nb3->len);
											break;
										}
									}
								}
								/* Diagnostic: every reassembled NAL type
								 * (param-set hunting — the 2026-12-05 HEVC
								 * regression starved with zero VPS/SPS found). */
								guint32 j;
								for (j = 0; j < nalus->len; j++) {
									GByteArray *nbj =
										g_ptr_array_index(
											nalus, j);
									if (nbj->len == 0)
										continue;
									REMMINA_PLUGIN_DEBUG("burst: grp[%u] nalu[%u/%u] type=%u len=%u",
										(unsigned)gn,
										j,
										(unsigned)nalus->len,
										(m->is_hevc == 2)
											? ((nbj->data[0] >> 1) & 0x3F)
											: (nbj->data[0] & 0x1F),
										(unsigned)nbj->len);
								}
								for (i = 0;
								    i < nalus->len;
								    i++) {
									GByteArray *nb =
										g_ptr_array_index(
											nalus,
											i);
									guint8 t;
									gint is_kf;
									if (nb->
										len ==
										0)
										continue;
									if (m->is_hevc == 2) {
										t = (nb->data[0] >> 1) & 0x3F;
										is_kf = (t >= ARD_HEVC_NAL_IRAP_LO &&
											t <= ARD_HEVC_NAL_IRAP_HI);
										if (!is_kf && t > 31)
											continue;	/* non-VCL */
									} else {
										t =
											nb->data[0] &
											0x1F;
										is_kf = (t == 5);
										if (!is_kf && (t < 1 || t > 5))
											continue;
									}
									if (is_kf) {
										/* Single-tile: a new IDR
										 * replaces stale slices.
										 * Multi-tile: KEEP everything —
										 * each tile carries its own
										 * IDR, and a global reset
										 * would discard 3/4 of the
										 * keyframes (tiles 0-2). */
										if (m->n_tile_ssrcs <= 1) {
											g_ptr_array_set_size(
												tile_nalus,
												0);
											g_array_set_size(
												burst_tiles,
												0);
											g_array_set_size(
												burst_ts, 0);
										}
										m->
										had_burst_idr =
											1;
										{
											/* Per-tile burst
											 * gate (gap 7):
											 * remember WHICH
											 * tiles got their
											 * IDR in the burst. */
											gint bt2 =
												m_ssrc_tile_idx(
													m,
													ssrc);
											if (bt2 >= 0 &&
											    bt2 < 8)
												m->
												burst_idr_tiles |=
													(1u <<
														bt2);
										}
									}
									g_ptr_array_add(
										tile_nalus,
										g_byte_array_ref(nb));
									{
										gint bt =
											m_ssrc_tile_idx(
												m, ssrc);
										g_array_append_val(
											burst_tiles,
											bt);
										guint32 bts =
											(guint32)(key &
												0xFFFFFFFFu);
										g_array_append_val(
											burst_ts,
											bts);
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
			/* Diagnostic: dump the seeded group's first packet
			 * payload (identify foreign/param packets — the
			 * 2026-12-05 HEVC round seeded 3 one-packet groups
			 * from foreign SSRCs that reassembled to 0 NALs). */
			if (grp->len > 0) {
				MPkt *fp = g_ptr_array_index(grp, 0);
				char hx[96]; gint off = 0;
				gint q;
				for (q = 0; q < 24 && q < (gint)fp->len; q++)
					off += g_snprintf(hx + off,
						sizeof(hx) - off, "%02x ",
						fp->payload[q]);
				REMMINA_PLUGIN_DEBUG("burst_seed: pkt0 len=%u: %s",
					(unsigned)fp->len, hx);
			}
			/* Diagnostic: peek-reassemble marker-less groups — HEVC param
			 * sets can hide here (the burst skips them by design; the
			 * 2026-12-05 regression starved with zero VPS/SPS found). */
			if (m->is_hevc == 2 && grp->len > 0) {
				GPtrArray *sp = m_sorted_group(grp);
				ArdBuf *bb = g_new0(ArdBuf, sp->len);
				guint32 q;
				for (q = 0; q < sp->len; q++) {
					MPkt *pp = g_ptr_array_index(sp, q);
					bb[q].data = pp->payload;
					bb[q].len = pp->len;
				}
				{
					GPtrArray *pn = ard_reassemble_video(bb,
						(gint)sp->len, 0, 1,
						(m->hevc_ap_donl == 2) ? 2 : 1, (m->hevc_fu_donl == 2) ? 2 : 1);
					if (pn != NULL) {
						for (q = 0; q < pn->len; q++) {
							GByteArray *nb2 =
								g_ptr_array_index(pn, q);
							REMMINA_PLUGIN_DEBUG("burst_seed: nalu type=%u len=%u",
								(nb2->len >= 2)
									? ((nb2->data[0] >> 1) & 0x3F)
									: 0,
								(unsigned)nb2->len);
						}
						g_ptr_array_free(pn, TRUE);
					} else {
						REMMINA_PLUGIN_DEBUG("burst_seed: 0 nalus");
					}
				}
				g_free(bb);
				g_ptr_array_free(sp, FALSE);
			}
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

	if (sps == NULL &&
	    !(m->is_hevc == 2 && m->hevc_vps != NULL && m->hevc_sps != NULL)) {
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

	/* Params present but NO IDR: the burst caught a split/truncated
	 * keyframe — loss on a flaky AP strands fragments across (ssrc,ts)
	 * groups (observed 2026-12-05: 3-pkt marker group reassembled to one
	 * non-IDR NAL).  The slices in tile_nalus are incomplete; feeding
	 * them would conceal from a partial DPB (flat-green picture), and a
	 * truncated slice may not even raise decode_error_flags, leaving the
	 * gate unarmed.  Drop the slices and arm the quality gate NOW (same
	 * call the sequence-gap path uses) so the FIR machinery pulls a clean
	 * IDR within the escalation window instead of painting a half-picture. */
	if (!m->had_burst_idr) {
		if (tile_nalus->len > 0) {
			ARD_LOG("burst: no IDR — dropping %u truncated slice NAL(s), arming recovery gate (FIR)",
				(unsigned)tile_nalus->len);
			g_ptr_array_set_size(tile_nalus, 0);
		} else {
			ARD_LOG("burst: no IDR — arming recovery gate (FIR)");
		}
		m_gate_mark_error(m, now);
	} else {
		/* Per-tile burst gate (gap 7, reference: FIR for any tile
		 * without an IDR in the burst): had_burst_idr only catches
		 * "no IDR at all" — tiles 1-3 can still wait for the periodic
		 * FIR.  Arm now so the escalation pulls their IDRs promptly. */
		gint miss = m_burst_tiles_missing_idr(m);
		if (miss > 0) {
			ARD_LOG("burst: %d/%d tile(s) without burst IDR — arming recovery gate (FIR)",
				miss, m->n_tile_ssrcs);
			m_gate_mark_error(m, now);
		}
	}

	/* 4) Install params + feed the burst NALs. */
	if (m->is_hevc == 2) {
		/* HEVC: param sets ride in-band; m_harvest_hevc_params already
		 * installed them (ard_decoder_set_params_hevc).  m->avc_* stay
		 * NULL — the 0x92 avcC harvest does not apply (and the AVC path
		 * below would deref a NULL sps). */
		ARD_LOG("burst: install (hevc): in-band params %s",
			m->hevc_params_ok ? "installed" : "MISSING");
		ard_bafree(&sps);
		ard_bafree(&pps);
	} else {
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
	{
		guint32 fed = 0;
		gint multi = (m->is_hevc == 2 && m->n_tile_ssrcs > 1);

		if (multi) {
			/* Fix 1: SKIP the seed when any tile lacks a burst
			 * IDR — the NORMAL case (Apple IDRs tile 0 only;
			 * tiles 1-3 are P-only).  The seed's only purpose
			 * is a ready picture; without an IDR for every tile
			 * it can never produce a complete picture, and it
			 * costs a multi-second SYNCHRONOUS worker stall
			 * during which the kernel socket buffer fills —
			 * the post-seed cap-drop storm (20 drops, all
			 * tiles awaiting, log 2026-12-11) and the late
			 * FIR (first one only after the seed finished).
			 * The gate is armed above; the rx thread's first
			 * drain_fir pulls a fresh IDR within ~1 tick of
			 * start.  Worst case the picture arrives at the
			 * Mac's next periodic IDR (~1.4 s) + FIR RTT. */
			gint miss_seed = m_burst_tiles_missing_idr(m);

			if (!m->had_burst_idr || miss_seed > 0) {
				ARD_LOG("burst: %d/%d tile(s) lack burst IDR — SKIPPING seed (gate armed; FIR at rx start; picture at next IDR)",
					miss_seed, m->n_tile_ssrcs);
			} else {
				/* Item 4: TRIMMED seed — feed only from each
				 * tile's NEWEST IRAP onward (the early FIR's
				 * fresh IDRs), not the whole backlog.  Every
				 * tile has an IDR here (miss_seed==0, thanks to
				 * the early FIR), so the DPB re-roots at those
				 * IDRs and the live continuation decodes against
				 * them — no wait for a live IDR.  Short seed =
				 * fast, and it can't overflow the queue.
				 * tile_nalus is ts-major (round-robin across
				 * tiles); feeding a per-tile suffix preserves
				 * that order.  Decode-only (no latch/blit). */
				gint seed_start[8];
				gint t;
				for (t = 0; t < 8; t++)
					seed_start[t] = -1;
				for (i = 0; i < tile_nalus->len; i++) {
					GByteArray *nb =
						g_ptr_array_index(tile_nalus, i);
					gint bt = (burst_tiles != NULL &&
						    i < (guint)burst_tiles->len)
						? g_array_index(burst_tiles,
							    gint, i) : -1;
					if (bt >= 0 && bt < 8 && nb->len > 0 &&
					    ard_nal_is_keyframe_hevc(nb->data,
								     nb->len))
						seed_start[bt] = (gint)i; /* newest wins */
				}
				ard_decoder_set_suppress_latch(m->decoder,
					ard_burst_retain_on() ? 0 : 1);
				{
					guint32 fed_n = 0;
					for (i = 0; i < tile_nalus->len; i++) {
						GByteArray *nb =
							g_ptr_array_index(tile_nalus, i);
						gint bt = (burst_tiles != NULL &&
							    i < (guint)burst_tiles->len)
							? g_array_index(burst_tiles,
								    gint, i) : -1;
						if (nb->len == 0)
							continue;
						/* Skip NALUs before this tile's
						 * newest IDR. */
						if (bt >= 0 && bt < 8 &&
						    seed_start[bt] >= 0 &&
						    (gint)i < seed_start[bt])
							continue;
						ard_decoder_feed_nalu(m->decoder,
								      nb->data,
								      nb->len);
						fed_n++;
					}
					fed = fed_n;
					ARD_LOG("burst: seeded DPB decode-only TRIMMED (%u of %u NALs, from each tile's newest IDR)",
						fed_n, (guint)tile_nalus->len);
				}
				ard_decoder_set_suppress_latch(m->decoder, 0);
			}
		} else {
			/* Single-tile / AVC: synchronous feed with per-NAL
			 * blit (proven fast: ~130 feeds ≈ 1.3 s). */
			for (i = 0; i < tile_nalus->len; i++) {
				GByteArray *nb =
					g_ptr_array_index(tile_nalus, i);
				if (nb->len == 0)
					continue;
				if ((m->is_hevc == 2)
					? ard_nal_is_keyframe_hevc(nb->data,
								   nb->len)
					: ((nb->data[0] & 0x1F) == 5))
					m_gate_mark_idr(m, m_now_ms());
				m_feed_nalu_tile(m, nb->data, nb->len, -1);
				fed++;
				if (ard_decoder_last_corrupt(m->decoder))
					m_gate_mark_error(m, m_now_ms());
			}
			ARD_LOG("burst: fed %u of %u NALs (sync)", fed,
				(guint)tile_nalus->len);
		}
	}
	{
		if (tile_nalus != NULL)
			g_ptr_array_free(tile_nalus, TRUE);
		if (burst_tiles != NULL)
			g_array_free(burst_tiles, TRUE);
		if (burst_ts != NULL)
			g_array_free(burst_ts, TRUE);
		g_ptr_array_free(pkts, TRUE);
		ard_bafree(&sps);
		ard_bafree(&pps);
		m->last_publish_ms = m_now_ms();
	}
	return 1;
}

/* ================================================================== */
/*  Per-attempt state (freed/recreated on STARVED retry)              */
/* ================================================================== */

static void
m_state_reset(ArdMedia *m)
{
	/* Drain the async decode queue (free any pending flush tasks).  The
	 * worker is not running here — prepare/retry happen before the ⑦
	 * spawn, and teardown joins it before this (same contract that lets
	 * m_state_reset free the decoder the RX/RTCP threads use). */
	if (m->flush_q != NULL) {
		g_mutex_lock(&m->flush_q_lock);
		while (!g_queue_is_empty(m->flush_q)) {
			MFlushTask *t = g_queue_pop_head(m->flush_q);
			if (t != NULL) {
				if (t->nalus != NULL)
					g_ptr_array_free(t->nalus, TRUE);
				g_free(t);
			}
		}
		g_mutex_unlock(&m->flush_q_lock);
		m->fl_telem_enq = m->fl_telem_proc = m->fl_telem_drop_nodec = 0;
		m->fl_telem_empty = m->fl_telem_qmax = m->fl_telem_nalus_null = 0;
		m->fl_telem_dropped = 0;
		m->fl_time_total_us = m->fl_time_feed_us = m->fl_time_ack_us = 0;
		m->fl_time_max_us = 0;
		m->fl_time_n = 0;
		m->fl_time_blit_us = 0;
	}
	/* Free any pending per-tile YUV slots + release the convert thread's
	 * thread-local sws/output (the convert thread is not running here —
	 * same contract as above). */
	{
		gint i;
		g_mutex_lock(&m->yuv_q_lock);
		for (i = 0; i < 8; i++) {
			if (m->yuv_slots[i].frame != NULL) {
				g_free(m->yuv_slots[i].frame->buf);
				g_free(m->yuv_slots[i].frame);
				m->yuv_slots[i].frame = NULL;
			}
		}
		g_mutex_unlock(&m->yuv_q_lock);
		m->yuv_q_max = 0;
		m->yuv_dropped = 0;
	}
	if (m->yuv_sws != NULL) {
		sws_freeContext(m->yuv_sws);
		m->yuv_sws = NULL;
		m->yuv_sws_w = m->yuv_sws_h = 0;
	}
	g_free(m->yuv_bgra);
	m->yuv_bgra = NULL;
	m->yuv_bgra_size = 0;
	/* fix-1/2: free the per-tile strip rings (convert thread is joined
	 * by now — same contract as the slots above). */
	{
		gint i, j;
		for (i = 0; i < 8; i++)
			for (j = 0; j < STRIP_RING_DEPTH; j++) {
				g_free(m->tile_rings[i].slots[j].bgra);
				m->tile_rings[i].slots[j].bgra = NULL;
				m->tile_rings[i].slots[j].cap = 0;
				m->tile_rings[i].slots[j].state = 0;
			}
	}
	m->raw_armed = 0;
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
	if (m->hevc_vps) {
		g_byte_array_free(m->hevc_vps, TRUE);
		m->hevc_vps = NULL;
	}
	if (m->hevc_sps) {
		g_byte_array_free(m->hevc_sps, TRUE);
		m->hevc_sps = NULL;
	}
	if (m->hevc_pps)
		g_ptr_array_set_size(m->hevc_pps, 0);	/* free elements, keep the array (m_state_reset runs per attempt; the array is not re-created) */
	m->is_hevc = 0;		/* re-detect per attempt */
	m->hevc_ap_donl = 0;
	m->hevc_fu_donl = 0;
	m->hevc_kf_dumped = 0;
	m->hevc_params_ok = 0;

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
	m->n_tile_ssrcs = 0;
	m->feed_pts = 0;
	m->tile_slot_h = 0;
	memset(m->pts_ring, 0, sizeof(m->pts_ring));
	/* Free any stashed async burst cache + reset feed state. */
	if (m->burst_cache_nalus != NULL) {
		g_ptr_array_free(m->burst_cache_nalus, TRUE);
		m->burst_cache_nalus = NULL;
	}
	if (m->burst_cache_tiles != NULL) {
		g_array_free(m->burst_cache_tiles, TRUE);
		m->burst_cache_tiles = NULL;
	}
	if (m->burst_cache_ts != NULL) {
		g_array_free(m->burst_cache_ts, TRUE);
		m->burst_cache_ts = NULL;
	}
	m->burst_cache_idx = 0;
	m->burst_feeding = 0;
	m->need_pending_flush = 0;
	m->ltr_last_acked = 0;	/* DONL counter restarts per session */
	m->have_video_src = 0;	/* re-capture the video source per attempt */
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
	m->burst_idr_tiles = 0;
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
	m->hevc_pps = g_ptr_array_new_with_free_func(
		(GDestroyNotify)m_gba_free);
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
		/* The consecutive-SSRC grouping caps groups at tilesPerFrame
		 * (one SSRC per tile): 4 for HEVC 4-tile, 1 for HEVC
		 * single-tile and for AVC (always a single self-contained
		 * picture — 4-tile AVC misresolves cross-tile refs). */
		m->video_dec->tiles_per_frame =
			(m->s->video_mode == ARD_VIDEO_MODE_HEVC) ? 4 : 1;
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

	/* ⑦ Spawn RX + RTCP + the async decode worker + the convert/publish
	 * thread. */

	if (m->flush_q == NULL) {
		m->flush_q = g_queue_new();
		g_mutex_init(&m->flush_q_lock);
		g_cond_init(&m->flush_q_cond);
		/* yuv slots are zero-initialized (ArdMedia g_new0); init their
		 * lock/cond once here. */
		g_mutex_init(&m->yuv_q_lock);
		g_cond_init(&m->yuv_q_cond);
		/* fix-1/2: strip rings are zero-initialized (state=0 = free);
		 * init the ring lock once here. */
		g_mutex_init(&m->strip_lock);
	}
	if (!m->flush_started) {
		m->flush_started = 1;
		pthread_create(&m->flush_thread, NULL, m_flush_thread, m);
	}
	if (!m->yuv_started) {
		m->yuv_started = 1;
		pthread_create(&m->yuv_thread, NULL, m_yuv_thread, m);
	}
	if (!m->rx_started && m->udp_video >= 0) {
		m->rx_started = 1;
		pthread_create(&m->rx_thread, NULL, m_rx_thread, m);
		/* Live start: hold the first screen until the P-chain re-roots on
		 * a clean IDR (or M_DISPLAY_GATE_TIMEOUT_MS). */
		m->display_gated = 1;
		m->display_gate_deadline_ms = m_now_ms() + M_DISPLAY_GATE_TIMEOUT_MS;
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
	} else {
		/* Per-tile burst gate (gap 7): tiles whose IDR never landed
		 * in the burst get the FIR treatment too (reference does the
		 * same — otherwise they wait for the slow periodic FIR). */
		gint64 now14 = m_now_ms();
		gint miss14 = m_burst_tiles_missing_idr(m);
		if (miss14 > 0) {
			ARD_LOG("negotiate[14]: %d/%d tile(s) without burst IDR — arming FIR gate + sending FIR",
				miss14, m->n_tile_ssrcs);
			m_gate_mark_error(m, now14);
			m_send_fir(m, now14);
		}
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
	/* Wake the decode worker so it observes quit and exits (it parks on
	 * flush_q_cond otherwise). */
	if (m->flush_q != NULL) {
		g_mutex_lock(&m->flush_q_lock);
		g_cond_signal(&m->flush_q_cond);
		g_mutex_unlock(&m->flush_q_lock);
	}
	/* Wake the convert/publish thread likewise.  (Its lock/cond are
	 * initialized alongside flush_q's, so flush_q != NULL implies they
	 * are ready.) */
	if (m->flush_q != NULL) {
		g_mutex_lock(&m->yuv_q_lock);
		g_cond_signal(&m->yuv_q_cond);
		g_mutex_unlock(&m->yuv_q_lock);
	}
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
	/* Decode worker: join AFTER the RX thread (it stops enqueueing), so
	 * no task is pushed into a queue whose worker has exited. */
	if (m->flush_started) {
		ard_media_join_timed(m->flush_thread, 5, "flush");
		m->flush_started = 0;
	}
	/* Convert/publish thread: join AFTER the decode worker (it stops
	 * enqueueing YUV frames). */
	if (m->yuv_started) {
		ard_media_join_timed(m->yuv_thread, 5, "yuv");
		m->yuv_started = 0;
	}
	if (m->flush_q != NULL) {
		ARD_LOG("flush-telem: enq=%u proc=%u drop_nodec=%u empty=%u qmax=%u nalus_null=%u qlen_now=%u dropped=%u",
			m->fl_telem_enq, m->fl_telem_proc, m->fl_telem_drop_nodec,
			m->fl_telem_empty, m->fl_telem_qmax, m->fl_telem_nalus_null,
			g_queue_get_length(m->flush_q), m->fl_telem_dropped);
		ARD_LOG("flush-telem: tasks=%u avg_total=%llums avg_feed=%llums avg_ack=%llums max_total=%llums",
			m->fl_time_n,
			m->fl_time_n ? (unsigned long long)(m->fl_time_total_us / m->fl_time_n / 1000) : 0,
			m->fl_time_n ? (unsigned long long)(m->fl_time_feed_us / m->fl_time_n / 1000) : 0,
			m->fl_time_n ? (unsigned long long)(m->fl_time_ack_us / m->fl_time_n / 1000) : 0,
			(unsigned long long)(m->fl_time_max_us / 1000));
		{
			gint64 dec_us = 0, lat_us = 0;
			guint frm = 0;
			ard_decoder_timing_get(m->decoder, &dec_us, &lat_us, &frm);
			ARD_LOG("flush-telem: frames=%u decode_avg=%llums latch_avg=%llums blit_avg=%llums decode_only_avg=%llums",
				frm,
				frm ? (unsigned long long)(dec_us / frm / 1000) : 0,
				frm ? (unsigned long long)(lat_us / frm / 1000) : 0,
				m->fl_time_n ? (unsigned long long)(m->fl_time_blit_us / m->fl_time_n / 1000) : 0,
				frm ? (unsigned long long)((dec_us - lat_us) / frm / 1000) : 0);
		}
	}
	{
		gint pend = 0, i;
		for (i = 0; i < 8; i++)
			if (m->yuv_slots[i].frame != NULL)
				pend++;
		ARD_LOG("yuv-telem: maxpend=%u stale_replaced=%u pend_now=%d conv_avg=%llums conv_max=%lldms conv_n=%u",
			m->yuv_q_max, m->yuv_dropped, pend,
			m->yuv_conv_n ? (unsigned long long)
				(m->yuv_conv_us / m->yuv_conv_n / 1000) : 0,
			(long long)(m->yuv_conv_max_us / 1000),
			m->yuv_conv_n);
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
	if (m->hevc_pps != NULL) {
		g_ptr_array_free(m->hevc_pps, TRUE);
		m->hevc_pps = NULL;
	}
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
