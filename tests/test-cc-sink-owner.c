/* SPDX-License-Identifier: GPL-3.0-or-later */

/* cc-comm keeps the object that embeds it alive across a read dispatch; for
 * the Cast sink that object is the sink itself. */
#include "../src/nd-cc-sink.c"

gchar *
nd_uri_helpers_generate_uri (GHashTable *params)
{
  g_assert_not_reached ();
}

GHashTable *
nd_uri_helpers_parse_uri (gchar *uri)
{
  g_assert_not_reached ();
}

static void
test_comm_owner (void)
{
  g_autoptr(NdCCSink) sink = g_object_new (ND_TYPE_CC_SINK, NULL);

  g_assert_true (sink->ctrl.comm.owner == G_OBJECT (sink));
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/cc-sink/comm-owner", test_comm_owner);
  return g_test_run ();
}
