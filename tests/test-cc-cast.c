/* Unit tests for the Cast mirroring media primitives: AES-128-CTR frame crypto
 * (src/cc/cc-cast-crypto.c) and the Cast/RTP packetizer (src/cc/cc-cast-rtp.c).
 * Both are pure, socket-free and GStreamer-free, so no receiver is needed.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib.h>
#include <string.h>
#include "cc-cast-crypto.h"
#include "cc-cast-rtp.h"

static void
from_hex (guint8 *out, const char *hex)
{
  gsize n = strlen (hex) / 2;

  for (gsize i = 0; i < n; i++)
    out[i] = (guint8) ((g_ascii_xdigit_value (hex[i * 2]) << 4)
                       | g_ascii_xdigit_value (hex[i * 2 + 1]));
}

/* Known-answer test using NIST SP 800-38A F.5 CTR-AES128 (independently
 * reproducible with `openssl enc -aes-128-ctr`). The 16-byte iv_mask is the
 * NIST initial counter block and frame_id is 0, so the derived nonce equals the
 * iv_mask unchanged; the 64-byte (4-block) vector also pins nettle's big-endian
 * per-block counter increment across the frame. */
static void
test_crypto_kat_nist (void)
{
  guint8 key[16], iv_mask[16], plain[64], expect[64];
  gsize out_len = 0;

  from_hex (key, "2b7e151628aed2a6abf7158809cf4f3c");
  from_hex (iv_mask, "f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff");
  from_hex (plain,
            "6bc1bee22e409f96e93d7e117393172a"
            "ae2d8a571e03ac9c9eb76fac45af8e51"
            "30c81c46a35ce411e5fbc1191a0a52ef"
            "f69f2445df4f9b17ad2b417be66c3710");
  from_hex (expect,
            "874d6191b620e3261bef6864990db6ce"
            "9806f66b7970fdff8617187bb9fffdff"
            "5ae4df3edbd5d35e5b4f09020db03eab"
            "1e031dda2fbe03d1792170a0f3009cee");

  guint8 *cipher = cc_cast_crypto_encrypt_frame (key, iv_mask, 0, plain,
                                                 sizeof plain, &out_len);
  g_assert_nonnull (cipher);
  g_assert_cmpuint (out_len, ==, sizeof plain);
  g_assert_cmpmem (cipher, out_len, expect, sizeof expect);
  g_free (cipher);
}

/* Same NIST keystream, but reached via a non-zero frame_id XORed into the mask.
* frame_id 0x01020304 must land big-endian in nonce bytes 8..11, so an iv_mask
* pre-XORed with those bytes reproduces the exact NIST counter block
* f0f1..feff -> same first-block ciphertext. This pins the nonce byte layout. */
static void
test_crypto_nonce_construction (void)
{
  guint8 key[16], iv_mask[16], plain[16], expect[16];
  gsize out_len = 0;

  from_hex (key, "2b7e151628aed2a6abf7158809cf4f3c");
  /* bytes 8..11 = f8f9fafb XOR 01020304 = f9fbf9ff; all other bytes unchanged */
  from_hex (iv_mask, "f0f1f2f3f4f5f6f7f9fbf9fffcfdfeff");
  from_hex (plain, "6bc1bee22e409f96e93d7e117393172a");
  from_hex (expect, "874d6191b620e3261bef6864990db6ce");

  guint8 *cipher = cc_cast_crypto_encrypt_frame (key, iv_mask, 0x01020304, plain,
                                                 sizeof plain, &out_len);
  g_assert_nonnull (cipher);
  g_assert_cmpmem (cipher, out_len, expect, sizeof expect);

  /* A different frame_id must produce different ciphertext (nonce depends on it).
   * Keep @cipher live until after the compare so the two buffers don't alias. */
  guint8 *other = cc_cast_crypto_encrypt_frame (key, iv_mask, 0x01020305, plain,
                                                sizeof plain, NULL);
  g_assert_cmpint (memcmp (cipher, other, sizeof plain), !=, 0);
  g_free (other);
  g_free (cipher);
}

/* Encrypt then decrypt must round-trip to the original plaintext (CTR is
 * symmetric), and the ciphertext must differ from the plaintext. */
static void
test_crypto_roundtrip (void)
{
  guint8 key[16], iv_mask[16];
  guint8 plain[300];
  gsize clen = 0, dlen = 0;

  for (gsize i = 0; i < sizeof key; i++)
    {
      key[i] = (guint8) (i * 7 + 3);
      iv_mask[i] = (guint8) (i * 11 + 5);
    }
  for (gsize i = 0; i < sizeof plain; i++)
    plain[i] = (guint8) (i & 0xFF);

  guint8 *cipher = cc_cast_crypto_encrypt_frame (key, iv_mask, 42, plain,
                                                 sizeof plain, &clen);
  g_assert_cmpuint (clen, ==, sizeof plain);
  g_assert_cmpint (memcmp (cipher, plain, sizeof plain), !=, 0);

  guint8 *dec = cc_cast_crypto_decrypt_frame (key, iv_mask, 42, cipher, clen, &dlen);
  g_assert_cmpuint (dlen, ==, sizeof plain);
  g_assert_cmpmem (dec, dlen, plain, sizeof plain);

  g_free (cipher);
  g_free (dec);
}

