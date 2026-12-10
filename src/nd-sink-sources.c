/* SPDX-License-Identifier: GPL-3.0-or-later */

/* A sink may ask for its sources on another thread while its stream ends,
 * so each source handler holds its own reference to the source it uses,
 * and to nothing else. */

#include "gnome-network-displays-config.h"
#include "nd-sink-sources.h"

struct _NdSinkSources
{
  GObject       parent_instance;

  NdPulseaudio *pulse;

  /* The stream being fed,
   * set from nd_sink_sources_feed() until the stream ends. */
  NdSink          *sink;
  NdScreenCapture *capture;
};

G_DEFINE_TYPE (NdSinkSources, nd_sink_sources, G_TYPE_OBJECT)

static GstElement *
sink_create_source_cb (NdScreenCapture * capture, NdSink * sink)
{
  return nd_screen_capture_create_source (capture);
}

static void
sink_configure_source_cb (NdScreenCapture *capture, GstCaps *caps, NdSink *sink)
{
  nd_screen_capture_configure (capture, caps);
}

static GstElement *
sink_create_audio_source_cb (NdPulseaudio *pulse, NdSink *sink)
{
  return g_object_ref_sink (nd_pulseaudio_get_source (pulse));
}

static void
feed_audio (NdSinkSources *self)
{
  g_signal_connect_data (self->sink,
                         "create-audio-source",
                         (GCallback) sink_create_audio_source_cb,
                         g_object_ref (self->pulse),
                         (GClosureNotify) g_object_unref,
                         G_CONNECT_SWAPPED);
}

/* The sink itself is not stopped, and the audio is kept for the next one. */
static void
stop_feeding (NdSinkSources *self)
{
  if (self->sink == NULL)
    return;

  g_signal_handlers_disconnect_by_data (self->sink, self);
  g_signal_handlers_disconnect_by_data (self->sink, self->capture);
  if (self->pulse)
    g_signal_handlers_disconnect_by_data (self->sink, self->pulse);
  g_signal_handlers_disconnect_by_data (self->capture, self);

  nd_screen_capture_stop (self->capture);

  g_clear_object (&self->sink);
  g_clear_object (&self->capture);
}

static void
capture_failed_cb (NdSinkSources *self, GError *error, NdScreenCapture *capture)
{
  /* Stopping the stream ends it, which clears self->sink during the call. */
  g_autoptr(NdSink) sink = g_object_ref (self->sink);

  g_warning ("NdSinkSources: Screen capture failed: %s", error->message);

  nd_sink_stop_stream (sink);
}

static void
sink_notify_state_cb (NdSinkSources *self, GParamSpec *pspec, NdSink *sink)
{
  NdSinkState state;

  g_object_get (sink, "state", &state, NULL);
  if (state == ND_SINK_STATE_ERROR || state == ND_SINK_STATE_DISCONNECTED)
    stop_feeding (self);
}

static void
nd_sink_sources_dispose (GObject *object)
{
  NdSinkSources *self = ND_SINK_SOURCES (object);

  stop_feeding (self);
  g_clear_object (&self->pulse);

  G_OBJECT_CLASS (nd_sink_sources_parent_class)->dispose (object);
}

static void
nd_sink_sources_class_init (NdSinkSourcesClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = nd_sink_sources_dispose;
}

static void
nd_sink_sources_init (NdSinkSources *self)
{
}

/**
 * nd_sink_sources_new:
 *
 * Creates sources that feed one streaming sink at a time.
 * Call the functions of the returned object
 * on the context the captures were created in.
 *
 * Returns: (transfer full): a new #NdSinkSources
 */
NdSinkSources *
nd_sink_sources_new (void)
{
  return g_object_new (ND_TYPE_SINK_SOURCES, NULL);
}

/**
 * nd_sink_sources_set_pulse:
 * @self: a #NdSinkSources
 * @pulse: the initialized audio to stream
 *
 * Feeds the audio of @pulse to the sink being fed, if any,
 * and to every sink fed later. Call it only once.
 */
void
nd_sink_sources_set_pulse (NdSinkSources *self,
                           NdPulseaudio  *pulse)
{
  g_return_if_fail (ND_IS_SINK_SOURCES (self));
  g_return_if_fail (ND_IS_PULSEAUDIO (pulse));
  g_return_if_fail (self->pulse == NULL);

  self->pulse = g_object_ref (pulse);

  if (self->sink)
    feed_audio (self);
}

/**
 * nd_sink_sources_feed:
 * @self: a #NdSinkSources
 * @sink: the sink that streams
 * @capture: the screen capture to stream
 *
 * Feeds @sink from @capture, and from the audio once it is set,
 * until the stream of @sink ends or the sources are disposed;
 * stops @sink when the capture fails. Only one sink is fed at a time.
 */
void
nd_sink_sources_feed (NdSinkSources   *self,
                      NdSink          *sink,
                      NdScreenCapture *capture)
{
  g_return_if_fail (ND_IS_SINK_SOURCES (self));
  g_return_if_fail (ND_IS_SINK (sink));
  g_return_if_fail (ND_IS_SCREEN_CAPTURE (capture));
  g_return_if_fail (self->sink == NULL);

  self->sink = g_object_ref (sink);
  self->capture = g_object_ref (capture);

  g_signal_connect_object (capture,
                           "failed",
                           (GCallback) capture_failed_cb,
                           self,
                           G_CONNECT_SWAPPED);

  g_signal_connect_data (sink,
                         "create-source",
                         (GCallback) sink_create_source_cb,
                         g_object_ref (capture),
                         (GClosureNotify) g_object_unref,
                         G_CONNECT_SWAPPED);

  g_signal_connect_data (sink,
                         "configure-source",
                         (GCallback) sink_configure_source_cb,
                         g_object_ref (capture),
                         (GClosureNotify) g_object_unref,
                         G_CONNECT_SWAPPED);

  if (self->pulse)
    feed_audio (self);

  g_signal_connect_object (sink,
                           "notify::state",
                           (GCallback) sink_notify_state_cb,
                           self,
                           G_CONNECT_SWAPPED);

  /* The stream may have failed while it was starting. */
  sink_notify_state_cb (self, NULL, sink);
}
