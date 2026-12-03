/* ap-crypto.c — AirPlay 2 pairing/transport crypto primitives on nettle
 * Implemented from RFC 5869 (HKDF), RFC 8032 (Ed25519), RFC 7748 (X25519/Curve25519), RFC 8439 (ChaCha20-Poly1305 AEAD), FIPS 180-4 (SHA-512)
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>

#include <nettle/chacha-poly1305.h>
#include <nettle/curve25519.h>
#include <nettle/eddsa.h>
#include <nettle/hkdf.h>
#include <nettle/hmac.h>
#include <nettle/memops.h>
#include <nettle/nettle-meta.h>
#include <nettle/sha2.h>

#include "ap-crypto.h"
#include "ap-nettle-compat.h"

/* Draw exactly len bytes of kernel randomness, retrying on short reads and
 * EINTR. Returns 0 on success, -1 if the buffer could not be filled. */
static int
draw_random (uint8_t *buf, size_t len)
{
  size_t got = 0;

  while (got < len)
    {
      ssize_t n = getrandom (buf + got, len - got, 0);

      if (n < 0)
        {
          if (errno == EINTR)
            continue;
          return -1;
        }
      if (n == 0)
        return -1;
      got += (size_t) n;
    }
  return 0;
}

/* HKDF-SHA512 (RFC 5869), single-shot extract-then-expand.
 *
 *   PRK = HMAC-SHA512(salt, ikm)
 *   OKM = HMAC-SHA512(PRK, info || 0x01)[0:okm_len]
 *
 * salt and info are NUL-terminated ASCII labels; their length is taken with
 * strlen. Because okm_len is capped at one SHA-512 block, the RFC's iterated
 * expand collapses to a single T(1) invocation, which nettle's hkdf_expand
 * performs (it appends the 0x01 counter for us). */
int
ap_hkdf_extract_expand (uint8_t *okm, size_t okm_len,
                        const uint8_t *ikm, size_t ikm_len,
                        const char *salt, const char *info)
{
  struct hmac_sha512_ctx mac;
  uint8_t prk[SHA512_DIGEST_SIZE];

  /* One expand block only: L must not exceed HashLen. */
  if (okm_len > SHA512_DIGEST_SIZE)
    return -1;

  /* Extract stage keys the HMAC with the salt and folds in the IKM. */
  hmac_sha512_set_key (&mac, strlen (salt), (const uint8_t *) salt);
  ap_hkdf_extract (&mac,
                   (nettle_hash_update_func *) hmac_sha512_update,
                   (nettle_hash_digest_func *) hmac_sha512_digest,
                   SHA512_DIGEST_SIZE,
                   ikm_len, ikm, prk);

  /* Expand stage re-keys with the PRK and stretches info into the OKM. */
  hmac_sha512_set_key (&mac, SHA512_DIGEST_SIZE, prk);
  hkdf_expand (&mac,
               (nettle_hash_update_func *) hmac_sha512_update,
               (nettle_hash_digest_func *) hmac_sha512_digest,
               SHA512_DIGEST_SIZE,
               strlen (info), (const uint8_t *) info,
               okm_len, okm);

  explicit_bzero (prk, sizeof prk);
  explicit_bzero (&mac, sizeof mac);
  return 0;
}

/* X25519 (RFC 7748). The private scalar is 32 raw random bytes; nettle's
 * curve25519_mul_g / curve25519_mul clamp the scalar per the RFC, so no
 * manual bit fixing is needed here. */
int
ap_x25519_keypair (uint8_t *public_key, uint8_t *private_key)
{
  if (draw_random (private_key, AP_X25519_KEY_LENGTH) != 0)
    return -1;

  /* Public value is the scalar multiplied by the curve base point. */
  curve25519_mul_g (public_key, private_key);
  return 0;
}

int
ap_x25519_shared_secret (uint8_t *shared_secret, const uint8_t *private_key,
                         const uint8_t *peer_public_key)
{
  uint8_t acc = 0;
  size_t i;

  /* ECDH: our scalar applied to the peer's public point. */
  curve25519_mul (shared_secret, private_key, peer_public_key);

  /* RFC 7748 §6.1: an all-zero output means the peer contributed a
   * low-order point; reject it. Fold every byte together in constant time
   * so the check does not branch on secret data. */
  for (i = 0; i < AP_X25519_KEY_LENGTH; i++)
    acc |= shared_secret[i];
  if (acc == 0)
    return -1;
  return 0;
}

/* Ed25519 (RFC 8032). The pairing code carries the private key as the
 * 64-byte concatenation seed(32) || public(32); the seed alone is the actual
 * secret from which everything else derives. */
int
ap_ed25519_keypair (uint8_t *public_key, uint8_t *private_key)
{
  if (draw_random (private_key, AP_ED25519_SEED_LENGTH) != 0)
    return -1;

  /* Compute the public key from the seed and cache it in the tail half so
   * callers see the expected seed||public layout. */
  ed25519_sha512_public_key (public_key, private_key);
  memcpy (private_key + AP_ED25519_SEED_LENGTH, public_key,
          AP_ED25519_PUBLIC_KEY_LENGTH);
  return 0;
}

int
ap_ed25519_sign (uint8_t *signature, const uint8_t *message, size_t message_len,
                 const uint8_t *private_key)
{
  uint8_t public_key[ED25519_KEY_SIZE];

  /* nettle's signer wants the seed and the matching public key as separate
   * arguments. Recompute the public key from the seed rather than trusting
   * the tail of the incoming blob, so a mismatched buffer cannot yield a
   * signature that fails to verify. */
  ed25519_sha512_public_key (public_key, private_key);
  ed25519_sha512_sign (public_key, private_key, message_len, message, signature);
  return 0;
}

