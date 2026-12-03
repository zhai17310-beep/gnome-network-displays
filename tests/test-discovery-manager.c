/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 Steve Sharpe
 * Real Manager/LiveProvider/LiveSink over a private bus. Only the radio
 * registry calls and systemd service are fixtures; no host bus or media runs.
 */
#include <gst/gst.h>
#include <glib/gstdio.h>
#include "gnome-network-displays-config.h"
#include "daemon/nd-manager.h"
#include "nd-dummy-provider.h"

static GMutex radio_mutex;
static gboolean radio;
static guint starts, stops, unsafe_starts, radio_true_count, unit_serial;
static void
radio_set (NdNMDeviceRegistry *registry, gboolean value)
{
  g_mutex_lock (&radio_mutex);
  radio = value;
  if (value)
    radio_true_count++;
  g_mutex_unlock (&radio_mutex);
}
static void
enabled_set (NdNMDeviceRegistry *registry, gboolean value)
{
}
static gboolean
fake_registry_has_adapters (NdNMDeviceRegistry *registry)
{
  return TRUE;
}
#define nd_nm_device_registry_set_wfd_p2p_discover radio_set
#define nd_nm_device_registry_set_wfd_p2p_enabled enabled_set
#define nd_nm_device_registry_set_wfd_mice_enabled enabled_set
#define nd_nm_device_registry_set_cc_enabled enabled_set
#define nd_nm_device_registry_has_adapters fake_registry_has_adapters
#include "../src/daemon/nd-manager.c"
#undef nd_nm_device_registry_set_wfd_p2p_discover
#undef nd_nm_device_registry_set_wfd_p2p_enabled
#undef nd_nm_device_registry_set_wfd_mice_enabled
#undef nd_nm_device_registry_set_cc_enabled
#undef nd_nm_device_registry_has_adapters

