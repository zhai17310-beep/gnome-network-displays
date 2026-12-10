/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <gst/base/gstpushsrc.h>
#include "nd-screen-capture.h"

#define FRAME_WIDTH 64
#define FRAME_HEIGHT 36
#define FRAME_SIZE (FRAME_WIDTH * FRAME_HEIGHT * 4)
#define FRAME_DURATION (GST_SECOND / 30)
/* How much older the first frame is than the next one;
 * a compositor may hand out a first frame that is tens of seconds old. */
#define STALE_FIRST_FRAME (40 * GST_SECOND)
/* How long a call that has to return is given before the test fails. */
#define RETURN_TIMEOUT (5 * G_TIME_SPAN_SECOND)

/* Link seams: the capture compiled into this test calls these definitions,
 * which let a test act at a given point of a race
 * and otherwise call the GStreamer functions they replace. */
static GstStateChangeReturn (*real_set_state) (GstElement *element, GstState state);
static void (*real_parse_error) (GstMessage *message,
                                 GError    **error,
                                 gchar     **debug);

/* Holds the thread that starts @pipeline until the test releases it. */
typedef struct
{
  GMutex      lock;
  GCond       changed;
  GstElement *pipeline;
  gboolean    is_holding;
  gboolean    is_released;
} StartGate;

static StartGate start_gate;

GstStateChangeReturn
gst_element_set_state (GstElement *element, GstState state)
{
  g_mutex_lock (&start_gate.lock);
  if (element == start_gate.pipeline && state == GST_STATE_PLAYING && !start_gate.is_holding)
    {
      start_gate.is_holding = TRUE;
      g_cond_broadcast (&start_gate.changed);
      while (!start_gate.is_released)
        g_cond_wait (&start_gate.changed, &start_gate.lock);
    }
  g_mutex_unlock (&start_gate.lock);

  return real_set_state (element, state);
}

/* Runs @hook while the capture's bus watch parses the error @source posted. */
typedef struct
{
  GstObject *source;
  void (*hook) (gpointer data);
  gpointer   data;
} ErrorParseHook;

static ErrorParseHook error_parse_hook;

void
gst_message_parse_error (GstMessage *message, GError **error, gchar **debug)
{
  if (error_parse_hook.hook != NULL && GST_MESSAGE_SRC (message) == error_parse_hook.source)
    {
      ErrorParseHook hook = error_parse_hook;

      error_parse_hook = (ErrorParseHook){ 0 };
      hook.hook (hook.data);
    }

  real_parse_error (message, error, debug);
}

/* A fake of pipewiresrc fed by a compositor:
 * a live source that syncs on its own buffer timestamps through get_times,
 * gets a frame per refresh from the producer,
 * and whose first frame carries a timestamp far older
 * than the frames that follow it. */
#define FAKE_TYPE_SCREENCAST_SOURCE (fake_screencast_source_get_type ())
G_DECLARE_FINAL_TYPE (FakeScreencastSource, fake_screencast_source, FAKE, SCREENCAST_SOURCE, GstPushSrc)

struct _FakeScreencastSource
{
  GstPushSrc parent_instance;

  gint       frame_count;
  /* How long the source takes to agree on its format,
   * like pipewiresrc connecting to the compositor,
   * and whether it agrees at all. */
  GstClockTime negotiation_duration;
  gboolean     can_negotiate;
  /* Whether the producer fails while the pipeline starts;
   * pipewiresrc reports such a stream error from its own thread at any time. */
  gboolean fails_on_start;
};

G_DEFINE_TYPE (FakeScreencastSource, fake_screencast_source, GST_TYPE_PUSH_SRC)

static GstStaticPadTemplate fake_screencast_source_template =
  GST_STATIC_PAD_TEMPLATE ("src", GST_PAD_SRC, GST_PAD_ALWAYS,
                           GST_STATIC_CAPS ("video/x-raw, format=BGRA, width=64, height=36, framerate=0/1"));

