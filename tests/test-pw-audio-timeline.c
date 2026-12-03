/* SPDX-License-Identifier: GPL-3.0-or-later */

/* Actual production callbacks, generated buffers and an owned GstTestClock.
 * No async PipeWire initialization, server connection or audio device. */
#include <gst/app/gstappsink.h>
#include <gst/check/gsttestclock.h>
#ifndef ND_PW_TIMELINE_SOURCE
#define ND_PW_TIMELINE_SOURCE "../src/nd-pw-sink.c"
#endif
#include ND_PW_TIMELINE_SOURCE

typedef struct
{
  GstBin    parent;
  NdPwSink *capture;
  gboolean  inject;
} TimelineBin;

typedef GstBinClass TimelineBinClass;
G_DEFINE_TYPE (TimelineBin, timeline_bin, GST_TYPE_BIN)

static gboolean
timeline_bin_set_clock (GstElement *element, GstClock *clock)
{
  TimelineBin *self = (TimelineBin *) element;
  gboolean ok = GST_ELEMENT_CLASS (timeline_bin_parent_class)->set_clock (element, clock);

  /* Reproduce the capture-thread interleaving after clock distribution to the
   * child but before pipeline startup installs its base time. */
  if (clock && self->inject)
    {
      self->inject = FALSE;
      g_assert_cmpuint (gst_element_get_base_time (self->capture->capture_src), ==, 0);
      on_silence_tick (self->capture, 1);
    }
  return ok;
}

static void
timeline_bin_class_init (TimelineBinClass *klass)
{
  GST_ELEMENT_CLASS (klass)->set_clock = timeline_bin_set_clock;
}

static void
timeline_bin_init (TimelineBin *self)
{
  (void) self;
}

static gboolean
have_element (const gchar *name)
{
  g_autoptr(GstElementFactory) factory = gst_element_factory_find (name);

  return factory != NULL;
}

static void
test_timeline (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);

  if (!have_element ("appsrc") || !have_element ("appsink"))
    {
      g_test_skip ("The GStreamer app plugin is not installed");
      return;
    }

  g_autoptr(NdPwSink) capture = nd_pw_sink_new ("offline", "offline");
  g_autoptr(GstClock) clock = gst_test_clock_new_with_start_time (100 * GST_SECOND);
  g_autoptr(GstElement) pipeline = gst_pipeline_new (NULL);
  GstElement *src = gst_element_factory_make ("appsrc", NULL);
  GstElement *sink = gst_element_factory_make ("appsink", NULL);
  TimelineBin *bin = g_object_new (timeline_bin_get_type (), NULL);
  g_autoptr(GstCaps) caps = gst_caps_from_string ("audio/x-raw,format=F32LE,rate=48000,channels=2,layout=interleaved");

  g_assert_nonnull (src);
  g_assert_nonnull (sink);
  gst_app_src_set_caps (GST_APP_SRC (src), caps);
  g_object_set (src, "is-live", TRUE, "format", GST_FORMAT_TIME,
                "do-timestamp", FALSE, "block", FALSE,
                "max-bytes", (guint64) (CAPTURE_RATE * CAPTURE_BPF / 2), NULL);
#if GST_CHECK_VERSION (1, 20, 0)
  gst_app_src_set_leaky_type (GST_APP_SRC (src), GST_APP_LEAKY_TYPE_DOWNSTREAM);
#endif
  g_object_set (sink, "sync", FALSE, "async", mode == 3, NULL);
  gst_bin_add_many (GST_BIN (bin), src, sink, NULL);
  g_assert_true (gst_element_link (src, sink));
  gst_bin_add (GST_BIN (pipeline), GST_ELEMENT (bin));
  gst_pipeline_use_clock (GST_PIPELINE (pipeline), clock);
  capture->capture_src = gst_object_ref (src);
  bin->capture = capture;
  bin->inject = mode == 2;

  if (mode == 1)
    {
      guint64 queued = 0;
      gst_element_set_locked_state (GST_ELEMENT (bin), TRUE);
      for (guint i = 0; i < 200; i++)
        on_silence_tick (capture, 1);
      g_object_get (src, "current-level-bytes", &queued, NULL);
      g_assert_cmpuint (queued, ==, 0);
      gst_element_set_locked_state (GST_ELEMENT (bin), FALSE);
    }

  g_assert_cmpint (gst_element_set_state (pipeline, GST_STATE_PLAYING), !=, GST_STATE_CHANGE_FAILURE);
  GstState state;
  gst_element_get_state (src, &state, NULL, 0);
  g_assert_cmpint (state, ==, GST_STATE_PLAYING);

  for (guint i = 0; i < 40; i++)
    {
      /* A controlled clock makes timestamps exact and independent of host
       * scheduling; the pull timeout is only a bounded dataflow wait. */
      gst_test_clock_advance_time (GST_TEST_CLOCK (clock), 10 * GST_MSECOND);
      if (i < 20)
        on_silence_tick (capture, 1);
      else
        {
          GstBuffer *buffer = gst_buffer_new_allocate (NULL, SILENCE_FRAMES * CAPTURE_BPF, NULL);
          GstMapInfo map;
          capture->streaming = TRUE;
          g_assert_true (gst_buffer_map (buffer, &map, GST_MAP_WRITE));
          for (guint j = 0; j < map.size / sizeof (gfloat); j++)
            ((gfloat *) map.data)[j] = 0.25f;
          gst_buffer_unmap (buffer, &map);
          nd_pw_sink_push_stamped (capture, buffer, SILENCE_FRAMES);
        }

      g_autoptr(GstSample) sample = gst_app_sink_try_pull_sample (GST_APP_SINK (sink), 2 * GST_SECOND);
      g_assert_nonnull (sample);
      GstBuffer *buffer = gst_sample_get_buffer (sample);
      g_assert_cmpuint (GST_BUFFER_PTS (buffer), ==, (i + 1) * 10 * GST_MSECOND);
      g_assert_cmpuint (GST_BUFFER_DURATION (buffer), ==, 10 * GST_MSECOND);
      GstMapInfo map;
      g_assert_true (gst_buffer_map (buffer, &map, GST_MAP_READ));
      g_assert_cmpfloat (((gfloat *) map.data)[0], ==, i < 20 ? 0.0f : 0.25f);
      gst_buffer_unmap (buffer, &map);
    }

  gst_element_set_state (pipeline, GST_STATE_NULL);
  /* Manual construction has no PW loop, so release this fixture-owned ref. */
  g_clear_object (&capture->capture_src);
}

