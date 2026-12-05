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
/*  ard_sink.c — local output sink for remote (Mac) audio.            */
/*                                                                     */
/*  Two interchangeable backends, chosen at runtime (the user sees     */
/*  only an on/off "Play remote audio" switch):                        */
/*   • PulseAudio — preferred when present (per-app volume/mixer).     */
/*   • ALSA — fallback via dlopen("libasound.so.2"), so NO build-time  */
/*     link dependency; the universal kernel audio path that works      */
/*     even when PulseAudio is not installed (mirrors RDP "local").    */
/*                                                                     */
/*  Both share a bounded PCM ring (~100 ms) and underrun handling —    */
/*  reference behaviour from the iShareScreen audio worklet            */
/*  (audio_sink.js / aac_eld.py).                                      */
/*                                                                     */
/*  Producer : the ard_audio decode thread  (ard_sink_write)           */
/*  Consumer : the Pulse write callback (mainloop thread),            */
/*             OR an ALSA drain thread (one per sink)                 */
/*                                                                     */
/*  The Pulse path is written against the PulseAudio 16.1 client API   */
/*  (jammy/noble): stream states UNCONNECTED/CREATING/READY/FAILED/    */
/*  TERMINATED, and a stream in READY is "passing audio" (no          */
/*  RUNNING/PAUSED).                                                   */
/* ------------------------------------------------------------------ */

#include "ard_sink.h"
#include "ard_internal.h"

#include <pulse/pulseaudio.h>

#include <dlfcn.h>

#define ARD_SINK_RATE		48000
#define ARD_SINK_CHANNELS	2
#define ARD_SINK_RING_MS	100	/* internal buffer ceiling */
#define ARD_SINK_SILENCE_FRAMES	480	/* one 10 ms AU worth of fill */
#define ARD_SINK_FRAME_BYTES	(sizeof(gint16) * ARD_SINK_CHANNELS)

/* libasound numeric constants — libasound is dlopen'd, so
 * <alsa/asoundlib.h> is NOT available at build time; the values below are
 * copied from the ALSA snd_pcm_* enums (and documented to match).  Getting
 * these wrong is the classic dlopen trap: set_params() may still succeed with
 * the wrong format/access, then every snd_pcm_writei() fails with -EINVAL. */
#define ARD_ALSA_STREAM_PLAYBACK	0	/* snd_pcm_stream_t: PLAYBACK (CAPTURE=1) */
#define ARD_ALSA_OPEN_BLOCKING	0	/* snd_pcm_open mode: 0=blocking, 1=nonblock */
#define ARD_ALSA_FMT_S16_LE	2	/* snd_pcm_format_t: S16_LE (NOT 3, which is S16_BE) */
#define ARD_ALSA_ACCESS_RW	3	/* snd_pcm_access_t: RW_INTERLEAVED (0/1 are MMAP, not writei-able) */

/* Output backend in use by this sink. */
enum {
	ARD_SINK_KIND_PULSE,	/* PulseAudio (pa_threaded_mainloop) */
	ARD_SINK_KIND_ALSA,	/* ALSA (dlopen'd libasound, own drain thread) */
};

/* libasound entry points, resolved from the dlopen'd module at runtime
 * (exactly like libfdk-aac in ard_audio.c) so there is no build-time
 * link dependency on libasound. */
typedef int	(*ard_pcm_open_fn)(void **, const char *, int, int);
typedef int	(*ard_pcm_setparams_fn)(void *, unsigned, unsigned,
				       unsigned, unsigned, int, unsigned);
typedef int	(*ard_pcm_writei_fn)(void *, const void *, unsigned);
typedef int	(*ard_pcm_recover_fn)(void *, int, int);
typedef int	(*ard_pcm_close_fn)(void *);
typedef const char *(*ard_pcm_strerror_fn)(int);

struct _ArdSink {
	gint kind;		/* ARD_SINK_KIND_* */

	/* PulseAudio backend */
	pa_threaded_mainloop *ml;
	pa_context *ctx;
	pa_stream *st;

	/* ALSA backend (dlopen'd libasound + its own drain thread) */
	void *fd;		/* dlopen("libasound.so.2") handle */
	void *pcm;		/* snd_pcm_t* */
	ard_pcm_writei_fn alsa_writei;
	ard_pcm_recover_fn alsa_recover;
	ard_pcm_close_fn alsa_close;
	GThread *consumer;	/* ALSA drain thread */
	volatile gint stopping;	/* ALSA consumer: time to exit */
	GMutex alsa_stop_mutex;	/* guards alsa_stopped */
	GCond alsa_stop_cond;	/* signaled when the consumer has exited */
	volatile gint alsa_stopped;	/* 1 when the consumer thread has finished */
	ard_pcm_strerror_fn alsa_strerror; /* diagnostic: ALSA error text */
	guint64 alsa_n_write;	/* snd_pcm_writei() calls (consumer thread) */
	guint64 alsa_n_fail;	/* ...calls that returned < 0 */
	volatile gint alsa_first;	/* 1 until the first write is logged */
	gint64 alsa_last_ms;	/* last periodic consumer log (monotonic ms) */