typedef struct
{
  gchar    *name;
  gchar    *path;
  gchar    *active;
  guint     job;                     /* queued job id, 0 = none */
  GVariant *environment;
  guint     registration[2];
} Unit;
typedef struct
{
  GMainContext          *context;
  GMainLoop             *loop;
  GDBusConnection       *connection;
  GDBusNodeInfo         *info;
  GHashTable            *units;
  GMutex                 mutex;
  GCond                  ready;
  gboolean               initialized, fail_start, fail_get, delay_start, fail_environment, queue_start;
  guint                  list_failures_remaining, list_failures_seen;
  GDBusMethodInvocation *delayed;
  gchar                 *delayed_name;
  GVariant              *delayed_environment;
  gchar                 *address;
} Service;
static Service service;
static GDBusConnection *client_bus;
static void
pump (guint ms)
{
  gint64 end = g_get_monotonic_time () + ms * 1000;

  do
    {
      while (g_main_context_iteration (NULL, FALSE))
        ;
      g_usleep (1000);
    }
  while (g_get_monotonic_time () < end);
}
static gboolean
radio_value (void)
{
  gboolean value;

  g_mutex_lock (&radio_mutex);
  value = radio;
  g_mutex_unlock (&radio_mutex);
  return value;
}
static void
wait_radio (gboolean value)
{
  gint64 end = g_get_monotonic_time () + 3000000;

  while (radio_value () != value && g_get_monotonic_time () < end)
    pump (2);
  g_assert_cmpint (radio_value (), ==, value);
}
static void
unit_free (Unit *u)
{
  for (guint i = 0; i < 2; i++)
    if (u->registration[i])
      g_dbus_connection_unregister_object (service.connection, u->registration[i]);
  g_free (u->name);
  g_free (u->path);
  g_free (u->active);
  g_variant_unref (u->environment);
  g_free (u);
}
static GVariant *
unit_property (GDBusConnection *c, const gchar *sender,
               const gchar *path, const gchar *iface, const gchar *property, GError **error, gpointer data)
{
  Unit *u = data;
  GVariant *v = NULL;

  g_mutex_lock (&service.mutex);
  if (g_str_equal (property, "ActiveState"))
    v = g_variant_new_string (u->active);
  else if (g_str_equal (property, "Job"))
    v = g_variant_new ("(uo)", u->job, u->job ? "/org/freedesktop/systemd1/job/7" : "/");
  else if (g_str_equal (property, "Environment"))
    {
      if (service.fail_environment)
        {
          service.fail_environment = FALSE;
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "fixture metadata temporarily unavailable");
        }
      else
        v = g_variant_ref (u->environment);
    }
  g_mutex_unlock (&service.mutex);
  return v;
}
static const GDBusInterfaceVTable unit_vtable = { .get_property = unit_property };
static Unit *
unit_add (const gchar *name, GVariant *environment)
{
  Unit *u = g_new0 (Unit, 1);

  u->name = g_strdup (name);
  u->path = g_strdup_printf ("/org/freedesktop/systemd1/unit/u%u", ++unit_serial);
  u->active = g_strdup ("active");
  u->environment = g_variant_ref (environment);
  GError *error = NULL;
  for(guint i = 0; i < 2; i++)
    {
      u->registration[i] = g_dbus_connection_register_object (service.connection, u->path,
                                                              service.info->interfaces[i + 1], &unit_vtable, u, NULL, &error);
      g_assert_no_error (error);
    }
  g_hash_table_insert (service.units, g_strdup (name), u);
  return u;
}
static void
method (GDBusConnection *c, const gchar *sender, const gchar *path,
        const gchar *iface, const gchar *name, GVariant *parameters, GDBusMethodInvocation *call, gpointer data)
{
  g_mutex_lock (&service.mutex);
  if(g_str_equal (name, "Subscribe"))
    g_dbus_method_invocation_return_value (call, NULL);
  else if(g_str_equal (name, "ListUnitsByPatterns"))
    {
      if (service.list_failures_remaining)
        {
          service.list_failures_remaining--;
          service.list_failures_seen++;
          g_dbus_method_invocation_return_dbus_error (call, "org.freedesktop.systemd1.Failed", "fixture inventory temporarily unavailable");
          g_mutex_unlock (&service.mutex);
          return;
        }

      GVariantBuilder b;
      g_variant_builder_init (&b, G_VARIANT_TYPE ("a(ssssssouso)"));
      GHashTableIter it;
      gpointer v;
      g_hash_table_iter_init (&it, service.units);
      while(g_hash_table_iter_next (&it, NULL, &v))
        {
          Unit *u = v;
          g_variant_builder_add (&b, "(ssssssouso)", u->name, "fixture", "loaded", u->active,
                                 "running", "", u->path, u->job, u->job ? "start" : "",
                                 u->job ? "/org/freedesktop/systemd1/job/7" : "/");
        }
      g_dbus_method_invocation_return_value (call, g_variant_new ("(@a(ssssssouso))", g_variant_builder_end (&b)));
    }
  else if(g_str_equal (name, "StartTransientUnit"))
    {
      const gchar *unit, *mode;
      GVariant *properties, *aux;
      g_variant_get (parameters, "(&s&s@a(sv)@a(sa(sv)))", &unit, &mode, &properties, &aux);
      g_mutex_lock (&radio_mutex);
      starts++;
      if(radio)
        unsafe_starts++;
      g_mutex_unlock (&radio_mutex);
      GVariant *environment = NULL;
      GVariantIter it;
      const gchar *key;
      GVariant *v;
      g_variant_iter_init (&it, properties);
      while(g_variant_iter_next (&it, "(&sv)", &key, &v))
        {
          if(g_str_equal (key, "Environment"))
            environment = g_variant_ref (v);
          g_variant_unref (v);
        }
      if(!environment)
        environment = g_variant_ref_sink (g_variant_new_strv (NULL, 0));
      if(service.fail_start)
        {
          service.fail_start = FALSE;
          g_dbus_method_invocation_return_dbus_error (call, "org.freedesktop.systemd1.Failed", "fixture rejected start");
        }
      else if(service.delay_start)
        {
          service.delay_start = FALSE;
          service.delayed = g_object_ref (call);
          service.delayed_name = g_strdup (unit);
          service.delayed_environment = g_variant_ref (environment);
        }
      else
        {
          Unit *u = unit_add (unit, environment);
          if (service.queue_start)
            {
              /* The start job waits in the queue: systemd reports the unit
               * "inactive" with that job until it runs. */
              service.queue_start = FALSE;
              g_free (u->active);
              u->active = g_strdup ("inactive");
              u->job = 7;
            }
          g_dbus_method_invocation_return_value (call, g_variant_new ("(o)", "/org/freedesktop/systemd1/job/1"));
        }
      g_variant_unref (environment);
      g_variant_unref (properties);
      g_variant_unref (aux);
    }
  else if(g_str_equal (name, "GetUnit"))
    {
      const gchar *unit;
      g_variant_get (parameters, "(&s)", &unit);
      Unit *u = g_hash_table_lookup (service.units, unit);
      if(service.fail_get)
        {
          service.fail_get = FALSE;
          g_dbus_method_invocation_return_dbus_error (call, "org.freedesktop.systemd1.Failed", "fixture cannot inspect unit");
        }
      else if(u)
        g_dbus_method_invocation_return_value (call, g_variant_new ("(o)", u->path));
      else
        g_dbus_method_invocation_return_dbus_error (call, "org.freedesktop.systemd1.NoSuchUnit", "fixture unit absent");
    }
  else if(g_str_equal (name, "StopUnit"))
    {
      stops++;
      g_dbus_method_invocation_return_value (call, g_variant_new ("(o)", "/org/freedesktop/systemd1/job/2"));
    }
  else
    g_assert_not_reached ();
  g_mutex_unlock (&service.mutex);
}
static const GDBusInterfaceVTable methods = {.method_call = method};
static gpointer
service_thread (gpointer unused)
{
  service.context = g_main_context_new ();
  g_main_context_push_thread_default (service.context);
  service.loop = g_main_loop_new (service.context, FALSE);
  GError *error = NULL;
  service.connection = g_dbus_connection_new_for_address_sync (service.address,
                                                               G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &error);
  g_assert_no_error (error);
  const gchar *xml = "<node><interface name='org.freedesktop.systemd1.Manager'>"
                     "<method name='Subscribe'/><method name='ListUnitsByPatterns'><arg type='as' direction='in'/><arg type='as' direction='in'/><arg type='a(ssssssouso)' direction='out'/></method>"
                     "<method name='StartTransientUnit'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='a(sv)' direction='in'/><arg type='a(sa(sv))' direction='in'/><arg type='o' direction='out'/></method>"
                     "<method name='GetUnit'><arg type='s' direction='in'/><arg type='o' direction='out'/></method>"
                     "<method name='StopUnit'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='o' direction='out'/></method>"
                     "<signal name='UnitRemoved'><arg type='s'/><arg type='o'/></signal></interface>"
                     "<interface name='org.freedesktop.systemd1.Unit'><property name='ActiveState' type='s' access='read'/>"
                     "<property name='Job' type='(uo)' access='read'/></interface>"
                     "<interface name='org.freedesktop.systemd1.Service'><property name='Environment' type='as' access='read'/></interface></node>";
  service.info = g_dbus_node_info_new_for_xml (xml, &error);
  g_assert_no_error (error);
  guint registration = g_dbus_connection_register_object (service.connection, "/org/freedesktop/systemd1",
                                                          service.info->interfaces[0], &methods, NULL, NULL, &error);
  g_assert_no_error (error);
  GVariant *reply = g_dbus_connection_call_sync (service.connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                                 "org.freedesktop.DBus", "RequestName", g_variant_new ("(su)", "org.freedesktop.systemd1", 0u), NULL, 0, -1, NULL, &error);
  g_assert_no_error (error);
  g_variant_unref (reply);
  g_mutex_lock (&service.mutex);
  service.initialized = TRUE;
  g_cond_signal (&service.ready);
  g_mutex_unlock (&service.mutex);
  g_main_loop_run (service.loop);
  g_hash_table_remove_all (service.units);
  g_dbus_connection_unregister_object (service.connection, registration);
  g_dbus_connection_close_sync (service.connection, NULL, NULL);
  g_object_unref (service.connection);
  g_dbus_node_info_unref (service.info);
  g_main_loop_unref (service.loop);
  g_main_context_pop_thread_default (service.context);
  g_main_context_unref (service.context);
  return NULL;
}
static void
remove_unit (const gchar *name)
{
  g_mutex_lock (&service.mutex);
  Unit *u = g_hash_table_lookup (service.units, name);
  g_assert_nonnull (u);
  g_dbus_connection_emit_signal (service.connection, NULL, "/org/freedesktop/systemd1",
                                 "org.freedesktop.systemd1.Manager", "UnitRemoved", g_variant_new ("(so)", name, u->path), NULL);
  g_hash_table_remove (service.units, name);
  g_mutex_unlock (&service.mutex);
  pump (80);
}
typedef struct
{
  const gchar *name;
  const gchar *active;
  guint        job;
  gboolean     removed_only;
  gint         done;
} UnitChange;

