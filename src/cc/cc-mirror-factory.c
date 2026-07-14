/* cc-mirror-factory.c
 *
 * Cast Streaming ("mirroring") media sender. Two GStreamer pipelines (video
 * H.264 or VP8, whichever the receiver chose from our OFFER; audio Opus —
 * separated like ApMediaFactory so an audio capture fault cannot tear the
 * mirror down) tapped by appsinks. Each encoded frame
 * is AES-128-CTR encrypted, Cast-RTP packetized and sent as UDP datagrams to
 * the receiver port negotiated in the webrtc ANSWER.
 *
 * The same socket also carries the RTCP loop (cc-cast-rtcp): periodic Sender Reports out, and the receiver's compound
 * feedback in — checkpoint (drops the retransmit buffer), NACKs
 * (retransmits), PLI (forces a key frame). All feedback is logged verbosely
 * with a "CcCastRtcp:" prefix as the primary live diagnostic.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "gnome-network-displays-config.h"
#include "cc-mirror-factory.h"
#include "cc-cast-crypto.h"
#include "cc-cast-rtcp.h"
#include "cc-cast-rtp.h"
#include "cc-common.h"
#include "cc-webrtc.h"
#include "../nd-media-encoders.h"

#include <gio/gio.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>
#include <sys/socket.h> /* SOL_SOCKET, SO_SNDBUF */

/* Per-stream RTP sender state. The hot path runs on the pipeline's streaming
 * thread (video and audio run in separate pipelines, hence separate threads);
 * since Phase 4 the main context reads/updates parts of it too (Sender-Report
 * timer, RTCP feedback watch). Everything marked "lock" below is shared and
 * only touched with the per-stream mutex held; critical sections stay tiny
 * (counter updates, buffer append/prune/lookup, per-frame packetize). */
typedef struct
{
  CcWebrtcStream params;             /* ssrc/keys/payload type/timebase copy */
  guint32        pts_none_step;      /* nominal frame duration in RTP ticks */
  /* The send counters are touched by the streaming thread (per-frame sends)
   * and by the main context (NACK retransmissions, Sender Reports), so they
   * are only ever read/written atomically. */
  gint         consecutive_send_failures;   /* atomic: real send faults in a row */
  gint         send_failure_reported;       /* atomic: end-stream emitted (video only) */
  gint         backpressure_drops;          /* atomic: datagrams dropped on EAGAIN */
  gboolean     logged_first_frame;          /* streaming thread only */
  GstClockTime base_pts;                    /* streaming thread only: first frame's
                                             * PTS, subtracted to strip encoder PTS
                                             * offsets (e.g. vah264enc's huge fixed
                                             * one) off the RTP clock */
  GstClockTime media_offset_ns;             /* streaming thread only: this stream's
                                             * start on the shared session media
                                             * timeline, added back so BOTH streams'
                                             * RTP clocks share one origin (see the
                                             * anchor comment in send_frame) */

  /* Monotonic time of the last datagram that left the socket; what decides
   * whether a run of send faults is a dead session (see cc_mirror_send_packet).
   * It has a lock of its own because the send path is entered with the stream
   * lock already held (cc_mirror_factory_retransmit), and GLib has no 64-bit
   * atomic to read it with instead. */
  GMutex   send_time_lock;           /* init once (factory init) */
  gint64   last_send_success_us;       /* send_time_lock */

  GMutex   lock;                     /* init once (factory init), reused across sessions */
  gboolean active;                   /* lock: stream negotiated this session */
  guint32  next_frame_id;            /* lock: monotonic from 0; low 8 bits on wire */
  guint16  rtp_seq;                  /* lock: per-packet counter incl. retransmits */
  guint32  last_rtp_timestamp;       /* lock: last frame's RTP timestamp */
  gint64   last_frame_mono_us;       /* lock: monotonic send time of it; 0 = none yet */
  guint32  send_packet_count;        /* lock: RTP packets sent incl. retransmits */
  guint32  send_octet_count;         /* lock: RTP payload bytes (headers excluded) */
  GQueue   sent_frames;              /* lock: CcMirrorSentFrame*, ascending frame_id */
  gint64   last_checkpoint;          /* lock: expanded receiver checkpoint;
                                      * -1 = no feedback yet. Monotonic: the
                                      * anchor for 8-bit wire-id expansion AND
                                      * the unacked-span send limit */
  gint64   span_drop_logged_us;      /* lock: last unacked-span drop warning */
  gboolean need_key_after_drop;      /* lock: video only — a frame was dropped
                                      * by the span limit, so the delta chain
                                      * is broken until the next key frame */
} CcMirrorStream;

/* One sent frame kept for RTCP NACK retransmission until the receiver's
 * checkpoint passes it (or the buffer overflows). */
typedef struct
{
  guint32    frame_id;
  GPtrArray *packets;      /* CcRtpPacket*, owned */
  gint64     last_retx_us; /* whole-frame rate limit: duplicated RTCP NACK sets
                            * arrive in bursts and every copy used to be
                            * serviced */
  gint64 *pkt_retx_us;     /* per-packet stamps (packets->len entries): a
                            * bitvector NACK expands into several packets of
                            * ONE frame in one feedback, and those siblings
                            * must not starve each other */
} CcMirrorSentFrame;

/* How long video sends may keep failing before the session is declared dead.
 * Measured in time, not datagrams: at ~450 datagrams/s a burst of failures says
 * nothing about how long the path has been down (a single key frame is 50-115
 * datagrams, so a datagram count trips within a fraction of a second), while a
 * transient hard fault — `firewalld --reload`, a route flap — clears well
 * inside this window. A full send buffer (EAGAIN) is backpressure, not a fault,
 * and does not count at all (see cc_mirror_send_packet()). Audio send failures
 * never end the session. */
#define CC_MIRROR_SEND_FAILURE_TIMEOUT_US (3 * G_USEC_PER_SEC)

/* Send buffer for the shared UDP socket. The default (net.core.wmem_default,
 * ~200 kB) is easily outrun by a VP8 key frame plus the burst of NACK
 * retransmissions the receiver asks for at session start, and every datagram
 * that does not fit is dropped on the floor. The kernel clamps the request to
 * net.core.wmem_max, so the effective size is read back and logged. */
#define CC_MIRROR_UDP_SNDBUF_BYTES (1024 * 1024)

/* Backpressure drops are expected in bursts; log the first one and then only
 * every Nth, so a busy link cannot flood the log. */
#define CC_MIRROR_BACKPRESSURE_LOG_INTERVAL 100

/* Sender Report cadence (~every 500 ms). */
#define CC_MIRROR_SR_INTERVAL_MS 500

/* A receiver that has sent RTCP feedback and then falls silent this long is
 * gone (it may have been switched off). Without the cast channel, which can be
 * lost mid-session, nothing else would notice. */
#define CC_MIRROR_FEEDBACK_TIMEOUT_US (10 * G_USEC_PER_SEC)

/* Retransmit-buffer bound per stream, in frames (openscreen constants.h
 * kMaxUnackedFrames: the 8-bit wire frame id cannot address more anyway). */
#define CC_MIRROR_RETRANSMIT_MAX_FRAMES 120

/* At most one PLI-forced key frame per 500 ms. */
#define CC_MIRROR_FORCE_KEY_FRAME_MIN_INTERVAL_US G_GINT64_CONSTANT (500000)

/* Video encoder target bitrate (matches the OFFER's maxBitRate); 8 Mbit sized
 * for the 1080p default. */
#define CC_MIRROR_VIDEO_BITRATE 8000000

struct _CcMirrorFactory
{
  GObject     parent_instance;

  GstElement *video_pipeline;
  /* Realtime audio runs in its own pipeline so a capture-source fault cannot
   * fail the video pipeline's state changes (same rationale as the AirPlay protocol
   * mirror factory). */
  GstElement *audio_pipeline;
  gboolean    bus_watched;

  /* One shared UDP socket; every packet of both streams goes to the single
   * negotiated receiver address:port, and the receiver's RTCP feedback comes
   * back on it. */
  GSocket        *udp_socket;
  GSocketAddress *remote_addr;

  CcMirrorStream  video;
  CcMirrorStream  audio;

  /* RTCP loop (Phase 4), both on the main context. */
  guint    sr_timer_id;          /* periodic Sender Reports */
  GSource *rtcp_source;          /* G_IO_IN feedback watch on udp_socket */
  gint64   last_feedback_us;     /* last receiver feedback; 0 = none yet */

  /* Queued fatal end-stream emission, if any (see
   * cc_mirror_factory_defer_end_stream); torn down with the session so it
   * cannot fire against the next one. */
  guint end_stream_source_id;

  /* PLI -> forced key frame plumbing. */
  GstElement *video_appsink;     /* ref held; target for upstream force-key-unit */
  guint       force_key_unit_count;
  gint64      last_force_key_unit_us;

  /* NTP anchor for Sender Reports (openscreen NtpTimeConverter): the wall
   * clock is sampled once per session and advanced with the monotonic clock,
   * so a wall-clock step cannot break the receiver's lip-sync mapping. */
  gint64 ntp_since_unix_epoch_s;
  gint64 ntp_mono_start_us;

  /* Sink-side kill switch (e.g. opusenc missing): never build the audio
   * pipeline, mirror video-only. */
  gboolean audio_disabled;

  /* Receiver's advertised display (ANSWER display.dimensions; 0 = absent) and
   * the manual override from set_resolution (0 = automatic). Together they pick
   * the raw-video capsfilter's send resolution (default 1080p, clamped to the
   * display). See cc_mirror_factory_send_resolution. */
  guint   display_width;
  guint   display_height;
  gdouble display_framerate;
  guint   requested_width;
  guint   requested_height;
  gdouble requested_framerate;

  /* The manual override snapshotted at OFFER-build time and used for this
   * session's send, so a set_resolution change between the OFFER and the ANSWER
   * cannot make the send diverge from what the OFFER advertised (which would
   * drop the session). A later change applies on the next connect, matching the
   * deferred-while-streaming rule. Set by cc_mirror_factory_get_offer_envelope,
   * cleared by cc_mirror_factory_stop. */
  gboolean session_frozen;
  guint    frozen_req_width;
  guint    frozen_req_height;
  gdouble  frozen_req_framerate;

  /* A single-mode OFFER pins the send to that mode: the receiver's display,
   * learned only from the ANSWER, must not change it. */
  gboolean frozen_single_mode;
  guint    frozen_send_width;
  guint    frozen_send_height;
  gint     frozen_send_framerate;

  gboolean running;
};

G_DEFINE_TYPE (CcMirrorFactory, cc_mirror_factory, G_TYPE_OBJECT)

enum {
  SIGNAL_CREATE_SOURCE,
  SIGNAL_CREATE_AUDIO_SOURCE,
  SIGNAL_STREAM_STARTED,
  SIGNAL_END_STREAM,
  NR_SIGNALS,
};

static guint signals[NR_SIGNALS];

static void cc_mirror_factory_force_key_frame (CcMirrorFactory *self);

/* --- small pure helpers (kept separate so the conversion logic is testable
 * without a pipeline) --- */

/* Media timestamp -> 32-bit RTP timestamp in the stream's timebase
 * (video 1/90000, audio 1/48000). Truncation to 32 bits is the normal RTP
 * wrap. A buffer without a PTS advances @fallback (the previous frame's
 * timestamp) by @fallback_step, one nominal frame duration, so timestamps
 * keep progressing rather than repeating or jumping to 0. */
static guint32
cc_mirror_rtp_timestamp (GstClockTime pts,
                         gint         timebase,
                         guint32      fallback,
                         guint32      fallback_step)
{
  if (!GST_CLOCK_TIME_IS_VALID (pts))
    return fallback + fallback_step;

  return (guint32) gst_util_uint64_scale (pts, (guint64) timebase, GST_SECOND);
}