	/* shared by both backends */
	GMutex ring_lock;
	GByteArray *ring;	/* interleaved s16le, 48 kHz stereo */
	gsize ring_cap;		/* bytes */

	guint64 frames_pcm;	/* real PCM frames written */
	guint64 frames_silence;	/* silence-fill frames written */
	volatile gint ready;	/* 1 = stream READY (passing audio) */
	volatile gint failed;	/* 1 = context/stream failed */

	/* Diagnostics (consumer-path investigation) */
	volatile guint64 cb_calls;	/* sink_write_cb invocations (Pulse) */
	volatile guint64 ring_bytes;	/* bytes the producer appended to the ring */
	volatile guint64 write_skip;	/* ard_sink_write() early returns (not ready) */
	volatile guint64 write_fail;	/* pa_stream_write() error returns */
	volatile gint cb_last_rc;	/* last pa_stream_write() rc (0 = OK) */
};

/* Drop `take` bytes off the front of the ring (old glib has no
 * range-remove). */
static void
ring_drop_front(ArdSink *s, gsize take)
{
	guint8 *data = s->ring->data;
	gsize len = s->ring->len;

	if (take >= len) {
		g_byte_array_set_size(s->ring, 0);
		return;
	}
	memmove(data, data + take, len - take);
	g_byte_array_set_size(s->ring, len - take);
}

/* Write callback (mainloop thread): drain the ring into the stream.
 * When the ring is empty we MUST still hand Pulse something: the server
 * only asks for more data after it has CONSUMED data, so an empty
 * response to a pull stalls the pump forever (observed 2026-12-01:
 * write_cb_calls=1 for a 29 s session, 5.6 MB stuck in the ring).
 * Filling silence keeps the pump running; the first real AU arrives
 * within ~1 s of connect, so the cost is ≤ one chunk of startup
 * silence.  Same underrun-fill semantics as the ALSA backend and the
 * reference (iShareScreen audio worklet). */
static void
sink_write_cb(pa_stream *p, size_t nbytes, void *userdata)
{
	ArdSink *s = userdata;
	size_t want = nbytes / ARD_SINK_FRAME_BYTES;

	s->cb_calls++;
	if (s->cb_calls <= 3)
		ARD_LOG("audio sink: write_cb #%lu nbytes=%zu ring=%zuB state=%d",
			(unsigned long)s->cb_calls, (size_t)nbytes,
			(gsize)s->ring->len, (int)pa_stream_get_state(p));

	/* pa_stream_write() returns 0 on success (NOT the frame count);
	 * negative on error.  So success is rc == 0 and we advance by the
	 * requested frame count. */
	while (want > 0) {
		guint8 *buf = NULL;
		size_t n = 0;
		int rc;
		gboolean real;

		g_mutex_lock(&s->ring_lock);
		if (s->ring->len == 0) {
			buf = g_new0(guint8, want * ARD_SINK_FRAME_BYTES);
			n = want;
			real = FALSE;	/* underrun — silence fill */
		} else {
			gsize avail_frames = s->ring->len / ARD_SINK_FRAME_BYTES;
			n = avail_frames < want ? avail_frames : want;
			buf = g_new(guint8, n * ARD_SINK_FRAME_BYTES);
			memcpy(buf, s->ring->data, n * ARD_SINK_FRAME_BYTES);
			ring_drop_front(s, n * ARD_SINK_FRAME_BYTES);
			real = TRUE;
		}
		g_mutex_unlock(&s->ring_lock);

		/* PA_SEEK_RELATIVE + offset 0 == "append at the write
		 * position" (exactly what plain pa_stream_write() sends).
		 * Do NOT use PA_SEEK_RELATIVE_END here: libpulse documents
		 * it as "offset relative to the end of the queue" (0 = end),
		 * but the pipewire-pulse bridge (module-protocol-pulse,
		 * server.c do_play) implements it as
		 *   diff = offset - filled
		 * i.e. offset treated as an ABSOLUTE position — so offset 0
		 * with a non-empty queue resets the write index to the READ
		 * position (drops the whole pending queue) on every write.
		 * Consequence on the bridge: avail = write_index - read_index
		 * stays ~= last-write-length, stream_pop_missing() sees
		 * missing = tlength - avail > 0 forever, and the PLAY-echo
		 * re-request in do_play() chains a REQUEST right after every
		 * client write — a self-sustaining request/write ping-pong
		 * at socket speed (~70k/s) while the sink underruns and
		 * plays silence.  PA_SEEK_RELATIVE (branch: diff = offset = 0)
		 * appends cleanly and the queue accumulates to tlength. */
		rc = pa_stream_write(p, buf, n * ARD_SINK_FRAME_BYTES,
			NULL, 0, PA_SEEK_RELATIVE);
		g_free(buf);

		if (rc != 0) {
			s->cb_last_rc = rc;
			s->write_fail++;
			if (s->write_fail <= 3)
				ARD_WARN("audio sink: pa_stream_write failed "
					"rc=%d (state=%d, tried=%zu frames) — "
					"stopping fill", rc,
					(int)pa_stream_get_state(p), (size_t)n);
			break;	/* error (rc<0) or unexpected rc>0 — stop filling */
		}

		want -= n;
		if (real)
			s->frames_pcm += n;
		else
			s->frames_silence += n;
	}
}

