/* ap-session.c — AirPlay 2 screen-mirror session orchestration
 *
 * See ap-session.h. The control flow is a direct port of the validated
 * mirror test harness: connect -> pair -> cipher -> session SETUP (+ NTP timing)
 * -> event channel -> stream SETUP -> RECORD -> ChaCha20-Poly1305 data channel
 * -> /feedback keepalive.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <string.h>
#include <time.h>
#include <math.h>
#include "ap-session.h"
#include "ap-rtsp-client.h"
#include "ap-cipher.h"
#include "ap-crypto.h"
#include "ap-plist.h"
#include "ap-mirror-transport.h"
#include "ap-audio-transport.h"

struct _ApSession
{
  /* Kept alive by each in-flight push_au job (which runs on the encoder thread
   * and marshals to the main context), so a Stop that frees the session while
   * jobs are still queued cannot use-after-free. */
  gatomicrefcount    refcount;

  gchar             *host;
  guint16            port;

  ApRtspClient      *rtsp;
  ApPairing         *pairing;
  ApMirrorTransport *transport;
  ApAudioTransport  *audio_transport;

  ApSessionState     state;

  guint64            scid;    /* streamConnectionID we choose */
  gchar              device_id[24]; /* SETUP deviceID (MAC form) */
  guint16            width, height;
  guint16            data_port; /* from the stream SETUP reply, used once RECORD succeeds */
  guint16            audio_data_port, audio_control_port;

  guint8             shared_secret[64]; /* pair-verify ECDH secret (mirror key source) */
  gsize              shared_secret_len;

  gboolean           have_identity; /* re-auth via stored identity (no pair-setup) */
  ApPairIdentity     identity;

  /* NTP timing responder (the receiver clock-syncs against this). */
  GSocket             *timing_sock;
  GSource             *timing_source;
  guint16              timing_port;

  GSocketConnection   *event_conn; /* event channel: receiver pushes events to us */
  GCancellable        *event_cancellable; /* the event channel's connect and reads */
  GMainContext        *context; /* where its sources live, and where it is torn down */
  ApCipher            *event_cipher; /* Events-* ChaCha20-Poly1305 (receiver->sender read) */
  GByteArray          *event_cipher_in; /* ciphertext accumulator across reads */
  GString             *event_plain; /* decrypted-but-unparsed tail (partial RTSP messages) */
  guint                feedback_id; /* /feedback keepalive timeout */
  guint                info_timeout_id; /* fallback: pair even if GET /info never replies */

  ApSessionReadyFunc   ready_cb;
  ApSessionErrorFunc   error_cb;
  ApSessionPinFunc     pin_cb;
  ApSessionPairedFunc  paired_cb;
  ApSessionDisplayFunc display_cb;
  gpointer             display_ud;
  gpointer             user_data;

  /* Video frames on their way from the encoder thread. */
  ApSessionKeyframeFunc keyframe_cb;
  gpointer              keyframe_ud;
  gint                  pending_au;  /* frame jobs queued to the main context (atomic) */
  gint                  au_overflow; /* frames were dropped at push time (atomic) */

  /* Volume. @volume_level is the slider fraction 0..1. Whether the receiver
   * honours SET_PARAMETER volume at all is only knowable from its reply, so it
   * is probed rather than declared: until a 200 arrives the sink reports no
   * volume control and PipeWire keeps applying the gain. */
  gdouble                 volume_level;
  gboolean                volume_muted;
  gboolean                volume_pending; /* set before RECORD; flushed on STREAMING */
  gboolean                volume_caps_known;
  gboolean                volume_supported;
  gboolean                volume_notify_seen; /* the receiver has pushed a volume over events */
  ApSessionVolumeCapsFunc volume_caps_cb;
  gpointer                volume_caps_ud;
  ApSessionVolumeFunc     volume_cb; /* receiver->sender: its volume changed */
  gpointer                volume_ud;

  gboolean                stopping;
};

/* The shared A/V presentation-latency budget, in milliseconds.
 *
 * The sender stamps BOTH streams with presentation times on one receiver-synced
 * clock (the WFD/MPEG-TS model): video frames carry capture_time + B in their
 * mirror header, and the audio SYNC maps the sample clock so a sample captured
 * at T plays at T + B. On a receiver that honors both, lip-sync is exact at any
 * B. Real mirroring receivers are less obliging: the receiver measurably
 * renders VIDEO as fast as its pipeline allows regardless of the timestamp, and
 * schedules only AUDIO at the SYNC-requested instant — B then sets how far
 * audio trails the picture, and syncing means matching B to the receiver's
 * video latency (receiver: audio led at 250, lagged at 400 → ~300). Hence the
 * default; GND_AP_LATENCY_MS (250-2000) calibrates (audio lags → lower,
 * audio leads → raise). The 250 floor is the receiver's minimum realtime-audio
 * playout latency (the declared latencyMin). */
#define AP_AV_LATENCY_MS_DEFAULT 300
#define AP_AV_LATENCY_MS_MIN 250
#define AP_AV_LATENCY_MS_MAX 2000

/* A/V skew allowance, subtracted from the VIDEO timestamps only (video is
 * stamped capture + B - S). A receiver that presents frames AT their timestamp
 * and plays audio AT the SYNC-requested instant needs none of this, so the
 * default is 0. Positive S compensates a receiver that only STARTS decoding at
 * the timestamp (presents late by its decode time → audio would lead); negative
 * S compensates one whose speaker chain adds latency after the SYNC playout
 * point (audio comes out late → audio would lag). Receiver-specific and not
 * measurable from the sender: calibrate via GND_AP_AV_SKEW_MS (-250-250;
 * audio leads → raise, audio lags → lower). */
#define AP_AV_SKEW_MS_DEFAULT 0

static double
ap_env_ms (const gchar *name, double def, double min, double max)
{
  const gchar *env = g_getenv (name);
  gchar *end = NULL;
  double v;

  if (!env || !*env)
    return def;

  v = g_ascii_strtod (env, &end);
  if (end == env || v < min || v > max)
    {
      g_warning ("ApSession: ignoring %s='%s' (want %.0f-%.0f ms)",
                 name, env, min, max);
      return def;
    }
  return v;
}

static double
ap_av_latency_ms (void)
{
  static gsize once = 0;
  static double cached = AP_AV_LATENCY_MS_DEFAULT;

  if (g_once_init_enter (&once))
    {
      cached = ap_env_ms ("GND_AP_LATENCY_MS", AP_AV_LATENCY_MS_DEFAULT,
                          AP_AV_LATENCY_MS_MIN, AP_AV_LATENCY_MS_MAX);
      g_debug ("ApSession: A/V presentation latency %.0f ms", cached);
      g_once_init_leave (&once, 1);
    }

  return cached;
}

