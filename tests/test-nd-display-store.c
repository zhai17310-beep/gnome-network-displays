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
  g_assert_false (nd_display_store_load (store, "Living Room TV", NULL, &got));

  s.width = 1280;
  s.height = 720;
  s.framerate = 30.0;
  s.preferred_protocol = 6;   /* some NdSinkProtocol value */
  s.mac = g_strdup ("aa:bb:cc:dd:ee:ff");
  s.last_ip = g_strdup ("192.168.2.61");
  nd_display_store_save (store, "Living Room TV", NULL, &s);
  nd_display_settings_clear (&s);
  g_object_unref (store);

  /* A fresh store must read the persisted values back from disk. */
  store = nd_display_store_new ();
  g_assert_true (nd_display_store_load (store, "Living Room TV", NULL, &got));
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

  nd_display_store_save_resolution (store, "Bedroom", NULL, 1920, 1080, 60.0);
  nd_display_store_save_protocol (store, "Bedroom", NULL, 3);

  g_assert_true (nd_display_store_load (store, "Bedroom", NULL, &got));
  g_assert_cmpuint (got.width, ==, 1920);
  g_assert_cmpint (got.preferred_protocol, ==, 3);
  nd_display_settings_clear (&got);

  /* -1 clears the preferred protocol (back to automatic). */
  nd_display_store_save_protocol (store, "Bedroom", NULL, -1);
  g_assert_true (nd_display_store_load (store, "Bedroom", NULL, &got));
  g_assert_cmpint (got.preferred_protocol, ==, -1);
  nd_display_settings_clear (&got);

  g_object_unref (store);
}

static void
test_list_and_remove (Fixture *f, gconstpointer unused)
{
  NdDisplayStore *store = nd_display_store_new ();

  g_auto(GStrv) keys = NULL;

  nd_display_store_save_resolution (store, "A", NULL, 1, 1, 1);
  nd_display_store_save_resolution (store, "B", NULL, 1, 1, 1);

  keys = nd_display_store_list (store);
  g_assert_cmpuint (g_strv_length (keys), ==, 2);

  nd_display_store_remove (store, "A", NULL);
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

  nd_display_store_save_identity (store, "TV", NULL, m1, 2);
  nd_display_store_save_identity (store, "TV", NULL, m2, 1);   /* union with the first */
  /* A repeat of what is already stored must not be re-added. */
  nd_display_store_save_identity (store, "TV", NULL, m2, 1);
  g_object_unref (store);

  store = nd_display_store_new ();
  g_assert_true (nd_display_store_load (store, "TV", NULL, &got));
  g_assert_cmpuint (got.n_identity, ==, 2);
  g_assert_true (g_strv_contains ((const gchar * const *) got.identity, "pkAAAA"));
  g_assert_true (g_strv_contains ((const gchar * const *) got.identity, "AA:BB:CC:DD:EE:FF"));
  g_assert_false (g_strv_contains ((const gchar * const *) got.identity, "192.168.2.61"));
  nd_display_settings_clear (&got);
  g_object_unref (store);
}

/* Two DIFFERENT displays that happen to share a name must not be confused: the
 * address each is reachable at resolves the right entry. Resolving by name alone
 * would hand both of them the first one's settings.
 *
 * The addresses are TEST-NET-1 (RFC 5737), so they can never be in the system
 * neighbour table — the MAC branch cannot fire and this deterministically
 * exercises the last-seen-address branch. */
