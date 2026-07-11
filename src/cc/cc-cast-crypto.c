/* cc-cast-crypto.c
 *
 * AES-128-CTR frame crypto for the Cast Streaming ("mirroring") media path.
 * Uses nettle (already linked by the AirPlay protocol static lib), no OpenSSL. See
 * cc-cast-crypto.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <nettle/aes.h>
#include <nettle/ctr.h>

#include "cc-cast-crypto.h"

/* Build the 16-byte AES-CTR nonce / initial counter for @frame_id.
 *
 * openscreen impl/frame_crypto.cc: nonce = aes_iv_mask, then the 32-bit
 * frame_id is XORed in big-endian into bytes 8..11 (byte 8 = MSB). nettle's
 * ctr_crypt then increments this counter big-endian per 16-byte block across
 * the whole frame, giving one continuous keystream. */
static void
cc_cast_crypto_make_nonce (guint8       nonce[CC_CAST_AES_IV_SIZE],
                           const guint8 aes_iv_mask[CC_CAST_AES_IV_SIZE],
                           guint32      frame_id)
{
  memcpy (nonce, aes_iv_mask, CC_CAST_AES_IV_SIZE);
  nonce[8]  ^= (guint8) (frame_id >> 24);
  nonce[9]  ^= (guint8) (frame_id >> 16);
  nonce[10] ^= (guint8) (frame_id >> 8);
  nonce[11] ^= (guint8) (frame_id);
}

guint8 *
cc_cast_crypto_encrypt_frame (const guint8  aes_key[CC_CAST_AES_KEY_SIZE],
                              const guint8  aes_iv_mask[CC_CAST_AES_IV_SIZE],
                              guint32       frame_id,
                              const guint8 *plaintext,
                              gsize         len,
                              gsize        *out_len)
{
  struct aes128_ctx ctx;
  guint8 nonce[CC_CAST_AES_IV_SIZE];
  guint8 *out;

  cc_cast_crypto_make_nonce (nonce, aes_iv_mask, frame_id);

  /* Always return a non-NULL buffer even for a zero-length frame (g_malloc(0)
  * would return NULL), so callers can unconditionally g_free() the result. */
  out = g_malloc (len > 0 ? len : 1);

  aes128_set_encrypt_key (&ctx, aes_key);
  ctr_crypt (&ctx, (nettle_cipher_func *) aes128_encrypt,
             AES_BLOCK_SIZE, nonce, len, out, plaintext);

  if (out_len != NULL)
    *out_len = len;

  return out;
}

guint8 *
cc_cast_crypto_decrypt_frame (const guint8  aes_key[CC_CAST_AES_KEY_SIZE],
                              const guint8  aes_iv_mask[CC_CAST_AES_IV_SIZE],
                              guint32       frame_id,
                              const guint8 *ciphertext,
                              gsize         len,
                              gsize        *out_len)
{
  /* CTR decryption is the identical keystream XOR (and nettle still uses the
   * block cipher in the encrypt direction), so this is exactly encrypt. */
  return cc_cast_crypto_encrypt_frame (aes_key, aes_iv_mask, frame_id,
                                       ciphertext, len, out_len);
}
