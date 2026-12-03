/* cc-cast-rtp.h
 *
 * Cast Streaming ("mirroring") RTP packetizer: fragment one AES-128-CTR
 * encrypted frame into wire packets, each a 12-byte RTP header + Cast header +
 * ciphertext slice. Pure and socket-free (no CcCtrl / GStreamer coupling) so it
 * is directly unit-testable. See openscreen impl/rtp_packetizer.cc /
 * impl/rtp_defines.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* MTU cap for IPv4 UDP over Ethernet: 1500 - 20 (IP) - 8 (UDP) = 1472
 * (openscreen kMaxRtpPacketSizeForIpv4UdpOnEthernet). */
#define CC_CAST_RTP_MTU 1472

/* 12-byte RTP header (bytes 0..11). */
#define CC_CAST_RTP_HEADER_SIZE 12

/* Cast header: flags(1) + frame_id(1) + packet_id(2) + max_packet_id(2) +
 * referenced_frame_id(1) = 7. openscreen's sender always emits the reference-id
 * byte (bit6 always set), so every packet's base header is 19 bytes. */
#define CC_CAST_HEADER_SIZE_REF 7
#define CC_CAST_RTP_BASE_HEADER_SIZE (CC_CAST_RTP_HEADER_SIZE + CC_CAST_HEADER_SIZE_REF) /* 19 */

/* Payload cap: 1472 MTU minus openscreen's kMaxRtpHeaderSize (23 = base 19 +
 * the 4-byte adaptive-latency extension), reserved UNIFORMLY for every packet
 * even though this Phase-2 sender never adds the extension. 1449 keeps every
 * packet within the MTU with room for that maximal header; it does not affect
 * receiver reassembly, which concatenates each packet's payload (its length
 * implicit from the datagram size) in packet_id order. */
#define CC_CAST_RTP_MAX_HEADER_SIZE 23
#define CC_CAST_RTP_MAX_PAYLOAD (CC_CAST_RTP_MTU - CC_CAST_RTP_MAX_HEADER_SIZE) /* 1449 */

/* Byte 0: RTP V2, no padding/extension, CSRC count 0. */
#define CC_CAST_RTP_FIRST_BYTE 0x80
/* Byte 1 marker bit (set on the last packet of a frame) and payload-type mask. */
#define CC_CAST_RTP_MARKER_BIT 0x80
#define CC_CAST_RTP_PAYLOAD_TYPE_MASK 0x7F
/* Byte 12 Cast flags. */
#define CC_CAST_KEY_FRAME_BIT 0x80
#define CC_CAST_HAS_REF_FRAME_ID_BIT 0x40

/* One built wire packet. @data is g_malloc()'d and owned by the packet. */
typedef struct
{
  guint8 *data;
  gsize   len;
} CcRtpPacket;

/* Fragment @encrypted_frame (@len bytes of AES-CTR ciphertext) into Cast RTP
 * packets. Returns a GPtrArray of CcRtpPacket* with a free func set (unref to
 * free every packet and its data).
 *
 * @ssrc            sender SSRC (the OFFER stream's ssrc), written big-endian.
 * @payload_type    RTP payload type (low 7 bits of byte 1); e.g. VP8=100,
 *                  Opus=96.
 * @seq_num_inout   per-packet monotonic sequence number; read as the value for
 *                  the first packet and post-incremented once per packet, so on
 *                  return it points at the next unused sequence number.
 * @frame_id        32-bit frame id; its low 8 bits go on the wire (byte 13).
 * @rtp_timestamp   frame RTP timestamp, identical in every packet (bytes 4..7).
 * @is_key_frame    sets the key-frame flag bit (byte 12 bit7).
 * @ref_frame_id    referenced frame id low 8 bits (byte 18), always emitted
 *                  (openscreen convention: frame_id for a key frame,
 *                  frame_id-1 for a frame referencing its predecessor).
 *
 * A zero-length frame still yields exactly one (header-only) packet, which is
 * valid for a silent audio frame. Returns NULL only if the frame would need
 * more than 0xFFFE packets (max_packet_id sentinel). */
GPtrArray *cc_cast_rtp_packetize (guint32       ssrc,
                                  guint8        payload_type,
                                  guint16      *seq_num_inout,
                                  guint32       frame_id,
                                  guint32       rtp_timestamp,
                                  gboolean      is_key_frame,
                                  guint8        ref_frame_id,
                                  const guint8 *encrypted_frame,
                                  gsize         len);

G_END_DECLS
