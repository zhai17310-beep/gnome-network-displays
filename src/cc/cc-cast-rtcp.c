/* cc-cast-rtcp.c
 *
 * Cast Streaming ("mirroring") RTCP: Sender Report builder and compound
 * receiver-feedback parser. Pure, socket-free, unit-testable. See
 * cc-cast-rtcp.h; byte formats cross-checked against
 * openscreen impl/rtcp_common.cc, impl/sender_report_builder.cc,
 * impl/compound_rtcp_parser.cc and impl/rtp_defines.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "cc-cast-rtcp.h"

#include <string.h>

/* RTCP common header: 4 bytes, "V=2|P|RC/Subtype | PT | length in words". */
#define CC_RTCP_COMMON_HEADER_SIZE 4
/* byte0 >> 5 must be 0b100: version 2, no padding (openscreen
 * kRtcpRequiredVersionAndPaddingBits). */
#define CC_RTCP_VERSION_BITS 0x04
#define CC_RTCP_COUNT_MASK 0x1F

/* Fixed feedback sub-payload sizes (openscreen rtp_defines.h). */
#define CC_RTCP_FEEDBACK_HEADER_SIZE 16 /* ssrc+ssrc+'CAST'+ckpt+count+delay */
#define CC_RTCP_FEEDBACK_LOSS_FIELD_SIZE 4
#define CC_RTCP_FEEDBACK_ACK_HEADER_SIZE 6 /* 'CST2'+count+octets */
#define CC_RTCP_PLI_SIZE 8
#define CC_RTCP_RECEIVER_REPORT_MIN_SIZE 4
#define CC_RTCP_APP_MIN_SIZE 8
#define CC_RTCP_XR_HEADER_SIZE 4
#define CC_RTCP_XR_BLOCK_HEADER_SIZE 4
#define CC_RTCP_XR_RRTR_BLOCK_TYPE 4 /* Receiver Reference Time Report */

/* 'TIME' sync requests some receivers send on the APP type; ignored, but not
 * an error (openscreen kTimeSyncRequestName). */
#define CC_RTCP_TIME_WORD 0x54494D45u

static inline guint16
rd_u16_be (const guint8 *p)
{
  return (guint16) (((guint16) p[0] << 8) | p[1]);
}

static inline guint32
rd_u32_be (const guint8 *p)
{
  return ((guint32) p[0] << 24) | ((guint32) p[1] << 16)
         | ((guint32) p[2] << 8) | (guint32) p[3];
}

static inline guint64
rd_u64_be (const guint8 *p)
{
  return ((guint64) rd_u32_be (p) << 32) | rd_u32_be (p + 4);
}

static inline void
put_u16_be (guint8 *p, guint16 v)
{
  p[0] = (guint8) (v >> 8);
  p[1] = (guint8) v;
}

static inline void
put_u32_be (guint8 *p, guint32 v)
{
  p[0] = (guint8) (v >> 24);
  p[1] = (guint8) (v >> 16);
  p[2] = (guint8) (v >> 8);
  p[3] = (guint8) v;
}

/* --- NTP time --- */

guint64
cc_cast_rtcp_ntp_timestamp (gint64 since_unix_epoch_s,
                            gint64 elapsed_us)
{
  gint64 ntp_seconds;
  guint32 fraction;

  g_return_val_if_fail (elapsed_us >= 0, 0);

  ntp_seconds = since_unix_epoch_s + CC_CAST_RTCP_NTP_EPOCH_DELTA_SECONDS
                + elapsed_us / G_USEC_PER_SEC;
  /* Sub-second remainder in 2^-32 s units: us * 2^32 / 10^6. The remainder is
   * < 10^6, so the multiplication fits u64 comfortably. */
  fraction = (guint32) (((guint64) (elapsed_us % G_USEC_PER_SEC) << 32)
                        / G_USEC_PER_SEC);

  return ((guint64) (guint32) ntp_seconds << 32) | fraction;
}

