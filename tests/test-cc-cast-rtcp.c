/* Unit tests for the Cast mirroring RTCP module (src/cc/cc-cast-rtcp.c):
 * Sender Report builder, compound receiver-feedback parser, NTP timestamp
 * helper and 8-bit frame-id expansion. Pure, socket-free and GStreamer-free.
 * Byte layouts hand-computed from openscreen impl/rtcp_common.cc,
 * impl/sender_report_builder.cc, impl/compound_rtcp_parser.cc and
 * impl/rtp_defines.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib.h>
#include <string.h>
#include "cc-cast-rtcp.h"

/* --- NTP timestamp helper --- */

static void
test_ntp_timestamp (void)
{
  guint64 ntp;

  /* Anchor at the Unix epoch, 0.5 s elapsed: seconds = the 1900->1970 delta
   * (2208988800 = 0x83AA7E80), fraction = 2^31 (0.5 * 2^32) exactly. */
  ntp = cc_cast_rtcp_ntp_timestamp (0, 500000);
  g_assert_cmpuint (cc_cast_rtcp_ntp_seconds (ntp), ==, 0x83AA7E80u);
  g_assert_cmpuint (cc_cast_rtcp_ntp_fraction (ntp), ==, 0x80000000u);

  /* Elapsed whole seconds go into the seconds part; the remainder into the
   * fraction. */
  ntp = cc_cast_rtcp_ntp_timestamp (10, 1500000);
  g_assert_cmpuint (cc_cast_rtcp_ntp_seconds (ntp), ==, 0x83AA7E80u + 10 + 1);
  g_assert_cmpuint (cc_cast_rtcp_ntp_fraction (ntp), ==, 0x80000000u);

  /* Zero elapsed: zero fraction. */
  ntp = cc_cast_rtcp_ntp_timestamp (100, 0);
  g_assert_cmpuint (cc_cast_rtcp_ntp_seconds (ntp), ==, 0x83AA7E80u + 100);
  g_assert_cmpuint (cc_cast_rtcp_ntp_fraction (ntp), ==, 0);

  /* 1/4 s = 0x40000000 in 2^-32 units. */
  ntp = cc_cast_rtcp_ntp_timestamp (0, 250000);
  g_assert_cmpuint (cc_cast_rtcp_ntp_fraction (ntp), ==, 0x40000000u);
}

/* --- frame-id expansion (openscreen ExpandedValueBase semantics) --- */

static void
test_expand_frame_id (void)
{
  /* Same 256-window: wire byte equal to / below the max's low byte. */
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id (300, 0x2C), ==, 300); /* 300 = 0x12C */
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id (300, 0x00), ==, 256);
  /* Wire byte above the max's low byte: previous 256-window. */
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id (300, 0x2D), ==, 45);
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id (255, 0xFF), ==, 255);
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id (255, 0x00), ==, 0);
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id (256, 0x00), ==, 256);

  /* Session start: nothing sent (max = -1), the receiver reports the
   * "leader" checkpoint 0xFF, which must expand to -1, not 255. */
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id (-1, 0xFF), ==, -1);
  /* First frame sent (max = 0), receiver still has nothing: -1 again. */
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id (0, 0xFF), ==, -1);
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id (0, 0x00), ==, 0);
}

static void
test_expand_frame_id_gt (void)
{
  /* Smallest value strictly greater than the bound with the wire low byte. */
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id_gt (5, 0x06), ==, 6);
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id_gt (5, 0x05), ==, 261);
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id_gt (5, 0x04), ==, 260);
  /* Wrap at the 255 -> 256 boundary. */
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id_gt (255, 0x00), ==, 256);
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id_gt (255, 0x01), ==, 257);
  /* NACKs right after the leader checkpoint. */
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id_gt (-1, 0x00), ==, 0);
  g_assert_cmpint (cc_cast_rtcp_expand_frame_id_gt (-1, 0x05), ==, 5);
}

/* --- Sender Report builder --- */

/* Exact wire bytes for fixed inputs, per the openscreen layout: common header
 * (V=2, count 0, PT 200, length 6 words), then SSRC, 64-bit NTP, RTP
 * timestamp, packet count, octet count. No report block. */
