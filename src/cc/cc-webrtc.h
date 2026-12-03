/* cc-webrtc.h
 *
 * Cast Streaming ("mirroring") OFFER/ANSWER negotiation over the existing
 * CASTV2 control channel (urn:x-cast:com.google.cast.webrtc). Phase 1: build
 * and send the OFFER, parse the ANSWER (udpPort / sendIndexes / ssrcs). No RTP,
 * crypto or GStreamer pipeline lives here.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib-object.h>
#include <json-glib-1.0/json-glib/json-glib.h>

G_BEGIN_DECLS

/* cc-ctrl.h owns the control-channel state machine; the wired functions below
 * operate on it. Forward-declared to avoid a circular include. */
typedef struct _CcCtrl CcCtrl;

/* Codec of an offered stream. The mirror path offers two video codecs (H.264
 * preferred, VP8 fallback) plus Opus audio; the receiver picks one video codec
 * and reports the accepted OFFER index in the ANSWER's sendIndexes. */
typedef enum {
  CC_WEBRTC_CODEC_H264,   /* video, rtpPayloadType 101, "h264" */
  CC_WEBRTC_CODEC_VP8,    /* video, rtpPayloadType 100, "vp8"  */
  CC_WEBRTC_CODEC_OPUS,   /* audio, rtpPayloadType 96,  "opus" */
} CcWebrtcCodec;

/* One offered stream (audio or video). The random per-stream ssrc/key/iv are
 * kept so later phases (RTP + AES-128-CTR) can reuse them. */
typedef struct
{
  gint         index;
  gboolean     is_video;
  const gchar *codec_name;      /* "h264"/"vp8" (video) / "opus" (audio) */
  gint         rtp_payload_type;
  gint         rtp_timebase;    /* 90000 video, 48000 audio */
  guint32      ssrc;
  /* The receiver's RTCP SSRC for this stream, from the ANSWER's ssrcs[]
   * (parallel to sendIndexes[]). 0 until negotiated; used by the RTCP phase
   * to validate the feedback SSRC pairing. */
  guint32 receiver_ssrc;
  guint8  aes_key[16];
  guint8  aes_iv_mask[16];
  /* Video only: the resolution/framerate/bitrate the OFFER advertises, matching
   * what the mirror factory will actually send (advertise-what-you-send). All
   * zero — the default for Automatic and any <=1080p@30 mode — advertises the
   * proven 1080p + 720p-fallback envelope; a manual override above it advertises
   * exactly that one mode instead. */
  guint adv_width;
  guint adv_height;
  guint adv_framerate;
  gint  adv_max_bitrate;
} CcWebrtcStream;

/* Parsed ANSWER. On result:"ok", @ok is TRUE and udp_port/send_indexes/ssrcs
 * are filled; on result:"error", @ok is FALSE and error_code/error_desc are
 * filled. Clear with cc_webrtc_answer_clear(). */
typedef struct
{
  gboolean ok;
  guint16  udp_port;
  GArray  *send_indexes;    /* element-type gint */
  GArray  *ssrcs;           /* element-type guint32 (receiver RTCP feedback) */
  gint     error_code;
  gchar   *error_desc;

  /* Receiver's advertised display (answer.display.dimensions), used to pick the
   * send resolution. @has_display is FALSE when the ANSWER omits it, in which
   * case the sender defaults to 1080p. */
  gboolean has_display;
  guint    display_width;
  guint    display_height;
  gdouble  display_framerate;
} CcWebrtcAnswer;

/* Opaque per-session negotiation context, owned by CcCtrl. */
typedef struct _CcWebrtc CcWebrtc;

/* User override for the Cast Streaming ("mirroring") path, read once from the
* GND_CC_MIRRORING env var and cached:
*   unset / empty                    -> CC_MIRRORING_PREF_AUTO      (runtime pre-flight decides)
*   "1" / "on" / "true" / "yes"      -> CC_MIRRORING_PREF_FORCE_ON  (always mirroring)
*   "0" / "off" / "false" / "no" / "none" -> CC_MIRRORING_PREF_FORCE_OFF (always the media receiver)
*   any other value                  -> CC_MIRRORING_PREF_AUTO, with a warning
* AUTO is the default: GND probes the receiver + local encoders and picks the
* low-latency mirroring path when both support it, else the media receiver. */
typedef enum {
  CC_MIRRORING_PREF_AUTO,
  CC_MIRRORING_PREF_FORCE_ON,
  CC_MIRRORING_PREF_FORCE_OFF,
} CcMirroringPref;

CcMirroringPref cc_mirroring_preference (void);

/* --- pure helpers (no socket, unit-testable) --- */

/* Fill @stream with codec defaults for @codec plus a cryptographically random
 * ssrc (openscreen range: audio 1..50000, video 50001..100000), aes_key and
 * aes_iv_mask. */
gboolean cc_webrtc_stream_init_random (CcWebrtcStream *stream,
                                       CcWebrtcCodec   codec,
                                       gint            index);

/* Build the OFFER envelope { type:OFFER, seqNum, offer:{ castMode,
 * supportedStreams:[…] } } as a JSON string. The video codecs are offered
 * H.264-first (preferred) then VP8; @h264_video may be NULL to offer VP8 only
 * (no local H.264 encoder). The receiver picks one video codec and reports the
 * accepted index in the ANSWER. Caller frees. */
/* TRUE when the OFFER for a send of @width x @height at @framerate advertises
 * that single mode rather than the 1080p + 720p envelope. */
gboolean cc_webrtc_offer_is_single_mode (guint width,
                                         guint height,
                                         guint framerate);

gchar *cc_webrtc_build_offer (const CcWebrtcStream *h264_video,
                              const CcWebrtcStream *vp8_video,
                              const CcWebrtcStream *audio,
                              gint                  seq_num);

/* Parse an ANSWER @json. Returns FALSE (with @error set) on a malformed
 * payload or a seqNum that does not match @expect_seq_num. Returns TRUE for a
 * well-formed ANSWER — inspect @out->ok to tell success from a receiver error.
 * @out must be zero-initialised; clear it with cc_webrtc_answer_clear(). */
gboolean cc_webrtc_parse_answer (const gchar    *json,
                                 gint            expect_seq_num,
                                 CcWebrtcAnswer *out,
                                 GError        **error);

void cc_webrtc_answer_clear (CcWebrtcAnswer *answer);

/* --- lifecycle + wired negotiation (needs a live CcCtrl) --- */

CcWebrtc *cc_webrtc_new (void);
void cc_webrtc_free (CcWebrtc *webrtc);

/* Generate the streams, build the OFFER and send it on the webrtc namespace to
 * @transport_id, arming a ~4 s ANSWER timeout. Returns FALSE on send failure. */
gboolean cc_webrtc_send_offer (CcCtrl      *ctrl,
                               const gchar *transport_id);

/* Handle a received ANSWER @payload (raw JSON). Matches seqNum, logs the
 * negotiated udpPort/sendIndexes/ssrcs and moves the ctrl to MIRRORING on
 * success; tears the connection down on a receiver error. */
void cc_webrtc_handle_answer (CcCtrl      *ctrl,
                              const gchar *payload);

G_END_DECLS
