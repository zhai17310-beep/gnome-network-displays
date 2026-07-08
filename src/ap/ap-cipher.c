/* ap-cipher.c — AirPlay 2 control-channel AEAD block cipher (framing + keying)
 * Implemented from AirPlay 2 control-channel cipher, documented in src/ap/PROTOCOL.md §7 (READ IT). ChaCha20-Poly1305 over the RTSP body in blocks.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdlib.h>
#include <string.h>

#include "ap-cipher.h"
#include "ap-crypto.h"

/*
 * Wire model (PROTOCOL.md §7)
 * --------------------------
 * Once pairing completes the RTSP body becomes a stream of independently
 * authenticated blocks.  Each block carries at most 1024 bytes of plaintext and
 * is laid out on the wire as:
 *
 *     +----------------+-------------------------+-----------------+
 *     | uint16 LE len  | ChaCha20-Poly1305 body  | Poly1305 tag    |
 *     |  (2 bytes)     |  (len bytes)            |  (16 bytes)     |
 *     +----------------+-------------------------+-----------------+
 *
 * The 2-byte length prefix is not merely framing: it is fed verbatim as the
 * AEAD associated data for that block.  The nonce is 12 bytes, four zero bytes
 * followed by a little-endian 64-bit block counter that advances once per block
 * and is tracked independently for each direction.
 *
 * The directional keys come from HKDF-SHA512 over the pairing secret with the
 * salt/info label pairs the caller supplies (Control-Salt with the write/read
 * encryption-key labels for the control channel).
 */

/* Bytes occupied by the little-endian block length prefix. */
#define AP_BLOCK_LEN_PREFIX ((size_t) 2)
/* Non-plaintext overhead carried by every block: length prefix + auth tag. */
#define AP_BLOCK_OVERHEAD (AP_BLOCK_LEN_PREFIX + AP_AUTHTAG_LENGTH)

struct _ApCipher
{
  uint8_t  send_key[32];        /* HKDF(enc_salt, enc_info) — outbound blocks. */
  uint8_t  recv_key[32];        /* HKDF(dec_salt, dec_info) — inbound blocks.  */
  uint64_t send_counter;        /* Nonce counter for the next block we send.   */
  uint64_t recv_counter;        /* Nonce counter for the next block we accept.  */
};

/* Build the 12-byte block nonce: 0x00 0x00 0x00 0x00 || LE64(counter). */
static void
ap_block_nonce (uint8_t nonce[AP_NONCE_LENGTH], uint64_t counter)
{
  memset (nonce, 0, AP_NONCE_LENGTH);
  ap_le64_store (nonce + 4, counter);
}

ApCipher *
ap_cipher_new (const uint8_t *shared_secret, size_t ss_len,
               const char *enc_salt, const char *enc_info,
               const char *dec_salt, const char *dec_info)
{
  ApCipher *self;

  self = calloc (1, sizeof (*self));
  if (self == NULL)
    return NULL;

  /* Derive the outbound (write) and inbound (read) keys separately; both
   * expand the same pairing secret under distinct salt/info labels. */
  if (ap_hkdf_extract_expand (self->send_key, sizeof (self->send_key),
                              shared_secret, ss_len, enc_salt, enc_info) < 0)
    goto fail;
  if (ap_hkdf_extract_expand (self->recv_key, sizeof (self->recv_key),
                              shared_secret, ss_len, dec_salt, dec_info) < 0)
    goto fail;

  return self;

fail:
  explicit_bzero (self, sizeof (*self));
  free (self);
  return NULL;
}

void
ap_cipher_free (ApCipher *self)
{
  if (self == NULL)
    return;
  /* Wipe the derived key material before releasing the allocation. */
  explicit_bzero (self, sizeof (*self));
  free (self);
}