/* openscreen convention: a key frame references itself, everything else
 * references its predecessor. Only the low 8 bits go on the wire. */
static guint8
cc_mirror_ref_frame_id (guint32 frame_id, gboolean is_key_frame)
{
  return (guint8) (is_key_frame ? frame_id : frame_id - 1);
}

static const gchar *
cc_mirror_stream_name (const CcMirrorStream *stream)
{
  return stream->params.is_video ? "video" : "audio";
}

/* --- retransmit buffer bookkeeping (all callers hold the stream lock) --- */

static void
cc_mirror_sent_frame_free (gpointer data)
{
  CcMirrorSentFrame *frame = data;

  g_ptr_array_unref (frame->packets);
  g_free (frame->pkt_retx_us);
  g_free (frame);
}

static void
cc_mirror_stream_drop_sent_frames (CcMirrorStream *stream)
{
  CcMirrorSentFrame *frame;

  while ((frame = g_queue_pop_head (&stream->sent_frames)) != NULL)
    cc_mirror_sent_frame_free (frame);
}

/* --- deferred end-stream emission ---
 *
 * Send failures are detected on a pipeline's streaming thread, but end-stream
 * handlers tear down sink/UI state, so the emission must happen on the main
 * context (where the bus callbacks already run). */

typedef struct
{
  CcMirrorFactory *factory; /* strong ref */
  GError          *error;   /* owned */
} CcMirrorEndStream;

static gboolean
cc_mirror_factory_deferred_end_stream_cb (gpointer user_data)
{
  CcMirrorEndStream *deferred = user_data;

  /* Cleared before the emission: an end-stream handler stops the factory,
   * which would otherwise try to remove this very source while it dispatches. */
  deferred->factory->end_stream_source_id = 0;

  g_signal_emit (deferred->factory, signals[SIGNAL_END_STREAM], 0, deferred->error);

  return G_SOURCE_REMOVE;
}

static void
cc_mirror_end_stream_free (gpointer user_data)
{
  CcMirrorEndStream *deferred = user_data;

  g_error_free (deferred->error);
  g_object_unref (deferred->factory);
  g_free (deferred);
}

/* Emit end-stream(@error) from the main context; safe to call from any
 * thread. Takes ownership of @error.
 *
 * The emission is *always* deferred to a later main-context iteration, never
 * run inline. g_main_context_invoke_full() would call it synchronously when
 * the caller already owns the context, and the send path does reach here from
 * the main context — cc_mirror_factory_retransmit() sends with the stream lock
 * held, while the end-stream handler tears the session down and takes that
 * same (non-recursive) lock in cc_mirror_stream_shutdown(). An idle source
 * keeps the emission out of any lock the sender happens to hold.
 *
 * The source id is kept so stop() can drop a still-queued emission: a session
 * torn down for another reason must not have a stale fatal error land on the
 * next one. Only one emission is ever queued per session (the send path and
 * the liveness check guard with video.send_failure_reported). */
static void
cc_mirror_factory_defer_end_stream (CcMirrorFactory *self, GError *error)
{
  CcMirrorEndStream *deferred = g_new0 (CcMirrorEndStream, 1);
  GSource *source;

  deferred->factory = g_object_ref (self);
  deferred->error = error;

  source = g_idle_source_new ();
  g_source_set_priority (source, G_PRIORITY_DEFAULT);
  g_source_set_callback (source,
                         cc_mirror_factory_deferred_end_stream_cb,
                         deferred,
                         cc_mirror_end_stream_free);
  self->end_stream_source_id = g_source_attach (source, NULL); /* NULL: the default main context */
  g_source_unref (source);
}

/* --- the one send site (streaming threads and the main context) --- */

/* Both are entered from the send path, which may already hold the stream lock
 * (cc_mirror_factory_retransmit), hence the separate small lock. */
static void
cc_mirror_stream_note_send_success (CcMirrorStream *stream)
{
  g_mutex_lock (&stream->send_time_lock);
  stream->last_send_success_us = g_get_monotonic_time ();
  g_mutex_unlock (&stream->send_time_lock);
}

/* Microseconds since the last datagram of @stream left the socket. */
static gint64
cc_mirror_stream_send_downtime_us (CcMirrorStream *stream)
{
  gint64 last;

  g_mutex_lock (&stream->send_time_lock);
  last = stream->last_send_success_us;
  g_mutex_unlock (&stream->send_time_lock);

  return g_get_monotonic_time () - last;
}

/* Send one datagram of @stream — an RTP packet, a retransmission or a Sender
 * Report — to the receiver. Returns TRUE if it left the socket.
 *
 * The socket is non-blocking, so a momentarily full send buffer surfaces as
 * G_IO_ERROR_WOULD_BLOCK (EAGAIN). That is backpressure, not a fault: a VP8
 * key frame is a burst of a hundred-odd datagrams and the receiver's opening
 * NACK storm adds more, so the buffer can fill even on a healthy link. The
 * datagram is dropped (the receiver NACKs it and we retransmit it), the failure
 * counter is left alone, and — a drop being no kind of success — the
 * send-success timestamp is not touched either.
 *
 * Any other error (ENETUNREACH, a firewall's EPERM, ...) is a real fault: it is
 * counted and warned about once per burst. The session is only declared dead
 * once nothing has left the socket for CC_MIRROR_SEND_FAILURE_TIMEOUT_US, so a
 * hard fault that clears (a firewalld reload, say) costs frames rather than the
 * session. Audio is best-effort and never session-fatal. */
static gboolean
cc_mirror_send_packet (CcMirrorFactory *self,
                       CcMirrorStream  *stream,
                       const guint8    *data,
                       gsize            len)
{
  g_autoptr(GError) error = NULL;
  gint failures;

  /* stop() closes the socket only after both pipelines reached NULL (which
   * joins the streaming threads) and the RTCP sources are gone. */
  if (self->udp_socket == NULL)
    return FALSE;

  if (g_socket_send_to (self->udp_socket,
                        self->remote_addr,
                        (const gchar *) data,
                        len,
                        NULL,
                        &error) >= 0)
    {
      g_atomic_int_set (&stream->consecutive_send_failures, 0);
      cc_mirror_stream_note_send_success (stream);
      return TRUE;
    }

  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK))
    {
      gint drops = g_atomic_int_add (&stream->backpressure_drops, 1) + 1;

      if (drops == 1 || drops % CC_MIRROR_BACKPRESSURE_LOG_INTERVAL == 0)
        g_debug ("CcMirrorFactory: Dropped %d %s packet(s) to socket backpressure "
                 "(send buffer full); the receiver will NACK them",
                 drops, cc_mirror_stream_name (stream));

      return FALSE;
    }

  failures = g_atomic_int_add (&stream->consecutive_send_failures, 1) + 1;

  /* UDP send faults repeat per packet; warn when a burst starts, then keep
   * streaming (transient faults such as a firewall reload clear on their
   * own). */
  if (failures == 1)
    g_warning ("CcMirrorFactory: UDP send failed on the %s stream: %s",
               cc_mirror_stream_name (stream),
               error ? error->message : "unknown error");

  /* A receiver that has been unreachable for CC_MIRROR_SEND_FAILURE_TIMEOUT_US
  * means the session is dead. This can run on a streaming thread, so the
  * emission is deferred to the main context (where the end-stream handlers
  * expect to run). Audio failures are best-effort: they never get this far. */
  if (stream->params.is_video)
    {
      gint64 downtime_us = cc_mirror_stream_send_downtime_us (stream);

      if (downtime_us >= CC_MIRROR_SEND_FAILURE_TIMEOUT_US &&
          g_atomic_int_compare_and_exchange (&stream->send_failure_reported, FALSE, TRUE))
        {
          GError *fatal = g_error_new (CC_ERROR, CC_ERROR_MESSAGE_SEND_FAILED,
                                       "Mirror video UDP send has been failing for %.1f s "
                                       "(%d datagrams in a row): %s",
                                       downtime_us / (gdouble) G_USEC_PER_SEC,
                                       failures,
                                       error ? error->message : "unknown error");

          g_warning ("CcMirrorFactory: %s", fatal->message);
          cc_mirror_factory_defer_end_stream (self, fatal);
        }
    }

  return FALSE;
}

/* --- the per-encoded-frame hot path (streaming threads) --- */

/* Capture instant of a just-pulled sample, in the g_get_monotonic_time() µs
 * domain (the same one the Sender-Report NTP mapping uses). The appsink emits
 * post-encode, so back-date "now" by the buffer's age in the pipeline clock
 * (now running-time minus the buffer's running-time) to recover capture time.
 * Anchoring the SR to capture time (not send time) is what lets the receiver
 * line audio and video up. Falls back to "now" without a usable PTS/clock. */
static gint64
cc_sample_capture_mono_us (GstAppSink *appsink, GstSample *sample)
{
  gint64 now = g_get_monotonic_time ();
  GstBuffer *buf = gst_sample_get_buffer (sample);
  GstClockTime pts = buf ? GST_BUFFER_PTS (buf) : GST_CLOCK_TIME_NONE;
  GstSegment *seg;

  g_autoptr(GstClock) clock = NULL;
  GstClockTime base, now_rt, buf_rt;
  GstClockTimeDiff age;

  if (!GST_CLOCK_TIME_IS_VALID (pts))
    return now;

  clock = gst_element_get_clock (GST_ELEMENT (appsink));
  if (!clock)
    return now;

  seg = gst_sample_get_segment (sample);
  buf_rt = seg ? gst_segment_to_running_time (seg, GST_FORMAT_TIME, pts) : pts;
  if (!GST_CLOCK_TIME_IS_VALID (buf_rt))
    return now;

  base = gst_element_get_base_time (GST_ELEMENT (appsink));
  now_rt = gst_clock_get_time (clock) - base;
  age = (GstClockTimeDiff) now_rt - (GstClockTimeDiff) buf_rt;

  /* A non-positive or implausible age means the clock/base-time is not what we
   * assume (e.g. base-time unset, so "age" is the whole clock reading). Fall
   * back to send time rather than anchoring the Sender Report to a wildly
   * back-dated instant, which would strand playout instead of merely skewing it. */
  if (age <= 0 || age > 5 * GST_SECOND)
    return now;

  return now - age / GST_USECOND;   /* ns age -> µs */
}

