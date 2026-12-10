/* SPDX-License-Identifier: GPL-3.0-or-later */

/* A screen capture runs in a pipeline of its own
 * and only moves the newest frame into an inter channel.
 * Streaming pipelines read that channel with intervideosrc,
 * which repeats the last frame at the streaming framerate
 * while the screen is static.
 *
 * A compositor stamps screencast frames with its own presentation times
 * and may hand out a first frame that is tens of seconds old.
 * pipewiresrc syncs on those timestamps,
 * and GstBaseSrc anchors them on the first buffer,
 * so in a clocked pipeline every later frame would wait for that whole offset
 * while holding one of the few buffers the compositor allocates.
 * A producer paced capture therefore runs without a clock.
 *
 * intervideosrc agrees on a format when its pipeline starts,
 * and takes the capture's format only if intervideosink already has it;
 * otherwise it picks one that downstream prefers
 * and switches with the first frame,
 * a mid-stream change that downstream elements may fail on.
 * A source is therefore handed out only once the capture's format
 * is in the channel, except on the capture's own context,
 * which must not block. */

#include <glib/gstdio.h>
#include "gnome-network-displays-config.h"
#include "nd-screen-capture.h"

/* The format a virtual output starts in,
 * until nd_screen_capture_configure() requests another. */
#define VIRTUAL_OUTPUT_WIDTH 1920
#define VIRTUAL_OUTPUT_HEIGHT 1080
#define VIRTUAL_OUTPUT_MAX_FRAMERATE 30

struct _NdScreenCapture
{
  GObject parent_instance;

  /* The context the capture was created in; the bus watch is attached to it. */
  GMainContext *context;
  GstElement   *pipeline;
  GstElement   *filter;
  GSource      *bus_source;
  gchar        *channel;
  int           remote_fd;
  gboolean      follows_requested_format;

  /* Shared with the threads that create sources and stream frames;
   * state_changed is signalled when has_format or has_ended is set.
   * has_ended covers every end of the capture; is_stopped only the ones
   * that shut the pipeline down: nd_screen_capture_stop() and fail(). */
  GMutex   lock;
  GCond    state_changed;
  gboolean has_started;
  gboolean has_format;
  gboolean has_ended;
  gboolean is_stopped;
};

enum {
  SIGNAL_FAILED,
  NR_SIGNALS
};

static guint signals[NR_SIGNALS];
static gint channel_count;

G_DEFINE_TYPE (NdScreenCapture, nd_screen_capture, G_TYPE_OBJECT)

static void
mark_ended (NdScreenCapture *self)
{
  g_mutex_lock (&self->lock);
  self->has_ended = TRUE;
  g_cond_broadcast (&self->state_changed);
  g_mutex_unlock (&self->lock);
}

/* Returns whether this call is the one that stopped the capture. */
static gboolean
mark_stopped (NdScreenCapture *self)
{
  gboolean was_stopped;

  g_mutex_lock (&self->lock);
  was_stopped = self->is_stopped;
  self->is_stopped = TRUE;
  self->has_ended = TRUE;
  g_cond_broadcast (&self->state_changed);
  g_mutex_unlock (&self->lock);

  return !was_stopped;
}

static void
fail (NdScreenCapture *self, const GError *error)
{
  if (!mark_stopped (self))
    return;

  gst_element_set_state (self->pipeline, GST_STATE_NULL);
  g_signal_emit (self, signals[SIGNAL_FAILED], 0, error);
}

static void
free_weak_ref (GWeakRef *weak_ref)
{
  g_weak_ref_clear (weak_ref);
  g_free (weak_ref);
}

/* The last reference may be dropped on another thread,
 * or by a "failed" handler, while a message is handled here:
 * the watch holds the capture weakly
 * and keeps it alive until the message is handled. */
static gboolean
bus_message_cb (GstBus *bus, GstMessage *message, gpointer user_data)
{
  g_autoptr(NdScreenCapture) self = g_weak_ref_get (user_data);

  if (self == NULL)
    return G_SOURCE_REMOVE;

  switch (GST_MESSAGE_TYPE (message))
    {
    case GST_MESSAGE_ERROR:
      {
        g_autoptr(GError) error = NULL;
        g_autofree gchar *details = NULL;

        gst_message_parse_error (message, &error, &details);
        g_debug ("NdScreenCapture: %s (%s)", error->message, details ? details : "no details");
        fail (self, error);
        break;
      }

    case GST_MESSAGE_EOS:
      {
        g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR,
                                                       G_IO_ERROR_CLOSED,
                                                       "The screen capture ended");

        fail (self, error);
        break;
      }

    default:
      break;
    }

  return G_SOURCE_CONTINUE;
}