static void
test_sender_report_bytes (void)
{
  static const guint8 expect[CC_CAST_RTCP_SENDER_REPORT_SIZE] = {
    0x80, 0xC8, 0x00, 0x06,       /* V=2 count=0 | PT 200 | 24/4 words */
    0x01, 0x02, 0x03, 0x04,       /* sender SSRC */
    0x83, 0xAA, 0x7E, 0x80,       /* NTP seconds (1 Jan 1970) */
    0x80, 0x00, 0x00, 0x00,       /* NTP fraction (0.5 s) */
    0x11, 0x22, 0x33, 0x44,       /* RTP timestamp */
    0x00, 0x00, 0x00, 0x63,       /* packet count (99) */
    0x00, 0x01, 0x23, 0x45,       /* octet count */
  };
  gsize len = 0;
  guint8 *sr = cc_cast_rtcp_build_sender_report (0x01020304,
                                                 0x83AA7E80u, 0x80000000u,
                                                 0x11223344u,
                                                 99, 0x00012345u,
                                                 &len);

  g_assert_nonnull (sr);
  g_assert_cmpuint (len, ==, CC_CAST_RTCP_SENDER_REPORT_SIZE);
  g_assert_cmpmem (sr, len, expect, sizeof expect);
  g_free (sr);
}

/* --- receiver feedback parser --- */

/* A hand-built compound packet: Receiver Report + 'CAST' feedback carrying a
 * checkpoint, two loss fields (one with a PID bitvector, one whole-frame
 * 0xFFFF) and a 'CST2' ACK bitvector, then a Picture Loss Indication. */
static void
test_parse_feedback_compound (void)
{
  static const guint8 pkt[] = {
    /* Receiver Report: V=2 count=0, PT 201, 1 word */
    0x80, 0xC9, 0x00, 0x01,
    0x00, 0x0A, 0x0B, 0x0C,                         /* receiver SSRC */

    /* CAST feedback: V=2 subtype=15, PT 206, 8 words */
    0x8F, 0xCE, 0x00, 0x08,
    0x00, 0x0A, 0x0B, 0x0C,                         /* receiver SSRC */
    0x00, 0x01, 0x78, 0x0B,                         /* sender SSRC (ours) */
    'C', 'A', 'S', 'T',
    0x05,                                           /* checkpoint frame id */
    0x02,                                           /* loss field count */
    0x01, 0x90,                                     /* playout delay 400 ms */
    0x06, 0x00, 0x02, 0x05,                         /* frame 6, pkt 2, bits 101 */
    0x07, 0xFF, 0xFF, 0x00,                         /* frame 7, whole frame */
    'C', 'S', 'T', '2',
    0x01,                                           /* feedback count */
    0x02,                                           /* 2 bitvector octets */
    0x01, 0x80,                                     /* offsets 0 and 15 */

    /* PLI: V=2 subtype=1, PT 206, 2 words */
    0x81, 0xCE, 0x00, 0x02,
    0x00, 0x0A, 0x0B, 0x0C,                         /* receiver SSRC */
    0x00, 0x01, 0x78, 0x0B,                         /* sender SSRC (ours) */
  };
  CcCastRtcpFeedback fb = { 0 };

  g_assert_true (cc_cast_rtcp_parse_feedback (pkt, sizeof pkt, &fb));

  g_assert_true (fb.has_receiver_report);
  g_assert_cmpuint (fb.receiver_report_ssrc, ==, 0x000A0B0Cu);

  g_assert_true (fb.has_cast_feedback);
  g_assert_cmpuint (fb.cast_receiver_ssrc, ==, 0x000A0B0Cu);
  g_assert_cmpuint (fb.cast_sender_ssrc, ==, 0x0001780Bu);
  g_assert_cmpuint (fb.checkpoint_frame_id, ==, 0x05);
  g_assert_cmpuint (fb.target_delay_ms, ==, 400);

  /* Loss field 1 expands its PID bitvector 0b101 to packets +1 and +3;
   * loss field 2 is the 0xFFFF whole-frame sentinel (bitvector ignored). */
  g_assert_nonnull (fb.nacks);
  g_assert_cmpuint (fb.nacks->len, ==, 4);
  {
    CcCastRtcpNack n0 = g_array_index (fb.nacks, CcCastRtcpNack, 0);
    CcCastRtcpNack n1 = g_array_index (fb.nacks, CcCastRtcpNack, 1);
    CcCastRtcpNack n2 = g_array_index (fb.nacks, CcCastRtcpNack, 2);
    CcCastRtcpNack n3 = g_array_index (fb.nacks, CcCastRtcpNack, 3);

    g_assert_cmpuint (n0.frame_id, ==, 0x06);
    g_assert_cmpuint (n0.packet_id, ==, 2);
    g_assert_cmpuint (n1.frame_id, ==, 0x06);
    g_assert_cmpuint (n1.packet_id, ==, 3);
    g_assert_cmpuint (n2.frame_id, ==, 0x06);
    g_assert_cmpuint (n2.packet_id, ==, 5);
    g_assert_cmpuint (n3.frame_id, ==, 0x07);
    g_assert_cmpuint (n3.packet_id, ==, CC_CAST_RTCP_ALL_PACKETS_LOST);
  }

  /* CST2 ACK bitvector: octet 0 bit 0 -> offset 0; octet 1 bit 7 -> offset
   * 15 (ACKed frames = checkpoint + 2 + offset). */
  g_assert_true (fb.has_ack_bitvector);
  g_assert_nonnull (fb.ack_offsets);
  g_assert_cmpuint (fb.ack_offsets->len, ==, 2);
  g_assert_cmpuint (g_array_index (fb.ack_offsets, guint16, 0), ==, 0);
  g_assert_cmpuint (g_array_index (fb.ack_offsets, guint16, 1), ==, 15);

  g_assert_true (fb.picture_loss);
  g_assert_cmpuint (fb.pli_receiver_ssrc, ==, 0x000A0B0Cu);
  g_assert_cmpuint (fb.pli_sender_ssrc, ==, 0x0001780Bu);

  cc_cast_rtcp_feedback_clear (&fb);
}

