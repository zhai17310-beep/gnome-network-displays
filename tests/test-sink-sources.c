/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "nd-sink-sources.h"

#define FRAME_WIDTH 64
#define FRAME_HEIGHT 36
/* How long a call that has to return is given before the test fails. */
#define RETURN_TIMEOUT (5 * G_TIME_SPAN_SECOND)

/* A sink that records how often it was told to stop streaming,
 * and whose stream the test can end. */
#define TEST_TYPE_SINK_SPY (test_sink_spy_get_type ())
G_DECLARE_FINAL_TYPE (TestSinkSpy, test_sink_spy, TEST, SINK_SPY, GObject)

struct _TestSinkSpy
{
  GObject     parent_instance;

  NdSinkState state;
  guint       stop_count;
};

enum {
  PROP_UUID = 1,
  PROP_DISPLAY_NAME,
  PROP_MATCHES,
  PROP_PRIORITY,
  PROP_STATE,
  PROP_PROTOCOL,
  PROP_MISSING_VIDEO_CODEC,
  PROP_MISSING_AUDIO_CODEC,
  PROP_MISSING_FIREWALL_ZONE,
};

static void test_sink_spy_sink_iface_init (NdSinkIface *iface);

G_DEFINE_TYPE_WITH_CODE (TestSinkSpy, test_sink_spy, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (ND_TYPE_SINK, test_sink_spy_sink_iface_init))

static NdSink *
test_sink_spy_start_stream (NdSink * sink)
{
  return g_object_ref (sink);
}

static void
test_sink_spy_stop_stream (NdSink *sink)
{
  TEST_SINK_SPY (sink)->stop_count++;
}

static gchar *
test_sink_spy_to_uri (NdSink *sink)
{
  return NULL;
}

static void
test_sink_spy_sink_iface_init (NdSinkIface *iface)
{
  iface->start_stream = test_sink_spy_start_stream;
  iface->stop_stream = test_sink_spy_stop_stream;
  iface->to_uri = test_sink_spy_to_uri;
}

/* The other interface properties keep their default values. */
static void
test_sink_spy_get_property (GObject    *object,
                            guint       prop_id,
                            GValue     *value,
                            GParamSpec *pspec)
{
  if (prop_id == PROP_STATE)
    g_value_set_enum (value, TEST_SINK_SPY (object)->state);
}

static void
test_sink_spy_class_init (TestSinkSpyClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = test_sink_spy_get_property;

  g_object_class_override_property (object_class, PROP_UUID, "uuid");
  g_object_class_override_property (object_class, PROP_DISPLAY_NAME, "display-name");
  g_object_class_override_property (object_class, PROP_MATCHES, "matches");
  g_object_class_override_property (object_class, PROP_PRIORITY, "priority");
  g_object_class_override_property (object_class, PROP_STATE, "state");
  g_object_class_override_property (object_class, PROP_PROTOCOL, "protocol");
  g_object_class_override_property (object_class, PROP_MISSING_VIDEO_CODEC, "missing-video-codec");
  g_object_class_override_property (object_class, PROP_MISSING_AUDIO_CODEC, "missing-audio-codec");
  g_object_class_override_property (object_class, PROP_MISSING_FIREWALL_ZONE, "missing-firewall-zone");
}

static void
test_sink_spy_init (TestSinkSpy *self)
{
  self->state = ND_SINK_STATE_STREAMING;
}

static void
test_sink_spy_set_state (TestSinkSpy *self, NdSinkState state)
{
  self->state = state;
  g_object_notify (G_OBJECT (self), "state");
}

static GstCaps *
new_size (gint width, gint height)
{
  return gst_caps_new_simple ("video/x-raw",
                              "width", G_TYPE_INT, width,
                              "height", G_TYPE_INT, height,
                              NULL);
}

/* A capture of a live test pattern in the frame size
 * that ends after @buffer_count frames, or never for -1. */
static NdScreenCapture *
new_capture (gint buffer_count)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GstCaps) requested_format = new_size (FRAME_WIDTH, FRAME_HEIGHT);
  GstElement *source = gst_element_factory_make ("videotestsrc", NULL);
  NdScreenCapture *capture;

  g_assert_nonnull (source);
  g_object_set (source,
                "is-live", TRUE,
                "num-buffers", buffer_count,
                NULL);

  capture = nd_screen_capture_new (source, ND_SCREEN_CAPTURE_PACING_CLOCK, requested_format, &error);
  g_assert_no_error (error);

  return capture;
}