static GstFlowReturn
fake_screencast_source_create (GstPushSrc *src, GstBuffer **buffer)
{
  FakeScreencastSource *self = FAKE_SCREENCAST_SOURCE (src);
  gint index = g_atomic_int_add (&self->frame_count, 1);
  GstBuffer *frame;

  if (index > 0)
    g_usleep (FRAME_DURATION / GST_USECOND);

  frame = gst_buffer_new_allocate (NULL, FRAME_SIZE, NULL);
  gst_buffer_memset (frame, 0, (index % 255) + 1, FRAME_SIZE);
  GST_BUFFER_PTS (frame) = index == 0 ? 0 : STALE_FIRST_FRAME + index * FRAME_DURATION;
  GST_BUFFER_DURATION (frame) = FRAME_DURATION;

  *buffer = frame;
  return GST_FLOW_OK;
}

static void
fake_screencast_source_get_times (GstBaseSrc   *src,
                                  GstBuffer    *buffer,
                                  GstClockTime *start,
                                  GstClockTime *end)
{
  *start = GST_BUFFER_PTS (buffer);
  *end = *start + GST_BUFFER_DURATION (buffer);
}

static gboolean
fake_screencast_source_negotiate (GstBaseSrc *src)
{
  FakeScreencastSource *self = FAKE_SCREENCAST_SOURCE (src);

  g_usleep (self->negotiation_duration / GST_USECOND);
  if (!self->can_negotiate)
    return FALSE;

  return GST_BASE_SRC_CLASS (fake_screencast_source_parent_class)->negotiate (src);
}

static GstStateChangeReturn
fake_screencast_source_change_state (GstElement *element, GstStateChange transition)
{
  FakeScreencastSource *self = FAKE_SCREENCAST_SOURCE (element);

  if (transition == GST_STATE_CHANGE_PAUSED_TO_PLAYING && self->fails_on_start)
    GST_ELEMENT_ERROR (self, RESOURCE, FAILED, ("The producer went away"), (NULL));

  return GST_ELEMENT_CLASS (fake_screencast_source_parent_class)->change_state (element, transition);
}

static void
fake_screencast_source_class_init (FakeScreencastSourceClass *klass)
{
  GstElementClass *element_class = GST_ELEMENT_CLASS (klass);
  GstBaseSrcClass *base_src_class = GST_BASE_SRC_CLASS (klass);
  GstPushSrcClass *push_src_class = GST_PUSH_SRC_CLASS (klass);

  element_class->change_state = fake_screencast_source_change_state;
  gst_element_class_add_static_pad_template (element_class, &fake_screencast_source_template);
  gst_element_class_set_static_metadata (element_class,
                                         "Fake screencast source",
                                         "Source/Video",
                                         "Live frames whose first timestamp is stale",
                                         "GNOME Network Displays");

  base_src_class->get_times = fake_screencast_source_get_times;
  base_src_class->negotiate = fake_screencast_source_negotiate;
  push_src_class->create = fake_screencast_source_create;
}

static void
fake_screencast_source_init (FakeScreencastSource *self)
{
  gst_base_src_set_live (GST_BASE_SRC (self), TRUE);
  gst_base_src_set_format (GST_BASE_SRC (self), GST_FORMAT_TIME);
  self->can_negotiate = TRUE;
}

/* Waits on @cond, with @lock held,
 * until @is_done is set or the time to return has passed;
 * returns whether it was set. */
static gboolean
wait_until_done (GMutex *lock, GCond *cond, const gboolean *is_done)
{
  gint64 end_time = g_get_monotonic_time () + RETURN_TIMEOUT;

  while (!*is_done)
    if (!g_cond_wait_until (cond, lock, end_time))
      return *is_done;

  return TRUE;
}

