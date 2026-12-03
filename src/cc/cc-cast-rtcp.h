/* cc-cast-rtcp.h
 *
 * Cast Streaming ("mirroring") RTCP: build Sender Reports and parse the
 * receiver's compound RTCP feedback (Receiver Report, 'CAST' feedback with
 * checkpoint/NACKs/ACK-bitvector, Picture Loss Indication, receiver reference
 * time). Pure and socket-free (no CcCtrl / GStreamer coupling) so it is
 * directly unit-testable. See openscreen impl/sender_report_builder.cc,
 * impl/compound_rtcp_parser.cc, impl/rtp_defines.h (RTCP sections),
 * impl/ntp_time.cc.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* RTCP packet types used by Cast Streaming (openscreen impl/rtp_defines.h,
 * RtcpPacketType). */
#define CC_CAST_RTCP_PT_SENDER_REPORT 200
#define CC_CAST_RTCP_PT_RECEIVER_REPORT 201
#define CC_CAST_RTCP_PT_SOURCE_DESCRIPTION 202
#define CC_CAST_RTCP_PT_APPLICATION 204
#define CC_CAST_RTCP_PT_PAYLOAD_SPECIFIC 206
#define CC_CAST_RTCP_PT_EXTENDED_REPORTS 207

/* Subtypes carried in the low 5 bits of byte 0 for APPLICATION /
 * PAYLOAD_SPECIFIC packets (openscreen RtcpSubtype). */
#define CC_CAST_RTCP_SUBTYPE_PLI 1
#define CC_CAST_RTCP_SUBTYPE_RECEIVER_LOG 2
#define CC_CAST_RTCP_SUBTYPE_FEEDBACK 15

/* ASCII identifier words inside the Cast feedback payload. */
#define CC_CAST_RTCP_CAST_WORD 0x43415354u /* 'CAST' */
#define CC_CAST_RTCP_CST2_WORD 0x43535432u /* 'CST2' */

/* NACK packet-id sentinel: every packet of the frame was lost (openscreen
 * kAllPacketsLost). */
#define CC_CAST_RTCP_ALL_PACKETS_LOST 0xFFFF

/* Wire size of the Sender Report this module builds: 4-byte RTCP common
 * header + 24-byte SR body, no report block (openscreen's sender never
 * attaches one — sender_impl.cc leaves RtcpSenderReport::report_block unset). */
#define CC_CAST_RTCP_SENDER_REPORT_SIZE 28

/* Seconds between the NTP epoch (1 Jan 1900) and the Unix epoch (1 Jan 1970),
 * openscreen impl/ntp_time.cc kTimeBetweenNtpEpochAndUnixEpoch. */
#define CC_CAST_RTCP_NTP_EPOCH_DELTA_SECONDS (G_GINT64_CONSTANT (2208988800))

/* --- NTP time --- */

/* Assemble a 64-bit NTP timestamp (upper 32 bits: seconds since 1900, lower
 * 32 bits: fraction in 2^-32 s units) like openscreen's NtpTimeConverter:
 * anchor the wall clock ONCE per session (@since_unix_epoch_s, whole seconds,
 * e.g. g_get_real_time() / G_USEC_PER_SEC at stream start) and advance it with
 * the monotonic clock (@elapsed_us since that anchor), so a wall-clock step
 * mid-session cannot make the Sender Report timeline jump. */
guint64 cc_cast_rtcp_ntp_timestamp (gint64 since_unix_epoch_s,
                                    gint64 elapsed_us);

#define cc_cast_rtcp_ntp_seconds(ntp)  ((guint32) ((ntp) >> 32))
#define cc_cast_rtcp_ntp_fraction(ntp) ((guint32) ((ntp) & 0xFFFFFFFFu))

/* --- frame-id expansion (openscreen ExpandedValueBase) --- */

/* Expand the 8-bit wire frame id to the greatest full value <= @max_frame_id
 * whose low 8 bits equal @wire_id (openscreen ExpandLessThanOrEqual). Used for
 * the feedback checkpoint, where @max_frame_id is the last frame id this
 * sender transmitted. Returns -1 (the "leader", openscreen FrameId::leader())
 * when the receiver has not completely received any frame yet. */
gint64 cc_cast_rtcp_expand_frame_id (gint64 max_frame_id,
                                     guint8 wire_id);

/* Expand to the smallest full value > @min_frame_id_exclusive whose low 8 bits
 * equal @wire_id (openscreen ExpandGreaterThan). Used for NACK frame ids,
 * which are always beyond the checkpoint. */
gint64 cc_cast_rtcp_expand_frame_id_gt (gint64 min_frame_id_exclusive,
                                        guint8 wire_id);

/* --- Sender Report builder --- */

