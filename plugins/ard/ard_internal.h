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
 * Internal definitions shared between the ARD plugin parts.
 *
 * The Apple Remote Desktop (ARD) protocol is the "Apple Screen
 * Sharing High Performance" RFB dialect, reverse-engineered and
 * documented in the iShareScreen project. v1 implements the
 * framebuffer profile: TCP pixel rects (Raw / zlib), the enc1103
 * record layer (AES-128-CBC + plain SHA-1 MAC + rekeying), the
 * RSA1 credential / SRP authentication, the Apple SessionSelect
 * handshake, the clipboard extension (0x15/0x0b/0x1f) and input
 * (key 0x04, pointer 0x05/0x10). HEVC/SRTP (media) is out of v1.
 */

#ifndef ARD_INTERNAL_H
#define ARD_INTERNAL_H

#include <stdint.h>

/* Verbose per-packet/group logging.  Off by default; enable with
 * G_MESSAGES_DEBUG=ard (or "all") in the environment.  A full burst
 * used to emit ~50 KB of group lines to stderr, which can fill a
 * 64 KB terminal pipe and block the app's next write — so keep the
 * default volume low and gate the spam behind this.
 *
 * NOTE: must be g_log(domain, level, fmt, ...), NOT g_debug("ard", fmt, ...):
 * g_debug treats its first argument as the FORMAT string, which would
 * silently drop every real message and print only "DEBUG: ard". */
