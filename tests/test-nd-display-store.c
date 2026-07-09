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
  return g_test_run ();
}