typedef struct
{
  NdScreenCapture *capture;
  GstElement      *source;
  GMutex           lock;
  GCond            changed;
  gboolean         has_returned;
} SourceRequest;

static gpointer
request_source (gpointer data)
{
  SourceRequest *request = data;
  GstElement *source = nd_screen_capture_create_source (request->capture);

  g_mutex_lock (&request->lock);
  request->source = source;
  request->has_returned = TRUE;
  g_cond_broadcast (&request->changed);
  g_mutex_unlock (&request->lock);

  return NULL;
}

static GThread *
start_source_request (SourceRequest *request, NdScreenCapture *capture)
{
  g_mutex_init (&request->lock);
  g_cond_init (&request->changed);
  request->capture = capture;

  return g_thread_new ("rtsp-client", request_source, request);
}

static GstElement *
finish_source_request (SourceRequest *request, GThread *thread)
{
  gboolean has_returned;

  g_mutex_lock (&request->lock);
  has_returned = wait_until_done (&request->lock, &request->changed, &request->has_returned);
  g_mutex_unlock (&request->lock);
  g_assert_true (has_returned);

  g_thread_join (thread);
  g_mutex_clear (&request->lock);
  g_cond_clear (&request->changed);

  return request->source;
}

/* Asks for a source on a thread of its own, as an RTSP client does,
 * and fails the test unless the request returns in time. */
static GstElement *
create_source_on_client_thread (NdScreenCapture *capture)
{
  SourceRequest request = { 0 };
  GThread *thread = start_source_request (&request, capture);

  return finish_source_request (&request, thread);
}

typedef struct
{
  guint8 last_value;
  guint  fresh_count;
} Frames;

/* intervideosrc repeats the newest frame at its own rate;
 * count the frames whose content changed,
 * ignoring the black frames sent before the first. */
static void
count_fresh_frame (GstElement *sink, GstBuffer *buffer, GstPad *pad, Frames *frames)
{
  GstMapInfo info;
  guint8 value;

  if (gst_buffer_get_size (buffer) != FRAME_SIZE || !gst_buffer_map (buffer, &info, GST_MAP_READ))
    return;

  value = info.data[0];
  gst_buffer_unmap (buffer, &info);

  if (value != frames->last_value)
    frames->fresh_count++;
  frames->last_value = value;
}

static gboolean
quit_loop (gpointer loop)
{
  g_main_loop_quit (loop);
  return G_SOURCE_REMOVE;
}

/* Streams from the capture through intervideosrc,
 * the way a media pipeline does, for one and a half seconds. */
static guint
stream_fresh_frames (NdScreenCapturePacing pacing)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(NdScreenCapture) capture = NULL;
  g_autoptr(GstElement) consumer = NULL;
  g_autoptr(GstElement) source = NULL;
  g_autoptr(GMainLoop) loop = g_main_loop_new (NULL, FALSE);
  GstElement *sink;
  Frames frames = { 0 };

  capture = nd_screen_capture_new (g_object_new (FAKE_TYPE_SCREENCAST_SOURCE, NULL), pacing, NULL, &error);
  g_assert_no_error (error);

  consumer = gst_object_ref_sink (gst_pipeline_new ("consumer"));
  source = create_source_on_client_thread (capture);
  sink = gst_element_factory_make ("fakesink", NULL);
  g_object_set (sink, "signal-handoffs", TRUE, NULL);
  g_signal_connect (sink, "handoff", G_CALLBACK (count_fresh_frame), &frames);
  gst_bin_add_many (GST_BIN (consumer), source, sink, NULL);
  g_assert_true (gst_element_link (source, sink));

  g_assert_cmpint (gst_element_set_state (consumer, GST_STATE_PLAYING), !=, GST_STATE_CHANGE_FAILURE);
  g_timeout_add (1500, quit_loop, loop);
  g_main_loop_run (loop);

  gst_element_set_state (consumer, GST_STATE_NULL);
  nd_screen_capture_stop (capture);

  return frames.fresh_count;
}

