/* nd-ap-provider.h
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <avahi-gobject/ga-client.h>
#include <gio/gio.h>
#include "nd-provider.h"

G_BEGIN_DECLS

#define ND_TYPE_AP_PROVIDER (nd_ap_provider_get_type ())
G_DECLARE_FINAL_TYPE (NdApProvider, nd_ap_provider, ND, AP_PROVIDER, GObject)

NdApProvider * nd_ap_provider_new (GaClient * client);

GaClient * nd_ap_provider_get_client (NdApProvider *provider);

gboolean nd_ap_provider_browse (NdApProvider *provider,
                                GError      **error);

void nd_ap_provider_stop_browsing (NdApProvider *provider);

gboolean nd_ap_provider_is_browsing (NdApProvider *provider);

/* Inject a sink for a known receiver without mDNS discovery. Returns the
 * existing sink if one with the same IP is already known. */
NdSink * nd_ap_provider_add_manual_sink (NdApProvider *provider,
                                         const gchar  *name,
                                         const gchar  *ip);

gboolean nd_ap_provider_remove_manual_sink (NdApProvider *provider,
                                            NdSink       *sink);

G_END_DECLS
