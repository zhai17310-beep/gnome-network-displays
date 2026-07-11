/* cc-webrtc.c
 *
 * Cast Streaming ("mirroring") OFFER build + ANSWER parse. These are pure,
 * socket-free helpers (no CcCtrl / GStreamer coupling) so they are directly
 * unit-testable; the wired negotiation lives in cc-webrtc-session.c. See
 * cc-webrtc.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <errno.h>
#include <sys/random.h>

#include "cc-webrtc.h"
#include "cc-common.h"
#include "cc-json-helper.h"

gboolean
cc_mirroring_enabled (void)
{
  static gint enabled = -1;

  if (enabled < 0)
    enabled = (g_getenv ("GND_CC_MIRRORING") != NULL) ? 1 : 0;

  return enabled != 0;
}

/* --- crypto RNG (getrandom(2), same source AirPlay protocol pairing uses) --- */

static gboolean
cc_webrtc_random_bytes (guint8 *buf, gsize len)
{
  gsize off = 0;

  while (off < len)
    {
      gssize r = getrandom (buf + off, len - off, 0);
      if (r < 0)
        {
          if (errno == EINTR)
            continue;
          return FALSE;
        }
      off += (gsize) r;
    }

  return TRUE;
}

/* Random ssrc in [min, max] from a crypto-random draw. The openscreen ranges
 * (audio 1..50000, video 50001..100000) are small enough that the modulo bias
 * on a 32-bit draw is negligible for an ssrc. */
static gboolean
cc_webrtc_random_ssrc (guint32 min, guint32 max, guint32 *out)
{
  guint32 v = 0;

  if (!cc_webrtc_random_bytes ((guint8 *) &v, sizeof v))
    return FALSE;

  *out = min + (v % (max - min + 1));
  return TRUE;
}

static gchar *
cc_webrtc_hex (const guint8 *bytes, gsize len)
{
  static const gchar h[] = "0123456789abcdef";
  gchar *out = g_malloc (len * 2 + 1);

  for (gsize i = 0; i < len; i++)
    {
      out[i * 2] = h[bytes[i] >> 4];
      out[i * 2 + 1] = h[bytes[i] & 0x0f];
    }
  out[len * 2] = '\0';

  return out;
}

gboolean
cc_webrtc_stream_init_random (CcWebrtcStream *stream, gboolean is_video, gint index)
{
  guint32 ssrc;

  stream->index = index;
  stream->is_video = is_video;
  stream->receiver_ssrc = 0; /* filled in from the ANSWER's ssrcs[] */

  /* Spec RTP payload types (VP8=100 / Opus=96) rather than the AndroidTV hack
   * (video 96 / audio 127): confirmed accepted on-device by the receiverTV Living
   * Room receiver (webrtc ANSWER result:ok). */
  if (is_video)
    {
      stream->codec_name = "vp8";
      stream->rtp_payload_type = 100;
      stream->rtp_timebase = 90000;
      if (!cc_webrtc_random_ssrc (50001, 100000, &ssrc))
        return FALSE;
    }
  else
    {
      stream->codec_name = "opus";
      stream->rtp_payload_type = 96;
      stream->rtp_timebase = 48000;
      if (!cc_webrtc_random_ssrc (1, 50000, &ssrc))
        return FALSE;
    }
  stream->ssrc = ssrc;

  /* An all-zero key/IV would silently ship weak media encryption in a later
   * phase, so a getrandom() failure must abort the OFFER. */
  if (!cc_webrtc_random_bytes (stream->aes_key, sizeof stream->aes_key) ||
      !cc_webrtc_random_bytes (stream->aes_iv_mask, sizeof stream->aes_iv_mask))
    return FALSE;

  return TRUE;
}

/* --- OFFER build --- */