static void
producer_pacing_ignores_stale_timestamps (void)
{
  /* About 45 frames are produced; a stall would let only the first one out. */
  g_assert_cmpuint (stream_fresh_frames (ND_SCREEN_CAPTURE_PACING_PRODUCER), >=, 20);
}

static void
clock_pacing_waits_on_stale_timestamps (void)
{
  /* Guards the fixture: on a clock, the fake reproduces the stall. */
  g_assert_cmpuint (stream_fresh_frames (ND_SCREEN_CAPTURE_PACING_CLOCK), <=, 1);
}

static void
stop_keeps_capture_stopped (void)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(NdScreenCapture) capture = NULL;
  g_autoptr(GstElement) source = NULL;
  g_autoptr(GMainLoop) loop = g_main_loop_new (NULL, FALSE);
  FakeScreencastSource *fake = g_object_new (FAKE_TYPE_SCREENCAST_SOURCE, NULL);

  gst_object_ref_sink (fake);
  capture = nd_screen_capture_new (GST_ELEMENT (fake), ND_SCREEN_CAPTURE_PACING_PRODUCER, NULL, &error);
  g_assert_no_error (error);

  nd_screen_capture_stop (capture);
  source = create_source_on_client_thread (capture);
  g_timeout_add (200, quit_loop, loop);
  g_main_loop_run (loop);

  g_assert_cmpint (g_atomic_int_get (&fake->frame_count), ==, 0);
  gst_object_unref (fake);
}

static void
stop_while_starting_keeps_capture_stopped (void)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(NdScreenCapture) capture = NULL;
  g_autoptr(GstElement) source = NULL;
  g_autoptr(GstElement) pipeline = NULL;
  FakeScreencastSource *fake = g_object_new (FAKE_TYPE_SCREENCAST_SOURCE, NULL);
  SourceRequest request = { 0 };
  GThread *thread;
  GstState state = GST_STATE_VOID_PENDING;
  gboolean is_holding;

  capture = nd_screen_capture_new (GST_ELEMENT (fake), ND_SCREEN_CAPTURE_PACING_PRODUCER, NULL, &error);
  g_assert_no_error (error);
  pipeline = GST_ELEMENT (gst_object_get_parent (GST_OBJECT (fake)));

  /* The client thread has decided to start the capture
   * and is held before it does, while the owner stops the capture. */
  g_mutex_lock (&start_gate.lock);
  start_gate.pipeline = pipeline;
  g_mutex_unlock (&start_gate.lock);

  thread = start_source_request (&request, capture);

  g_mutex_lock (&start_gate.lock);
  is_holding = wait_until_done (&start_gate.lock, &start_gate.changed, &start_gate.is_holding);
  g_mutex_unlock (&start_gate.lock);
  g_assert_true (is_holding);

  nd_screen_capture_stop (capture);

  g_mutex_lock (&start_gate.lock);
  start_gate.is_released = TRUE;
  g_cond_broadcast (&start_gate.changed);
  g_mutex_unlock (&start_gate.lock);

  source = finish_source_request (&request, thread);

  g_mutex_lock (&start_gate.lock);
  start_gate.pipeline = NULL;
  start_gate.is_holding = FALSE;
  start_gate.is_released = FALSE;
  g_mutex_unlock (&start_gate.lock);

  gst_element_get_state (pipeline, &state, NULL, 0);
  g_assert_cmpint (state, ==, GST_STATE_NULL);
}

typedef struct
{
  GMutex   lock;
  GCond    changed;
  GstCaps *caps;
} FirstCaps;