static void
test_load_disambiguates_shared_name (Fixture *f, gconstpointer unused)
{
  NdDisplayStore *store = nd_display_store_new ();
  NdDisplaySettings a = { 0, };
  NdDisplaySettings b = { 0, };
  NdDisplaySettings got = { 0, };

  a.width = 1280;
  a.height = 720;
  a.framerate = 30.0;
  a.preferred_protocol = -1;
  a.name = g_strdup ("Living Room TV");
  a.last_ip = g_strdup ("192.0.2.10");
  nd_display_store_save (store, "tv-a", NULL, &a);

  b.width = 3840;
  b.height = 2160;
  b.framerate = 60.0;
  b.preferred_protocol = -1;
  b.name = g_strdup ("Living Room TV");
  b.last_ip = g_strdup ("192.0.2.20");
  nd_display_store_save (store, "tv-b", NULL, &b);

  nd_display_settings_clear (&a);
  nd_display_settings_clear (&b);

  /* Each address must resolve to its OWN entry, not the first name match. */
  g_assert_true (nd_display_store_load (store, "Living Room TV", "192.0.2.20", &got));
  g_assert_cmpuint (got.width, ==, 3840);
  g_assert_cmpuint (got.height, ==, 2160);
  nd_display_settings_clear (&got);

  g_assert_true (nd_display_store_load (store, "Living Room TV", "192.0.2.10", &got));
  g_assert_cmpuint (got.width, ==, 1280);
  g_assert_cmpuint (got.height, ==, 720);
  nd_display_settings_clear (&got);

  g_object_unref (store);
}

/* The name a display is presented under is PROTOCOL-DEPENDENT (AirPlay protocol composes
 * "name (model)", MICE uses the bare instance name) and the neighbour table is
 * empty for a merely-discovered display, because mDNS is multicast and we never
 * unicast it. So neither the name nor the MAC can recognise a saved display that
 * is currently presented under another protocol — only its stable identity can.
 * Without this the display reads as unsaved AND is drawn a second time as an
 * offline saved row. */
/* Two different displays with the same name: the unsaved one must not be
 * reported as saved, read the saved one's settings, overwrite them, or delete
 * them, even though the saved one was noted under that name. */
static void
test_same_name_other_device (Fixture *f, gconstpointer unused)
{
  NdDisplayStore *store = nd_display_store_new ();
  NdDisplaySettings s = { 0, };
  NdDisplaySettings got = { 0, };
  const gchar *saved_tokens[] = { "192.0.2.10", "saved-tv-token", NULL };
  const gchar *other_tokens[] = { "192.0.2.20", "other-tv-token", NULL };

  s.width = 1280;
  s.height = 720;
  s.framerate = 60.0;
  s.preferred_protocol = -1;
  s.name = g_strdup ("TV");
  s.last_ip = g_strdup ("192.0.2.10");
  nd_display_store_save (store, "mac:aa:bb:cc:00:00:02", NULL, &s);
  nd_display_store_save_identity (store, "mac:aa:bb:cc:00:00:02", NULL, saved_tokens, 2);
  nd_display_settings_clear (&s);

  nd_display_store_note_identity (store, "TV", "192.0.2.20", other_tokens, 2);
  nd_display_store_note_identity (store, "TV", "192.0.2.10", saved_tokens, 2);

  g_assert_true (nd_display_store_is_saved (store, "TV", "192.0.2.10"));
  g_assert_false (nd_display_store_is_saved (store, "TV", "192.0.2.20"));
  g_assert_false (nd_display_store_load (store, "TV", "192.0.2.20", &got));

  nd_display_store_save_resolution (store, "TV", "192.0.2.20", 3840, 2160, 30.0);
  nd_display_store_remove (store, "TV", "192.0.2.20");

  g_assert_true (nd_display_store_load (store, "TV", "192.0.2.10", &got));
  g_assert_cmpuint (got.width, ==, 1280);
  g_assert_cmpuint (got.height, ==, 720);
  nd_display_settings_clear (&got);

  g_object_unref (store);
}

