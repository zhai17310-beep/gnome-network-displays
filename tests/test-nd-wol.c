/* Unit tests for the Wake-on-LAN magic packet builder (src/nd-wol.c). */

#include <glib.h>
#include <string.h>
#include "nd-wol.h"

static void
test_magic_packet (void)
{
  guint8 packet[ND_WOL_PACKET_LEN];
  const guint8 mac[6] = { 0x01, 0x23, 0x45, 0x67, 0x89, 0xab };
  int i;

  g_assert_true (nd_wol_build_magic_packet ("01:23:45:67:89:ab", packet));

  /* 6 sync bytes of 0xFF, then the MAC repeated 16 times. */
  for (i = 0; i < 6; i++)
    g_assert_cmpuint (packet[i], ==, 0xff);
  for (i = 0; i < 16; i++)
    g_assert_cmpmem (packet + 6 + i * 6, 6, mac, 6);

  /* Case-insensitive hex. */
  guint8 packet2[ND_WOL_PACKET_LEN];
  g_assert_true (nd_wol_build_magic_packet ("01:23:45:67:89:AB", packet2));
  g_assert_cmpmem (packet, sizeof packet, packet2, sizeof packet2);
}

static void
test_bad_mac (void)
{
  guint8 packet[ND_WOL_PACKET_LEN];

  g_assert_false (nd_wol_build_magic_packet (NULL, packet));
  g_assert_false (nd_wol_build_magic_packet ("", packet));
  g_assert_false (nd_wol_build_magic_packet ("01:23:45:67:89", packet));          /* too short */
  g_assert_false (nd_wol_build_magic_packet ("01:23:45:67:89:ab:cd", packet));    /* too long */
  g_assert_false (nd_wol_build_magic_packet ("gg:23:45:67:89:ab", packet));       /* non-hex */
  g_assert_false (nd_wol_build_magic_packet ("0123456789ab", packet));            /* no separators */
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/nd/wol/magic-packet", test_magic_packet);
  g_test_add_func ("/nd/wol/bad-mac", test_bad_mac);
  return g_test_run ();
}
