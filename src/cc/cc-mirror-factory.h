/* cc-mirror-factory.h
 *
 * Cast Streaming ("mirroring") media sender: encodes the screencast to the
 * video codec the receiver chose from our OFFER (H.264 when we can encode it,
 * else VP8) plus Opus in two GStreamer pipelines and, per encoded frame, does
 * AES-128-CTR encryption (cc-cast-crypto) -> Cast RTP packetization
 * (cc-cast-rtp) -> UDP send to the receiver port negotiated in the ANSWER.
 * The same socket runs the RTCP loop (cc-cast-rtcp): Sender Reports out,
 * receiver feedback in (checkpoint/NACK retransmission/PLI key frames).
 * The Cast Streaming replacement for the HTTP-muxed CcMediaFactory path, used
 * when the mirror path is chosen at runtime (AUTO default; GND_CC_MIRRORING
 * forces on/off — see cc-webrtc.h); the media-receiver path never touches this.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib-object.h>
#include <gst/gst.h>
#include "cc-webrtc.h"

G_BEGIN_DECLS

#define CC_TYPE_MIRROR_FACTORY (cc_mirror_factory_get_type ())
G_DECLARE_FINAL_TYPE (CcMirrorFactory, cc_mirror_factory, CC, MIRROR_FACTORY, GObject)

/* Signals (mirroring CcMediaFactory/CcHttpServer so NdCCSink can relay the
 * same screencast source bins unchanged):
 *   "create-source"        returns GstElement*  (first-wins accumulator)
 *   "create-audio-source"  returns GstElement*  (first-wins accumulator)
 *   "stream-started"       emitted once the pipelines are PLAYING
 *   "end-stream"           1 arg GError*, emitted (always on the main
 *                          context) on a video pipeline fault, video EOS or
 *                          a persistent video UDP send failure
 */

CcMirrorFactory *cc_mirror_factory_new (void);

/* Build the pipelines (sources requested via create-source /
 * create-audio-source), open one shared UDP socket to
 * @remote_address:@udp_port and start streaming the negotiated streams.
 * @video/@audio are the OFFER streams (ssrc, aesKey/aesIvMask, RTP payload
 * type + timebase); their contents are copied. @video->codec_name ("h264" or
 * "vp8") selects the video encoder bin. @display_width/@display_height/
 * @display_framerate are the receiver's advertised display from the ANSWER (0
 * when absent); they pick the send resolution (default 1080p, clamped to the
 * display). Audio is best-effort: a NULL @audio (stream not accepted in the
 * ANSWER), a disabled audio pipeline, a missing audio source or a failed audio
 * bin leaves the mirror video-only. Returns FALSE (with @error set) if video
 * cannot start. Idempotent while running. */
gboolean cc_mirror_factory_start (CcMirrorFactory      *self,
                                  const gchar          *remote_address,
                                  guint16               udp_port,
                                  const CcWebrtcStream *video,
                                  const CcWebrtcStream *audio,
                                  guint                 display_width,
                                  guint                 display_height,
                                  gdouble               display_framerate,
                                  GError              **error);

/* Set the output resolution/framerate. @width/@height == 0 means automatic: the
 * display-derived default (1080p, clamped to the receiver's advertised display).
 * Stored and applied when the video bin is next built: the OFFER/ANSWER fixes
 * the size of a running session. */
gboolean cc_mirror_factory_set_resolution (CcMirrorFactory *self,
                                           guint            width,
                                           guint            height,
                                           gdouble          framerate);

/* The resolution/framerate/bitrate the OFFER must advertise so it matches what
 * the pipeline will send (advertise-what-you-send). Read at OFFER-build time,
 * before the ANSWER: yields the manual override if set, else the 1080p default.
 * Any out pointer may be NULL. */
void cc_mirror_factory_get_offer_envelope (CcMirrorFactory *self,
                                           guint           *out_width,
                                           guint           *out_height,
                                           guint           *out_framerate,
                                           gint            *out_max_bitrate);

/* Stop streaming: the RTCP timer + feedback watch are removed first, then
 * pipelines -> GST_STATE_NULL (joins the streaming threads), then the UDP
 * socket is closed. Idempotent; also run on finalize. */
void cc_mirror_factory_stop (CcMirrorFactory *self);

/* Enable/disable the audio pipeline for subsequent starts (default enabled).
 * Used by the sink when opusenc is missing: the mirror then runs video-only
 * regardless of what the ANSWER negotiated. */
void cc_mirror_factory_set_audio_enabled (CcMirrorFactory *self,
                                          gboolean         enabled);

G_END_DECLS
