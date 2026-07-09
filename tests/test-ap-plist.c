/* Unit tests for the type-checked plist reads (src/ap/ap-plist.c): a receiver's
 * reply with a missing or mistyped key must read as absent.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib.h>
#include "ap-plist.h"

static void
test_dict_get_uint (void)
{
  plist_t dict = plist_new_dict ();
  uint64_t v = 7;

  ap_plist_dict_add_uint (dict, "dataPort", 7100);
  ap_plist_dict_add_string (dict, "eventPort", "7101");

  g_assert_cmpint (ap_plist_dict_get_uint (dict, "dataPort", &v), ==, 0);
  g_assert_cmpuint (v, ==, 7100);

  v = 7;
  g_assert_cmpint (ap_plist_dict_get_uint (dict, "eventPort", &v), ==, -1);
  g_assert_cmpint (ap_plist_dict_get_uint (dict, "missing", &v), ==, -1);
  g_assert_cmpint (ap_plist_dict_get_uint (NULL, "dataPort", &v), ==, -1);
  g_assert_cmpuint (v, ==, 7);

  plist_free (dict);
}

static void
test_wrong_containers (void)
{
  plist_t dict = plist_new_dict ();
  plist_t array = plist_new_array ();
  uint64_t v = 0;

  plist_array_append_item (array, plist_new_uint (1));
  ap_plist_dict_add_uint (dict, "streams", 3);

  /* A dictionary where an array is expected, and the other way round. */
  g_assert_cmpuint (ap_plist_array_size (ap_plist_dict_item (dict, "streams")), ==, 0);
  g_assert_null (ap_plist_array_item (dict, 0));
  g_assert_null (ap_plist_dict_item (array, "streams"));
  g_assert_cmpint (ap_plist_dict_get_uint (array, "streams", &v), ==, -1);

  g_assert_cmpuint (ap_plist_array_size (array), ==, 1);
  g_assert_nonnull (ap_plist_array_item (array, 0));
  g_assert_null (ap_plist_array_item (array, 1));

  plist_free (dict);
  plist_free (array);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/ap/plist/dict-get-uint", test_dict_get_uint);
  g_test_add_func ("/ap/plist/wrong-containers", test_wrong_containers);
  return g_test_run ();
}