/* The video timestamp offset (budget minus the decode allowance) as mirror-NTP
 * (2^32/s) fixed point. */
static guint64
ap_av_video_offset_ntp (void)
{
  static gsize once = 0;
  static guint64 cached = 0;

  if (g_once_init_enter (&once))
    {
      double skew = ap_env_ms ("GND_AP_AV_SKEW_MS", AP_AV_SKEW_MS_DEFAULT,
                               -250.0, 250.0);
      double ms = MAX (ap_av_latency_ms () - skew, 0.0);

      g_debug ("ApSession: video offset %.0f ms (skew %.0f ms)", ms, skew);
      cached = (guint64) (ms / 1000.0 * 4294967296.0);
      g_once_init_leave (&once, 1);
    }

  return cached;
}

/* The budget in audio samples (44100/s) — the audio SYNC playout latency. */
static guint32
ap_av_latency_samples (void)
{
  return (guint32) (ap_av_latency_ms () / 1000.0 * 44100.0 + 0.5);
}

/* ---- mirror / NTP clock (2^32 ticks per second on CLOCK_MONOTONIC) ---- */
static guint64
mono_ntp (void)
{
  struct timespec t;
  guint64 frac;

  clock_gettime (CLOCK_MONOTONIC, &t);
  frac = (guint64) ((double) t.tv_nsec * 4294967296.0 / 1e9);
  return ((guint64) t.tv_sec << 32) | frac;
}

static void
put64be (guint8 *p, guint64 v)
{
  for (int i = 0; i < 8; i++)
    p[i] = (guint8) (v >> (56 - 8 * i));
}
static guint64
get64be (const guint8 *p)
{
  guint64 v = 0;

  for (int i = 0; i < 8; i++)
    v = (v << 8) | p[i];
  return v;
}

static void
fail (ApSession *self, const gchar *msg)
{
  if (self->stopping || self->state == AP_SESSION_ERROR)
    return;
  self->state = AP_SESSION_ERROR;
  if (self->error_cb)
    self->error_cb (self->user_data, msg);
}

/* Mirror data-channel failure (connect refused/timed out, or a write error). */
static void
on_transport_error (gpointer user_data, const gchar *message)
{
  ApSession *self = user_data;

  if (self->stopping)
    return;
  fail (self, message ? message : "mirror data channel error");
}

/* ---- NTP timing responder ---- */
static gboolean
on_timing_readable (GSocket *sock, GIOCondition cond, gpointer u)
{
  guint8 pkt[64];
  GSocketAddress *from = NULL;
  gssize n;
  guint64 received = mono_ntp ();

  (void) cond;
  (void) u;
  n = g_socket_receive_from (sock, &from, (gchar *) pkt, sizeof (pkt), NULL, NULL);
  if (n == 32 && pkt[0] == 0x80 && pkt[1] == 0xd2)
    {
      guint64 remote = get64be (pkt + 24); /* the request's transmit ts */
      guint8 resp[32];
      memset (resp, 0, sizeof (resp));
      resp[0] = 0x80;
      resp[1] = 0xd3;                       /* v=2, m=1, pt=83 */
      put64be (resp + 8, remote);
      put64be (resp + 16, received);
      put64be (resp + 24, mono_ntp ());
      if (from)
        g_socket_send_to (sock, from, (const gchar *) resp, sizeof (resp), NULL, NULL);
    }
  g_clear_object (&from);
  return G_SOURCE_CONTINUE;
}

static gboolean
start_timing_responder (ApSession *self)
{
  GInetAddress *any;
  GSocketAddress *sa, *la;
  GError *e = NULL;

  if (self->timing_sock)
    return TRUE;

  self->timing_sock = g_socket_new (G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_DATAGRAM,
                                    G_SOCKET_PROTOCOL_UDP, &e);
  if (!self->timing_sock)
    {
      g_warning ("ApSession: timing socket: %s", e ? e->message : "?");
      g_clear_error (&e);
      return FALSE;
    }

  any = g_inet_address_new_any (G_SOCKET_FAMILY_IPV4);
  sa = g_inet_socket_address_new (any, 0);
  g_socket_bind (self->timing_sock, sa, TRUE, &e);
  g_object_unref (sa);
  g_object_unref (any);
  if (e)
    {
      g_warning ("ApSession: timing bind: %s", e->message);
      g_clear_error (&e);
      return FALSE;
    }

  la = g_socket_get_local_address (self->timing_sock, NULL);
  self->timing_port = g_inet_socket_address_get_port (G_INET_SOCKET_ADDRESS (la));
  g_object_unref (la);

  self->timing_source = g_socket_create_source (self->timing_sock, G_IO_IN, NULL);
  g_source_set_callback (self->timing_source, (GSourceFunc) on_timing_readable, self, NULL);
  g_source_attach (self->timing_source, g_main_context_get_thread_default ());

  g_debug ("ApSession: NTP timing responder on UDP :%u", self->timing_port);
  return TRUE;
}

/* ---- frame push (thread-safe) ---- */
typedef struct
{
  ApSession *self;
  guint8    *data;
  gsize      len;
  guint64    ts;
} AuJob;

static void session_unref (ApSession *self);

/* About a second of video waiting for the main context. */
#define AP_MAX_PENDING_AU 30

static gboolean
push_au_idle (gpointer data)
{
  AuJob *j = data;
  ApSession *self = j->self;

  g_atomic_int_add (&self->pending_au, -1);

  if (!self->stopping && self->transport &&
      ap_mirror_transport_is_ready (self->transport))
    {
      if (g_atomic_int_compare_and_exchange (&self->au_overflow, TRUE, FALSE))
        ap_mirror_transport_resync (self->transport);
      /* Dropped frames end at an IDR; ask the encoder not to wait for its own. */
      if (!ap_mirror_transport_send_au (self->transport, j->data, j->len, j->ts) &&
          self->keyframe_cb)
        self->keyframe_cb (self->keyframe_ud);
    }

  g_free (j->data);
  g_free (j);
  session_unref (self);   /* release the ref taken in ap_session_push_au */
  return G_SOURCE_REMOVE;
}