static void
cc_mirror_factory_send_frame (CcMirrorFactory *self,
                              CcMirrorStream  *stream,
                              GstSample       *sample,
                              gboolean         is_video,
                              gint64           capture_mono_us)
{
  GstBuffer *buffer;
  GstMapInfo map;

  g_autoptr(GPtrArray) packets = NULL;
  g_autofree guint8 *encrypted = NULL;
  gsize enc_len = 0;
  guint32 frame_id;
  guint32 rtp_ts;
  GstClockTime buffer_pts_normalised;
  gboolean is_key;
  guint8 ref_id;
  guint sent_packets = 0;
  gsize sent_octets = 0;

  /* stop() closes the socket only after both pipelines reached NULL (which
   * joins the streaming threads), so a non-NULL socket here stays valid for
   * the whole send loop. */
  if (self->udp_socket == NULL)
    return;

  buffer = gst_sample_get_buffer (sample);
  if (buffer == NULL)
    return;

  if (!gst_buffer_map (buffer, &map, GST_MAP_READ))
    {
      g_warning ("CcMirrorFactory: Failed to map an encoded %s buffer",
                 is_video ? "video" : "audio");
      return;
    }

  /* Every Opus packet is independently decodable; VP8 inter frames carry the
   * delta-unit flag. */
  is_key = is_video ? !GST_BUFFER_FLAG_IS_SET (buffer, GST_BUFFER_FLAG_DELTA_UNIT) : TRUE;

  /* Put this buffer on the shared session media timeline. Subtracting the
   * stream's first PTS strips encoder PTS offsets (vah264enc stamps a huge
   * fixed one; sent raw the receiver buffers video forever and shows black) —
   * but zero alone is NOT a shared origin: the receiver compares the two
   * streams' RTP timelines directly, and audio may start only when the user
   * routes desktop audio to our sink, seconds into the session (a PipeWire
   * null-sink monitor produces nothing until then). A late stream rebased to 0
   * sits permanently behind the other, and the receiver freezes the picture
   * waiting for it to catch up. So each stream is anchored where it actually
   * started on the session clock: normalized = (pts - base_pts) + its capture
   * offset from the session epoch. Audio also RE-anchors after a capture gap —
   * a starved monitor's clock does not advance, so resumed buffers would
   * otherwise continue the old media time, seconds in the past. */
  {
    GstClockTime pts = GST_BUFFER_PTS (buffer);

    if (GST_CLOCK_TIME_IS_VALID (pts))
      {
        gboolean anchor = !GST_CLOCK_TIME_IS_VALID (stream->base_pts);

        if (!anchor && !is_video && stream->last_frame_mono_us > 0 &&
            capture_mono_us - stream->last_frame_mono_us > G_USEC_PER_SEC)
          anchor = TRUE;

        if (anchor)
          {
            gint64 offset_us = MAX (capture_mono_us - self->ntp_mono_start_us, 0);

            stream->base_pts = pts;
            stream->media_offset_ns = (GstClockTime) offset_us * 1000;
            g_debug ("CcMirrorFactory: %s media timeline anchored at +%" G_GINT64_FORMAT " ms",
                     is_video ? "video" : "audio", offset_us / 1000);
          }
        else if (pts < stream->base_pts)
          stream->base_pts = pts;

        buffer_pts_normalised = pts - stream->base_pts + stream->media_offset_ns;
      }
    else
      buffer_pts_normalised = GST_CLOCK_TIME_NONE;
  }

  /* The timestamp pair (last_rtp_timestamp, last_frame_mono_us) is what the
   * Sender-Report timer extrapolates "now" from, so both move together. */
  g_mutex_lock (&stream->lock);
  frame_id = stream->next_frame_id;

  /* Unacked-span limit (openscreen kMaxUnackedFrames): never let the sent-but
   * unacknowledged span exceed the retransmit buffer. This guarantees every
   * unacked frame stays retransmittable (a NACK can arrive seconds late) AND
   * keeps all in-flight wire ids inside one unambiguous 8-bit window — past
   * that window the checkpoint decode aliases by 256 and the sender services
   * the wrong frames (seen live: audio silent for the whole session). Frames
   * dropped here were unplayable anyway: the receiver has not consumed 1.2 s
   * (audio) of backlog, and it NACKs or checkpoints its way forward first. */
  {
    gint64 span_base = stream->last_checkpoint; /* -1 until the first feedback */
    gboolean drop = FALSE;

    if ((gint64) frame_id - span_base > CC_MIRROR_RETRANSMIT_MAX_FRAMES)
      {
        gint64 now_us = g_get_monotonic_time ();

        if (now_us - stream->span_drop_logged_us > 2 * G_USEC_PER_SEC)
          {
            stream->span_drop_logged_us = now_us;
            g_warning ("CcMirrorFactory: %s receiver has not acknowledged %u frames; "
                       "pausing sends until it catches up (checkpoint=%" G_GINT64_FORMAT ")",
                       is_video ? "video" : "audio",
                       CC_MIRROR_RETRANSMIT_MAX_FRAMES, span_base);
          }
        drop = TRUE;
        if (is_video)
          stream->need_key_after_drop = TRUE;
      }
    else if (is_video && stream->need_key_after_drop)
      {
        /* A dropped video frame broke the encoder's delta-reference chain: the
         * next frame id is reused by a LATER encoded frame, so the receiver
         * would silently decode deltas against a picture it never saw. Keep
         * dropping until a key frame re-anchors the chain. Opus needs none of
         * this — every audio frame is independently decodable. */
        if (is_key)
          stream->need_key_after_drop = FALSE;
        else
          drop = TRUE;
      }

    if (drop)
      {
        gboolean want_key = is_video;

        g_mutex_unlock (&stream->lock);
        gst_buffer_unmap (buffer, &map);
        /* Rate-limited internally; harmless to ask again on every drop. */
        if (want_key)
          cc_mirror_factory_force_key_frame (self);
        return;
      }
  }

  rtp_ts = cc_mirror_rtp_timestamp (buffer_pts_normalised,
                                    stream->params.rtp_timebase,
                                    stream->last_rtp_timestamp,
                                    stream->pts_none_step);
  stream->last_rtp_timestamp = rtp_ts;
  /* Anchor the SR NTP<->RTP mapping to the frame's CAPTURE time, not this
   * post-encode send time — send-time would fold each stream's differing
   * encode/queue latency into the mapping and desync them. Derive it from the
   * same session media time the RTP timestamp was scaled from, so both streams'
   * SR mappings lie on the IDENTICAL line (this also sidesteps the appsink
   * back-dating fallback that vah264enc's PTS offset trips). */
  stream->last_frame_mono_us =
    GST_CLOCK_TIME_IS_VALID (buffer_pts_normalised) ?
    self->ntp_mono_start_us + (gint64) (buffer_pts_normalised / 1000) :
    capture_mono_us;
  g_mutex_unlock (&stream->lock);

  ref_id = cc_mirror_ref_frame_id (frame_id, is_key);

  encrypted = cc_cast_crypto_encrypt_frame (stream->params.aes_key,
                                            stream->params.aes_iv_mask,
                                            frame_id,
                                            map.data,
                                            map.size,
                                            &enc_len);
  gst_buffer_unmap (buffer, &map);

  /* rtp_seq is also consumed by RTCP NACK retransmissions on the main
   * context, so the packetize (which post-increments it per packet) runs
   * under the lock. */
  g_mutex_lock (&stream->lock);
  packets = cc_cast_rtp_packetize (stream->params.ssrc,
                                   (guint8) stream->params.rtp_payload_type,
                                   &stream->rtp_seq,
                                   frame_id,
                                   rtp_ts,
                                   is_key,
                                   ref_id,
                                   encrypted,
                                   enc_len);
  g_mutex_unlock (&stream->lock);
  if (packets == NULL)
    {
      g_warning ("CcMirrorFactory: %s frame %u too large to packetize (%" G_GSIZE_FORMAT " bytes)",
                 is_video ? "Video" : "Audio", frame_id, enc_len);
      return;
    }

  for (guint i = 0; i < packets->len; i++)
    {
      CcRtpPacket *pkt = g_ptr_array_index (packets, i);

      /* Backpressure drops and real faults are classified in one place; a
       * dropped packet is simply not counted as sent (the receiver NACKs it
       * and cc_mirror_factory_retransmit() sends it again from the buffer
       * this frame is about to enter). */
      if (cc_mirror_send_packet (self, stream, pkt->data, pkt->len))
        {
          sent_packets++;
          /* RFC 3550 octet count: payload bytes only, headers excluded
           * (openscreen approximates identically). */
          sent_octets += pkt->len - CC_CAST_RTP_BASE_HEADER_SIZE;
        }
    }

  if (!stream->logged_first_frame)
    {
      stream->logged_first_frame = TRUE;
      g_debug ("CcMirrorFactory: First %s frame sent: frame_id=%u rtp_ts=%u key=%d "
               "%" G_GSIZE_FORMAT " bytes in %u packets",
               is_video ? "video" : "audio",
               frame_id, rtp_ts, is_key, enc_len, packets->len);
    }

  /* Counters feed the Sender Reports; the frame's packets move into the
   * retransmit buffer for RTCP NACK service until the receiver's checkpoint
   * passes them (bounded to CC_MIRROR_RETRANSMIT_MAX_FRAMES). */
  g_mutex_lock (&stream->lock);
  stream->send_packet_count += sent_packets;
  stream->send_octet_count += (guint32) sent_octets;
  stream->next_frame_id++;
  {
    CcMirrorSentFrame *sent = g_new (CcMirrorSentFrame, 1);

    sent->frame_id = frame_id;
    sent->packets = g_steal_pointer (&packets);
    sent->last_retx_us = 0;
    sent->pkt_retx_us = g_new0 (gint64, sent->packets->len);
    g_queue_push_tail (&stream->sent_frames, sent);
    while (stream->sent_frames.length > CC_MIRROR_RETRANSMIT_MAX_FRAMES)
      cc_mirror_sent_frame_free (g_queue_pop_head (&stream->sent_frames));
  }
  g_mutex_unlock (&stream->lock);
}

/* appsink handed us an encoded VP8 frame (streaming thread). */
static GstFlowReturn
on_new_video_sample (GstAppSink *appsink, gpointer user_data)
{
  CcMirrorFactory *self = user_data;

  g_autoptr(GstSample) sample = gst_app_sink_pull_sample (appsink);

  if (sample == NULL)
    return GST_FLOW_OK;

  cc_mirror_factory_send_frame (self, &self->video, sample, TRUE,
                                cc_sample_capture_mono_us (appsink, sample));
  return GST_FLOW_OK;
}

/* appsink handed us an encoded Opus packet (audio streaming thread). */
static GstFlowReturn
on_new_audio_sample (GstAppSink *appsink, gpointer user_data)
{
  CcMirrorFactory *self = user_data;

  g_autoptr(GstSample) sample = gst_app_sink_pull_sample (appsink);

  if (sample == NULL)
    return GST_FLOW_OK;

  cc_mirror_factory_send_frame (self, &self->audio, sample, FALSE,
                                cc_sample_capture_mono_us (appsink, sample));
  return GST_FLOW_OK;
}

/* --- RTCP loop (Phase 4): Sender Reports out, receiver feedback in ---
 *
 * Both directions run on the main context: a ~500 ms Sender-Report timer and
 * a G_IO_IN watch on the shared UDP socket. stop() removes them before the
 * pipelines and the socket, so neither can fire against torn-down state.
 * Everything the receiver reports is g_debug()-logged with a "CcCastRtcp:"
 * prefix — it is the primary black-screen diagnostic. */

/* Route an RTCP feedback packet to the stream it is about: the feedback
 * carries OUR sender ssrc ("SSRC of Sender") for the stream it concerns. */
static CcMirrorStream *
cc_mirror_factory_stream_for_ssrc (CcMirrorFactory *self, guint32 sender_ssrc)
{
  if (self->video.active && self->video.params.ssrc == sender_ssrc)
    return &self->video;
  if (self->audio.active && self->audio.params.ssrc == sender_ssrc)
    return &self->audio;
  return NULL;
}

