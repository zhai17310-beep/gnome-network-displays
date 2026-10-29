/* Optional NetworkManager Wi-Fi P2P extensions.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "gnome-network-displays-config.h"
#include "nd-nm-p2p.h"
#include "nd-nm-p2p-config.h"

#define NO_REFRESH "gnd-nm-p2p-no-refresh"

gboolean
nd_nm_p2p_peer_is_group_owner (NMWifiP2PPeer *peer)
{
#ifdef HAVE_NM_P2P_JOIN
  return nm_wifi_p2p_peer_get_is_group_owner (peer);
#else
  return FALSE;
#endif
}

gboolean
nd_nm_p2p_peer_requires_pin (NMWifiP2PPeer *peer)
{
#ifdef HAVE_NM_P2P_CONFIG_METHODS
  NMWpsConfigMethods methods = nm_wifi_p2p_peer_get_wps_config_methods (peer);
  return (methods & NM_WPS_CONFIG_METHOD_DISPLAY) != 0 &&
         (methods & NM_WPS_CONFIG_METHOD_PUSH_BUTTON) == 0;
#else
  /* Unknown advertisements retain NetworkManager's normal PBC behaviour. */
  return FALSE;
#endif
}

gboolean
nd_nm_p2p_can_refresh (NMDeviceWifiP2P *device)
{
  return !g_object_get_data (G_OBJECT (device), NO_REFRESH);
}

typedef struct
{
  GVariant *options;
  gboolean refresh;
  gboolean refresh_supported;
} FindData;

static void
find_data_free (FindData *data)
{
  g_clear_pointer (&data->options, g_variant_unref);
  g_free (data);
}

static GVariant *
without_refresh (GVariant *options)
{
  GVariantDict dict;
  g_variant_dict_init (&dict, options);
  g_variant_dict_remove (&dict, "refresh-peers");
  return g_variant_ref_sink (g_variant_dict_end (&dict));
}

static void
find_ready_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr(GTask) task = user_data;
  FindData *data = g_task_get_task_data (task);
  g_autoptr(GError) error = NULL;
  NMDeviceWifiP2P *device = NM_DEVICE_WIFI_P2P (source);

  if (nm_device_wifi_p2p_start_find_finish (device, result, &error))
    {
      g_task_return_boolean (task, TRUE);
      return;
    }

  /* Do not retry authorization, cancellation or device-state failures.
   * With our otherwise valid options, InvalidArgument means the daemon
   * does not understand refresh-peers. Preserve timeout when retrying. */
  if (data->refresh &&
      (g_error_matches (error, NM_DEVICE_ERROR, NM_DEVICE_ERROR_INVALID_ARGUMENT) ||
       g_error_matches (error, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS)))
    {
      g_autoptr(GVariant) options = without_refresh (data->options);
      data->refresh = FALSE;
      data->refresh_supported = FALSE;
      g_object_set_data (G_OBJECT (device), NO_REFRESH, GINT_TO_POINTER (1));
      g_debug ("GND: NetworkManager does not support refresh-peers; using ordinary discovery");
      nm_device_wifi_p2p_start_find (device, options, g_task_get_cancellable (task),
                                   find_ready_cb, g_object_ref (task));
      return;
    }

  g_task_return_error (task, g_steal_pointer (&error));
}

void
nd_nm_p2p_start_find (NMDeviceWifiP2P *device, GVariant *options,
                      GCancellable *cancellable, GAsyncReadyCallback callback,
                      gpointer user_data)
{
  g_autoptr(GTask) task = g_task_new (device, cancellable, callback, user_data);
  FindData *data = g_new0 (FindData, 1);
  data->refresh_supported = nd_nm_p2p_can_refresh (device);
  if (options)
    data->options = data->refresh_supported ? g_variant_ref (options) : without_refresh (options);
  if (data->options)
    g_variant_lookup (data->options, "refresh-peers", "b", &data->refresh);
  g_task_set_task_data (task, data, (GDestroyNotify) find_data_free);
  nm_device_wifi_p2p_start_find (device, data->options, cancellable,
                               find_ready_cb, g_object_ref (task));
}

gboolean
nd_nm_p2p_start_find_finish (NMDeviceWifiP2P *device, GAsyncResult *result,
                             gboolean *refresh_supported, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, device), FALSE);
  if (refresh_supported)
    *refresh_supported = ((FindData *) g_task_get_task_data (G_TASK (result)))->refresh_supported;
  return g_task_propagate_boolean (G_TASK (result), error);
}

typedef struct
{
  NMWifiP2PPeer *peer;
  GDBusConnection *bus;
  gboolean join;
  gboolean pin;
} FeatureData;

static void
feature_data_free (FeatureData *data)
{
  g_clear_object (&data->peer);
  g_clear_object (&data->bus);
  g_free (data);
}

static void
pin_introspection_ready_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr(GTask) task = user_data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  g_autoptr(GDBusNodeInfo) info = NULL;
  GDBusInterfaceInfo *iface;
  const gchar *xml;

  if (!reply)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  g_variant_get (reply, "(&s)", &xml);
  info = g_dbus_node_info_new_for_xml (xml, &error);
  if (!info)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  iface = g_dbus_node_info_lookup_interface (info, NM_DBUS_INTERFACE_DEVICE_WIFI_P2P);
  if (!iface || !g_dbus_interface_info_lookup_method (iface, "ProvisionDiscovery"))
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                             "NetworkManager does not support receiver P2P PIN provisioning");
  else
    g_task_return_boolean (task, TRUE);
}

