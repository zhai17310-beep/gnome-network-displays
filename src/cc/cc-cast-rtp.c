/* cc-cast-rtp.c
 *
 * Cast Streaming ("mirroring") RTP packetizer. Splits one encrypted frame into
 * MTU-sized Cast/RTP packets. Pure, socket-free, unit-testable. See
 * cc-cast-rtp.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "cc-cast-rtp.h"

/* max_packet_id must stay below the 0xFFFF sentinel; openscreen caps the packet
 * count at kMaxAllowedFramePacketId. */
#define CC_CAST_RTP_MAX_PACKETS 0xFFFE

static void
cc_rtp_packet_free (gpointer data)
{
  CcRtpPacket *pkt = data;

  if (pkt == NULL)
    return;

  g_free (pkt->data);
  g_free (pkt);
}

static inline void
put_u16_be (guint8 *p, guint16 v)
{
  guint16 be = GUINT16_TO_BE (v);

  memcpy (p, &be, sizeof be);
}

static inline void
put_u32_be (guint8 *p, guint32 v)
{
  guint32 be = GUINT32_TO_BE (v);

  memcpy (p, &be, sizeof be);
}

GPtrArray *
cc_cast_rtp_packetize (guint32       ssrc,
                       guint8        payload_type,
                       guint16      *seq_num_inout,
                       guint32       frame_id,
                       guint32       rtp_timestamp,
                       gboolean      is_key_frame,
                       guint8        ref_frame_id,
                       const guint8 *encrypted_frame,
                       gsize         len)
{
  GPtrArray *packets;
  gsize num_packets;
  guint16 max_packet_id;
  /* openscreen's sender always emits the reference-id byte, so the header is
   * always 19 bytes; matching it byte-for-byte avoids any stricter receiver. */
  gsize header_size = CC_CAST_RTP_BASE_HEADER_SIZE;

  /* A 0-byte frame is a single header-only packet (valid silent audio). */
  num_packets = (len + CC_CAST_RTP_MAX_PAYLOAD - 1) / CC_CAST_RTP_MAX_PAYLOAD;
  if (num_packets == 0)
    num_packets = 1;

  if (num_packets > CC_CAST_RTP_MAX_PACKETS)
    return NULL;

  max_packet_id = (guint16) (num_packets - 1);

  packets = g_ptr_array_new_full (num_packets, cc_rtp_packet_free);

  for (gsize packet_id = 0; packet_id < num_packets; packet_id++)
    {
      CcRtpPacket *pkt;
      guint8 *p;
      gsize data_start = packet_id * CC_CAST_RTP_MAX_PAYLOAD;
      gsize chunk_len = (packet_id == (gsize) max_packet_id) ?
                        (len - data_start) :
                        CC_CAST_RTP_MAX_PAYLOAD;
      gboolean is_last = (packet_id == (gsize) max_packet_id);

      pkt = g_new (CcRtpPacket, 1);
      pkt->len = header_size + chunk_len;
      pkt->data = g_malloc (pkt->len);
      p = pkt->data;

      /* --- RTP header (bytes 0..11) --- */
      p[0] = CC_CAST_RTP_FIRST_BYTE;                          /* V2, P0, X0, CC0 */
      p[1] = (guint8) ((is_last ? CC_CAST_RTP_MARKER_BIT : 0) /* marker on last */
                       | (payload_type & CC_CAST_RTP_PAYLOAD_TYPE_MASK));
      put_u16_be (p + 2, *seq_num_inout);                     /* sequence number */
      put_u32_be (p + 4, rtp_timestamp);                      /* RTP timestamp */
      put_u32_be (p + 8, ssrc);                               /* sender SSRC */

      /* --- Cast header (bytes 12..18) --- */
      p[12] = (guint8) ((is_key_frame ? CC_CAST_KEY_FRAME_BIT : 0)
                        | CC_CAST_HAS_REF_FRAME_ID_BIT  /* always set, like openscreen */
                        /* extension count 0: no adaptive-latency ext in Phase 2 */);
      p[13] = (guint8) (frame_id & 0xFF);                     /* frame_id low 8 */
      put_u16_be (p + 14, (guint16) packet_id);               /* packet_id */
      put_u16_be (p + 16, max_packet_id);                     /* max_packet_id */
      p[18] = ref_frame_id;                                   /* referenced_frame_id */

      /* --- payload slice --- */
      if (chunk_len > 0)
        memcpy (p + header_size, encrypted_frame + data_start, chunk_len);

      (*seq_num_inout)++;
      g_ptr_array_add (packets, pkt);
    }

  return packets;
}