static void
cc_mirror_factory_send_sender_report (CcMirrorFactory *self,
                                      CcMirrorStream  *stream,
                                      gint64           mono_now_us)
{
  g_autofree guint8 *sr = NULL;
  gsize sr_len = 0;
  guint64 ntp;
  guint32 rtp_now, packet_count, octet_count, last_rtp;
  gint64 last_frame_mono_us;

  g_mutex_lock (&stream->lock);
  last_frame_mono_us = stream->last_frame_mono_us;
  last_rtp = stream->last_rtp_timestamp;
  packet_count = stream->send_packet_count;
  octet_count = stream->send_octet_count;
  g_mutex_unlock (&stream->lock);

  /* No frame sent yet: there is no NTP<->RTP correspondence to report, and
  * openscreen equally skips the report (GetRtcpPacketForImmediateSend). */
  if (last_frame_mono_us == 0)
    return;

  /* The SR maps "now" onto both timelines: extrapolate the RTP timestamp
  * from the last sent frame at the stream timebase, exactly like openscreen
  * (sender_impl.cc translates the pending report's rtp_timestamp to the
  * RTCP send time). The streaming thread may have stamped a frame after
  * this timer sampled mono_now_us, so clamp the elapsed time at zero. */
  rtp_now = last_rtp
            + (guint32) gst_util_uint64_scale (MAX (mono_now_us - last_frame_mono_us, 0),
                                               stream->params.rtp_timebase,
                                               G_USEC_PER_SEC);
  ntp = cc_cast_rtcp_ntp_timestamp (self->ntp_since_unix_epoch_s,
                                    mono_now_us - self->ntp_mono_start_us);

  sr = cc_cast_rtcp_build_sender_report (stream->params.ssrc,
                                         cc_cast_rtcp_ntp_seconds (ntp),
                                         cc_cast_rtcp_ntp_fraction (ntp),
                                         rtp_now,
                                         packet_count,
                                         octet_count,
                                         &sr_len);

  /* A Sender Report is disposable: if it is dropped (a full send buffer, most
   * likely mid key frame) the next one is only 500 ms away, so it goes through
   * the common send site like everything else and needs no handling of its
   * own. */
  if (!cc_mirror_send_packet (self, stream, sr, sr_len))
    g_debug ("CcCastRtcp: Failed to send the %s Sender Report",
             cc_mirror_stream_name (stream));
  else
    g_debug ("CcCastRtcp: Sent %s Sender Report: ssrc=%u ntp=%u.%08x rtp=%u packets=%u octets=%u",
             cc_mirror_stream_name (stream), stream->params.ssrc,
             cc_cast_rtcp_ntp_seconds (ntp), cc_cast_rtcp_ntp_fraction (ntp),
             rtp_now, packet_count, octet_count);
}

static gboolean
cc_mirror_factory_sr_timer_cb (gpointer user_data)
{
  CcMirrorFactory *self = user_data;
  gint64 mono_now_us = g_get_monotonic_time ();

  if (self->udp_socket == NULL)
    return G_SOURCE_CONTINUE;

  /* One end-stream per session, shared with the send-failure path. */
  if (self->last_feedback_us != 0 &&
      mono_now_us - self->last_feedback_us > CC_MIRROR_FEEDBACK_TIMEOUT_US &&
      g_atomic_int_compare_and_exchange (&self->video.send_failure_reported, FALSE, TRUE))
    {
      GError *fatal = g_error_new (CC_ERROR, CC_ERROR_APP_COMMUNICATION_FAILED,
                                   "The receiver stopped responding");

      g_warning ("CcMirrorFactory: %s", fatal->message);
      cc_mirror_factory_defer_end_stream (self, fatal);
      return G_SOURCE_CONTINUE;
    }

  if (self->video.active)
    cc_mirror_factory_send_sender_report (self, &self->video, mono_now_us);
  if (self->audio.active)
    cc_mirror_factory_send_sender_report (self, &self->audio, mono_now_us);

  return G_SOURCE_CONTINUE;
}

/* PLI: the receiver hit an unrecoverable decode error and needs a key frame.
 * Ask the video encoder for one via an upstream GstForceKeyUnit event
 * (GstVideoEncoder handles it), rate-limited — the receiver repeats the PLI
 * until the key frame arrives, and every forced key frame is expensive. */
static void
cc_mirror_factory_force_key_frame (CcMirrorFactory *self)
{
  gint64 now = g_get_monotonic_time ();
  GstEvent *event;

  if (now - self->last_force_key_unit_us < CC_MIRROR_FORCE_KEY_FRAME_MIN_INTERVAL_US)
    {
      g_debug ("CcCastRtcp: PLI within the rate limit; a forced key frame is already underway");
      return;
    }

  if (self->video_appsink == NULL)
    return;

  self->last_force_key_unit_us = now;
  self->force_key_unit_count++;

  event = gst_video_event_new_upstream_force_key_unit (GST_CLOCK_TIME_NONE,
                                                       TRUE, /* all-headers */
                                                       self->force_key_unit_count);
  if (gst_element_send_event (self->video_appsink, event))
    g_debug ("CcCastRtcp: PLI -> forced a video key frame (count=%u)",
             self->force_key_unit_count);
  else
    g_warning ("CcCastRtcp: PLI key-frame request was not handled upstream");
}

static gint
cc_mirror_sent_frame_find_cb (gconstpointer a, gconstpointer b)
{
  const CcMirrorSentFrame *frame = a;
  const guint32 *frame_id = b;

  return frame->frame_id == *frame_id ? 0 : 1;
}

/* Service one NACK: re-send the stored packet(s) of @frame_id
 * (CC_CAST_RTCP_ALL_PACKETS_LOST = the whole frame). Runs on the main
 * context; the stream lock is held across lookup + sends so the streaming
 * thread's capacity pruning cannot free a packet mid-send (a frame is at most
 * a handful of MTU datagrams, so the section stays short). */
static void
cc_mirror_factory_retransmit (CcMirrorFactory *self,
                              CcMirrorStream  *stream,
                              gint64           frame_id,
                              guint16          packet_id)
{
  const gchar *name = cc_mirror_stream_name (stream);
  guint32 short_id = (guint32) frame_id;
  CcMirrorSentFrame *frame;
  GList *link;
  guint first, last;

  g_mutex_lock (&stream->lock);

  link = g_queue_find_custom (&stream->sent_frames, &short_id,
                              cc_mirror_sent_frame_find_cb);
  if (link == NULL)
    {
      g_mutex_unlock (&stream->lock);
      g_debug ("CcCastRtcp: NACKed %s frame %" G_GINT64_FORMAT " is no longer buffered; cannot retransmit",
               name, frame_id);
      return;
    }
  frame = link->data;

  /* Receivers duplicate NACK sets across nested feedback packets (dozens of
   * copies at session start); servicing every copy amplified one loss into a
   * >1000-datagram burst that slams the receiver right when it is most
   * fragile. One retransmission per target per interval is plenty — a
   * still-missing packet is simply NACKed again. Whole-frame requests are
   * gated per frame; single-packet requests per packet (a bitvector NACK
   * expands into several packets of ONE frame in one feedback, and those are
   * distinct losses, not duplicates), with a recent whole-frame retransmit
   * covering them all. */
#define CC_MIRROR_RETRANSMIT_MIN_INTERVAL_US (100 * G_GINT64_CONSTANT (1000))
  {
    gint64 now_us = g_get_monotonic_time ();
    gint64 stamp = frame->last_retx_us;

    if (packet_id != CC_CAST_RTCP_ALL_PACKETS_LOST &&
        packet_id < frame->packets->len)
      stamp = MAX (stamp, frame->pkt_retx_us[packet_id]);

    if (stamp != 0 && now_us - stamp < CC_MIRROR_RETRANSMIT_MIN_INTERVAL_US)
      {
        g_mutex_unlock (&stream->lock);
        return;
      }

    if (packet_id == CC_CAST_RTCP_ALL_PACKETS_LOST)
      frame->last_retx_us = now_us;
    else if (packet_id < frame->packets->len)
      frame->pkt_retx_us[packet_id] = now_us;
  }

  if (packet_id == CC_CAST_RTCP_ALL_PACKETS_LOST)
    {
      first = 0;
      last = frame->packets->len - 1;
    }
  else if (packet_id < frame->packets->len)
    first = last = packet_id;
  else
    {
      guint num_packets = frame->packets->len;

      g_mutex_unlock (&stream->lock);
      g_debug ("CcCastRtcp: NACKed %s frame %" G_GINT64_FORMAT " packet %u is out of range (frame has %u packets)",
               name, frame_id, packet_id, num_packets);
      return;
    }

  for (guint i = first; i <= last; i++)
    {
      CcRtpPacket *pkt = g_ptr_array_index (frame->packets, i);
      /* Like openscreen's packetizer, a retransmission carries a fresh RTP
       * sequence number: the receiver reassembles by frame/packet id and the
       * sequence numbers only feed its loss statistics. */
      guint16 seq = stream->rtp_seq++;

      pkt->data[2] = (guint8) (seq >> 8);
      pkt->data[3] = (guint8) seq;

      /* Same send site as the hot path: a retransmission lost to backpressure
       * is dropped (the receiver NACKs it again), a real fault is counted. */
      if (!cc_mirror_send_packet (self, stream, pkt->data, pkt->len))
        g_debug ("CcCastRtcp: Retransmit of %s frame %" G_GINT64_FORMAT " packet %u failed",
                 name, frame_id, i);
      else
        {
          stream->send_packet_count++;
          stream->send_octet_count += (guint32) (pkt->len - CC_CAST_RTP_BASE_HEADER_SIZE);
          g_debug ("CcCastRtcp: Retransmitted %s frame %" G_GINT64_FORMAT " packet %u/%u (seq=%u, %" G_GSIZE_FORMAT " bytes)",
                   name, frame_id, i, frame->packets->len - 1, seq, pkt->len);
        }
    }

  g_mutex_unlock (&stream->lock);
}

/* Act on one stream's 'CAST' feedback: advance the checkpoint (dropping
 * acknowledged frames from the retransmit buffer), then retransmit the
 * NACKed packets. Wire frame ids are 8-bit; expand them against the last
 * frame id this sender actually sent (openscreen ExpandedValueBase). */
static void
cc_mirror_factory_handle_stream_feedback (CcMirrorFactory          *self,
                                          CcMirrorStream           *stream,
                                          const CcCastRtcpFeedback *fb)
{
  const gchar *name = cc_mirror_stream_name (stream);
  gint64 last_sent, checkpoint;
  guint pruned = 0;
  guint buffered;

  g_mutex_lock (&stream->lock);
  last_sent = (gint64) stream->next_frame_id - 1;

  /* Expand the 8-bit wire checkpoint against the PREVIOUS checkpoint, not
   * last_sent: a checkpoint can only move forward, and anchoring to last_sent
   * aliases by +256 once the receiver falls a window behind (a stalled
   * receiver's frozen wire byte then decodes ever higher, the sender prunes
   * and retransmits the wrong frames, and audio never recovers — seen live).
   * A candidate beyond last_sent is impossible; treat it as a stale duplicate
   * and keep the previous checkpoint. */
  if (stream->last_checkpoint >= 0)
    {
      checkpoint = cc_cast_rtcp_expand_frame_id_gt (stream->last_checkpoint - 1,
                                                    fb->checkpoint_frame_id);
      if (checkpoint > last_sent)
        {
          g_debug ("CcCastRtcp: %s checkpoint wire %u decodes past last_sent=%" G_GINT64_FORMAT "; keeping %" G_GINT64_FORMAT,
                   name, fb->checkpoint_frame_id, last_sent, stream->last_checkpoint);
          checkpoint = stream->last_checkpoint;
        }
    }
  else
    checkpoint = cc_cast_rtcp_expand_frame_id (last_sent, fb->checkpoint_frame_id);
  stream->last_checkpoint = checkpoint;

  /* Frames up to and including the checkpoint were completely received and
   * can never be NACKed again. */
  while (!g_queue_is_empty (&stream->sent_frames))
    {
      CcMirrorSentFrame *frame = g_queue_peek_head (&stream->sent_frames);

      if ((gint64) frame->frame_id > checkpoint)
        break;
      cc_mirror_sent_frame_free (g_queue_pop_head (&stream->sent_frames));
      pruned++;
    }
  buffered = stream->sent_frames.length;
  g_mutex_unlock (&stream->lock);

  g_debug ("CcCastRtcp: %s feedback: checkpoint=%" G_GINT64_FORMAT " (wire %u) target_delay=%u ms "
           "nacks=%u acks=%u (last_sent=%" G_GINT64_FORMAT ", pruned %u, %u frames still buffered)",
           name, checkpoint, fb->checkpoint_frame_id, fb->target_delay_ms,
           fb->nacks ? fb->nacks->len : 0,
           fb->ack_offsets ? fb->ack_offsets->len : 0,
           last_sent, pruned, buffered);

  /* CST2 ACK bitvector: individual frames beyond checkpoint+1 the receiver
   * already holds. Logged for diagnosis; the checkpoint alone governs our
   * simple queue-shaped retransmit buffer. */
  if (fb->ack_offsets != NULL)
    {
      for (guint i = 0; i < fb->ack_offsets->len; i++)
        g_debug ("CcCastRtcp: %s ACK: frame %" G_GINT64_FORMAT,
                 name,
                 checkpoint + 2 + g_array_index (fb->ack_offsets, guint16, i));
    }

  if (fb->nacks != NULL)
    {
      for (guint i = 0; i < fb->nacks->len; i++)
        {
          CcCastRtcpNack nack = g_array_index (fb->nacks, CcCastRtcpNack, i);
          /* NACKed frames are always beyond the checkpoint. */
          gint64 frame_id = cc_cast_rtcp_expand_frame_id_gt (checkpoint, nack.frame_id);

          if (nack.packet_id == CC_CAST_RTCP_ALL_PACKETS_LOST)
            g_debug ("CcCastRtcp: %s NACK: frame %" G_GINT64_FORMAT " (wire %u), WHOLE frame lost",
                     name, frame_id, nack.frame_id);
          else
            g_debug ("CcCastRtcp: %s NACK: frame %" G_GINT64_FORMAT " (wire %u), packet %u",
                     name, frame_id, nack.frame_id, nack.packet_id);

          if (frame_id > last_sent)
            {
              /* Out-of-order/duplicated RTCP can NACK a frame this sender has
               * not produced yet (openscreen tolerates this the same way). */
              g_debug ("CcCastRtcp: %s NACKed frame %" G_GINT64_FORMAT " was never sent (last_sent=%" G_GINT64_FORMAT "); ignored",
                       name, frame_id, last_sent);
              continue;
            }
          cc_mirror_factory_retransmit (self, stream, frame_id, nack.packet_id);
        }
    }
}

