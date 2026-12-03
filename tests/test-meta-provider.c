/* SPDX-License-Identifier: GPL-3.0-or-later */

/* A forced (manual) sink only stands in for a protocol of a display that was
 * discovered by another one: it must go with the last discovered sink. */
#include "nd-meta-provider.h"
#include "nd-meta-sink.h"
#include "nd-enum-types.h"

/* ---- a sink that only answers the NdSink properties ---- */

#define FAKE_TYPE_SINK (fake_sink_get_type ())
G_DECLARE_FINAL_TYPE (FakeSink, fake_sink, FAKE, SINK, GObject)

struct _FakeSink
{
  GObject        parent_instance;
  gchar         *ip;
  NdSinkProtocol protocol;
  gint           priority;
};

enum {
  SINK_PROP_UUID = 1,
  SINK_PROP_DISPLAY_NAME,
  SINK_PROP_MATCHES,
  SINK_PROP_PRIORITY,
  SINK_PROP_STATE,
  SINK_PROP_PROTOCOL,
  SINK_PROP_MISSING_VIDEO_CODEC,
  SINK_PROP_MISSING_AUDIO_CODEC,
  SINK_PROP_MISSING_MUXER_CODEC,
  SINK_PROP_MISSING_FIREWALL_ZONE,
};

static void
fake_sink_iface_init (NdSinkIface *iface)
{
}

G_DEFINE_TYPE_WITH_CODE (FakeSink, fake_sink, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (ND_TYPE_SINK, fake_sink_iface_init))