void
ap_session_push_au (ApSession *self, const guint8 *annexb, gsize len, guint64 capture_ntp)
{
  AuJob *j;

  if (self->stopping || len == 0)
    return;

  /* A main context that can't keep up drops frames here rather than queueing
   * them without bound; the transport then resumes at an IDR. */
  if (g_atomic_int_get (&self->pending_au) >= AP_MAX_PENDING_AU)
    {
      g_atomic_int_set (&self->au_overflow, TRUE);
      return;
    }

  /* Schedule the frame for capture_time + the shared A/V latency (the same
   * mirror clock the timing responder reports and the audio SYNC references),
   * so the receiver renders it together with the equally-delayed audio. Using
   * the appsink-supplied capture instant (not "now" at this post-encode handoff)
   * keeps encoder/queue latency out of the timestamp. Then hand off to the main
   * context so the transport's socket writes never race the encoder thread. */
  j = g_new (AuJob, 1);
  j->self = self;
  j->data = g_memdup2 (annexb, len);
  j->len = len;
  j->ts = (capture_ntp ? capture_ntp : mono_ntp ()) + ap_av_video_offset_ntp ();
  g_atomic_ref_count_inc (&self->refcount);   /* released in push_au_idle */
  g_atomic_int_inc (&self->pending_au);
  g_main_context_invoke_full (self->context, G_PRIORITY_DEFAULT, push_au_idle, j, NULL);
}

/* ---- audio push (thread-safe) ---- */
typedef struct
{
  ApSession *self;
  guint8    *pcm;
  gsize      len;
  guint64    capture_ntp;
} PcmJob;

static gboolean
push_audio_idle (gpointer data)
{
  PcmJob *j = data;
  ApSession *self = j->self;

  if (!self->stopping && self->audio_transport)
    ap_audio_transport_push_pcm (self->audio_transport, j->pcm, j->len, j->capture_ntp);

  g_free (j->pcm);
  g_free (j);
  session_unref (self);   /* release the ref taken in ap_session_push_audio */
  return G_SOURCE_REMOVE;
}

void
ap_session_push_audio (ApSession *self, const guint8 *pcm, gsize len, guint64 capture_ntp)
{
  PcmJob *j;

  if (self->stopping || len == 0 || !self->audio_transport)
    return;

  /* Hand off to the session's main context so the audio transport's UDP writes
   * (and its RTP/SYNC sequencing state) never race the GStreamer audio thread.
   * capture_ntp anchors this PCM to the same shared capture clock as the video,
   * so the SYNC maps rtptime to capture time rather than send time. */
  j = g_new (PcmJob, 1);
  j->self = self;
  j->pcm = g_memdup2 (pcm, len);
  j->len = len;
  j->capture_ntp = capture_ntp;
  g_atomic_ref_count_inc (&self->refcount);   /* released in push_audio_idle */
  g_main_context_invoke_full (self->context, G_PRIORITY_DEFAULT, push_audio_idle, j, NULL);
}

/* ---- RTSP helpers ---- */
static GHashTable *
ua_headers (void)
{
  GHashTable *h = g_hash_table_new (g_str_hash, g_str_equal);

  g_hash_table_insert (h, (gpointer) "User-Agent", (gpointer) "AirPlay/381.13");
  return h;
}

static gboolean
send_feedback (gpointer u)
{
  ApSession *self = u;
  GHashTable *h;

  if (self->stopping || !self->rtsp)
    return G_SOURCE_REMOVE;

  h = ua_headers ();
  ap_rtsp_client_request (self->rtsp, "POST", "/feedback", h, NULL, NULL, 0, NULL, NULL);
  g_hash_table_unref (h);
  return G_SOURCE_CONTINUE;
}

/* ---- volume ----
 *
 * AirPlay/RAOP carries volume as dB over RTSP SET_PARAMETER: -30 is the minimum,
 * 0 the maximum, and -144 means muted. @level is already the perceptual slider
 * fraction, which is exactly the quantity RAOP derives as cbrt(linear)*30-30, so
 * the mapping from it is affine.
 *
 * Note 0.0 maps to -30 dB (quietest), NOT to mute: silence is only reachable
 * through the mute flag. */
static void
on_set_volume_reply (gpointer user_data, int status,
                     GHashTable *headers, const guint8 *body, gsize body_len)
{
  ApSession *self = user_data;
  gboolean supported = (status >= 200 && status < 300);

  if (self->stopping)
    return;

  if (self->volume_caps_known && self->volume_supported == supported)
    return;

  self->volume_caps_known = TRUE;
  self->volume_supported = supported;

  g_debug ("ApSession: receiver %s volume control (SET_PARAMETER -> %d)",
           supported ? "supports" : "refuses", status);

  if (self->volume_caps_cb)
    self->volume_caps_cb (self->volume_caps_ud, supported);
}

/* Parse a `volume: <dB>` parameter out of @text (@len bytes, not necessarily
 * NUL-terminated at @len). */
static gboolean
parse_volume_param (const gchar *text, gsize len, gdouble *db_out)
{
  g_autofree gchar *copy = g_strndup (text, len);
  const gchar *p = g_strrstr (copy, "volume:");
  gchar *end = NULL;
  gdouble db;

  if (!p)
    return FALSE;

  db = g_ascii_strtod (p + strlen ("volume:"), &end);
  if (end == p + strlen ("volume:") || !isfinite (db))
    return FALSE;

  *db_out = db;
  return TRUE;
}

/* Reply to the GET_PARAMETER volume probe: a receiver that reports its volume
 * takes SET_PARAMETER volume too, and keeps its own level at the start (as a
 * Cast receiver does) instead of being set to the desktop's. */
static void
on_get_volume_reply (gpointer user_data, int status,
                     GHashTable *headers, const guint8 *body, gsize body_len)
{
  ApSession *self = user_data;
  gdouble db;

  if (self->stopping || self->volume_caps_known)
    return;

  if (status < 200 || status >= 300 || !body ||
      !parse_volume_param ((const gchar *) body, body_len, &db))
    {
      /* Unknown rather than unsupported: the first SET_PARAMETER the user
       * causes will tell. */
      g_debug ("ApSession: receiver does not report its volume (GET_PARAMETER -> %d)", status);
      return;
    }

  self->volume_caps_known = TRUE;
  self->volume_supported = TRUE;
  self->volume_muted = (db <= -144.0);
  if (!self->volume_muted)
    self->volume_level = CLAMP ((db + 30.0) / 30.0, 0.0, 1.0);

  g_debug ("ApSession: receiver volume %.1f dB (level=%.3f muted=%d)",
           db, self->volume_level, self->volume_muted);

  if (self->volume_caps_cb)
    self->volume_caps_cb (self->volume_caps_ud, TRUE);
  if (self->volume_cb)
    self->volume_cb (self->volume_ud, self->volume_level, self->volume_muted);
}

