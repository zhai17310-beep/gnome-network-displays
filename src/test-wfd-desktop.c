/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "nd-wfd-p2p-sink.c"
static void
pin_activation_secrets_test (void)
{
#ifdef HAVE_NM_P2P_PIN
  g_autoptr(NMConnection) connection = nm_simple_connection_new ();
  NMSetting *setting = nm_setting_wifi_p2p_new ();
  set_p2p_pin (setting, "12345670"); /* Synthetic test PIN, never transmitted. */
  nm_connection_add_setting (connection, setting);

  /* Mirror NetworkManager's applied-connection initialization, then its
   * nm_settings_connection_get_secrets() system-secret round trip. A headless
   * source has no secret agent to recover a NOT_SAVED PIN at this point. */
  g_autoptr(NMConnection) applied = nm_simple_connection_new_clone (connection);
  nm_connection_clear_secrets (applied);
  g_assert_cmpstr (nm_connection_need_secrets (applied, NULL), ==,
                   NM_SETTING_WIFI_P2P_SETTING_NAME);
  g_autoptr(GVariant) secrets = nm_connection_to_dbus (
    connection, NM_CONNECTION_SERIALIZE_WITH_SECRETS_SYSTEM_OWNED);
  g_assert_nonnull (secrets);
  g_autoptr(GError) error = NULL;
  g_assert_true (nm_connection_update_secrets (
    applied, NM_SETTING_WIFI_P2P_SETTING_NAME, secrets, &error));
  g_assert_no_error (error);
  g_assert_null (nm_connection_need_secrets (applied, NULL));
  g_assert_cmpstr (nm_setting_wifi_p2p_get_wps_pin (
    NM_SETTING_WIFI_P2P (nm_connection_get_setting (applied, NM_TYPE_SETTING_WIFI_P2P))), ==, "12345670");
#else
  g_test_skip ("NetworkManager Wi-Fi P2P PIN extension unavailable");
#endif
}
void peer_refresh_order_test (void);
int main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/desktop/peer-refresh-order", peer_refresh_order_test);
  g_test_add_func ("/desktop/pin-activation-secrets", pin_activation_secrets_test);
  return g_test_run ();
}