/* Never initialized: finalizing it stops a PulseAudio mainloop
 * that only initialization creates, so the tests keep it.
 * Without a PulseAudio server it cannot create an element either,
 * so the tests check that a handler is connected
 * to the sink's request for audio instead. */
static NdPulseaudio *
new_uninitialized_pulse (void)
{
  return nd_pulseaudio_new ((gchar *) "Test Sink", (gchar *) "00000000");
}

static gboolean
has_audio_request_handler (TestSinkSpy *sink)
{
  return g_signal_has_handler_pending (sink, g_signal_lookup ("create-audio-source", ND_TYPE_SINK), 0, FALSE);
}

typedef struct
{
  TestSinkSpy *sink;
  const gchar *signal_name;
  GstCaps     *caps;
  GstElement  *element;
  GMutex       lock;
  GCond        changed;
  gboolean     has_returned;
} Emission;

static gpointer
emit_on_sink (gpointer data)
{
  Emission *emission = data;
  GstElement *element = NULL;

  if (emission->caps)
    g_signal_emit_by_name (emission->sink, emission->signal_name, emission->caps);
  else
    g_signal_emit_by_name (emission->sink, emission->signal_name, &element);

  g_mutex_lock (&emission->lock);
  emission->element = element;
  emission->has_returned = TRUE;
  g_cond_broadcast (&emission->changed);
  g_mutex_unlock (&emission->lock);

  return NULL;
}

/* Emits @signal_name on @sink on a thread of its own,
 * as an RTSP client does,
 * and fails the test unless the emission returns in time.
 * @caps are the arguments of "configure-source";
 * the other signals return an element. */
