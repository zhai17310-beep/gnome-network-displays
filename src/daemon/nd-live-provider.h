/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <nd-provider.h>
#include "nd-live-sink.h"

G_BEGIN_DECLS

#define ND_TYPE_LIVE_PROVIDER (nd_live_provider_get_type ())

G_DECLARE_FINAL_TYPE (NdLiveProvider, nd_live_provider, ND, LIVE_PROVIDER, GObject)

NdLiveProvider * nd_live_provider_new (void);

/* TRUE only after a successful inventory from the current systemd owner. */
gboolean nd_live_provider_is_ready (NdLiveProvider *self);
/* TRUE while a tracked stream unit (listed or stopping) may still run. */
gboolean nd_live_provider_is_busy (NdLiveProvider *self);
/* Take a fresh inventory: reconciles units that died unnoticed. */
void nd_live_provider_refresh (NdLiveProvider *self);

/* FALSE if a sink for the same display is already listed. */
gboolean nd_live_provider_add_sink (NdLiveProvider *self,
                                    NdLiveSink     *sink);

void nd_live_provider_retire_sink (NdLiveProvider *self,
                                   NdLiveSink     *sink);

G_END_DECLS