#define REMMINA_PLUGIN_DEBUG(fmt, ...) \
	g_log("ard", G_LOG_LEVEL_DEBUG, fmt, ##__VA_ARGS__)
#include <pthread.h>
#include <zlib.h>

#include <glib.h>
#include <cairo.h>

/* ------------------------------------------------------------------ */
/*  Shared logging (worker / media / protocol threads)                */
/* ------------------------------------------------------------------ */
/*  ARD_LOG:  verbose diagnostics — emitted ONLY when debug logging is
 *            on (G_MESSAGES_DEBUG=ard or "all", or ARD_DEBUG=1). Same
 *            gate as ard.c's REMMINA_PLUGIN_DEBUG, so one env var turns
 *            the whole plugin's verbose channel on.
 *  ARD_WARN: real problems (send/recv/auth/decode failures) — always on.
 *
 *  Both go through ard_logv() — a lock-free raw write(2) on stderr (see
 *  ard_media.c). Worker threads must not use g_log directly: the embedded
 *  CPython/PyGObject installs g_log handlers that can orphan a CPython lock
 *  if a thread is cancelled mid-handler (the "graceless quit" hang). */
void     ard_logv(const char *fmt, ...);
gboolean ard_debug_enabled(void);

#define ARD_LOG(fmt, ...) \
	do { if (ard_debug_enabled()) ard_logv("ard: " fmt, ##__VA_ARGS__); } while (0)
#define ARD_WARN(fmt, ...) \
	ard_logv("ard: warn: " fmt, ##__VA_ARGS__)

/* ------------------------------------------------------------------ */
/*  NULL-safe GByteArray free                                         */
/* ------------------------------------------------------------------ */
/*
 * g_byte_array_free(NULL, ...) trips g_return_if_fail(array != NULL)
 * and GLib emits a CRITICAL through g_log().  In this process
 * (Remmina built WITH_PYTHONLIBS=ON) the embedded CPython + PyGObject
 * (gi) install g_log handlers for the domains "GLib", "GLib-GObject"
 * and "GThread" that route those messages INTO the Python interpreter
 * (verified via LD_PRELOAD of g_log_set_handler); from a non-Python
 * thread that can deadlock on CPython locks, and if the calling thread
 * is then pthread_cancel'ed mid-handler the orphaned CPython lock
 * freezes every later g_log() in the process.  (That chain is the
 * "graceless quit" hang: worker → free(NULL) → g_log["GLib"] → gi →
 * CPython; then the close path → free(NULL) → g_log → gi → orphaned
 * lock → freeze.)  ard.c's ard_install_glog_protection() claims those
 * same domains (registered after gi, so it wins) and writes to stderr
 * only, as belt-and-suspenders.
 *
 * So: never pass a possibly-NULL stored GByteArray to
 * g_byte_array_free — free it through this helper instead.
 */
static inline void
ard_bafree(GByteArray **p)
{
	if (p == NULL || *p == NULL)
		return;
	g_byte_array_free(*p, TRUE);
	*p = NULL;
}

/* ------------------------------------------------------------------ */
/*  Apple RFB dialect constants                                        */
/* ------------------------------------------------------------------ */

#define ARD_AUTH_TYPE_RSA1            33   /* 0x21 */
#define ARD_SRP_C2S1_SIZE             650
#define ARD_SRP_C2S2_SIZE             1076

/* Pseudo encodings shared by the "u16 BE len + payload" family. */
#define ARD_ENC_RAW                   0x00
#define ARD_ENC_ZLIB                  0x06
#define ARD_ENC_REKEY                 1103   /* == 0x44f, EncodeEncryptionInfo */
#define ARD_ENC_CURSOR                1104   /* == 0x450 */
#define ARD_ENC_DISPLAY_LAYOUT        1105   /* == 0x451 */

/* S2C control messages. */
#define ARD_MSG_FBU                   0x00
#define ARD_MSG_SERVER_CUTTEXT        0x03
#define ARD_MSG_USER_SESSION_CHANGED  0x14
#define ARD_MSG_CLIPBOARD_SEND        0x1f

/* Apple pointer button bits (middle/right swapped vs RFC 6143). */
#define ARD_BTN_LEFT                  (1 << 0)
#define ARD_BTN_RIGHT                 (1 << 1)
#define ARD_BTN_MIDDLE                (1 << 2)
#define ARD_BTN_SCROLL_UP             (1 << 3)
#define ARD_BTN_SCROLL_DOWN           (1 << 4)

/* ------------------------------------------------------------------ */
/*  Errors                                                             */
/* ------------------------------------------------------------------ */

typedef enum {
	ARD_OK = 0,
	ARD_ERR_TRANSPORT,
	ARD_ERR_AUTH,
	ARD_ERR_PROTO,
	ARD_ERR_CRYPTO,
	ARD_ERR_CANCELLED,
	/* The media (HP/SRTP) burst never produced SPS/PPS — the host-side
	 * stream agent is wedged. Retryable: RST the negotiation TCP and
	 * re-handshake up to 3 times before surfacing to the user. */
	ARD_ERR_MEDIA_STARVED
} ArdError;

typedef struct {
	ArdError code;
	char message[256];
} ArdStatus;

/* ------------------------------------------------------------------ */
/*  Input events (main thread -> protocol thread)                      */
/* ------------------------------------------------------------------ */

typedef enum {
	ARD_EV_KEY,         /* u.key.down = 1 press / 0 release */
	ARD_EV_POINTER,     /* u.pointer.buttons = apple bits (ARD_BTN_*) */
	ARD_EV_SCROLL,      /* u.scroll.dy: +N = N lines up, -N = N down */
	ARD_EV_CLIPBOARD,   /* u.clipboard = NUL-terminated UTF-8 text */
	ARD_EV_QUIT
} ArdEvType;

typedef struct {
	ArdEvType type;
	union {
		struct {
			guint8 down;
			guint32 keysym;
		} key;
		struct {
			guint16 x, y;
			guint16 buttons;
		} pointer;
		struct {
			gint x, y;
			gint dy;
		} scroll;
		/* NUL-terminated UTF-8. Ownership transfers to the session at
		 * ard_queue_event() time (the queue shallow-copies the struct);
		 * the worker frees it after sending. */
		char *clipboard;
	} u;
} ArdEvent;

/* ------------------------------------------------------------------ */
/*  Stream cipher (enc1103 record layer)                               */
/*                                                                     */
/*  Two independent persistent AES-128-CBC contexts (encrypt /        */
/*  decrypt) sharing key + initial IV, per-direction u32 counters     */
/*  that never reset (including across rekey). MAC = plain           */
/*  SHA-1(u32be counter || framed), NOT HMAC.                         */
/* ------------------------------------------------------------------ */

typedef struct {
	unsigned char wrap_key[16];     /* rekey wrap key (ecb_key, or SHA256(K)[:16] for SRP) */
	unsigned char cbc_key[16];
	unsigned char iv_enc[16];
	unsigned char iv_dec[16];
	guint32 enc_ctr;
	guint32 dec_ctr;
	void *enc_ctx;                  /* EVP_CIPHER_CTX, owned by ard_crypto.c */
	void *dec_ctx;                  /* EVP_CIPHER_CTX, owned by ard_crypto.c */
	pthread_mutex_t lock;           /* pairs counter bump + send (see Python
	                                 * StreamCipher.encrypt_and_send) AND
	                                 * guards every CBC/counter/IV access on
	                                 * the decrypt side (persistent-IV race) */
	GByteArray *rx;                 /* RX ciphertext reassembly (record
	                                 * frames spanning recv() calls) */
} ArdStreamCipher;

/* ------------------------------------------------------------------ */
/*  Clipboard 0x1f multi-frame reassembler                             */
/* ------------------------------------------------------------------ */

typedef struct {
	unsigned char *buf;
	gsize len;
	gsize cap;
	guint32 expect;      /* 16 + compressed_size, 0 = not in progress */
} ArdClipReassembler;

/* ------------------------------------------------------------------ */
/*  Main-thread callbacks (invoked from the worker thread; the plugin  */
/*  is responsible for dispatching onto the GTK main loop)             */
/* ------------------------------------------------------------------ */

typedef struct {
	void *user_data;
	/* Remote -> local clipboard text. */
	void (*clipboard_text)(void *user_data, const char *text);
	/* Cursor image, resolved. The protocol side owns the cursor cache
	 * (ard_protocol.c): a comp_size==0 frame is looked up there, and by
	 * the time this fires rgba is the fully resolved image — or NULL on
	 * cache miss, in which case the plugin falls back to its local
	 * default cursor. rgba = w*h*4, wire BGRA order. */
	void (*cursor)(void *user_data, guint32 cache_id,
		const unsigned char *rgba, int w, int h, int hot_x, int hot_y);
	/* Server canvas resized (AppleDisplayLayout 0x451). */
	void (*geometry)(void *user_data, int width, int height);
	/* Canvas negotiated (media layer, before the burst): the plugin may
	 * present the connection window now; frames follow as they decode. */
	void (*connect)(void *user_data);
} ArdCallbacks;

/* ------------------------------------------------------------------ */
/*  Media (HP video stream over UDP/SRTP)                              */
/*                                                                     */
/*  Opaque here; the full state lives in ard_media.c. One instance per */
/*  session, created by ard_media_prepare(), stopped+joined by         */
/*  ard_media_stop() (first statement of ard_session_free).            */
/* ------------------------------------------------------------------ */

typedef struct _ArdMedia ArdMedia;

/* Video codec / tiling mode, chosen per connection by the "video-mode"
 * profile setting (a single dropdown; AVC is the DEFAULT):
 *   AVC       — "Standard (AVC)" (DEFAULT): H.264 4:2:0, single-tile forced
 *               (4-tile AVC misresolves cross-tile refs → ghosting).  Lower
 *               quality, less bandwidth, hardware-decodable — the robust
 *               choice on links worse than perfect.
 *   HEVC      — "High performance (HEVC)": Apple's native 4-tile HEVC 4:4:4
 *               (both codec banks; the server picks HEVC).  Best quality,
 *               the most bandwidth-hungry.
 *   HEVC_1T   — HEVC with tilesPerFrame=1 (a single self-contained picture
 *               per frame, no cross-tile refs).  NOT offered in the dropdown
 *               (tested too bandwidth-hungry even on fast networks,
 *               2026-12-12) — the machinery is kept for a possible future
 *               reinstatement; a hand-edited profile with video-mode=hevc1
 *               still selects it.
 * All three offers share ARD_VIDEO_SSRC, so the SRTCP sender SSRC is valid
 * for any mode. */
typedef enum {
	ARD_VIDEO_MODE_AVC = 0,		/* default — Standard (AVC) */
	ARD_VIDEO_MODE_HEVC,		/* HEVC 4-tile */
	ARD_VIDEO_MODE_HEVC_1T		/* HEVC single-tile */
} ArdVideoMode;

/* ------------------------------------------------------------------ */
/*  Session (one connection)                                           */
/* ------------------------------------------------------------------ */

typedef struct {
	ArdCallbacks cb;
	/* Negotiation context */
	ArdStreamCipher cipher;         /* owns the wrap key + EVP ctxs */
	int cipher_active;              /* record layer on the wire */
	int have_cipher;                /* a 1103 setup was seen */

	/* Server geometry */
	guint16 server_w, server_h;     /* scaled canvas */
	guint16 backing_w, backing_h;   /* backing store */
	guint32 stream_w, stream_h;     /* video canvas from the 0x1c answer */
	guint32 stream_tiles;           /* 2x2-tile flag (canvas field 6) */
	gchar *screen_name;

	/* Framebuffer: the ACTIVE canvas (argb/surface) is what on_draw
	 * paints and what TCP FBU rects blit into; the STAGING canvas
	 * (argb_stage/surface_stage) is the sole copy target of the video
	 * RX thread. Publishing a video frame = lock-free copy into
	 * staging, then a pointer swap under buffer_mutex (a few
	 * instructions) — so a slow UI paint never stalls the UDP path.
	 * `publishing` flags a copy in flight so the canvas realloc
	 * (ard_cb_geometry) retires the old pair only after it finishes. */
	guchar *argb;                   /* server_w * server_h * 4, wire ARGB */
	cairo_surface_t *surface;       /* CAIRO_FORMAT_ARGB32 for_data */
	guchar *argb_stage;             /* video staging canvas (RX thread) */
	cairo_surface_t *surface_stage;
	volatile gint publishing;       /* 1 while a frame copy into
	                                  * argb_stage is in flight */

	/* Cursor cache (protocol-side; keyed by cache_id, value = resolved
	 * BGRA image + dims). Cap 64, drop-oldest. Worker-thread owned. */
	GHashTable *cursor_cache;
	GQueue *cursor_order;            /* GUINT_TO_POINTER(cache_id) FIFO,
	                                  * drives drop-oldest eviction */

	/* RX reassembly buffer (ciphertext bytes spanning recv() calls). */
	GByteArray *rxbuf;

	/* Clipboard */
	ArdClipReassembler clip;
	gchar *last_local_text;         /* loopback guard */

	/* Input event queue (main thread -> worker) */
	pthread_mutex_t ev_mutex;
	GQueue *ev_queue;
	gint ev_pipe[2];
	guint ev_wakeup_id;

	/* Render lock: protects the surface blits */
	pthread_mutex_t buffer_mutex;

	/* Render pacing: worker sets dirty when a blit landed; the plugin
	 * worker loop clears it after scheduling the GTK redraw. */
	volatile gint dirty;
	/* HEVC accumulation present path: bitmask of tiles blitted since the
	 * last redraw (bit t = tile t) + the tile slot height those blits
	 * used.  ard_redraw_poll exposes ONLY the union vertical band of the
	 * dirty tiles instead of the whole canvas, so the cairo fill and the
	 * X11 damage stay proportional to what actually changed — the
	 * reference's per-tile GPU-upload granularity, on a CPU present
	 * path.  Mask 0 = "full canvas repaint" (legacy blits, geometry
	 * changes, new cursor image). */
	volatile guint dirty_tiles;
	volatile gint dirty_slot_h;
	gint64 last_keepalive_ms;       /* steady-state 1x1 FBU keepalive */

	/* Media (HP/SRTP) state — opaque; owned by ard_media.c. NULL until
	 * ard_media_prepare() ran at the top of ard_session_connect(). */
	ArdMedia *media;
	/* Set by the 0x451 display-layout handler on a canvas change; the
	 * media TX tick clears it and sends a compound FIR to all tiles.
	 * (Reference: layout transitions re-request key frames.) */
	volatile gint pending_layout_fir;

	/* Lifecycle */
	int sock;
	volatile int running;           /* worker thread alive */
	volatile int quit;
	pthread_t thread;
	gboolean thread_started;

	/* Connection parameters (copied at connect time) */
	gchar *host;
	gint port;
	gchar *username;
	gchar *password;
	gboolean alt_session;           /* SessionSelect cmd=2 (alternate user
	                                 * login) instead of cmd=0 (console) */
	gboolean curtain;               /* send 0x1d VirtualDisplay (blanks the
	                                 * physical screen) in the prelude */
	gboolean enable_clipboard;
	gboolean audio_playback;        /* "audio-output" checkbox (default off) →
	                                 * offer the AAC-ELD tier and decode to a
	                                 * local sink (PulseAudio, else ALSA).
	                                 * Unchecked → muted offer, no audio thread
	                                 * (reference default). */
	ArdVideoMode video_mode;        /* "video-mode" dropdown (default AVC):
	                                 * AVC / HEVC 4-tile / HEVC single-tile.
	                                 * Selects the 0x1c video offer + the
	                                 * decryptor tiles_per_frame cap.  AVC is
	                                 * always single-tile. */
	gchar *keymap;
} ArdSession;

/* ------------------------------------------------------------------ */
/*  ard_crypto.c                                                       */
/* ------------------------------------------------------------------ */

int ard_rsa_pkcs1v15_encrypt(const unsigned char *der, int der_len,
	const unsigned char *in, int in_len,
	unsigned char *out, int out_max, int *out_len);
void ard_aes128_ecb(const unsigned char key[16], const unsigned char *in,
	unsigned char *out, int nblocks);
void ard_aes128_cbc(ArdStreamCipher *c, int direction,
	const unsigned char *in, unsigned char *out, int nblocks);
int ard_sha1(const unsigned char *d, int l, unsigned char out[20]);
int ard_sha256(const unsigned char *d, int l, unsigned char out[32]);
int ard_sha512(const unsigned char *d, int l, unsigned char out[64]);
void ard_pbkdf2_hmac_sha512(const char *password,
	const unsigned char *salt, int salt_len, int iterations,
	unsigned char out[128]);

gint ard_zlib_inflate(const unsigned char *in, gsize in_len,
	guint32 expected_out, guchar **out, gsize *out_len);
gint ard_zlib_deflate_syncflush(const unsigned char *in, gsize in_len,
	unsigned char **out, gsize *out_len);

void ard_stream_cipher_reset(ArdStreamCipher *c,
	const unsigned char key16[16], const unsigned char iv16[16]);
void ard_stream_cipher_free(ArdStreamCipher *c);
void ard_stream_cipher_setup_from_blob(ArdStreamCipher *c,
	const unsigned char blob36[36], const unsigned char ecb_key[16]);
void ard_stream_cipher_rekey(ArdStreamCipher *c,
	const unsigned char blob36[36]);
int ard_record_send(gint sock, ArdStreamCipher *c,
	const unsigned char *pt, gsize pt_len);
/* Returns >0 = plaintext length (in *buf), 0 = drop frame, -1 = error.
 * buf must hold at least (u16 len - 2 - 20) bytes of headroom; the
 * implementation allocates as needed when *buf is NULL. */
int ard_record_recv(gint sock, ArdStreamCipher *c, GByteArray *rb,
	unsigned char **buf, gsize *buf_len, int timeout_ms);

void ard_clip_reassembler_init(ArdClipReassembler *r);
void ard_clip_reassembler_free(ArdClipReassembler *r);
/* Feed one decrypted 0x1f frame (first frame carries the 16 B header).
 * Returns the complete message in *full (g_byte_array style buffer)
 * when reassembly finished, else NULL. */
guint8 *ard_clip_reassembler_feed(ArdClipReassembler *r,
	const guint8 *frame, gsize frame_len, gsize *full_len);
gchar *ard_clipboard_text_from_0x1f(const guint8 *msg, gsize msg_len);

gint ard_socket_connect_timeout(const gchar *host, gint port, int timeout_s,
	gchar *err, gsize err_len);
gint ard_send_all(gint sock, const void *buf, gsize len);
gssize ard_recv_exact(gint sock, void *buf, gsize len, int timeout_ms);
gssize ard_recv_noread(gint sock, unsigned char *buf, gsize len, int timeout_ms);

/* Lifecycle. ard_session_new() returns a zeroed session with the
 * reference defaults (curtain ON  ,
 * clipboard ON); it must be released with ard_session_free() whether
 * or not ard_session_connect() succeeded. */
ArdSession *ard_session_new(void);
void ard_session_free(ArdSession *s);

/* The full connect+negotiate sequence. On success returns ARD_OK and
 * leaves s->cipher ready for the steady state. */
ArdError ard_session_connect(ArdSession *s, gchar **errmsg);

/* One steady-state RX step: reads + dispatches exactly one record-layer
 * frame (FBU walk / control / clipboard). ARD_OK, ARD_ERR_TRANSPORT (close
 * the connection), ARD_ERR_CANCELLED, or ARD_ERR_PROTO. */
ArdError ard_session_rx_step(ArdSession *s);

/* Flush queued input events (called from the worker thread). */
void ard_session_process_input(ArdSession *s);

/* Send one pointer-move (msg 0x10 encrypted, or 0x05 plaintext before
 * enc1103). Defined in ard_protocol.c; callable from other threads
 * (used by the ARD_MOUSE_JIGGLE test harness in ard_media.c). */
void ard_send_pointer(ArdSession *s, guint8 buttons, guint16 x, guint16 y);

/* Send one clipboard text local->remote (queue an event instead). */
void ard_queue_event(ArdSession *s, ArdEvent ev);

/* Blit a wire-ARGB rectangle into the framebuffer surface. */
void ard_blit_rect(ArdSession *s, guint16 x, guint16 y, guint16 w,
	guint16 h, const guint8 *src);

/* Re-issue a full-frame (0xFFFF x 0xFFFF) FBU request. */
void ard_session_request_full_fbu(ArdSession *s);

#endif /* ARD_INTERNAL_H */
