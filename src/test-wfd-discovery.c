/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "nd-wfd-p2p-sink.h"
#include "nd-nm-p2p.h"

/* Simulate the libnm cache notifications that are already queued when a new
 * disconnected scan asks NetworkManager to flush its peer objects. */
static GPtrArray *cached_peers;
static GBytes *test_wfd_ies;
static gboolean last_find_refresh;
static guint find_count;

static NMDeviceState test_device_state (NMDevice *device) { return NM_DEVICE_STATE_DISCONNECTED; }
static const GPtrArray *test_cached_peers (NMDeviceWifiP2P *device) { return cached_peers; }
static GBytes *test_peer_wfd_ies (NMWifiP2PPeer *peer) { return test_wfd_ies; }
static void
test_start_find (NMDeviceWifiP2P *device, GVariant *options, GCancellable *cancellable,
                 GAsyncReadyCallback callback, gpointer user_data)
{
  last_find_refresh = FALSE;
  if (options) g_variant_lookup (options, "refresh-peers", "b", &last_find_refresh);
  find_count++;
  /* Complete the fake asynchronous request through the normal main context. */
  g_autoptr(GTask) task = g_task_new (device, cancellable, callback, user_data);
  g_task_return_boolean (task, TRUE);
}
static gboolean
test_start_find_finish (NMDeviceWifiP2P *device, GAsyncResult *result, GError **error)
{
  return g_task_propagate_boolean (G_TASK (result), error);
}
static gboolean
test_compat_start_find_finish (NMDeviceWifiP2P *device, GAsyncResult *result,
                               gboolean *refresh_supported, GError **error)
{
  if (refresh_supported) *refresh_supported = TRUE;
  return test_start_find_finish (device, result, error);
}
static void test_stop_find (NMDeviceWifiP2P *device, GCancellable *cancellable,
                            GAsyncReadyCallback callback, gpointer user_data) {}
static NdWFDP2PSink *
test_discovery_sink_new (NMClient *client, NMDevice *device, NMWifiP2PPeer *peer, gboolean join)
{
  /* Avoid starting a system bus metadata proxy in this isolated regression. */
  return g_object_new (ND_TYPE_WFD_P2P_SINK, "device", device, "peer", peer, NULL);
}
#define nm_device_get_state test_device_state
#define nm_device_wifi_p2p_get_peers test_cached_peers
#define nm_wifi_p2p_peer_get_wfd_ies test_peer_wfd_ies
#define nm_device_wifi_p2p_start_find test_start_find
#define nd_nm_p2p_start_find test_start_find
#define nm_device_wifi_p2p_start_find_finish test_start_find_finish
#define nd_nm_p2p_start_find_finish test_compat_start_find_finish
#define nm_device_wifi_p2p_stop_find test_stop_find
#define nd_wfd_p2p_sink_new test_discovery_sink_new
#include "nd-wfd-p2p-provider.c"
#undef nm_device_get_state
#undef nm_device_wifi_p2p_get_peers
#undef nm_wifi_p2p_peer_get_wfd_ies
#undef nm_device_wifi_p2p_start_find
#undef nd_nm_p2p_start_find
#undef nm_device_wifi_p2p_start_find_finish
#undef nd_nm_p2p_start_find_finish
#undef nm_device_wifi_p2p_stop_find
#undef nd_wfd_p2p_sink_new

void
peer_refresh_order_test (void)
{
  g_autoptr(NMDeviceWifiP2P) device = g_object_new (NM_TYPE_DEVICE_WIFI_P2P, NULL);
  g_autoptr(NMWifiP2PPeer) stale = g_object_new (NM_TYPE_WIFI_P2P_PEER, NULL);
  g_autoptr(NMWifiP2PPeer) fresh = g_object_new (NM_TYPE_WIFI_P2P_PEER, NULL);
  cached_peers = g_ptr_array_new ();
  g_ptr_array_add (cached_peers, stale);
  test_wfd_ies = g_bytes_new_static ("WFD", 3);
  find_count = 0;
  g_autoptr(NdWFDP2PProvider) provider = nd_wfd_p2p_provider_new (NULL, NM_DEVICE (device), FALSE);
  g_object_set (provider, "discover", TRUE, NULL);
  g_assert_true (last_find_refresh);
  g_assert_cmpuint (find_count, ==, 1);

  /* Flush/Find has been queued, but libnm still delivers an old cached peer.
   * Publishing it here lets headless PIN provisioning use an invalid identity. */
  peer_added_cb (provider, stale, NM_DEVICE (device));
  g_assert_cmpuint (provider->sinks->len, ==, 0);
  peer_removed_cb (provider, stale, NM_DEVICE (device));
  g_ptr_array_index (cached_peers, 0) = fresh;
  peer_added_cb (provider, fresh, NM_DEVICE (device));
  g_assert_cmpuint (provider->sinks->len, ==, 1);
  g_assert_true (nd_wfd_p2p_sink_get_peer (g_ptr_array_index (provider->sinks, 0)) == fresh);

  /* Finish this refresh before starting a new discovery cycle below. */
  while (g_main_context_iteration (NULL, FALSE));

  /* Periodic Find does not invalidate a peer or a pending PIN exchange. */
  device_restart_find_timeout (provider);
  g_assert_false (last_find_refresh);
  g_assert_cmpuint (provider->sinks->len, ==, 1);

  /* A new discovery cycle clears old rows before its asynchronous Flush. */
  g_object_set (provider, "discover", FALSE, NULL);
  g_object_set (provider, "discover", TRUE, NULL);
  g_assert_true (last_find_refresh);
  g_assert_cmpuint (provider->sinks->len, ==, 0);
  peer_added_cb (provider, fresh, NM_DEVICE (device));
  g_assert_cmpuint (provider->sinks->len, ==, 0);
  peer_removed_cb (provider, fresh, NM_DEVICE (device));
  peer_added_cb (provider, fresh, NM_DEVICE (device));
  g_assert_cmpuint (provider->sinks->len, ==, 1);
  while (g_main_context_iteration (NULL, FALSE));
  g_clear_pointer (&cached_peers, g_ptr_array_unref);
  g_clear_pointer (&test_wfd_ies, g_bytes_unref);
}