/* Runs on the posting thread,
 * so that a waiting nd_screen_capture_create_source()
 * does not depend on the context. */
static GstBusSyncReply
bus_sync_cb (GstBus *bus, GstMessage *message, gpointer user_data)
{
  NdScreenCapture *self = user_data;

  if (GST_MESSAGE_TYPE (message) == GST_MESSAGE_ERROR ||
      GST_MESSAGE_TYPE (message) == GST_MESSAGE_EOS)
    mark_ended (self);

  return GST_BUS_PASS;
}

/* A sink pad updates its caps after the element accepted them,
 * so intervideosink has put the format in the channel by now. */
static void
sink_caps_cb (GstPad *pad, GParamSpec *pspec, NdScreenCapture *self)
{
  if (!gst_pad_has_current_caps (pad))
    return;

  g_mutex_lock (&self->lock);
  self->has_format = TRUE;
  g_cond_broadcast (&self->state_changed);
  g_mutex_unlock (&self->lock);
}

static void
start (NdScreenCapture *self)
{
  gboolean is_starting;
  gboolean is_stopped;

  g_mutex_lock (&self->lock);
  is_starting = !self->has_started && !self->has_ended;
  self->has_started = TRUE;
  g_mutex_unlock (&self->lock);

  if (!is_starting)
    return;

  if (gst_element_set_state (self->pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
    {
      g_autoptr(GError) error = g_error_new_literal (GST_CORE_ERROR,
                                                     GST_CORE_ERROR_STATE_CHANGE,
                                                     "Could not start the screen capture");

      /* Posted rather than failed here:
       * the sync handler ends the wait for the format,
       * and the bus watch emits "failed" on the context. */
      gst_element_post_message (self->pipeline,
                                gst_message_new_error (GST_OBJECT (self->pipeline), error, NULL));
      return;
    }

  /* nd_screen_capture_stop() may have shut the pipeline down
   * before it was started here.
   * An error alone must not shut it down: going to NULL flushes the bus,
   * and with it the error the context has to report. */
  g_mutex_lock (&self->lock);
  is_stopped = self->is_stopped;
  g_mutex_unlock (&self->lock);

  if (is_stopped)
    gst_element_set_state (self->pipeline, GST_STATE_NULL);
}

static void
nd_screen_capture_dispose (GObject *object)
{
  NdScreenCapture *self = ND_SCREEN_CAPTURE (object);

  if (self->bus_source)
    {
      g_source_destroy (self->bus_source);
      g_clear_pointer (&self->bus_source, g_source_unref);
    }

  if (self->pipeline)
    {
      gst_element_set_state (self->pipeline, GST_STATE_NULL);
      self->filter = NULL;
      gst_clear_object (&self->pipeline);
    }

  G_OBJECT_CLASS (nd_screen_capture_parent_class)->dispose (object);
}

static void
nd_screen_capture_finalize (GObject *object)
{
  NdScreenCapture *self = ND_SCREEN_CAPTURE (object);

  /* pipewiresrc connects through a duplicate
   * and caches its connection by descriptor number,
   * so the original stays open until the pipeline is gone. */
  if (self->remote_fd >= 0)
    g_close (self->remote_fd, NULL);

  g_free (self->channel);
  g_mutex_clear (&self->lock);
  g_cond_clear (&self->state_changed);
  g_main_context_unref (self->context);

  G_OBJECT_CLASS (nd_screen_capture_parent_class)->finalize (object);
}

static void
nd_screen_capture_class_init (NdScreenCaptureClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = nd_screen_capture_dispose;
  object_class->finalize = nd_screen_capture_finalize;

  /**
   * NdScreenCapture::failed:
   * @self: the capture
   * @error: what went wrong
   *
   * The capture stopped on its own because of an error
   * or because the source ended.
   * Emitted on the context the capture was created in.
   */
  signals[SIGNAL_FAILED] =
    g_signal_new ("failed", ND_TYPE_SCREEN_CAPTURE, G_SIGNAL_RUN_LAST,
                  0,
                  NULL, NULL,
                  NULL,
                  G_TYPE_NONE, 1, G_TYPE_ERROR);
}

static void
nd_screen_capture_init (NdScreenCapture *self)
{
  self->context = g_main_context_ref_thread_default ();
  self->remote_fd = -1;
  g_mutex_init (&self->lock);
  g_cond_init (&self->state_changed);
}

/**
 * nd_screen_capture_new:
 * @source: (transfer floating): a raw video source element
 * @pacing: who decides when a frame is taken
 * @requested_format: (nullable): the format to capture in
 *   until nd_screen_capture_configure() requests another,
 *   or %NULL to keep the format of @source and ignore those requests
 * @error: return location for a #GError
 *
 * Creates a capture that is not running yet;
 * it starts with the first nd_screen_capture_create_source() call.
 * Its signals and nd_screen_capture_stop() belong
 * to the thread-default main context of the caller;
 * the last reference may be dropped on any thread.
 *
 * Returns: (transfer full) (nullable): a new #NdScreenCapture
 */
NdScreenCapture *
nd_screen_capture_new (GstElement           *source,
                       NdScreenCapturePacing pacing,
                       GstCaps              *requested_format,
                       GError              **error)
{
  g_autoptr(GstElement) owned_source = NULL;
  g_autoptr(GstElementFactory) src_factory = NULL;
  g_autoptr(NdScreenCapture) self = NULL;
  g_autoptr(GstBus) bus = NULL;
  g_autoptr(GstPad) sink_pad = NULL;
  GstElement *sink;
  GWeakRef *weak_ref;

  g_return_val_if_fail (GST_IS_ELEMENT (source), NULL);
  g_return_val_if_fail (requested_format == NULL || GST_IS_CAPS (requested_format), NULL);
  g_return_val_if_fail (error == NULL || *error == NULL, NULL);

  owned_source = gst_object_ref_sink (source);

  src_factory = gst_element_factory_find ("intervideosrc");
  sink = gst_element_factory_make ("intervideosink", "inter video sink");
  if (src_factory == NULL || sink == NULL)
    {
      if (sink)
        gst_object_unref (gst_object_ref_sink (sink));
      g_set_error_literal (error, GST_CORE_ERROR, GST_CORE_ERROR_MISSING_PLUGIN,
                           "The intervideosink and intervideosrc elements are missing");
      return NULL;
    }

  self = g_object_new (ND_TYPE_SCREEN_CAPTURE, NULL);
  self->channel = g_strdup_printf ("nd-screen-capture-%d", g_atomic_int_add (&channel_count, 1));
  self->pipeline = gst_object_ref_sink (gst_pipeline_new ("nd-screen-capture"));
  self->filter = gst_element_factory_make ("capsfilter", "capture filter");

  g_object_set (sink,
                "channel", self->channel,
                "max-lateness", (gint64) - 1,
                "sync", FALSE,
                NULL);

  gst_bin_add_many (GST_BIN (self->pipeline), owned_source, self->filter, sink, NULL);
  if (!gst_element_link_many (owned_source, self->filter, sink, NULL))
    {
      g_set_error_literal (error, GST_CORE_ERROR, GST_CORE_ERROR_NEGOTIATION,
                           "The screen capture source does not produce raw video");
      return NULL;
    }

  self->follows_requested_format = requested_format != NULL;
  if (self->follows_requested_format)
    g_object_set (self->filter, "caps", requested_format, NULL);

  if (pacing == ND_SCREEN_CAPTURE_PACING_PRODUCER)
    gst_pipeline_use_clock (GST_PIPELINE (self->pipeline), NULL);

  /* Both handlers take self without a reference:
   * they last as long as the pipeline, which dispose shuts down. */
  sink_pad = gst_element_get_static_pad (sink, "sink");
  g_signal_connect (sink_pad, "notify::caps", G_CALLBACK (sink_caps_cb), self);

  bus = gst_pipeline_get_bus (GST_PIPELINE (self->pipeline));
  gst_bus_set_sync_handler (bus, bus_sync_cb, self, NULL);
  self->bus_source = gst_bus_create_watch (bus);
  weak_ref = g_new0 (GWeakRef, 1);
  g_weak_ref_init (weak_ref, self);
  g_source_set_callback (self->bus_source, (GSourceFunc) bus_message_cb,
                         weak_ref, (GDestroyNotify) free_weak_ref);
  g_source_attach (self->bus_source, self->context);

  return g_steal_pointer (&self);
}

typedef struct
{
  guint32 node_id;
  guint32 source_type;
} SessionStream;

static void
close_remote (int *fd)
{
  g_close (*fd, NULL);
  g_free (fd);
}

/* Runs in a worker thread:
 * libportal only opens the remote with a blocking D-Bus call. */
static void
open_remote_thread (GTask        *task,
                    gpointer      source_object,
                    gpointer      task_data,
                    GCancellable *cancellable)
{
  int fd = xdp_session_open_pipewire_remote (XDP_SESSION (source_object));
  int *remote_fd;

  if (fd < 0)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED,
                               "Could not open the PipeWire remote of the screencast session");
      return;
    }

  remote_fd = g_new (int, 1);
  *remote_fd = fd;
  g_task_return_pointer (task, remote_fd, (GDestroyNotify) close_remote);
}

