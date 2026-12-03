/* nd-wfd-p2p-provider.c
 *
 * Copyright 2018 Benjamin Berg <bberg@redhat.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "gnome-network-displays-config.h"
#include "nd-wfd-p2p-provider.h"
#include "nd-wfd-p2p-sink.h"

#include <string.h>

/* Discovery scan duration (seconds) */
#define DISCOVERY_SCAN_DURATION 5
/* Pause between discovery scans (seconds) */
#define DISCOVERY_PAUSE_DURATION 10

/* WFD IE advertised in our discovery frames: subelement 0 (device info),
 * device-info 0x0010 (WFD source, session available, P2P preferred, no
 * content protection), RTSP port 7236, max throughput 50 Mbit/s. Some sinks
 * only answer sources that carry these IEs in their probe requests. Keep in
 * sync with the connection-time IEs in nd-wfd-p2p-sink.c. */
static const guint8 wfd_source_ies[] = {
  0x00, 0x00, 0x06, 0x00, 0x10, 0x1c, 0x44, 0x00, 0x32
};

/* WPS device categories to search for. An all-zero OUI + sub-category is a
 * wildcard matching any device of the category (hostap dev_type_match); an
 * exact type like Display/TV would hide compliant sinks that advertise
 * Projector, Monitor or a Multimedia sub-category. */
static const guint8 wps_display_category[] = {
  0x00, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};
