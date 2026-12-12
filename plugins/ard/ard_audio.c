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
/*  ard_audio.c — remote Mac audio decode pipeline (PT=101).          */
/*                                                                     */
/*  Wire format (reference aac_eld.py): one raw AAC-ELD-SBR access     */
/*  unit per RTP packet — 48 kHz stereo, 480-sample AUs (20 ms), no    */
/*  RFC 3640 AU-headers, no RED.  Silence AUs are 4 bytes of zeros;    */
/*  they are passed to the decoder as-is (no special-casing) — a        */
/*  decode success yields silence PCM, a failure a 20 ms gap, and the  */
/*  sink underrun fills silence either way.                            */
/*                                                                     */
/*  Decoder: Fraunhofer libfdk-aac, loaded at RUN TIME with dlopen()   */
/*  (libfdk-aac.so.2) and resolved by symbol name.  It is therefore    */
/*  an OPTIONAL, separately-shipped dependency — never a NEEDED entry   */
/*  of the plugin, so its non-free license stays out of the plugin's   */
/*  link line.  If the library is absent, or the build is not          */
/*  AAC-ELD-SBR capable (it rejects the Mac's AudioSpecificConfig),    */
/*  remote audio is simply off — video and GUI are unaffected.  See    */
/*  plugins/ard/FDK_AAC.md for how to obtain / build the library.      */
/*                                                                     */
/*  The fdk-aac decoder emits interleaved int16 @ 48 kHz stereo —      */
/*  exactly the sink format (ard_sink.c) — so no resampling stage.     */
/*                                                                     */
/*  Threading: the RTCP thread feeds (m_rx_ctrl_drain, PT=101); this   */
/*  module's own thread pops a bounded queue, decodes one AU at a time */
/*  and writes PCM to the PulseAudio sink.  The GUI thread only        */
/*  touches new/free/prepare; no audio work runs on the video or GUI   */
/*  threads.                                                           */
/* ------------------------------------------------------------------ */

#include "ard_audio.h"
#include "ard_internal.h"

#include <dlfcn.h>
#include <pthread.h>

#define ARD_AUDIO_QUEUE_MAX	64	/* 64 × 10 ms AUs ≈ 0.64 s of buffering */
#define ARD_AUDIO_MAX_OUT	8192	/* int16 sample capacity; an ELD-SBR AU */
					/* is 480×2 = 960, so ~17 AUs of headroom */
#define ARD_AUDIO_RATE		48000

/* AAC-ELD-SBR AudioSpecificConfig the Mac emits (reference
 * aac_eld.py AUDIO_SPECIFIC_CONFIG; AOT 39 = ELD, 48 kHz, stereo,
 * 480-sample frames, LD-SBR).  Fed to aacDecoder_ConfigRaw so the exact
 * SBR/ELD parameters are known without sniffing. */
static const guint8 ard_audio_asc[6] = { 0xF8, 0xE6, 0x51, 0x32, 0xE0,
	0x00 };

/* aacDecoder_Open transport type: TT_MP4_RAW — "as-is" access units,
 * no ADTS/LATM framing (the Mac sends bare AUs). */
#define ARD_AUDIO_FDK_TRANSPORT	0

/* libfdk-aac entry points (resolved from the dlopen'd module; the C API
 * is stable across versions).  Signatures mirror aacdecoder_lib.h:
 *   AAC_DECODER_ERROR aacDecoder_DecodeFrame(HANDLE, INT_PCM*, INT, UINT);
 *   AAC_DECODER_ERROR aacDecoder_Fill(HANDLE, UCHAR*[], const UINT[], UINT*);
 *   AAC_DECODER_ERROR aacDecoder_ConfigRaw(HANDLE, UCHAR*[], const UINT[]);
 *   HANDLE aacDecoder_Open(TRANSPORT_TYPE, UINT);
 *   const CStreamInfo* aacDecoder_GetStreamInfo(HANDLE);
 *   void aacDecoder_Close(HANDLE);
 * INT_PCM is SHORT (int16); AAC_DECODER_ERROR is int (0 = AAC_DEC_OK). */
typedef void *(*fdk_open_t)(int transport, unsigned int layers);
typedef int (*fdk_configraw_t)(const void *handle,
	const void *const *conf, const unsigned int *len);