static JsonNode *
cc_webrtc_build_stream_node (const CcWebrtcStream *s)
{
  g_autofree gchar *aes_key = cc_webrtc_hex (s->aes_key, sizeof s->aes_key);
  g_autofree gchar *aes_iv = cc_webrtc_hex (s->aes_iv_mask, sizeof s->aes_iv_mask);
  g_autofree gchar *time_base = g_strdup_printf ("1/%d", s->rtp_timebase);

  if (s->is_video)
    {
      /* ownership of the array (and the nodes in it) transfers to the builder */
      GArray *resolutions = g_array_new (FALSE, FALSE, sizeof (JsonNode *));
      JsonNode *r720 = cc_json_helper_build_node (
        "width", CC_JSON_TYPE_INT, 1280,
        "height", CC_JSON_TYPE_INT, 720,
        NULL);
      JsonNode *r360 = cc_json_helper_build_node (
        "width", CC_JSON_TYPE_INT, 640,
        "height", CC_JSON_TYPE_INT, 360,
        NULL);

      g_array_append_val (resolutions, r720);
      g_array_append_val (resolutions, r360);

      /* the resolution nodes are consumed (transfer full) by the builder */
      return cc_json_helper_build_node (
        "index", CC_JSON_TYPE_INT, s->index,
        "type", CC_JSON_TYPE_STRING, "video_source",
        "codecName", CC_JSON_TYPE_STRING, (gchar *) s->codec_name,
        "rtpProfile", CC_JSON_TYPE_STRING, "cast",
        "rtpPayloadType", CC_JSON_TYPE_INT, s->rtp_payload_type,
        "ssrc", CC_JSON_TYPE_INT, (gint) s->ssrc,
        "maxFrameRate", CC_JSON_TYPE_STRING, "30000/1001",
        "timeBase", CC_JSON_TYPE_STRING, time_base,
        "maxBitRate", CC_JSON_TYPE_INT, 5000000,
        "targetDelay", CC_JSON_TYPE_INT, 400,
        "receiverRtcpEventLog", CC_JSON_TYPE_BOOLEAN, FALSE,
        "aesKey", CC_JSON_TYPE_STRING, aes_key,
        "aesIvMask", CC_JSON_TYPE_STRING, aes_iv,
        "resolutions", CC_JSON_TYPE_ARRAY_OBJECT, resolutions,
        NULL);
    }

  return cc_json_helper_build_node (
    "index", CC_JSON_TYPE_INT, s->index,
    "type", CC_JSON_TYPE_STRING, "audio_source",
    "codecName", CC_JSON_TYPE_STRING, (gchar *) s->codec_name,
    "rtpProfile", CC_JSON_TYPE_STRING, "cast",
    "rtpPayloadType", CC_JSON_TYPE_INT, s->rtp_payload_type,
    "ssrc", CC_JSON_TYPE_INT, (gint) s->ssrc,
    "bitRate", CC_JSON_TYPE_INT, 124000,
    "timeBase", CC_JSON_TYPE_STRING, time_base,
    "channels", CC_JSON_TYPE_INT, 2,
    "targetDelay", CC_JSON_TYPE_INT, 400,
    "receiverRtcpEventLog", CC_JSON_TYPE_BOOLEAN, FALSE,
    "aesKey", CC_JSON_TYPE_STRING, aes_key,
    "aesIvMask", CC_JSON_TYPE_STRING, aes_iv,
    NULL);
}

gchar *
cc_webrtc_build_offer (const CcWebrtcStream *video,
                       const CcWebrtcStream *audio,
                       gint                  seq_num)
{
  /* ownership of the array (and the stream nodes) transfers to the builder */
  GArray *streams = g_array_new (FALSE, FALSE, sizeof (JsonNode *));
  JsonNode *video_node = cc_webrtc_build_stream_node (video);
  JsonNode *audio_node = cc_webrtc_build_stream_node (audio);
  JsonNode *offer;

  g_array_append_val (streams, video_node);
  g_array_append_val (streams, audio_node);

  offer = cc_json_helper_build_node (
    "castMode", CC_JSON_TYPE_STRING, "mirroring",
    "supportedStreams", CC_JSON_TYPE_ARRAY_OBJECT, streams,
    NULL);

  return cc_json_helper_build_string (
    "type", CC_JSON_TYPE_STRING, "OFFER",
    "seqNum", CC_JSON_TYPE_INT, seq_num,
    "offer", CC_JSON_TYPE_OBJECT, offer,
    NULL);
}

