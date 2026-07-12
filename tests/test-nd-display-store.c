/* Unit tests for the persistent per-display settings store
 * (src/nd-display-store.c). Runs against a private temporary XDG config dir.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib.h>
#include <glib/gstdio.h>
#include "nd-display-store.h"

typedef struct { int unused;
} Fixture;

/* g_get_user_config_dir() caches on first use, so XDG_CONFIG_HOME is set once in
 * main(); each test just starts from an empty store by removing the ini. */
static gchar *
store_ini_path (void)
{
  return g_build_filename (g_get_user_config_dir (), "gnome-network-displays", "displays.ini", NULL);
}

static void
fixture_set_up (Fixture *f, gconstpointer unused)
{
  g_autofree gchar *ini = store_ini_path ();

  g_remove (ini);
}

static void
fixture_tear_down (Fixture *f, gconstpointer unused)
{
  g_autofree gchar *ini = store_ini_path ();

  g_remove (ini);
}

static void
test_roundtrip (Fixture *f, gconstpointer unused)
{
  NdDisplayStore *store = nd_display_store_new ();
  NdDisplaySettings s = { 0, };
  NdDisplaySettings got = { 0, };

  /* Unknown display. */
  g_assert_false (nd_display_store_load (store, "Living Room TV", &got));

  s.width = 1280;
  s.height = 720;
  s.framerate = 30.0;
  s.preferred_protocol = 6;   /* some NdSinkProtocol value */
  s.mac = g_strdup ("aa:bb:cc:dd:ee:ff");
  s.last_ip = g_strdup ("192.168.2.61");
  nd_display_store_save (store, "Living Room TV", &s);
  nd_display_settings_clear (&s);
  g_object_unref (store);

  /* A fresh store must read the persisted values back from disk. */
  store = nd_display_store_new ();
  g_assert_true (nd_display_store_load (store, "Living Room TV", &got));
  g_assert_cmpuint (got.width, ==, 1280);
  g_assert_cmpuint (got.height, ==, 720);
  g_assert_cmpfloat (got.framerate, ==, 30.0);
  g_assert_cmpint (got.preferred_protocol, ==, 6);
  g_assert_cmpstr (got.mac, ==, "aa:bb:cc:dd:ee:ff");
  g_assert_cmpstr (got.last_ip, ==, "192.168.2.61");
  nd_display_settings_clear (&got);

  g_object_unref (store);
}

static void
test_partial_updates (Fixture *f, gconstpointer unused)
{
  NdDisplayStore *store = nd_display_store_new ();
  NdDisplaySettings got = { 0, };

  nd_display_store_save_resolution (store, "Bedroom", 1920, 1080, 60.0);
  nd_display_store_save_protocol (store, "Bedroom", 3);

  g_assert_true (nd_display_store_load (store, "Bedroom", &got));
  g_assert_cmpuint (got.width, ==, 1920);
  g_assert_cmpint (got.preferred_protocol, ==, 3);
  nd_display_settings_clear (&got);

  /* -1 clears the preferred protocol (back to automatic). */
  nd_display_store_save_protocol (store, "Bedroom", -1);
  g_assert_true (nd_display_store_load (store, "Bedroom", &got));
  g_assert_cmpint (got.preferred_protocol, ==, -1);
  nd_display_settings_clear (&got);

  g_object_unref (store);
}

static void
test_list_and_remove (Fixture *f, gconstpointer unused)
{
  NdDisplayStore *store = nd_display_store_new ();

  g_auto(GStrv) keys = NULL;

  nd_display_store_save_resolution (store, "A", 1, 1, 1);
  nd_display_store_save_resolution (store, "B", 1, 1, 1);

  keys = nd_display_store_list (store);
  g_assert_cmpuint (g_strv_length (keys), ==, 2);

  nd_display_store_remove (store, "A");
  g_clear_pointer (&keys, g_strfreev);
  keys = nd_display_store_list (store);
  g_assert_cmpuint (g_strv_length (keys), ==, 1);
  g_assert_cmpstr (keys[0], ==, "B");

  g_object_unref (store);
}

/* The pure corroboration used to decide whether a live device is the same
 * display as a saved entry. Only STABLE tokens count; IPs are ignored. */