static const guint8 wps_multimedia_category[] = {
  0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

struct _NdWFDP2PProvider
{
  GObject    parent_instance;

  GPtrArray *sinks;

  NMClient  *nm_client;
  NMDevice  *nm_device;

  gboolean   plain_find;     /* NetworkManager rejected the WFD find options */
  gboolean   discover;       /* Requested discovery state (from manager) */
  gboolean   discovering;    /* Actual discovery state (TRUE during scan phase) */
  guint      p2p_find_source_id;   /* Timer for scan duration */
  guint      p2p_pause_source_id;  /* Timer for pause duration */
};

enum {
  PROP_CLIENT = 1,
  PROP_DEVICE,
  PROP_DISCOVERING,

  PROP_LAST,

  /* Override property - not in props array */
  PROP_DISCOVER,
};

static void nd_wfd_p2p_provider_provider_iface_init (NdProviderIface *iface);
static GList * nd_wfd_p2p_provider_provider_get_sinks (NdProvider *provider);

static void peer_added_cb (NdWFDP2PProvider *provider,
                           NMWifiP2PPeer    *peer,
                           NMDevice         *device);

G_DEFINE_TYPE_EXTENDED (NdWFDP2PProvider, nd_wfd_p2p_provider, G_TYPE_OBJECT, 0,
                        G_IMPLEMENT_INTERFACE (ND_TYPE_PROVIDER,
                                               nd_wfd_p2p_provider_provider_iface_init);
                       )

static GParamSpec * props[PROP_LAST] = { NULL, };

static void
on_peer_wfd_ie_notify_cb (NdWFDP2PProvider *provider,
                          GParamSpec       *pspec,
                          NMWifiP2PPeer    *peer)
{
  g_debug ("WFDP2PProvider: WFDIEs for ignored peer \"%s\" (%s) changed, trying to re-add",
           nm_wifi_p2p_peer_get_name (peer),
           nm_wifi_p2p_peer_get_hw_address (peer));

  g_signal_handlers_disconnect_by_func (peer, on_peer_wfd_ie_notify_cb, provider);

  peer_added_cb (provider, peer, provider->nm_device);
}

static gboolean
compare_sinks (NdWFDP2PSink *a, NdWFDP2PSink *b)
{
  return nd_wfd_p2p_sink_get_peer (a) == nd_wfd_p2p_sink_get_peer (b);
}

static void
peer_added_cb (NdWFDP2PProvider *provider, NMWifiP2PPeer *peer, NMDevice *device)
{
  NdWFDP2PSink *sink = NULL;
  GBytes *wfd_ies;

  wfd_ies = nm_wifi_p2p_peer_get_wfd_ies (peer);

  /* Assume this is not a WFD Peer if there are no WFDIEs set. */
  if (!wfd_ies || g_bytes_get_size (wfd_ies) == 0)
    {
      g_debug ("WFDP2PProvider: Ignoring peer \"%s\" (%s) for now as it has no WFDIEs set",
               nm_wifi_p2p_peer_get_name (peer),
               nm_wifi_p2p_peer_get_hw_address (peer));

      g_signal_connect_object (peer, "notify::" NM_WIFI_P2P_PEER_WFD_IES,
                               G_CALLBACK (on_peer_wfd_ie_notify_cb),
                               provider,
                               G_CONNECT_SWAPPED);
      return;
    }
  sink = nd_wfd_p2p_sink_new (provider->nm_client, provider->nm_device, peer);
  if (g_ptr_array_find_with_equal_func (provider->sinks, sink,
                                        (GEqualFunc) compare_sinks, NULL))
    {
      g_debug ("WFDP2PProvider: Repeat peer \"%s\" (%s)",
               nm_wifi_p2p_peer_get_name (peer),
               nm_wifi_p2p_peer_get_hw_address (peer));
      g_object_unref (sink);
      return;
    }
  g_debug ("WFDP2PProvider: Found a new sink with peer \"%s\" (%s) on device %p",
           nm_wifi_p2p_peer_get_name (peer),
           nm_wifi_p2p_peer_get_hw_address (peer),
           device);
  g_ptr_array_add (provider->sinks, sink);
  g_signal_emit_by_name (provider, "sink-added", sink);
}

static void
peer_removed_cb (NdWFDP2PProvider *provider, NMWifiP2PPeer *peer, NMDevice *device)
{
  g_debug ("WFDP2PProvider: Peer removed \"%s\" (%s)",
           nm_wifi_p2p_peer_get_hw_address (peer),
           nm_wifi_p2p_peer_get_name (peer));

  /* Otherwise we may see properties changing to NULL before the object is destroyed. */
  g_signal_handlers_disconnect_by_func (peer, on_peer_wfd_ie_notify_cb, provider);

  for (gint i = 0; i < provider->sinks->len; i++)
    {
      g_autoptr(NdWFDP2PSink) sink = g_object_ref (g_ptr_array_index (provider->sinks, i));

      if (nd_wfd_p2p_provider_get_device (provider) != device)
        continue;

      if (nd_wfd_p2p_sink_get_peer (sink) == peer)
        {
          g_debug ("WFDP2PProvider: Removing sink \"%s\" (%s)",
                   nm_wifi_p2p_peer_get_hw_address (nd_wfd_p2p_sink_get_peer (sink)),
                   nm_wifi_p2p_peer_get_name (nd_wfd_p2p_sink_get_peer (sink)));
          g_ptr_array_remove_index (provider->sinks, i);
          g_signal_emit_by_name (provider, "sink-removed", sink);
          break;
        }
    }
}

static void
nd_wfd_p2p_provider_get_property (GObject    *object,
                                  guint       prop_id,
                                  GValue     *value,
                                  GParamSpec *pspec)
{
  NdWFDP2PProvider *provider = ND_WFD_P2P_PROVIDER (object);

  switch (prop_id)
    {
    case PROP_CLIENT:
      g_value_set_object (value, provider->nm_client);
      break;

    case PROP_DEVICE:
      g_value_set_object (value, provider->nm_device);
      break;

    case PROP_DISCOVER:
      g_value_set_boolean (value, provider->discover);
      break;

    case PROP_DISCOVERING:
      g_value_set_boolean (value, provider->discovering);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void start_p2p_find (NdWFDP2PProvider *provider);

/* The find options ask NetworkManager to advertise us as a WFD source
 * during the scan (WFD IEs in our probe frames; some sinks answer nothing
 * else) and to search the social channels for Display- and
 * Multimedia-category devices, like Windows and Android sources do.
 * NetworkManager without StartFind support for these options rejects
 * unknown keys, and find_started_cb () then falls back to plain finds. */
static GVariant *
build_find_options (NdWFDP2PProvider *provider)
{
  GVariantBuilder options;

  g_variant_builder_init (&options, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&options, "{sv}", "timeout",
                         g_variant_new_int32 (DISCOVERY_SCAN_DURATION));

  if (!provider->plain_find)
    {
      GVariantBuilder device_types;

      g_variant_builder_init (&device_types, G_VARIANT_TYPE ("aay"));
      g_variant_builder_add (&device_types,
                             "@ay",
                             g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE,
                                                        wps_display_category,
                                                        G_N_ELEMENTS (wps_display_category),
                                                        sizeof (guint8)));
      g_variant_builder_add (&device_types,
                             "@ay",
                             g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE,
                                                        wps_multimedia_category,
                                                        G_N_ELEMENTS (wps_multimedia_category),
                                                        sizeof (guint8)));

      g_variant_builder_add (&options, "{sv}", "wfd-ies",
                             g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE,
                                                        wfd_source_ies,
                                                        G_N_ELEMENTS (wfd_source_ies),
                                                        sizeof (guint8)));
      g_variant_builder_add (&options, "{sv}", "discovery-type",
                             g_variant_new_string ("social"));
      g_variant_builder_add (&options, "{sv}", "requested-device-types",
                             g_variant_builder_end (&device_types));
    }

  return g_variant_ref_sink (g_variant_builder_end (&options));
}

