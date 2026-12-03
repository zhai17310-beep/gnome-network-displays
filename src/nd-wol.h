/* nd-wol.h — Wake-on-LAN magic packet
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

#define ND_WOL_PACKET_LEN (6 + 16 * 6)   /* 6 bytes 0xFF + the MAC repeated 16x */

/* Build the magic packet for @mac ("aa:bb:cc:dd:ee:ff") into @out. Returns FALSE
 * on a malformed address (exposed for testing). */
gboolean nd_wol_build_magic_packet (const gchar *mac,
                                    guint8       out[ND_WOL_PACKET_LEN]);

/* Broadcast a Wake-on-LAN magic packet for @mac. Returns FALSE and sets @error
 * on a malformed address or a send failure. */
gboolean nd_wol_wake (const gchar *mac,
                      GError     **error);

G_END_DECLS
