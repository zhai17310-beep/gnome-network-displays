/* nd-pw-sink.h
 *
 * A virtual PipeWire audio sink for desktop-audio capture, native replacement
 * for the PulseAudio module-null-sink + pulsesrc path. Registers an Audio/Sink
 * node ("GNOME Network Displays") that appears in GNOME's output list; whatever
 * apps route to it is delivered, already mixed and converted, and pushed into a
 * GStreamer appsrc for the mirror pipeline. When nothing is routed (or the user
 * selects another output) the stream is PAUSED and only silence flows, so the
 * receiver goes quiet by construction — no PulseAudio default-sink watching.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib-object.h>
#include <gio/gio.h>
#include <gst/gst.h>

G_BEGIN_DECLS

#define ND_TYPE_PW_SINK (nd_pw_sink_get_type ())
G_DECLARE_FINAL_TYPE (NdPwSink, nd_pw_sink, ND, PW_SINK, GObject)

/* Construct only. @name is the human-readable node.description shown in GNOME
 * Sound settings; @uuid is the display shortid embedded in the node name. Does
 * NOT connect — the caller drives the async connect via GAsyncInitable, exactly
 * as the old NdPulseaudio did. */
NdPwSink *nd_pw_sink_new (gchar * name, gchar * uuid);

/* The audio source element for the mirror pipeline: a floating appsrc that the
 * sink node feeds. Call only after async init has finished. Transfer floating. */
GstElement *nd_pw_sink_get_source (NdPwSink *self);

/* Disconnect the sink node so it disappears from the output list and stops
 * delivering audio. Synchronous; call after the pipeline (and the appsrc) has
 * been torn down. */
void nd_pw_sink_unload (NdPwSink *self);

G_END_DECLS
