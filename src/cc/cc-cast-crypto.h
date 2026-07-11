/* cc-cast-crypto.h
 *
 * Cast Streaming ("mirroring") frame crypto: AES-128-CTR over the encoded
 * elementary-stream payload, keyed by the per-stream aesKey/aesIvMask the
 * sender generated for the OFFER. Pure and socket-free (no CcCtrl / GStreamer
 * coupling) so it is directly unit-testable. See openscreen
 * impl/frame_crypto.cc.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* Cast frame crypto uses AES-128, so key and IV mask are both 16 bytes. */
#define CC_CAST_AES_KEY_SIZE 16
#define CC_CAST_AES_IV_SIZE 16

/* Encrypt one whole encoded frame with AES-128-CTR and return a newly-allocated
* ciphertext buffer of the same length (CTR is a stream cipher, so
* out_len == len). Caller frees with g_free().
*
* The 16-byte CTR nonce / initial counter block is derived per openscreen
* impl/frame_crypto.cc: start from @aes_iv_mask, then XOR the 32-bit @frame_id
* in big-endian order into bytes 8..11 (byte 8 = most significant). Only the
* frame payload is ever encrypted — never the RTP/Cast headers.
*
* A zero-length @plaintext (e.g. a silent audio frame) is valid and yields a
* non-NULL, zero-length-safe buffer with *out_len == 0. @out_len may be NULL. */
guint8 *cc_cast_crypto_encrypt_frame (const guint8  aes_key[CC_CAST_AES_KEY_SIZE],
                                      const guint8  aes_iv_mask[CC_CAST_AES_IV_SIZE],
                                      guint32       frame_id,
                                      const guint8 *plaintext,
                                      gsize         len,
                                      gsize        *out_len);

/* AES-CTR is symmetric: decryption is the identical keystream XOR as
 * encryption. This is a thin alias kept for call-site clarity and round-trip
 * tests. */
guint8 *cc_cast_crypto_decrypt_frame (const guint8  aes_key[CC_CAST_AES_KEY_SIZE],
                                      const guint8  aes_iv_mask[CC_CAST_AES_IV_SIZE],
                                      guint32       frame_id,
                                      const guint8 *ciphertext,
                                      gsize         len,
                                      gsize        *out_len);

G_END_DECLS