static void
cc_mirror_factory_handle_feedback (CcMirrorFactory          *self,
                                   const CcCastRtcpFeedback *fb)
{
  if (fb->has_receiver_report)
    g_debug ("CcCastRtcp: Receiver Report from ssrc=%u (contents ignored)",
             fb->receiver_report_ssrc);

  if (fb->has_receiver_reference_time)
    g_debug ("CcCastRtcp: Receiver reference time: ntp=%u.%08x (ssrc=%u)",
             cc_cast_rtcp_ntp_seconds (fb->receiver_reference_time_ntp),
             cc_cast_rtcp_ntp_fraction (fb->receiver_reference_time_ntp),
             fb->extended_reports_ssrc);

  if (fb->has_receiver_log)
    g_debug ("CcCastRtcp: Receiver event log present (contents ignored)");

  if (fb->has_cast_feedback)
    {
      CcMirrorStream *stream =
        cc_mirror_factory_stream_for_ssrc (self, fb->cast_sender_ssrc);

      if (stream == NULL)
        g_debug ("CcCastRtcp: CAST feedback for unknown sender ssrc=%u (from receiver ssrc=%u); dropped",
                 fb->cast_sender_ssrc, fb->cast_receiver_ssrc);
      else
        {
          if (stream->params.receiver_ssrc != 0 &&
              fb->cast_receiver_ssrc != stream->params.receiver_ssrc)
            g_debug ("CcCastRtcp: %s feedback receiver ssrc %u differs from the ANSWER's %u",
                     cc_mirror_stream_name (stream), fb->cast_receiver_ssrc,
                     stream->params.receiver_ssrc);
          cc_mirror_factory_handle_stream_feedback (self, stream, fb);
        }
    }

  if (fb->picture_loss)
    {
      CcMirrorStream *stream =
        cc_mirror_factory_stream_for_ssrc (self, fb->pli_sender_ssrc);

      g_debug ("CcCastRtcp: PICTURE LOSS indicated (receiver ssrc=%u, sender ssrc=%u)",
               fb->pli_receiver_ssrc, fb->pli_sender_ssrc);

      if (stream == &self->video)
        cc_mirror_factory_force_key_frame (self);
      else if (stream == NULL)
        g_debug ("CcCastRtcp: PLI for unknown sender ssrc=%u; dropped",
                 fb->pli_sender_ssrc);
      /* A PLI naming the audio stream is meaningless; log-only above. */
    }
}

static gchar *
cc_mirror_hexdump (const guint8 *data, gsize len)
{
  GString *s = g_string_sized_new (len * 3);

  for (gsize i = 0; i < len; i++)
    g_string_append_printf (s, i ? " %02x" : "%02x", data[i]);

  return g_string_free (s, FALSE);
}

/* G_IO_IN on the shared UDP socket: the receiver's compound RTCP feedback. */
static gboolean
cc_mirror_factory_rtcp_in_cb (GSocket     *socket,
                              GIOCondition condition,
                              gpointer     user_data)
{
  CcMirrorFactory *self = user_data;

  /* Drain every queued datagram; the socket is non-blocking. */
  for (;;)
    {
      guint8 buf[1500];
      CcCastRtcpFeedback fb = { 0 };

      g_autoptr(GError) error = NULL;
      g_autoptr(GSocketAddress) from = NULL;
      gssize len;

      len = g_socket_receive_from (socket, &from, (gchar *) buf, sizeof buf,
                                   NULL, &error);
      if (len < 0)
        {
          if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK))
            g_debug ("CcCastRtcp: UDP receive failed: %s",
                     error ? error->message : "unknown error");
          break;
        }
      if (len == 0)
        continue;

      /* Feedback steers retransmissions and key frames: only the receiver's. */
      if (!G_IS_INET_SOCKET_ADDRESS (from) ||
          !g_inet_address_equal (g_inet_socket_address_get_address (G_INET_SOCKET_ADDRESS (from)),
                                 g_inet_socket_address_get_address (G_INET_SOCKET_ADDRESS (self->remote_addr))))
        {
          g_debug ("CcCastRtcp: Ignoring a datagram from another host");
          continue;
        }

      if (cc_cast_rtcp_parse_feedback (buf, (gsize) len, &fb))
        {
          self->last_feedback_us = g_get_monotonic_time ();
          cc_mirror_factory_handle_feedback (self, &fb);
        }
      else
        {
          g_autofree gchar *hex = cc_mirror_hexdump (buf, MIN ((gsize) len, 32));
          g_debug ("CcCastRtcp: Unparseable %" G_GSSIZE_FORMAT "-byte datagram from the receiver; first bytes: %s",
                   len, hex);
        }
      cc_cast_rtcp_feedback_clear (&fb);
    }

  return G_SOURCE_CONTINUE;
}

/* --- pipeline construction --- */

/* gst_element_factory_make with a NULL guard, so a missing plugin bails the
 * bin build cleanly instead of crashing in the following g_object_set. */
static GstElement *
cc_mirror_make_element (const gchar *factory_name, const gchar *name)
{
  GstElement *element = gst_element_factory_make (factory_name, name);

  if (element == NULL)
    g_warning ("CcMirrorFactory: Failed to create the \"%s\" element (missing GStreamer plugin?)",
               factory_name);

  return element;
}

/* Pick the raw-video send resolution/framerate for the sink capsfilter.
 *
 * A manual set_resolution override (requested_* != 0) wins; otherwise the
 * default is 1080p clamped to the receiver's advertised display: a display >=
 * 1080 tall gets 1920x1080, a smaller one its own dimensions, and an ANSWER
 * without a display gets 1080p. The framerate is the requested one, else 30.
 * Once a single-mode OFFER (above 1080p@30) went out, the send is pinned to
 * that mode, so we never send what the receiver did not agree to. */
static void
cc_mirror_factory_send_resolution (CcMirrorFactory *self,
                                   guint           *out_width,
                                   guint           *out_height,
                                   gint            *out_framerate)
{
  guint width, height;
  /* Use the manual override frozen at OFFER time for this session, so the send
  * matches what the OFFER advertised even if set_resolution ran in between. */
  guint req_width = self->session_frozen ? self->frozen_req_width : self->requested_width;
  guint req_height = self->session_frozen ? self->frozen_req_height : self->requested_height;
  gdouble req_framerate = self->session_frozen ? self->frozen_req_framerate : self->requested_framerate;

  if (self->session_frozen && self->frozen_single_mode)
    {
      *out_width = self->frozen_send_width;
      *out_height = self->frozen_send_height;
      *out_framerate = self->frozen_send_framerate;
      return;
    }

  if (req_width > 0 && req_height > 0)
    {
      width = req_width;
      height = req_height;
    }
  else if (self->display_width > 0 && self->display_height > 0)
    {
      if (self->display_height >= 1080)
        {
          width = 1920;
          height = 1080;
        }
      else
        {
          width = self->display_width;
          height = self->display_height;
        }
    }
  else
    {
      width = 1920;
      height = 1080;
    }

  *out_framerate = req_framerate > 0.0 ?
                   (gint) (req_framerate + 0.5) : 30;

  /* No clamp: the OFFER advertises exactly this (advertise-what-you-send, via
   * cc_mirror_factory_get_offer_envelope), so a manual override streams at its
   * real resolution and framerate. Automatic and the default already resolve to
   * <=1080p at 30 fps, so only a manual override goes higher. */
  *out_width = width;
  *out_height = height;
}

/* Target bitrate scaled to the send resolution (the OFFER's maxBitRate is the
 * 4K ceiling): ~20 Mbit at 4K, 8 at 1080p, 4 at 720p, 2.5 below. */
static gint
cc_mirror_video_bitrate_for (guint height)
{
  if (height >= 2160)
    return 20000000;
  if (height >= 1080)
    return 8000000;
  if (height >= 720)
    return 4000000;
  return 2500000;
}

/* The resolution, framerate and bitrate the OFFER must advertise so it matches
 * what we will actually send (advertise-what-you-send). At OFFER-build time the
 * ANSWER's display.dimensions is not yet known, so this yields the manual
 * override when set, else the 1080p default; the send side (send_resolution)
 * resolves to the same value once the display is known, and to the manual
 * override identically. Any out pointer may be NULL. */
void
cc_mirror_factory_get_offer_envelope (CcMirrorFactory *self,
                                      guint           *out_width,
                                      guint           *out_height,
                                      guint           *out_framerate,
                                      gint            *out_max_bitrate)
{
  guint w = 0, h = 0;
  gint fps = 0;

  g_return_if_fail (CC_IS_MIRROR_FACTORY (self));

  /* Snapshot the manual override now, at OFFER-build time, and pin the send to
   * it for the rest of this session so the two cannot diverge. */
  self->frozen_req_width = self->requested_width;
  self->frozen_req_height = self->requested_height;
  self->frozen_req_framerate = self->requested_framerate;
  self->session_frozen = TRUE;
  self->frozen_single_mode = FALSE;

  cc_mirror_factory_send_resolution (self, &w, &h, &fps);

  if (cc_webrtc_offer_is_single_mode (w, h, (guint) fps))
    {
      self->frozen_single_mode = TRUE;
      self->frozen_send_width = w;
      self->frozen_send_height = h;
      self->frozen_send_framerate = fps;
    }

  if (out_width != NULL)
    *out_width = w;
  if (out_height != NULL)
    *out_height = h;
  if (out_framerate != NULL)
    *out_framerate = (guint) fps;
  if (out_max_bitrate != NULL)
    *out_max_bitrate = cc_mirror_video_bitrate_for (h);
}

/* Build the H.264 encoder, hardware-first (vah264enc -> vaapih264enc ->
 * x264enc). No B-frames on any of them: the mirror's ref_frame_id=N-1 model
 * assumes each frame references its predecessor, and B-frames also add latency.
 * @gop bounds the key-frame interval; @bitrate is applied where the encoder
 * takes one (kbps for the va/x264 elements). Named "cc-mirror-video-encoder"
 * like the VP8 encoder so set_resolution's reconfigure finds it. Returns a
 * floating ref, or NULL if no H.264 encoder is available. */
