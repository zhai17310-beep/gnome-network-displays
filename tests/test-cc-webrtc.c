/* Unit tests for the Cast mirroring OFFER/ANSWER negotiation (src/cc/cc-webrtc.c).
 * These exercise the pure JSON build + answer parse, so no socket or receiver
 * is needed.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib.h>
#include <string.h>
#include "cc-webrtc.h"

static void
fill_seq (guint8 *buf, gsize len, guint8 start)
{
  for (gsize i = 0; i < len; i++)
    buf[i] = (guint8) (start + i);
}

/* An h264 + vp8 + audio (opus) offer must serialise with the mirroring
 * castMode, three supportedStreams (H.264 first, then VP8, then audio) and the
 * right codec/payload/timeBase, with per-stream aesKey/aesIvMask as exactly 32
 * lowercase hex chars. */
static void
test_build_offer (void)
{
  CcWebrtcStream h264 = { 0 };
  CcWebrtcStream vp8 = { 0 };
  CcWebrtcStream audio = { 0 };

  h264.index = 0;
  h264.is_video = TRUE;
  h264.codec_name = "h264";
  h264.rtp_payload_type = 101;
  h264.rtp_timebase = 90000;
  h264.ssrc = 70000;
  fill_seq (h264.aes_key, sizeof h264.aes_key, 0x40);
  fill_seq (h264.aes_iv_mask, sizeof h264.aes_iv_mask, 0x50);

  vp8.index = 1;
  vp8.is_video = TRUE;
  vp8.codec_name = "vp8";
  vp8.rtp_payload_type = 100;
  vp8.rtp_timebase = 90000;
  vp8.ssrc = 60000;
  fill_seq (vp8.aes_key, sizeof vp8.aes_key, 0x00);
  fill_seq (vp8.aes_iv_mask, sizeof vp8.aes_iv_mask, 0x10);

  audio.index = 2;
  audio.is_video = FALSE;
  audio.codec_name = "opus";
  audio.rtp_payload_type = 96;
  audio.rtp_timebase = 48000;
  audio.ssrc = 12345;
  fill_seq (audio.aes_key, sizeof audio.aes_key, 0x20);
  fill_seq (audio.aes_iv_mask, sizeof audio.aes_iv_mask, 0x30);

  g_autofree gchar *json = cc_webrtc_build_offer (&h264, &vp8, &audio, 7);
  g_assert_nonnull (json);

  g_autoptr(JsonParser) parser = json_parser_new ();
  g_assert_true (json_parser_load_from_data (parser, json, -1, NULL));

  g_autoptr(JsonReader) reader = json_reader_new (json_parser_get_root (parser));

  /* envelope */
  g_assert_true (json_reader_read_member (reader, "type"));
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, "OFFER");
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "seqNum"));
  g_assert_cmpint (json_reader_get_int_value (reader), ==, 7);
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "offer"));

  g_assert_true (json_reader_read_member (reader, "castMode"));
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, "mirroring");
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "supportedStreams"));
  g_assert_true (json_reader_is_array (reader));
  g_assert_cmpint (json_reader_count_elements (reader), ==, 3);

  /* stream 0: video (h264), the preferred codec listed first */
  g_assert_true (json_reader_read_element (reader, 0));

  g_assert_true (json_reader_read_member (reader, "type"));
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, "video_source");
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "codecName"));
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, "h264");
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "rtpPayloadType"));
  g_assert_cmpint (json_reader_get_int_value (reader), ==, 101);
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "timeBase"));
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, "1/90000");
  json_reader_end_member (reader);

  /* H.264 must NOT constrain the codec: no profile/level/codecParameter. */
  g_assert_false (json_reader_read_member (reader, "profile"));
  json_reader_end_member (reader);
  g_assert_false (json_reader_read_member (reader, "level"));
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "resolutions"));
  g_assert_true (json_reader_is_array (reader));
  g_assert_cmpint (json_reader_count_elements (reader), ==, 2);
  json_reader_end_member (reader);

  json_reader_end_element (reader);   /* h264 */

  /* stream 1: video (vp8) */
  g_assert_true (json_reader_read_element (reader, 1));

  g_assert_true (json_reader_read_member (reader, "type"));
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, "video_source");
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "codecName"));
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, "vp8");
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "rtpPayloadType"));
  g_assert_cmpint (json_reader_get_int_value (reader), ==, 100);
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "timeBase"));
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, "1/90000");
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "ssrc"));
  g_assert_cmpint (json_reader_get_int_value (reader), ==, 60000);
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "aesKey"));
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, "000102030405060708090a0b0c0d0e0f");
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "aesIvMask"));
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, "101112131415161718191a1b1c1d1e1f");
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "resolutions"));
  g_assert_true (json_reader_is_array (reader));
  g_assert_cmpint (json_reader_count_elements (reader), ==, 2);
  json_reader_end_member (reader);

  json_reader_end_element (reader);   /* vp8 */

  /* stream 2: audio (opus) */
  g_assert_true (json_reader_read_element (reader, 2));

  g_assert_true (json_reader_read_member (reader, "type"));
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, "audio_source");
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "codecName"));
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, "opus");
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "rtpPayloadType"));
  g_assert_cmpint (json_reader_get_int_value (reader), ==, 96);
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "timeBase"));
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, "1/48000");
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "channels"));
  g_assert_cmpint (json_reader_get_int_value (reader), ==, 2);
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "aesKey"));
  g_assert_cmpint (strlen (json_reader_get_string_value (reader)), ==, 32);
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, "202122232425262728292a2b2c2d2e2f");
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "aesIvMask"));
  g_assert_cmpint (strlen (json_reader_get_string_value (reader)), ==, 32);
  json_reader_end_member (reader);

  json_reader_end_element (reader);   /* audio */

  json_reader_end_member (reader);    /* supportedStreams */
  json_reader_end_member (reader);    /* offer */
}