/* Build one RTCP Sender Report, byte-for-byte the packet openscreen's
 * SenderReportBuilder::BuildPacket() emits for a report without a report
 * block (which is what the openscreen sender always sends — the receiver SSRC
 * therefore appears nowhere in it):
 *
 *   0      0x80                 V=2, P=0, report count 0
 *   1      200                  packet type: Sender Report
 *   2..3   0x0006               payload length in 32-bit words (24/4)
 *   4..7   sender SSRC          u32 BE
 *   8..15  NTP timestamp        u64 BE (seconds<<32 | fraction)
 *   16..19 RTP timestamp        u32 BE ("now" on the media timeline)
 *   20..23 send packet count    u32 BE (every RTP packet incl. retransmits)
 *   24..27 send octet count     u32 BE (RTP payload bytes, headers excluded)
 *
 * Returns a g_malloc()'d buffer of CC_CAST_RTCP_SENDER_REPORT_SIZE bytes;
 * *out_len (mandatory) receives the size. Caller frees. */
guint8 *cc_cast_rtcp_build_sender_report (guint32 sender_ssrc,
                                          guint32 ntp_seconds,
                                          guint32 ntp_fraction,
                                          guint32 rtp_timestamp,
                                          guint32 send_packet_count,
                                          guint32 send_octet_count,
                                          gsize  *out_len);

/* --- receiver feedback parser --- */

/* One missing packet. Bit-vector loss fields are pre-expanded: a set bit N in
 * the wire "PID bitvector" yields an extra entry with packet_id + 1 + N. */
typedef struct
{
  guint8  frame_id;  /* low 8 bits; expand with cc_cast_rtcp_expand_frame_id_gt(checkpoint) */
  guint16 packet_id; /* CC_CAST_RTCP_ALL_PACKETS_LOST: the whole frame is missing */
} CcCastRtcpNack;

/* Everything of interest to a sender parsed out of one compound RTCP datagram.
 * Zero-initialise before cc_cast_rtcp_parse_feedback(); release the arrays
 * with cc_cast_rtcp_feedback_clear(). Frame ids are the raw 8-bit wire values;
 * the caller expands them against its last sent frame id. */
typedef struct
{
  /* 'CAST' feedback (PT 206, subtype 15). If several appear in one compound
   * packet, the last one wins (nacks/acks are from that one only). */
  gboolean has_cast_feedback;
  guint32  cast_receiver_ssrc;    /* who sent the feedback */
  guint32  cast_sender_ssrc;      /* whose stream it is about (our ssrc) */
  guint8   checkpoint_frame_id;   /* all frames <= this were fully received */
  guint16  target_delay_ms;       /* receiver's current playout delay */
  GArray  *nacks;                 /* CcCastRtcpNack, or NULL when none */

  /* Optional 'CST2' trailer: individual frame ACKs beyond the checkpoint.
   * Bit at offset N (from the bitvector start) ACKs frame
   * checkpoint_frame_id + 2 + N (openscreen rtp_defines.h "plus two"). */
  gboolean has_ack_bitvector;
  GArray  *ack_offsets;           /* guint16 offsets, or NULL when none */

  /* Picture Loss Indication (PT 206, subtype 1): the receiver hit an
   * unrecoverable decode error and needs a key frame. */
  gboolean picture_loss;
  guint32  pli_receiver_ssrc;
  guint32  pli_sender_ssrc;

  /* Receiver Report (PT 201): presence + originating SSRC only, block
   * contents are intentionally ignored (openscreen uses them solely for
   * round-trip-time estimation). */
  gboolean has_receiver_report;
  guint32  receiver_report_ssrc;

  /* Receiver Reference Time Report (PT 207 Extended Reports, block type 4):
   * the receiver's own NTP clock when it emitted this compound packet. */
  gboolean has_receiver_reference_time;
  guint32  extended_reports_ssrc;
  guint64  receiver_reference_time_ntp;

  /* Cast receiver event log (PT 204 APP, 'CAST', subtype 2): presence only. */
  gboolean has_receiver_log;
} CcCastRtcpFeedback;

/* Parse one compound RTCP datagram from the receiver into @out (which must be
 * zero-initialised). Returns FALSE if the packet is not well-formed compound
 * RTCP (same strictness as openscreen CompoundRtcpParser::Parse: bad version
 * bits, unknown packet type, or truncated payloads); @out may then be
 * partially filled and must still be cleared. SSRC filtering is NOT done here
 * (both mirror streams share one socket): the caller routes by the reported
 * ssrcs. */
gboolean cc_cast_rtcp_parse_feedback (const guint8       *buf,
                                      gsize               len,
                                      CcCastRtcpFeedback *out);

void cc_cast_rtcp_feedback_clear (CcCastRtcpFeedback *feedback);

G_END_DECLS