static GstElement *
cc_mirror_make_h264_encoder (gint gop, gint bitrate)
{
  GstElement *encoder;

  if (nd_media_element_present ("vah264enc"))
    {
      NdMediaRateControl rc;

      encoder = cc_mirror_make_element ("vah264enc", "cc-mirror-video-encoder");
      if (encoder == NULL)
        return NULL;
      g_object_set (encoder,
                    "b-frames", (guint) 0,   /* no B-frames (see above) */
                    "ref-frames", (guint) 1, /* ref_frame_id = N-1 model */
                    "key-int-max", (guint) gop,
                    NULL);
      /* No Access Unit Delimiter NALs: Chrome's Cast H.264 omits them and a
       * constrained receiver decoder can reject them. vah264enc already repeats
       * SPS/PPS on every IDR, so this stream needs no h264parse (which would
       * otherwise re-insert AUDs). */
      if (g_object_class_find_property (G_OBJECT_GET_CLASS (encoder), "aud"))
        g_object_set (encoder, "aud", FALSE, NULL);
      rc = nd_media_encoder_apply_rate_control (encoder);
      if (nd_media_rate_control_uses_bitrate (rc) &&
          g_object_class_find_property (G_OBJECT_GET_CLASS (encoder), "bitrate"))
        g_object_set (encoder, "bitrate", (guint) (bitrate / 1000), NULL); /* kbps */
      return encoder;
    }

  if (nd_media_element_present ("vaapih264enc"))
    {
      encoder = cc_mirror_make_element ("vaapih264enc", "cc-mirror-video-encoder");
      if (encoder == NULL)
        return NULL;
      /* Left on CQP, the only mode every VAAPI driver implements (see the CC
       * media factory's note): do NOT apply_rate_control. max-bframes
       * defaults to 1, so 0 must be set explicitly. */
      g_object_set (encoder,
                    "max-bframes", (guint) 0,
                    "refs", (guint) 1,       /* ref_frame_id = N-1 model */
                    "keyframe-period", (guint) gop,
                    "prediction-type", 1,
                    "compliance-mode", 0,
                    NULL);
      return encoder;
    }

  if (nd_media_element_present ("x264enc"))
    {
      encoder = cc_mirror_make_element ("x264enc", "cc-mirror-video-encoder");
      if (encoder == NULL)
        return NULL;
      gst_preset_load_preset (GST_PRESET (encoder), "Zero Latency");
      gst_preset_load_preset (GST_PRESET (encoder), "Profile Main");
      /* Force bframes=0 explicitly: the presets do not reliably set it, and a
       * B-frame would break the ref_frame_id=N-1 model. */
      g_object_set (encoder,
                    "bframes", (guint) 0,
                    "tune", 0x00000004,        /* zerolatency */
                    "speed-preset", (guint) 1, /* ultrafast */
                    "key-int-max", (guint) gop,
                    "bitrate", (guint) (bitrate / 1000), /* kbps */
                    NULL);
      return encoder;
    }

  g_warning ("CcMirrorFactory: No H.264 encoder available (vah264enc/vaapih264enc/x264enc)");
  return NULL;
}

static GstBin *
cc_mirror_factory_create_video_bin (CcMirrorFactory *self)
{
  g_autoptr(GstBin) bin = NULL;
  g_autoptr(GstCaps) caps = NULL;
  /* g_autoptr (like cc-media-factory): the create-source emission ref_sinks
   * the handler's return, so the element is non-floating and gst_bin_add()
   * refs it instead of adopting our ref; drop ours on scope exit. */
  g_autoptr(GstElement) source = NULL;
  GstElement *scale, *sinkfilter, *convert, *queue_pre_encoder;
  GstElement *encoder, *parser = NULL, *codecfilter, *appsink;
  /* The receiver selected the codec in the ANSWER; the OFFER stream copied into
   * self->video carries it. */
  gboolean is_h264 = g_strcmp0 (self->video.params.codec_name, "h264") == 0;
  guint send_width, send_height;
  gint send_framerate, gop;
  gboolean success = TRUE;

  cc_mirror_factory_send_resolution (self, &send_width, &send_height, &send_framerate);
  g_message ("CcMirrorFactory: sending video %ux%u@%d (bitrate %d)",
             send_width, send_height, send_framerate,
             cc_mirror_video_bitrate_for (send_height));
  /* ~1 s GOP (as the CC media factory's H.264 path does); RTCP PLI forces extra
   * key frames on decode errors. */
  gop = send_framerate > 0 ? send_framerate : 30;

  g_signal_emit (self, signals[SIGNAL_CREATE_SOURCE], 0, &source);
  if (!source)
    return NULL;

  bin = GST_BIN (gst_bin_new ("cc-mirror-video-bin"));
  success &= gst_bin_add (bin, source);

  scale = cc_mirror_make_element ("videoscale", "cc-mirror-scale");
  if (scale == NULL)
    return NULL;
  /* Letterbox rather than stretch on aspect changes. */
  g_object_set (scale, "add-borders", TRUE, NULL);
  success &= gst_bin_add (bin, scale);

  /* Pin the raw caps to the send resolution (default 1080p, clamped to the
   * receiver's advertised display; see cc_mirror_factory_send_resolution) at
   * the OFFER's 30 fps envelope. Rewritten live by set_resolution. */
  sinkfilter = cc_mirror_make_element ("capsfilter", "cc-mirror-sinkfilter");
  if (sinkfilter == NULL)
    return NULL;
  /* Pin square pixels: with the size fixed but the pixel-aspect-ratio left
   * open, videoscale satisfies an aspect mismatch (e.g. a portrait phone
   * panel into a 16:9 stream) by going anamorphic instead of adding the
   * borders requested above — and receivers assume square pixels, so the
   * picture arrives stretched. */
  caps = gst_caps_new_simple ("video/x-raw",
                              "framerate", GST_TYPE_FRACTION, send_framerate, 1,
                              "width", G_TYPE_INT, (gint) send_width,
                              "height", G_TYPE_INT, (gint) send_height,
                              "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1,
                              NULL);
  g_object_set (sinkfilter, "caps", caps, NULL);
  g_clear_pointer (&caps, gst_caps_unref);
  success &= gst_bin_add (bin, sinkfilter);

  convert = cc_mirror_make_element ("videoconvert", "cc-mirror-videoconvert");
  if (convert == NULL)
    return NULL;
  success &= gst_bin_add (bin, convert);

  queue_pre_encoder = cc_mirror_make_element ("queue", "cc-mirror-pre-encoder-queue");
  if (queue_pre_encoder == NULL)
    return NULL;
  success &= gst_bin_add (bin, queue_pre_encoder);

  if (is_h264)
    {
      g_autofree gchar *enc_factory = NULL;

      encoder = cc_mirror_make_h264_encoder (gop, cc_mirror_video_bitrate_for (send_height));
      if (encoder == NULL)
        return NULL;
      success &= gst_bin_add (bin, encoder);

      /* vah264enc already emits SPS/PPS on every IDR, byte-stream, AU-aligned,
       * with no AUDs (aud=false), so it needs no h264parse — and skipping it
       * avoids h264parse re-inserting the AUDs Chrome's Cast H.264 omits. Other
       * encoders get h264parse config-interval=-1 to repeat SPS/PPS per IDR
       * (alignment=au keeps one buffer = one access unit, which the delta-unit
       * keyframe detection depends on). */
      enc_factory = gst_object_get_name (GST_OBJECT (gst_element_get_factory (encoder)));
      if (g_strcmp0 (enc_factory, "vah264enc") != 0)
        {
          parser = cc_mirror_make_element ("h264parse", "cc-mirror-h264parse");
          if (parser == NULL)
            return NULL;
          g_object_set (parser, "config-interval", (gint) - 1, NULL);
          success &= gst_bin_add (bin, parser);
        }

      codecfilter = cc_mirror_make_element ("capsfilter", "cc-mirror-codecfilter");
      if (codecfilter == NULL)
        return NULL;
      /* Annex-B byte-stream (NOT "avc"/AVCC — that is the muxed path and is a
       * black screen here); one access unit per buffer. Main profile, not the
       * encoder's default High: Chrome's Cast sender uses Main, and the
       * receiver's low-latency H.264 decoder renders black on High. The caps
       * request propagates upstream so the encoder produces Main. */
      caps = gst_caps_from_string ("video/x-h264,stream-format=byte-stream,alignment=au,profile=main");
    }
  else
    {
      encoder = cc_mirror_make_element ("vp8enc", "cc-mirror-video-encoder");
      if (encoder == NULL)
        return NULL;
      g_object_set (encoder,
                    "deadline", (gint64) 1, /* realtime: never miss the frame deadline */
                    "cpu-used", -6, /* WebRTC-grade speed; negative lets libvpx shed quality to hold realtime */
                    "end-usage", 1, /* Rate control mode: Constant Bit Rate (CBR) */
                    "target-bitrate", cc_mirror_video_bitrate_for (send_height), /* scaled to the send resolution */
                    "keyframe-mode", 1, /* Keyframe placement: auto (bounded below) */
                    "keyframe-max-dist", 90, /* ~3 s @ 30 fps; RTCP PLI forces extra key frames */
                    "lag-in-frames", 0, /* no lookahead: zero added latency */
                    "error-resilient", 1, /* default flag: inter frames tolerate UDP loss */
                    "auto-alt-ref", FALSE, /* alt-ref needs lag-in-frames > 0 (invisible frames) */
                    "static-threshold", 100, /* gst-recommended value for screen sharing */
                    "max-quantizer", 56, /* bound the worst-case frame quality */
                    "buffer-initial-size", 100, /* ms; comfortably inside the Cast targetDelay */
                    "buffer-optimal-size", 120, /* ms */
                    "buffer-size", 150, /* ms */
                    "resize-allowed", FALSE, /* Disable spatial resampling */
                    NULL);
      success &= gst_bin_add (bin, encoder);

      codecfilter = cc_mirror_make_element ("capsfilter", "cc-mirror-codecfilter");
      if (codecfilter == NULL)
        return NULL;
      caps = gst_caps_from_string ("video/x-vp8");
    }
  g_object_set (codecfilter, "caps", caps, NULL);
  g_clear_pointer (&caps, gst_caps_unref);
  success &= gst_bin_add (bin, codecfilter);

  appsink = cc_mirror_make_element ("appsink", "cc-mirror-video-appsink");
  if (appsink == NULL)
    return NULL;
  g_object_set (appsink,
                "emit-signals", FALSE, /* we use the callback API */
                "sync", FALSE,
                "max-buffers", (guint) 3,
                "drop", FALSE,
                NULL);
  {
    GstAppSinkCallbacks cbs = { 0 };
    cbs.new_sample = on_new_video_sample;
    gst_app_sink_set_callbacks (GST_APP_SINK (appsink), &cbs, self, NULL);
  }
  /* Kept for RTCP PLI handling: upstream force-key-unit events enter here
   * and reach the encoder. Released in stop(). */
  g_set_object (&self->video_appsink, appsink);
  success &= gst_bin_add (bin, appsink);

  /* H.264 inserts h264parse (Annex-B/config-interval) between the encoder and
   * the codec caps; VP8 links straight through. */
  if (parser != NULL)
    success &= gst_element_link_many (source, scale, sinkfilter, convert,
                                      queue_pre_encoder, encoder, parser,
                                      codecfilter, appsink, NULL);
  else
    success &= gst_element_link_many (source, scale, sinkfilter, convert,
                                      queue_pre_encoder, encoder, codecfilter,
                                      appsink, NULL);

  GST_DEBUG_BIN_TO_DOT_FILE (bin, GST_DEBUG_GRAPH_SHOW_ALL, "cc-mirror-video-bin");
  if (!success)
    {
      g_warning ("CcMirrorFactory: Failed to build the video encoding bin. "
                 "With GST_DEBUG_DUMP_DOT_DIR set the graph is dumped as "
                 "\"cc-mirror-video-bin\".");
      return NULL;
    }

  return (GstBin *) g_steal_pointer (&bin);
}