static gboolean
change_unit_cb (gpointer data)
{
  UnitChange *change = data;

  g_mutex_lock (&service.mutex);
  Unit *u = g_hash_table_lookup (service.units, change->name);
  g_assert_nonnull (u);
  if (change->removed_only)
    {
      /* What systemd sends for every unit on a daemon-reload, which then
       * loads the unit again. */
      g_dbus_connection_emit_signal (service.connection, NULL, "/org/freedesktop/systemd1",
                                     "org.freedesktop.systemd1.Manager", "UnitRemoved",
                                     g_variant_new ("(so)", u->name, u->path), NULL);
    }
  else
    {
      GVariantBuilder changed;
      const gchar *none[] = { NULL };

      g_free (u->active);
      u->active = g_strdup (change->active);
      u->job = change->job;
      g_variant_builder_init (&changed, G_VARIANT_TYPE_VARDICT);
      g_variant_builder_add (&changed, "{sv}", "ActiveState", g_variant_new_string (u->active));
      g_variant_builder_add (&changed, "{sv}", "Job",
                             g_variant_new ("(uo)", u->job, u->job ? "/org/freedesktop/systemd1/job/7" : "/"));
      g_dbus_connection_emit_signal (service.connection, NULL, u->path,
                                     "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                     g_variant_new ("(sa{sv}^as)", "org.freedesktop.systemd1.Unit",
                                                    &changed, none),
                                     NULL);
    }
  g_mutex_unlock (&service.mutex);
  g_atomic_int_set (&change->done, TRUE);
  return G_SOURCE_REMOVE;
}

static void
change_unit (const gchar *name, const gchar *active, guint job, gboolean removed_only)
{
  UnitChange change = { name, active, job, removed_only, FALSE };

  g_main_context_invoke (service.context, change_unit_cb, &change);
  while (!g_atomic_int_get (&change.done))
    pump (2);
  pump (80);
}

