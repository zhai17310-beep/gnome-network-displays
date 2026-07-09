/* Unit tests for HomeKit TLV8 encode/decode (src/ap/ap-tlv.c),
 * the wire format of every pair-setup/pair-verify message.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib.h>
#include <string.h>
#include "ap-tlv.h"

/* Encode a set of values into a freshly-sized buffer (two-call sizing). */
static guint8 *
tlv_encode (tlv_values_t *v, gsize *out_len)
{
  size_t size = 0;
  guint8 *buf;

  /* First call with a zero-size buffer reports the required size. */
  g_assert_cmpint (tlv_format (v, NULL, &size), ==, TLV_ERROR_INSUFFICIENT_SIZE);
  g_assert_cmpuint (size, >, 0);

  buf = g_malloc (size);
  g_assert_cmpint (tlv_format (v, buf, &size), ==, 0);
  *out_len = size;
  return buf;
}

static void
test_roundtrip (void)
{
  tlv_values_t *v = tlv_new ();
  tlv_values_t *parsed = tlv_new ();
  const guint8 pubkey[32] = { 1, 2, 3, 4, 5 };
  guint8 state = 3;
  g_autofree guint8 *buf = NULL;
  gsize len = 0;
  tlv_t *t;

  tlv_add_value (v, AP2_TLVType_State, &state, sizeof state);
  tlv_add_value (v, AP2_TLVType_PublicKey, pubkey, sizeof pubkey);

  buf = tlv_encode (v, &len);
  g_assert_cmpint (tlv_parse (buf, len, parsed), ==, 0);

  t = tlv_get_value (parsed, AP2_TLVType_State);
  g_assert_nonnull (t);
  g_assert_cmpuint (t->size, ==, 1);
  g_assert_cmpuint (t->value[0], ==, 3);

  t = tlv_get_value (parsed, AP2_TLVType_PublicKey);
  g_assert_nonnull (t);
  g_assert_cmpmem (t->value, t->size, pubkey, sizeof pubkey);

  /* Absent type returns NULL. */
  g_assert_null (tlv_get_value (parsed, AP2_TLVType_Signature));

  tlv_free (v);
  tlv_free (parsed);
}

/* HomeKit fragments values longer than 255 bytes into 255-byte chunks of the
 * same type; the decoder must reassemble them. */
static void
test_fragmentation (void)
{
  tlv_values_t *v = tlv_new ();
  tlv_values_t *parsed = tlv_new ();
  guint8 big[600];
  g_autofree guint8 *buf = NULL;
  gsize len = 0;
  tlv_t *t;
  guint i;

  for (i = 0; i < sizeof big; i++)
    big[i] = (guint8) (i * 7 + 3);

  tlv_add_value (v, AP2_TLVType_EncryptedData, big, sizeof big);
  buf = tlv_encode (v, &len);
  /* On the wire it must be larger than the payload (fragment headers). */
  g_assert_cmpuint (len, >, sizeof big);

  g_assert_cmpint (tlv_parse (buf, len, parsed), ==, 0);
  t = tlv_get_value (parsed, AP2_TLVType_EncryptedData);
  g_assert_nonnull (t);
  g_assert_cmpuint (t->size, ==, sizeof big);
  g_assert_cmpmem (t->value, t->size, big, sizeof big);

  tlv_free (v);
  tlv_free (parsed);
}

static void
test_zero_length (void)
{
  tlv_values_t *v = tlv_new ();
  tlv_values_t *parsed = tlv_new ();
  g_autofree guint8 *buf = NULL;
  gsize len = 0;
  tlv_t *t;

  /* A present-but-empty value (e.g. a fragment ACK) must survive. */
  tlv_add_value (v, AP2_TLVType_FragmentData, NULL, 0);
  tlv_add_value (v, AP2_TLVType_State, (const guint8[]){ 1 }, 1);

  buf = tlv_encode (v, &len);
  g_assert_cmpint (tlv_parse (buf, len, parsed), ==, 0);

  t = tlv_get_value (parsed, AP2_TLVType_FragmentData);
  g_assert_nonnull (t);
  g_assert_cmpuint (t->size, ==, 0);

  tlv_free (v);
  tlv_free (parsed);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/ap/tlv/roundtrip", test_roundtrip);
  g_test_add_func ("/ap/tlv/fragmentation", test_fragmentation);
  g_test_add_func ("/ap/tlv/zero-length", test_zero_length);
  return g_test_run ();
}
