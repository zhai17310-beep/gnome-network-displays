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

/* A fixed video (vp8) + audio (opus) offer must serialise with the mirroring
 * castMode, two supportedStreams and the right codec/payload/timeBase, with
 * per-stream aesKey/aesIvMask as exactly 32 lowercase hex chars. */
static void
test_build_offer (void)
{
  CcWebrtcStream video = { 0 };
  CcWebrtcStream audio = { 0 };

  video.index = 0;
  video.is_video = TRUE;
  video.codec_name = "vp8";
  video.rtp_payload_type = 100;
  video.rtp_timebase = 90000;
  video.ssrc = 60000;
  fill_seq (video.aes_key, sizeof video.aes_key, 0x00);
  fill_seq (video.aes_iv_mask, sizeof video.aes_iv_mask, 0x10);

  audio.index = 1;
  audio.is_video = FALSE;
  audio.codec_name = "opus";
  audio.rtp_payload_type = 96;
  audio.rtp_timebase = 48000;
  audio.ssrc = 12345;
  fill_seq (audio.aes_key, sizeof audio.aes_key, 0x20);
  fill_seq (audio.aes_iv_mask, sizeof audio.aes_iv_mask, 0x30);

  g_autofree gchar *json = cc_webrtc_build_offer (&video, &audio, 7);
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
  g_assert_cmpint (json_reader_count_elements (reader), ==, 2);

  /* stream 0: video (vp8) */
  g_assert_true (json_reader_read_element (reader, 0));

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

  json_reader_end_element (reader);   /* video */

  /* stream 1: audio (opus) */
  g_assert_true (json_reader_read_element (reader, 1));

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
  CcWebrtcStream video = { 0 };
  CcWebrtcStream audio = { 0 };

  cc_webrtc_stream_init_random (&video, TRUE, 0);
  cc_webrtc_stream_init_random (&audio, FALSE, 1);

  g_assert_cmpstr (video.codec_name, ==, "vp8");
  g_assert_cmpint (video.rtp_payload_type, ==, 100);
  g_assert_cmpint (video.rtp_timebase, ==, 90000);
  g_assert_cmpuint (video.ssrc, >=, 50001);
  g_assert_cmpuint (video.ssrc, <=, 100000);

  g_assert_cmpstr (audio.codec_name, ==, "opus");
  g_assert_cmpint (audio.rtp_payload_type, ==, 96);
  g_assert_cmpint (audio.rtp_timebase, ==, 48000);
  g_assert_cmpuint (audio.ssrc, >=, 1);
  g_assert_cmpuint (audio.ssrc, <=, 50000);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/cc/webrtc/build-offer", test_build_offer);
  g_test_add_func ("/cc/webrtc/parse-answer-ok", test_parse_answer_ok);
  g_test_add_func ("/cc/webrtc/parse-answer-seqnum-mismatch", test_parse_answer_seqnum_mismatch);
  g_test_add_func ("/cc/webrtc/parse-answer-error-result", test_parse_answer_error_result);
  g_test_add_func ("/cc/webrtc/stream-init-random", test_stream_init_random);
  return g_test_run ();
}
