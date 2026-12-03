/* ap-audio-transport.c — AirPlay 2 realtime (type-96) audio channel
 *
 * The AirPlay 2 type-96 audio sender (ChaCha20/shk path): RTP over UDP,
 * uncompressed-ALAC PCM framing, ChaCha20-Poly1305 keyed by the raw pair-verify
 * shared secret, and control-port SYNC packets.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "ap-audio-transport.h"
#include "ap-crypto.h"

#include <gio/gio.h>
#include <string.h>
#include <time.h>

#define AP_AUDIO_STRIDE 4                                     /* S16LE stereo */
#define AP_AUDIO_SPF 352                                      /* frames / RTP packet */
#define AP_AUDIO_PACKET_BYTES (AP_AUDIO_SPF * AP_AUDIO_STRIDE)    /* 1408 */
#define AP_AUDIO_SYNC_PERIOD 126                              /* SYNC every N packets */

struct _ApAudioTransport
{
  gchar   *host;               /* receiver IP */
  guint8   key[32];            /* shared_secret[0:32] = the shk audio key */
  guint32  latency;            /* shared A/V presentation budget, 44100/s samples */

  GSocket *data_sock;          /* RTP audio -> receiver dataPort */
  GSocket *control_sock;       /* SYNC -> receiver controlPort; bound at _new */
  guint16  local_control_port;
  gboolean ready;
  gboolean sent_first;         /* the marker packet and first SYNC went out */

  /* RTP state */
  guint16 seq;
  guint32 timestamp;           /* sample clock, += SPF per packet */
  guint32 ssrc;                /* fixed per session (part of the AAD) */
  guint64 nonce_counter;       /* monotonic; also transmitted so the peer decrypts */
  guint   sync;                /* packets since the last SYNC */

  /* Capture-clock anchor: sample at RTP timestamp @anchor_rtp was captured at
   * @anchor_ntp (mirror mono-NTP). Refreshed from each pushed buffer's PTS so
   * the SYNC maps rtptime -> capture time (not send time), matching the video
   * stamps. @have_anchor is FALSE until the first timestamped buffer. */
  gboolean have_anchor;
  guint32  anchor_rtp;
  guint64  anchor_ntp;

  /* One-packet PCM accumulator. */
  guint8 pcm[AP_AUDIO_PACKET_BYTES];
  gsize  pcm_len;
};

/* mono NTP (2^32 ticks/s on CLOCK_MONOTONIC) — must match the session's timing
 * responder so the receiver's audio and timing clocks agree. */
static guint64
audio_mono_ntp (void)
{
  struct timespec t;
  guint64 frac;

  clock_gettime (CLOCK_MONOTONIC, &t);
  frac = (guint64) ((double) t.tv_nsec * 4294967296.0 / 1e9);
  return ((guint64) t.tv_sec << 32) | frac;
}

static void
put16be (guint8 *p, guint16 v)
{
  p[0] = (guint8) (v >> 8);
  p[1] = (guint8) v;
}
static void
put32be (guint8 *p, guint32 v)
{
  p[0] = (guint8) (v >> 24);
  p[1] = (guint8) (v >> 16);
  p[2] = (guint8) (v >> 8);
  p[3] = (guint8) v;
}

/* Bit writer + uncompressed-ALAC PCM framing (the type-96 "ALAC" bitstream with
 * no real ALAC encoder). Samples are emitted big-endian. */
static inline void
bit_writer (guint8 **p, int *pos, guint8 data, int len)
{
  int rb = 8 - *pos - len;

  if (rb >= 0)
    {
      **p = (guint8) ((*pos ? **p : 0) | (data << rb));
      *pos += len;
    }
  else
    {
      *(*p)++ |= (guint8) (data >> -rb);
      **p = (guint8) (data << (8 + rb));
      *pos = -rb;
    }
}

