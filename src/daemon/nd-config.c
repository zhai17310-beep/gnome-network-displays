/* nd-config.c
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "gnome-network-displays-config.h"
#include "nd-config.h"

#include <string.h>

#define CONFIG_GROUP "Protocols"
#define CONFIG_FILENAME "config.ini"
#define CONFIG_DIR "gnome-network-displays"

struct _NdConfig
{
  GObject  parent_instance;

  gboolean wfd_p2p_enabled;
  gboolean wfd_mice_enabled;
  gboolean cc_enabled;
  gboolean ap_enabled;

  gint    *protocol_order;    /* NdSinkProtocol, most preferred first; NULL = built-in */
  gsize    n_protocol_order;
};

G_DEFINE_TYPE (NdConfig, nd_config, G_TYPE_OBJECT)

static void
nd_config_load_from_file (NdConfig    *self,
                          const gchar *path)
{
  g_autoptr(GKeyFile) keyfile = NULL;
  g_autoptr(GError) error = NULL;
  gboolean value;

  if (!g_file_test (path, G_FILE_TEST_EXISTS))
    return;

  keyfile = g_key_file_new ();

  if (!g_key_file_load_from_file (keyfile, path, G_KEY_FILE_NONE, &error))
    {
      g_warning ("NdConfig: Failed to load config from %s: %s", path, error->message);
      return;
    }

  g_debug ("NdConfig: Loading config from %s", path);

  /* WfdP2pEnabled */
  value = g_key_file_get_boolean (keyfile, CONFIG_GROUP, "WfdP2pEnabled", &error);
  if (error == NULL)
    {
      self->wfd_p2p_enabled = value;
      g_debug ("NdConfig:   WfdP2pEnabled = %s", value ? "true" : "false");
    }
  g_clear_error (&error);

  /* WfdMiceEnabled */
  value = g_key_file_get_boolean (keyfile, CONFIG_GROUP, "WfdMiceEnabled", &error);
  if (error == NULL)
    {
      self->wfd_mice_enabled = value;
      g_debug ("NdConfig:   WfdMiceEnabled = %s", value ? "true" : "false");
    }
  g_clear_error (&error);

  /* CcEnabled */
  value = g_key_file_get_boolean (keyfile, CONFIG_GROUP, "CcEnabled", &error);
  if (error == NULL)
    {
      self->cc_enabled = value;
      g_debug ("NdConfig:   CcEnabled = %s", value ? "true" : "false");
    }
  g_clear_error (&error);

  /* ApEnabled */
  value = g_key_file_get_boolean (keyfile, CONFIG_GROUP, "ApEnabled", &error);
  if (error == NULL)
    {
      self->ap_enabled = value;
      g_debug ("NdConfig:   ApEnabled = %s", value ? "true" : "false");
    }
  g_clear_error (&error);

  /* ProtocolOrder: an integer list of NdSinkProtocol values, most preferred
   * first. Absent (or empty) leaves the built-in priority in effect. */
  {
    gsize n = 0;
    g_autofree gint *order = g_key_file_get_integer_list (keyfile, CONFIG_GROUP,
                                                          "ProtocolOrder", &n, &error);
    if (error == NULL)
      {
        g_clear_pointer (&self->protocol_order, g_free);
        self->protocol_order = g_steal_pointer (&order);
        self->n_protocol_order = n;
        g_debug ("NdConfig:   ProtocolOrder = %" G_GSIZE_FORMAT " entries", n);
      }
    g_clear_error (&error);
  }
}

static void
nd_config_load (NdConfig *self)
{
  g_autofree gchar *user_config = NULL;
  g_autofree gchar *admin_config = NULL;
  g_autofree gchar *distro_config = NULL;

  /* Build config file paths */

  /* Distro defaults: /usr/share/gnome-network-displays/config.ini */
  distro_config = g_build_filename (DATADIR, CONFIG_DIR, CONFIG_FILENAME, NULL);

  /* Admin settings: /etc/gnome-network-displays/config.ini */
  admin_config = g_build_filename (SYSCONFDIR, CONFIG_DIR, CONFIG_FILENAME, NULL);

  /* User settings: ~/.config/gnome-network-displays/config.ini */
  user_config = g_build_filename (g_get_user_config_dir (), CONFIG_DIR, CONFIG_FILENAME, NULL);

  g_debug ("NdConfig: Config search paths:");
  g_debug ("NdConfig:   Distro: %s", distro_config);
  g_debug ("NdConfig:   Admin:  %s", admin_config);
  g_debug ("NdConfig:   User:   %s", user_config);

  /* Load in order: distro -> admin -> user (later overrides earlier) */
  nd_config_load_from_file (self, distro_config);
  nd_config_load_from_file (self, admin_config);
  nd_config_load_from_file (self, user_config);
}

