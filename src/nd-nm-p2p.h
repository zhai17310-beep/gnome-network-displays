/* Optional NetworkManager Wi-Fi P2P extensions. */
#pragma once

#include <NetworkManager.h>

gboolean nd_nm_p2p_peer_is_group_owner (NMWifiP2PPeer *peer);
gboolean nd_nm_p2p_peer_requires_pin (NMWifiP2PPeer *peer);
gboolean nd_nm_p2p_can_refresh (NMDeviceWifiP2P *device);
void nd_nm_p2p_start_find (NMDeviceWifiP2P *device, GVariant *options,
                         GCancellable *cancellable, GAsyncReadyCallback callback,
                         gpointer user_data);
gboolean nd_nm_p2p_start_find_finish (NMDeviceWifiP2P *device, GAsyncResult *result,
                                    gboolean *refresh_supported, GError **error);
void nd_nm_p2p_check_features (NMDevice *device, NMWifiP2PPeer *peer,
                             gboolean join, gboolean pin,
                             GCancellable *cancellable, GAsyncReadyCallback callback,
                             gpointer user_data);
gboolean nd_nm_p2p_check_features_finish (NMDevice *device, GAsyncResult *result,
                                        GError **error);
void nd_nm_p2p_provision_discovery (NMDeviceWifiP2P *device, NMWifiP2PPeer *peer,
                                  GCancellable *cancellable, GAsyncReadyCallback callback,
                                  gpointer user_data);
gboolean nd_nm_p2p_provision_discovery_finish (NMDeviceWifiP2P *device, GAsyncResult *result,
                                             GError **error);