static void
test_identity_resolves_across_protocol_names (Fixture *f, gconstpointer unused)
{
  NdDisplayStore *store = nd_display_store_new ();
  NdDisplaySettings s = { 0, };
  NdDisplaySettings got = { 0, };

  /* Stable tokens (AirPlay protocol public key, WFD MAC) plus the address, exactly as a
   * sink's "matches" carries them. The address is NOT identity. */
  const gchar *live[] = { "192.0.2.61", "de:f5:1b:43:ee:7a", "ap-pk-40a5", NULL };
  const gchar *other[] = { "192.0.2.61", "some-other-devices-token", NULL };

  g_autofree gchar *key = NULL;

  /* Saved while the AirPlay protocol child was current, so the entry carries THAT name. */
  s.width = 1920;
  s.height = 1080;
  s.framerate = 60.0;
  s.preferred_protocol = 6;
  s.name = g_strdup ("Living Room TV (Model X)");
  s.last_ip = g_strdup ("192.0.2.61");
  nd_display_store_save (store, "mac:f8:01:b4:0c:44:ce", NULL, &s);
  nd_display_store_save_identity (store, "mac:f8:01:b4:0c:44:ce", NULL,
                                  (const gchar * const *) live, 3);
  nd_display_settings_clear (&s);

  /* Presented under the MICE name now. Nothing has told the store its identity,
   * so it cannot be recognised — the bug. */
  g_assert_false (nd_display_store_is_saved (store, "Living Room TV", "192.0.2.61"));

  nd_display_store_note_identity (store, "Living Room TV", "192.0.2.61",
                                  (const gchar * const *) live, 3);

  /* Now it resolves to the saved entry under any of its names. */
  g_assert_true (nd_display_store_is_saved (store, "Living Room TV", "192.0.2.61"));
  g_assert_true (nd_display_store_load (store, "Living Room TV", "192.0.2.61", &got));
  g_assert_cmpuint (got.width, ==, 1920);
  g_assert_cmpint (got.preferred_protocol, ==, 6);
  nd_display_settings_clear (&got);

  /* The online key must be the canonical entry, so the offline saved row for the
   * same display is suppressed instead of drawn alongside it. */
  key = nd_display_store_online_key (store, "Living Room TV", "192.0.2.61");
  g_assert_cmpstr (key, ==, "mac:f8:01:b4:0c:44:ce");

  /* An IP is NOT identity: a different device that merely inherited the address
   * shares only that, and must not resolve to this entry — even though noting it
   * overwrites the address slot. */
  nd_display_store_note_identity (store, "Other TV", "192.0.2.61",
                                  (const gchar * const *) other, 2);
  g_assert_false (nd_display_store_is_saved (store, "Other TV", "192.0.2.61"));

  /* ...and the real display is still recognised, via its name slot. */
  g_assert_true (nd_display_store_is_saved (store, "Living Room TV", "192.0.2.61"));

  g_object_unref (store);
}

/* Folding a duplicate entry deletes the folded group straight after, so anything
 * not carried across is destroyed for good. The remembered abilities and the
 * identity tokens of BOTH sides must survive. */
static void
test_fold_preserves_lists (Fixture *f, gconstpointer unused)
{
  NdDisplayStore *store = nd_display_store_new ();
  NdDisplaySettings a = { 0, };
  NdDisplaySettings b = { 0, };
  NdDisplaySettings got = { 0, };
  gint protos_a[] = { 1 };
  gint protos_b[] = { 2 };
  const gchar *ident_a[] = { "pkAAAA", NULL };
  const gchar *ident_b[] = { "AA:BB:CC:DD:EE:FF", NULL };

  /* Two duplicate entries for the SAME display: no MAC, same last address. */
  a.name = g_strdup ("TV");
  a.last_ip = g_strdup ("192.0.2.10");
  a.width = 1280;
  a.height = 720;
  a.preferred_protocol = -1;
  a.protocols = protos_a;
  a.n_protocols = 1;
  a.identity = (gchar **) ident_a;
  a.n_identity = 1;
  nd_display_store_save (store, "dup-a", NULL, &a);

  b.name = g_strdup ("TV");
  b.last_ip = g_strdup ("192.0.2.10");
  b.preferred_protocol = -1;
  b.protocols = protos_b;
  b.n_protocols = 1;
  b.identity = (gchar **) ident_b;
  b.n_identity = 1;
  nd_display_store_save (store, "dup-b", NULL, &b);

  /* Not nd_display_settings_clear(): protocols/identity point at stack arrays. */
  g_free (a.name);
  g_free (a.last_ip);
  g_free (b.name);
  g_free (b.last_ip);

  /* Seeing the display online folds the duplicates into one canonical entry. */
  nd_display_store_note_online (store, "TV", "192.0.2.10");

  g_assert_true (nd_display_store_load (store, "TV", "192.0.2.10", &got));
  g_assert_cmpuint (got.width, ==, 1280);
  /* Both sides' abilities and identity tokens survived. */
  g_assert_cmpuint (got.n_protocols, ==, 2);
  g_assert_cmpuint (got.n_identity, ==, 2);
  nd_display_settings_clear (&got);

  g_object_unref (store);
}

