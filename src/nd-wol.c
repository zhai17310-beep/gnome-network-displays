/* nd-wol.c — Wake-on-LAN magic packet
 *
 * See nd-wol.h. A magic packet is 6 bytes of 0xFF followed by the target MAC
 * repeated 16 times, sent as a UDP broadcast (the discard port, 9).
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "gnome-network-displays-config.h"
#include "nd-wol.h"

#include <stdio.h>
#include <string.h>
#include <gio/gio.h>

static gboolean
parse_mac (const gchar *mac, guint8 out[6])
{
  guint values[6];
  char extra;
  gint n;

  if (!mac)
    return FALSE;

  /* The trailing %c catches a 7th group / junk: a clean MAC leaves nothing to
   * read, so sscanf returns exactly 6. */
  n = sscanf (mac, "%x:%x:%x:%x:%x:%x%c",
              &values[0], &values[1], &values[2],
              &values[3], &values[4], &values[5], &extra);
  if (n != 6)
    return FALSE;

  for (gint i = 0; i < 6; i++)
    {
      if (values[i] > 0xff)
        return FALSE;
      out[i] = (guint8) values[i];
    }
  return TRUE;
}

gboolean
nd_wol_build_magic_packet (const gchar *mac, guint8 out[ND_WOL_PACKET_LEN])
{
  guint8 hw[6];

  if (!parse_mac (mac, hw))
    return FALSE;

  memset (out, 0xff, 6);
  for (gint i = 0; i < 16; i++)
    memcpy (out + 6 + i * 6, hw, 6);
  return TRUE;
}

gboolean
nd_wol_wake (const gchar *mac, GError **error)
{
  guint8 packet[ND_WOL_PACKET_LEN];

  g_autoptr(GSocket) socket = NULL;
  g_autoptr(GInetAddress) broadcast = NULL;
  g_autoptr(GSocketAddress) address = NULL;

  if (!nd_wol_build_magic_packet (mac, packet))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                   "Invalid MAC address '%s'", mac ? mac : "(null)");
      return FALSE;
    }

  socket = g_socket_new (G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_DATAGRAM,
                         G_SOCKET_PROTOCOL_UDP, error);
  if (!socket)
    return FALSE;

  g_socket_set_broadcast (socket, TRUE);

  broadcast = g_inet_address_new_from_string ("255.255.255.255");
  address = g_inet_socket_address_new (broadcast, 9);

  if (g_socket_send_to (socket, address, (const gchar *) packet, sizeof (packet),
                        NULL, error) < 0)
    return FALSE;

  g_debug ("nd-wol: sent magic packet to %s", mac);
  return TRUE;
}