static void
fake_sink_get_property (GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
  FakeSink *self = FAKE_SINK (object);

  switch (prop_id)
    {
    case SINK_PROP_UUID:
    case SINK_PROP_DISPLAY_NAME:
      g_value_set_string (value, self->ip);
      break;

    case SINK_PROP_MATCHES:
      {
        GPtrArray *res = g_ptr_array_new_with_free_func (g_free);

        g_ptr_array_add (res, g_strdup (self->ip));
        g_value_take_boxed (value, res);
        break;
      }

    case SINK_PROP_PRIORITY:
      g_value_set_int (value, self->priority);
      break;

    case SINK_PROP_STATE:
      g_value_set_enum (value, ND_SINK_STATE_DISCONNECTED);
      break;

    case SINK_PROP_PROTOCOL:
      g_value_set_enum (value, self->protocol);
      break;

    case SINK_PROP_MISSING_VIDEO_CODEC:
    case SINK_PROP_MISSING_AUDIO_CODEC:
    case SINK_PROP_MISSING_MUXER_CODEC:
      g_value_set_object (value, NULL);
      break;

    case SINK_PROP_MISSING_FIREWALL_ZONE:
      g_value_set_string (value, NULL);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
fake_sink_finalize (GObject *object)
{
  g_free (FAKE_SINK (object)->ip);
  G_OBJECT_CLASS (fake_sink_parent_class)->finalize (object);
}

static void
fake_sink_class_init (FakeSinkClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = fake_sink_get_property;
  object_class->finalize = fake_sink_finalize;

  g_object_class_override_property (object_class, SINK_PROP_UUID, "uuid");
  g_object_class_override_property (object_class, SINK_PROP_DISPLAY_NAME, "display-name");
  g_object_class_override_property (object_class, SINK_PROP_MATCHES, "matches");
  g_object_class_override_property (object_class, SINK_PROP_PRIORITY, "priority");
  g_object_class_override_property (object_class, SINK_PROP_STATE, "state");
  g_object_class_override_property (object_class, SINK_PROP_PROTOCOL, "protocol");
  g_object_class_override_property (object_class, SINK_PROP_MISSING_VIDEO_CODEC, "missing-video-codec");
  g_object_class_override_property (object_class, SINK_PROP_MISSING_AUDIO_CODEC, "missing-audio-codec");
  g_object_class_override_property (object_class, SINK_PROP_MISSING_MUXER_CODEC, "missing-muxer-codec");
  g_object_class_override_property (object_class, SINK_PROP_MISSING_FIREWALL_ZONE, "missing-firewall-zone");
}

static void
fake_sink_init (FakeSink *self)
{
}

static NdSink *
fake_sink_new (const gchar *ip, NdSinkProtocol protocol, gboolean manual)
{
  FakeSink *self = g_object_new (FAKE_TYPE_SINK, NULL);

  self->ip = g_strdup (ip);
  self->protocol = protocol;
  self->priority = 100;
  if (manual)
    g_object_set_data (G_OBJECT (self), ND_SINK_MANUAL_KEY, GINT_TO_POINTER (1));
  return ND_SINK (self);
}

/* ---- a provider whose sinks the test adds and removes ---- */

#define FAKE_TYPE_PROVIDER (fake_provider_get_type ())
G_DECLARE_FINAL_TYPE (FakeProvider, fake_provider, FAKE, PROVIDER, GObject)

struct _FakeProvider
{
  GObject    parent_instance;
  GPtrArray *sinks;
};

static GList *
fake_provider_get_sinks (NdProvider *provider)
{
  FakeProvider *self = FAKE_PROVIDER (provider);
  GList *res = NULL;

  for (guint i = 0; i < self->sinks->len; i++)
    res = g_list_prepend (res, g_ptr_array_index (self->sinks, i));
  return res;
}

static gboolean
fake_provider_remove (FakeProvider *self, NdSink *sink)
{
  g_autoptr(NdSink) ref = NULL;
  guint idx;

  if (!g_ptr_array_find (self->sinks, sink, &idx))
    return FALSE;
  ref = g_object_ref (sink);
  g_ptr_array_remove_index (self->sinks, idx);
  g_signal_emit_by_name (self, "sink-removed", sink);
  return TRUE;
}

static gboolean
fake_provider_remove_manual_sink (NdProvider *provider, NdSink *sink)
{
  if (!g_object_get_data (G_OBJECT (sink), ND_SINK_MANUAL_KEY))
    return FALSE;
  return fake_provider_remove (FAKE_PROVIDER (provider), sink);
}

static void
fake_provider_iface_init (NdProviderIface *iface)
{
  iface->get_sinks = fake_provider_get_sinks;
  iface->remove_manual_sink = fake_provider_remove_manual_sink;
}

G_DEFINE_TYPE_WITH_CODE (FakeProvider, fake_provider, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (ND_TYPE_PROVIDER, fake_provider_iface_init))

static void
fake_provider_get_property (GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
  g_value_set_boolean (value, TRUE);   /* "discover", the only property */
}

static void
fake_provider_set_property (GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec)
{
}

static void
fake_provider_finalize (GObject *object)
{
  g_ptr_array_unref (FAKE_PROVIDER (object)->sinks);
  G_OBJECT_CLASS (fake_provider_parent_class)->finalize (object);
}

static void
fake_provider_class_init (FakeProviderClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = fake_provider_get_property;
  object_class->set_property = fake_provider_set_property;
  object_class->finalize = fake_provider_finalize;
  g_object_class_override_property (object_class, 1, "discover");
}

static void
fake_provider_init (FakeProvider *self)
{
  self->sinks = g_ptr_array_new_with_free_func (g_object_unref);
}

static NdSink *
fake_provider_add (FakeProvider *self, NdSink *sink)
{
  g_ptr_array_add (self->sinks, sink);
  g_signal_emit_by_name (self, "sink-added", sink);
  return sink;
}

static guint
n_displays (NdMetaProvider *meta)
{
  g_autoptr(GList) sinks = nd_provider_get_sinks (ND_PROVIDER (meta));

  return g_list_length (sinks);
}

static void
test_orphaned_manual_dropped (void)
{
  g_autoptr(NdMetaProvider) meta = nd_meta_provider_new ();
  g_autoptr(FakeProvider) cast = g_object_new (FAKE_TYPE_PROVIDER, NULL);
  g_autoptr(FakeProvider) airplay = g_object_new (FAKE_TYPE_PROVIDER, NULL);
  NdSink *found;

  nd_meta_provider_add_provider (meta, ND_PROVIDER (cast));
  nd_meta_provider_add_provider (meta, ND_PROVIDER (airplay));

  found = fake_provider_add (cast, fake_sink_new ("10.0.0.5", ND_SINK_PROTOCOL_CC, FALSE));
  fake_provider_add (airplay, fake_sink_new ("10.0.0.5", ND_SINK_PROTOCOL_AIRPLAY, TRUE));
  g_assert_cmpuint (n_displays (meta), ==, 1);

  fake_provider_remove (cast, found);
  g_assert_cmpuint (airplay->sinks->len, ==, 0);
  g_assert_cmpuint (n_displays (meta), ==, 0);
}

static void
test_manual_kept_while_discovered (void)
{
  g_autoptr(NdMetaProvider) meta = nd_meta_provider_new ();
  g_autoptr(FakeProvider) cast = g_object_new (FAKE_TYPE_PROVIDER, NULL);
  g_autoptr(FakeProvider) mice = g_object_new (FAKE_TYPE_PROVIDER, NULL);
  g_autoptr(FakeProvider) airplay = g_object_new (FAKE_TYPE_PROVIDER, NULL);
  NdSink *found;

  nd_meta_provider_add_provider (meta, ND_PROVIDER (cast));
  nd_meta_provider_add_provider (meta, ND_PROVIDER (mice));
  nd_meta_provider_add_provider (meta, ND_PROVIDER (airplay));

  found = fake_provider_add (cast, fake_sink_new ("10.0.0.5", ND_SINK_PROTOCOL_CC, FALSE));
  fake_provider_add (mice, fake_sink_new ("10.0.0.5", ND_SINK_PROTOCOL_WFD_MICE, FALSE));
  fake_provider_add (airplay, fake_sink_new ("10.0.0.5", ND_SINK_PROTOCOL_AIRPLAY, TRUE));

  fake_provider_remove (cast, found);
  g_assert_cmpuint (airplay->sinks->len, ==, 1);
  g_assert_cmpuint (n_displays (meta), ==, 1);
}

/* Automatic never picks a remembered or forced protocol over a discovered one,
 * whatever their built-in priorities. */
static void
test_discovered_beats_manual (void)
{
  g_autoptr(NdMetaProvider) meta = nd_meta_provider_new ();
  g_autoptr(FakeProvider) cast = g_object_new (FAKE_TYPE_PROVIDER, NULL);
  g_autoptr(FakeProvider) airplay = g_object_new (FAKE_TYPE_PROVIDER, NULL);
  g_autoptr(GList) displays = NULL;
  NdSink *manual;
  NdSinkProtocol protocol = ND_SINK_PROTOCOL_META;

  nd_meta_provider_add_provider (meta, ND_PROVIDER (cast));
  nd_meta_provider_add_provider (meta, ND_PROVIDER (airplay));

  fake_provider_add (cast, fake_sink_new ("10.0.0.5", ND_SINK_PROTOCOL_CC, FALSE));
  manual = fake_sink_new ("10.0.0.5", ND_SINK_PROTOCOL_AIRPLAY, TRUE);
  FAKE_SINK (manual)->priority = 300;
  fake_provider_add (airplay, manual);

  displays = nd_provider_get_sinks (ND_PROVIDER (meta));
  g_assert_cmpuint (g_list_length (displays), ==, 1);
  g_object_get (displays->data, "protocol", &protocol, NULL);
  g_assert_cmpint (protocol, ==, ND_SINK_PROTOCOL_CC);

  /* An explicit preference still wins. */
  nd_meta_sink_set_preferred_protocol (displays->data, ND_SINK_PROTOCOL_AIRPLAY);
  g_object_get (displays->data, "protocol", &protocol, NULL);
  g_assert_cmpint (protocol, ==, ND_SINK_PROTOCOL_AIRPLAY);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/meta-provider/orphaned-manual-dropped", test_orphaned_manual_dropped);
  g_test_add_func ("/meta-provider/manual-kept-while-discovered", test_manual_kept_while_discovered);
  g_test_add_func ("/meta-provider/discovered-beats-manual", test_discovered_beats_manual);
  return g_test_run ();
}