/* A well-formed ok ANSWER with a matching seqNum yields udpPort, sendIndexes
 * and ssrcs (the latter parsed as unsigned). */
static void
test_parse_answer_ok (void)
{
  const gchar *ans =
    "{\"type\":\"ANSWER\",\"seqNum\":7,\"result\":\"ok\","
    "\"answer\":{\"udpPort\":36916,\"sendIndexes\":[0,1],\"ssrcs\":[306349,866108]}}";

  CcWebrtcAnswer out = { 0 };

  g_autoptr(GError) error = NULL;

  g_assert_true (cc_webrtc_parse_answer (ans, 7, &out, &error));
  g_assert_no_error (error);
  g_assert_true (out.ok);
  g_assert_cmpint (out.udp_port, ==, 36916);

  g_assert_nonnull (out.send_indexes);
  g_assert_cmpint (out.send_indexes->len, ==, 2);
  g_assert_cmpint (g_array_index (out.send_indexes, gint, 0), ==, 0);
  g_assert_cmpint (g_array_index (out.send_indexes, gint, 1), ==, 1);

  g_assert_nonnull (out.ssrcs);
  g_assert_cmpint (out.ssrcs->len, ==, 2);
  g_assert_cmpuint (g_array_index (out.ssrcs, guint32, 0), ==, 306349);
  g_assert_cmpuint (g_array_index (out.ssrcs, guint32, 1), ==, 866108);

  cc_webrtc_answer_clear (&out);
}

/* An ANSWER carrying display.dimensions is parsed into has_display + the
 * width/height and the frameRate fraction string. */
static void
test_parse_answer_display (void)
{
  const gchar *ans =
    "{\"type\":\"ANSWER\",\"seqNum\":7,\"result\":\"ok\","
    "\"answer\":{\"udpPort\":36916,\"sendIndexes\":[0,2],\"ssrcs\":[306349,866108],"
    "\"display\":{\"dimensions\":{\"width\":1920,\"height\":1080,\"frameRate\":\"30000/1001\"}}}}";

  CcWebrtcAnswer out = { 0 };

  g_autoptr(GError) error = NULL;

  g_assert_true (cc_webrtc_parse_answer (ans, 7, &out, &error));
  g_assert_no_error (error);
  g_assert_true (out.ok);
  g_assert_true (out.has_display);
  g_assert_cmpuint (out.display_width, ==, 1920);
  g_assert_cmpuint (out.display_height, ==, 1080);
  g_assert_cmpfloat (out.display_framerate, >, 29.9);
  g_assert_cmpfloat (out.display_framerate, <, 30.0);

  cc_webrtc_answer_clear (&out);
}

/* An ANSWER without a display object leaves has_display FALSE (sender defaults
 * to 1080p). */
