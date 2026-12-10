/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <gst/gst.h>
#include "nd-sink.h"

/* A sink whose own behavior the tests never use;
 * they only connect to its source signals. */
#define TEST_TYPE_DUMMY_SINK (test_dummy_sink_get_type ())
G_DECLARE_FINAL_TYPE (TestDummySink, test_dummy_sink, TEST, DUMMY_SINK, GObject)

struct _TestDummySink
{
  GObject parent_instance;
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

static void test_dummy_sink_sink_iface_init (NdSinkIface *iface);

G_DEFINE_TYPE_WITH_CODE (TestDummySink, test_dummy_sink, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (ND_TYPE_SINK, test_dummy_sink_sink_iface_init))

static void
test_dummy_sink_sink_iface_init (NdSinkIface *iface)
{
}

/* The interface properties keep their default values. */
static void
test_dummy_sink_get_property (GObject    *object,
                              guint       prop_id,
                              GValue     *value,
                              GParamSpec *pspec)
{
}

static void
test_dummy_sink_class_init (TestDummySinkClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = test_dummy_sink_get_property;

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
test_dummy_sink_init (TestDummySink *self)
{
}

/* Stands in for the WFD server, which declares the source signals of a sink. */
#define TEST_TYPE_EMITTER (test_emitter_get_type ())
G_DECLARE_FINAL_TYPE (TestEmitter, test_emitter, TEST, EMITTER, GObject)

struct _TestEmitter
{
  GObject parent_instance;
};

G_DEFINE_TYPE (TestEmitter, test_emitter, G_TYPE_OBJECT)

static void
test_emitter_class_init (TestEmitterClass *klass)
{
  g_signal_new ("create-source", TEST_TYPE_EMITTER, G_SIGNAL_RUN_LAST,
                0,
                g_signal_accumulator_first_wins, NULL,
                NULL,
                GST_TYPE_ELEMENT, 0);

  g_signal_new ("create-audio-source", TEST_TYPE_EMITTER, G_SIGNAL_RUN_LAST,
                0,
                g_signal_accumulator_first_wins, NULL,
                NULL,
                GST_TYPE_ELEMENT, 0);

  g_signal_new ("configure-source", TEST_TYPE_EMITTER, G_SIGNAL_RUN_LAST,
                0,
                NULL, NULL,
                NULL,
                G_TYPE_NONE, 1, GST_TYPE_CAPS);
}

static void
test_emitter_init (TestEmitter *self)
{
}

static GstElement *
answer_with_element (NdSink *sink, gpointer user_data)
{
  return gst_object_ref_sink (gst_element_factory_make ("fakesrc", NULL));
}

static void
record_caps (NdSink *sink, GstCaps *caps, GstCaps **recorded)
{
  gst_caps_replace (recorded, caps);
}

static void
relay_source_signals_relays_every_source_signal (void)
{
  g_autoptr(TestDummySink) sink = g_object_new (TEST_TYPE_DUMMY_SINK, NULL);
  g_autoptr(TestEmitter) emitter = g_object_new (TEST_TYPE_EMITTER, NULL);
  g_autoptr(GstElement) video = NULL;
  g_autoptr(GstElement) audio = NULL;
  g_autoptr(GstCaps) caps = gst_caps_new_empty_simple ("video/x-raw");
  g_autoptr(GstCaps) recorded = NULL;

  g_signal_connect (sink, "create-source", G_CALLBACK (answer_with_element), NULL);
  g_signal_connect (sink, "create-audio-source", G_CALLBACK (answer_with_element), NULL);
  g_signal_connect (sink, "configure-source", G_CALLBACK (record_caps), &recorded);

  nd_sink_relay_source_signals (ND_SINK (sink), G_OBJECT (emitter));

  g_signal_emit_by_name (emitter, "create-source", &video);
  g_signal_emit_by_name (emitter, "create-audio-source", &audio);
  g_signal_emit_by_name (emitter, "configure-source", caps);

  g_assert_true (GST_IS_ELEMENT (video));
  g_assert_true (GST_IS_ELEMENT (audio));
  g_assert_nonnull (recorded);
  g_assert_true (gst_caps_is_equal (recorded, caps));
}

static void
relay_source_signals_disconnects_by_sink (void)
{
  g_autoptr(TestDummySink) sink = g_object_new (TEST_TYPE_DUMMY_SINK, NULL);
  g_autoptr(TestEmitter) emitter = g_object_new (TEST_TYPE_EMITTER, NULL);
  g_autoptr(GstElement) video = NULL;

  g_signal_connect (sink, "create-source", G_CALLBACK (answer_with_element), NULL);
  nd_sink_relay_source_signals (ND_SINK (sink), G_OBJECT (emitter));

  /* As a sink does when it stops streaming. */
  g_assert_cmpuint (g_signal_handlers_disconnect_by_data (emitter, sink), ==, 3);

  g_signal_emit_by_name (emitter, "create-source", &video);
  g_assert_null (video);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  gst_init (&argc, &argv);
  g_test_add_func ("/sink/relay-source-signals/relays-every-source-signal",
                   relay_source_signals_relays_every_source_signal);
  g_test_add_func ("/sink/relay-source-signals/disconnects-by-sink",
                   relay_source_signals_disconnects_by_sink);
  return g_test_run ();
}