static void
probe_volume (ApSession *self)
{
  static const gchar body[] = "volume\r\n";
  GHashTable *h;

  if (self->stopping || !self->rtsp)
    return;

  h = ua_headers ();
  ap_rtsp_client_request (self->rtsp, "GET_PARAMETER",
                          ap_rtsp_client_get_url (self->rtsp),
                          h, "text/parameters",
                          (const guint8 *) body, strlen (body),
                          on_get_volume_reply, self);
  g_hash_table_unref (h);
}

static void
do_send_volume (ApSession *self)
{
  g_autofree gchar *body = NULL;
  gchar num[G_ASCII_DTOSTR_BUF_SIZE];
  GHashTable *h;
  gdouble db;

  if (self->stopping || !self->rtsp)
    return;

  db = self->volume_muted ?
       -144.0 :
       CLAMP (self->volume_level * 30.0 - 30.0, -30.0, 0.0);

  /* The receiver reads a C-locale number, whatever ours is. */
  body = g_strdup_printf ("volume: %s\r\n", g_ascii_formatd (num, sizeof num, "%f", db));

  h = ua_headers ();
  ap_rtsp_client_request (self->rtsp, "SET_PARAMETER",
                          ap_rtsp_client_get_url (self->rtsp),
                          h, "text/parameters",
                          (const guint8 *) body, strlen (body),
                          on_set_volume_reply, self);
  g_hash_table_unref (h);

  g_debug ("ApSession: SET_PARAMETER volume: %.1f dB (level=%.3f muted=%d)",
           db, self->volume_level, self->volume_muted);
}

void
ap_session_set_volume (ApSession *self, gdouble level, gboolean muted)
{
  g_return_if_fail (self != NULL);

  self->volume_level = CLAMP (level, 0.0, 1.0);
  self->volume_muted = muted;
  self->volume_pending = TRUE;

  /* SET_PARAMETER is only meaningful once the session is recording; hold the
   * value and flush it on entering STREAMING, or a slider moved while we were
   * still connecting would be silently dropped. */
  if (self->state != AP_SESSION_STREAMING)
    return;

  self->volume_pending = FALSE;
  do_send_volume (self);
}

void
ap_session_set_volume_caps_cb (ApSession              *self,
                               ApSessionVolumeCapsFunc caps,
                               gpointer                user_data)
{
  g_return_if_fail (self != NULL);

  self->volume_caps_cb = caps;
  self->volume_caps_ud = user_data;
}

void
ap_session_set_volume_cb (ApSession          *self,
                          ApSessionVolumeFunc cb,
                          gpointer            user_data)
{
  g_return_if_fail (self != NULL);

  self->volume_cb = cb;
  self->volume_ud = user_data;
}

gboolean
ap_session_receiver_pushes_volume (ApSession *self)
{
  g_return_val_if_fail (self != NULL, FALSE);

  return self->volume_notify_seen;
}

/* ---- stream SETUP + RECORD ---- */
static void
on_record (gpointer u, int status, GHashTable *h, const guint8 *b, gsize l)
{
  ApSession *self = u;

  (void) h;
  (void) b;
  (void) l;
  g_debug ("ApSession: RECORD -> %d", status);

  if (self->stopping)
    return;
  if (status != 200)
    {
      fail (self, "RECORD failed");
      return;
    }

  /* Open the ChaCha20-Poly1305 mirror data channel. */
  self->transport = ap_mirror_transport_new (self->host, self->data_port, self->scid,
                                             AP_MIRROR_ENC_CHACHA_DATASTREAM,
                                             self->shared_secret, self->shared_secret_len);
  ap_mirror_transport_set_error_cb (self->transport, on_transport_error, self);
  ap_mirror_transport_set_resolution (self->transport, self->width, self->height);
  ap_mirror_transport_connect (self->transport);

  /* Wire the realtime audio channel to the receiver's returned ports. Audio is
   * additive: a failure here leaves the video mirror running. */
  if (self->audio_transport && self->audio_data_port)
    {
      if (!ap_audio_transport_set_remote (self->audio_transport,
                                          self->audio_data_port,
                                          self->audio_control_port))
        g_debug ("ApSession: audio transport setup failed; continuing video-only");
      else
        g_debug ("ApSession: audio streaming (dataPort=%u, controlPort=%u)",
                 self->audio_data_port, self->audio_control_port);
    }

  self->feedback_id = g_timeout_add (1000, send_feedback, self);

  self->state = AP_SESSION_STREAMING;
  g_debug ("ApSession: streaming (dataPort=%u, scid=%" G_GUINT64_FORMAT ")",
           self->data_port, self->scid);

  /* A volume the user set while we were still connecting was held back
   * (SET_PARAMETER is only meaningful after RECORD); send it now. Otherwise ask
   * the receiver for its own volume, which also tells whether it takes ours. */
  if (self->volume_pending)
    {
      self->volume_pending = FALSE;
      do_send_volume (self);
    }
  else
    probe_volume (self);

  if (self->ready_cb)
    self->ready_cb (self->user_data);
}

static void
on_stream_setup (gpointer u, int status, GHashTable *h, const guint8 *body, gsize len)
{
  ApSession *self = u;
  plist_t d = NULL;
  guint64 data_port = 0;
  guint64 audio_data_port = 0, audio_control_port = 0;
  GHashTable *rh;

  if (self->stopping)
    return;

  (void) h;
  if (status != 200)
    {
      fail (self, "stream SETUP failed");
      return;
    }

  if (ap_plist_from_bin (&d, body, len) == 0 && d)
    {
      plist_t streams = ap_plist_dict_item (d, "streams");
      guint32 n = ap_plist_array_size (streams);

      /* Match the returned ports by stream type: 96 = audio (data + control),
       * anything else = the type-110 video data channel. */
      for (guint32 i = 0; i < n; i++)
        {
          plist_t si = ap_plist_array_item (streams, i);
          guint64 type = 0, dp = 0, cp = 0;
          ap_plist_dict_get_uint (si, "type", &type);
          ap_plist_dict_get_uint (si, "dataPort", &dp);
          ap_plist_dict_get_uint (si, "controlPort", &cp);
          if (type == 96)
            {
              audio_data_port = dp;
              audio_control_port = cp;
            }
          else if (dp)
            data_port = dp;
        }
      /* Single-stream replies may omit `type`; fall back to streams[0].dataPort. */
      if (!data_port && n > 0)
        ap_plist_dict_get_uint (ap_plist_array_item (streams, 0), "dataPort", &data_port);
      plist_free (d);
    }
  if (!data_port)
    {
      fail (self, "stream SETUP returned no dataPort");
      return;
    }

  self->data_port = (guint16) data_port;
  self->audio_data_port = (guint16) audio_data_port;
  self->audio_control_port = (guint16) audio_control_port;

  /* The data channel opens once RECORD succeeds. */
  rh = ua_headers ();
  ap_rtsp_client_request (self->rtsp, "RECORD", ap_rtsp_client_get_url (self->rtsp),
                          rh, NULL, NULL, 0, on_record, self);
  g_hash_table_unref (rh);
}

