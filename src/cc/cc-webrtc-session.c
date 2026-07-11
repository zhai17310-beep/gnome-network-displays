/* cc-webrtc-session.c
 *
 * Wired Cast Streaming ("mirroring") negotiation: owns the per-session context,
 * sends the OFFER over the CASTV2 webrtc namespace and handles the ANSWER. The
 * pure JSON build/parse it drives lives in cc-webrtc.c.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "cc-webrtc.h"
#include "cc-ctrl.h"
#include "cc-comm.h"
#include "cc-common.h"
#include "cc-mirror-factory.h"
#include "../nd-media-encoders.h"

struct _CcWebrtc
{
  /* Two video codecs are offered (H.264 preferred, VP8 fallback) plus Opus
   * audio; the receiver selects one video codec in the ANSWER. @have_h264 is
   * FALSE when no local H.264 encoder exists, in which case only VP8 is offered
   * (h264_video is left unused). */
  gboolean       have_h264;
  CcWebrtcStream h264_video;
  CcWebrtcStream vp8_video;
  CcWebrtcStream audio;

  gchar         *transport_id;
  gint           seq_num_counter;
  gint           pending_seq_num; /* seqNum of the outstanding OFFER; -1 when none */
  guint          answer_timeout_id;

  /* Phase 1 output — kept for the later media/RTCP phases. */
  gboolean negotiated;
  guint16  udp_port;
  GArray  *send_indexes;   /* gint */
  GArray  *answer_ssrcs;   /* guint32 */

  /* Receiver's advertised display (answer.display.dimensions); 0 when the
   * ANSWER omits it. Passed to the mirror factory to pick the send resolution
   * (default 1080p). */
  guint   display_width;
  guint   display_height;
  gdouble display_framerate;
};

/* The mirror path offers H.264 (preferred) alongside VP8 when it can actually
 * encode it, so a receiver that prefers H.264 never selects a stream we cannot
 * produce (a wrong mapping is a black screen); a receiver that prefers VP8 still
 * gets it. By default only vah264enc qualifies: it alone runs without h264parse,
 * which inserts the access-unit delimiters receivers reject. GND_CC_H264=1 also
 * offers vaapih264enc and x264enc; GND_CC_H264=0 turns H.264 off (VP8 only). */
static gboolean
cc_webrtc_h264_encoder_available (void)
{
  const gchar *v = g_getenv ("GND_CC_H264");

  if (v != NULL && (g_strcmp0 (v, "0") == 0 || g_ascii_strcasecmp (v, "off") == 0 ||
                    g_ascii_strcasecmp (v, "false") == 0))
    return FALSE;

  if (nd_media_element_present ("vah264enc"))
    return TRUE;

  return v != NULL &&
         (nd_media_element_present ("vaapih264enc") || nd_media_element_present ("x264enc"));
}

#define CC_WEBRTC_ANSWER_TIMEOUT_S 4   /* openscreen sender timeout (§2) */

CcWebrtc *
cc_webrtc_new (void)
{
  CcWebrtc *webrtc = g_new0 (CcWebrtc, 1);

  webrtc->pending_seq_num = -1;

  return webrtc;
}

void
cc_webrtc_free (CcWebrtc *webrtc)
{
  if (webrtc == NULL)
    return;

  if (webrtc->answer_timeout_id)
    g_source_remove (webrtc->answer_timeout_id);

  g_clear_pointer (&webrtc->transport_id, g_free);
  g_clear_pointer (&webrtc->send_indexes, g_array_unref);
  g_clear_pointer (&webrtc->answer_ssrcs, g_array_unref);
  g_free (webrtc);
}

static gchar *
cc_webrtc_join_ints (GArray *a, gboolean as_uint)
{
  g_autoptr(GString) s = NULL;

  if (a == NULL || a->len == 0)
    return g_strdup ("");

  s = g_string_new (NULL);
  for (guint i = 0; i < a->len; i++)
    {
      if (i)
        g_string_append_c (s, ',');
      if (as_uint)
        g_string_append_printf (s, "%u", g_array_index (a, guint32, i));
      else
        g_string_append_printf (s, "%d", g_array_index (a, gint, i));
    }

  return g_string_free (g_steal_pointer (&s), FALSE);
}