/* Takes the remote, and closes it when the capture cannot be created. */
static NdScreenCapture *
new_for_remote (int                  remote_fd,
                const SessionStream *stream,
                GError             **error)
{
  g_autoptr(NdScreenCapture) self = NULL;
  g_autoptr(GstCaps) requested_format = NULL;
  g_autofree gchar *path = NULL;
  GstElement *source;

  source = gst_element_factory_make ("pipewiresrc", "portal-pipewire-source");
  if (source == NULL)
    {
      g_close (remote_fd, NULL);
      g_set_error_literal (error, GST_CORE_ERROR, GST_CORE_ERROR_MISSING_PLUGIN,
                           "The pipewiresrc element is missing");
      return NULL;
    }

  path = g_strdup_printf ("%u", stream->node_id);
  g_object_set (source,
                "fd", remote_fd,
                "path", path,
                NULL);

  /* Only a virtual output can be given a format. */
  if (stream->source_type == XDP_OUTPUT_VIRTUAL)
    requested_format = gst_caps_new_simple ("video/x-raw",
                                            "max-framerate", GST_TYPE_FRACTION, VIRTUAL_OUTPUT_MAX_FRAMERATE, 1,
                                            "width", G_TYPE_INT, VIRTUAL_OUTPUT_WIDTH,
                                            "height", G_TYPE_INT, VIRTUAL_OUTPUT_HEIGHT,
                                            NULL);

  self = nd_screen_capture_new (source, ND_SCREEN_CAPTURE_PACING_PRODUCER, requested_format, error);
  if (self == NULL)
    {
      g_close (remote_fd, NULL);
      return NULL;
    }

  self->remote_fd = remote_fd;

  return g_steal_pointer (&self);
}

