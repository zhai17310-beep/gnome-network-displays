/* Unit tests for the AirPlay protocol crypto primitives (src/ap/ap-crypto.c).
 * These back all HomeKit pairing and mirror-stream key derivation, so they are
 * pinned with known-answer vectors and round-trip/tamper checks.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib.h>
#include <string.h>
#include "ap-crypto.h"

static void
from_hex (guint8 *out, const char *hex)
{
  ap_hexread (out, strlen (hex) / 2, hex);
}

/* HKDF-SHA512 known answer (golden OKM precomputed with Python hmac/hashlib for
 * ikm=0x00..0x1f, salt="AirPlay-Test-Salt", info="AirPlay-Test-Info", L=32). */
static void
test_hkdf_kat (void)
{
  guint8 ikm[32], okm[32], expect[32];
  int i;

  for (i = 0; i < 32; i++)
    ikm[i] = (guint8) i;
  from_hex (expect, "098606ea2665dcc44685fb2219910b90c0e2ecc6a906a547c65419e31b33bc5d");

  g_assert_cmpint (ap_hkdf_extract_expand (okm, sizeof okm, ikm, sizeof ikm,
                                           "AirPlay-Test-Salt", "AirPlay-Test-Info"), ==, 0);
  g_assert_cmpmem (okm, sizeof okm, expect, sizeof expect);

  /* Different info must yield a different key; same inputs are deterministic. */
  guint8 okm2[32], okm3[32];
  ap_hkdf_extract_expand (okm2, sizeof okm2, ikm, sizeof ikm, "AirPlay-Test-Salt", "Other-Info");
  ap_hkdf_extract_expand (okm3, sizeof okm3, ikm, sizeof ikm, "AirPlay-Test-Salt", "AirPlay-Test-Info");
  g_assert_cmpint (memcmp (okm, okm2, 32), !=, 0);
  g_assert_cmpmem (okm, 32, okm3, 32);
}

/* X25519, RFC 7748 section 6.1 test vectors. */
static void
test_x25519_kat (void)
{
  guint8 alice_priv[32], alice_pub[32], bob_priv[32], bob_pub[32], expect[32];
  guint8 shared_a[32], shared_b[32];

  from_hex (alice_priv, "77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
  from_hex (alice_pub,  "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a");
  from_hex (bob_priv,   "5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb");
  from_hex (bob_pub,    "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f");
  from_hex (expect,     "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742");

  g_assert_cmpint (ap_x25519_shared_secret (shared_a, alice_priv, bob_pub), ==, 0);
  g_assert_cmpint (ap_x25519_shared_secret (shared_b, bob_priv, alice_pub), ==, 0);
  g_assert_cmpmem (shared_a, 32, expect, 32);
  g_assert_cmpmem (shared_b, 32, expect, 32);   /* ECDH symmetry */
}

/* Ed25519 sign/verify round-trip and tamper rejection. */
static void
test_ed25519_roundtrip (void)
{
  guint8 priv[AP_ED25519_PRIVATE_KEY_LENGTH];
  guint8 pub[AP_ED25519_PUBLIC_KEY_LENGTH];
  guint8 sig[AP_ED25519_SIGNATURE_LENGTH];
  const guint8 msg[] = "the quick brown fox";

  g_assert_cmpint (ap_ed25519_keypair (pub, priv), ==, 0);
  g_assert_cmpint (ap_ed25519_sign (sig, msg, sizeof msg, priv), ==, 0);
  g_assert_cmpint (ap_ed25519_verify (sig, msg, sizeof msg, pub), ==, 0);

  /* A flipped signature byte must fail. */
  sig[0] ^= 0x01;
  g_assert_cmpint (ap_ed25519_verify (sig, msg, sizeof msg, pub), ==, -1);
  sig[0] ^= 0x01;

  /* A flipped message byte must fail. */
  guint8 bad[sizeof msg];
  memcpy (bad, msg, sizeof msg);
  bad[3] ^= 0x01;
  g_assert_cmpint (ap_ed25519_verify (sig, bad, sizeof bad, pub), ==, -1);
}

/* ChaCha20-Poly1305 AEAD round-trip, tag tamper and AAD binding. */
static void
test_chacha_poly1305 (void)
{
  guint8 key[32], nonce[AP_NONCE_LENGTH] = { 0 };
  const guint8 plain[] = "screen mirror access unit payload";
  const guint8 ad[] = { 0xde, 0xad, 0xbe, 0xef, 0x01, 0x02 };
  guint8 cipher[sizeof plain], dec[sizeof plain], tag[AP_AUTHTAG_LENGTH];
  int i;

  for (i = 0; i < 32; i++)
    key[i] = (guint8) (i * 3 + 1);
  nonce[4] = 0x2a;   /* an 8-byte LE counter, as the mirror path uses */

  g_assert_cmpint (ap_chacha20_poly1305_encrypt (cipher, plain, sizeof plain, key, 32,
                                                 ad, sizeof ad, tag, sizeof tag, nonce), ==, 0);
  /* Ciphertext must differ from plaintext. */
  g_assert_cmpint (memcmp (cipher, plain, sizeof plain), !=, 0);

  g_assert_cmpint (ap_chacha20_poly1305_decrypt (dec, cipher, sizeof plain, key, 32,
                                                 ad, sizeof ad, tag, sizeof tag, nonce), ==, 0);
  g_assert_cmpmem (dec, sizeof plain, plain, sizeof plain);

  /* Tampered tag must be rejected. */
  guint8 bad_tag[AP_AUTHTAG_LENGTH];
  memcpy (bad_tag, tag, sizeof tag);
  bad_tag[0] ^= 0x01;
  g_assert_cmpint (ap_chacha20_poly1305_decrypt (dec, cipher, sizeof plain, key, 32,
                                                 ad, sizeof ad, bad_tag, sizeof tag, nonce), ==, -1);

  /* Wrong associated data must be rejected (the header binds the frame). */
  guint8 bad_ad[sizeof ad];
  memcpy (bad_ad, ad, sizeof ad);
  bad_ad[0] ^= 0x01;
  g_assert_cmpint (ap_chacha20_poly1305_decrypt (dec, cipher, sizeof plain, key, 32,
                                                 bad_ad, sizeof bad_ad, tag, sizeof tag, nonce), ==, -1);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/ap/crypto/hkdf-kat", test_hkdf_kat);
  g_test_add_func ("/ap/crypto/x25519-kat", test_x25519_kat);
  g_test_add_func ("/ap/crypto/ed25519-roundtrip", test_ed25519_roundtrip);
  g_test_add_func ("/ap/crypto/chacha20-poly1305", test_chacha_poly1305);
  return g_test_run ();
}