static void
do_stream_setup (ApSession *self)
{
  plist_t root = plist_new_dict ();
  plist_t streams = plist_new_array ();
  plist_t s = plist_new_dict ();
  uint8_t *bin = NULL;
  size_t bl = 0;
  GHashTable *h;

  /* Video stream (type 110): the H.264 screen mirror over the TCP data channel. */
  ap_plist_dict_add_uint (s, "type", 110);   /* screen */
  ap_plist_dict_add_uint (s, "streamConnectionID", self->scid);
  plist_array_append_item (streams, s);

  /* Realtime audio stream (type 96): 44100 PCM wrapped in the uncompressed-ALAC
   * frame, ChaCha20-Poly1305 keyed by shk = shared_secret[0:32]. Bind the audio
   * transport first so its control port can be advertised. */
  self->audio_transport = ap_audio_transport_new (self->host, self->shared_secret,
                                                  self->shared_secret_len,
                                                  ap_av_latency_samples ());
  if (self->audio_transport)
    {
      plist_t a = plist_new_dict ();

      ap_plist_dict_add_uint (a, "type", 96);
      ap_plist_dict_add_uint (a, "audioFormat", 0x40000);   /* ALAC 44100/16/2 */
      ap_plist_dict_add_string (a, "audioMode", "default");
      ap_plist_dict_add_uint (a, "ct", 2);                  /* ALAC */
      ap_plist_dict_add_uint (a, "spf", 352);
      ap_plist_dict_add_uint (a, "sr", 44100);
      ap_plist_dict_add_data (a, "shk", self->shared_secret, 32);
      ap_plist_dict_add_uint (a, "controlPort",
                              ap_audio_transport_get_control_port (self->audio_transport));
      /* The reference sender's constants, which receivers demonstrably accept:
       * [250 ms, 2 s]. The playout latency actually used is the SYNC packets'
       * (the shared A/V budget), whose 250-2000 ms clamp keeps it inside this
       * declared envelope — so the untested wire surface stays untouched. */
      ap_plist_dict_add_uint (a, "latencyMin", 11025);
      ap_plist_dict_add_uint (a, "latencyMax", 88200);
      ap_plist_dict_add_bool (a, "isMedia", 1);
      ap_plist_dict_add_bool (a, "supportsDynamicStreamID", 0);
      ap_plist_dict_add_uint (a, "streamConnectionID", self->scid);
      plist_array_append_item (streams, a);
    }

  plist_dict_set_item (root, "streams", streams);

  ap_plist_to_bin (&bin, &bl, root);
  plist_free (root);

  h = ua_headers ();
  ap_rtsp_client_request (self->rtsp, "SETUP", ap_rtsp_client_get_url (self->rtsp),
                          h, "application/x-apple-binary-plist", bin, bl, on_stream_setup, self);
  g_hash_table_unref (h);
  free (bin);
}

/* ---- session SETUP ---- */

/* The receiver reports its own volume as an RTSP-style `volume: <dB>` parameter,
 * the same scale the sender sets (-30 quietest, 0 loudest, <= -144 muted). This
 * is the receiver->sender direction of that same parameter — the plausible way a
 * remote-initiated volume change reaches us. If the receiver turns out to phrase
 * it differently, the full event dump below shows exactly how, and this is where
 * to adjust. @body is one decrypted event message. Returns TRUE if it carried a
 * volume. */
static gboolean
event_extract_volume (ApSession *self, const gchar *body, gsize len)
{
  gdouble db, level;
  gboolean muted;

  if (!parse_volume_param (body, len, &db))
    return FALSE;

  /* Inverse of do_send_volume: level = (dB + 30) / 30, and a very negative dB is
   * the mute sentinel rather than a real level. */
  muted = (db <= -144.0);
  level = muted ? self->volume_level : CLAMP ((db + 30.0) / 30.0, 0.0, 1.0);

  if (!self->volume_notify_seen)
    {
      self->volume_notify_seen = TRUE;
      g_debug ("ApSession: receiver reports its own volume over the event channel");
    }

  g_debug ("ApSession: receiver volume event: %.1f dB -> level=%.3f muted=%d",
           db, level, muted);

  self->volume_level = level;
  self->volume_muted = muted;

  /* The sink turns this into the notify capability + moves GNOME's slider. */
  if (self->volume_cb)
    self->volume_cb (self->volume_ud, level, muted);

  return TRUE;
}

/* Log one decrypted event and pull anything useful out of it. The event channel
 * carries RTSP-framed messages (updateInfo, remote commands, and — the point of
 * decrypting it — possibly the receiver's own volume). Printable-ise for the log
 * so a binary plist body does not corrupt the journal. */
static void
process_event_message (ApSession *self, const gchar *msg, gsize len)
{
  g_autofree gchar *printable = g_strndup (msg, MIN (len, 400));

  for (gsize i = 0; i < strlen (printable); i++)
    if (!g_ascii_isprint (printable[i]) && printable[i] != '\n' && printable[i] != '\r')
      printable[i] = '.';

  g_debug ("ApSession: event (%zu bytes decrypted):\n%s%s",
           len, printable, len > 400 ? "\n…" : "");

  event_extract_volume (self, msg, len);
}

/* Plaintext of one event message we are willing to wait for. */
#define AP_EVENT_MAX_MESSAGE (64 * 1024)

/* The event channel speaks the same ChaCha20-Poly1305 block framing as the
 * control channel; feed accumulated ciphertext through the Events-read cipher,
 * then split the plaintext into whole RTSP messages on the blank-line boundary.
 * FALSE once the channel is beyond use: undecryptable, or a message without end.
 */