static int
write_codec_pcm (guint8 *dst, const guint8 *frames, guint32 n_frames)
{
  guint8 *bp = dst, *b = dst;
  int bpos = 0;
  const guint8 *d = frames;
  guint32 i;

  bit_writer (&bp, &bpos, 1, 3);   /* channel = 1 (stereo) */
  bit_writer (&bp, &bpos, 0, 4);
  bit_writer (&bp, &bpos, 0, 8);
  bit_writer (&bp, &bpos, 0, 4);
  bit_writer (&bp, &bpos, 1, 1);   /* hassize */
  bit_writer (&bp, &bpos, 0, 2);
  bit_writer (&bp, &bpos, 1, 1);   /* is-not-compressed */
  bit_writer (&bp, &bpos, (n_frames >> 24) & 0xff, 8);
  bit_writer (&bp, &bpos, (n_frames >> 16) & 0xff, 8);
  bit_writer (&bp, &bpos, (n_frames >> 8)  & 0xff, 8);
  bit_writer (&bp, &bpos, (n_frames)       & 0xff, 8);

  for (i = 0; i < n_frames; i++)
    {
      bit_writer (&bp, &bpos, *(d + 1), 8);   /* S16LE L,R -> S16BE L,R */
      bit_writer (&bp, &bpos, *(d + 0), 8);
      bit_writer (&bp, &bpos, *(d + 3), 8);
      bit_writer (&bp, &bpos, *(d + 2), 8);
      d += 4;
    }
  bit_writer (&bp, &bpos, 7, 3);   /* end tag */
  return (int) (bp - b) + 1;
}

static GSocket *
make_udp_socket (guint16 *out_port, GError **error)
{
  GSocket *s;

  g_autoptr(GInetAddress) any = NULL;
  g_autoptr(GSocketAddress) addr = NULL;

  s = g_socket_new (G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_DATAGRAM, G_SOCKET_PROTOCOL_UDP, error);
  if (!s)
    return NULL;

  any = g_inet_address_new_any (G_SOCKET_FAMILY_IPV4);
  addr = g_inet_socket_address_new (any, 0);
  if (!g_socket_bind (s, addr, TRUE, error))
    {
      g_object_unref (s);
      return NULL;
    }

  if (out_port)
    {
      g_autoptr(GSocketAddress) local = g_socket_get_local_address (s, NULL);
      *out_port = local ? g_inet_socket_address_get_port (G_INET_SOCKET_ADDRESS (local)) : 0;
    }
  return s;
}

ApAudioTransport *
ap_audio_transport_new (const gchar  *host,
                        const guint8 *shared_secret,
                        gsize         shared_secret_len,
                        guint32       latency_samples)
{
  ApAudioTransport *self;
  GError *error = NULL;

  g_return_val_if_fail (host != NULL, NULL);
  g_return_val_if_fail (shared_secret != NULL && shared_secret_len >= 32, NULL);

  self = g_new0 (ApAudioTransport, 1);
  self->host = g_strdup (host);
  self->latency = latency_samples;
  memcpy (self->key, shared_secret, 32);

  /* Start the RTP sample clock at a small random offset above the latency, as
   * the reference sender's randomized initial rtptime does: the first SYNC's
   * "now playing" field (rtptime - latency) then never wraps below zero, and a
   * zero start would fingerprint the stream as synthetic. The capture anchor
   * pairs rtptime with capture time regardless of where the clock starts. */
  self->timestamp = latency_samples + ((guint32) audio_mono_ntp () & 0xffff);

  /* Per-session RTP SSRC (the reference sender randomizes this). It is echoed
   * in each packet's AAD from the header, so any consistent nonzero value works;
   * a time-seeded value avoids the fixed-zero look of a synthetic stream. */
  self->ssrc = (guint32) audio_mono_ntp ();
  if (self->ssrc == 0)
    self->ssrc = 0x4e44; /* "ND" */

  self->control_sock = make_udp_socket (&self->local_control_port, &error);
  if (!self->control_sock)
    {
      g_warning ("ApAudioTransport: control socket: %s", error ? error->message : "?");
      g_clear_error (&error);
      ap_audio_transport_free (self);
      return NULL;
    }
  return self;
}