static void
check_pin (GTask *task)
{
  FeatureData *data = g_task_get_task_data (task);
  if (!data->pin)
    {
      g_task_return_boolean (task, TRUE);
      return;
    }
  g_dbus_connection_call (data->bus, NM_DBUS_SERVICE,
                          nm_object_get_path (NM_OBJECT (g_task_get_source_object (task))),
                          "org.freedesktop.DBus.Introspectable", "Introspect", NULL,
                          G_VARIANT_TYPE ("(s)"), G_DBUS_CALL_FLAGS_NONE, 5000,
                          g_task_get_cancellable (task), pin_introspection_ready_cb,
                          g_object_ref (task));
}

static void
join_properties_ready_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr(GTask) task = user_data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  g_autoptr(GVariant) properties = NULL;
  gboolean group_owner;

  if (!reply)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  g_variant_get (reply, "(@a{sv})", &properties);
  /* The property is introduced with the daemon's join support. Do not
   * infer this from a version: distribution backports use older versions. */
  if (!g_variant_lookup (properties, "IsGroupOwner", "b", &group_owner))
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                             "NetworkManager does not support joining autonomous P2P Group Owners");
  else
    check_pin (task);
}

static void
feature_bus_ready_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr(GTask) task = user_data;
  FeatureData *data = g_task_get_task_data (task);
  g_autoptr(GError) error = NULL;
  data->bus = g_bus_get_finish (result, &error);
  if (!data->bus)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  if (data->join)
    g_dbus_connection_call (data->bus, NM_DBUS_SERVICE,
                            nm_object_get_path (NM_OBJECT (data->peer)),
                            "org.freedesktop.DBus.Properties", "GetAll",
                            g_variant_new ("(s)", NM_DBUS_INTERFACE_WIFI_P2P_PEER),
                            G_VARIANT_TYPE ("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 5000,
                            g_task_get_cancellable (task), join_properties_ready_cb,
                            g_object_ref (task));
  else
    check_pin (task);
}

void
nd_nm_p2p_check_features (NMDevice *device, NMWifiP2PPeer *peer,
                          gboolean join, gboolean pin,
                          GCancellable *cancellable, GAsyncReadyCallback callback,
                          gpointer user_data)
{
  g_autoptr(GTask) task = g_task_new (device, cancellable, callback, user_data);
  FeatureData *data;
#ifndef HAVE_NM_P2P_JOIN
  if (join)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                               "This libnm build does not support autonomous P2P Group Owners");
      return;
    }
#endif
#ifndef HAVE_NM_P2P_PIN
  if (pin)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                               "This libnm build does not support receiver P2P PIN provisioning");
      return;
    }
#endif
  if (!join && !pin)
    {
      g_task_return_boolean (task, TRUE);
      return;
    }
  data = g_new0 (FeatureData, 1);
  data->peer = g_object_ref (peer);
  data->join = join;
  data->pin = pin;
  g_task_set_task_data (task, data, (GDestroyNotify) feature_data_free);
  g_bus_get (G_BUS_TYPE_SYSTEM, cancellable, feature_bus_ready_cb, g_object_ref (task));
}

gboolean
nd_nm_p2p_check_features_finish (NMDevice *device, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, device), FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}

#ifdef HAVE_NM_P2P_PIN
static void
provision_ready_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr(GTask) task = user_data;
  g_autoptr(GError) error = NULL;
  if (nm_device_wifi_p2p_provision_discovery_finish (NM_DEVICE_WIFI_P2P (source), result, &error))
    g_task_return_boolean (task, TRUE);
  else
    g_task_return_error (task, g_steal_pointer (&error));
}
#endif

static void
provision_features_ready_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr(GTask) task = user_data;
  g_autoptr(GError) error = NULL;
  if (!nd_nm_p2p_check_features_finish (NM_DEVICE (source), result, &error))
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
#ifdef HAVE_NM_P2P_PIN
  nm_device_wifi_p2p_provision_discovery (NM_DEVICE_WIFI_P2P (source),
                                        g_task_get_task_data (task), g_task_get_cancellable (task),
                                        provision_ready_cb, g_object_ref (task));
#else
  g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                           "This libnm build does not support receiver P2P PIN provisioning");
#endif
}

void
nd_nm_p2p_provision_discovery (NMDeviceWifiP2P *device, NMWifiP2PPeer *peer,
                               GCancellable *cancellable, GAsyncReadyCallback callback,
                               gpointer user_data)
{
  g_autoptr(GTask) task = g_task_new (device, cancellable, callback, user_data);
  g_task_set_task_data (task, g_object_ref (peer), g_object_unref);
  nd_nm_p2p_check_features (NM_DEVICE (device), peer, FALSE, TRUE, cancellable,
                           provision_features_ready_cb, g_object_ref (task));
}

gboolean
nd_nm_p2p_provision_discovery_finish (NMDeviceWifiP2P *device, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, device), FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}