/* A zero-length frame (silent audio) must be nonce-safe: non-NULL result,
 * out_len 0. */
static void
test_crypto_zero_length (void)
{
  guint8 key[16] = { 0 }, iv_mask[16] = { 0 };
  gsize out_len = 123;

  guint8 *cipher = cc_cast_crypto_encrypt_frame (key, iv_mask, 7, NULL, 0, &out_len);

  g_assert_nonnull (cipher);
  g_assert_cmpuint (out_len, ==, 0);
  g_free (cipher);
}

/* --- RTP packetizer --- */

static guint16
rd_u16_be (const guint8 *p)
{
  return (guint16) ((p[0] << 8) | p[1]);
}

static guint32
rd_u32_be (const guint8 *p)
{
  return ((guint32) p[0] << 24) | ((guint32) p[1] << 16)
         | ((guint32) p[2] << 8) | (guint32) p[3];
}

/* A frame that fits in one packet: one packet, marker bit set, packet_id 0,
 * max_packet_id 0, all header fields, key-frame + has-ref flags, ref byte. */
static void
test_rtp_single_packet (void)
{
  guint8 payload[100];
  guint16 seq = 1000;

  for (gsize i = 0; i < sizeof payload; i++)
    payload[i] = (guint8) (i + 1);

  GPtrArray *pkts = cc_cast_rtp_packetize (/*ssrc*/ 0x0001780B, /*pt*/ 100, &seq,
                                           /*frame_id*/ 0x11223344,
                                           /*rtp_ts*/ 0xAABBCCDD,
                                           /*key*/ TRUE,
                                           /*ref*/ 0x44, payload, sizeof payload);
  g_assert_nonnull (pkts);
  g_assert_cmpuint (pkts->len, ==, 1);
  g_assert_cmpuint (seq, ==, 1001);   /* post-incremented once */

  CcRtpPacket *pkt = g_ptr_array_index (pkts, 0);
  const guint8 *d = pkt->data;

  g_assert_cmpuint (pkt->len, ==, CC_CAST_RTP_BASE_HEADER_SIZE + sizeof payload);

  /* RTP header */
  g_assert_cmpuint (d[0], ==, 0x80);
  g_assert_cmpuint (d[1], ==, (0x80 | 100));            /* marker (last) | PT 100 */
  g_assert_cmpuint (rd_u16_be (d + 2), ==, 1000);       /* seq */
  g_assert_cmpuint (rd_u32_be (d + 4), ==, 0xAABBCCDD); /* rtp_timestamp */
  g_assert_cmpuint (rd_u32_be (d + 8), ==, 0x0001780B); /* ssrc */

  /* Cast header */
  g_assert_cmpuint (d[12], ==, (CC_CAST_KEY_FRAME_BIT | CC_CAST_HAS_REF_FRAME_ID_BIT));
  g_assert_cmpuint (d[13], ==, 0x44);                   /* frame_id low 8 */
  g_assert_cmpuint (rd_u16_be (d + 14), ==, 0);         /* packet_id */
  g_assert_cmpuint (rd_u16_be (d + 16), ==, 0);         /* max_packet_id */
  g_assert_cmpuint (d[18], ==, 0x44);                   /* referenced_frame_id */

  /* payload */
  g_assert_cmpmem (d + CC_CAST_RTP_BASE_HEADER_SIZE, sizeof payload,
                   payload, sizeof payload);

  g_ptr_array_unref (pkts);
}

/* A frame spanning several packets: correct count = ceil(len/max_payload),
 * per-packet seq increments, shared frame_id/ts, packet_id 0..max, marker only
 * on the last packet, and the concatenated payload slices reconstruct the
 * frame. Non-last packets carry exactly CC_CAST_RTP_MAX_PAYLOAD bytes. */