int
ap_ed25519_verify (const uint8_t *signature, const uint8_t *message,
                   size_t message_len, const uint8_t *public_key)
{
  /* nettle reports 1 for a good signature; translate to this module's
   * convention of 0 == valid, -1 == invalid. */
  if (ed25519_sha512_verify (public_key, message_len, message, signature) == 1)
    return 0;
  return -1;
}

/* ChaCha20-Poly1305 AEAD (RFC 8439) with the 96-bit IETF nonce. Optional
 * associated data is authenticated but not encrypted. */
int
ap_chacha20_poly1305_encrypt (uint8_t *cipher, const uint8_t *plain, size_t plain_len,
                              const uint8_t *key, size_t key_len,
                              const void *ad, size_t ad_len,
                              uint8_t *tag, size_t tag_len,
                              const uint8_t nonce[AP_NONCE_LENGTH])
{
  struct chacha_poly1305_ctx ctx;

  /* Require the full 16-byte tag: a caller-supplied tag_len of 0 would make
   * the paired decrypt authenticate nothing and accept any ciphertext. */
  if (key_len != CHACHA_POLY1305_KEY_SIZE || tag_len != AP_AUTHTAG_LENGTH)
    return -1;

  chacha_poly1305_set_key (&ctx, key);
  chacha_poly1305_set_nonce (&ctx, nonce);
  if (ad_len > 0)
    chacha_poly1305_update (&ctx, ad_len, ad);
  chacha_poly1305_encrypt (&ctx, plain_len, cipher, plain);
  ap_chacha_poly1305_digest (&ctx, tag);
  explicit_bzero (&ctx, sizeof ctx);
  return 0;
}

int
ap_chacha20_poly1305_decrypt (uint8_t *plain, const uint8_t *cipher, size_t cipher_len,
                              const uint8_t *key, size_t key_len,
                              const void *ad, size_t ad_len,
                              const uint8_t *tag, size_t tag_len,
                              const uint8_t nonce[AP_NONCE_LENGTH])
{
  struct chacha_poly1305_ctx ctx;
  uint8_t expected_tag[CHACHA_POLY1305_DIGEST_SIZE];

  /* Require the full 16-byte tag: a tag_len of 0 would make the constant-time
   * compare below succeed on any input, authenticating forged ciphertext. */
  if (key_len != CHACHA_POLY1305_KEY_SIZE || tag_len != AP_AUTHTAG_LENGTH)
    return -1;

  chacha_poly1305_set_key (&ctx, key);
  chacha_poly1305_set_nonce (&ctx, nonce);
  if (ad_len > 0)
    chacha_poly1305_update (&ctx, ad_len, ad);
  chacha_poly1305_decrypt (&ctx, cipher_len, plain, cipher);
  ap_chacha_poly1305_digest (&ctx, expected_tag);

  /* nettle recovers the plaintext unconditionally, so authentication is our
   * responsibility. Compare in constant time and, on any mismatch, wipe the
   * recovered bytes before returning so a forgery is never handed back as
   * genuine plaintext. */
  if (memeql_sec (expected_tag, tag, tag_len) == 0)
    {
      explicit_bzero (plain, cipher_len);
      explicit_bzero (&ctx, sizeof ctx);
      explicit_bzero (expected_tag, sizeof expected_tag);
      return -1;
    }
  explicit_bzero (&ctx, sizeof ctx);
  explicit_bzero (expected_tag, sizeof expected_tag);
  return 0;
}

/* Map a single hex digit to its 0-15 value, or -1 when the character is not a
 * hex digit. */
static int
hex_nibble (char c)
{
  switch (c)
    {
    case '0':
    case '1':
    case '2':
    case '3':
    case '4':
    case '5':
    case '6':
    case '7':
    case '8':
    case '9':
      return c - '0';

    case 'a':
    case 'b':
    case 'c':
    case 'd':
    case 'e':
    case 'f':
      return c - 'a' + 10;

    case 'A':
    case 'B':
    case 'C':
    case 'D':
    case 'E':
    case 'F':
      return c - 'A' + 10;

    default:
      return -1;
    }
}

/* Decode a lowercase/uppercase hex string into out_len bytes, stopping early
 * if the input runs out of digit pairs. */
void
ap_hexread (uint8_t *out, size_t out_len, const char *in)
{
  size_t i;

  for (i = 0; i < out_len && in[0] != '\0' && in[1] != '\0'; i++)
    {
      int hi = hex_nibble (in[0]);
      int lo = hex_nibble (in[1]);

      if (hi < 0 || lo < 0)
        break;
      out[i] = (uint8_t) ((hi << 4) | lo);
      in += 2;
    }
}

/* Encode in_len bytes as a NUL-terminated lowercase hex string; the caller
 * must provide room for 2*in_len + 1 characters. */
void
ap_bytes_to_hex (char *out, const uint8_t *in, size_t in_len)
{
  size_t i;

  /* Each call writes two hex chars plus a NUL; the NUL after the final byte
   * terminates the string, and earlier NULs are overwritten by the next byte. */
  for (i = 0; i < in_len; i++)
    snprintf (out + 2 * i, 3, "%02x", in[i]);
}