/* --- ANSWER parse --- */

static void
cc_webrtc_read_int_array (JsonReader *reader, const gchar *member, GArray *out, gboolean as_uint)
{
  if (json_reader_read_member (reader, member))
    {
      gint n = json_reader_count_elements (reader);

      for (gint i = 0; i < n; i++)
        {
          if (json_reader_read_element (reader, i))
            {
              gint64 v = json_reader_get_int_value (reader);
              if (as_uint)
                {
                  guint32 u = (guint32) v;
                  g_array_append_val (out, u);
                }
              else
                {
                  gint s = (gint) v;
                  g_array_append_val (out, s);
                }
            }
          json_reader_end_element (reader);
        }
    }
  json_reader_end_member (reader);
}

gboolean
cc_webrtc_parse_answer (const gchar    *json,
                        gint            expect_seq_num,
                        CcWebrtcAnswer *out,
                        GError        **error)
{
  g_autoptr(JsonParser) parser = json_parser_new ();
  g_autoptr(JsonReader) reader = NULL;
  gint seq;
  const gchar *result = NULL;

  memset (out, 0, sizeof *out);

  if (!json_parser_load_from_data (parser, json, -1, error))
    return FALSE;

  reader = json_reader_new (json_parser_get_root (parser));

  /* seqNum must match the OFFER we are waiting on */
  if (!json_reader_read_member (reader, "seqNum"))
    {
      json_reader_end_member (reader);
      g_set_error (error, CC_ERROR, CC_ERROR_ERROR_MSG_RECEIVED,
                   "ANSWER has no seqNum");
      return FALSE;
    }
  seq = (gint) json_reader_get_int_value (reader);
  json_reader_end_member (reader);

  if (seq != expect_seq_num)
    {
      g_set_error (error, CC_ERROR, CC_ERROR_ERROR_MSG_RECEIVED,
                   "ANSWER seqNum %d does not match expected %d", seq, expect_seq_num);
      return FALSE;
    }

  if (json_reader_read_member (reader, "result"))
    result = json_reader_get_string_value (reader);
  json_reader_end_member (reader);

  if (g_strcmp0 (result, "ok") != 0)
    {
      /* well-formed, but the receiver rejected the offer */
      out->ok = FALSE;

      if (json_reader_read_member (reader, "error"))
        {
          if (json_reader_read_member (reader, "code"))
            out->error_code = (gint) json_reader_get_int_value (reader);
          json_reader_end_member (reader);

          if (json_reader_read_member (reader, "description"))
            out->error_desc = g_strdup (json_reader_get_string_value (reader));
          json_reader_end_member (reader);
        }
      json_reader_end_member (reader);

      return TRUE;
    }

  out->ok = TRUE;

  if (!json_reader_read_member (reader, "answer"))
    {
      json_reader_end_member (reader);
      g_set_error (error, CC_ERROR, CC_ERROR_ERROR_MSG_RECEIVED,
                   "ANSWER result:ok but no answer object");
      return FALSE;
    }

  if (json_reader_read_member (reader, "udpPort"))
    out->udp_port = (guint16) json_reader_get_int_value (reader);
  json_reader_end_member (reader);

  out->send_indexes = g_array_new (FALSE, FALSE, sizeof (gint));
  cc_webrtc_read_int_array (reader, "sendIndexes", out->send_indexes, FALSE);

  out->ssrcs = g_array_new (FALSE, FALSE, sizeof (guint32));
  cc_webrtc_read_int_array (reader, "ssrcs", out->ssrcs, TRUE);

  json_reader_end_member (reader);   /* answer */

  return TRUE;
}

void
cc_webrtc_answer_clear (CcWebrtcAnswer *answer)
{
  g_clear_pointer (&answer->send_indexes, g_array_unref);
  g_clear_pointer (&answer->ssrcs, g_array_unref);
  g_clear_pointer (&answer->error_desc, g_free);
}