static GstPadProbeReturn
record_first_caps (GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
  FirstCaps *first = user_data;
  GstEvent *event = GST_PAD_PROBE_INFO_EVENT (info);
  GstCaps *caps;

  if (GST_EVENT_TYPE (event) != GST_EVENT_CAPS)
    return GST_PAD_PROBE_OK;

  gst_event_parse_caps (event, &caps);
  g_mutex_lock (&first->lock);
  if (first->caps == NULL)
    first->caps = gst_caps_ref (caps);
  g_cond_broadcast (&first->changed);
  g_mutex_unlock (&first->lock);

  return GST_PAD_PROBE_OK;
}

/* Plays @source into a fakesink and returns the caps it agrees on first,
 * or NULL if it agrees on none in time. */
static GstCaps *
first_caps_of (GstElement *source)
{
  g_autoptr(GstElement) consumer = gst_object_ref_sink (gst_pipeline_new ("consumer"));
  g_autoptr(GstPad) pad = NULL;
  GstElement *sink = gst_element_factory_make ("fakesink", NULL);
  FirstCaps first = { 0 };
  gint64 end_time = g_get_monotonic_time () + RETURN_TIMEOUT;

  g_mutex_init (&first.lock);
  g_cond_init (&first.changed);
  pad = gst_element_get_static_pad (sink, "sink");
  gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, record_first_caps, &first, NULL);
  gst_bin_add_many (GST_BIN (consumer), source, sink, NULL);
  g_assert_true (gst_element_link (source, sink));
  g_assert_cmpint (gst_element_set_state (consumer, GST_STATE_PLAYING), !=, GST_STATE_CHANGE_FAILURE);

  g_mutex_lock (&first.lock);
  while (first.caps == NULL)
    if (!g_cond_wait_until (&first.changed, &first.lock, end_time))
      break;
  g_mutex_unlock (&first.lock);

  gst_element_set_state (consumer, GST_STATE_NULL);
  g_mutex_clear (&first.lock);
  g_cond_clear (&first.changed);

  return first.caps;
}

static GstCaps *
new_size (gint width, gint height)
{
  return gst_caps_new_simple ("video/x-raw",
                              "width", G_TYPE_INT, width,
                              "height", G_TYPE_INT, height,
                              NULL);
}

static void
assert_size (GstCaps *caps, gint width, gint height)
{
  GstStructure *structure;
  gint actual_width = 0;
  gint actual_height = 0;

  g_assert_nonnull (caps);
  structure = gst_caps_get_structure (caps, 0);
  g_assert_true (gst_structure_get_int (structure, "width", &actual_width));
  g_assert_true (gst_structure_get_int (structure, "height", &actual_height));
  g_assert_cmpint (actual_width, ==, width);
  g_assert_cmpint (actual_height, ==, height);
}

static void
configure_changes_requested_format (void)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(NdScreenCapture) capture = NULL;
  g_autoptr(GstElement) source = NULL;
  g_autoptr(GstCaps) requested_format = new_size (FRAME_WIDTH, FRAME_HEIGHT);
  g_autoptr(GstCaps) sink_format = new_size (2 * FRAME_WIDTH, 2 * FRAME_HEIGHT);
  g_autoptr(GstCaps) caps = NULL;
  GstElement *pattern = gst_element_factory_make ("videotestsrc", NULL);

  g_object_set (pattern, "is-live", TRUE, NULL);
  capture = nd_screen_capture_new (pattern, ND_SCREEN_CAPTURE_PACING_CLOCK, requested_format, &error);
  g_assert_no_error (error);

  /* As the sink's format arrives before the sink asks for the media. */
  nd_screen_capture_configure (capture, sink_format);
  source = create_source_on_client_thread (capture);
  caps = first_caps_of (source);
  nd_screen_capture_stop (capture);

  assert_size (caps, 2 * FRAME_WIDTH, 2 * FRAME_HEIGHT);
}