static void
test_rtp_multi_packet (void)
{
  gsize len = CC_CAST_RTP_MAX_PAYLOAD * 2 + 50;   /* -> 3 packets */
  guint8 *frame = g_malloc (len);
  guint16 seq = 65534;                            /* also exercises u16 wrap */

  for (gsize i = 0; i < len; i++)
    frame[i] = (guint8) (i * 31 + 7);

  GPtrArray *pkts = cc_cast_rtp_packetize (0x0000C0DE, 96, &seq,
                                           /*frame_id*/ 0x00000105,
                                           /*rtp_ts*/ 0x01020304,
                                           /*key*/ FALSE,
                                           /*ref*/ 0x04, frame, len);
  g_assert_nonnull (pkts);
  g_assert_cmpuint (pkts->len, ==, 3);
  g_assert_cmpuint (seq, ==, (guint16) (65534 + 3));  /* wraps past 65535 -> 1 */

  GByteArray *reassembled = g_byte_array_new ();

  for (guint i = 0; i < pkts->len; i++)
    {
      CcRtpPacket *pkt = g_ptr_array_index (pkts, i);
      const guint8 *d = pkt->data;
      gboolean is_last = (i == pkts->len - 1);
      gsize expect_chunk = is_last ? 50 : CC_CAST_RTP_MAX_PAYLOAD;

      g_assert_cmpuint (d[0], ==, 0x80);
      /* marker bit only on the last packet; PT 96 in the low 7 bits */
      g_assert_cmpuint (d[1] & 0x7F, ==, 96);
      g_assert_cmpuint (d[1] & 0x80, ==, is_last ? 0x80 : 0x00);

      /* seq increments per packet from the start value */
      g_assert_cmpuint (rd_u16_be (d + 2), ==, (guint16) (65534 + i));
      /* rtp_timestamp + ssrc identical across the frame */
      g_assert_cmpuint (rd_u32_be (d + 4), ==, 0x01020304);
      g_assert_cmpuint (rd_u32_be (d + 8), ==, 0x0000C0DE);

      /* not a key frame */
      g_assert_cmpuint (d[12] & CC_CAST_KEY_FRAME_BIT, ==, 0);
      g_assert_cmpuint (d[12] & CC_CAST_HAS_REF_FRAME_ID_BIT, ==, CC_CAST_HAS_REF_FRAME_ID_BIT);
      g_assert_cmpuint (d[13], ==, 0x05);              /* frame_id low 8 */
      g_assert_cmpuint (rd_u16_be (d + 14), ==, i);    /* packet_id 0..2 */
      g_assert_cmpuint (rd_u16_be (d + 16), ==, 2);    /* max_packet_id */
      g_assert_cmpuint (d[18], ==, 0x04);              /* ref frame id */

      g_assert_cmpuint (pkt->len, ==, CC_CAST_RTP_BASE_HEADER_SIZE + expect_chunk);
      g_byte_array_append (reassembled, d + CC_CAST_RTP_BASE_HEADER_SIZE, expect_chunk);
    }

  g_assert_cmpuint (reassembled->len, ==, len);
  g_assert_cmpmem (reassembled->data, reassembled->len, frame, len);

  g_byte_array_unref (reassembled);
  g_ptr_array_unref (pkts);
  g_free (frame);
}

/* The reference-frame-id byte and flag bit6 are ALWAYS emitted (openscreen
* sender parity), so every header is 19 bytes regardless of key/non-key. */
static void
test_rtp_ref_always_present (void)
{
  guint8 payload[10] = { 0 };
  guint16 seq = 0;

  GPtrArray *pkts = cc_cast_rtp_packetize (1, 100, &seq, 5, 9, FALSE, 0x99,
                                           payload, sizeof payload);

  g_assert_nonnull (pkts);
  CcRtpPacket *pkt = g_ptr_array_index (pkts, 0);

  g_assert_cmpuint (pkt->data[12] & CC_CAST_HAS_REF_FRAME_ID_BIT, ==,
                    CC_CAST_HAS_REF_FRAME_ID_BIT);
  g_assert_cmpuint (pkt->data[18], ==, 0x99);      /* referenced_frame_id */
  g_assert_cmpuint (pkt->len, ==, CC_CAST_RTP_BASE_HEADER_SIZE + sizeof payload);
  g_assert_cmpmem (pkt->data + CC_CAST_RTP_BASE_HEADER_SIZE,
                   sizeof payload, payload, sizeof payload);

  g_ptr_array_unref (pkts);
}

/* A zero-length frame yields exactly one header-only packet with the marker bit
 * set (it is the last packet). */
static void
test_rtp_zero_length (void)
{
  guint16 seq = 7;

  GPtrArray *pkts = cc_cast_rtp_packetize (1, 96, &seq, 0, 0, FALSE, 0,
                                           NULL, 0);

  g_assert_nonnull (pkts);
  g_assert_cmpuint (pkts->len, ==, 1);

  CcRtpPacket *pkt = g_ptr_array_index (pkts, 0);
  g_assert_cmpuint (pkt->len, ==, CC_CAST_RTP_BASE_HEADER_SIZE);
  g_assert_cmpuint (pkt->data[1] & 0x80, ==, 0x80);   /* marker on the last */
  g_assert_cmpuint (rd_u16_be (pkt->data + 16), ==, 0); /* max_packet_id 0 */

  g_ptr_array_unref (pkts);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/cc/cast/crypto/kat-nist", test_crypto_kat_nist);
  g_test_add_func ("/cc/cast/crypto/nonce-construction", test_crypto_nonce_construction);
  g_test_add_func ("/cc/cast/crypto/roundtrip", test_crypto_roundtrip);
  g_test_add_func ("/cc/cast/crypto/zero-length", test_crypto_zero_length);
  g_test_add_func ("/cc/cast/rtp/single-packet", test_rtp_single_packet);
  g_test_add_func ("/cc/cast/rtp/multi-packet", test_rtp_multi_packet);
  g_test_add_func ("/cc/cast/rtp/ref-always-present", test_rtp_ref_always_present);
  g_test_add_func ("/cc/cast/rtp/zero-length", test_rtp_zero_length);
  return g_test_run ();
}