static gboolean
cc_webrtc_answer_timeout_cb (gpointer userdata)
{
  CcCtrl *ctrl = (CcCtrl *) userdata;
  CcWebrtc *webrtc = ctrl->webrtc;
  GError *error;

  if (webrtc == NULL)
    return G_SOURCE_REMOVE;

  /* the source is firing now; don't let cc_webrtc_free() try to remove it */
  webrtc->answer_timeout_id = 0;

  if (webrtc->pending_seq_num < 0 || webrtc->negotiated)
    return G_SOURCE_REMOVE;

  error = g_error_new (CC_ERROR, CC_ERROR_APP_COMMUNICATION_FAILED,
                       "Cast mirroring ANSWER timed out (seqNum=%d)",
                       webrtc->pending_seq_num);
  g_warning ("CcWebrtc: %s", error->message);
  webrtc->pending_seq_num = -1;

  cc_ctrl_error_close_connection_cb (ctrl, error);

  return G_SOURCE_REMOVE;
}

gboolean
cc_webrtc_send_offer (CcCtrl *ctrl, const gchar *transport_id)
{
  CcWebrtc *webrtc = ctrl->webrtc;
  gint seq;

  g_autofree gchar *json = NULL;

  g_assert (webrtc != NULL);

  /* One OFFER per negotiation. The receiver emits several RECEIVER_STATUS
   * updates as the app starts, and each would otherwise re-enter here; ignore
   * repeats while an OFFER is outstanding or already negotiated. */
  if (webrtc->pending_seq_num >= 0 || webrtc->negotiated)
    return TRUE;

  g_free (webrtc->transport_id);
  webrtc->transport_id = g_strdup (transport_id);

  /* Fixed OFFER indexes: h264=0 (only when locally encodable), vp8=1, audio=2.
   * Gaps are fine (openscreen's own example skips an index); the receiver echoes
   * whichever it accepts. */
  webrtc->have_h264 = cc_webrtc_h264_encoder_available ();

  if (!cc_webrtc_stream_init_random (&webrtc->vp8_video, CC_WEBRTC_CODEC_VP8, 1) ||
      !cc_webrtc_stream_init_random (&webrtc->audio, CC_WEBRTC_CODEC_OPUS, 2) ||
      (webrtc->have_h264 &&
       !cc_webrtc_stream_init_random (&webrtc->h264_video, CC_WEBRTC_CODEC_H264, 0)))
    {
      g_warning ("CcWebrtc: Failed to generate stream key material");
      return FALSE;
    }

  /* Advertise exactly what the mirror factory will send (advertise-what-you-send):
   * the manual override if set, else the 1080p default. Both video streams share
   * the envelope — the receiver may pick either codec. Zero (no factory yet)
   * leaves the default envelope in cc_webrtc_build_stream_node. */
  {
    guint aw = 0, ah = 0, afps = 0;
    gint abr = 0;

    if (ctrl->mirror_factory != NULL)
      cc_mirror_factory_get_offer_envelope (ctrl->mirror_factory, &aw, &ah, &afps, &abr);

    webrtc->vp8_video.adv_width = aw;
    webrtc->vp8_video.adv_height = ah;
    webrtc->vp8_video.adv_framerate = afps;
    webrtc->vp8_video.adv_max_bitrate = abr;

    webrtc->h264_video.adv_width = aw;
    webrtc->h264_video.adv_height = ah;
    webrtc->h264_video.adv_framerate = afps;
    webrtc->h264_video.adv_max_bitrate = abr;

    g_debug ("CcWebrtc: OFFER video envelope %ux%u@%u %d bps (%s)",
             aw, ah, afps, abr,
             (aw > 1920 || ah > 1080 || afps > 30) ? "widened" : "default");
  }

  seq = ++webrtc->seq_num_counter;
  webrtc->pending_seq_num = seq;

  json = cc_webrtc_build_offer (webrtc->have_h264 ? &webrtc->h264_video : NULL,
                                &webrtc->vp8_video,
                                &webrtc->audio,
                                seq);

  /* Defensive: never leak a prior timer even if a caller re-armed. */
  g_clear_handle_id (&webrtc->answer_timeout_id, g_source_remove);

  /* Not the OFFER itself: it carries the media keys. */
  g_debug ("CcWebrtc: Sending OFFER (seqNum=%d) to %s", seq, transport_id);

  if (!cc_comm_send_request (&ctrl->comm,
                             (gchar *) transport_id,
                             CC_MESSAGE_TYPE_WEBRTC,
                             json))
    {
      g_warning ("CcWebrtc: Failed to send OFFER");
      webrtc->pending_seq_num = -1;
      return FALSE;
    }

  webrtc->answer_timeout_id = g_timeout_add_seconds (CC_WEBRTC_ANSWER_TIMEOUT_S,
                                                     cc_webrtc_answer_timeout_cb,
                                                     ctrl);

  return TRUE;
}