/* Displays are not saved by default: an entry exists only once the user saves
 * one, so "has an entry" is the saved state. is_saved() must never mint a key. */
static void
test_is_saved (Fixture *f, gconstpointer unused)
{
  NdDisplayStore *store = nd_display_store_new ();

  g_assert_false (nd_display_store_is_saved (store, "Living Room TV", NULL));

  nd_display_store_save_resolution (store, "Living Room TV", NULL, 1920, 1080, 60.0);
  g_assert_true (nd_display_store_is_saved (store, "Living Room TV", NULL));

  nd_display_store_remove (store, "Living Room TV", NULL);
  g_assert_false (nd_display_store_is_saved (store, "Living Room TV", NULL));

  g_object_unref (store);
}

/* Forgetting an entry by its canonical KEY must delete THAT entry — even when a
 * DIFFERENT entry's display NAME happens to equal that key, and comes first in the
 * file. Re-resolving the key by name deleted the wrong display: the real one, and
 * with it the MAC, so the survivor could no longer be woken.
 *
 * This is the layout that actually broke: the MAC-keyed display leads, its "name"
 * collides with the stale duplicate's group key, and the duplicate carries a
 * different display name of its own (so the startup fold leaves it alone). */
static void
test_remove_by_key_not_name (Fixture *f, gconstpointer unused)
{
  g_autofree gchar *ini = store_ini_path ();
  g_autofree gchar *dir = g_path_get_dirname (ini);
  NdDisplayStore *store;

  g_auto(GStrv) keys = NULL;

  g_mkdir_with_parents (dir, 0755);
  g_assert_true (g_file_set_contents (
                   ini,
                   "[mac:f8:01:b4:0c:44:ce]\n"
                   "name=Living Room TV\n"
                   "mac=f8:01:b4:0c:44:ce\n"
                   "width=3840\n"
                   "height=2160\n"
                   "\n"
                   "[Living Room TV]\n"
                   "name=Stale AirPlay Entry\n"
                   "protocol=4\n",
                   -1, NULL));

  store = nd_display_store_new ();

  /* Forget the stale duplicate by its key, exactly as the offline row does. */
  nd_display_store_remove (store, "Living Room TV", NULL);

  keys = nd_display_store_list (store);
  g_assert_cmpuint (g_strv_length (keys), ==, 1);
  /* The real display — the one holding the MAC — must be the survivor. */
  g_assert_cmpstr (keys[0], ==, "mac:f8:01:b4:0c:44:ce");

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
  g_test_add ("/nd/display-store/load-disambiguates-shared-name", Fixture, NULL,
              fixture_set_up, test_load_disambiguates_shared_name, fixture_tear_down);
  g_test_add ("/nd/display-store/identity-resolves-across-protocol-names", Fixture, NULL,
              fixture_set_up, test_identity_resolves_across_protocol_names, fixture_tear_down);
  g_test_add ("/nd/display-store/same-name-other-device", Fixture, NULL,
              fixture_set_up, test_same_name_other_device, fixture_tear_down);
  g_test_add ("/nd/display-store/fold-preserves-lists", Fixture, NULL,
              fixture_set_up, test_fold_preserves_lists, fixture_tear_down);
  g_test_add ("/nd/display-store/is-saved", Fixture, NULL,
              fixture_set_up, test_is_saved, fixture_tear_down);
  g_test_add ("/nd/display-store/remove-by-key-not-name", Fixture, NULL,
              fixture_set_up, test_remove_by_key_not_name, fixture_tear_down);
  g_test_add_func ("/nd/display-store/identity-corroborate", test_identity_corroborate);
  return g_test_run ();
}
