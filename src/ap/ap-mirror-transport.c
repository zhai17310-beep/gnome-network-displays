/* ap-mirror-transport.c — AirPlay 2 screen-mirror data channel
 *
 * See ap-mirror-transport.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <string.h>
#include <stdlib.h>
#include "ap-mirror-transport.h"
#include "ap-crypto.h"

struct _ApMirrorTransport
{
  grefcount          ref;

  gchar             *host;
  guint16            port;
  guint64            scid;
  ApMirrorEnc        enc;
  guint8             shared_secret[64];
  gsize              shared_secret_len;
  guint16            width, height;

  GCancellable      *cancellable;
  GSocketClient     *client;
  GSocketConnection *conn;
  GOutputStream     *ostream;     /* borrowed */
  gboolean           ready;

  /* ChaCha20-Poly1305 DataStream state */
  gboolean          chacha;
  guint8            chacha_key[32];
  guint64           video_ctr;    /* per type-0 video frame; the AEAD nonce counter */

  GByteArray       *last_avcc;    /* last codec-data sent, to re-send when it changes */

  GByteArray       *out;          /* bytes queued for the socket */
  guint8           *writing_buf;  /* buffer currently being written (owned) */
  gsize             writing_len;
  gboolean          writing;
  gboolean          drop_until_idr;

  ApMirrorErrorFunc on_error;
  gpointer          err_data;
};

/* Video allowed to pile up behind a slow receiver (about 2 s at 15 Mbit/s)
 * before frames are dropped until the next IDR. */
#define AP_MIRROR_MAX_QUEUED (4 * 1024 * 1024)

static void maybe_flush (ApMirrorTransport *self);

static ApMirrorTransport *
tref (ApMirrorTransport *s)
{
  g_ref_count_inc (&s->ref);
  return s;
}

static void
tfinalize (ApMirrorTransport *self)
{
  g_clear_object (&self->cancellable);
  g_clear_object (&self->conn);
  g_clear_object (&self->client);
  if (self->out)
    g_byte_array_unref (self->out);
  if (self->last_avcc)
    g_byte_array_unref (self->last_avcc);
  g_free (self->writing_buf);
  g_free (self->host);
  explicit_bzero (self->shared_secret, sizeof (self->shared_secret));
  explicit_bzero (self->chacha_key, sizeof (self->chacha_key));
  g_free (self);
}

static void
tunref (ApMirrorTransport *self)
{
  if (g_ref_count_dec (&self->ref))
    tfinalize (self);
}

/* ---- key ---- */
/* ChaCha20-Poly1305 DataStream, the mirror cipher of a pair-verified session:
 * the 32-byte key is HKDF-SHA512 over the raw pair-verify ECDH secret with
 * streamConnectionID-scoped labels. */
static void
derive_key (ApMirrorTransport *self)
{
  char salt[64];

  g_snprintf (salt, sizeof salt, "DataStream-Salt%" G_GUINT64_FORMAT, self->scid);
  if (ap_hkdf_extract_expand (self->chacha_key, sizeof self->chacha_key,
                              self->shared_secret, self->shared_secret_len,
                              salt, "DataStream-Output-Encryption-Key") < 0)
    return;
  self->chacha = TRUE;
  self->video_ctr = 0;
}

/* ---- framing ---- */
static void
put_f32le (guint8 *p, float v)
{
  guint32 u;

  memcpy (&u, &v, sizeof u);
  p[0] = u & 0xff;
  p[1] = (u >> 8) & 0xff;
  p[2] = (u >> 16) & 0xff;
  p[3] = (u >> 24) & 0xff;
}