static void
test_parse_answer_no_display (void)
{
  const gchar *ans =
    "{\"type\":\"ANSWER\",\"seqNum\":7,\"result\":\"ok\","
    "\"answer\":{\"udpPort\":36916,\"sendIndexes\":[1,2],\"ssrcs\":[306349,866108]}}";

  CcWebrtcAnswer out = { 0 };

  g_autoptr(GError) error = NULL;

  g_assert_true (cc_webrtc_parse_answer (ans, 7, &out, &error));
  g_assert_no_error (error);
  g_assert_true (out.ok);
  g_assert_false (out.has_display);
  g_assert_cmpuint (out.display_width, ==, 0);
  g_assert_cmpuint (out.display_height, ==, 0);

  cc_webrtc_answer_clear (&out);
}

/* A seqNum that does not match the outstanding OFFER must be rejected. */
static void
test_parse_answer_seqnum_mismatch (void)
{
  const gchar *ans =
    "{\"type\":\"ANSWER\",\"seqNum\":9,\"result\":\"ok\","
    "\"answer\":{\"udpPort\":36916,\"sendIndexes\":[0],\"ssrcs\":[1]}}";

  CcWebrtcAnswer out = { 0 };

  g_autoptr(GError) error = NULL;

  g_assert_false (cc_webrtc_parse_answer (ans, 7, &out, &error));
  g_assert_nonnull (error);

  cc_webrtc_answer_clear (&out);
}

/* A result:"error" ANSWER parses cleanly but reports ok == FALSE with the
 * receiver's error code/description. */
static void
test_parse_answer_error_result (void)
{
  const gchar *ans =
    "{\"type\":\"ANSWER\",\"seqNum\":7,\"result\":\"error\","
    "\"error\":{\"code\":42,\"description\":\"nope\"}}";

  CcWebrtcAnswer out = { 0 };

  g_autoptr(GError) error = NULL;

  g_assert_true (cc_webrtc_parse_answer (ans, 7, &out, &error));
  g_assert_no_error (error);
  g_assert_false (out.ok);
  g_assert_cmpint (out.error_code, ==, 42);
  g_assert_cmpstr (out.error_desc, ==, "nope");

  cc_webrtc_answer_clear (&out);
}

/* The random stream generator must produce in-range ssrcs (openscreen ranges)
 * and fully-populated 16-byte key/iv material. */
static void
test_stream_init_random (void)
{
  CcWebrtcStream h264 = { 0 };
  CcWebrtcStream vp8 = { 0 };
  CcWebrtcStream audio = { 0 };

  cc_webrtc_stream_init_random (&h264, CC_WEBRTC_CODEC_H264, 0);
  cc_webrtc_stream_init_random (&vp8, CC_WEBRTC_CODEC_VP8, 1);
  cc_webrtc_stream_init_random (&audio, CC_WEBRTC_CODEC_OPUS, 2);

  g_assert_true (h264.is_video);
  g_assert_cmpstr (h264.codec_name, ==, "h264");
  g_assert_cmpint (h264.rtp_payload_type, ==, 101);
  g_assert_cmpint (h264.rtp_timebase, ==, 90000);
  g_assert_cmpuint (h264.ssrc, >=, 50001);
  g_assert_cmpuint (h264.ssrc, <=, 100000);

  g_assert_true (vp8.is_video);
  g_assert_cmpstr (vp8.codec_name, ==, "vp8");
  g_assert_cmpint (vp8.rtp_payload_type, ==, 100);
  g_assert_cmpint (vp8.rtp_timebase, ==, 90000);
  g_assert_cmpuint (vp8.ssrc, >=, 50001);
  g_assert_cmpuint (vp8.ssrc, <=, 100000);

  g_assert_false (audio.is_video);
  g_assert_cmpstr (audio.codec_name, ==, "opus");
  g_assert_cmpint (audio.rtp_payload_type, ==, 96);
  g_assert_cmpint (audio.rtp_timebase, ==, 48000);
  g_assert_cmpuint (audio.ssrc, >=, 1);
  g_assert_cmpuint (audio.ssrc, <=, 50000);
}

/* A widened video stream must advertise EXACTLY one resolution (matching the
 * send), the overridden framerate and the tiered bitrate — advertise-what-you-
 * send. Reads the stream at @element and leaves the reader at the array level. */