static gboolean
event_feed (ApSession *self, const guint8 *raw, gsize n)
{
  uint8_t *plain = NULL;
  gsize plain_len = 0;
  gssize consumed;
  char *sep;

  if (!self->event_cipher)
    return TRUE;

  g_byte_array_append (self->event_cipher_in, raw, n);
  consumed = ap_cipher_decrypt (self->event_cipher,
                                self->event_cipher_in->data,
                                self->event_cipher_in->len,
                                &plain, &plain_len);
  if (consumed < 0)
    {
      /* Wrong keys/framing, or the channel is not encrypted at all. Show a
       * sample of the raw bytes so the two are distinguishable when tested: a
       * plaintext "RTSP/1.0"/"POST" line means the framing assumption is wrong,
       * random bytes mean the keys/nonce are. */
      g_autofree gchar *sample = g_strndup ((const gchar *) self->event_cipher_in->data,
                                            MIN (self->event_cipher_in->len, 64));

      for (gsize i = 0; i < strlen (sample); i++)
        if (!g_ascii_isprint (sample[i]))
          sample[i] = '.';
      g_debug ("ApSession: event channel decrypt failed; raw head: %s", sample);
      return FALSE;
    }
  if (plain && plain_len)
    g_string_append_len (self->event_plain, (const gchar *) plain, plain_len);
  free (plain);
  if (consumed > 0)
    g_byte_array_remove_range (self->event_cipher_in, 0, consumed);

  /* Dispatch each complete RTSP message (terminated by a blank line). A body
   * after the headers is included with its message; a receiver that sends a
   * Content-Length body split across the boundary is rare and still logged (the
   * next blank line flushes it), which is enough to reveal the wire format. */
  while ((sep = g_strstr_len (self->event_plain->str, self->event_plain->len, "\r\n\r\n")))
    {
      gsize msg_len = (sep - self->event_plain->str) + 4;

      process_event_message (self, self->event_plain->str, msg_len);
      g_string_erase (self->event_plain, 0, msg_len);
    }
  return self->event_plain->len <= AP_EVENT_MAX_MESSAGE;
}

typedef struct
{
  ApSession *self;   /* holds a session ref across the async read */
  guint8     buf[2048];
} EventRead;

