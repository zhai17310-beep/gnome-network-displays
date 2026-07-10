/* nd-config.h
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib-object.h>

G_BEGIN_DECLS

#define ND_TYPE_CONFIG (nd_config_get_type ())
G_DECLARE_FINAL_TYPE (NdConfig, nd_config, ND, CONFIG, GObject)

/**
 * nd_config_new:
 *
 * Create a new NdConfig instance and load settings from config files.
 *
 * Config files are loaded in the following order (later overrides earlier):
 * 1. /usr/share/gnome-network-displays/config.ini (distro defaults)
 * 2. /etc/gnome-network-displays/config.ini (admin settings)
 * 3. ~/.config/gnome-network-displays/config.ini (user settings)
 *
 * Returns: (transfer full): A new NdConfig instance.
 */
NdConfig *nd_config_new (void);

/**
 * nd_config_get_wfd_p2p_enabled:
 * @config: An NdConfig instance
 *
 * Returns: Whether WiFi Display P2P (Miracast) is enabled.
 */
gboolean nd_config_get_wfd_p2p_enabled (NdConfig *config);

/**
 * nd_config_get_wfd_mice_enabled:
 * @config: An NdConfig instance
 *
 * Returns: Whether WiFi Display MICE (Miracast over Infrastructure) is enabled.
 */
gboolean nd_config_get_wfd_mice_enabled (NdConfig *config);

/**
 * nd_config_get_cc_enabled:
 * @config: An NdConfig instance
 *
 * Returns: Whether Chromecast discovery is enabled.
 */
gboolean nd_config_get_cc_enabled (NdConfig *config);

/**
 * nd_config_get_ap_enabled:
 * @config: An NdConfig instance
 *
 * Returns: Whether AirPlay protocol discovery is enabled.
 */
gboolean nd_config_get_ap_enabled (NdConfig *config);

/**
 * nd_config_set_wfd_p2p_enabled:
 * @config: An NdConfig instance
 * @enabled: Whether to enable WiFi Display P2P
 *
 * Sets whether WiFi Display P2P is enabled and saves to user config.
 */
void nd_config_set_wfd_p2p_enabled (NdConfig *config,
                                    gboolean  enabled);

/**
 * nd_config_set_wfd_mice_enabled:
 * @config: An NdConfig instance
 * @enabled: Whether to enable WiFi Display MICE
 *
 * Sets whether WiFi Display MICE is enabled and saves to user config.
 */
void nd_config_set_wfd_mice_enabled (NdConfig *config,
                                     gboolean  enabled);

/**
 * nd_config_set_cc_enabled:
 * @config: An NdConfig instance
 * @enabled: Whether to enable Chromecast
 *
 * Sets whether Chromecast discovery is enabled and saves to user config.
 */
void nd_config_set_cc_enabled (NdConfig *config,
                               gboolean  enabled);

/**
 * nd_config_set_ap_enabled:
 * @config: An NdConfig instance
 * @enabled: Whether to enable AirPlay protocol
 *
 * Sets whether AirPlay protocol discovery is enabled and saves to user config.
 */
void nd_config_set_ap_enabled (NdConfig *config,
                               gboolean  enabled);

G_END_DECLS
