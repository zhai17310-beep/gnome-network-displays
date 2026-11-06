/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 Steve Sharpe
 * Actual plain-preview window, synthetic streaming sink. Backend construction
 * is stubbed: no radio, portal, capture, audio or receiver is opened. Runs on
 * a private session bus with private XDG directories; needs a display (e.g.
 * xvfb-run) and is skipped without one.
 */
#include <gst/gst.h>
#include <adwaita.h>
#include <glib/gstdio.h>
#include <libportal-gtk4/portal-gtk4.h>
#include "gnome-network-displays-config.h"
#include "nd-sink.h"
#include "nd-nm-device-registry.h"
#include "nd-pw-sink.h"
#ifdef HAVE_AVAHI
#include "nd-cc-provider.h"
#endif

typedef struct { GObject     parent;
                 NdSinkState state;
} FixtureStream;
typedef GObjectClass FixtureStreamClass;
static void
stream_iface_init (NdSinkIface *iface)
{
}
G_DEFINE_TYPE_WITH_CODE (FixtureStream, fixture_stream, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (ND_TYPE_SINK, stream_iface_init))
static void
stream_get (GObject *object, guint id, GValue *value, GParamSpec *spec)
{
  g_param_value_set_default (spec, value);
  if (g_str_equal (spec->name, "state"))
    g_value_set_enum (value, ((FixtureStream *) object)->state);
  else if (g_str_equal (spec->name, "protocol"))
    g_value_set_enum (value, ND_SINK_PROTOCOL_WFD_MICE);
}
static void
fixture_stream_class_init (FixtureStreamClass *klass)
{
  GObjectClass *object = G_OBJECT_CLASS (klass);

  object->get_property = stream_get;
  guint count;
  gpointer iface = g_type_default_interface_ref (ND_TYPE_SINK);
  GParamSpec **properties = g_object_interface_list_properties (iface, &count);
  for (guint i = 0; i < count; i++)
    g_object_class_override_property (object, i + 1, properties[i]->name);
  g_free (properties);
  g_type_default_interface_unref (iface);
}
static void
fixture_stream_init (FixtureStream *self)
{
}
static GObject *observed_provider;
static guint mode, start_calls;
static gboolean
discovery (void)
{
  gboolean value;

  g_object_get (observed_provider, "discover", &value, NULL);
  return value;
}
static NdSink *
fixture_start (NdSink *sink)
{
  start_calls++;
  g_assert_false (discovery ());
  if (mode == 2)
    return NULL;
  FixtureStream *stream = g_object_new (fixture_stream_get_type (), NULL);
  stream->state = mode == 1 ? ND_SINK_STATE_ERROR : ND_SINK_STATE_WAIT_SOCKET;
  return ND_SINK (stream);
}
static void
fixture_stop (NdSink *sink)
{
  ((FixtureStream *) sink)->state = ND_SINK_STATE_DISCONNECTED;
  g_object_notify (G_OBJECT (sink), "state");
}

typedef struct { GObject parent;
} FixtureRegistry;
typedef GObjectClass FixtureRegistryClass;
G_DEFINE_TYPE (FixtureRegistry, fixture_registry, G_TYPE_OBJECT)
static void
registry_get (GObject *o, guint id, GValue *v, GParamSpec *s)
{
  g_value_set_boolean (v, FALSE);
}
static void
fixture_registry_class_init (FixtureRegistryClass *klass)
{
  klass->get_property = registry_get;
  g_object_class_install_property (klass, 1, g_param_spec_boolean ("has-adapters", "Adapters", "Adapters", FALSE, G_PARAM_READABLE));
  g_object_class_install_property (klass, 2, g_param_spec_boolean ("wfd-p2p-discovering", "Discovery", "Discovery", FALSE, G_PARAM_READABLE));
}
static void
fixture_registry_init (FixtureRegistry *self)
{
}
static void
no_protocol (NdNMDeviceRegistry *registry, gboolean enabled)
{
  g_assert_false (enabled);
}
static void
no_audio (GAsyncInitable *object, gint priority, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_object_unref (object);
}
#define nd_sink_start_stream fixture_start
#define nd_sink_stop_stream fixture_stop
#define nd_nm_device_registry_new(meta) ((NdNMDeviceRegistry *) g_object_new (fixture_registry_get_type (), NULL))
#define nd_nm_device_registry_set_wfd_p2p_enabled no_protocol
#define nd_nm_device_registry_set_wfd_mice_enabled no_protocol
#define nd_nm_device_registry_set_cc_enabled no_protocol
#define ga_client_new(flags) ((GaClient *) g_object_new (G_TYPE_OBJECT, NULL))
#define ga_client_start(client, error) TRUE
#define nd_pw_sink_unload(sink) ((void) 0)
#define nd_pw_sink_new(name, profile) ((NdPwSink *) g_object_new (G_TYPE_OBJECT, NULL))
#undef G_ASYNC_INITABLE
#define G_ASYNC_INITABLE(object) ((GAsyncInitable *) (object))
#define g_async_initable_init_async no_audio
#define xdp_portal_initable_new(error) ((XdpPortal *) g_object_new (G_TYPE_OBJECT, NULL))
#define xdp_portal_create_screencast_session(...) ((void) nd_screencast_init_cb)
#define xdp_session_close(session) ((void) 0)
#include "../src/app/nd-window.c"