static void
event_read_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
  EventRead *er = user_data;
  ApSession *self = er->self;
  gssize n = g_input_stream_read_finish (G_INPUT_STREAM (source), res, NULL);

  if (n > 0 && !self->stopping && self->event_conn)
    {
      if (event_feed (self, er->buf, (gsize) n))
        {
          g_input_stream_read_async (G_INPUT_STREAM (source), er->buf, sizeof (er->buf),
                                     G_PRIORITY_DEFAULT, self->event_cancellable, event_read_cb, er);
          return;
        }

      /* Only the receiver's volume reports go with it. */
      g_debug ("ApSession: closing the unusable event channel");
      g_io_stream_close (G_IO_STREAM (self->event_conn), NULL, NULL);
      g_clear_object (&self->event_conn);
    }

  session_unref (self);
  g_free (er);
}
static void
event_connected_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
  ApSession *self = user_data;
  GError *e = NULL;

  GSocketConnection *conn = g_socket_client_connect_to_host_finish (G_SOCKET_CLIENT (source), res, &e);

  if (!conn && !g_error_matches (e, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    g_debug ("ApSession: event channel connect failed: %s", e ? e->message : "?");
  g_clear_error (&e);

  /* Connected after the session stopped: nothing may read from it any more. */
  if (conn && self->stopping)
    {
      g_io_stream_close (G_IO_STREAM (conn), NULL, NULL);
      g_clear_object (&conn);
    }
  self->event_conn = conn;

  if (self->event_conn)
    {
      EventRead *er = g_new0 (EventRead, 1);

      /* Same ecdh ikm as the control channel, Events-* labels, its own nonce
       * sequence (a fresh cipher counts from 0). Built here because the event
       * channel opens only after pair-verify has populated the secret. */
      if (!self->event_cipher && self->shared_secret_len)
        {
          self->event_cipher = ap_cipher_new (self->shared_secret,
                                              self->shared_secret_len,
                                              AP_EVENTS_SALT, AP_EVENTS_ENC_INFO,
                                              AP_EVENTS_SALT, AP_EVENTS_DEC_INFO);
          self->event_cipher_in = g_byte_array_new ();
          self->event_plain = g_string_new (NULL);
        }

      er->self = self;
      g_atomic_ref_count_inc (&self->refcount);   /* released when the read loop ends */
      g_input_stream_read_async (g_io_stream_get_input_stream (G_IO_STREAM (self->event_conn)),
                                 er->buf, sizeof (er->buf),
                                 G_PRIORITY_DEFAULT, self->event_cancellable, event_read_cb, er);
    }
  session_unref (self);
  g_object_unref (source);
}

/* The event channel is opened but otherwise idle; do it asynchronously so a slow
 * receiver never blocks the main loop mid-session. */
static void
connect_event_channel (ApSession *self, guint16 port)
{
  GSocketClient *c = g_socket_client_new ();

  g_atomic_ref_count_inc (&self->refcount);
  g_socket_client_connect_to_host_async (c, self->host, port, self->event_cancellable,
                                         event_connected_cb, self);
}

static void
on_session_setup (gpointer u, int status, GHashTable *h, const guint8 *body, gsize len)
{
  ApSession *self = u;
  plist_t d = NULL;
  guint64 event_port = 0;

  if (self->stopping)
    return;

  (void) h;
  if (status != 200)
    {
      fail (self, "session SETUP failed");
      return;
    }

  if (ap_plist_from_bin (&d, body, len) == 0 && d)
    {
      ap_plist_dict_get_uint (d, "eventPort", &event_port);
      plist_free (d);
    }
  if (event_port)
    connect_event_channel (self, (guint16) event_port);

  do_stream_setup (self);
}

static void
start_session_setup (ApSession *self)
{
  gchar uuid[40];
  plist_t root = plist_new_dict ();
  uint8_t *bin = NULL;
  size_t bl = 0;
  GHashTable *h;

  self->state = AP_SESSION_SETUP;

  g_snprintf (uuid, sizeof (uuid), "%08X-1234-5678-9ABC-DEF012345678", g_random_int ());
  ap_plist_dict_add_string (root, "deviceID", self->device_id);
  ap_plist_dict_add_string (root, "sessionUUID", uuid);

  if (start_timing_responder (self))
    {
      ap_plist_dict_add_string (root, "timingProtocol", "NTP");
      ap_plist_dict_add_uint (root, "timingPort", self->timing_port);
    }
  else
    ap_plist_dict_add_string (root, "timingProtocol", "None");

  ap_plist_dict_add_string (root, "model", "GNOME-NetworkDisplays");
  ap_plist_dict_add_string (root, "name", "GND");
  ap_plist_dict_add_bool (root, "isScreenMirroringSession", 1);

  ap_plist_to_bin (&bin, &bl, root);
  plist_free (root);

  h = ua_headers ();
  ap_rtsp_client_request (self->rtsp, "SETUP", ap_rtsp_client_get_url (self->rtsp),
                          h, "application/x-apple-binary-plist", bin, bl, on_session_setup, self);
  g_hash_table_unref (h);
  free (bin);
}

/* ---- pairing ---- */
static void
on_pair_done (gpointer u, gboolean ok, const guint8 *ss, gsize ssl, const gchar *err)
{
  ApSession *self = u;

  if (self->stopping)
    return;

  if (!ok)
    {
      fail (self, err ? err : "pairing failed");
      return;
    }

  self->shared_secret_len = MIN (ssl, sizeof (self->shared_secret));
  memcpy (self->shared_secret, ss, self->shared_secret_len);

  /* First-time full pairing: export the identity so the caller can persist it
   * and reconnect without a code next time. */
  if (!self->have_identity && self->paired_cb)
    {
      ApPairIdentity id;
      ap_pairing_export_identity (self->pairing, &id);
      self->paired_cb (self->user_data, &id);
    }

  /* Install the control-channel AEAD cipher; subsequent requests are encrypted. */
  ap_rtsp_client_set_cipher (self->rtsp,
                             ap_cipher_new (ss, ssl,
                                            AP_CONTROL_SALT, AP_CONTROL_ENC_INFO,
                                            AP_CONTROL_SALT, AP_CONTROL_DEC_INFO));

  start_session_setup (self);
}

static void
start_pairing (ApSession *self)
{
  /* Guard: reached from both the GET /info reply and its fallback timeout;
   * whichever runs first starts pairing, the other is a no-op. */
  if (self->pairing != NULL)
    return;

  g_clear_handle_id (&self->info_timeout_id, g_source_remove);

  self->pairing = ap_pairing_new (self->rtsp);

  if (self->have_identity)
    {
      self->state = AP_SESSION_PAIRING;
      ap_pairing_start_verify (self->pairing, &self->identity, on_pair_done, self);
      return;
    }

  /* Persistent pairing whose code the receiver shows on screen: runs
   * /pair-pin-start and holds after M2 until provide_pin() supplies the code. */
  self->state = AP_SESSION_PAIR_WAIT_PIN;
  ap_pairing_start (self->pairing, on_pair_done, self);
  if (self->pin_cb)
    self->pin_cb (self->user_data);
}

/* GET /info reply: the receiver's display canvas, used only to pick the
 * Automatic resolution. Best-effort — pairing proceeds on EVERY outcome (200,
 * 404, empty, parse failure), so this cannot disturb the verified pairing
 * sequence. It runs on the still-plaintext channel before any pair request, so
 * it cannot touch the PIN/SRP context. */
static gboolean
on_info_timeout (gpointer u)
{
  ApSession *self = u;

  self->info_timeout_id = 0;
  g_debug ("ApSession: GET /info did not reply; pairing without a display size");
  start_pairing (self);   /* no-op if a reply already started pairing */

  return G_SOURCE_REMOVE;
}

static void
on_info (gpointer u, int status, GHashTable *h, const guint8 *body, gsize len)
{
  ApSession *self = u;
  plist_t d = NULL;

  if (self->stopping)
    return;

  (void) h;

  /* The fallback timeout already advanced to pairing: ignore a late reply
   * rather than apply a resolution mid-flight. */
  if (self->pairing != NULL)
    return;

  if (status == 200 && body && len && ap_plist_from_bin (&d, body, len) == 0 && d)
    {
      plist_t d0 = ap_plist_array_item (ap_plist_dict_item (d, "displays"), 0);

      if (d0)
        {
          guint64 w = 0, hgt = 0;

          /* Prefer actual pixels, fall back to logical points. The panel refresh
           * rate is deliberately ignored (it is not a mirror-fps limit). */
          ap_plist_dict_get_uint (d0, "widthPixels", &w);
          ap_plist_dict_get_uint (d0, "heightPixels", &hgt);
          if (!w || !hgt)
            {
              ap_plist_dict_get_uint (d0, "width", &w);
              ap_plist_dict_get_uint (d0, "height", &hgt);
            }
          if (w && hgt && self->display_cb)
            self->display_cb (self->display_ud, (guint) w, (guint) hgt, 0.0);
        }

      /* Surface the receiver's self-reported audio latencies. Observational for
       * now: the realtime (type-96) entry's outputLatencyMicros is exactly the
       * post-SYNC speaker-chain delay a negative GND_AP_AV_SKEW_MS would
       * compensate, but whether receivers pre-compensate it themselves cannot be
       * assumed — log it, calibrate against it, only then automate. */
      {
        plist_t lats = ap_plist_dict_item (d, "audioLatencies");
        guint32 n = ap_plist_array_size (lats);

        for (guint32 i = 0; i < n; i++)
          {
            plist_t e = ap_plist_array_item (lats, i);
            guint64 type = 0, in_us = 0, out_us = 0;

            ap_plist_dict_get_uint (e, "type", &type);
            ap_plist_dict_get_uint (e, "inputLatencyMicros", &in_us);
            ap_plist_dict_get_uint (e, "outputLatencyMicros", &out_us);
            g_debug ("ApSession: receiver audioLatencies[%u]: type=%" G_GUINT64_FORMAT
                     " inputLatency=%" G_GUINT64_FORMAT "us outputLatency=%" G_GUINT64_FORMAT "us",
                     i, type, in_us, out_us);
          }
      }
    }
  if (d)
    plist_free (d);

  start_pairing (self);
}

static void
on_rtsp_connected (gpointer u)
{
  ApSession *self = u;
  GHashTable *h;

  if (self->stopping)
    return;

  h = ua_headers ();

  /* Ask the receiver for its display size first (plaintext, before pairing);
   * on_info then starts pairing regardless of the result. A receiver that never
   * replies must not stall pairing, so a fallback timer starts it anyway. */
  ap_rtsp_client_request (self->rtsp, "GET", "/info", h, NULL, NULL, 0, on_info, self);
  g_hash_table_unref (h);

  self->info_timeout_id = g_timeout_add_seconds (3, on_info_timeout, self);
}

static void
on_rtsp_error (gpointer u, const gchar *message)
{
  fail (u, message ? message : "RTSP error");
}

/* ---- public API ---- */
ApSession *
ap_session_new (const gchar *host, guint16 port)
{
  ApSession *self = g_new0 (ApSession, 1);

  g_atomic_ref_count_init (&self->refcount);
  self->context = g_main_context_ref_thread_default ();
  self->event_cancellable = g_cancellable_new ();
  self->host = g_strdup (host);
  self->port = port;
  self->state = AP_SESSION_INIT;
  self->width = 1920;
  self->height = 1080;
  self->feedback_id = 0;
  self->volume_level = 1.0;

  /* A positive 63-bit streamConnectionID: the receiver formats it as an unsigned
   * decimal in the mirror key salt, so keeping the sign bit clear makes our
   * G_GUINT64_FORMAT and its %llu agree. */
  self->scid = (((guint64) g_random_int () << 32) | g_random_int ())
               & G_GUINT64_CONSTANT (0x7FFFFFFFFFFFFFFF);

  g_snprintf (self->device_id, sizeof (self->device_id), "%02X:%02X:%02X:%02X:%02X:%02X",
              g_random_int_range (0, 256), g_random_int_range (0, 256),
              g_random_int_range (0, 256), g_random_int_range (0, 256),
              g_random_int_range (0, 256), g_random_int_range (0, 256));

  return self;
}

void
ap_session_set_callbacks (ApSession          *self,
                          ApSessionReadyFunc  ready,
                          ApSessionErrorFunc  error,
                          ApSessionPinFunc    pin_required,
                          ApSessionPairedFunc paired,
                          gpointer            user_data)
{
  self->ready_cb = ready;
  self->error_cb = error;
  self->pin_cb = pin_required;
  self->paired_cb = paired;
  self->user_data = user_data;
}

void
ap_session_set_keyframe_cb (ApSession            *self,
                            ApSessionKeyframeFunc cb,
                            gpointer              user_data)
{
  g_return_if_fail (self != NULL);

  self->keyframe_cb = cb;
  self->keyframe_ud = user_data;
}

void
ap_session_set_display_cb (ApSession           *self,
                           ApSessionDisplayFunc display,
                           gpointer             user_data)
{
  self->display_cb = display;
  self->display_ud = user_data;
}

void
ap_session_set_resolution (ApSession *self, guint16 width, guint16 height)
{
  if (width)
    self->width = width;
  if (height)
    self->height = height;
  /* A live change: the next codec-data frame carries the new size. */
  if (self->transport)
    ap_mirror_transport_set_resolution (self->transport, self->width, self->height);
}

void
ap_session_set_identity (ApSession *self, const ApPairIdentity *identity)
{
  if (identity && identity->valid)
    {
      self->identity = *identity;
      self->have_identity = TRUE;
    }
  else
    self->have_identity = FALSE;
}

void
ap_session_start (ApSession *self)
{
  self->state = AP_SESSION_CONNECTING;
  self->rtsp = ap_rtsp_client_new (self->host, self->port);
  ap_rtsp_client_set_callbacks (self->rtsp, on_rtsp_connected, on_rtsp_error, self);
  ap_rtsp_client_connect (self->rtsp);
}

void
ap_session_provide_pin (ApSession *self, const gchar *pin)
{
  if (!self->pairing || !pin)
    return;
  self->state = AP_SESSION_PAIRING;
  ap_pairing_provide_pin (self->pairing, pin);
}

ApSessionState
ap_session_get_state (ApSession *self)
{
  return self->state;
}

gboolean
ap_session_is_ready (ApSession *self)
{
  return self->transport && ap_mirror_transport_is_ready (self->transport);
}

/* Final teardown, once the creator and every in-flight AU/event job have let go. */
static void
session_teardown (ApSession *self)
{
  if (self->transport)
    ap_mirror_transport_free (self->transport);
  if (self->audio_transport)
    ap_audio_transport_free (self->audio_transport);
  if (self->pairing)
    ap_pairing_free (self->pairing);
  if (self->rtsp)
    ap_rtsp_client_free (self->rtsp);
  g_clear_object (&self->event_conn);
  g_clear_object (&self->event_cancellable);
  g_clear_pointer (&self->context, g_main_context_unref);
  g_clear_pointer (&self->event_cipher, ap_cipher_free);
  g_clear_pointer (&self->event_cipher_in, g_byte_array_unref);
  if (self->event_plain)
    g_string_free (self->event_plain, TRUE);
  self->event_plain = NULL;

  explicit_bzero (self->shared_secret, sizeof (self->shared_secret));
  explicit_bzero (&self->identity, sizeof (self->identity));
  g_free (self->host);
  g_free (self);
}

static gboolean
session_teardown_cb (gpointer data)
{
  session_teardown (data);
  return G_SOURCE_REMOVE;
}

static void
session_unref (ApSession *self)
{
  /* A streaming thread can hold the last reference: tear down on the context
   * the session's sources and sockets belong to (inline when already there). */
  if (g_atomic_ref_count_dec (&self->refcount))
    g_main_context_invoke_full (self->context, G_PRIORITY_DEFAULT,
                                session_teardown_cb, self, NULL);
}

ApSession *
ap_session_ref (ApSession *self)
{
  g_atomic_ref_count_inc (&self->refcount);
  return self;
}

void
ap_session_unref (ApSession *self)
{
  session_unref (self);
}

void
ap_session_free (ApSession *self)
{
  if (!self)
    return;

  /* Stop the session now: nothing calls back into the creator any more, and the
   * event channel's read loop ends. The RTSP client, pairing and transports go
   * with the last reference (a queued frame job), as this may run inside one of
   * their own callbacks. */
  self->stopping = TRUE;
  self->ready_cb = NULL;
  self->error_cb = NULL;
  self->pin_cb = NULL;
  self->paired_cb = NULL;
  self->keyframe_cb = NULL;
  self->display_cb = NULL;
  self->volume_caps_cb = NULL;
  self->volume_cb = NULL;

  if (self->feedback_id)
    {
      g_source_remove (self->feedback_id);
      self->feedback_id = 0;
    }
  g_clear_handle_id (&self->info_timeout_id, g_source_remove);
  if (self->timing_source)
    {
      g_source_destroy (self->timing_source);
      g_clear_pointer (&self->timing_source, g_source_unref);
    }
  g_clear_object (&self->timing_sock);

  g_cancellable_cancel (self->event_cancellable);
  if (self->event_conn)
    g_io_stream_close (G_IO_STREAM (self->event_conn), NULL, NULL);
  g_clear_object (&self->event_conn);

  session_unref (self);   /* drop the creator's reference */
}