static GstBin *
cc_mirror_factory_create_audio_bin (CcMirrorFactory *self)
{
  g_autoptr(GstBin) bin = NULL;
  g_autoptr(GstCaps) caps = NULL;
  /* g_autoptr: the returned source is non-floating (see the video bin note). */
  g_autoptr(GstElement) source = NULL;
  GstElement *convert, *resample, *capsfilter, *encoder, *appsink;
  gboolean success = TRUE;

  g_signal_emit (self, signals[SIGNAL_CREATE_AUDIO_SOURCE], 0, &source);
  if (!source)
    return NULL;

  bin = GST_BIN (gst_bin_new ("cc-mirror-audio-bin"));
  success &= gst_bin_add (bin, source);

  convert = cc_mirror_make_element ("audioconvert", "cc-mirror-audioconvert");
  if (convert == NULL)
    return NULL;
  success &= gst_bin_add (bin, convert);

  resample = cc_mirror_make_element ("audioresample", "cc-mirror-audioresample");
  if (resample == NULL)
    return NULL;
  g_object_set (resample, "quality", 8, NULL);
  success &= gst_bin_add (bin, resample);

  /* The OFFER advertises 2ch audio at the RTP timebase rate (48 kHz); pin the
   * raw caps so the Opus timestamps line up with the negotiated timebase. */
  capsfilter = cc_mirror_make_element ("capsfilter", "cc-mirror-audio-capsfilter");
  if (capsfilter == NULL)
    return NULL;
  caps = gst_caps_new_simple ("audio/x-raw",
                              "rate", G_TYPE_INT, self->audio.params.rtp_timebase,
                              "channels", G_TYPE_INT, 2,
                              NULL);
  g_object_set (capsfilter, "caps", caps, NULL);
  g_clear_pointer (&caps, gst_caps_unref);
  success &= gst_bin_add (bin, capsfilter);

  encoder = cc_mirror_make_element ("opusenc", "cc-mirror-audio-encoder");
  if (encoder == NULL)
    return NULL;
  g_object_set (encoder,
                "bitrate", 124000, /* matches the OFFER's bitRate */
                "bitrate-type", 0, /* Bitrate type: Constant Bit Rate (CBR) */
                "frame-size", 10, /* ms; Chrome's Cast sender uses 10 ms Opus frames */
                NULL);
  success &= gst_bin_add (bin, encoder);

  appsink = cc_mirror_make_element ("appsink", "cc-mirror-audio-appsink");
  if (appsink == NULL)
    return NULL;
  g_object_set (appsink,
                "emit-signals", FALSE,
                "sync", FALSE,
                "max-buffers", (guint) 8,
                "drop", FALSE,
                NULL);
  {
    GstAppSinkCallbacks cbs = { 0 };
    cbs.new_sample = on_new_audio_sample;
    gst_app_sink_set_callbacks (GST_APP_SINK (appsink), &cbs, self, NULL);
  }
  success &= gst_bin_add (bin, appsink);

  success &= gst_element_link_many (source, convert, resample, capsfilter,
                                    encoder, appsink, NULL);
  if (!success)
    {
      /* Audio is additive: a build failure disables it rather than aborting
       * the mirror. Returning NULL leaves the session video-only. */
      g_warning ("CcMirrorFactory: Failed to build the audio bin; continuing video-only");
      return NULL;
    }

  return (GstBin *) g_steal_pointer (&bin);
}

/* --- bus handling --- */

static gboolean
cc_mirror_factory_gst_bus_message_cb (GstBus *bus, GstMessage *msg, CcMirrorFactory *self)
{
  switch (GST_MESSAGE_TYPE (msg))
    {
    case GST_MESSAGE_EOS:
      {
        /* Video EOS (e.g. the screencast source went away) is fatal: without
        * video the mirror session is over, so end it like an error would. */
        g_autoptr(GError) e = g_error_new (CC_ERROR, CC_ERROR_GST_PIPELINE_FAULT,
                                           "Mirror video pipeline reached end-of-stream");
        g_debug ("CcMirrorFactory: Video EOS, ending the mirror session");
        gst_element_set_state (self->video_pipeline, GST_STATE_NULL);
        g_signal_emit (self, signals[SIGNAL_END_STREAM], 0, e);
        break;
      }

    case GST_MESSAGE_ERROR:
      {
        g_autoptr(GError) error = NULL;
        g_autofree gchar *debug_info = NULL;
        gst_message_parse_error (msg, &error, &debug_info);
        g_warning ("CcMirrorFactory: Video pipeline error: %s (%s)",
                   error ? error->message : "?", debug_info ? debug_info : "");
        {
          g_autoptr(GError) e = g_error_new (CC_ERROR, CC_ERROR_GST_PIPELINE_FAULT,
                                             "Mirror pipeline fault: %s",
                                             error ? error->message : "none");
          gst_element_set_state (self->video_pipeline, GST_STATE_NULL);
          g_signal_emit (self, signals[SIGNAL_END_STREAM], 0, e);
        }
        break;
      }

    case GST_MESSAGE_LATENCY:
      gst_bin_recalculate_latency (GST_BIN (self->video_pipeline));
      break;

    default:
      break;
    }
  return TRUE;
}

/* Audio-pipeline bus: a fault here disables audio only — the video pipeline is
 * a separate GstElement and keeps mirroring. */
static gboolean
cc_mirror_factory_audio_bus_message_cb (GstBus *bus, GstMessage *msg, CcMirrorFactory *self)
{
  if (GST_MESSAGE_TYPE (msg) == GST_MESSAGE_ERROR)
    {
      g_autoptr(GError) error = NULL;
      g_autofree gchar *debug_info = NULL;
      gst_message_parse_error (msg, &error, &debug_info);
      g_warning ("CcMirrorFactory: Audio pipeline error (video continues): %s (%s)",
                 error ? error->message : "?", debug_info ? debug_info : "");
      if (self->audio_pipeline)
        gst_element_set_state (self->audio_pipeline, GST_STATE_NULL);
    }
  return TRUE;
}

/* --- lifecycle --- */

static void
cc_mirror_stream_init (CcMirrorStream *stream, const CcWebrtcStream *params)
{
  stream->params = *params;
  stream->next_frame_id = 0;
  stream->rtp_seq = (guint16) g_random_int ();
  stream->last_rtp_timestamp = 0;
  /* One nominal frame duration, used when a buffer has no PTS: video
   * 90000/30 ticks (the OFFER's 30 fps), audio 480 ticks
   * (10 ms Opus frames at 48 kHz). */
  stream->pts_none_step = params->is_video ? (90000 / 30) : 480;
  g_atomic_int_set (&stream->consecutive_send_failures, 0);
  g_atomic_int_set (&stream->send_failure_reported, FALSE);
  g_atomic_int_set (&stream->backpressure_drops, 0);
  stream->logged_first_frame = FALSE;
  stream->base_pts = GST_CLOCK_TIME_NONE;   /* set from the first frame's PTS */
  stream->media_offset_ns = 0;              /* anchored with base_pts */

  /* Seeded here (no thread is sending yet, hence no lock): the session-fatal
   * check measures from the last success, and before the first frame that is
   * the moment the session started. */
  stream->last_send_success_us = g_get_monotonic_time ();

  /* RTCP state. The mutex is initialised once in cc_mirror_factory_init and
   * deliberately not re-initialised here. */
  stream->active = TRUE;
  stream->last_frame_mono_us = 0;
  stream->send_packet_count = 0;
  stream->send_octet_count = 0;
  stream->last_checkpoint = -1;
  stream->span_drop_logged_us = 0;
  stream->need_key_after_drop = FALSE;
  cc_mirror_stream_drop_sent_frames (stream);
}

/* End-of-session reset: deactivate the stream and empty its retransmit
 * buffer. Called from stop() after the pipelines reached NULL (streaming
 * threads joined); the lock is taken pro forma against the main-context RTCP
 * paths, which are already torn down at that point. */
static void
cc_mirror_stream_shutdown (CcMirrorStream *stream)
{
  g_mutex_lock (&stream->lock);
  stream->active = FALSE;
  cc_mirror_stream_drop_sent_frames (stream);
  g_mutex_unlock (&stream->lock);
}

