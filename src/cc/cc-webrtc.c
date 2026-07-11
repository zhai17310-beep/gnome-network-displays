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
#include <string.h>
#include <sys/random.h>

#include "cc-webrtc.h"
#include "cc-common.h"
#include "cc-json-helper.h"

/* Advertised video ceiling (OFFER maxBitRate). The OFFER must describe what we
 * actually send: advertising a much larger envelope (e.g. 4K/60) while sending
 * 1080p/30 makes the receiver drop the session. 8 Mbit matches the 1080p default
 * send. A manual >1080p override advertising a larger envelope is a later
 * (advertise-what-you-send) change. */
#define CC_WEBRTC_VIDEO_MAX_BITRATE 8000000

/* The OFFER's per-stream targetDelay (ms). In practice mirroring receivers (receiver
 * as measured) render VIDEO as fast as they can regardless, and schedule only
 * AUDIO at the target — so this effectively sets how far audio trails the
 * picture: too high and audio lags, too low and the jitter buffer underruns.
 * openscreen's default is 400 ms; 300 matches the measured receiver video pipeline
 * (audio led at 250, lagged at 400). GND_CC_TARGET_DELAY_MS (100-1000)
 * overrides for receivers with a different video latency. */
#define CC_WEBRTC_TARGET_DELAY_MS_DEFAULT 300

static gint
cc_webrtc_target_delay_ms (void)
{
  static gsize once = 0;
  static gint cached = CC_WEBRTC_TARGET_DELAY_MS_DEFAULT;

  if (g_once_init_enter (&once))
    {
      const gchar *env = g_getenv ("GND_CC_TARGET_DELAY_MS");

      if (env && *env)
        {
          gchar *end = NULL;
          gint64 v = g_ascii_strtoll (env, &end, 10);

          if (end != env && v >= 100 && v <= 1000)
            cached = (gint) v;
          else
            g_warning ("CcWebrtc: ignoring GND_CC_TARGET_DELAY_MS='%s' (want 100-1000 ms)", env);
        }

      g_debug ("CcWebrtc: targetDelay %d ms", cached);
      g_once_init_leave (&once, 1);
    }

  return cached;
}

gboolean
cc_webrtc_offer_is_single_mode (guint width, guint height, guint framerate)
{
  return width > 1920 || height > 1080 || framerate > 30;
}