ssize_t
ap_cipher_encrypt (ApCipher *self,
                   const uint8_t *plain, size_t plain_len,
                   uint8_t **out, size_t *out_len)
{
  uint64_t counter_snapshot;
  size_t nblocks, capacity, consumed;
  uint8_t *buf, *wp;

  if (self == NULL || out == NULL || out_len == NULL)
    return -1;

  *out = NULL;
  *out_len = 0;

  /* An empty body has no representation in this framing. */
  if (plain == NULL || plain_len == 0)
    return -1;

  /* Blocks needed to cover the plaintext, one per <=1024 bytes,
   * rounded up (PROTOCOL.md §7). */
  nblocks = 1 + (plain_len - 1) / AP_ENCRYPTED_BLOCK_LENGTH_MAX;
  /* Refuse a plaintext so large that the capacity below would wrap. */
  if (nblocks > (SIZE_MAX - plain_len) / AP_BLOCK_OVERHEAD)
    return -1;
  capacity = nblocks * AP_BLOCK_OVERHEAD + plain_len;

  buf = malloc (capacity);
  if (buf == NULL)
    return -1;

  /* Remember where the send counter stood so a mid-stream failure can
  * unwind it: a message that never leaves must not consume nonces. */
  counter_snapshot = self->send_counter;

  wp = buf;
  consumed = 0;
  while (consumed < plain_len)
    {
      uint8_t nonce[AP_NONCE_LENGTH];
      size_t chunk = plain_len - consumed;
      uint8_t *tag_slot;

      if (chunk > AP_ENCRYPTED_BLOCK_LENGTH_MAX)
        chunk = AP_ENCRYPTED_BLOCK_LENGTH_MAX;

      /* Write the length prefix; it doubles as this block's AAD. */
      ap_le16_store (wp, (uint16_t) chunk);
      ap_block_nonce (nonce, self->send_counter);

      /* Ciphertext lands right after the prefix, the tag right after it,
       * so the block is assembled in place with no extra copies. */
      tag_slot = wp + AP_BLOCK_LEN_PREFIX + chunk;
      if (ap_chacha20_poly1305_encrypt (wp + AP_BLOCK_LEN_PREFIX,
                                        plain + consumed, chunk,
                                        self->send_key, sizeof (self->send_key),
                                        wp, AP_BLOCK_LEN_PREFIX,
                                        tag_slot, AP_AUTHTAG_LENGTH,
                                        nonce) < 0)
        {
          self->send_counter = counter_snapshot;
          explicit_bzero (buf, capacity);
          free (buf);
          return -1;
        }

      wp += AP_BLOCK_LEN_PREFIX + chunk + AP_AUTHTAG_LENGTH;
      consumed += chunk;
      self->send_counter++;
    }

  *out = buf;
  *out_len = (size_t) (wp - buf);
  return (ssize_t) consumed;
}

ssize_t
ap_cipher_decrypt (ApCipher *self,
                   const uint8_t *cipher, size_t cipher_len,
                   uint8_t **out, size_t *out_len)
{
  uint64_t counter_snapshot;
  const uint8_t *rp, *end;
  uint8_t *plain = NULL, *wp = NULL;

  if (self == NULL || out == NULL || out_len == NULL)
    return -1;

  *out = NULL;
  *out_len = 0;

  /* Not even a length prefix yet: nothing consumed, caller keeps the tail. */
  if (cipher == NULL || cipher_len < AP_BLOCK_LEN_PREFIX)
    return 0;

  /* Snapshot for unwinding the recv counter if authentication fails. */
  counter_snapshot = self->recv_counter;

  rp = cipher;
  end = cipher + cipher_len;

  while ((size_t) (end - rp) >= AP_BLOCK_LEN_PREFIX)
    {
      uint8_t nonce[AP_NONCE_LENGTH];
      uint16_t block_len = ap_le16_load (rp);
      size_t whole = (size_t) block_len + AP_BLOCK_OVERHEAD;
      const uint8_t *tag_slot;

      /* A conforming peer never frames more than 1024 plaintext bytes
       * per block (PROTOCOL.md §7); a longer prefix is a protocol
       * violation, so reject the feed and unwind the recv counter. */
      if (block_len > AP_ENCRYPTED_BLOCK_LENGTH_MAX)
        {
          self->recv_counter = counter_snapshot;
          if (plain != NULL)
            {
              explicit_bzero (plain, cipher_len);
              free (plain);
            }
          *out = NULL;
          *out_len = 0;
          return -1;
        }

      /* Stop at the first block that hasn't fully arrived; the caller
       * retains the unconsumed remainder and re-offers it next time. */
      if ((size_t) (end - rp) < whole)
        break;

      /* Allocate the plaintext buffer lazily, only once a complete block
       * is in hand, so an incomplete first block leaves *out == NULL.
       * Stripping the per-block framing means cipher_len is a safe bound. */
      if (plain == NULL)
        {
          plain = malloc (cipher_len);
          if (plain == NULL)
            return -1;
          wp = plain;
        }

      ap_block_nonce (nonce, self->recv_counter);
      tag_slot = rp + AP_BLOCK_LEN_PREFIX + block_len;

      /* The prefix bytes are the AAD; the wrapper checks the tag in
       * constant time and reports a mismatch as failure. */
      if (ap_chacha20_poly1305_decrypt (wp, rp + AP_BLOCK_LEN_PREFIX, block_len,
                                        self->recv_key, sizeof (self->recv_key),
                                        rp, AP_BLOCK_LEN_PREFIX,
                                        tag_slot, AP_AUTHTAG_LENGTH,
                                        nonce) < 0)
        {
          self->recv_counter = counter_snapshot;
          explicit_bzero (plain, cipher_len);
          free (plain);
          *out = NULL;
          *out_len = 0;
          return -1;
        }

      wp += block_len;
      rp += whole;
      self->recv_counter++;
    }

  if (plain != NULL)
    {
      *out = plain;
      *out_len = (size_t) (wp - plain);
    }
  return (ssize_t) (rp - cipher);
}