/* A playing appsrc -> appsink pipeline on a test clock, for the transition
 * cases below. */
typedef struct
{
  NdPwSink   *capture;
  GstClock   *clock;
  GstElement *pipeline;
  GstElement *src;
  GstElement *sink;
} Timeline;

static gboolean
timeline_start (Timeline *t)
{
  g_autoptr(GstCaps) caps = gst_caps_from_string ("audio/x-raw,format=F32LE,rate=48000,channels=2,layout=interleaved");

  if (!have_element ("appsrc") || !have_element ("appsink"))
    {
      g_test_skip ("The GStreamer app plugin is not installed");
      return FALSE;
    }

  t->capture = nd_pw_sink_new ("offline", "offline");
  t->clock = gst_test_clock_new_with_start_time (100 * GST_SECOND);
  t->pipeline = gst_pipeline_new (NULL);
  t->src = gst_element_factory_make ("appsrc", NULL);
  t->sink = gst_element_factory_make ("appsink", NULL);
  gst_app_src_set_caps (GST_APP_SRC (t->src), caps);
  g_object_set (t->src, "is-live", TRUE, "format", GST_FORMAT_TIME,
                "do-timestamp", FALSE, "block", FALSE,
                "max-bytes", (guint64) (CAPTURE_RATE * CAPTURE_BPF / 2), NULL);
  g_object_set (t->sink, "sync", FALSE, NULL);
  gst_bin_add_many (GST_BIN (t->pipeline), t->src, t->sink, NULL);
  g_assert_true (gst_element_link (t->src, t->sink));
  gst_pipeline_use_clock (GST_PIPELINE (t->pipeline), t->clock);
  t->capture->capture_src = gst_object_ref (t->src);
  g_assert_cmpint (gst_element_set_state (t->pipeline, GST_STATE_PLAYING), !=, GST_STATE_CHANGE_FAILURE);
  return TRUE;
}

static void
timeline_stop (Timeline *t)
{
  gst_element_set_state (t->pipeline, GST_STATE_NULL);
  g_clear_object (&t->capture->capture_src);
  g_clear_object (&t->capture);
  g_clear_object (&t->pipeline);
  g_clear_object (&t->clock);
}

/* Advance the clock by one silence period and push one non-silent period.
 * Returns whether it came out, and its timestamp. */
static gboolean
timeline_try_tick (Timeline *t, GstClockTime timeout, GstClockTime *pts)
{
  GstBuffer *buffer = gst_buffer_new_allocate (NULL, SILENCE_FRAMES * CAPTURE_BPF, NULL);

  gst_buffer_memset (buffer, 0, 0x3e, SILENCE_FRAMES * CAPTURE_BPF);
  gst_test_clock_advance_time (GST_TEST_CLOCK (t->clock), 10 * GST_MSECOND);
  t->capture->streaming = TRUE;
  nd_pw_sink_push_stamped (t->capture, buffer, SILENCE_FRAMES);

  g_autoptr(GstSample) sample = gst_app_sink_try_pull_sample (GST_APP_SINK (t->sink), timeout);
  if (!sample)
    return FALSE;
  *pts = GST_BUFFER_PTS (gst_sample_get_buffer (sample));
  g_assert_true (GST_CLOCK_TIME_IS_VALID (*pts));
  return TRUE;
}

static GstClockTime
timeline_tick (Timeline *t)
{
  GstClockTime pts;

  g_assert_true (timeline_try_tick (t, 2 * GST_SECOND, &pts));
  return pts;
}