/* --- frame-id expansion --- */

gint64
cc_cast_rtcp_expand_frame_id (gint64 max_frame_id,
                              guint8 wire_id)
{
  /* openscreen ExpandedValueBase::ExpandLessThanOrEqual: splice the wire byte
   * into max_frame_id's low 8 bits, then step one 256-window down if that
   * overshot. */
  gint64 result = (max_frame_id & ~(gint64) 0xFF) | wire_id;

  if (result > max_frame_id)
    result -= 0x100;

  return result;
}

gint64
cc_cast_rtcp_expand_frame_id_gt (gint64 min_frame_id_exclusive,
                                 guint8 wire_id)
{
  /* openscreen ExpandGreaterThan: the smallest value above the bound is the
   * greatest value <= bound + 256. */
  return cc_cast_rtcp_expand_frame_id (min_frame_id_exclusive + 0x100, wire_id);
}

/* --- Sender Report builder --- */

guint8 *
cc_cast_rtcp_build_sender_report (guint32 sender_ssrc,
                                  guint32 ntp_seconds,
                                  guint32 ntp_fraction,
                                  guint32 rtp_timestamp,
                                  guint32 send_packet_count,
                                  guint32 send_octet_count,
                                  gsize  *out_len)
{
  guint8 *p;

  g_return_val_if_fail (out_len != NULL, NULL);

  p = g_malloc (CC_CAST_RTCP_SENDER_REPORT_SIZE);

  /* Common header: version 2, padding 0, report count 0 (openscreen's sender
   * never appends a report block), PT 200, length 6 words (24-byte payload). */
  p[0] = CC_RTCP_VERSION_BITS << 5;
  p[1] = CC_CAST_RTCP_PT_SENDER_REPORT;
  put_u16_be (p + 2, (CC_CAST_RTCP_SENDER_REPORT_SIZE
                      - CC_RTCP_COMMON_HEADER_SIZE) / 4);

  put_u32_be (p + 4, sender_ssrc);
  put_u32_be (p + 8, ntp_seconds);
  put_u32_be (p + 12, ntp_fraction);
  put_u32_be (p + 16, rtp_timestamp);
  put_u32_be (p + 20, send_packet_count);
  put_u32_be (p + 24, send_octet_count);

  *out_len = CC_CAST_RTCP_SENDER_REPORT_SIZE;
  return p;
}

/* --- receiver feedback parser --- */

/* 'CAST' feedback payload (past the RTCP common header). Layout per
 * openscreen rtp_defines.h "Cast Feedback Message" and
 * CompoundRtcpParser::ParseFeedback. */