static gboolean
finish_delayed_cb (gpointer unused)
{
  g_mutex_lock (&service.mutex);
  g_assert_nonnull (service.delayed);
  unit_add (service.delayed_name, service.delayed_environment);
  g_dbus_method_invocation_return_value (service.delayed, g_variant_new ("(o)", "/org/freedesktop/systemd1/job/1"));
  g_clear_object (&service.delayed);
  g_clear_pointer (&service.delayed_name, g_free);
  g_clear_pointer (&service.delayed_environment, g_variant_unref);
  g_mutex_unlock (&service.mutex);
  return G_SOURCE_REMOVE;
}
static void
finish_delayed (void)
{
  g_main_context_invoke (service.context, finish_delayed_cb, NULL);
  pump (160);
}
typedef struct
{
  const gchar *source;
  const gchar *name;
  gint         done;
} Clone;

static gboolean
clone_unit_cb (gpointer data)
{
  Clone *clone = data;

  g_mutex_lock (&service.mutex);
  Unit *source = g_hash_table_lookup (service.units, clone->source);
  g_assert_nonnull (source);
  unit_add (clone->name, source->environment);
  g_mutex_unlock (&service.mutex);
  g_atomic_int_set (&clone->done, TRUE);
  return G_SOURCE_REMOVE;
}

static void
clone_unit (const gchar *source, const gchar *name)
{
  Clone clone = { source, name, FALSE };

  g_main_context_invoke (service.context, clone_unit_cb, &clone);
  while (!g_atomic_int_get (&clone.done))
    pump (2);
}

typedef struct
{
  gboolean  done;
  GVariant *reply;
  GError   *error;
} Result;
static void
call_done (GObject *source, GAsyncResult *res, gpointer data)
{
  Result *r = data;

  r->reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), res, &r->error);
  r->done = TRUE;
}
static GVariant *
call_manager (NdManager *m, const gchar *method, GVariant *args, gboolean success)
{
  Result r = {0};

  g_dbus_connection_call (client_bus, "org.gnome.NetworkDisplays.Manager",
                          "/org/gnome/NetworkDisplays/Manager", "org.gnome.NetworkDisplays.Manager", method, args, NULL, 0, 2000, NULL, call_done, &r);
  gint64 end = g_get_monotonic_time () + 3000000;
  while(!r.done && g_get_monotonic_time () < end)
    pump (2);
  g_assert_true (r.done);
  if(success)
    g_assert_no_error (r.error);
  else
    g_assert_nonnull (r.error);
  g_clear_error (&r.error);
  return r.reply;
}
static gchar *
start (NdManager *m, const gchar *uuid, gboolean success)
{
  GVariant *v = call_manager (m, "StartStream", g_variant_new ("(suud)", uuid, 0u, 0u, 0.0), success);
  gchar *unit = NULL;

  if(v)
    {
      g_variant_get (v, "(s)", &unit);
      g_variant_unref (v);
    }
  pump (120);
  return unit;
}
static void
set_property (NdManager *m, const gchar *property, gboolean value)
{
  Result r = {0};

  g_dbus_connection_call (client_bus, "org.gnome.NetworkDisplays.Manager",
                          "/org/gnome/NetworkDisplays/Manager", "org.freedesktop.DBus.Properties", "Set",
                          g_variant_new ("(ssv)", "org.gnome.NetworkDisplays.Manager", property, g_variant_new_boolean (value)), NULL, 0, 2000, NULL, call_done, &r);
  while(!r.done)
    pump (2);
  g_assert_no_error (r.error);
  g_variant_unref (r.reply);
  pump (30);
}
static void
set_request (NdManager *m, gboolean value)
{
  g_autoptr(GVariant) r = call_manager (m, "RequestDiscovery", g_variant_new ("(b)", value), TRUE);

  pump (30);
}

static GDBusConnection *
connect_client (void)
{
  g_autoptr(GError) error = NULL;
  GDBusConnection *connection =
    g_dbus_connection_new_for_address_sync (service.address,
                                            G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                            G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
                                            NULL, NULL, &error);

  g_assert_no_error (error);
  return connection;
}
/* The display (meta sink) that holds a live sink, if any. */
static gchar *
streaming_display_uuid (NdMetaProvider *meta)
{
  g_autoptr(GList) displays = nd_provider_get_sinks (ND_PROVIDER (meta));

  for (GList *l = displays; l; l = l->next)
    {
      GPtrArray *children = NULL;
      gchar *uuid = NULL;

      g_object_get (l->data, "sinks", &children, NULL);
      for (guint i = 0; children && i < children->len; i++)
        if (ND_IS_LIVE_SINK (g_ptr_array_index (children, i)))
          g_object_get (l->data, "uuid", &uuid, NULL);
      g_clear_pointer (&children, g_ptr_array_unref);
      if (uuid)
        return uuid;
    }

  return NULL;
}