void
ap_audio_transport_free (ApAudioTransport *self)
{
  if (!self)
    return;

  if (self->data_sock)
    {
      g_socket_close (self->data_sock, NULL);
      g_object_unref (self->data_sock);
    }
  if (self->control_sock)
    {
      g_socket_close (self->control_sock, NULL);
      g_object_unref (self->control_sock);
    }
  g_free (self->host);
  explicit_bzero (self->key, sizeof (self->key));
  g_free (self);
}

guint16
ap_audio_transport_get_control_port (ApAudioTransport *self)
{
  return self ? self->local_control_port : 0;
}

gboolean
ap_audio_transport_set_remote (ApAudioTransport *self,
                               guint16           data_port,
                               guint16           control_port)
{
  GError *error = NULL;

  g_autoptr(GInetAddress) ip = NULL;
  g_autoptr(GSocketAddress) dst = NULL;

  g_return_val_if_fail (self != NULL, FALSE);

  ip = g_inet_address_new_from_string (self->host);
  if (!ip)
    {
      g_warning ("ApAudioTransport: '%s' is not an IP address", self->host);
      return FALSE;
    }

  self->data_sock = g_socket_new (G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_DATAGRAM,
                                  G_SOCKET_PROTOCOL_UDP, &error);
  if (!self->data_sock)
    {
      g_warning ("ApAudioTransport: data socket: %s", error ? error->message : "?");
      g_clear_error (&error);
      return FALSE;
    }

  dst = g_inet_socket_address_new (ip, data_port);
  if (!g_socket_connect (self->data_sock, dst, NULL, &error))
    {
      g_warning ("ApAudioTransport: data connect %s:%u: %s",
                 self->host, data_port, error ? error->message : "?");
      g_clear_error (&error);
      return FALSE;
    }

  /* Connect the (already bound) control socket to the receiver's control port so
   * SYNC packets have a default peer. Non-fatal if it fails; audio still flows. */
  if (control_port != 0)
    {
      g_autoptr(GSocketAddress) cdst = g_inet_socket_address_new (ip, control_port);
      if (!g_socket_connect (self->control_sock, cdst, NULL, &error))
        {
          g_debug ("ApAudioTransport: control connect %s:%u: %s",
                   self->host, control_port, error ? error->message : "?");
          g_clear_error (&error);
        }
    }

  self->ready = TRUE;
  g_debug ("ApAudioTransport: streaming (data_port=%u control_port=%u)",
           data_port, control_port);
  return TRUE;
}

/* SYNC on the control port: correlate the audio sample clock (rtptime) with the
 * NTP master clock so the receiver can schedule playback. */
static void
send_sync (ApAudioTransport *self, guint32 rtptime, gboolean first)
{
  guint8 header[8] = { 0 };
  guint8 payload[12];
  guint64 ntp;
  GOutputVector vec[2] = { { header, 8 }, { payload, 12 } };
  GError *error = NULL;

  /* Map rtptime -> capture NTP via the anchor (sample @anchor_rtp captured at
   * @anchor_ntp), so the receiver schedules audio off the same capture clock as
   * the video timestamps. Without an anchor yet, fall back to send time. */
  if (self->have_anchor)
    {
      gint64 dsamples = (gint64) (gint32) (rtptime - self->anchor_rtp);
      gint64 dntp = (gint64) ((double) dsamples * 4294967296.0 / 44100.0);
      ntp = self->anchor_ntp + dntp;
    }
  else
    ntp = audio_mono_ntp ();

  header[0] = first ? 0x90 : 0x80;   /* v=2, x set on the first sync */
  header[1] = 0xd4;                  /* m=1, pt=84 */
  /* RTCP length in 32-bit words minus one: (20-byte packet / 4) − 1 = 4, which
   * is also what AirPlay 2 senders put here. The legacy iTunes value 7 makes
   * shairport-class receivers ADD a fixed 250 ms to the derived latency — a
   * silent lip-sync error on those; real AP2 receivers ignore the field, so
   * this is safe there and correct everywhere. */
  put16be (header + 2, 4);
  /* "Now playing" = the transmit position minus the shared A/V budget: a sample
  * captured at T comes out of the speaker at T + latency, the same offset the
  * video timestamps carry, so the receiver renders the two streams together. */
  put32be (header + 4, rtptime - self->latency);

  put32be (payload + 0, (guint32) (ntp >> 32));
  put32be (payload + 4, (guint32) (ntp & 0xffffffff));
  put32be (payload + 8, rtptime);

  if (g_socket_send_message (self->control_sock, NULL, vec, 2, NULL, 0, 0, NULL, &error) < 0)
    {
      g_debug ("ApAudioTransport: sync send: %s", error ? error->message : "?");
      g_clear_error (&error);
    }
}