static void
put_header (ApMirrorTransport *self, guint8 hdr[128], guint32 payload_size, guint16 type, guint64 ts)
{
  memset (hdr, 0, 128);
  hdr[0] = payload_size & 0xff;
  hdr[1] = (payload_size >> 8) & 0xff;
  hdr[2] = (payload_size >> 16) & 0xff;
  hdr[3] = (payload_size >> 24) & 0xff;
  hdr[4] = type & 0xff;
  hdr[5] = (type >> 8) & 0xff;
  for (int i = 0; i < 8; i++)
    hdr[8 + i] = (ts >> (8 * i)) & 0xff;

  /* SPS/PPS (type-1) packets also carry the image dimensions as little-endian
   * floats and an option marking the H.264 stream running; receivers use these
   * to size the render surface (a 0x0 surface renders black). Layout observed
   * by UxPlay: w/h floats at 16/20, 40/44, 48/52, 56/60. */
  if (type == 1 && self->width && self->height)
    {
      float w = (float) self->width, h = (float) self->height;
      hdr[6] = 0x16;
      hdr[7] = 0x01;
      /* Real iPhone layout (from a pcap): [16,20]/[40,44]/[56,60] = content
       * width/height, and [48,52] = the (x,y) PLACEMENT OFFSET of the content
       * within the mirror canvas. An iPhone centers portrait content in its
       * landscape screen (711,0 for 498x1080 content in a 1920x1080 canvas).
       * GND streams the whole desktop full-frame, so the content fills its own
       * canvas and the offset is the origin at every resolution — 720p, 1080p
       * or 4K. (The former 1920x1080-based centering gave 0,0 at 1080p and 4K
       * but misplaced sub-1080p content.) */
      float ox = 0.0f, oy = 0.0f;
      put_f32le (hdr + 16, w);
      put_f32le (hdr + 20, h);
      put_f32le (hdr + 40, w);
      put_f32le (hdr + 44, h);
      put_f32le (hdr + 48, ox);
      put_f32le (hdr + 52, oy);
      put_f32le (hdr + 56, w);
      put_f32le (hdr + 60, h);
    }
}

/* Queue a framed packet: 128-byte header + payload (already encrypted if it is
 * a video frame). */
static void
queue_packet (ApMirrorTransport *self, guint16 type, const guint8 *payload, gsize plen, guint64 ts)
{
  guint8 hdr[128];

  put_header (self, hdr, (guint32) plen, type, ts);
  g_byte_array_append (self->out, hdr, sizeof (hdr));
  if (plen)
    g_byte_array_append (self->out, payload, plen);
  maybe_flush (self);
}

/* Queue a ChaCha20-Poly1305 video frame (the paired-session cipher). The 128-byte
 * header — whose payload_size counts the ciphertext plus the 16-byte tag — is the
 * AEAD associated data, the nonce is the little-endian video-frame counter in the
 * last 8 bytes of a 12-byte nonce, and the tag is appended after the ciphertext. */
static void
queue_video_chacha (ApMirrorTransport *self, guint16 type, const guint8 *plain, gsize plen, guint64 ts)
{
  guint8 hdr[128];
  guint8 nonce[AP_NONCE_LENGTH] = { 0 };
  guint8 tag[AP_AUTHTAG_LENGTH];
  guint8 *ct;

  put_header (self, hdr, (guint32) (plen + AP_AUTHTAG_LENGTH), type, ts);
  ap_le64_store (nonce + 4, self->video_ctr);

  ct = g_malloc (plen);
  if (ap_chacha20_poly1305_encrypt (ct, plain, plen, self->chacha_key, sizeof self->chacha_key,
                                    hdr, sizeof hdr, tag, sizeof tag, nonce) < 0)
    {
      g_free (ct);
      return;
    }
  g_byte_array_append (self->out, hdr, sizeof hdr);
  g_byte_array_append (self->out, ct, plen);
  g_byte_array_append (self->out, tag, sizeof tag);
  g_free (ct);
  self->video_ctr++;
  maybe_flush (self);
}

/* ---- Annex-B scanning ---- */
static gsize
next_start_code (const guint8 *b, gsize len, gsize from, guint *sc_len)
{
  gsize i;

  for (i = from; i + 3 <= len; i++)
    {
      if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)
        {
          *sc_len = (i > 0 && b[i - 1] == 0) ? 4 : 3;
          /* report the position of the 00 00 01 triplet start */
          return i;
        }
    }
  return len;
}