static void
ctx_state_cb(pa_context *c, void *userdata)
{
	ArdSink *s = userdata;

	if (pa_context_get_state(c) == PA_CONTEXT_FAILED) {
		s->failed = 1;
		ARD_WARN("audio sink: PulseAudio context failed");
	}
}

static void
stream_state_cb(pa_stream *st, void *userdata)
{
	ArdSink *s = userdata;

	if (pa_stream_get_state(st) == PA_STREAM_READY)
		s->ready = 1;
	else if (pa_stream_get_state(st) == PA_STREAM_FAILED) {
		s->failed = 1;
		ARD_WARN("audio sink: PulseAudio stream failed");
	}
}

static void
sink_teardown(ArdSink *s)
{
	if (s->ml == NULL)
		return;

	/* The mainloop thread may be mid-write-callback, so serialize every
	 * call that touches the stream/context on the mainloop lock; the lock
	 * blocks until the in-flight callback returns. */
	if (s->st != NULL) {
		pa_threaded_mainloop_lock(s->ml);
		pa_stream_disconnect(s->st);
		pa_threaded_mainloop_unlock(s->ml);
	}
	if (s->ctx != NULL) {
		pa_threaded_mainloop_lock(s->ml);
		pa_context_disconnect(s->ctx);
		pa_threaded_mainloop_unlock(s->ml);
	}
	/* Stop the mainloop (blocks until the mainloop thread exits), then drop
	 * the refs taken by pa_stream_new()/pa_context_new(). */
	pa_threaded_mainloop_stop(s->ml);
	if (s->st != NULL) {
		pa_stream_unref(s->st);
		s->st = NULL;
	}
	if (s->ctx != NULL) {
		pa_context_unref(s->ctx);
		s->ctx = NULL;
	}
	pa_threaded_mainloop_free(s->ml);
	s->ml = NULL;
}