static void
test_manager_discovery (void)
{
  g_setenv ("DBUS_SYSTEM_BUS_ADDRESS", "unix:path=/no-host-system-bus", TRUE);
  g_autoptr(GTestDBus) bus = g_test_dbus_new (G_TEST_DBUS_NONE);
  g_test_dbus_up (bus);
  service.address = g_strdup (g_test_dbus_get_bus_address (bus));
  service.units = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) unit_free);
  GThread *thread = g_thread_new ("fixture-systemd", service_thread, NULL);
  g_mutex_lock (&service.mutex);
  while(!service.initialized)
    g_cond_wait (&service.ready, &service.mutex);
  g_mutex_unlock (&service.mutex);
  GError *client_error = NULL;
  client_bus = g_dbus_connection_new_for_address_sync (service.address,
                                                       G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &client_error);
  g_assert_no_error (client_error);
  g_autoptr(NdMetaProvider) meta = nd_meta_provider_new ();
  g_autoptr(NdLiveProvider) live = nd_live_provider_new ();
  g_autoptr(NdDummyProvider) dummy = nd_dummy_provider_new ();
  nd_meta_provider_add_provider (meta, ND_PROVIDER (live));
  nd_meta_provider_add_provider (meta, ND_PROVIDER (dummy));
  g_autoptr(GObject) registry = g_object_new (G_TYPE_OBJECT, NULL);
  NdManager *m = nd_manager_new (ND_PROVIDER (meta));
  nd_manager_set_live_provider (m, live);
  nd_manager_set_meta_provider (m, meta);
  nd_manager_set_nm_device_registry (m, (NdNMDeviceRegistry *) registry);
  pump (300);
  g_assert_nonnull (m->manager_proxy);
  g_assert_nonnull (m->systemd_proxy);
  g_assert_true (nd_live_provider_is_ready (live));
  set_request (m, TRUE);
  wait_radio (TRUE);
  g_autoptr(GList) sinks = nd_provider_get_sinks (ND_PROVIDER (meta));
  gchar *a = NULL, *b = NULL;
  g_object_get (sinks->data, "uuid", &a, NULL);
  g_object_get (sinks->next->data, "uuid", &b, NULL);
  g_autofree gchar *unknown = start (m, "unknown-fixture", FALSE);
  g_assert_null (unknown);
  wait_radio (TRUE);
  gchar *ua = start (m, a, TRUE);
  wait_radio (FALSE);
  g_assert_cmpuint (unsafe_starts, ==, 0);
  guint previous_true = radio_true_count;
  set_request (m, FALSE);
  set_request (m, TRUE);
  set_request (m, FALSE);
  set_request (m, TRUE);
  wait_radio (FALSE);
  GDBusConnection *first_client = client_bus;
  client_bus = g_dbus_connection_new_for_address_sync (service.address,
                                                       G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &client_error);
  g_assert_no_error (client_error);
  set_request (m, TRUE);
  wait_radio (FALSE);
  g_dbus_connection_close_sync (client_bus, NULL, NULL);
  g_object_unref (client_bus);
  client_bus = first_client;
  g_test_message ("Connecting/active unit stays inhibited through focus changes and a second client");
  set_property (m, "WfdP2pEnabled", FALSE);
  set_property (m, "WfdP2pEnabled", TRUE);
  g_assert_true (m->discovering);
  wait_radio (FALSE);
  g_autoptr(NdDummyProvider) hotplug = nd_dummy_provider_new ();
  nd_meta_provider_add_provider (meta, ND_PROVIDER (hotplug));
  gboolean hotplug_discover = TRUE;
  g_object_get (hotplug, "discover", &hotplug_discover, NULL);
  g_assert_false (hotplug_discover);
  nd_meta_provider_remove_provider (meta, ND_PROVIDER (hotplug));
  g_autofree gchar *duplicate = start (m, a, FALSE);
  g_assert_cmpuint (starts, ==, 1);
  gchar *ub = start (m, b, TRUE);
  wait_radio (FALSE);
  GVariant *r = call_manager (m, "StopStream", g_variant_new ("(s)", ua), TRUE);
  g_variant_unref (r);
  pump (80);
  g_assert_cmpuint (stops, ==, 1);
  wait_radio (FALSE);
  /* The stopped stream is no longer listed, but its unit still holds the radio. */
  g_autoptr(GList) tracked = nd_provider_get_sinks (ND_PROVIDER (live));
  g_assert_cmpuint (g_list_length (tracked), ==, 1);
  g_assert_true (nd_live_provider_is_busy (live));
  remove_unit (ua);
  wait_radio (FALSE);
  g_assert_cmpuint (radio_true_count, ==, previous_true);
  remove_unit (ub);
  wait_radio (TRUE);
  g_free (ua);
  g_free (ub);
  /* Failed creation is released only after GetUnit proves absence. */
  service.fail_start = TRUE;
  ua = start (m, a, TRUE);
  pump (100);
  wait_radio (TRUE);
  g_free (ua);
  /* A pending RPC cannot be killed by a snapshot in which it is not listed. */
  service.delay_start = TRUE;
  ua = start (m, a, TRUE);
  wait_radio (FALSE);
  nd_live_provider_refresh (live);
  pump (30);
  wait_radio (FALSE);
  guint before_stop = stops;
  r = call_manager (m, "StopStream", g_variant_new ("(s)", ua), TRUE);
  g_variant_unref (r);
  pump (40);
  wait_radio (FALSE);
  /* Lost systemd ownership is inventory-unknown, not an empty stream list. */
  GVariant *name_reply = g_dbus_connection_call_sync (service.connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                                      "org.freedesktop.DBus", "ReleaseName", g_variant_new ("(s)", "org.freedesktop.systemd1"), NULL, 0, 1000, NULL, NULL);
  g_variant_unref (name_reply);
  pump (100);
  g_assert_false (nd_live_provider_is_ready (live));
  wait_radio (FALSE);
  name_reply = g_dbus_connection_call_sync (service.connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                            "org.freedesktop.DBus", "RequestName", g_variant_new ("(su)", "org.freedesktop.systemd1", 0u), NULL, 0, 1000, NULL, NULL);
  g_variant_unref (name_reply);
  pump (120);
  wait_radio (FALSE);
  finish_delayed ();
  wait_radio (FALSE);
  g_assert_cmpuint (stops, ==, before_stop + 2);
  remove_unit (ua);
  wait_radio (TRUE);
  g_free (ua);
  g_test_message ("Pending start survives empty inventory and systemd owner cycle; cancellation is retried after start reply");
  /* GetUnit failure does not mean the newly created unit is absent. */
  service.fail_get = TRUE;
  ua = start (m, a, TRUE);
  wait_radio (FALSE);
  pump (80);
  wait_radio (FALSE);
  nd_live_provider_refresh (live);
  wait_radio (FALSE);
  remove_unit (ua);
  wait_radio (TRUE);
  g_free (ua);
  /* A new manager/client reattaches to an existing unit before requesting. */
  ua = start (m, a, TRUE);
  wait_radio (FALSE);
  const gchar *clone_name = "network-displays-stream-aaaaaaaa-12345.service";
  clone_unit (ua, clone_name);
  service.fail_environment = TRUE;
  nd_live_provider_refresh (live);
  g_assert_false (nd_live_provider_is_ready (live));
  wait_radio (FALSE);
  pump (3200); /* Bounded two-second inventory retry, including timer granularity. */
  g_assert_true (nd_live_provider_is_ready (live));
  g_autoptr(GList) duplicates = nd_provider_get_sinks (ND_PROVIDER (live));
  g_assert_cmpuint (g_list_length (duplicates), ==, 2);
  /* Four consecutive inventory failures exhausted the former three retries.
   * The systemd owner stays unchanged and both units must remain protected. */
  g_autofree gchar *same_owner = g_dbus_proxy_get_name_owner (G_DBUS_PROXY (m->systemd_proxy));
  service.list_failures_remaining = 4;
  nd_live_provider_refresh (live);
  gint64 inventory_deadline = g_get_monotonic_time () + 20000000;
  while (!nd_live_provider_is_ready (live) && g_get_monotonic_time () < inventory_deadline)
    {
      wait_radio (FALSE);
      pump (20);
    }
  g_assert_true (nd_live_provider_is_ready (live));
  g_assert_cmpuint (service.list_failures_seen, ==, 4);
  g_autofree gchar *recovered_owner = g_dbus_proxy_get_name_owner (G_DBUS_PROXY (m->systemd_proxy));
  g_assert_cmpstr (same_owner, ==, recovered_owner);
  wait_radio (FALSE);
  g_test_message ("Same-owner inventory recovered after four consecutive failures without early radio discovery");
  gpointer old_manager = m;
  g_object_add_weak_pointer (G_OBJECT (m), &old_manager);
  g_object_unref (m);
  g_assert_null (old_manager);
  pump (30);
  m = nd_manager_new (ND_PROVIDER (meta));
  nd_manager_set_live_provider (m, live);
  nd_manager_set_meta_provider (m, meta);
  nd_manager_set_nm_device_registry (m, (NdNMDeviceRegistry *) registry);
  pump (200);
  set_request (m, TRUE);
  wait_radio (FALSE);
  remove_unit (ua);
  wait_radio (FALSE); /* The other unit with the same display UUID survives. */
  remove_unit (clone_name);
  wait_radio (TRUE);
  g_free (ua);
  g_test_message ("Inventory retry recovered; same-display units retained independently across manager restart");

  /* A unit whose start job is still queued reads "inactive" but is about to
   * run: it keeps discovery off. */
  service.queue_start = TRUE;
  ua = start (m, a, TRUE);
  pump (300);
  g_assert_true (nd_live_provider_is_busy (live));
  wait_radio (FALSE);
  nd_live_provider_refresh (live);
  g_assert_true (nd_live_provider_is_busy (live));
  change_unit (ua, "active", 0, FALSE);
  wait_radio (FALSE);
  remove_unit (ua);
  wait_radio (TRUE);
  g_free (ua);
  g_test_message ("A queued start keeps discovery inhibited");

  /* Watching the unit failed once: it is retried, so a later failure of the
   * unit still frees the radio, though the unit stays loaded and no
   * UnitRemoved comes. */
  service.fail_get = TRUE;
  ua = start (m, a, TRUE);
  wait_radio (FALSE);
  pump (1500);
  change_unit (ua, "failed", 0, FALSE);
  wait_radio (TRUE);
  remove_unit (ua);
  g_free (ua);
  g_test_message ("A failed unit is noticed after a lost GetUnit");

  /* UnitRemoved alone (a daemon-reload) is checked against GetUnit. */
  ua = start (m, a, TRUE);
  wait_radio (FALSE);
  change_unit (ua, NULL, 0, TRUE);
  pump (200);
  g_assert_true (nd_live_provider_is_busy (live));
  wait_radio (FALSE);
  g_autoptr(GList) reloaded = nd_provider_get_sinks (ND_PROVIDER (live));
  g_assert_cmpuint (g_list_length (reloaded), ==, 1);
  remove_unit (ua);
  wait_radio (TRUE);
  g_free (ua);
  g_test_message ("A reloaded unit is kept");

  /* A stopping unit does not block a new stream to the same display. */
  ua = start (m, a, TRUE);
  wait_radio (FALSE);
  r = call_manager (m, "StopStream", g_variant_new ("(s)", ua), TRUE);
  g_variant_unref (r);
  pump (80);
  ub = start (m, a, TRUE);
  g_assert_nonnull (ub);
  g_assert_cmpstr (ub, !=, "");
  g_assert_cmpstr (ub, !=, ua);
  wait_radio (FALSE);
  remove_unit (ua);
  wait_radio (FALSE);
  remove_unit (ub);
  wait_radio (TRUE);
  g_free (ua);
  g_free (ub);
  g_test_message ("A restart overlaps a stopping unit");

  /* After a daemon restart the running stream is found again, grouped with its
   * display, and a second stream to that display is refused. */
  ua = start (m, a, TRUE);
  wait_radio (FALSE);
  guint starts_before_restart = starts;
  g_object_unref (m);
  g_clear_object (&live);
  g_clear_object (&dummy);
  g_clear_object (&meta);
  pump (50);
  meta = nd_meta_provider_new ();
  live = nd_live_provider_new ();
  dummy = nd_dummy_provider_new ();
  nd_meta_provider_add_provider (meta, ND_PROVIDER (live));
  nd_meta_provider_add_provider (meta, ND_PROVIDER (dummy));
  m = nd_manager_new (ND_PROVIDER (meta));
  nd_manager_set_live_provider (m, live);
  nd_manager_set_meta_provider (m, meta);
  nd_manager_set_nm_device_registry (m, (NdNMDeviceRegistry *) registry);
  pump (300);
  g_assert_true (nd_live_provider_is_ready (live));
  set_request (m, TRUE);
  wait_radio (FALSE);
  g_autofree gchar *again = streaming_display_uuid (meta);
  g_assert_nonnull (again);
  g_autofree gchar *second = start (m, again, FALSE);
  g_assert_cmpuint (starts, ==, starts_before_restart);
  remove_unit (ua);
  wait_radio (TRUE);
  g_free (ua);
  g_test_message ("A stream found again after a daemon restart blocks a duplicate");

  /* Requests are counted per client: one client cannot stop discovery under
   * another, and a client that leaves the bus takes its request with it. */
  wait_radio (TRUE);
  GDBusConnection *main_client = client_bus;
  client_bus = connect_client ();
  set_request (m, TRUE);
  GDBusConnection *other_client = client_bus;
  client_bus = main_client;
  set_request (m, FALSE);
  wait_radio (TRUE);
  g_dbus_connection_close_sync (other_client, NULL, NULL);
  g_object_unref (other_client);
  wait_radio (FALSE);
  g_assert_false (m->discovering);
  set_request (m, TRUE);
  wait_radio (TRUE);
  g_test_message ("Discovery requests are per client");

  /* Discovering says whether displays are looked for: not while a stream
   * holds the radio of the only protocol enabled, Wi-Fi P2P. */
  set_property (m, "CcEnabled", FALSE);
  set_property (m, "ApEnabled", FALSE);
  set_property (m, "WfdMiceEnabled", FALSE);
  g_assert_true (nd_dbus_manager_get_discovering (m->manager_proxy));
  ua = start (m, again, TRUE);
  wait_radio (FALSE);
  g_assert_false (nd_dbus_manager_get_discovering (m->manager_proxy));
  set_property (m, "CcEnabled", TRUE);
  g_assert_true (nd_dbus_manager_get_discovering (m->manager_proxy));
  set_property (m, "CcEnabled", FALSE);
  remove_unit (ua);
  wait_radio (TRUE);
  g_assert_true (nd_dbus_manager_get_discovering (m->manager_proxy));
  g_free (ua);
  set_property (m, "CcEnabled", TRUE);
  set_property (m, "ApEnabled", TRUE);
  set_property (m, "WfdMiceEnabled", TRUE);
  g_test_message ("Discovering reports whether displays are looked for");

  g_assert_cmpuint (unsafe_starts, ==, 0);
  g_object_unref (m);
  pump (40);
  g_clear_object (&live);
  g_clear_object (&dummy);
  g_clear_object (&meta);
  g_main_loop_quit (service.loop);
  g_thread_join (thread);
  g_hash_table_unref (service.units);
  g_free (service.address);
  g_dbus_connection_close_sync (client_bus, NULL, NULL);
  g_clear_object (&client_bus);
  g_test_message ("No unsafe start across %u actual StartTransientUnit calls; %u StopUnit requests", starts, stops);
  g_test_dbus_down (bus);
  g_free (a);
  g_free (b);
}
static gboolean
add_lifetime_unit (gpointer data)
{
  const gchar *environment[] = {
    "ND_STREAM_ID=lifetime-fixture",
    "ND_STREAM_INSTANCE=lifetime_fixture",
    "ND_DISPLAY_NAME=Private lifetime fixture",
    "ND_PROTOCOL=3",
    "ND_IP=192.0.2.7",
    NULL
  };

  g_autoptr(GVariant) values = g_variant_ref_sink (g_variant_new_strv (environment, -1));
  g_mutex_lock (&service.mutex);
  unit_add ("network-displays-stream-aaaaaaaa-54321.service", values);
  g_mutex_unlock (&service.mutex);
  g_atomic_int_set ((gint *) data, TRUE);
  return G_SOURCE_REMOVE;
}