gboolean
cc_mirror_factory_start (CcMirrorFactory      *self,
                         const gchar          *remote_address,
                         guint16               udp_port,
                         const CcWebrtcStream *video,
                         const CcWebrtcStream *audio,
                         guint                 display_width,
                         guint                 display_height,
                         gdouble               display_framerate,
                         GError              **error)
{
  g_autoptr(GInetAddress) inet_addr = NULL;
  g_autoptr(GstBin) video_bin = NULL;
  g_autoptr(GstBin) audio_bin = NULL;
  GstBus *bus;

  g_return_val_if_fail (CC_IS_MIRROR_FACTORY (self), FALSE);
  g_return_val_if_fail (remote_address != NULL, FALSE);
  g_return_val_if_fail (video != NULL, FALSE);

  if (self->running)
    return TRUE;

  /* Stashed for the send-resolution decision when the video bin is built (and
   * for later live set_resolution calls in automatic mode). display_framerate is
   * informational only: the mirror always sends at 30 fps regardless of the
   * panel's refresh rate, so it never constrains the send rate. */
  self->display_width = display_width;
  self->display_height = display_height;
  self->display_framerate = display_framerate;

  cc_mirror_stream_init (&self->video, video);
  /* @audio is NULL when the receiver's ANSWER did not accept the audio
   * stream; the session is then video-only. */
  if (audio != NULL)
    cc_mirror_stream_init (&self->audio, audio);

  inet_addr = g_inet_address_new_from_string (remote_address);
  if (inet_addr == NULL)
    {
      g_set_error (error, CC_ERROR, CC_ERROR_APP_COMMUNICATION_FAILED,
                   "Invalid mirroring receiver address \"%s\"", remote_address);
      return FALSE;
    }

  self->udp_socket = g_socket_new (g_inet_address_get_family (inet_addr),
                                   G_SOCKET_TYPE_DATAGRAM,
                                   G_SOCKET_PROTOCOL_UDP,
                                   error);
  if (self->udp_socket == NULL)
    return FALSE;
  self->remote_addr = g_inet_socket_address_new (inet_addr, udp_port);

  /* Non-blocking: the RTCP read watch drains datagrams without ever stalling
   * the main loop, and a full send buffer surfaces as G_IO_ERROR_WOULD_BLOCK
   * on the streaming threads (handled as backpressure in
   * cc_mirror_send_packet()) instead of blocking them. */
  g_socket_set_blocking (self->udp_socket, FALSE);

  /* Give those bursts somewhere to go. Best-effort: an unwritable SO_SNDBUF
   * only means more backpressure drops, never a failed session. */
  {
    g_autoptr(GError) sndbuf_error = NULL;
    gint sndbuf = 0;

    if (!g_socket_set_option (self->udp_socket, SOL_SOCKET, SO_SNDBUF,
                              CC_MIRROR_UDP_SNDBUF_BYTES, &sndbuf_error))
      g_debug ("CcMirrorFactory: Could not raise the UDP send buffer to %d bytes: %s",
               CC_MIRROR_UDP_SNDBUF_BYTES, sndbuf_error->message);

    /* Read back: the kernel clamps the request to net.core.wmem_max (and on
     * Linux reports back twice what it granted, bookkeeping included). */
    if (g_socket_get_option (self->udp_socket, SOL_SOCKET, SO_SNDBUF,
                             &sndbuf, NULL))
      {
        gint effective = sndbuf / 2;

        g_debug ("CcMirrorFactory: UDP send buffer is %d bytes (requested %d)",
                 effective, CC_MIRROR_UDP_SNDBUF_BYTES);

        /* A stock net.core.wmem_max is 212992 bytes, a fifth of the request:
         * say so once, so the backpressure drops that follow have a visible
         * cause (and a known remedy — raise net.core.wmem_max). */
        if (effective < CC_MIRROR_UDP_SNDBUF_BYTES / 2)
          g_message ("CcMirrorFactory: The UDP send buffer was capped at %d bytes "
                     "(requested %d) by net.core.wmem_max; expect dropped packets "
                     "on key frames until it is raised",
                     effective, CC_MIRROR_UDP_SNDBUF_BYTES);
      }
  }

  video_bin = cc_mirror_factory_create_video_bin (self);
  if (video_bin == NULL)
    {
      g_set_error (error, CC_ERROR, CC_ERROR_GST_PIPELINE_CREATION_FAILED,
                   "Unable to create the mirror video pipeline");
      cc_mirror_factory_stop (self);
      return FALSE;
    }

  self->video_pipeline = gst_pipeline_new ("cc-mirror-video-pipeline");
  gst_bin_add (GST_BIN (self->video_pipeline), GST_ELEMENT (g_steal_pointer (&video_bin)));

  bus = gst_element_get_bus (self->video_pipeline);
  gst_bus_add_signal_watch (bus);
  g_signal_connect (G_OBJECT (bus), "message",
                    G_CALLBACK (cc_mirror_factory_gst_bus_message_cb), self);
  gst_object_unref (bus);

  /* Optional realtime audio, built only when the ANSWER accepted the audio
   * stream, the sink did not disable it (missing opusenc) and it provides a
   * desktop audio source (create-audio-source). */
  if (audio != NULL && !self->audio_disabled)
    audio_bin = cc_mirror_factory_create_audio_bin (self);
  if (audio_bin != NULL)
    {
      GstBus *audio_bus;

      self->audio_pipeline = gst_pipeline_new ("cc-mirror-audio-pipeline");
      gst_bin_add (GST_BIN (self->audio_pipeline), GST_ELEMENT (g_steal_pointer (&audio_bin)));

      audio_bus = gst_element_get_bus (self->audio_pipeline);
      gst_bus_add_signal_watch (audio_bus);
      g_signal_connect (G_OBJECT (audio_bus), "message",
                        G_CALLBACK (cc_mirror_factory_audio_bus_message_cb), self);
      gst_object_unref (audio_bus);
    }

  self->bus_watched = TRUE;

  /* Anchor the session clocks BEFORE any pipeline can deliver a frame:
   * send_frame derives each stream's media-timeline origin from
   * ntp_mono_start_us, so a first frame racing this assignment would anchor
   * against zero and land the stream hours off the shared timeline. */
  self->ntp_since_unix_epoch_s = g_get_real_time () / G_USEC_PER_SEC;
  self->ntp_mono_start_us = g_get_monotonic_time ();

  if (gst_element_set_state (self->video_pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
    {
      g_set_error (error, CC_ERROR, CC_ERROR_GST_PIPELINE_SET_STATE_FAILED,
                   "Unable to set the mirror video pipeline to PLAYING");
      cc_mirror_factory_stop (self);
      return FALSE;
    }

  /* Best-effort: an audio state-change failure must never fail the mirror. */
  if (self->audio_pipeline &&
      gst_element_set_state (self->audio_pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
    g_warning ("CcMirrorFactory: Audio pipeline -> PLAYING failed; continuing video-only");

  if (self->audio_pipeline != NULL)
    g_debug ("CcMirrorFactory: Streaming to %s:%u (video ssrc=%u pt=%d, audio ssrc=%u pt=%d)",
             remote_address, udp_port,
             self->video.params.ssrc, self->video.params.rtp_payload_type,
             self->audio.params.ssrc, self->audio.params.rtp_payload_type);
  else
    g_debug ("CcMirrorFactory: Streaming video-only to %s:%u (ssrc=%u pt=%d)",
             remote_address, udp_port,
             self->video.params.ssrc, self->video.params.rtp_payload_type);

  /* RTCP loop: arm the Sender-Report timer and the feedback read watch on the
   * main context (the session clocks were anchored above, pre-PLAYING). */
  self->force_key_unit_count = 0;
  self->last_force_key_unit_us = 0;
  self->last_feedback_us = 0;

  self->sr_timer_id = g_timeout_add (CC_MIRROR_SR_INTERVAL_MS,
                                     cc_mirror_factory_sr_timer_cb, self);

  self->rtcp_source = g_socket_create_source (self->udp_socket, G_IO_IN, NULL);
  g_source_set_callback (self->rtcp_source,
                         G_SOURCE_FUNC (cc_mirror_factory_rtcp_in_cb),
                         self, NULL);
  g_source_attach (self->rtcp_source, NULL);

  self->running = TRUE;
  g_signal_emit (self, signals[SIGNAL_STREAM_STARTED], 0);

  return TRUE;
}

void
cc_mirror_factory_stop (CcMirrorFactory *self)
{
  g_return_if_fail (CC_IS_MIRROR_FACTORY (self));

  self->running = FALSE;

  /* Drop the OFFER-time send snapshot: the next connect re-freezes from the
   * then-current override (so a resolution change made now takes effect then). */
  self->session_frozen = FALSE;
  self->frozen_single_mode = FALSE;

  /* RTCP first: the Sender-Report timer and the feedback watch reference the
   * socket (and the PLI path pokes the video encoder), so they must be gone
   * before the pipelines are shut down and the socket is closed below. */
  g_clear_handle_id (&self->sr_timer_id, g_source_remove);
  if (self->rtcp_source != NULL)
    {
      g_source_destroy (self->rtcp_source);
      g_clear_pointer (&self->rtcp_source, g_source_unref);
    }

  if (self->bus_watched)
    {
      self->bus_watched = FALSE;

      if (GST_IS_ELEMENT (self->video_pipeline))
        {
          GstBus *bus = gst_element_get_bus (self->video_pipeline);
          gst_bus_remove_signal_watch (bus);
          gst_object_unref (bus);
        }

      if (GST_IS_ELEMENT (self->audio_pipeline))
        {
          GstBus *bus = gst_element_get_bus (self->audio_pipeline);
          gst_bus_remove_signal_watch (bus);
          gst_object_unref (bus);
        }
    }

  /* NULL joins the streaming threads, so no on_new_sample callback can be
   * mid-send once the socket is closed below. */
  if (GST_IS_ELEMENT (self->video_pipeline))
    {
      gst_element_set_state (self->video_pipeline, GST_STATE_NULL);
      gst_clear_object (&self->video_pipeline);
    }

  if (GST_IS_ELEMENT (self->audio_pipeline))
    {
      gst_element_set_state (self->audio_pipeline, GST_STATE_NULL);
      gst_clear_object (&self->audio_pipeline);
    }

  gst_clear_object (&self->video_appsink);

  /* The streaming threads are joined now: deactivate the streams and free
   * the retransmit buffers. */
  cc_mirror_stream_shutdown (&self->video);
  cc_mirror_stream_shutdown (&self->audio);

  /* Any fatal end-stream this session queued goes with it, rather than firing
  * against whatever comes next. Dropped here, not with the RTCP sources
  * above: only now is every sender gone, so nothing can queue another one. */
  g_clear_handle_id (&self->end_stream_source_id, g_source_remove);

  if (self->udp_socket != NULL)
    {
      g_autoptr(GError) error = NULL;

      if (!g_socket_close (self->udp_socket, &error))
        g_warning ("CcMirrorFactory: Error closing the UDP socket: %s",
                   error ? error->message : "none");
      g_clear_object (&self->udp_socket);
    }
  g_clear_object (&self->remote_addr);
}

void
cc_mirror_factory_set_audio_enabled (CcMirrorFactory *self,
                                     gboolean         enabled)
{
  g_return_if_fail (CC_IS_MIRROR_FACTORY (self));

  self->audio_disabled = !enabled;
}

gboolean
cc_mirror_factory_set_resolution (CcMirrorFactory *self,
                                  guint            width,
                                  guint            height,
                                  gdouble          framerate)
{
  g_return_val_if_fail (CC_IS_MIRROR_FACTORY (self), FALSE);

  /* Remember the request; 0 = automatic (display-derived default). Applied when
   * the video bin is (re)built if the pipeline is not up yet. */
  self->requested_width = width;
  self->requested_height = height;
  self->requested_framerate = framerate;

  /* Do NOT re-pin the pipeline caps on a live stream. The resolution is fixed
   * by the OFFER/ANSWER, and swapping the encoded size mid-session hands the
   * receiver a stream that no longer matches what it negotiated — it freezes.
   * The request is stored above and applied when the video bin is rebuilt on
   * the next connect. (A true live change needs a fresh OFFER/ANSWER
   * renegotiation, tracked separately.) */
  g_debug ("CcMirrorFactory: resolution %ux%u@%.2f stored; applies on reconnect "
           "(Cast cannot change resolution mid-session without re-negotiating)",
           width, height, framerate);

  return TRUE;
}

static void
cc_mirror_factory_finalize (GObject *object)
{
  CcMirrorFactory *self = CC_MIRROR_FACTORY (object);

  g_debug ("CcMirrorFactory: Finalizing");

  cc_mirror_factory_stop (self);

  g_mutex_clear (&self->video.lock);
  g_mutex_clear (&self->audio.lock);
  g_mutex_clear (&self->video.send_time_lock);
  g_mutex_clear (&self->audio.send_time_lock);

  G_OBJECT_CLASS (cc_mirror_factory_parent_class)->finalize (object);
}

static void
cc_mirror_factory_init (CcMirrorFactory *self)
{
  /* Per-stream locks + retransmit queues live for the whole object (streams
   * are re-initialised per session in cc_mirror_stream_init). */
  g_mutex_init (&self->video.lock);
  g_mutex_init (&self->audio.lock);
  g_mutex_init (&self->video.send_time_lock);
  g_mutex_init (&self->audio.send_time_lock);
  g_queue_init (&self->video.sent_frames);
  g_queue_init (&self->audio.sent_frames);
}

static void
cc_mirror_factory_class_init (CcMirrorFactoryClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = cc_mirror_factory_finalize;

  /* Same shape as CcMediaFactory's signals so NdCCSink relays the identical
   * screencast/audio source bins. */
  signals[SIGNAL_CREATE_SOURCE] =
    g_signal_new ("create-source", CC_TYPE_MIRROR_FACTORY, G_SIGNAL_RUN_LAST,
                  0, g_signal_accumulator_first_wins, NULL, NULL,
                  GST_TYPE_ELEMENT, 0);

  signals[SIGNAL_CREATE_AUDIO_SOURCE] =
    g_signal_new ("create-audio-source", CC_TYPE_MIRROR_FACTORY, G_SIGNAL_RUN_LAST,
                  0, g_signal_accumulator_first_wins, NULL, NULL,
                  GST_TYPE_ELEMENT, 0);

  signals[SIGNAL_STREAM_STARTED] =
    g_signal_new ("stream-started", CC_TYPE_MIRROR_FACTORY, G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL,
                  G_TYPE_NONE, 0);

  signals[SIGNAL_END_STREAM] =
    g_signal_new ("end-stream", CC_TYPE_MIRROR_FACTORY, G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL,
                  G_TYPE_NONE, 1, G_TYPE_ERROR);
}

CcMirrorFactory *
cc_mirror_factory_new (void)
{
  return g_object_new (CC_TYPE_MIRROR_FACTORY, NULL);
}