typedef int (*fdk_fill_t)(const void *handle,
	const void *const *bufs, const unsigned int *sizes, unsigned int *valid);
typedef int (*fdk_decodeframe_t)(const void *handle, gint16 *out,
	int max_samples, unsigned int flags);
typedef void *(*fdk_getstreaminfo_t)(const void *handle);
typedef void (*fdk_close_t)(const void *handle);

struct _ArdAudio {
	ArdSink *sink;

	/* libfdk-aac (dlopen'd; fdk_ok FALSE / dec NULL when unavailable). */
	gboolean fdk_ok;
	void *fdk;			/* dlopen handle */
	void *dec;			/* decoder instance */
	fdk_open_t fdk_open;
	fdk_configraw_t fdk_configraw;
	fdk_fill_t fdk_fill;
	fdk_decodeframe_t fdk_decodeframe;
	fdk_getstreaminfo_t fdk_getstreaminfo;
	fdk_close_t fdk_close;

	/* Bounded SPSC input queue (RTCP thread → audio thread). */
	GMutex lock;
	GCond cond;
	GQueue *queue;		/* GBytes* */
	gboolean quit;
	GThread *thread;

	/* Counters (touched by one thread each; audio thread owns them). */
	guint64 au_received;
	guint64 au_decoded;
	guint64 au_silence;
	guint64 au_decode_fail;
	guint64 au_dropped;

	gint16 out_buf[ARD_AUDIO_MAX_OUT];
};

/* Resolve every entry point we use; FALSE (and log) if any is missing. */
static gboolean
ard_audio_fdk_resolve(ArdAudio *a)
{
	/* The aacDecoder_* C API is stable across fdk-aac versions; resolve
	 * each entry point by name (the plugin carries no fdk-aac headers). */
	a->fdk_open = (fdk_open_t)dlsym(a->fdk, "aacDecoder_Open");
	a->fdk_configraw = (fdk_configraw_t)dlsym(a->fdk, "aacDecoder_ConfigRaw");
	a->fdk_fill = (fdk_fill_t)dlsym(a->fdk, "aacDecoder_Fill");
	a->fdk_decodeframe =
		(fdk_decodeframe_t)dlsym(a->fdk, "aacDecoder_DecodeFrame");
	a->fdk_getstreaminfo =
		(fdk_getstreaminfo_t)dlsym(a->fdk, "aacDecoder_GetStreamInfo");
	a->fdk_close = (fdk_close_t)dlsym(a->fdk, "aacDecoder_Close");

	if (a->fdk_open == NULL || a->fdk_configraw == NULL ||
		a->fdk_fill == NULL || a->fdk_decodeframe == NULL ||
		a->fdk_getstreaminfo == NULL || a->fdk_close == NULL) {
		ARD_WARN("audio: libfdk-aac: missing aacDecoder_* symbols");
		return FALSE;
	}
	return TRUE;
}

/* Load libfdk-aac.so.2 and bring the decoder to a ready state for the
 * Mac's AAC-ELD-SBR.  Returns TRUE on success (decoder usable); on
 * failure logs why and returns FALSE (remote audio off). */
static gboolean
ard_audio_init_fdk(ArdAudio *a)
{
	const void *asc_ptr[1];
	unsigned int asc_len[1];
	int cfg;

	a->fdk = dlopen("libfdk-aac.so.2", RTLD_NOW | RTLD_LOCAL);
	if (a->fdk == NULL)
		a->fdk = dlopen("libfdk-aac.so", RTLD_NOW | RTLD_LOCAL);
	if (a->fdk == NULL) {
		ARD_WARN("audio: libfdk-aac not found (%s) — remote audio off "
			"(see plugins/ard/FDK_AAC.md to enable it)", dlerror());
		return FALSE;
	}

	if (!ard_audio_fdk_resolve(a))
		return FALSE;

	a->dec = a->fdk_open(ARD_AUDIO_FDK_TRANSPORT, 1);
	if (a->dec == NULL) {
		ARD_WARN("audio: aacDecoder_Open failed — remote audio off");
		return FALSE;
	}

	asc_ptr[0] = (const void *)ard_audio_asc;
	asc_len[0] = (unsigned int)sizeof(ard_audio_asc);
	cfg = a->fdk_configraw(a->dec, asc_ptr, asc_len);
	if (cfg != 0) {
		ARD_WARN("audio: aacDecoder_ConfigRaw error 0x%x — this libfdk-aac "
			"build is not AAC-ELD-SBR capable; remote audio off", cfg);
		return FALSE;
	}

	a->fdk_ok = TRUE;
	ARD_LOG("audio: libfdk-aac loaded (AAC-ELD-SBR ready)");
	return TRUE;
}