static void
configure_keeps_format_without_requested_format (void)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(NdScreenCapture) capture = NULL;
  g_autoptr(GstElement) source = NULL;
  g_autoptr(GstCaps) sink_format = new_size (2 * FRAME_WIDTH, 2 * FRAME_HEIGHT);
  g_autoptr(GstCaps) caps = NULL;

  /* The fake only produces its own size, as a monitor capture does. */
  capture = nd_screen_capture_new (g_object_new (FAKE_TYPE_SCREENCAST_SOURCE, NULL),
                                   ND_SCREEN_CAPTURE_PACING_PRODUCER, NULL, &error);
  g_assert_no_error (error);

  nd_screen_capture_configure (capture, sink_format);
  source = create_source_on_client_thread (capture);
  caps = first_caps_of (source);
  nd_screen_capture_stop (capture);

  assert_size (caps, FRAME_WIDTH, FRAME_HEIGHT);
}

typedef struct
{
  guint  caps_count;
  gchar *first_format;
} Formats;

static GstPadProbeReturn
record_format (GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
  Formats *formats = user_data;
  GstEvent *event = GST_PAD_PROBE_INFO_EVENT (info);
  GstCaps *caps;

  if (GST_EVENT_TYPE (event) != GST_EVENT_CAPS)
    return GST_PAD_PROBE_OK;

  gst_event_parse_caps (event, &caps);
  if (formats->caps_count++ == 0)
    formats->first_format = g_strdup (gst_structure_get_string (gst_caps_get_structure (caps, 0), "format"));

  return GST_PAD_PROBE_OK;
}

static void
create_source_waits_for_capture_format (void)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(NdScreenCapture) capture = NULL;
  g_autoptr(GstElement) consumer = NULL;
  g_autoptr(GstElement) source = NULL;
  g_autoptr(GstCaps) caps = NULL;
  g_autoptr(GstPad) pad = NULL;
  g_autoptr(GMainLoop) loop = g_main_loop_new (NULL, FALSE);
  FakeScreencastSource *fake = g_object_new (FAKE_TYPE_SCREENCAST_SOURCE, NULL);
  GstElement *filter;
  GstElement *sink;
  Formats formats = { 0 };

  fake->negotiation_duration = 300 * GST_MSECOND;
  capture = nd_screen_capture_new (GST_ELEMENT (fake), ND_SCREEN_CAPTURE_PACING_PRODUCER, NULL, &error);
  g_assert_no_error (error);

  /* Without the capture's format, intervideosrc fixates I420
   * and switches to BGRA with the first frame. */
  consumer = gst_object_ref_sink (gst_pipeline_new ("consumer"));
  source = create_source_on_client_thread (capture);
  filter = gst_element_factory_make ("capsfilter", NULL);
  caps = gst_caps_from_string ("video/x-raw, format={ (string)I420, (string)BGRA }");
  g_object_set (filter, "caps", caps, NULL);
  sink = gst_element_factory_make ("fakesink", NULL);
  pad = gst_element_get_static_pad (sink, "sink");
  gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, record_format, &formats, NULL);
  gst_bin_add_many (GST_BIN (consumer), source, filter, sink, NULL);
  g_assert_true (gst_element_link_many (source, filter, sink, NULL));

  g_assert_cmpint (gst_element_set_state (consumer, GST_STATE_PLAYING), !=, GST_STATE_CHANGE_FAILURE);
  g_timeout_add (500, quit_loop, loop);
  g_main_loop_run (loop);

  gst_element_set_state (consumer, GST_STATE_NULL);
  nd_screen_capture_stop (capture);

  g_assert_cmpstr (formats.first_format, ==, "BGRA");
  g_assert_cmpuint (formats.caps_count, ==, 1);
  g_free (formats.first_format);
}

typedef struct
{
  NdScreenCapture *capture;
  GMainLoop       *loop;
  GstElement      *source;
  gint64           duration_microseconds;
} ContextRequest;

/* Asks for a source while dispatching the capture's context,
 * as a sink that builds its pipeline on the main context does. */