gboolean
ap_mirror_transport_send_au (ApMirrorTransport *self, const guint8 *annexb, gsize len, guint64 pts_ns)
{
  GByteArray *vcl, *sps, *pps;
  gsize i;
  guint sc_len;
  gboolean is_idr = FALSE;

  if (!self->ready)
    return FALSE;

  vcl = g_byte_array_new ();
  sps = g_byte_array_new ();
  pps = g_byte_array_new ();

  /* split the access unit into NALUs. VCL NALUs are 4-byte-BE length-prefixed
   * into the (encrypted) video payload; SPS(7)/PPS(8) are captured raw so we can
   * emit them as an AVCDecoderConfigurationRecord (avcC) in the codec-data frame. */
  i = next_start_code (annexb, len, 0, &sc_len);
  while (i < len)
    {
      gsize nal_start = i + 3;             /* after 00 00 01 */
      gsize next = next_start_code (annexb, len, nal_start, &sc_len);
      gsize nal_len = next - nal_start;
      /* the next start code may be 4-byte (preceded by an extra 0); trim it */
      if (next < len && next > nal_start && annexb[next - 1] == 0)
        nal_len--;
      if (nal_len > 0)
        {
          guint8 nt = annexb[nal_start] & 0x1f;
          if (nt == 7)
            {
              g_byte_array_set_size (sps, 0);
              g_byte_array_append (sps, annexb + nal_start, nal_len);
            }
          else if (nt == 8)
            {
              g_byte_array_set_size (pps, 0);
              g_byte_array_append (pps, annexb + nal_start, nal_len);
            }
          else
            {
              guint8 lp[4] = { (guint8) (nal_len >> 24), (guint8) (nal_len >> 16),
                               (guint8) (nal_len >> 8), (guint8) nal_len };
              if (nt == 5)                     /* IDR slice → mark this access unit a keyframe */
                is_idr = TRUE;
              g_byte_array_append (vcl, lp, 4);
              g_byte_array_append (vcl, annexb + nal_start, nal_len);
            }
        }
      i = next;
    }

  /* Behind a stalled socket, drop whole frames before they are encrypted (the
   * cipher state advances per queued frame), then resume at an IDR. */
  if (self->out->len + self->writing_len > AP_MIRROR_MAX_QUEUED)
    self->drop_until_idr = TRUE;
  else if (is_idr)
    self->drop_until_idr = FALSE;
  if (self->drop_until_idr)
    {
      g_byte_array_unref (vcl);
      g_byte_array_unref (sps);
      g_byte_array_unref (pps);
      return FALSE;
    }

  /* Codec data as an unencrypted type-1 avcC record. The receiver (e.g. RPiPlay,
  * the receiver) parses payload as: [0]=0x01, [1..3]=SPS profile/compat/level,
  * [4]=0xFF (NAL length size 4), [5]=0xE1 (1 SPS), [6:8]=SPS len (BE), SPS,
  * then numPPS=1, PPS len (BE), PPS. Length-prefixed NALUs here render black. */
  if (sps->len >= 4 && pps->len > 0)
    {
      GByteArray *avcc = g_byte_array_new ();
      guint8 h[8] = { 0x01, sps->data[1], sps->data[2], sps->data[3],
                      0xFF, 0xE1, (guint8) (sps->len >> 8), (guint8) sps->len };
      guint8 p[3] = { 0x01, (guint8) (pps->len >> 8), (guint8) pps->len };
      g_byte_array_append (avcc, h, sizeof h);
      g_byte_array_append (avcc, sps->data, sps->len);
      g_byte_array_append (avcc, p, sizeof p);
      g_byte_array_append (avcc, pps->data, pps->len);
      /* Send this codec-data on the first IDR and re-send whenever the
       * parameter sets change (e.g. a resolution change swaps SPS mid-session).
       * Sending it only once would leave the receiver decoding the resized
       * stream against the original dimensions. */
      if (!self->last_avcc || self->last_avcc->len != avcc->len ||
          memcmp (self->last_avcc->data, avcc->data, avcc->len) != 0)
        {
          queue_packet (self, 1, avcc->data, avcc->len, pts_ns);
          if (self->last_avcc)
            g_byte_array_unref (self->last_avcc);
          self->last_avcc = g_byte_array_ref (avcc);
        }
      g_byte_array_unref (avcc);
    }

  /* VCL NALUs as a video frame: header type byte packet[4]=0x00, and the
  * keyframe flag packet[5]=0x10 for an IDR (so the receiver knows where it
  * may start decoding). Encrypted unless the channel is in the clear. */
  if (vcl->len > 0)
    {
      guint16 vtype = is_idr ? 0x1000 : 0x0000;
      if (self->chacha)
        queue_video_chacha (self, vtype, vcl->data, vcl->len, pts_ns);
      else
        queue_packet (self, vtype, vcl->data, vcl->len, pts_ns);
    }

  g_byte_array_unref (vcl);
  g_byte_array_unref (sps);
  g_byte_array_unref (pps);
  return TRUE;
}