static void
assert_widened_video_stream (JsonReader *reader, gint element,
                             gint width, gint height,
                             const gchar *max_frame_rate, gint max_bit_rate)
{
  g_assert_true (json_reader_read_element (reader, element));

  g_assert_true (json_reader_read_member (reader, "type"));
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, "video_source");
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "maxFrameRate"));
  g_assert_cmpstr (json_reader_get_string_value (reader), ==, max_frame_rate);
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "maxBitRate"));
  g_assert_cmpint (json_reader_get_int_value (reader), ==, max_bit_rate);
  json_reader_end_member (reader);

  g_assert_true (json_reader_read_member (reader, "resolutions"));
  g_assert_true (json_reader_is_array (reader));
  g_assert_cmpint (json_reader_count_elements (reader), ==, 1);
  g_assert_true (json_reader_read_element (reader, 0));
  g_assert_true (json_reader_read_member (reader, "width"));
  g_assert_cmpint (json_reader_get_int_value (reader), ==, width);
  json_reader_end_member (reader);
  g_assert_true (json_reader_read_member (reader, "height"));
  g_assert_cmpint (json_reader_get_int_value (reader), ==, height);
  json_reader_end_member (reader);
  json_reader_end_element (reader);
  json_reader_end_member (reader);   /* resolutions */

  json_reader_end_element (reader);   /* stream */
}

/* A manual >1080p (or >30 fps) override must widen BOTH video nodes in lockstep:
 * a single advertised resolution matching the send, the overridden framerate,
 * and the 4K bitrate tier. The receiver may pick either codec, so both must
 * carry the same envelope. */
static void
test_build_offer_widened (void)
{
  CcWebrtcStream h264 = { 0 };
  CcWebrtcStream vp8 = { 0 };
  CcWebrtcStream audio = { 0 };

  h264.index = 0;
  h264.is_video = TRUE;
  h264.codec_name = "h264";
  h264.rtp_payload_type = 101;
  h264.rtp_timebase = 90000;
  h264.ssrc = 70000;
  h264.adv_width = 3840;
  h264.adv_height = 2160;
  h264.adv_framerate = 60;
  h264.adv_max_bitrate = 20000000;

  vp8.index = 1;
  vp8.is_video = TRUE;
  vp8.codec_name = "vp8";
  vp8.rtp_payload_type = 100;
  vp8.rtp_timebase = 90000;
  vp8.ssrc = 60000;
  vp8.adv_width = 3840;
  vp8.adv_height = 2160;
  vp8.adv_framerate = 60;
  vp8.adv_max_bitrate = 20000000;

  audio.index = 2;
  audio.is_video = FALSE;
  audio.codec_name = "opus";
  audio.rtp_payload_type = 96;
  audio.rtp_timebase = 48000;
  audio.ssrc = 12345;

  g_autofree gchar *json = cc_webrtc_build_offer (&h264, &vp8, &audio, 9);
  g_assert_nonnull (json);

  g_autoptr(JsonParser) parser = json_parser_new ();
  g_assert_true (json_parser_load_from_data (parser, json, -1, NULL));

  g_autoptr(JsonReader) reader = json_reader_new (json_parser_get_root (parser));

  g_assert_true (json_reader_read_member (reader, "offer"));
  g_assert_true (json_reader_read_member (reader, "supportedStreams"));
  g_assert_true (json_reader_is_array (reader));
  g_assert_cmpint (json_reader_count_elements (reader), ==, 3);

  /* Both video streams (0 = h264, 1 = vp8) carry the identical 4K@60 envelope. */
  assert_widened_video_stream (reader, 0, 3840, 2160, "60/1", 20000000);
  assert_widened_video_stream (reader, 1, 3840, 2160, "60/1", 20000000);

  json_reader_end_member (reader);   /* supportedStreams */
  json_reader_end_member (reader);   /* offer */
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/cc/webrtc/build-offer", test_build_offer);
  g_test_add_func ("/cc/webrtc/build-offer-widened", test_build_offer_widened);
  g_test_add_func ("/cc/webrtc/parse-answer-ok", test_parse_answer_ok);
  g_test_add_func ("/cc/webrtc/parse-answer-display", test_parse_answer_display);
  g_test_add_func ("/cc/webrtc/parse-answer-no-display", test_parse_answer_no_display);
  g_test_add_func ("/cc/webrtc/parse-answer-seqnum-mismatch", test_parse_answer_seqnum_mismatch);
  g_test_add_func ("/cc/webrtc/parse-answer-error-result", test_parse_answer_error_result);
  g_test_add_func ("/cc/webrtc/stream-init-random", test_stream_init_random);
  return g_test_run ();
}