static gboolean
request_source_on_context (gpointer user_data)
{
  ContextRequest *request = user_data;
  gint64 start_time = g_get_monotonic_time ();

  request->source = nd_screen_capture_create_source (request->capture);
  request->duration_microseconds = g_get_monotonic_time () - start_time;
  g_main_loop_quit (request->loop);

  return G_SOURCE_REMOVE;
}

static void
create_source_returns_at_once_on_capture_context (void)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(NdScreenCapture) capture = NULL;
  g_autoptr(GMainLoop) loop = g_main_loop_new (NULL, FALSE);
  FakeScreencastSource *fake = g_object_new (FAKE_TYPE_SCREENCAST_SOURCE, NULL);
  ContextRequest request = { 0 };

  /* Twice the time the request may take,
   * so that a wait for the format shows. */
  fake->negotiation_duration = GST_SECOND;
  capture = nd_screen_capture_new (GST_ELEMENT (fake), ND_SCREEN_CAPTURE_PACING_PRODUCER, NULL, &error);
  g_assert_no_error (error);

  request.capture = capture;
  request.loop = loop;
  g_idle_add (request_source_on_context, &request);
  g_main_loop_run (loop);

  g_assert_nonnull (request.source);
  g_assert_cmpint (request.duration_microseconds, <, 500 * G_TIME_SPAN_MILLISECOND);

  nd_screen_capture_stop (capture);
  gst_object_unref (request.source);
}

typedef struct
{
  GMainLoop *loop;
  gboolean   has_failed;
} Failure;

static void
record_failure (NdScreenCapture *capture, GError *error, Failure *failure)
{
  failure->has_failed = TRUE;
  g_main_loop_quit (failure->loop);
}

/* Runs the context until the capture reports its failure,
 * for at most five seconds. */
static void
wait_for_failure (Failure *failure)
{
  g_autoptr(GSource) timeout = g_timeout_source_new_seconds (5);

  g_source_set_callback (timeout, quit_loop, failure->loop, NULL);
  g_source_attach (timeout, NULL);
  if (!failure->has_failed)
    g_main_loop_run (failure->loop);
  g_source_destroy (timeout);
}

static void
create_source_returns_when_capture_fails (void)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(NdScreenCapture) capture = NULL;
  g_autoptr(GstElement) source = NULL;
  g_autoptr(GMainLoop) loop = g_main_loop_new (NULL, FALSE);
  FakeScreencastSource *fake = g_object_new (FAKE_TYPE_SCREENCAST_SOURCE, NULL);
  Failure failure = { loop, FALSE };

  fake->can_negotiate = FALSE;
  capture = nd_screen_capture_new (GST_ELEMENT (fake), ND_SCREEN_CAPTURE_PACING_PRODUCER, NULL, &error);
  g_assert_no_error (error);
  g_signal_connect (capture, "failed", G_CALLBACK (record_failure), &failure);

  /* Returns although no format ever arrives. */
  source = create_source_on_client_thread (capture);
  wait_for_failure (&failure);

  g_assert_true (failure.has_failed);
}

static void
start_reports_error_while_starting (void)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(NdScreenCapture) capture = NULL;
  g_autoptr(GstElement) source = NULL;
  g_autoptr(GMainLoop) loop = g_main_loop_new (NULL, FALSE);
  FakeScreencastSource *fake = g_object_new (FAKE_TYPE_SCREENCAST_SOURCE, NULL);
  Failure failure = { loop, FALSE };

  /* The error arrives before the pipeline has finished starting. */
  fake->fails_on_start = TRUE;
  capture = nd_screen_capture_new (GST_ELEMENT (fake), ND_SCREEN_CAPTURE_PACING_PRODUCER, NULL, &error);
  g_assert_no_error (error);
  g_signal_connect (capture, "failed", G_CALLBACK (record_failure), &failure);

  source = create_source_on_client_thread (capture);
  wait_for_failure (&failure);

  g_assert_true (failure.has_failed);
}