/* Runs on the caller's context, where the capture has to be created. */
static void
remote_opened_cb (GObject      *source_object,
                  GAsyncResult *result,
                  gpointer      user_data)
{
  g_autoptr(GTask) task = user_data;
  g_autoptr(GError) error = NULL;
  g_autofree int *remote_fd = NULL;
  NdScreenCapture *capture;

  remote_fd = g_task_propagate_pointer (G_TASK (result), &error);
  if (remote_fd == NULL)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }

  capture = new_for_remote (*remote_fd, g_task_get_task_data (task), &error);
  if (capture == NULL)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }

  g_task_return_pointer (task, capture, g_object_unref);
}

/**
 * nd_screen_capture_new_for_session_async:
 * @session: an active screencast session
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when the capture is created or its creation failed
 * @user_data: the data for @callback
 *
 * Creates a producer paced capture of the stream the user selected
 * in the portal, without blocking the caller while the portal answers.
 * A virtual output takes the format nd_screen_capture_configure() requests.
 * The capture belongs to the thread-default main context of the caller,
 * as one created with nd_screen_capture_new() does.
 */
void
nd_screen_capture_new_for_session_async (XdpSession         *session,
                                         GCancellable       *cancellable,
                                         GAsyncReadyCallback callback,
                                         gpointer            user_data)
{
  g_autoptr(GTask) task = NULL;
  g_autoptr(GTask) remote_task = NULL;
  g_autoptr(GVariant) properties = NULL;
  SessionStream *stream;
  GVariant *streams;

  g_return_if_fail (XDP_IS_SESSION (session));
  g_return_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable));

  task = g_task_new (session, cancellable, callback, user_data);
  g_task_set_source_tag (task, nd_screen_capture_new_for_session_async);

  streams = xdp_session_get_streams (session);
  if (streams == NULL || g_variant_n_children (streams) == 0)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                               "The screencast session has no active stream");
      return;
    }

  /* Only the first stream is captured;
   * a session has more only with XDP_SCREENCAST_FLAG_MULTIPLE. */
  stream = g_new0 (SessionStream, 1);
  g_task_set_task_data (task, stream, g_free);
  g_variant_get_child (streams, 0, "(u@a{sv})", &stream->node_id, &properties);
  g_variant_lookup (properties, "source_type", "u", &stream->source_type);
  g_debug ("NdScreenCapture: Stream node %u of source type %u", stream->node_id, stream->source_type);

  remote_task = g_task_new (session, cancellable, remote_opened_cb, g_steal_pointer (&task));
  g_task_run_in_thread (remote_task, open_remote_thread);
}

/**
 * nd_screen_capture_new_for_session_finish:
 * @result: the result passed to the callback
 * @error: return location for a #GError
 *
 * Finishes nd_screen_capture_new_for_session_async().
 *
 * Returns: (transfer full) (nullable): a new #NdScreenCapture
 */