static void
find_started_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
  g_autoptr(NdWFDP2PProvider) provider = ND_WFD_P2P_PROVIDER (user_data);

  g_autoptr(GError) error = NULL;
  NMDeviceWifiP2P *p2p_dev = NM_DEVICE_WIFI_P2P (source);

  if (nm_device_wifi_p2p_start_find_finish (p2p_dev, res, &error))
    {
      g_debug ("WFDP2PProvider: Started %sP2P discovery",
               provider->plain_find ? "" : "WFD ");
      return;
    }

  if (!provider->plain_find &&
      (g_error_matches (error, NM_DEVICE_ERROR, NM_DEVICE_ERROR_INVALID_ARGUMENT) ||
       strstr (error->message, "Unsupported options key")))
    {
      g_message ("WFDP2PProvider: NetworkManager does not support the WFD find "
                 "options, using plain P2P discovery (sinks may not see us as a "
                 "WFD source)");
      provider->plain_find = TRUE;

      /* Retry within the still-running scan phase. */
      if (provider->discover && provider->discovering)
        start_p2p_find (provider);
      return;
    }

  g_warning ("WFDP2PProvider: Could not start P2P find: %s", error->message);
}

static void
start_p2p_find (NdWFDP2PProvider *provider)
{
  g_autoptr(GVariant) options = build_find_options (provider);

  nm_device_wifi_p2p_start_find (NM_DEVICE_WIFI_P2P (provider->nm_device),
                                 options,
                                 NULL,
                                 find_started_cb,
                                 g_object_ref (provider));
}

/* Forward declarations for discovery cycling */
static gboolean discovery_scan_timeout (gpointer user_data);
static gboolean discovery_pause_timeout (gpointer user_data);

static void
discovery_stop_all_timers (NdWFDP2PProvider *provider)
{
  if (provider->p2p_find_source_id)
    {
      g_source_remove (provider->p2p_find_source_id);
      provider->p2p_find_source_id = 0;
    }
  if (provider->p2p_pause_source_id)
    {
      g_source_remove (provider->p2p_pause_source_id);
      provider->p2p_pause_source_id = 0;
    }
}

/* Start a scan phase */
static void
discovery_start_scan (NdWFDP2PProvider *provider)
{
  gboolean was_discovering = provider->discovering;

  g_debug ("WFDP2PProvider: Starting P2P discovery scan (for %d seconds).", DISCOVERY_SCAN_DURATION);
  start_p2p_find (provider);

  provider->discovering = TRUE;

  /* Schedule end of scan phase */
  provider->p2p_find_source_id = g_timeout_add_seconds (DISCOVERY_SCAN_DURATION, discovery_scan_timeout, provider);

  if (was_discovering != provider->discovering)
    {
      g_debug ("WFDP2PProvider: Discovering changed to TRUE");
      g_object_notify (G_OBJECT (provider), "discovering");
    }
}

