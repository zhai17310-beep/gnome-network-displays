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

G_END_DECLS
