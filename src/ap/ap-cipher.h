/* ap-cipher.h — AirPlay 2 control-channel AEAD block cipher
 *
 * After pairing, the RTSP control channel is a ChaCha20-Poly1305 block stream:
 * each block is [uint16 LE length][ciphertext][16-byte tag], with a per-
 * direction 64-bit counter nonce and the length prefix as associated data.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>

typedef struct _ApCipher ApCipher;

/* Derive the two directional keys from @shared_secret via HKDF-SHA512 using the
 * given salt/info strings (e.g. AP_CONTROL_SALT / AP_CONTROL_ENC_INFO /
 * AP_CONTROL_DEC_INFO). Returns NULL on error. */
ApCipher *ap_cipher_new (const uint8_t *shared_secret,
                         size_t         ss_len,
                         const char    *enc_salt,
                         const char    *enc_info,
                         const char    *dec_salt,
                         const char    *dec_info);

void ap_cipher_free (ApCipher *self);

/* Encrypt all of @plain into a freshly-allocated *out. Returns the number of
 * plaintext bytes consumed (== plain_len) on success, -1 on error. */
ssize_t ap_cipher_encrypt (ApCipher      *self,
                           const uint8_t *plain,
                           size_t         plain_len,
                           uint8_t      **out,
                           size_t        *out_len);

/* Decrypt as many whole blocks as are present in @cipher into a freshly-
 * allocated *out (plaintext). Returns the number of ciphertext bytes consumed
 * (0 if a whole block is not yet available, so the caller keeps the tail), or
 * -1 on authentication failure. */
ssize_t ap_cipher_decrypt (ApCipher      *self,
                           const uint8_t *cipher,
                           size_t         cipher_len,
                           uint8_t      **out,
                           size_t        *out_len);
