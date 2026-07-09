/* nd-display-store.c — persistent per-display settings (GKeyFile)
 *
 * See nd-display-store.h.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "gnome-network-displays-config.h"
#include "nd-display-store.h"

#include <gio/gio.h>

struct _NdDisplayStore
{
  GObject   parent_instance;

  GKeyFile *keyfile;
  gchar    *path;
};

G_DEFINE_TYPE (NdDisplayStore, nd_display_store, G_TYPE_OBJECT)

void
nd_display_settings_clear (NdDisplaySettings *settings)
{
  if (!settings)
    return;
  g_clear_pointer (&settings->mac, g_free);
  g_clear_pointer (&settings->last_ip, g_free);
}

static void
nd_display_store_finalize (GObject *object)
{
  NdDisplayStore *self = ND_DISPLAY_STORE (object);

  g_clear_pointer (&self->keyfile, g_key_file_free);
  g_clear_pointer (&self->path, g_free);

  G_OBJECT_CLASS (nd_display_store_parent_class)->finalize (object);
}

static void
nd_display_store_class_init (NdDisplayStoreClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = nd_display_store_finalize;
}

static void
nd_display_store_init (NdDisplayStore *self)
{
  self->keyfile = g_key_file_new ();
  self->path = g_build_filename (g_get_user_config_dir (), "gnome-network-displays",
                                 "displays.ini", NULL);

  if (!g_key_file_load_from_file (self->keyfile, self->path, G_KEY_FILE_KEEP_COMMENTS, NULL))
    g_debug ("NdDisplayStore: no saved displays at %s (yet)", self->path);
}

NdDisplayStore *
nd_display_store_new (void)
{
  return g_object_new (ND_TYPE_DISPLAY_STORE, NULL);
}

static void
nd_display_store_flush (NdDisplayStore *self)
{
  g_autofree gchar *dir = g_path_get_dirname (self->path);

  g_autoptr(GError) error = NULL;

  g_mkdir_with_parents (dir, 0755);
  if (!g_key_file_save_to_file (self->keyfile, self->path, &error))
    g_warning ("NdDisplayStore: could not save %s: %s", self->path, error->message);
}

gboolean
nd_display_store_load (NdDisplayStore *self, const gchar *key, NdDisplaySettings *out)
{
  g_return_val_if_fail (ND_IS_DISPLAY_STORE (self), FALSE);
  g_return_val_if_fail (key && out, FALSE);

  if (!g_key_file_has_group (self->keyfile, key))
    return FALSE;

  out->width = g_key_file_get_integer (self->keyfile, key, "width", NULL);
  out->height = g_key_file_get_integer (self->keyfile, key, "height", NULL);
  out->framerate = g_key_file_get_double (self->keyfile, key, "framerate", NULL);
  if (g_key_file_has_key (self->keyfile, key, "protocol", NULL))
    out->preferred_protocol = g_key_file_get_integer (self->keyfile, key, "protocol", NULL);
  else
    out->preferred_protocol = -1;
  out->mac = g_key_file_get_string (self->keyfile, key, "mac", NULL);
  out->last_ip = g_key_file_get_string (self->keyfile, key, "last-ip", NULL);
  return TRUE;
}

void
nd_display_store_save (NdDisplayStore *self, const gchar *key, const NdDisplaySettings *settings)
{
  g_return_if_fail (ND_IS_DISPLAY_STORE (self));
  g_return_if_fail (key && settings);

  g_key_file_set_integer (self->keyfile, key, "width", settings->width);
  g_key_file_set_integer (self->keyfile, key, "height", settings->height);
  g_key_file_set_double (self->keyfile, key, "framerate", settings->framerate);
  if (settings->preferred_protocol >= 0)
    g_key_file_set_integer (self->keyfile, key, "protocol", settings->preferred_protocol);
  else
    g_key_file_remove_key (self->keyfile, key, "protocol", NULL);
  if (settings->mac)
    g_key_file_set_string (self->keyfile, key, "mac", settings->mac);
  if (settings->last_ip)
    g_key_file_set_string (self->keyfile, key, "last-ip", settings->last_ip);

  nd_display_store_flush (self);
}

void
nd_display_store_save_resolution (NdDisplayStore *self, const gchar *key,
                                  guint width, guint height, gdouble framerate)
{
  g_return_if_fail (ND_IS_DISPLAY_STORE (self));
  g_return_if_fail (key);

  g_key_file_set_integer (self->keyfile, key, "width", width);
  g_key_file_set_integer (self->keyfile, key, "height", height);
  g_key_file_set_double (self->keyfile, key, "framerate", framerate);
  nd_display_store_flush (self);
}

void
nd_display_store_save_protocol (NdDisplayStore *self, const gchar *key, gint protocol)
{
  g_return_if_fail (ND_IS_DISPLAY_STORE (self));
  g_return_if_fail (key);

  if (protocol >= 0)
    g_key_file_set_integer (self->keyfile, key, "protocol", protocol);
  else
    g_key_file_remove_key (self->keyfile, key, "protocol", NULL);
  nd_display_store_flush (self);
}

/* Best-effort MAC lookup for @ip from the kernel neighbour table, so a display
 * we have seen online can later be woken with a magic packet. */
static gchar *
resolve_mac_for_ip (const gchar *ip)
{
  g_autofree gchar *arp = NULL;

  g_auto(GStrv) lines = NULL;

  if (!ip || !g_file_get_contents ("/proc/net/arp", &arp, NULL, NULL))
    return NULL;

  lines = g_strsplit (arp, "\n", -1);
  for (guint i = 1; lines[i]; i++)
    {
      g_auto(GStrv) f = g_strsplit_set (lines[i], " \t", -1);
      guint n = 0;
      const gchar *fields[6] = { NULL, };

      for (guint j = 0; f[j]; j++)
        if (*f[j] && n < 6)
          fields[n++] = f[j];

      /* IP address, HW type, flags, HW address, mask, device */
      if (n >= 4 && g_strcmp0 (fields[0], ip) == 0 &&
          g_strcmp0 (fields[3], "00:00:00:00:00:00") != 0)
        return g_strdup (fields[3]);
    }
  return NULL;
}

void
nd_display_store_note_online (NdDisplayStore *self, const gchar *key, const gchar *ip)
{
  g_autofree gchar *mac = NULL;

  g_return_if_fail (ND_IS_DISPLAY_STORE (self));
  g_return_if_fail (key);

  if (ip)
    g_key_file_set_string (self->keyfile, key, "last-ip", ip);

  mac = resolve_mac_for_ip (ip);
  if (mac)
    g_key_file_set_string (self->keyfile, key, "mac", mac);

  nd_display_store_flush (self);
}

GStrv
nd_display_store_list (NdDisplayStore *self)
{
  g_return_val_if_fail (ND_IS_DISPLAY_STORE (self), NULL);

  return g_key_file_get_groups (self->keyfile, NULL);
}

void
nd_display_store_remove (NdDisplayStore *self, const gchar *key)
{
  g_return_if_fail (ND_IS_DISPLAY_STORE (self));
  g_return_if_fail (key);

  if (g_key_file_remove_group (self->keyfile, key, NULL))
    nd_display_store_flush (self);
}
