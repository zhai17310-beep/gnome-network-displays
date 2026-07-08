/* ap-mirror-transport.h — AirPlay 2 screen-mirror data channel
 *
 * Opens the TCP data connection returned by the mirror stream SETUP and pushes
 * H.264 access units to the receiver: each is split into NAL units, prefixed
 * with 4-byte big-endian lengths, wrapped in the 128-byte AirPlay protocol frame header
 * (type 0 = video, type 1 = SPS/PPS codec data), and video frames encrypted
 * with ChaCha20-Poly1305.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib.h>
#include <gio/gio.h>

G_BEGIN_DECLS

typedef enum {
  AP_MIRROR_ENC_NONE,                /* in the clear (tests) */
  /* The cipher of a HomeKit-paired receiver. Per type-0 video frame:
   *   key   = HKDF-SHA512(ikm=ecdh[0:32], salt="DataStream-Salt"+dec(scid),
   *                       info="DataStream-Output-Encryption-Key")[0:32]
   *   nonce = 12 bytes = 0x00*4 || LE64(video_frame_index)   (index++ per video frame)
   *   aad   = the 128-byte frame header (payload_size = plaintext_len + 16)
   *   wire  = [header(128)][ciphertext][Poly1305 tag(16)]
   * shared_secret passed to _new() must be the raw X25519 pair-verify ECDH secret.
   * Type-1 codec (avcC) frames stay plaintext and do NOT advance the counter. */
  AP_MIRROR_ENC_CHACHA_DATASTREAM
} ApMirrorEnc;

typedef struct _ApMirrorTransport ApMirrorTransport;

typedef void (*ApMirrorErrorFunc) (gpointer     user_data,
                                   const gchar *message);

/* @shared_secret / @shared_secret_len: the pair-verify ECDH secret the video
 * key derives from (NULL for AP_MIRROR_ENC_NONE). */
ApMirrorTransport *ap_mirror_transport_new (const gchar  *host,
                                            guint16       data_port,
                                            guint64       stream_connection_id,
                                            ApMirrorEnc   enc,
                                            const guint8 *shared_secret,
                                            gsize         shared_secret_len);
void ap_mirror_transport_free (ApMirrorTransport *self);

void ap_mirror_transport_set_error_cb (ApMirrorTransport *self,
                                       ApMirrorErrorFunc  cb,
                                       gpointer           user_data);

/* Connect the data channel (async). Returns immediately. */
void ap_mirror_transport_connect (ApMirrorTransport *self);
gboolean ap_mirror_transport_is_ready (ApMirrorTransport *self);

/* Video dimensions, written into the SPS/PPS packet header so the receiver sizes
 * its render surface correctly (a 0x0 surface renders black). */
void ap_mirror_transport_set_resolution (ApMirrorTransport *self,
                                         guint16            width,
                                         guint16            height);

/* Drop video until the next IDR, e.g. after frames were lost upstream. */
void ap_mirror_transport_resync (ApMirrorTransport *self);

/* Push one H.264 access unit in Annex-B (start-code) form, as produced by the
 * media factory. SPS/PPS are emitted as a type-1 codec-data frame (once, and
 * whenever they change); VCL NALUs go out as a type-0 video frame. @pts is in
 * nanoseconds. Returns FALSE if the frame was not queued: the channel is not
 * ready, or frames are being dropped behind a slow receiver until the next
 * IDR. */
gboolean ap_mirror_transport_send_au (ApMirrorTransport *self,
                                      const guint8      *annexb,
                                      gsize              len,
                                      guint64            pts_ns);

G_END_DECLS
