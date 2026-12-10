/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include "nd-pulseaudio.h"
#include "nd-screen-capture.h"
#include "nd-sink.h"

G_BEGIN_DECLS

#define ND_TYPE_SINK_SOURCES (nd_sink_sources_get_type ())
G_DECLARE_FINAL_TYPE (NdSinkSources, nd_sink_sources, ND, SINK_SOURCES, GObject)

NdSinkSources *nd_sink_sources_new (void);
void           nd_sink_sources_set_pulse (NdSinkSources *self,
                                          NdPulseaudio  *pulse);
void           nd_sink_sources_feed (NdSinkSources   *self,
                                     NdSink          *sink,
                                     NdScreenCapture *capture);

G_END_DECLS