/* Release the decoder + the dlopen'd module (idempotent). */
static void
ard_audio_close_decoder(ArdAudio *a)
{
	if (a->fdk_ok && a->dec != NULL && a->fdk_close != NULL)
		a->fdk_close(a->dec);
	a->dec = NULL;
	a->fdk_ok = FALSE;
	if (a->fdk != NULL) {
		dlclose(a->fdk);
		a->fdk = NULL;
	}
}

/* Decode one access unit into a->out_buf (interleaved stereo int16).
 * Port of the reference _LibFdkBackend.decode() (aac_eld.py):
 * Fill → DecodeFrame → GetStreamInfo.  A single AU is 480 samples, so
 * one 960-sample frame is produced; the output capacity is
 * ARD_AUDIO_MAX_OUT.  *n_frames_out = 48 kHz stereo frames. */
static gboolean
ard_audio_decode_au(ArdAudio *a, const guint8 *au, gsize au_len,
	gsize *n_frames_out)
{
	const void *in_bufs[1];
	unsigned int in_sizes[1];
	unsigned int valid;
	const gint *info;
	gint frame_size, num_channels;

	in_bufs[0] = (const void *)au;
	in_sizes[0] = (unsigned int)au_len;
	valid = (unsigned int)au_len;

	if (a->fdk_fill(a->dec, in_bufs, in_sizes, &valid) != 0)
		return FALSE;

	if (a->fdk_decodeframe(a->dec, a->out_buf, ARD_AUDIO_MAX_OUT, 0) != 0)
		return FALSE;

	/* CStreamInfo: { INT sampleRate; INT frameSize; INT numChannels; … } */
	info = (const gint *)a->fdk_getstreaminfo(a->dec);
	if (info == NULL)
		return FALSE;
	frame_size = info[1];
	num_channels = info[2];
	if (frame_size <= 0 || num_channels <= 0)
		return FALSE;
	if ((gsize)frame_size * num_channels > ARD_AUDIO_MAX_OUT)
		frame_size = ARD_AUDIO_MAX_OUT / num_channels;

	*n_frames_out = frame_size;
	return TRUE;
}

/* Reference convention (aac_eld.py): silence AU = 4 bytes of zeros. */
static gboolean
ard_audio_is_silence_au(const guint8 *au, gsize au_len)
{
	gint i;

	if (au_len != 4)
		return FALSE;
	for (i = 0; i < 4; i++)
		if (au[i] != 0)
			return FALSE;
	return TRUE;
}

static gpointer
ard_audio_thread(gpointer v)
{
	ArdAudio *a = v;

	for (;;) {
		GBytes *b;

		g_mutex_lock(&a->lock);
		while (a->queue->length == 0 && !a->quit)
			g_cond_wait(&a->cond, &a->lock);
		if (a->quit && a->queue->length == 0) {
			g_mutex_unlock(&a->lock);
			break;
		}
		b = g_queue_pop_head(a->queue);
		g_mutex_unlock(&a->lock);

		{
			gsize len;
			const guint8 *data = g_bytes_get_data(b, &len);
			gsize n_frames = 0;

			if (ard_audio_decode_au(a, data, len, &n_frames)) {
				a->au_decoded++;
				if (ard_audio_is_silence_au(data, len))
					a->au_silence++;
				ard_sink_write(a->sink, a->out_buf,
					n_frames);
			} else {
				/* Reference: decode error → 20 ms gap; the sink
				 * underrun fills silence. */
				a->au_decode_fail++;
			}
		}
		g_bytes_unref(b);
	}
	return NULL;
}

