/* ap-audio-transport.h — AirPlay 2 realtime (type-96) audio channel
 *
 * Opens the two UDP channels returned by the type-96 audio stream SETUP and
 * pushes desktop audio to the receiver: 44100/16/2 PCM is repacketized into
 * 352-frame RTP packets, wrapped in the "uncompressed ALAC" bitstream frame
 * (no real ALAC encoder), ChaCha20-Poly1305 encrypted with the raw pair-verify
 * shared secret (the same 32 bytes advertised as `shk` in SETUP), and sent on
 * the data port; periodic SYNC packets go on the control port so the receiver
 * can lock the audio clock to the session's NTP timing channel.
 *
 * This is the CoreUtils/HomeKit ChaCha20/shk type-96 path, which interoperates
 * with real Apple receivers and shairport-sync (not UxPlay, whose type-96 path
 * is FairPlay/AES-CBC only).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

typedef struct _ApAudioTransport ApAudioTransport;

/* @shared_secret is the pair-verify X25519 ECDH secret; the audio key is its
 * first 32 bytes. @latency_samples is the shared A/V presentation-latency budget
 * in 44100/s samples: the SYNC packets tell the receiver a sample captured at T
 * plays at T + latency, matching the video timestamps' identical offset so the
 * receiver renders both together. Binds the sender's control UDP socket
 * immediately so its port can be advertised in SETUP (see _get_control_port).
 * Returns NULL on failure. */
ApAudioTransport *ap_audio_transport_new (const gchar  *host,
                                          const guint8 *shared_secret,
                                          gsize         shared_secret_len,
                                          guint32       latency_samples);
void ap_audio_transport_free (ApAudioTransport *self);

/* The bound local control port, to advertise as `controlPort` in the type-96
 * SETUP dict. */
guint16 ap_audio_transport_get_control_port (ApAudioTransport *self);

/* Point the transport at the receiver's ports (from the SETUP reply) and start
 * streaming. Returns FALSE on socket error. */
gboolean ap_audio_transport_set_remote (ApAudioTransport *self,
                                        guint16           data_port,
                                        guint16           control_port);

/* Push interleaved 44100/S16LE/stereo PCM (as produced by the media factory).
 * Frames are buffered and flushed one RTP packet (352 frames) at a time.
 * A no-op until _set_remote() has been called. capture_ntp is the capture
 * instant (mirror mono-NTP 2^32/s) of this buffer's first sample, used to anchor
 * the SYNC clock mapping to capture time; 0 falls back to send-time. */
void ap_audio_transport_push_pcm (ApAudioTransport *self,
                                  const guint8     *pcm,
                                  gsize             len,
                                  guint64           capture_ntp);

G_END_DECLS