/* A source that is still completing PAUSED -> PLAYING refuses the first push
 * (FLUSHING); data must flow again within a few periods. */
static GstClockTime
timeline_tick_after_transition (Timeline *t)
{
  GstClockTime pts;

  for (guint i = 0; i < 5; i++)
    if (timeline_try_tick (t, 200 * GST_MSECOND, &pts))
      return pts;
  g_assert_not_reached ();
}

static GstClockTime
running_time (Timeline *t)
{
  return gst_clock_get_time (t->clock) - gst_element_get_base_time (t->src);
}

/* Audio must keep flowing after the pipeline is paused and resumed. */
static void
test_pause_resume (void)
{
  Timeline t = { 0 };

  if (!timeline_start (&t))
    return;

  for (guint i = 0; i < 5; i++)
    timeline_tick (&t);

  g_assert_cmpint (gst_element_set_state (t.pipeline, GST_STATE_PAUSED), !=, GST_STATE_CHANGE_FAILURE);
  gst_test_clock_advance_time (GST_TEST_CLOCK (t.clock), 200 * GST_MSECOND);
  /* Let the appsrc's streaming thread return from its unlocked create() and
   * park before resuming. Resumed earlier, basesrc pauses its task on that
   * FLUSHING return and never clears appsrc's flushing flag, so the source
   * refuses every buffer from then on (GStreamer 1.26). */
  g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  g_assert_cmpint (gst_element_set_state (t.pipeline, GST_STATE_PLAYING), !=, GST_STATE_CHANGE_FAILURE);

  for (guint i = 0; i < 5; i++)
    {
      GstClockTime pts = i == 0 ? timeline_tick_after_transition (&t) : timeline_tick (&t);
      g_assert_cmpuint (pts, <=, running_time (&t));
      g_assert_cmpuint (running_time (&t) - pts, <=, 10 * GST_MSECOND);
    }

  timeline_stop (&t);
}

/* A restart (PLAYING -> READY -> PLAYING, as with WFD's RESET suspend mode)
 * re-anchors the timeline on the new running time. */
static void
test_restart (void)
{
  Timeline t = { 0 };

  if (!timeline_start (&t))
    return;

  for (guint i = 0; i < 5; i++)
    timeline_tick (&t);

  g_assert_cmpint (gst_element_set_state (t.pipeline, GST_STATE_READY), !=, GST_STATE_CHANGE_FAILURE);
  gst_test_clock_advance_time (GST_TEST_CLOCK (t.clock), 5 * GST_SECOND);
  g_assert_cmpint (gst_element_set_state (t.pipeline, GST_STATE_PLAYING), !=, GST_STATE_CHANGE_FAILURE);

  for (guint i = 0; i < 5; i++)
    {
      GstClockTime pts = i == 0 ? timeline_tick_after_transition (&t) : timeline_tick (&t);
      g_assert_cmpuint (pts, <=, running_time (&t));
      g_assert_cmpuint (running_time (&t) - pts, <=, 10 * GST_MSECOND);
    }

  timeline_stop (&t);
}

/* A capture stall longer than the re-anchor threshold moves the anchor
 * forward to the current running time instead of continuing contiguously. */
static void
test_stall (void)
{
  Timeline t = { 0 };
  GstClockTime before, after;

  if (!timeline_start (&t))
    return;

  for (guint i = 0; i < 5; i++)
    before = timeline_tick (&t);

  /* Below the threshold the timeline stays sample-contiguous. */
  gst_test_clock_advance_time (GST_TEST_CLOCK (t.clock), 30 * GST_MSECOND);
  after = timeline_tick (&t);
  g_assert_cmpuint (after, ==, before + 10 * GST_MSECOND);

  /* Above it, the anchor jumps forward. */
  gst_test_clock_advance_time (GST_TEST_CLOCK (t.clock), 200 * GST_MSECOND);
  before = after;
  after = timeline_tick (&t);
  g_assert_cmpuint (after, >, before + TS_REANCHOR_THRESHOLD_NS);
  g_assert_cmpuint (after, ==, running_time (&t));

  timeline_stop (&t);
}

int
main (int argc, char **argv)
{
  gst_init (&argc, &argv);
  g_test_init (&argc, &argv, NULL);
  g_test_add_data_func ("/pw-timeline/normal", GUINT_TO_POINTER (0), test_timeline);
  g_test_add_data_func ("/pw-timeline/preclock", GUINT_TO_POINTER (1), test_timeline);
  g_test_add_data_func ("/pw-timeline/clock-distribution", GUINT_TO_POINTER (2), test_timeline);
  g_test_add_data_func ("/pw-timeline/async-sink", GUINT_TO_POINTER (3), test_timeline);
  g_test_add_func ("/pw-timeline/pause-resume", test_pause_resume);
  g_test_add_func ("/pw-timeline/restart", test_restart);
  g_test_add_func ("/pw-timeline/stall", test_stall);
  return g_test_run ();
}