ArdAudio *
ard_audio_new(ArdSink *sink)
{
	ArdAudio *a;

	a = g_new0(ArdAudio, 1);
	a->sink = sink;
	a->queue = g_queue_new();
	g_mutex_init(&a->lock);
	g_cond_init(&a->cond);

	if (!ard_audio_init_fdk(a))
		goto fail;

	a->thread = g_thread_new("ard-audio", ard_audio_thread, a);
	if (a->thread == NULL) {
		ARD_WARN("audio: decode thread failed to start");
		ard_audio_close_decoder(a);
		goto fail;
	}

	ARD_LOG("audio: decode pipeline ready (libfdk-aac AAC-ELD-SBR + sink)");
	return a;

fail:
	ard_audio_close_decoder(a);
	g_cond_clear(&a->cond);
	g_mutex_clear(&a->lock);
	g_queue_free(a->queue);
	ard_sink_free(a->sink);
	g_free(a);
	return NULL;
}

void
ard_audio_free(ArdAudio *a)
{
	if (a == NULL)
		return;

	g_mutex_lock(&a->lock);
	a->quit = TRUE;
	g_cond_broadcast(&a->cond);
	g_mutex_unlock(&a->lock);

	if (a->thread != NULL)
		g_thread_join(a->thread);
	a->thread = NULL;

	while (!g_queue_is_empty(a->queue))
		g_bytes_unref(g_queue_pop_head(a->queue));
	g_queue_free(a->queue);

	ard_audio_close_decoder(a);

	g_cond_clear(&a->cond);
	g_mutex_clear(&a->lock);
	ard_sink_free(a->sink);
	g_free(a);
}

void
ard_audio_feed(ArdAudio *a, const guint8 *au, gsize au_len)
{
	GBytes *b;
	int old_state;

	if (a == NULL || au == NULL || au_len == 0)
		return;

	/* The caller is the RTCP feeder thread, which ard_media_join_timed()
	 * can pthread_cancel().  Cancellation is asynchronous: cancelling
	 * mid-g_queue_push_tail / mid-g_bytes_unref corrupts the queue/cond
	 * (use-after-free / abort) or leaves a->lock held forever (deadlock).
	 * Disable cancellation for the critical section and re-enable it on
	 * the way out.  (POSIX; portable — not a GLib 2.82+ API.) */
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_state);

	b = g_bytes_new(au, au_len);
	g_mutex_lock(&a->lock);
	if (a->quit) {
		g_mutex_unlock(&a->lock);
		pthread_setcancelstate(old_state, NULL);
		g_bytes_unref(b);
		a->au_dropped++;
		return;
	}
	if (g_queue_get_length(a->queue) >= ARD_AUDIO_QUEUE_MAX) {
		/* Queue full: drop the OLDEST AU (keep the freshest) so the
		 * played audio stays as current as possible, instead of
		 * dropping the incoming one. */
		g_bytes_unref(g_queue_pop_head(a->queue));
		a->au_dropped++;
	}
	g_queue_push_tail(a->queue, b);
	a->au_received++;
	g_cond_signal(&a->cond);
	g_mutex_unlock(&a->lock);

	pthread_setcancelstate(old_state, NULL);
}

void
ard_audio_stats(ArdAudio *a, ArdAudioStats *st)
{
	if (st == NULL)
		return;
	st->au_received = a == NULL ? 0 : a->au_received;
	st->au_decoded = a == NULL ? 0 : a->au_decoded;
	st->au_silence = a == NULL ? 0 : a->au_silence;
	st->au_decode_fail = a == NULL ? 0 : a->au_decode_fail;
	st->au_dropped = a == NULL ? 0 : a->au_dropped;
}

void
ard_audio_sink_stats(ArdAudio *a, guint64 *frames_pcm, guint64 *frames_silence)
{
	ard_sink_stats(a == NULL ? NULL : a->sink, frames_pcm, frames_silence);
}

void
ard_audio_sink_diag(ArdAudio *a, guint64 *cb_calls, guint64 *ring_bytes,
	guint64 *write_skip, guint64 *write_fail, gint *cb_last_rc)
{
	ard_sink_diag(a == NULL ? NULL : a->sink, cb_calls, ring_bytes,
		write_skip, write_fail, cb_last_rc);
}