CcMirroringPref
cc_mirroring_preference (void)
{
  static const gchar * const affirmative[] = { "1", "on", "true", "yes", NULL };
  static const gchar * const negative[] = { "0", "off", "false", "no", "none", NULL };
  static gint pref = -1;

  if (pref < 0)
    {
      const gchar *value = g_getenv ("GND_CC_MIRRORING");

      if (value == NULL || *value == '\0')
        pref = CC_MIRRORING_PREF_AUTO;
      else
        {
          g_autofree gchar *v = g_ascii_strdown (value, -1);

          if (g_strv_contains (affirmative, v))
            pref = CC_MIRRORING_PREF_FORCE_ON;
          else if (g_strv_contains (negative, v))
            pref = CC_MIRRORING_PREF_FORCE_OFF;
          else
            {
              g_warning ("GND_CC_MIRRORING: unrecognized value '%s'; using automatic selection", value);
              pref = CC_MIRRORING_PREF_AUTO;
            }
        }
    }

  return (CcMirroringPref) pref;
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
cc_webrtc_stream_init_random (CcWebrtcStream *stream, CcWebrtcCodec codec, gint index)
{
  gboolean is_video = (codec != CC_WEBRTC_CODEC_OPUS);
  guint32 ssrc;

  stream->index = index;
  stream->is_video = is_video;
  stream->receiver_ssrc = 0; /* filled in from the ANSWER's ssrcs[] */

  /* Spec RTP payload types (H264=101 / VP8=100 / Opus=96) rather than the
   * AndroidTV hack (video 96 / audio 127): confirmed accepted on-device by the
   * LGTV Living Room receiver (webrtc ANSWER result:ok). */
  switch (codec)
    {
    case CC_WEBRTC_CODEC_H264:
      stream->codec_name = "h264";
      stream->rtp_payload_type = 101;
      stream->rtp_timebase = 90000;
      break;

    case CC_WEBRTC_CODEC_VP8:
      stream->codec_name = "vp8";
      stream->rtp_payload_type = 100;
      stream->rtp_timebase = 90000;
      break;

    case CC_WEBRTC_CODEC_OPUS:
      stream->codec_name = "opus";
      stream->rtp_payload_type = 96;
      stream->rtp_timebase = 48000;
      break;

    default:
      g_return_val_if_reached (FALSE);
    }

  if (!cc_webrtc_random_ssrc (is_video ? 50001 : 1,
                              is_video ? 100000 : 50000,
                              &ssrc))
    return FALSE;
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
      /* Advertise exactly what we send. Advertising a larger envelope than we
       * send (e.g. 4K while sending 1080p) makes the receiver drop the session,
       * so the send side (cc_mirror_factory send_resolution) is computed from
       * the same values fed in here. The default — Automatic and every
       * <=1080p@30 mode — is the proven 1080p + 720p-fallback envelope; a manual
       * override above it advertises that single mode, framerate and bitrate so
       * the receiver cannot pick a fallback we are not sending.
       *
       * ownership of the array (and the nodes in it) transfers to the builder. */
      gboolean widen = cc_webrtc_offer_is_single_mode (s->adv_width, s->adv_height,
                                                       s->adv_framerate);
      GArray *resolutions = g_array_new (FALSE, FALSE, sizeof (JsonNode *));
      g_autofree gchar *max_frame_rate = NULL;
      gint max_bit_rate;

      if (widen)
        {
          JsonNode *r = cc_json_helper_build_node (
            "width", CC_JSON_TYPE_INT, (gint) s->adv_width,
            "height", CC_JSON_TYPE_INT, (gint) s->adv_height,
            NULL);
          g_array_append_val (resolutions, r);
          max_frame_rate = g_strdup_printf ("%u/1", s->adv_framerate);
          max_bit_rate = s->adv_max_bitrate;
        }
      else
        {
          const struct { gint w, h;
          } modes[] = {
            { 1920, 1080 }, { 1280, 720 },
          };

          for (gsize i = 0; i < G_N_ELEMENTS (modes); i++)
            {
              JsonNode *r = cc_json_helper_build_node (
                "width", CC_JSON_TYPE_INT, modes[i].w,
                "height", CC_JSON_TYPE_INT, modes[i].h,
                NULL);
              g_array_append_val (resolutions, r);
            }
          max_frame_rate = g_strdup ("30/1");
          max_bit_rate = CC_WEBRTC_VIDEO_MAX_BITRATE;
        }

      /* the resolution nodes are consumed (transfer full) by the builder.
       * profile/level/protection/codecParameter are omitted for BOTH video
       * codecs (openscreen's sender leaves them empty; a constraining
       * codecParameter risks an ANSWER rejection). */
      return cc_json_helper_build_node (
        "index", CC_JSON_TYPE_INT, s->index,
        "type", CC_JSON_TYPE_STRING, "video_source",
        "codecName", CC_JSON_TYPE_STRING, (gchar *) s->codec_name,
        "rtpProfile", CC_JSON_TYPE_STRING, "cast",
        "rtpPayloadType", CC_JSON_TYPE_INT, s->rtp_payload_type,
        "ssrc", CC_JSON_TYPE_INT, (gint) s->ssrc,
        "maxFrameRate", CC_JSON_TYPE_STRING, max_frame_rate,
        "timeBase", CC_JSON_TYPE_STRING, time_base,
        "maxBitRate", CC_JSON_TYPE_INT, max_bit_rate,
        "targetDelay", CC_JSON_TYPE_INT, cc_webrtc_target_delay_ms (),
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
    "targetDelay", CC_JSON_TYPE_INT, cc_webrtc_target_delay_ms (),
    "receiverRtcpEventLog", CC_JSON_TYPE_BOOLEAN, FALSE,
    "aesKey", CC_JSON_TYPE_STRING, aes_key,
    "aesIvMask", CC_JSON_TYPE_STRING, aes_iv,
    NULL);
}

gchar *
cc_webrtc_build_offer (const CcWebrtcStream *h264_video,
                       const CcWebrtcStream *vp8_video,
                       const CcWebrtcStream *audio,
                       gint                  seq_num)
{
  /* ownership of the array (and the stream nodes) transfers to the builder.
   * H.264 is listed FIRST as the preferred codec, but the receiver chooses via
   * its own preference and reports the selected video index in the ANSWER's
   * sendIndexes. */
  GArray *streams = g_array_new (FALSE, FALSE, sizeof (JsonNode *));
  JsonNode *offer;

  if (h264_video != NULL)
    {
      JsonNode *h264_node = cc_webrtc_build_stream_node (h264_video);
      g_array_append_val (streams, h264_node);
    }

  {
    JsonNode *vp8_node = cc_webrtc_build_stream_node (vp8_video);
    g_array_append_val (streams, vp8_node);
  }

  {
    JsonNode *audio_node = cc_webrtc_build_stream_node (audio);
    g_array_append_val (streams, audio_node);
  }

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

/* Read the current value as a frame rate: openscreen serialises a
 * SimpleFraction as the string "num/den" (or "num"), but a plain number is
 * tolerated too. Returns 0 on anything unparseable. */
static gdouble
cc_webrtc_read_frame_rate (JsonReader *reader)
{
  JsonNode *node = json_reader_get_value (reader);
  GType value_type;

  if (node == NULL || !JSON_NODE_HOLDS_VALUE (node))
    return 0.0;

  value_type = json_node_get_value_type (node);

  if (value_type == G_TYPE_STRING)
    {
      const gchar *s = json_node_get_string (node);
      const gchar *slash;

      if (s == NULL || *s == '\0')
        return 0.0;

      slash = strchr (s, '/');
      if (slash != NULL)
        {
          gdouble num = g_ascii_strtod (s, NULL);
          gdouble den = g_ascii_strtod (slash + 1, NULL);

          return den != 0.0 ? num / den : 0.0;
        }
      return g_ascii_strtod (s, NULL);
    }

  if (value_type == G_TYPE_INT64)
    return (gdouble) json_node_get_int (node);
  if (value_type == G_TYPE_DOUBLE)
    return json_node_get_double (node);

  return 0.0;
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

  /* Optional answer.display.dimensions {width,height,frameRate}: the receiver's
   * advertised display, used to pick the send resolution (default 1080p when
   * absent). */
  if (json_reader_read_member (reader, "display"))
    {
      if (json_reader_read_member (reader, "dimensions"))
        {
          gint w = 0, h = 0;

          if (json_reader_read_member (reader, "width"))
            w = (gint) json_reader_get_int_value (reader);
          json_reader_end_member (reader);

          if (json_reader_read_member (reader, "height"))
            h = (gint) json_reader_get_int_value (reader);
          json_reader_end_member (reader);

          if (json_reader_read_member (reader, "frameRate"))
            out->display_framerate = cc_webrtc_read_frame_rate (reader);
          json_reader_end_member (reader);

          if (w > 0 && h > 0)
            {
              out->display_width = (guint) w;
              out->display_height = (guint) h;
              out->has_display = TRUE;
            }
        }
      json_reader_end_member (reader);   /* dimensions */
    }
  json_reader_end_member (reader);       /* display */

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