/* Called when scan phase ends - stop scanning and start pause */
static gboolean
discovery_scan_timeout (gpointer user_data)
{
  NdWFDP2PProvider *provider = ND_WFD_P2P_PROVIDER (user_data);
  gboolean was_discovering = provider->discovering;

  provider->p2p_find_source_id = 0;

  g_debug ("WFDP2PProvider: Stopping P2P discovery scan, pausing for %d seconds.", DISCOVERY_PAUSE_DURATION);
  nm_device_wifi_p2p_stop_find (NM_DEVICE_WIFI_P2P (provider->nm_device), NULL, NULL, NULL);

  provider->discovering = FALSE;

  if (was_discovering != provider->discovering)
    {
      g_debug ("WFDP2PProvider: Discovering changed to FALSE");
      g_object_notify (G_OBJECT (provider), "discovering");
    }

  /* Schedule next scan if still requested */
  if (provider->discover)
    provider->p2p_pause_source_id = g_timeout_add_seconds (DISCOVERY_PAUSE_DURATION, discovery_pause_timeout, provider);

  return G_SOURCE_REMOVE;
}

/* Called when pause ends - restart scanning */
static gboolean
discovery_pause_timeout (gpointer user_data)
{
  NdWFDP2PProvider *provider = ND_WFD_P2P_PROVIDER (user_data);

  provider->p2p_pause_source_id = 0;

  /* Only restart if still requested and device is available */
  if (provider->discover && provider->nm_device)
    {
      NMDeviceState state = nm_device_get_state (provider->nm_device);
      if (state > NM_DEVICE_STATE_UNAVAILABLE)
        discovery_start_scan (provider);
    }

  return G_SOURCE_REMOVE;
}

static void
discovery_start_stop (NdWFDP2PProvider *provider, NMDeviceState state)
{
  gboolean was_discovering = provider->discovering;

  if (provider->discover && state > NM_DEVICE_STATE_UNAVAILABLE)
    {
      /* Start discovery cycle if not already running */
      if (!provider->p2p_find_source_id && !provider->p2p_pause_source_id)
        discovery_start_scan (provider);
    }
  else
    {
      /* Stop all discovery activity */
      discovery_stop_all_timers (provider);

      if (provider->discovering)
        {
          g_debug ("WFDP2PProvider: Stopping P2P discovery.");
          nm_device_wifi_p2p_stop_find (NM_DEVICE_WIFI_P2P (provider->nm_device), NULL, NULL, NULL);
        }

      provider->discovering = FALSE;

      if (was_discovering != provider->discovering)
        {
          g_debug ("WFDP2PProvider: Discovering changed to FALSE");
          g_object_notify (G_OBJECT (provider), "discovering");
        }
    }
}

static void
device_state_changed_cb (NdWFDP2PProvider   *provider,
                         NMDeviceState       new_state,
                         NMDeviceState       old_state,
                         NMDeviceStateReason reason,
                         NMDevice           *device)
{
  g_debug ("WFDP2PProvider: Device state changed. It is now %i. Reason: %i", new_state, reason);

  discovery_start_stop (provider, new_state);
}