void
cc_webrtc_handle_answer (CcCtrl *ctrl, const gchar *payload)
{
  CcWebrtc *webrtc = ctrl->webrtc;
  CcWebrtcAnswer answer = { 0 };
  CcWebrtcStream *video = NULL;   /* the accepted video stream (H.264 or VP8) */
  gboolean audio_accepted = FALSE;

  g_autoptr(GError) error = NULL;
  g_autofree gchar *send_indexes_str = NULL;
  g_autofree gchar *ssrcs_str = NULL;

  if (webrtc == NULL || webrtc->pending_seq_num < 0)
    {
      g_debug ("CcWebrtc: Ignoring ANSWER (no OFFER outstanding)");
      return;
    }

  if (!cc_webrtc_parse_answer (payload, webrtc->pending_seq_num, &answer, &error))
    {
      /* malformed or a stale/other seqNum — keep waiting for the real ANSWER */
      g_warning ("CcWebrtc: Discarding ANSWER: %s", error ? error->message : "parse error");
      cc_webrtc_answer_clear (&answer);
      return;
    }

  g_clear_handle_id (&webrtc->answer_timeout_id, g_source_remove);
  webrtc->pending_seq_num = -1;

  if (!answer.ok)
    {
      GError *err = g_error_new (CC_ERROR, CC_ERROR_ERROR_MSG_RECEIVED,
                                 "Cast mirroring ANSWER error %d: %s",
                                 answer.error_code,
                                 answer.error_desc ? answer.error_desc : "(no description)");
      g_warning ("CcWebrtc: %s", err->message);
      cc_webrtc_answer_clear (&answer);
      cc_ctrl_error_close_connection_cb (ctrl, err);
      return;
    }

  /* A result:"ok" ANSWER can still be unusable: without a UDP port or any
   * accepted stream there is nowhere/nothing to send. Same path as a
   * receiver-reported error. */
  if (answer.udp_port == 0 || answer.send_indexes == NULL || answer.send_indexes->len == 0)
    {
      GError *err = g_error_new (CC_ERROR, CC_ERROR_ERROR_MSG_RECEIVED,
                                 "Cast mirroring ANSWER is unusable: udpPort=%u with %u accepted streams",
                                 answer.udp_port,
                                 answer.send_indexes ? answer.send_indexes->len : 0);
      g_warning ("CcWebrtc: %s", err->message);
      cc_webrtc_answer_clear (&answer);
      cc_ctrl_error_close_connection_cb (ctrl, err);
      return;
    }

  /* sendIndexes lists which OFFER stream indexes the receiver accepted;
   * ssrcs[] is parallel to it and carries the receiver's RTCP SSRC for each
   * accepted stream (needed by the RTCP feedback loop, see cc-cast-rtcp).
   * The receiver selects exactly one of the two offered video codecs; drive the
   * encoder choice strictly from the accepted index (a wrong mapping is a black
   * screen). The first accepted video index wins. */
  for (guint i = 0; i < answer.send_indexes->len; i++)
    {
      gint idx = g_array_index (answer.send_indexes, gint, i);
      guint32 recv_ssrc = 0;

      if (answer.ssrcs != NULL && i < answer.ssrcs->len)
        recv_ssrc = g_array_index (answer.ssrcs, guint32, i);

      if (webrtc->have_h264 && idx == webrtc->h264_video.index)
        {
          webrtc->h264_video.receiver_ssrc = recv_ssrc;
          if (video == NULL)
            video = &webrtc->h264_video;
        }
      else if (idx == webrtc->vp8_video.index)
        {
          webrtc->vp8_video.receiver_ssrc = recv_ssrc;
          if (video == NULL)
            video = &webrtc->vp8_video;
        }
      else if (idx == webrtc->audio.index)
        {
          audio_accepted = TRUE;
          webrtc->audio.receiver_ssrc = recv_ssrc;
        }
    }

  send_indexes_str = cc_webrtc_join_ints (answer.send_indexes, FALSE);
  ssrcs_str = cc_webrtc_join_ints (answer.ssrcs, TRUE);

  /* Mirroring without video is pointless: treat a rejected video stream as a
   * negotiation error. A rejected audio stream just means video-only. */
  if (video == NULL)
    {
      GError *err = g_error_new (CC_ERROR, CC_ERROR_ERROR_MSG_RECEIVED,
                                 "Cast mirroring ANSWER did not accept a video stream (sendIndexes=[%s])",
                                 send_indexes_str);
      g_warning ("CcWebrtc: %s", err->message);
      cc_webrtc_answer_clear (&answer);
      cc_ctrl_error_close_connection_cb (ctrl, err);
      return;
    }

  webrtc->negotiated = TRUE;
  webrtc->udp_port = answer.udp_port;
  webrtc->send_indexes = g_steal_pointer (&answer.send_indexes);
  webrtc->answer_ssrcs = g_steal_pointer (&answer.ssrcs);
  webrtc->display_width = answer.display_width;
  webrtc->display_height = answer.display_height;
  webrtc->display_framerate = answer.display_framerate;

  g_debug ("CcWebrtc: mirroring negotiated: udpPort=%u sendIndexes=[%s] ssrcs=[%s] video=%s display=%ux%u@%.2f remote=%s",
           webrtc->udp_port, send_indexes_str, ssrcs_str, video->codec_name,
           webrtc->display_width, webrtc->display_height, webrtc->display_framerate,
           ctrl->comm.remote_address ? ctrl->comm.remote_address : "?");

  if (!audio_accepted)
    g_message ("CcWebrtc: Receiver did not accept the audio stream; mirroring video-only");

  cc_webrtc_answer_clear (&answer);

  /* Phase 3: start the media sender — encode, encrypt and RTP-send both
   * streams to the negotiated receiver port. The factory was created (and its
   * create-source signals wired) by the sink before the connection came up. */
  if (ctrl->mirror_factory == NULL)
    {
      GError *err = g_error_new (CC_ERROR, CC_ERROR_GST_PIPELINE_CREATION_FAILED,
                                 "Cast mirroring negotiated but no mirror factory is attached");
      g_warning ("CcWebrtc: %s", err->message);
      cc_ctrl_error_close_connection_cb (ctrl, err);
      return;
    }

  if (ctrl->comm.remote_address == NULL)
    {
      GError *err = g_error_new (CC_ERROR, CC_ERROR_APP_COMMUNICATION_FAILED,
                                 "Cast mirroring negotiated but the remote address is unknown");
      g_warning ("CcWebrtc: %s", err->message);
      cc_ctrl_error_close_connection_cb (ctrl, err);
      return;
    }

  {
    GError *start_error = NULL;

    if (!cc_mirror_factory_start (ctrl->mirror_factory,
                                  ctrl->comm.remote_address,
                                  webrtc->udp_port,
                                  video,
                                  audio_accepted ? &webrtc->audio : NULL,
                                  webrtc->display_width,
                                  webrtc->display_height,
                                  webrtc->display_framerate,
                                  &start_error))
      {
        if (start_error == NULL)
          start_error = g_error_new (CC_ERROR, CC_ERROR_GST_PIPELINE_CREATION_FAILED,
                                     "Failed to start the Cast mirror media sender");
        g_warning ("CcWebrtc: %s", start_error->message);
        cc_ctrl_error_close_connection_cb (ctrl, start_error);
        return;
      }
  }

  /* Only a running mirror outlives a lost cast channel (see
   * cc_ctrl_error_close_connection_cb), so enter MIRRORING once it has
   * started: a failure before this point ends the session with an error. */
  ctrl->state = CC_CTRL_STATE_MIRRORING;
}