static void
flush_packet (ApAudioTransport *self)
{
  guint8 rtp[12];
  guint8 frame[2048];   /* uncompressed-ALAC for 352 frames is ~1416 bytes */
  guint8 tag[AP_AUTHTAG_LENGTH];
  guint8 nonce[AP_NONCE_LENGTH] = { 0 };
  guint8 suffix[8];
  gboolean marker = !self->sent_first;
  int flen;
  GError *error = NULL;

  /* 12-byte RTP header (big-endian). pt=96; marker bit on the first packet. */
  rtp[0] = 0x80;
  rtp[1] = marker ? 0xe0 : 0x60;
  put16be (rtp + 2, self->seq);
  put32be (rtp + 4, self->timestamp);
  put32be (rtp + 8, self->ssrc);

  flen = write_codec_pcm (frame, self->pcm, AP_AUDIO_SPF);

  /* ChaCha20-Poly1305: key = shk, nonce = 0x00*4 || LE64(counter),
   * AAD = RTP bytes 4..11 (timestamp + SSRC). Encrypt in place. */
  ap_le64_store (nonce + 4, self->nonce_counter);
  if (ap_chacha20_poly1305_encrypt (frame, frame, (gsize) flen, self->key, 32,
                                    rtp + 4, 8, tag, AP_AUTHTAG_LENGTH, nonce) != 0)
    {
      g_warning ("ApAudioTransport: encrypt failed");
      return;
    }
  ap_le64_store (suffix, self->nonce_counter);
  self->nonce_counter++;

  if (marker || ++self->sync >= AP_AUDIO_SYNC_PERIOD)
    {
      send_sync (self, self->timestamp, marker);
      self->sync = 0;
    }

  /* Wire: [RTP header 12][ciphertext][Poly1305 tag 16][LE64 nonce suffix 8]. */
  {
    GOutputVector vec[4] = {
      { rtp, 12 }, { frame, (gsize) flen }, { tag, AP_AUTHTAG_LENGTH }, { suffix, 8 }
    };
    if (g_socket_send_message (self->data_sock, NULL, vec, 4, NULL, 0, 0, NULL, &error) < 0)
      {
        g_debug ("ApAudioTransport: send: %s", error ? error->message : "?");
        g_clear_error (&error);
      }
  }

  self->sent_first = TRUE;
  self->seq++;
  self->timestamp += AP_AUDIO_SPF;
}

void
ap_audio_transport_push_pcm (ApAudioTransport *self,
                             const guint8     *pcm,
                             gsize             len,
                             guint64           capture_ntp)
{
  if (!self || !self->ready || !pcm)
    return;

  /* Anchor the SYNC clock to capture time: the first sample of this buffer lands
   * at accumulator offset pcm_len, i.e. RTP timestamp @timestamp + pcm_len/stride,
   * and was captured at capture_ntp. Refreshing every buffer tracks out any
   * capture-clock-vs-monotonic skew. */
  if (capture_ntp)
    {
      self->anchor_rtp = self->timestamp + (guint32) (self->pcm_len / AP_AUDIO_STRIDE);
      self->anchor_ntp = capture_ntp;
      self->have_anchor = TRUE;
    }

  while (len > 0)
    {
      gsize space = AP_AUDIO_PACKET_BYTES - self->pcm_len;
      gsize n = MIN (space, len);

      memcpy (self->pcm + self->pcm_len, pcm, n);
      self->pcm_len += n;
      pcm += n;
      len -= n;

      if (self->pcm_len == AP_AUDIO_PACKET_BYTES)
        {
          flush_packet (self);
          self->pcm_len = 0;
        }
    }
}