static gboolean
cc_cast_rtcp_parse_cast_feedback (const guint8       *p,
                                  gsize               len,
                                  CcCastRtcpFeedback *out)
{
  guint loss_field_count;
  gsize off;

  if (len < CC_RTCP_FEEDBACK_HEADER_SIZE)
    return FALSE;
  if (rd_u32_be (p + 8) != CC_CAST_RTCP_CAST_WORD)
    return FALSE;

  /* Several CAST feedbacks in one compound packet: the last one wins, so drop
   * any earlier NACK/ACK lists (mirrors the per-call clears in openscreen's
   * ParseFeedback). */
  if (out->nacks != NULL)
    g_array_set_size (out->nacks, 0);
  if (out->ack_offsets != NULL)
    g_array_set_size (out->ack_offsets, 0);
  out->has_ack_bitvector = FALSE;

  out->has_cast_feedback = TRUE;
  out->cast_receiver_ssrc = rd_u32_be (p);
  out->cast_sender_ssrc = rd_u32_be (p + 4);
  out->checkpoint_frame_id = p[12];
  loss_field_count = p[13];
  out->target_delay_ms = rd_u16_be (p + 14);

  off = CC_RTCP_FEEDBACK_HEADER_SIZE;
  if (len - off < (gsize) loss_field_count * CC_RTCP_FEEDBACK_LOSS_FIELD_SIZE)
    return FALSE;

  for (guint i = 0; i < loss_field_count; i++, off += CC_RTCP_FEEDBACK_LOSS_FIELD_SIZE)
    {
      CcCastRtcpNack nack;
      guint8 bits = p[off + 3];

      nack.frame_id = p[off];
      nack.packet_id = rd_u16_be (p + off + 1);

      if (out->nacks == NULL)
        out->nacks = g_array_new (FALSE, FALSE, sizeof (CcCastRtcpNack));
      g_array_append_val (out->nacks, nack);

      /* Each set bit N in the PID bitvector marks packet_id + 1 + N as also
       * missing — unless the whole frame is already flagged lost. */
      if (nack.packet_id != CC_CAST_RTCP_ALL_PACKETS_LOST)
        {
          guint16 packet_id = nack.packet_id;

          while (bits)
            {
              packet_id++;
              if (bits & 1)
                {
                  CcCastRtcpNack extra = { nack.frame_id, packet_id };
                  g_array_append_val (out->nacks, extra);
                }
              bits >>= 1;
            }
        }
    }

  /* Optional 'CST2' trailer (frame-level ACK bitvector). Anything else past
   * the loss fields is tolerated as non-CST2 "garbage", exactly like
   * openscreen (backwards compatibility). */
  if (len - off < CC_RTCP_FEEDBACK_ACK_HEADER_SIZE ||
      rd_u32_be (p + off) != CC_CAST_RTCP_CST2_WORD)
    return TRUE;
  /* p[off+4] is the "Feedback Count" (unused, like openscreen). */
  {
    guint ack_octets = p[off + 5];

    off += CC_RTCP_FEEDBACK_ACK_HEADER_SIZE;
    if (len - off < ack_octets)
      return FALSE;

    out->has_ack_bitvector = TRUE;
    for (guint i = 0; i < ack_octets; i++)
      {
        guint8 bits = p[off + i];

        for (guint bit = 0; bits; bit++, bits >>= 1)
          {
            if (bits & 1)
              {
                guint16 offset = (guint16) (i * 8 + bit);

                if (out->ack_offsets == NULL)
                  out->ack_offsets = g_array_new (FALSE, FALSE, sizeof (guint16));
                g_array_append_val (out->ack_offsets, offset);
              }
          }
      }
  }

  return TRUE;
}

/* Extended Reports payload: originating SSRC, then typed blocks; only block
 * type 4 (Receiver Reference Time Report, an NTP timestamp) matters. */
static gboolean
cc_cast_rtcp_parse_extended_reports (const guint8       *p,
                                     gsize               len,
                                     CcCastRtcpFeedback *out)
{
  gsize off;

  if (len < CC_RTCP_XR_HEADER_SIZE)
    return FALSE;

  out->extended_reports_ssrc = rd_u32_be (p);

  for (off = CC_RTCP_XR_HEADER_SIZE; off < len; )
    {
      guint8 block_type;
      gsize block_size;

      if (len - off < CC_RTCP_XR_BLOCK_HEADER_SIZE)
        return FALSE;
      block_type = p[off];
      /* p[off+1] is reserved. */
      block_size = (gsize) rd_u16_be (p + off + 2) * 4;
      off += CC_RTCP_XR_BLOCK_HEADER_SIZE;
      if (len - off < block_size)
        return FALSE;

      if (block_type == CC_RTCP_XR_RRTR_BLOCK_TYPE)
        {
          if (block_size != 8)
            return FALSE;
          out->has_receiver_reference_time = TRUE;
          out->receiver_reference_time_ntp = rd_u64_be (p + off);
        }
      off += block_size;
    }

  return TRUE;
}