/* Feedback without the optional CST2 trailer, plus tolerated non-CST2
 * trailing bytes (openscreen backwards compatibility). */
static void
test_parse_feedback_no_cst2 (void)
{
  static const guint8 pkt[] = {
    0x8F, 0xCE, 0x00, 0x06,
    0x00, 0x0A, 0x0B, 0x0C,
    0x00, 0x01, 0x78, 0x0B,
    'C', 'A', 'S', 'T',
    0x2A, 0x00, 0x00, 0xC8,                          /* ckpt 42, no loss, 200 ms */
    0xDE, 0xAD, 0xBE, 0xEF, 0xDE, 0xAD, 0xBE, 0xEF,  /* non-CST2 garbage */
  };
  CcCastRtcpFeedback fb = { 0 };

  g_assert_true (cc_cast_rtcp_parse_feedback (pkt, sizeof pkt, &fb));
  g_assert_true (fb.has_cast_feedback);
  g_assert_cmpuint (fb.checkpoint_frame_id, ==, 42);
  g_assert_cmpuint (fb.target_delay_ms, ==, 200);
  g_assert_null (fb.nacks);
  g_assert_false (fb.has_ack_bitvector);
  g_assert_false (fb.picture_loss);
  g_assert_false (fb.has_receiver_report);

  cc_cast_rtcp_feedback_clear (&fb);
}

/* The receiver reference time (Extended Reports block type 4) is parsed for
 * diagnostics; unknown XR block types are skipped. */
static void
test_parse_extended_reports (void)
{
  static const guint8 pkt[] = {
    0x80, 0xCF, 0x00, 0x06,                          /* XR, 6 words */
    0x00, 0x0A, 0x0B, 0x0C,                          /* receiver SSRC */
    0x05, 0x00, 0x00, 0x01,                          /* unknown block type 5, 1 word */
    0xAA, 0xBB, 0xCC, 0xDD,
    0x04, 0x00, 0x00, 0x02,                          /* RRTR, 2 words */
    0x83, 0xAA, 0x7E, 0x80, 0x40, 0x00, 0x00, 0x00,  /* NTP */
  };
  CcCastRtcpFeedback fb = { 0 };

  g_assert_true (cc_cast_rtcp_parse_feedback (pkt, sizeof pkt, &fb));
  g_assert_true (fb.has_receiver_reference_time);
  g_assert_cmpuint (fb.extended_reports_ssrc, ==, 0x000A0B0Cu);
  g_assert_cmpuint (fb.receiver_reference_time_ntp, ==,
                    G_GUINT64_CONSTANT (0x83AA7E8040000000));

  cc_cast_rtcp_feedback_clear (&fb);
}