static void
nd_wfd_p2p_provider_set_property (GObject      *object,
                                  guint         prop_id,
                                  const GValue *value,
                                  GParamSpec   *pspec)
{
  NdWFDP2PProvider *provider = ND_WFD_P2P_PROVIDER (object);
  const GPtrArray *peers;
  NMDeviceState state = NM_DEVICE_STATE_UNKNOWN;

  if (provider->nm_device)
    state = nm_device_get_state (provider->nm_device);

  switch (prop_id)
    {
    case PROP_CLIENT:
      /* Construct only */
      provider->nm_client = g_value_dup_object (value);
      break;

    case PROP_DEVICE:
      /* Construct only */
      provider->nm_device = g_value_dup_object (value);

      g_signal_connect_object (provider->nm_device,
                               "peer-added",
                               (GCallback) peer_added_cb,
                               provider,
                               G_CONNECT_SWAPPED);

      g_signal_connect_object (provider->nm_device,
                               "peer-removed",
                               (GCallback) peer_removed_cb,
                               provider,
                               G_CONNECT_SWAPPED);

      g_signal_connect_object (provider->nm_device,
                               "state-changed",
                               (GCallback) device_state_changed_cb,
                               provider,
                               G_CONNECT_SWAPPED);

      discovery_start_stop (provider, state);

      peers = nm_device_wifi_p2p_get_peers (NM_DEVICE_WIFI_P2P (provider->nm_device));
      for (gint i = 0; i < peers->len; i++)
        peer_added_cb (provider, g_ptr_array_index (peers, i), provider->nm_device);

      break;

    case PROP_DISCOVER:
      provider->discover = g_value_get_boolean (value);
      g_debug ("WFDP2PProvider: Discover is now set to %d", provider->discover);

      discovery_start_stop (provider, state);

      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
nd_wfd_p2p_provider_finalize (GObject *object)
{
  NdWFDP2PProvider *provider = ND_WFD_P2P_PROVIDER (object);

  discovery_stop_all_timers (provider);

  g_clear_pointer (&provider->sinks, g_ptr_array_unref);
  g_clear_object (&provider->nm_client);
  g_clear_object (&provider->nm_device);

  G_OBJECT_CLASS (nd_wfd_p2p_provider_parent_class)->finalize (object);
}

static void
nd_wfd_p2p_provider_class_init (NdWFDP2PProviderClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = nd_wfd_p2p_provider_get_property;
  object_class->set_property = nd_wfd_p2p_provider_set_property;
  object_class->finalize = nd_wfd_p2p_provider_finalize;

  props[PROP_CLIENT] =
    g_param_spec_object ("client", "Client",
                         "The NMClient used to find the sink.",
                         NM_TYPE_CLIENT,
                         G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

  props[PROP_DEVICE] =
    g_param_spec_object ("device", "Device",
                         "The NMDevice the sink was found on.",
                         NM_TYPE_DEVICE,
                         G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

  props[PROP_DISCOVERING] =
    g_param_spec_boolean ("discovering", "Discovering",
                          "Whether P2P discovery is currently active",
                          FALSE,
                          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, PROP_LAST, props);

  g_object_class_override_property (object_class, PROP_DISCOVER, "discover");
}

static void
nd_wfd_p2p_provider_init (NdWFDP2PProvider *provider)
{
  provider->sinks = g_ptr_array_new_with_free_func (g_object_unref);
}

/******************************************************************
* NdProvider interface implementation
******************************************************************/

static void
nd_wfd_p2p_provider_provider_iface_init (NdProviderIface *iface)
{
  iface->get_sinks = nd_wfd_p2p_provider_provider_get_sinks;
}

static GList *
nd_wfd_p2p_provider_provider_get_sinks (NdProvider *provider)
{
  NdWFDP2PProvider *wfd_p2p_provider = ND_WFD_P2P_PROVIDER (provider);
  GList *res = NULL;

  for (gint i = 0; i < wfd_p2p_provider->sinks->len; i++)
    res = g_list_prepend (res, g_ptr_array_index (wfd_p2p_provider->sinks, i));

  return res;
}

/******************************************************************
* NdWFDP2PProvider public functions
******************************************************************/

/**
 * nd_wfd_p2p_provider_get_client
 * @provider: a #NdWFDP2PProvider
 *
 * Retrieve the #NMClient used to find the device.
 *
 * Returns: (transfer none): The #NMClient
 */
NMClient *
nd_wfd_p2p_provider_get_client (NdWFDP2PProvider *provider)
{
  return provider->nm_client;
}

/**
 * nd_wfd_p2p_provider_get_device
 * @provider: a #NdWFDP2PProvider
 *
 * Retrieve the #NMDevice the provider is for.
 *
 * Returns: (transfer none): The #NMDevice
 */
NMDevice *
nd_wfd_p2p_provider_get_device (NdWFDP2PProvider *provider)
{
  return provider->nm_device;
}


NdWFDP2PProvider *
nd_wfd_p2p_provider_new (NMClient *client, NMDevice *device)
{
  return g_object_new (ND_TYPE_WFD_P2P_PROVIDER,
                       "client", client,
                       "device", device,
                       NULL);
}