typedef struct
{
  /* The reference a client thread holds while it emits a sink signal. */
  NdScreenCapture *client_reference;
  GWeakRef         capture;
} BusMessageRelease;

static gpointer
release_reference (gpointer capture)
{
  g_object_unref (capture);
  return NULL;
}

/* While the bus watch handles the capture's error,
 * the client thread ends its emission
 * and drops the last reference outside the watch. */
static void
release_during_bus_message (gpointer data)
{
  g_autoptr(NdScreenCapture) capture = NULL;
  BusMessageRelease *release = data;

  g_thread_join (g_thread_new ("rtsp-client", release_reference,
                               g_steal_pointer (&release->client_reference)));

  capture = g_weak_ref_get (&release->capture);
  g_assert_nonnull (capture);
}

static void
bus_message_keeps_capture_alive (void)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GstElement) source = NULL;
  g_autoptr(NdScreenCapture) finalized = NULL;
  FakeScreencastSource *fake = g_object_new (FAKE_TYPE_SCREENCAST_SOURCE, NULL);
  BusMessageRelease release = { 0 };

  fake->can_negotiate = FALSE;
  release.client_reference = nd_screen_capture_new (GST_ELEMENT (fake),
                                                    ND_SCREEN_CAPTURE_PACING_PRODUCER,
                                                    NULL,
                                                    &error);
  g_assert_no_error (error);
  g_weak_ref_init (&release.capture, release.client_reference);
  error_parse_hook = (ErrorParseHook){ GST_OBJECT (fake), release_during_bus_message, &release };

  /* Returns once the failure is posted; the context has not handled it. */
  source = create_source_on_client_thread (release.client_reference);

  while (g_main_context_iteration (NULL, FALSE))
    ;

  /* The watch handled the error, and the client thread released the capture. */
  g_assert_null (release.client_reference);
  finalized = g_weak_ref_get (&release.capture);
  g_assert_null (finalized);
  g_weak_ref_clear (&release.capture);
}

int
main (int argc, char **argv)
{
  real_set_state = dlsym (RTLD_NEXT, "gst_element_set_state");
  real_parse_error = dlsym (RTLD_NEXT, "gst_message_parse_error");
  g_assert_nonnull (real_set_state);
  g_assert_nonnull (real_parse_error);

  g_test_init (&argc, &argv, NULL);
  gst_init (&argc, &argv);
  g_test_add_func ("/screen-capture/producer-pacing/ignores-stale-timestamps",
                   producer_pacing_ignores_stale_timestamps);
  g_test_add_func ("/screen-capture/clock-pacing/waits-on-stale-timestamps",
                   clock_pacing_waits_on_stale_timestamps);
  g_test_add_func ("/screen-capture/stop/keeps-capture-stopped",
                   stop_keeps_capture_stopped);
  g_test_add_func ("/screen-capture/stop/keeps-capture-stopped-while-starting",
                   stop_while_starting_keeps_capture_stopped);
  g_test_add_func ("/screen-capture/configure/changes-requested-format",
                   configure_changes_requested_format);
  g_test_add_func ("/screen-capture/configure/keeps-format-without-requested-format",
                   configure_keeps_format_without_requested_format);
  g_test_add_func ("/screen-capture/create-source/waits-for-capture-format",
                   create_source_waits_for_capture_format);
  g_test_add_func ("/screen-capture/create-source/returns-at-once-on-capture-context",
                   create_source_returns_at_once_on_capture_context);
  g_test_add_func ("/screen-capture/create-source/returns-when-capture-fails",
                   create_source_returns_when_capture_fails);
  g_test_add_func ("/screen-capture/start/reports-error-while-starting",
                   start_reports_error_while_starting);
  g_test_add_func ("/screen-capture/bus-message/keeps-capture-alive",
                   bus_message_keeps_capture_alive);
  return g_test_run ();
}