ArdSink *
ard_sink_pulse_new(void)
{
	pa_sample_spec ss = { PA_SAMPLE_S16LE, ARD_SINK_RATE, ARD_SINK_CHANNELS };
	ArdSink *s;
	gint i;

	s = g_new0(ArdSink, 1);
	s->kind = ARD_SINK_KIND_PULSE;
	g_mutex_init(&s->ring_lock);
	s->ring = g_byte_array_new();
	s->ring_cap = (gsize)ARD_SINK_RATE * ARD_SINK_FRAME_BYTES
		* ARD_SINK_RING_MS / 1000;

	s->ml = pa_threaded_mainloop_new();
	if (s->ml == NULL) {
		ARD_WARN("audio sink: pa_threaded_mainloop_new failed");
		sink_teardown(s);
		g_byte_array_free(s->ring, TRUE);
		g_mutex_clear(&s->ring_lock);
		g_free(s);
		return NULL;
	}

	s->ctx = pa_context_new(pa_threaded_mainloop_get_api(s->ml),
		"remmina-ard");
	if (s->ctx == NULL) {
		ARD_WARN("audio sink: pa_context_new failed");
		sink_teardown(s);
		g_byte_array_free(s->ring, TRUE);
		g_mutex_clear(&s->ring_lock);
		g_free(s);
		return NULL;
	}
	pa_context_set_state_callback(s->ctx, ctx_state_cb, s);

	if (pa_context_connect(s->ctx, NULL, PA_CONTEXT_NOFLAGS, NULL) < 0) {
		ARD_WARN("audio sink: pa_context_connect failed");
		sink_teardown(s);
		g_byte_array_free(s->ring, TRUE);
		g_mutex_clear(&s->ring_lock);
		g_free(s);
		return NULL;
	}
	pa_threaded_mainloop_start(s->ml);

	/* Wait (≤1 s) for the context to be READY.  A failing Pulse server
	 * should fall back to ALSA quickly.  Read the state under the mainloop
	 * lock so it's serialized with the state callback (which runs on the
	 * mainloop thread). */
	for (i = 0; i < 100; i++) {
		gboolean ready;
		if (s->failed)
			break;
		pa_threaded_mainloop_lock(s->ml);
		ready = (pa_context_get_state(s->ctx) == PA_CONTEXT_READY);
		pa_threaded_mainloop_unlock(s->ml);
		if (ready)
			break;
		g_usleep(10000);
	}
	{
		gboolean ctx_ready;
		pa_threaded_mainloop_lock(s->ml);
		ctx_ready = (pa_context_get_state(s->ctx) == PA_CONTEXT_READY);
		pa_threaded_mainloop_unlock(s->ml);
		if (s->failed || !ctx_ready) {
			ARD_WARN("audio sink: PulseAudio unavailable (no server?) — "
				"remote audio off");
			sink_teardown(s);
			g_byte_array_free(s->ring, TRUE);
			g_mutex_clear(&s->ring_lock);
			g_free(s);
			return NULL;
		}
	}

	/* Create the stream, wire the callbacks, then connect it to a sink.
	 * A playback stream must be started with pa_stream_connect_playback()
	 * (header "Creating" section is explicit; pa_simple_new does the same —
	 * a first pa_stream_write() on an UNCONNECTED stream just fails and the
	 * stream never reaches READY).  Buffer attrs cap the server-side buffer
	 * at ~100 ms (server default is ~2 s => seconds of latency + underrun
	 * hysteresis). */
	s->st = pa_stream_new(s->ctx, "remmina-ard", &ss, NULL);
	if (s->st == NULL) {
		ARD_WARN("audio sink: pa_stream_new failed");
		sink_teardown(s);
		g_byte_array_free(s->ring, TRUE);
		g_mutex_clear(&s->ring_lock);
		g_free(s);
		return NULL;
	}
	pa_stream_set_state_callback(s->st, stream_state_cb, s);
	pa_stream_set_write_callback(s->st, sink_write_cb, s);
	{
		pa_buffer_attr attr;	/* this header's tlength is BYTES for playback */
		/* Cap the server-side buffer at 400 ms and the target at 100 ms.
		 * (tlength was previously *10/10 = 192000 B = 1 s, 4x the comment;
		 * the server clamped it to maxlength anyway, but the 400 ms of
		 * silence-fill before the first real AU added real startup lag.) */
		attr.maxlength = 48000 * ARD_SINK_FRAME_BYTES * 4 / 10;	/* 400 ms */
		attr.tlength   = 48000 * ARD_SINK_FRAME_BYTES * 1 / 10;	/* 100 ms */
		attr.prebuf    = (uint32_t) -1;
		attr.minreq    = (uint32_t) -1;
		attr.fragsize  = (uint32_t) -1;
		if (pa_stream_connect_playback(s->st, NULL, &attr,
			PA_STREAM_NOFLAGS, NULL, NULL) < 0) {
			int ce = pa_context_errno(s->ctx);
			ARD_WARN("audio sink: pa_stream_connect_playback failed "
				"errno=%d(%s)", ce, strerror(ce));
			sink_teardown(s);
			g_byte_array_free(s->ring, TRUE);
			g_mutex_clear(&s->ring_lock);
			g_free(s);
			return NULL;
		}
	}

	/* Wait (≤2 s) for the stream to be READY (passing audio).  A failing
	 * Pulse server should fall back to ALSA quickly (the old 5 s wait cost
	 * ~7 s of startup on a dead server); first-stream format negotiation on
	 * PipeWire rarely needs more than 2 s.  Read the state under the mainloop
	 * lock so it's serialized with the state callback. */
	for (i = 0; i < 200; i++) {
		gboolean ready;
		if (s->failed)
			break;
		pa_threaded_mainloop_lock(s->ml);
		ready = (pa_stream_get_state(s->st) == PA_STREAM_READY);
		pa_threaded_mainloop_unlock(s->ml);
		if (ready)
			break;
		g_usleep(10000);
	}
	{
		int fst, fct;
		pa_threaded_mainloop_lock(s->ml);
		fst = (int)pa_stream_get_state(s->st);
		fct = (int)pa_context_get_state(s->ctx);
		pa_threaded_mainloop_unlock(s->ml);
		if (s->failed || fst != (int)PA_STREAM_READY) {
			int se = pa_context_errno(s->ctx);
			/* stream state: 0=CREATING 1=SETTING_FORMATS 2=RUNNING 3=FAILED
			 * 4=MOVING 5=SUSPENDED;  ctx: 3=READY 4=FAILED 5=CONNECTING
			 * 6=AUTHENTICATING */
			ARD_WARN("audio sink: PulseAudio stream not ready — "
				"stream=%d ctx=%d errno=%d(%s) — remote audio off",
				fst, fct, se, strerror(se));
			sink_teardown(s);
			g_byte_array_free(s->ring, TRUE);
			g_mutex_clear(&s->ring_lock);
			g_free(s);
			return NULL;
		}
	}

	{
		const char *devname = NULL;
		const pa_buffer_attr *ba = NULL;
		gint64 la = 0, lm = 0, ll = 0;
		pa_threaded_mainloop_lock(s->ml);
		devname = pa_stream_get_device_name(s->st);
		ba = pa_stream_get_buffer_attr(s->st);
		if (ba != NULL) {
			la = (gint64)ba->maxlength;
			lm = (gint64)ba->tlength;
			ll = (gint64)ba->minreq;
		}
		pa_threaded_mainloop_unlock(s->ml);
		ARD_LOG("audio sink: ready (PulseAudio stream READY, sink=%s; "
			"server buffer attrs: maxlength=%lldB tlength=%lldB minreq=%lldB)",
			devname != NULL ? devname : "(null)",
			(glong)la, (glong)lm, (glong)ll);
	}
	return s;
}

