/* ap-crypto.h — AirPlay 2 pairing crypto primitives (nettle) + constants
 *
 * Thin wrappers over nettle/hogweed (HKDF-SHA512, X25519, Ed25519,
 * ChaCha20-Poly1305). The AP_* constants are HomeKit/Apple spec values,
 * identical for audio and mirroring.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <stdint.h>
#include <stddef.h>

/* HomeKit / AirPlay 2 pairing constants (spec values). */
#define AP_SRP_USER_NAME "Pair-Setup"

#define AP_CONTROL_SALT "Control-Salt"
#define AP_CONTROL_ENC_INFO "Control-Write-Encryption-Key"
#define AP_CONTROL_DEC_INFO "Control-Read-Encryption-Key"

/* The event channel (receiver's eventPort): same ChaCha20-Poly1305 framing as
 * the control channel, same pair-verify ecdh ikm, different labels. The receiver
 * pushes events to us over it (read = receiver->sender). */
#define AP_EVENTS_SALT "Events-Salt"
#define AP_EVENTS_ENC_INFO "Events-Write-Encryption-Key"
#define AP_EVENTS_DEC_INFO "Events-Read-Encryption-Key"

#define AP_NONCE_LENGTH 12
#define AP_AUTHTAG_LENGTH 16
#define AP_ENCRYPTED_BLOCK_LENGTH_MAX 1024

#define AP_AUDIO_KEY_LEN 32
#define AP_ED25519_SIGNATURE_LENGTH 64
#define AP_ED25519_PUBLIC_KEY_LENGTH 32
#define AP_ED25519_SEED_LENGTH 32
#define AP_ED25519_PRIVATE_KEY_LENGTH 64        /* seed || public key */
#define AP_X25519_KEY_LENGTH 32

#define AP_PAIR_VERIFY_ENC_SALT "Pair-Verify-Encrypt-Salt"
#define AP_PAIR_VERIFY_ENC_INFO "Pair-Verify-Encrypt-Info"

#define AP_PAIR_SETUP_ENC_SALT "Pair-Setup-Encrypt-Salt"
#define AP_PAIR_SETUP_ENC_INFO "Pair-Setup-Encrypt-Info"
#define AP_PAIR_SETUP_ACCESSORY_SIGN_SALT "Pair-Setup-Accessory-Sign-Salt"
#define AP_PAIR_SETUP_ACCESSORY_SIGN_INFO "Pair-Setup-Accessory-Sign-Info"
#define AP_PAIR_SETUP_CONTROLLER_SIGN_SALT "Pair-Setup-Controller-Sign-Salt"
#define AP_PAIR_SETUP_CONTROLLER_SIGN_INFO "Pair-Setup-Controller-Sign-Info"

/* HKDF-SHA512 extract+expand (RFC 5869). salt/info are NUL-terminated strings.
 * okm_len must be <= 64. Returns 0 on success, -1 on error. */
int ap_hkdf_extract_expand (uint8_t       *okm,
                            size_t         okm_len,
                            const uint8_t *ikm,
                            size_t         ikm_len,
                            const char    *salt,
                            const char    *info);

/* X25519. keypair fills a fresh key pair; shared_secret computes the ECDH
* agreement. All buffers are AP_X25519_KEY_LENGTH bytes. Return 0 / -1. */
int ap_x25519_keypair (uint8_t *public_key,
                       uint8_t *private_key);
int ap_x25519_shared_secret (uint8_t       *shared_secret,
                             const uint8_t *private_key,
                             const uint8_t *peer_public_key);

/* Ed25519. private_key is the AP_ED25519_PRIVATE_KEY_LENGTH (64) byte
 * seed||public layout used by the pairing code. ed25519_verify returns 0 when
 * the signature is valid, -1 otherwise. */
int ap_ed25519_keypair (uint8_t *public_key,
                        uint8_t *private_key);
int ap_ed25519_sign (uint8_t       *signature,
                     const uint8_t *message,
                     size_t         message_len,
                     const uint8_t *private_key);
int ap_ed25519_verify (const uint8_t *signature,
                       const uint8_t *message,
                       size_t         message_len,
                       const uint8_t *public_key);

/* ChaCha20-Poly1305 AEAD. decrypt verifies the tag (constant time) and returns
 * -1 on mismatch. nonce is AP_NONCE_LENGTH bytes; tag_len must equal
 * AP_AUTHTAG_LENGTH (16) or the call fails with -1. */
int ap_chacha20_poly1305_encrypt (uint8_t       *cipher,
                                  const uint8_t *plain,
                                  size_t         plain_len,
                                  const uint8_t *key,
                                  size_t         key_len,
                                  const void    *ad,
                                  size_t         ad_len,
                                  uint8_t       *tag,
                                  size_t         tag_len,
                                  const uint8_t  nonce[AP_NONCE_LENGTH]);
int ap_chacha20_poly1305_decrypt (uint8_t       *plain,
                                  const uint8_t *cipher,
                                  size_t         cipher_len,
                                  const uint8_t *key,
                                  size_t         key_len,
                                  const void    *ad,
                                  size_t         ad_len,
                                  const uint8_t *tag,
                                  size_t         tag_len,
                                  const uint8_t  nonce[AP_NONCE_LENGTH]);

/* Small helpers used by the pairing/transport code. */
void ap_hexread (uint8_t    *out,
                 size_t      out_len,
                 const char *in);
void ap_bytes_to_hex (char          *out,
                      const uint8_t *in,
                      size_t         in_len);

static inline void
ap_le16_store (uint8_t p[2], uint16_t v)
{
  p[0] = (uint8_t) v;
  p[1] = (uint8_t) (v >> 8);
}
static inline uint16_t
ap_le16_load (const uint8_t p[2])
{
  return (uint16_t) p[0] | ((uint16_t) p[1] << 8);
}
static inline void
ap_le64_store (uint8_t p[8], uint64_t v)
{
  int i;

  for (i = 0; i < 8; i++)
    p[i] = (uint8_t) (v >> (8 * i));
}