static void
test_discovery_paused_for_start (void)
{
  g_setenv ("NETWORK_DISPLAYS_DUMMY", "1", TRUE);
  g_autofree gchar *directory = g_build_filename (g_get_user_config_dir (), "gnome-network-displays", NULL);
  g_mkdir_with_parents (directory, 0700);
  g_autofree gchar *file = g_build_filename (directory, "config.ini", NULL);
  g_assert_true (g_file_set_contents (file, "[Protocols]\nWfdP2pEnabled=false\nWfdMiceEnabled=false\nCcEnabled=false\nApEnabled=false\n", -1, NULL));
  g_autoptr(AdwApplication) app = adw_application_new ("org.gnome.NetworkDisplays.DiscoveryFixture", G_APPLICATION_NON_UNIQUE);
  g_assert_true (g_application_register (G_APPLICATION (app), NULL, NULL));
  NdWindow *window = g_object_new (ND_TYPE_WINDOW, "application", app, NULL);
  observed_provider = G_OBJECT (window->meta_provider);
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init (&iter, window->sink_entries);
  g_assert_true (g_hash_table_iter_next (&iter, NULL, &value));
  NdSinkEntry *entry = value;
  g_assert_true (discovery ());
  /* A pending portal selection never invoked a sink and keeps discovery. */
  window_start_stream (window, entry);
  g_assert_true (discovery ());
  g_assert_cmpuint (start_calls, ==, 0);
  window->session = (XdpSession *) g_object_new (G_TYPE_OBJECT, NULL);
  window_start_stream (window, entry);
  g_assert_false (discovery ());
  g_assert_cmpuint (start_calls, ==, 1);
  fixture_stop (entry->stream_sink);
  g_assert_true (discovery ());
  g_assert_null (window->streaming_entry);
  for (mode = 1; mode <= 2; mode++)
    {
      window_start_stream (window, entry);
      g_assert_true (discovery ());
      g_assert_null (window->streaming_entry);
      g_assert_null (entry->stream_sink);
    }
  gtk_window_destroy (GTK_WINDOW (window));
  while (g_main_context_iteration (NULL, FALSE))
    ;
}

int
main (int argc, char **argv)
{
  g_autofree gchar *dbus_daemon = g_find_program_in_path ("dbus-daemon");
  g_autofree gchar *display = g_strdup (g_getenv ("DISPLAY"));

  g_autoptr(GStrvBuilder) schema_dirs = g_strv_builder_new ();
  g_auto(GStrv) schema_path = NULL;
  g_autoptr(GTestDBus) bus = NULL;
  int ret;

  /* libadwaita looks up the desktop's GSettings schemas, which isolating the
   * data dirs would hide. */
  for (const gchar * const *dir = g_get_system_data_dirs (); *dir; dir++)
    g_strv_builder_take (schema_dirs, g_build_filename (*dir, "glib-2.0", "schemas", NULL));
  schema_path = g_strv_builder_end (schema_dirs);
  {
    g_autofree gchar *joined = g_strjoinv (G_SEARCHPATH_SEPARATOR_S, schema_path);

    g_setenv ("GSETTINGS_SCHEMA_DIR", joined, TRUE);
  }

  g_test_init (&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);
  if (!dbus_daemon)
    {
      g_printerr ("SKIP: dbus-daemon not found\n");
      return 77;
    }

  g_setenv ("GSETTINGS_BACKEND", "memory", TRUE);
  g_setenv ("GTK_A11Y", "none", TRUE);

  /* Before anything connects to the session bus. It unsets DISPLAY. */
  bus = g_test_dbus_new (G_TEST_DBUS_NONE);
  g_test_dbus_up (bus);
  if (display)
    g_setenv ("DISPLAY", display, TRUE);

  if (!gtk_init_check ())
    {
      g_printerr ("SKIP: no display\n");
      g_test_dbus_down (bus);
      return 77;
    }

  g_log_set_always_fatal (G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL);
  gst_init (&argc, &argv);
  adw_init ();

  g_test_add_func ("/discovery/window-paused-for-start", test_discovery_paused_for_start);
  ret = g_test_run ();

  /* GTK and libadwaita keep the session bus connection, and _down() waits for
   * it, as does disposing the object: only stop the daemon. */
  g_test_dbus_stop (bus);
  g_steal_pointer (&bus);
  return ret;
}