/* Wait (≤2 s) for the ring to accumulate ~50 ms of real PCM, so it has
 * headroom for jitter.  Called both at start-of-stream and after an underrun
 * (jitter recovery).  Cap the wait so a dead source can't block forever. */
static void
alsa_wait_prefill(ArdSink *s)
{
	const guint64 prefill_frames = (guint64)ARD_SINK_RATE / 20;	/* 50 ms */
	const gint64 deadline = g_get_monotonic_time() + 2000 * 1000;	/* 2 s */
	while (!s->stopping) {
		gsize avail;
		g_mutex_lock(&s->ring_lock);
		avail = s->ring->len / ARD_SINK_FRAME_BYTES;
		g_mutex_unlock(&s->ring_lock);
		if (avail >= prefill_frames)
			break;
		if (g_get_monotonic_time() > deadline)
			break;
		g_usleep(10000);
	}
}

/* ALSA consumer thread: keep the PCM device continuously fed so it never
 * underruns.  Each pass takes up to one chunk (480 frames / 10 ms) of real
 * PCM from the ring; if the ring is empty we re-arm the prefill hold (wait
 * for ~50 ms of real PCM) so the ring has headroom for jitter — the same
 * policy as the start-of-stream prefill, not the old "block until there is
 * data" (which starved ALSA the moment the decode thread was a hair behind:
 * its hardware buffer drained to zero, EPIPE, silence — the audible
 * "breaking").  A blocking snd_pcm_writei paces the whole drain to the
 * device's real-time rate, so the consumer is steady (no idles-then-bursts
 * that steal scheduling from the video RX thread) and ALSA always has audio
 * to play.  On underrun (EPIPE) we snd_pcm_recover and the next chunk
 * resumes. */