static void
test_provider_lifetime (void)
{
  /* A subprocess keeps this bus and its retained callbacks independent of the
   * manager integration case and lets sanitizers identify the precise UAF. */
  if (!g_test_subprocess ())
    {
      g_test_trap_subprocess (NULL, 5000000, 0);
      g_test_trap_assert_passed ();
      return;
    }
  g_setenv ("DBUS_SYSTEM_BUS_ADDRESS", "unix:path=/no-host-system-bus", TRUE);
  g_autoptr(GTestDBus) bus = g_test_dbus_new (G_TEST_DBUS_NONE);
  g_test_dbus_up (bus);
  service.address = g_strdup (g_test_dbus_get_bus_address (bus));
  service.units = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) unit_free);
  GThread *thread = g_thread_new ("fixture-lifetime-systemd", service_thread, NULL);
  g_mutex_lock (&service.mutex);
  while (!service.initialized)
    g_cond_wait (&service.ready, &service.mutex);
  g_mutex_unlock (&service.mutex);
  gint added = FALSE;
  g_main_context_invoke (service.context, add_lifetime_unit, &added);
  while (!g_atomic_int_get (&added))
    pump (2);
  NdLiveProvider *provider = nd_live_provider_new ();
  pump (300);
  g_assert_true (nd_live_provider_is_ready (provider));
  g_autoptr(GList) sinks = nd_provider_get_sinks (ND_PROVIDER (provider));
  g_assert_cmpuint (g_list_length (sinks), ==, 1);
  NdLiveSink *retained = g_object_ref (sinks->data);
  gpointer alive = provider;
  g_object_add_weak_pointer (G_OBJECT (provider), &alive);
  g_object_unref (provider);
  g_assert_null (alive);
  /* The discovered sink retains the same Manager proxy after provider death.
   * Both its UnitRemoved handler and the sink's closed handler must be gone. */
  if (g_str_has_suffix (g_test_get_path (), "-closed"))
    {
      nd_live_sink_force_close (retained);
      remove_unit ("network-displays-stream-aaaaaaaa-54321.service");
    }
  else
    {
      remove_unit ("network-displays-stream-aaaaaaaa-54321.service");
      nd_live_sink_force_close (retained);
    }
  pump (30);
  g_object_unref (retained);
  pump (30);
  g_main_loop_quit (service.loop);
  g_thread_join (thread);
  g_hash_table_unref (service.units);
  g_free (service.address);
  g_test_dbus_down (bus);
  g_test_message ("Provider finalized before externally retained sink: UnitRemoved and closed callbacks are safe");
}

int
main (int argc, char **argv)
{
  g_autofree gchar *dbus_daemon = g_find_program_in_path ("dbus-daemon");

  g_test_init (&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);
  if (!dbus_daemon)
    {
      g_printerr ("SKIP: dbus-daemon not found\n");
      return 77;
    }
  gst_init (NULL, NULL);
  /* Injected service failures are intentionally warnings, never process
   * criticals. Assertions remain fatal and the original logs are retained. */
  g_log_set_always_fatal (G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL);
  g_test_add_func ("/discovery/manager-private-bus", test_manager_discovery);
  g_test_add_func ("/discovery/provider-lifetime-unit-removed", test_provider_lifetime);
  g_test_add_func ("/discovery/provider-lifetime-closed", test_provider_lifetime);
  return g_test_run ();
}