static void
nd_config_init (NdConfig *self)
{
  /* Defaults: all protocols enabled */
  self->wfd_p2p_enabled = TRUE;
  self->wfd_mice_enabled = TRUE;
  self->cc_enabled = TRUE;
  self->ap_enabled = TRUE;
}

static void
nd_config_constructed (GObject *object)
{
  NdConfig *self = ND_CONFIG (object);

  G_OBJECT_CLASS (nd_config_parent_class)->constructed (object);

  nd_config_load (self);
}

static void
nd_config_finalize (GObject *object)
{
  NdConfig *self = ND_CONFIG (object);

  g_clear_pointer (&self->protocol_order, g_free);

  G_OBJECT_CLASS (nd_config_parent_class)->finalize (object);
}

static void
nd_config_class_init (NdConfigClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->constructed = nd_config_constructed;
  object_class->finalize = nd_config_finalize;
}

NdConfig *
nd_config_new (void)
{
  return g_object_new (ND_TYPE_CONFIG, NULL);
}

gboolean
nd_config_get_wfd_p2p_enabled (NdConfig *config)
{
  g_return_val_if_fail (ND_IS_CONFIG (config), TRUE);
  return config->wfd_p2p_enabled;
}

gboolean
nd_config_get_wfd_mice_enabled (NdConfig *config)
{
  g_return_val_if_fail (ND_IS_CONFIG (config), TRUE);
  return config->wfd_mice_enabled;
}

gboolean
nd_config_get_cc_enabled (NdConfig *config)
{
  g_return_val_if_fail (ND_IS_CONFIG (config), TRUE);
  return config->cc_enabled;
}

gboolean
nd_config_get_ap_enabled (NdConfig *config)
{
  g_return_val_if_fail (ND_IS_CONFIG (config), TRUE);
  return config->ap_enabled;
}

static gchar *
nd_config_get_user_config_path (void)
{
  return g_build_filename (g_get_user_config_dir (), CONFIG_DIR, CONFIG_FILENAME, NULL);
}

static void
nd_config_save_to_user_file (NdConfig *self)
{
  g_autoptr(GKeyFile) keyfile = NULL;
  g_autoptr(GError) error = NULL;
  g_autofree gchar *user_config = NULL;
  g_autofree gchar *user_config_dir = NULL;

  user_config = nd_config_get_user_config_path ();
  user_config_dir = g_build_filename (g_get_user_config_dir (), CONFIG_DIR, NULL);

  /* Ensure the config directory exists */
  if (g_mkdir_with_parents (user_config_dir, 0755) != 0)
    {
      g_warning ("NdConfig: Failed to create config directory %s", user_config_dir);
      return;
    }

  keyfile = g_key_file_new ();

  /* Try to load existing file to preserve any unknown keys */
  if (g_file_test (user_config, G_FILE_TEST_EXISTS))
    g_key_file_load_from_file (keyfile, user_config, G_KEY_FILE_KEEP_COMMENTS, NULL);

  /* Set protocol values */
  g_key_file_set_boolean (keyfile, CONFIG_GROUP, "WfdP2pEnabled", self->wfd_p2p_enabled);
  g_key_file_set_boolean (keyfile, CONFIG_GROUP, "WfdMiceEnabled", self->wfd_mice_enabled);
  g_key_file_set_boolean (keyfile, CONFIG_GROUP, "CcEnabled", self->cc_enabled);
  g_key_file_set_boolean (keyfile, CONFIG_GROUP, "ApEnabled", self->ap_enabled);

  /* An empty order means "built-in": remove the key rather than write an empty
   * list, so a reset config is indistinguishable from a fresh one. */
  if (self->n_protocol_order > 0)
    g_key_file_set_integer_list (keyfile, CONFIG_GROUP, "ProtocolOrder",
                                 self->protocol_order, self->n_protocol_order);
  else
    g_key_file_remove_key (keyfile, CONFIG_GROUP, "ProtocolOrder", NULL);

  g_debug ("NdConfig: Saving values - WfdP2p=%s, WfdMice=%s, Cc=%s, Ap=%s",
           self->wfd_p2p_enabled ? "true" : "false",
           self->wfd_mice_enabled ? "true" : "false",
           self->cc_enabled ? "true" : "false",
           self->ap_enabled ? "true" : "false");

  /* Save to file */
  if (!g_key_file_save_to_file (keyfile, user_config, &error))
    {
      g_warning ("NdConfig: Failed to save config to %s: %s", user_config, error->message);
      return;
    }

  g_debug ("NdConfig: Saved config to %s", user_config);
}

