/* nd-ap-sink.h
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <gio/gio.h>
#include "nd-sink.h"

G_BEGIN_DECLS

#define ND_TYPE_AP_SINK (nd_ap_sink_get_type ())
G_DECLARE_FINAL_TYPE (NdApSink, nd_ap_sink, ND, AP_SINK, GObject)

NdApSink * nd_ap_sink_new (gchar * name,
                           gchar * ip,
                           guint port,
                           gchar * display_name,
                           gchar * device_id,
                           gint   interface);

NdApSink * nd_ap_sink_from_uri (gchar *uri);

/* Supply the on-screen PIN after the sink emits "pin-required" (first-time
 * pairing with a receiver that displays a code, e.g. an the receiver TV). */
void nd_ap_sink_provide_pin (NdApSink    *self,
                             const gchar *pin);

G_END_DECLS