static gpointer
alsa_consumer(gpointer user_data)
{
	ArdSink *s = user_data;
	const gsize chunk = ARD_SINK_SILENCE_FRAMES * ARD_SINK_FRAME_BYTES;
	guint8 *buf = g_new(guint8, chunk);

	/* Prefill: let the ring accumulate ~50 ms before draining so it has
	 * headroom for jitter.  Without this the ring starts empty and hovers
	 * near zero in steady state (both sides run at 48 kHz), so any jitter
	 * empties it and we queue a 10 ms silence gap — the audible crackle. */
	alsa_wait_prefill(s);

	while (!s->stopping) {
		gsize take;
		gboolean from_ring;

		g_mutex_lock(&s->ring_lock);
		if (s->stopping) {
			g_mutex_unlock(&s->ring_lock);
			break;
		}
		from_ring = s->ring->len > 0;
		if (from_ring) {
			take = s->ring->len < chunk ? s->ring->len : chunk;
			memcpy(buf, s->ring->data, take);
			ring_drop_front(s, take);
		} else {
			/* Ring empty (underrun): re-arm the prefill hold (wait for
			 * ~50 ms of real PCM) so the ring has headroom for jitter.
			 * Release the lock while waiting so the decode thread can
			 * append; re-check the ring on resume. */
			g_mutex_unlock(&s->ring_lock);
			alsa_wait_prefill(s);
			g_mutex_lock(&s->ring_lock);
			if (s->stopping) {
				g_mutex_unlock(&s->ring_lock);
				break;
			}
			from_ring = s->ring->len > 0;
			if (from_ring) {
				take = s->ring->len < chunk ? s->ring->len : chunk;
				memcpy(buf, s->ring->data, take);
				ring_drop_front(s, take);
			} else {
				take = chunk;
				memset(buf, 0, take);	/* silence padding (timeout) */
			}
		}
		g_mutex_unlock(&s->ring_lock);

		{
			guint32 frames = (guint32)(take / ARD_SINK_FRAME_BYTES);
			guint32 off = 0;

			/* snd_pcm_writei() may return a partial count (0 < w <
			 * frames); write the remaining tail before moving on
			 * rather than discarding it. */
			while (off < frames && !s->stopping) {
				long w = s->alsa_writei(s->pcm,
					buf + off * ARD_SINK_FRAME_BYTES, frames - off);
				s->alsa_n_write++;

				if (w < 0) {
					/* underrun / recoverable error: drain + reset,
					 * then stop this chunk (the device stays open). */
					long rc = -1;
					const char *estr = s->alsa_strerror != NULL
						? s->alsa_strerror((int)w) : "(strerror?)";
					if (s->alsa_recover != NULL)
						rc = s->alsa_recover(s->pcm, (int)w, 1);
					s->alsa_n_fail++;
					if (s->alsa_first) {
						s->alsa_first = 0;
						ARD_WARN("audio sink: ALSA: first snd_pcm_writei FAILED "
							"err=%ld (%s) recover rc=%ld (frames=%lu) — "
							"check the default device",
							(long)w, estr, (long)rc,
							(unsigned long)(frames - off));
					} else if (s->alsa_n_fail <= 5) {
						ARD_WARN("audio sink: ALSA: writei fail #%lu err=%ld (%s) "
							"recover rc=%ld",
							(unsigned long)s->alsa_n_fail, (long)w,
							estr, (long)rc);
					}
					break;
				}

				off += (guint32)w;
				if (from_ring)
					s->frames_pcm += (guint64)w;
				else
					s->frames_silence += (guint64)w;
				if (s->alsa_first) {
					s->alsa_first = 0;
					ARD_WARN("audio sink: ALSA: first snd_pcm_writei OK "
						"w=%ld (total=%lu) — the device accepted data",
						(long)w, (unsigned long)off);
				}
			}

			/* Periodic liveness + throughput (debug-only). */
			gint64 now_ms = g_get_monotonic_time() / 1000;
			if (now_ms - s->alsa_last_ms >= 2000) {
				s->alsa_last_ms = now_ms;
				ARD_LOG("audio sink: ALSA: t=%lums writei-calls=%lu "
					"fail=%lu pcm-frames=%lu silence-frames=%lu",
					(long)s->alsa_last_ms,
					(unsigned long)s->alsa_n_write,
					(unsigned long)s->alsa_n_fail,
					(unsigned long)s->frames_pcm,
					(unsigned long)s->frames_silence);
			}
		}
	}

	g_free(buf);

	/* Signal the join side (ard_sink_free) that the consumer has exited,
	 * so a stuck snd_pcm_writei can't block the teardown forever. */
	g_mutex_lock(&s->alsa_stop_mutex);
	s->alsa_stopped = 1;
	g_cond_signal(&s->alsa_stop_cond);
	g_mutex_unlock(&s->alsa_stop_mutex);
	return NULL;
}

/* Open an ALSA output sink (S16LE 48 kHz stereo) on the default PCM
 * device, loaded from libasound at RUNTIME (dlopen, like libfdk-aac —
 * no build-time link dependency).  Returns NULL if libasound is absent
 * or the default device won't open — the caller treats that as "remote
 * audio off" and continues without it. */