void
nd_config_set_wfd_p2p_enabled (NdConfig *config,
                               gboolean  enabled)
{
  g_return_if_fail (ND_IS_CONFIG (config));

  if (config->wfd_p2p_enabled == enabled)
    return;

  g_debug ("NdConfig: Setting WfdP2pEnabled = %s (was %s)",
           enabled ? "true" : "false",
           config->wfd_p2p_enabled ? "true" : "false");

  config->wfd_p2p_enabled = enabled;
  nd_config_save_to_user_file (config);
}

void
nd_config_set_wfd_mice_enabled (NdConfig *config,
                                gboolean  enabled)
{
  g_return_if_fail (ND_IS_CONFIG (config));

  if (config->wfd_mice_enabled == enabled)
    return;

  g_debug ("NdConfig: Setting WfdMiceEnabled = %s (was %s)",
           enabled ? "true" : "false",
           config->wfd_mice_enabled ? "true" : "false");

  config->wfd_mice_enabled = enabled;
  nd_config_save_to_user_file (config);
}

void
nd_config_set_cc_enabled (NdConfig *config,
                          gboolean  enabled)
{
  g_return_if_fail (ND_IS_CONFIG (config));

  if (config->cc_enabled == enabled)
    return;

  g_debug ("NdConfig: Setting CcEnabled = %s (was %s)",
           enabled ? "true" : "false",
           config->cc_enabled ? "true" : "false");

  config->cc_enabled = enabled;
  nd_config_save_to_user_file (config);
}

void
nd_config_set_ap_enabled (NdConfig *config,
                          gboolean  enabled)
{
  g_return_if_fail (ND_IS_CONFIG (config));

  if (config->ap_enabled == enabled)
    return;

  g_debug ("NdConfig: Setting ApEnabled = %s (was %s)",
           enabled ? "true" : "false",
           config->ap_enabled ? "true" : "false");

  config->ap_enabled = enabled;
  nd_config_save_to_user_file (config);
}

const gint *
nd_config_get_protocol_order (NdConfig *config,
                              gsize    *n_order)
{
  g_return_val_if_fail (ND_IS_CONFIG (config), NULL);

  if (n_order != NULL)
    *n_order = config->n_protocol_order;

  return config->protocol_order;
}

static gboolean
protocol_order_equal (const gint *a, gsize na, const gint *b, gsize nb)
{
  if (na != nb)
    return FALSE;

  return na == 0 || memcmp (a, b, na * sizeof (gint)) == 0;
}

void
nd_config_set_protocol_order (NdConfig   *config,
                              const gint *order,
                              gsize       n_order)
{
  g_return_if_fail (ND_IS_CONFIG (config));
  g_return_if_fail (n_order == 0 || order != NULL);

  if (protocol_order_equal (config->protocol_order, config->n_protocol_order,
                            order, n_order))
    return;

  g_debug ("NdConfig: Setting ProtocolOrder = %" G_GSIZE_FORMAT " entries", n_order);

  g_clear_pointer (&config->protocol_order, g_free);
  config->n_protocol_order = 0;

  if (n_order > 0)
    {
      config->protocol_order = g_memdup2 (order, n_order * sizeof (gint));
      config->n_protocol_order = n_order;
    }

  nd_config_save_to_user_file (config);
}