static void
test_identity_corroborate (void)
{
  const gchar * const ap[]    = { "pkAAAA", "192.168.2.61", NULL };  /* AirPlay protocol pk + IP */
  const gchar * const ap_ip2[] = { "pkAAAA", "192.168.2.99", NULL };  /* same pk, new IP */
  const gchar * const other[] = { "pkBBBB", "192.168.2.61", NULL };  /* other device, same IP */
  const gchar * const cc_ip[] = { "192.168.2.61", NULL };            /* Chromecast: IP only */
  const gchar * const mac_u[] = { "AA:BB:CC:DD:EE:FF", NULL };
  const gchar * const mac_l[] = { "aa:bb:cc:dd:ee:ff", NULL };
  const gchar * const cast_id[] = { "0123456789abcdef0123456789abcdef", NULL };
  const gchar * const cast_id2[] = { "fedcba9876543210fedcba9876543210", NULL };

  /* Legacy entry (no stored identity) always corroborates -> inherit as before. */
  g_assert_true (nd_display_store_identity_corroborate (NULL, 0, ap, 2));

  /* Same stable token, different IP -> the same display. */
  g_assert_true (nd_display_store_identity_corroborate (ap, 2, ap_ip2, 2));

  /* Different stable token, SAME IP -> a different device (IP is ignored). */
  g_assert_false (nd_display_store_identity_corroborate (ap, 2, other, 2));

  /* Live device advertises no stable token (Chromecast IP-only) -> cannot
   * disprove identity, so trust. */
  g_assert_true (nd_display_store_identity_corroborate (ap, 2, cc_ip, 1));

  /* Stored entry has no stable token -> trust. */
  g_assert_true (nd_display_store_identity_corroborate (cc_ip, 1, other, 2));

  /* Stable-token compare is case-insensitive (MAC casing varies). */
  g_assert_true (nd_display_store_identity_corroborate (mac_u, 1, mac_l, 1));

  /* Saved over Cast (its id), seen now over Wi-Fi Direct (its MAC): different
   * kinds of token cannot disprove each other -> trust. */
  g_assert_true (nd_display_store_identity_corroborate (cast_id, 1, mac_u, 1));

  /* Two Cast ids that differ -> a different device. */
  g_assert_false (nd_display_store_identity_corroborate (cast_id, 1, cast_id2, 1));
}

/* save_identity keeps only stable tokens, and merges (never replaces) so a
 * transient discovery drop cannot erase a remembered identity. */
static void
test_save_identity (Fixture *f, gconstpointer unused)
{
  NdDisplayStore *store = nd_display_store_new ();
  NdDisplaySettings got = { 0, };
  const gchar * const m1[] = { "pkAAAA", "192.168.2.61", NULL };  /* stable + IP */
  const gchar * const m2[] = { "AA:BB:CC:DD:EE:FF", NULL };       /* a second stable token */

  nd_display_store_save_identity (store, "TV", m1, 2);
  nd_display_store_save_identity (store, "TV", m2, 1);   /* union with the first */
  g_object_unref (store);

  store = nd_display_store_new ();
  g_assert_true (nd_display_store_load (store, "TV", &got));
  g_assert_cmpuint (got.n_identity, ==, 2);
  g_assert_true (g_strv_contains ((const gchar * const *) got.identity, "pkAAAA"));
  g_assert_true (g_strv_contains ((const gchar * const *) got.identity, "AA:BB:CC:DD:EE:FF"));
  g_assert_false (g_strv_contains ((const gchar * const *) got.identity, "192.168.2.61"));
  nd_display_settings_clear (&got);
  g_object_unref (store);
}

int
main (int argc, char **argv)
{
  g_autofree gchar *tmp = NULL;

  g_test_init (&argc, &argv, NULL);

  /* Point the store at a private config dir before anything reads it. */
  tmp = g_dir_make_tmp ("nd-display-store-test-XXXXXX", NULL);
  g_assert_nonnull (tmp);
  g_setenv ("XDG_CONFIG_HOME", tmp, TRUE);
  (void) g_get_user_config_dir ();   /* force the cache to our temp dir */

  g_test_add ("/nd/display-store/roundtrip", Fixture, NULL,
              fixture_set_up, test_roundtrip, fixture_tear_down);
  g_test_add ("/nd/display-store/partial-updates", Fixture, NULL,
              fixture_set_up, test_partial_updates, fixture_tear_down);
  g_test_add ("/nd/display-store/list-and-remove", Fixture, NULL,
              fixture_set_up, test_list_and_remove, fixture_tear_down);
  g_test_add ("/nd/display-store/save-identity", Fixture, NULL,
              fixture_set_up, test_save_identity, fixture_tear_down);
  g_test_add_func ("/nd/display-store/identity-corroborate", test_identity_corroborate);
  return g_test_run ();
}
