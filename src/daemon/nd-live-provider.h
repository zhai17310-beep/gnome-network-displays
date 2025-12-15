/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <nd-provider.h>
#include "nd-live-sink.h"

G_BEGIN_DECLS

#define ND_TYPE_LIVE_PROVIDER (nd_live_provider_get_type ())

G_DECLARE_FINAL_TYPE (NdLiveProvider, nd_live_provider, ND, LIVE_PROVIDER, GObject)

NdLiveProvider * nd_live_provider_new (void);

gboolean nd_live_provider_add_sink (NdLiveProvider *self,
                                    NdLiveSink     *sink);

void nd_live_provider_remove_sink (NdLiveProvider *self,
                                   NdLiveSink     *sink);

G_END_DECLS
