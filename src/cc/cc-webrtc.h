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

/* One offered stream (audio or video). The random per-stream ssrc/key/iv are
 * kept so later phases (RTP + AES-128-CTR) can reuse them. */
typedef struct
{
  gint         index;
  gboolean     is_video;
  const gchar *codec_name;      /* "vp8" (video) / "opus" (audio) */
  gint         rtp_payload_type;
  gint         rtp_timebase;    /* 90000 video, 48000 audio */
  guint32      ssrc;
  /* The receiver's RTCP SSRC for this stream, from the ANSWER's ssrcs[]
   * (parallel to sendIndexes[]). 0 until negotiated; used by the RTCP phase
   * to validate the feedback SSRC pairing. */
  guint32 receiver_ssrc;
  guint8  aes_key[16];
  guint8  aes_iv_mask[16];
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
} CcWebrtcAnswer;

/* Opaque per-session negotiation context, owned by CcCtrl. */
typedef struct _CcWebrtc CcWebrtc;

/* Env-var gate (checked once, cached). Returns TRUE when GND_CC_MIRRORING is
 * set, opting into the Cast Streaming path instead of the default media path. */
gboolean cc_mirroring_enabled (void);

/* --- pure helpers (no socket, unit-testable) --- */

/* Fill @stream with codec defaults for its kind plus a cryptographically
 * random ssrc (openscreen range: audio 1..50000, video 50001..100000),
 * aes_key and aes_iv_mask. */
gboolean cc_webrtc_stream_init_random (CcWebrtcStream *stream,
                                       gboolean        is_video,
                                       gint            index);

/* Build the OFFER envelope { type:OFFER, seqNum, offer:{ castMode,
 * supportedStreams:[video, audio] } } as a JSON string. Caller frees. */
gchar *cc_webrtc_build_offer (const CcWebrtcStream *video,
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