NdScreenCapture *
nd_screen_capture_new_for_session_finish (GAsyncResult *result,
                                          GError      **error)
{
  g_return_val_if_fail (G_IS_TASK (result), NULL);
  g_return_val_if_fail (g_async_result_is_tagged (result, nd_screen_capture_new_for_session_async), NULL);
  g_return_val_if_fail (error == NULL || *error == NULL, NULL);

  return g_task_propagate_pointer (G_TASK (result), error);
}

/**
 * nd_screen_capture_new_for_x11:
 * @error: return location for a #GError
 *
 * Creates a capture of the X11 root window.
 * ximagesrc waits on the pipeline clock for the next frame
 * and fails without one, so it is clock paced.
 *
 * Returns: (transfer full) (nullable): a new #NdScreenCapture
 */
NdScreenCapture *
nd_screen_capture_new_for_x11 (GError **error)
{
  GstElement *source;

  g_return_val_if_fail (error == NULL || *error == NULL, NULL);

  source = gst_element_factory_make ("ximagesrc", "X11 screencast source");
  if (source == NULL)
    {
      g_set_error_literal (error, GST_CORE_ERROR, GST_CORE_ERROR_MISSING_PLUGIN,
                           "The ximagesrc element is missing");
      return NULL;
    }

  return nd_screen_capture_new (source, ND_SCREEN_CAPTURE_PACING_CLOCK, NULL, error);
}

/**
 * nd_screen_capture_create_source:
 * @self: a #NdScreenCapture
 *
 * Creates the element a streaming pipeline reads the captured frames from,
 * and starts the capture if it is not running yet.
 * On another thread it blocks until the capture's format is in the channel,
 * so that the element agrees on that format from the start,
 * or until the capture has ended.
 * On the context the capture was created in, which it must not block,
 * it returns at once; the element then switches to the capture's format
 * with the first frame if that format is not in the channel yet.
 *
 * Returns: (transfer full): a new source element
 */
GstElement *
nd_screen_capture_create_source (NdScreenCapture *self)
{
  g_autoptr(GstPad) pad = NULL;
  GstElement *bin;
  GstElement *src;

  g_return_val_if_fail (ND_IS_SCREEN_CAPTURE (self), NULL);

  bin = gst_bin_new ("screencast source bin");
  src = gst_element_factory_make ("intervideosrc", "screencastsrc");
  g_object_set (src,
                "do-timestamp", FALSE,
                "timeout", (guint64) G_MAXUINT64,
                "channel", self->channel,
                NULL);
  gst_bin_add (GST_BIN (bin), src);

  pad = gst_element_get_static_pad (src, "src");
  gst_element_add_pad (bin, gst_ghost_pad_new ("src", pad));

  start (self);

  if (g_main_context_is_owner (self->context))
    return gst_object_ref_sink (bin);

  g_mutex_lock (&self->lock);
  while (!self->has_format && !self->has_ended)
    g_cond_wait (&self->state_changed, &self->lock);
  g_mutex_unlock (&self->lock);

  return gst_object_ref_sink (bin);
}

/**
 * nd_screen_capture_configure:
 * @self: a #NdScreenCapture
 * @caps: the size and framerate to capture in
 *
 * Requests the size and framerate to capture in.
 * Only a capture created with a requested format, such as a virtual output,
 * takes them; others keep the format of their source.
 * Safe to call from any thread.
 */
void
nd_screen_capture_configure (NdScreenCapture *self,
                             GstCaps         *caps)
{
  g_autoptr(GstCaps) current = NULL;

  g_return_if_fail (ND_IS_SCREEN_CAPTURE (self));
  g_return_if_fail (GST_IS_CAPS (caps));

  if (!self->follows_requested_format)
    return;

  /* capsfilter asks for a renegotiation on every change,
   * and pipewiresrc renegotiates by reconnecting to the compositor. */
  g_object_get (self->filter, "caps", &current, NULL);
  if (gst_caps_is_equal (current, caps))
    return;

  g_object_set (self->filter, "caps", caps, NULL);
}

/**
 * nd_screen_capture_stop:
 * @self: a #NdScreenCapture
 *
 * Stops the capture for good: later nd_screen_capture_create_source() calls
 * neither start it again nor wait for it.
 * Call it on the context the capture was created in.
 */
void
nd_screen_capture_stop (NdScreenCapture *self)
{
  g_return_if_fail (ND_IS_SCREEN_CAPTURE (self));

  mark_stopped (self);
  gst_element_set_state (self->pipeline, GST_STATE_NULL);
}