gboolean
cc_cast_rtcp_parse_feedback (const guint8       *buf,
                             gsize               len,
                             CcCastRtcpFeedback *out)
{
  gsize off = 0;

  g_return_val_if_fail (out != NULL, FALSE);
  g_return_val_if_fail (buf != NULL || len == 0, FALSE);

  if (len == 0)
    return FALSE;

  /* A compound packet is a plain concatenation of RTCP packets; walk them. */
  while (off < len)
    {
      const guint8 *payload;
      guint8 count_or_subtype;
      guint8 packet_type;
      gsize payload_size;

      if (len - off < CC_RTCP_COMMON_HEADER_SIZE)
        return FALSE;
      if ((buf[off] >> 5) != CC_RTCP_VERSION_BITS)
        return FALSE;
      count_or_subtype = buf[off] & CC_RTCP_COUNT_MASK;
      packet_type = buf[off + 1];
      payload_size = (gsize) rd_u16_be (buf + off + 2) * 4;
      off += CC_RTCP_COMMON_HEADER_SIZE;
      if (len - off < payload_size)
        return FALSE;
      payload = buf + off;
      off += payload_size;

      switch (packet_type)
        {
        case CC_CAST_RTCP_PT_RECEIVER_REPORT:
          /* Presence + originator only; the report blocks are ignored
           * (openscreen only feeds them to its round-trip-time estimate). */
          if (payload_size < CC_RTCP_RECEIVER_REPORT_MIN_SIZE)
            return FALSE;
          out->has_receiver_report = TRUE;
          out->receiver_report_ssrc = rd_u32_be (payload);
          break;

        case CC_CAST_RTCP_PT_APPLICATION:
          {
            guint32 name;

            if (payload_size < CC_RTCP_APP_MIN_SIZE)
              return FALSE;
            name = rd_u32_be (payload + 4);
            if (name == CC_CAST_RTCP_CAST_WORD)
              {
                /* Receiver event log: noted, contents skipped. */
                if (count_or_subtype == CC_CAST_RTCP_SUBTYPE_RECEIVER_LOG)
                  out->has_receiver_log = TRUE;
              }
            else if (name != CC_RTCP_TIME_WORD)
              /* Unknown APP name: corrupt, like openscreen. */
              return FALSE;
            break;
          }

        case CC_CAST_RTCP_PT_PAYLOAD_SPECIFIC:
          switch (count_or_subtype)
            {
            case CC_CAST_RTCP_SUBTYPE_PLI:
              if (payload_size < CC_RTCP_PLI_SIZE)
                return FALSE;
              out->picture_loss = TRUE;
              out->pli_receiver_ssrc = rd_u32_be (payload);
              out->pli_sender_ssrc = rd_u32_be (payload + 4);
              break;

            case CC_CAST_RTCP_SUBTYPE_FEEDBACK:
              if (!cc_cast_rtcp_parse_cast_feedback (payload, payload_size, out))
                return FALSE;
              break;

            default:
              /* Unimplemented or not part of the Cast Streaming spec. */
              break;
            }
          break;

        case CC_CAST_RTCP_PT_EXTENDED_REPORTS:
          if (!cc_cast_rtcp_parse_extended_reports (payload, payload_size, out))
            return FALSE;
          break;

        case CC_CAST_RTCP_PT_SENDER_REPORT:
        case CC_CAST_RTCP_PT_SOURCE_DESCRIPTION:
          /* Valid RTCP we have no use for. */
          break;

        default:
          /* Not a known RTCP packet type: reject the datagram, like
           * openscreen's IsRtcpPacketType() check. */
          return FALSE;
        }
    }

  return TRUE;
}

void
cc_cast_rtcp_feedback_clear (CcCastRtcpFeedback *feedback)
{
  if (feedback == NULL)
    return;

  g_clear_pointer (&feedback->nacks, g_array_unref);
  g_clear_pointer (&feedback->ack_offsets, g_array_unref);
}