static ArdSink *
ard_sink_alsa_new(void)
{
	void *fd = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);

	if (fd == NULL)
		fd = dlopen("libasound.so", RTLD_NOW | RTLD_LOCAL);
	if (fd == NULL) {
		ARD_WARN("audio sink: ALSA: libasound not found (%s)",
			dlerror());
		return NULL;
	}

	ard_pcm_open_fn open =
		(ard_pcm_open_fn)dlsym(fd, "snd_pcm_open");
	ard_pcm_setparams_fn setparams =
		(ard_pcm_setparams_fn)dlsym(fd, "snd_pcm_set_params");
	ard_pcm_writei_fn writei =
		(ard_pcm_writei_fn)dlsym(fd, "snd_pcm_writei");
	ard_pcm_recover_fn recover =
		(ard_pcm_recover_fn)dlsym(fd, "snd_pcm_recover");
	ard_pcm_close_fn close =
		(ard_pcm_close_fn)dlsym(fd, "snd_pcm_close");
	ard_pcm_strerror_fn strerror =
		(ard_pcm_strerror_fn)dlsym(fd, "snd_pcm_strerror");

	if (open == NULL || setparams == NULL || writei == NULL
	    || recover == NULL || close == NULL) {
		ARD_WARN("audio sink: ALSA: missing snd_pcm_* symbols");
		dlclose(fd);
		return NULL;
	}

	/* PLAYBACK, blocking; then negotiate S16_LE + RW_INTERLEAVED.  The
	 * ARD_ALSA_* constants are the numeric ALSA enum values (see the
	 * #defines above — S16_LE=2, RW_INTERLEAVED=3). */
	void *pcm = NULL;
	if (open(&pcm, "default", ARD_ALSA_STREAM_PLAYBACK,
		 ARD_ALSA_OPEN_BLOCKING) < 0 || pcm == NULL) {
		ARD_WARN("audio sink: ALSA: snd_pcm_open(\"default\") failed");
		dlclose(fd);
		return NULL;
	}
	if (setparams(pcm, ARD_ALSA_FMT_S16_LE, ARD_ALSA_ACCESS_RW,
		      ARD_SINK_CHANNELS, ARD_SINK_RATE, 1, 60000) < 0) {
		ARD_WARN("audio sink: ALSA: snd_pcm_set_params failed");
		close(pcm);
		dlclose(fd);
		return NULL;
	}

	ArdSink *s = g_new0(ArdSink, 1);
	s->kind = ARD_SINK_KIND_ALSA;
	s->fd = fd;
	s->pcm = pcm;
	s->alsa_writei = writei;
	s->alsa_recover = recover;
	s->alsa_close = close;
	s->alsa_strerror = strerror;
	s->ring = g_byte_array_new();
	s->ring_cap = (gsize)ARD_SINK_RATE * ARD_SINK_FRAME_BYTES
		* ARD_SINK_RING_MS / 1000;
	g_mutex_init(&s->ring_lock);
	g_mutex_init(&s->alsa_stop_mutex);
	g_cond_init(&s->alsa_stop_cond);
	s->ready = 1;		/* device open = ready to accept writes */
	s->alsa_first = 1;	/* log the very first write result (diagnostic) */

	s->consumer = g_thread_new("ard-alsa-sink", alsa_consumer, s);
	if (s->consumer == NULL) {
		ARD_WARN("audio sink: ALSA: drain thread failed to start");
		close(pcm);
		dlclose(fd);
		g_byte_array_free(s->ring, TRUE);
		g_mutex_clear(&s->ring_lock);
		g_mutex_clear(&s->alsa_stop_mutex);
		g_cond_clear(&s->alsa_stop_cond);
		g_free(s);
		return NULL;
	}

	ARD_LOG("audio sink: ready (ALSA — dlopen libasound.so.2 + drain thread)");
	return s;
}

/* Open the best available local audio sink: PulseAudio when present
 * (per-app volume/mixer integration), else ALSA (the universal kernel
 * audio path — present on essentially every Linux box, so this is the
 * backend that works when PulseAudio is not installed).  Returns NULL if
 * neither is usable; the caller treats that as "remote audio off" and
 * continues without it.  The backend is chosen internally — the user
 * only ever sees the on/off "Play remote audio" switch. */
ArdSink *
ard_sink_new(void)
{
	/* Debug lever: ARD_SINK_BACKEND=pulse|alsa forces a specific backend
	 * (default: pulse, falling back to alsa).  Used to isolate backend
	 * problems on the target machine. */
	const char *be = g_getenv("ARD_SINK_BACKEND");
	ArdSink *s;

	if (be != NULL && g_strcmp0(be, "alsa") == 0) {
		ARD_LOG("audio sink: forcing ALSA backend (ARD_SINK_BACKEND=alsa)");
		return ard_sink_alsa_new();
	}
	if (be != NULL && g_strcmp0(be, "pulse") != 0 && g_strcmp0(be, "auto") != 0)
		ARD_WARN("audio sink: unknown ARD_SINK_BACKEND=%s — ignoring", be);

	s = ard_sink_pulse_new();
	if (s != NULL)
		return s;
	return ard_sink_alsa_new();
}

