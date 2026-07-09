/* nd-wol.h — Wake-on-LAN magic packet
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* Broadcast a Wake-on-LAN magic packet for @mac ("aa:bb:cc:dd:ee:ff").
 * Returns FALSE and sets @error on a malformed address or a send failure. */
gboolean nd_wol_wake (const gchar *mac,
                      GError     **error);

G_END_DECLS