static GstElement *
emit_on_client_thread (TestSinkSpy *sink, const gchar *signal_name, GstCaps *caps)
{
  Emission emission = { sink, signal_name, caps };
  gint64 end_time = g_get_monotonic_time () + RETURN_TIMEOUT;
  GThread *thread;

  g_mutex_init (&emission.lock);
  g_cond_init (&emission.changed);
  thread = g_thread_new ("rtsp-client", emit_on_sink, &emission);

  g_mutex_lock (&emission.lock);
  while (!emission.has_returned)
    if (!g_cond_wait_until (&emission.changed, &emission.lock, end_time))
      break;
  g_mutex_unlock (&emission.lock);
  g_assert_true (emission.has_returned);

  g_thread_join (thread);
  g_mutex_clear (&emission.lock);
  g_cond_clear (&emission.changed);

  return emission.element;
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
create_source_returns_capture_source (void)
{
  g_autoptr(TestSinkSpy) sink = g_object_new (TEST_TYPE_SINK_SPY, NULL);
  g_autoptr(NdScreenCapture) capture = new_capture (-1);
  g_autoptr(NdSinkSources) sources = nd_sink_sources_new ();
  g_autoptr(GstElement) element = NULL;
  g_autoptr(GstCaps) caps = NULL;

  nd_sink_sources_feed (sources, ND_SINK (sink), capture);

  element = emit_on_client_thread (sink, "create-source", NULL);
  g_assert_nonnull (element);
  caps = first_caps_of (element);

  /* The capture's frames, in the size it captures in. */
  assert_size (caps, FRAME_WIDTH, FRAME_HEIGHT);
}

static void
configure_source_configures_capture (void)
{
  g_autoptr(TestSinkSpy) sink = g_object_new (TEST_TYPE_SINK_SPY, NULL);
  g_autoptr(NdScreenCapture) capture = new_capture (-1);
  g_autoptr(NdSinkSources) sources = nd_sink_sources_new ();
  g_autoptr(GstCaps) sink_format = new_size (2 * FRAME_WIDTH, 2 * FRAME_HEIGHT);
  g_autoptr(GstElement) element = NULL;
  g_autoptr(GstCaps) caps = NULL;

  nd_sink_sources_feed (sources, ND_SINK (sink), capture);

  /* The sink selects its format before it asks for the media. */
  emit_on_client_thread (sink, "configure-source", sink_format);
  element = emit_on_client_thread (sink, "create-source", NULL);
  g_assert_nonnull (element);
  caps = first_caps_of (element);

  assert_size (caps, 2 * FRAME_WIDTH, 2 * FRAME_HEIGHT);
}

static void
create_audio_source_returns_none_without_audio (void)
{
  g_autoptr(TestSinkSpy) sink = g_object_new (TEST_TYPE_SINK_SPY, NULL);
  g_autoptr(NdScreenCapture) capture = new_capture (-1);
  g_autoptr(NdSinkSources) sources = nd_sink_sources_new ();
  g_autoptr(GstElement) element = NULL;

  nd_sink_sources_feed (sources, ND_SINK (sink), capture);

  element = emit_on_client_thread (sink, "create-audio-source", NULL);
  g_assert_null (element);
}

static void
set_pulse_connects_audio_request_of_fed_sink (void)
{
  g_autoptr(TestSinkSpy) sink = g_object_new (TEST_TYPE_SINK_SPY, NULL);
  g_autoptr(NdScreenCapture) capture = new_capture (-1);
  g_autoptr(NdSinkSources) sources = nd_sink_sources_new ();
  NdPulseaudio *pulse = new_uninitialized_pulse ();

  nd_sink_sources_feed (sources, ND_SINK (sink), capture);
  g_assert_false (has_audio_request_handler (sink));

  /* The audio is ready after the stream has started. */
  nd_sink_sources_set_pulse (sources, pulse);

  g_assert_true (has_audio_request_handler (sink));
}

static void
feed_connects_audio_request_with_earlier_pulse (void)
{
  g_autoptr(TestSinkSpy) sink = g_object_new (TEST_TYPE_SINK_SPY, NULL);
  g_autoptr(NdScreenCapture) capture = new_capture (-1);
  g_autoptr(NdSinkSources) sources = nd_sink_sources_new ();
  NdPulseaudio *pulse = new_uninitialized_pulse ();

  /* The audio is ready before the stream starts. */
  nd_sink_sources_set_pulse (sources, pulse);
  nd_sink_sources_feed (sources, ND_SINK (sink), capture);

  g_assert_true (has_audio_request_handler (sink));
}

static void
feed_after_stream_end_feeds_next_sink (void)
{
  g_autoptr(TestSinkSpy) first_sink = g_object_new (TEST_TYPE_SINK_SPY, NULL);
  g_autoptr(TestSinkSpy) next_sink = g_object_new (TEST_TYPE_SINK_SPY, NULL);
  g_autoptr(NdScreenCapture) first_capture = new_capture (-1);
  g_autoptr(NdScreenCapture) next_capture = new_capture (-1);
  g_autoptr(NdSinkSources) sources = nd_sink_sources_new ();
  g_autoptr(GstElement) element = NULL;
  NdPulseaudio *pulse = new_uninitialized_pulse ();

  nd_sink_sources_set_pulse (sources, pulse);
  nd_sink_sources_feed (sources, ND_SINK (first_sink), first_capture);
  test_sink_spy_set_state (first_sink, ND_SINK_STATE_DISCONNECTED);

  nd_sink_sources_feed (sources, ND_SINK (next_sink), next_capture);

  element = emit_on_client_thread (next_sink, "create-source", NULL);
  g_assert_nonnull (element);
  g_assert_true (has_audio_request_handler (next_sink));
}

typedef struct
{
  TestSinkSpy *sink;
  GMainLoop   *loop;
} StopWait;

static gboolean
check_sink_stopped (gpointer data)
{
  StopWait *wait = data;

  if (wait->sink->stop_count == 0)
    return G_SOURCE_CONTINUE;

  g_main_loop_quit (wait->loop);
  return G_SOURCE_REMOVE;
}

static gboolean
quit_loop (gpointer loop)
{
  g_main_loop_quit (loop);
  return G_SOURCE_REMOVE;
}

static void
capture_failure_stops_sink (void)
{
  g_autoptr(TestSinkSpy) sink = g_object_new (TEST_TYPE_SINK_SPY, NULL);
  g_autoptr(NdScreenCapture) capture = new_capture (1);
  g_autoptr(NdSinkSources) sources = nd_sink_sources_new ();
  g_autoptr(GstElement) element = NULL;
  g_autoptr(GMainLoop) loop = g_main_loop_new (NULL, FALSE);
  g_autoptr(GSource) check = g_timeout_source_new (10);
  g_autoptr(GSource) timeout = g_timeout_source_new_seconds (5);
  StopWait wait = { sink, loop };

  nd_sink_sources_feed (sources, ND_SINK (sink), capture);

  /* Starts the capture, which ends after its only frame. */
  element = emit_on_client_thread (sink, "create-source", NULL);

  g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*Screen capture failed*");
  g_source_set_callback (check, check_sink_stopped, &wait, NULL);
  g_source_set_callback (timeout, quit_loop, loop, NULL);
  g_source_attach (check, NULL);
  g_source_attach (timeout, NULL);
  g_main_loop_run (loop);
  g_source_destroy (check);
  g_source_destroy (timeout);
  g_test_assert_expected_messages ();

  g_assert_cmpuint (sink->stop_count, ==, 1);
}

static void
stream_end_stops_feeding (gconstpointer data)
{
  g_autoptr(TestSinkSpy) sink = g_object_new (TEST_TYPE_SINK_SPY, NULL);
  g_autoptr(NdScreenCapture) capture = new_capture (-1);
  g_autoptr(NdSinkSources) sources = nd_sink_sources_new ();
  g_autoptr(GstElement) element = NULL;
  NdSinkState end_state = GPOINTER_TO_INT (data);
  NdPulseaudio *pulse = new_uninitialized_pulse ();

  nd_sink_sources_set_pulse (sources, pulse);
  nd_sink_sources_feed (sources, ND_SINK (sink), capture);

  test_sink_spy_set_state (sink, end_state);

  element = emit_on_client_thread (sink, "create-source", NULL);
  g_assert_null (element);
  g_assert_false (has_audio_request_handler (sink));
  g_assert_cmpuint (sink->stop_count, ==, 0);
}

static void
feed_stops_at_once_for_failed_sink (void)
{
  g_autoptr(TestSinkSpy) sink = g_object_new (TEST_TYPE_SINK_SPY, NULL);
  g_autoptr(NdScreenCapture) capture = new_capture (-1);
  g_autoptr(NdSinkSources) sources = nd_sink_sources_new ();
  g_autoptr(GstElement) element = NULL;

  /* The stream failed while it was starting. */
  sink->state = ND_SINK_STATE_ERROR;
  nd_sink_sources_feed (sources, ND_SINK (sink), capture);

  element = emit_on_client_thread (sink, "create-source", NULL);
  g_assert_null (element);
}

static void
dispose_disconnects_sink (void)
{
  g_autoptr(TestSinkSpy) sink = g_object_new (TEST_TYPE_SINK_SPY, NULL);
  g_autoptr(NdScreenCapture) capture = new_capture (-1);
  NdSinkSources *sources = nd_sink_sources_new ();
  g_autoptr(GstElement) element = NULL;

  nd_sink_sources_feed (sources, ND_SINK (sink), capture);

  g_object_unref (sources);

  element = emit_on_client_thread (sink, "create-source", NULL);
  g_assert_null (element);
  g_assert_cmpuint (sink->stop_count, ==, 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  gst_init (&argc, &argv);
  g_test_add_func ("/sink-sources/create-source/returns-capture-source",
                   create_source_returns_capture_source);
  g_test_add_func ("/sink-sources/configure-source/configures-capture",
                   configure_source_configures_capture);
  g_test_add_func ("/sink-sources/create-audio-source/returns-none-without-audio",
                   create_audio_source_returns_none_without_audio);
  g_test_add_func ("/sink-sources/set-pulse/connects-audio-request-of-fed-sink",
                   set_pulse_connects_audio_request_of_fed_sink);
  g_test_add_func ("/sink-sources/feed/connects-audio-request-with-earlier-pulse",
                   feed_connects_audio_request_with_earlier_pulse);
  g_test_add_func ("/sink-sources/feed/feeds-next-sink-after-stream-end",
                   feed_after_stream_end_feeds_next_sink);
  g_test_add_func ("/sink-sources/feed/stops-at-once-for-failed-sink",
                   feed_stops_at_once_for_failed_sink);
  g_test_add_func ("/sink-sources/capture-failure/stops-sink",
                   capture_failure_stops_sink);
  g_test_add_data_func ("/sink-sources/stream-end/error/stops-feeding",
                        GINT_TO_POINTER (ND_SINK_STATE_ERROR),
                        stream_end_stops_feeding);
  g_test_add_data_func ("/sink-sources/stream-end/disconnected/stops-feeding",
                        GINT_TO_POINTER (ND_SINK_STATE_DISCONNECTED),
                        stream_end_stops_feeding);
  g_test_add_func ("/sink-sources/dispose/disconnects-sink",
                   dispose_disconnects_sink);
  return g_test_run ();
}