void
ard_sink_free(ArdSink *s)
{
	if (s == NULL)
		return;

	if (s->kind == ARD_SINK_KIND_ALSA) {
		s->stopping = 1;
		if (s->consumer != NULL) {
			/* Bounded join (portable: GLib 2.80 has no g_thread_try_join).
			 * Wait (≤3 s) for the consumer to notice s->stopping and
			 * exit.  If it's stuck in a blocking snd_pcm_writei on a
			 * stalled device, the wait times out; then close the device
			 * (unblocks snd_pcm_writei) and join again.  This keeps the
			 * teardown from hanging forever. */
			gint64 deadline = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
			g_mutex_lock(&s->alsa_stop_mutex);
			while (!s->alsa_stopped) {
				gint64 now = g_get_monotonic_time();
				if (now >= deadline)
					break;
				g_cond_wait_until(&s->alsa_stop_cond,
					&s->alsa_stop_mutex, deadline);
			}
			gboolean stopped = s->alsa_stopped;
			g_mutex_unlock(&s->alsa_stop_mutex);

			if (!stopped) {
				/* Consumer is stuck in snd_pcm_writei; close the device
				 * to unblock it, then give it a moment to exit. */
				ARD_WARN("audio sink: ALSA: consumer stuck; closing device to unblock");
				if (s->pcm != NULL && s->alsa_close != NULL)
					s->alsa_close(s->pcm);
				deadline = g_get_monotonic_time() + 1 * G_USEC_PER_SEC;
				g_mutex_lock(&s->alsa_stop_mutex);
				while (!s->alsa_stopped) {
					gint64 now = g_get_monotonic_time();
					if (now >= deadline)
						break;
					g_cond_wait_until(&s->alsa_stop_cond,
						&s->alsa_stop_mutex, deadline);
				}
				g_mutex_unlock(&s->alsa_stop_mutex);
			}
			g_thread_join(s->consumer);
			s->consumer = NULL;
		}
		if (s->pcm != NULL && s->alsa_close != NULL)
			s->alsa_close(s->pcm);
		s->pcm = NULL;
		if (s->fd != NULL)
			dlclose(s->fd);
	} else {
		sink_teardown(s);
	}

	g_byte_array_free(s->ring, TRUE);
	g_mutex_clear(&s->ring_lock);
	if (s->kind == ARD_SINK_KIND_ALSA) {
		g_mutex_clear(&s->alsa_stop_mutex);
		g_cond_clear(&s->alsa_stop_cond);
	}
	g_free(s);
}

void
ard_sink_write(ArdSink *s, const gint16 *pcm, gsize n_frames)
{
	gsize bytes = n_frames * ARD_SINK_FRAME_BYTES;

	if (s == NULL || pcm == NULL || n_frames == 0)
		return;
	if (s->ready == 0) {
		if (s->write_skip < 5)
			ARD_LOG("audio sink: write SKIP #%lu (not ready yet)",
				(unsigned long)(s->write_skip + 1));
		s->write_skip++;
		return;
	}

	g_mutex_lock(&s->ring_lock);
	if (s->ring->len + bytes > s->ring_cap)
		ring_drop_front(s, s->ring->len + bytes - s->ring_cap);
	g_byte_array_append(s->ring, (guint8 *)pcm, bytes);
	g_mutex_unlock(&s->ring_lock);
	s->ring_bytes += bytes;
}

void
ard_sink_stats(ArdSink *s, guint64 *frames_pcm, guint64 *frames_silence)
{
	if (frames_pcm != NULL)
		*frames_pcm = s == NULL ? 0 : s->frames_pcm;
	if (frames_silence != NULL)
		*frames_silence = s == NULL ? 0 : s->frames_silence;
}

void
ard_sink_diag(ArdSink *s, guint64 *cb_calls, guint64 *ring_bytes,
	guint64 *write_skip, guint64 *write_fail, gint *cb_last_rc)
{
	if (cb_calls != NULL)
		*cb_calls = s == NULL ? 0 : s->cb_calls;
	if (ring_bytes != NULL)
		*ring_bytes = s == NULL ? 0 : s->ring_bytes;
	if (write_skip != NULL)
		*write_skip = s == NULL ? 0 : s->write_skip;
	if (write_fail != NULL)
		*write_fail = s == NULL ? 0 : s->write_fail;
	if (cb_last_rc != NULL)
		*cb_last_rc = s == NULL ? 0 : s->cb_last_rc;
}