/* Corrupt inputs must be rejected (the caller then hex-dumps the datagram). */
static void
test_parse_feedback_corrupt (void)
{
  CcCastRtcpFeedback fb;

  /* Empty. */
  memset (&fb, 0, sizeof fb);
  g_assert_false (cc_cast_rtcp_parse_feedback (NULL, 0, &fb));
  cc_cast_rtcp_feedback_clear (&fb);

  /* Wrong version bits (RTP data would land here too). */
  {
    static const guint8 pkt[] = { 0x00, 0xC9, 0x00, 0x01, 1, 2, 3, 4 };
    memset (&fb, 0, sizeof fb);
    g_assert_false (cc_cast_rtcp_parse_feedback (pkt, sizeof pkt, &fb));
    cc_cast_rtcp_feedback_clear (&fb);
  }

  /* Unknown RTCP packet type. */
  {
    static const guint8 pkt[] = { 0x80, 0x60, 0x00, 0x01, 1, 2, 3, 4 };
    memset (&fb, 0, sizeof fb);
    g_assert_false (cc_cast_rtcp_parse_feedback (pkt, sizeof pkt, &fb));
    cc_cast_rtcp_feedback_clear (&fb);
  }

  /* Truncated: header promises more payload than the datagram carries. */
  {
    static const guint8 pkt[] = { 0x80, 0xC9, 0x00, 0x02, 1, 2, 3, 4 };
    memset (&fb, 0, sizeof fb);
    g_assert_false (cc_cast_rtcp_parse_feedback (pkt, sizeof pkt, &fb));
    cc_cast_rtcp_feedback_clear (&fb);
  }

  /* Feedback subtype without the 'CAST' identifier word. */
  {
    static const guint8 pkt[] = {
      0x8F, 0xCE, 0x00, 0x04,
      0x00, 0x0A, 0x0B, 0x0C,
      0x00, 0x01, 0x78, 0x0B,
      'X', 'X', 'X', 'X',
    };
    memset (&fb, 0, sizeof fb);
    g_assert_false (cc_cast_rtcp_parse_feedback (pkt, sizeof pkt, &fb));
    cc_cast_rtcp_feedback_clear (&fb);
  }

  /* Loss field count overruns the payload. */
  {
    static const guint8 pkt[] = {
      0x8F, 0xCE, 0x00, 0x04,
      0x00, 0x0A, 0x0B, 0x0C,
      0x00, 0x01, 0x78, 0x0B,
      'C', 'A', 'S', 'T',
      0x05, 0x03, 0x01, 0x90,                        /* claims 3 loss fields */
    };
    memset (&fb, 0, sizeof fb);
    g_assert_false (cc_cast_rtcp_parse_feedback (pkt, sizeof pkt, &fb));
    cc_cast_rtcp_feedback_clear (&fb);
  }
}

/* Two CAST feedbacks in one compound: the later one wins and earlier NACK
 * lists are discarded (mirrors openscreen's per-parse clears). */
static void
test_parse_feedback_last_wins (void)
{
  static const guint8 pkt[] = {
    /* First: checkpoint 5, one whole-frame NACK. */
    0x8F, 0xCE, 0x00, 0x05,
    0x00, 0x0A, 0x0B, 0x0C,
    0x00, 0x01, 0x78, 0x0B,
    'C', 'A', 'S', 'T',
    0x05, 0x01, 0x01, 0x90,
    0x06, 0xFF, 0xFF, 0x00,
    /* Second: checkpoint 9, no NACKs. */
    0x8F, 0xCE, 0x00, 0x04,
    0x00, 0x0A, 0x0B, 0x0C,
    0x00, 0x01, 0x78, 0x0B,
    'C', 'A', 'S', 'T',
    0x09, 0x00, 0x01, 0x2C,
  };
  CcCastRtcpFeedback fb = { 0 };

  g_assert_true (cc_cast_rtcp_parse_feedback (pkt, sizeof pkt, &fb));
  g_assert_true (fb.has_cast_feedback);
  g_assert_cmpuint (fb.checkpoint_frame_id, ==, 9);
  g_assert_cmpuint (fb.target_delay_ms, ==, 300);
  g_assert_true (fb.nacks == NULL || fb.nacks->len == 0);

  cc_cast_rtcp_feedback_clear (&fb);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/cc/cast/rtcp/ntp-timestamp", test_ntp_timestamp);
  g_test_add_func ("/cc/cast/rtcp/expand-frame-id", test_expand_frame_id);
  g_test_add_func ("/cc/cast/rtcp/expand-frame-id-gt", test_expand_frame_id_gt);
  g_test_add_func ("/cc/cast/rtcp/sender-report-bytes", test_sender_report_bytes);
  g_test_add_func ("/cc/cast/rtcp/parse-compound", test_parse_feedback_compound);
  g_test_add_func ("/cc/cast/rtcp/parse-no-cst2", test_parse_feedback_no_cst2);
  g_test_add_func ("/cc/cast/rtcp/parse-extended-reports", test_parse_extended_reports);
  g_test_add_func ("/cc/cast/rtcp/parse-corrupt", test_parse_feedback_corrupt);
  g_test_add_func ("/cc/cast/rtcp/parse-last-wins", test_parse_feedback_last_wins);
  return g_test_run ();
}