/* ---- async write ---- */
static void
write_cb (GObject *src, GAsyncResult *res, gpointer data)
{
  ApMirrorTransport *self = data;
  GError *err = NULL;
  gsize written = 0;

  self->writing = FALSE;
  self->writing_len = 0;
  g_clear_pointer (&self->writing_buf, g_free);
  if (!g_output_stream_write_all_finish (G_OUTPUT_STREAM (src), res, &written, &err))
    {
      if (!g_error_matches (err, G_IO_ERROR, G_IO_ERROR_CANCELLED) && self->on_error)
        self->on_error (self->err_data, err->message);
      g_clear_error (&err);
      self->ready = FALSE;
      tunref (self);
      return;
    }
  if (!g_cancellable_is_cancelled (self->cancellable))
    maybe_flush (self);
  tunref (self);
}

static void
maybe_flush (ApMirrorTransport *self)
{
  gsize len;

  if (self->writing || !self->ready || self->out->len == 0)
    return;
  len = self->out->len;
  self->writing_buf = g_byte_array_steal (self->out, &len);        /* owns the bytes until write_cb */
  self->writing_len = len;
  self->writing = TRUE;
  g_output_stream_write_all_async (self->ostream, self->writing_buf, len, G_PRIORITY_DEFAULT,
                                   self->cancellable, write_cb, tref (self));
}

static void
connect_cb (GObject *src, GAsyncResult *res, gpointer data)
{
  ApMirrorTransport *self = data;
  GError *err = NULL;
  GSocketConnection *conn = g_socket_client_connect_to_host_finish (G_SOCKET_CLIENT (src), res, &err);

  if (!conn)
    {
      if (!g_error_matches (err, G_IO_ERROR, G_IO_ERROR_CANCELLED) && self->on_error)
        self->on_error (self->err_data, err->message);
      g_clear_error (&err);
      tunref (self);
      return;
    }
  self->conn = conn;
  self->ostream = g_io_stream_get_output_stream (G_IO_STREAM (conn));
  if (self->enc != AP_MIRROR_ENC_NONE)
    derive_key (self);
  self->ready = TRUE;
  maybe_flush (self);
  tunref (self);
}

void
ap_mirror_transport_connect (ApMirrorTransport *self)
{
  g_socket_client_connect_to_host_async (self->client, self->host, self->port,
                                         self->cancellable, connect_cb, tref (self));
}

gboolean
ap_mirror_transport_is_ready (ApMirrorTransport *self)
{
  return self->ready;
}

void
ap_mirror_transport_resync (ApMirrorTransport *self)
{
  self->drop_until_idr = TRUE;
}

void
ap_mirror_transport_set_resolution (ApMirrorTransport *self, guint16 width, guint16 height)
{
  self->width = width;
  self->height = height;
}

void
ap_mirror_transport_set_error_cb (ApMirrorTransport *self, ApMirrorErrorFunc cb, gpointer user_data)
{
  self->on_error = cb;
  self->err_data = user_data;
}

ApMirrorTransport *
ap_mirror_transport_new (const gchar *host, guint16 data_port, guint64 stream_connection_id,
                         ApMirrorEnc enc, const guint8 *shared_secret, gsize shared_secret_len)
{
  ApMirrorTransport *self = g_new0 (ApMirrorTransport, 1);

  g_ref_count_init (&self->ref);
  self->host = g_strdup (host);
  self->port = data_port;
  self->scid = stream_connection_id;
  self->enc = enc;
  if (shared_secret && shared_secret_len)
    {
      self->shared_secret_len = MIN (shared_secret_len, sizeof (self->shared_secret));
      memcpy (self->shared_secret, shared_secret, self->shared_secret_len);
    }
  self->cancellable = g_cancellable_new ();
  self->client = g_socket_client_new ();
  self->out = g_byte_array_new ();
  return self;
}

void
ap_mirror_transport_free (ApMirrorTransport *self)
{
  if (!self)
    return;
  g_cancellable_cancel (self->cancellable);
  self->ready = FALSE;
  tunref (self);
}
