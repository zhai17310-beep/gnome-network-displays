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

  /* Stable identity tokens of the displays seen online this session, keyed by
   * BOTH their address and their (protocol-dependent) name, so a resolve can
   * find them however it was called. Fed by nd_display_store_note_identity().
   * Identity is the only cross-protocol token that is available while a display
   * is merely discovered — the neighbour table is not, because mDNS is
   * multicast and the kernel never learns the display's hardware address. */
  GHashTable *live_identity;    /* gchar* -> GStrv (owned) */
};

G_DEFINE_TYPE (NdDisplayStore, nd_display_store, G_TYPE_OBJECT)

void
nd_display_settings_clear (NdDisplaySettings *settings)
{
  if (!settings)
    return;
  g_clear_pointer (&settings->mac, g_free);
  g_clear_pointer (&settings->last_ip, g_free);
  g_clear_pointer (&settings->name, g_free);
  g_clear_pointer (&settings->protocols, g_free);
  settings->n_protocols = 0;
  g_clear_pointer (&settings->identity, g_strfreev);
  settings->n_identity = 0;
}

/* ---- identity helpers ---------------------------------------------------- */

/* Best-effort MAC lookup for @ip from the kernel neighbour table, so a display
 * we have seen online can later be woken with a magic packet. Lowercased. */
static gchar *
resolve_mac_for_ip (const gchar *ip)
{
  g_autofree gchar *arp = NULL;

  g_auto(GStrv) lines = NULL;

  if (!ip || !*ip || !g_file_get_contents ("/proc/net/arp", &arp, NULL, NULL))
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
        return g_ascii_strdown (fields[3], -1);
    }
  return NULL;
}

/* The human-readable name a group represents: its "name" attribute, or the group
 * key itself for a legacy name-keyed entry. */
static gchar *
group_display_name (NdDisplayStore *self, const gchar *group)
{
  gchar *name = g_key_file_get_string (self->keyfile, group, "name", NULL);

  return name ? name : g_strdup (group);
}

static gchar *
group_mac (NdDisplayStore *self, const gchar *group)
{
  g_autofree gchar *mac = g_key_file_get_string (self->keyfile, group, "mac", NULL);

  return mac ? g_ascii_strdown (mac, -1) : NULL;
}

/* Key of the group whose MAC equals @mac (lowercased), or NULL. */
static gchar *
find_key_by_mac (NdDisplayStore *self, const gchar *mac)
{
  g_auto(GStrv) groups = NULL;

  if (!mac)
    return NULL;

  groups = g_key_file_get_groups (self->keyfile, NULL);
  for (guint i = 0; groups && groups[i]; i++)
    {
      g_autofree gchar *m = group_mac (self, groups[i]);

      if (m && g_strcmp0 (m, mac) == 0)
        return g_strdup (groups[i]);
    }
  return NULL;
}

/* Key of the group whose stored identity shares a STABLE token with @live, or
 * NULL. IP addresses appear in both the stored identity and the live tokens but
 * are NOT identity — an address is recycled — so they are skipped on both sides.
 * A legacy entry with no stored identity simply never matches here and falls
 * through to the weaker chain, exactly as before. */
static gchar *
find_key_by_identity (NdDisplayStore *self, const gchar * const *live, gsize n_live)
{
  g_auto(GStrv) groups = NULL;

  if (!live || n_live == 0)
    return NULL;

  groups = g_key_file_get_groups (self->keyfile, NULL);
  for (guint i = 0; groups && groups[i]; i++)
    {
      gsize n_stored = 0;
      g_auto(GStrv) stored = g_key_file_get_string_list (self->keyfile, groups[i],
                                                         "identity", &n_stored, NULL);

      for (gsize a = 0; a < n_stored; a++)
        {
          if (!stored[a] || !*stored[a] || g_hostname_is_ip_address (stored[a]))
            continue;

          for (gsize b = 0; b < n_live; b++)
            if (live[b] && *live[b] && !g_hostname_is_ip_address (live[b]) &&
                g_ascii_strcasecmp (stored[a], live[b]) == 0)
              return g_strdup (groups[i]);   /* the same physical display */
        }
    }
  return NULL;
}

/* Group matched by the tokens noted under @slot, or NULL. */
static gchar *
find_key_by_noted_identity (NdDisplayStore *self, const gchar *slot)
{
  GStrv tokens;

  if (!slot || !*slot)
    return NULL;

  tokens = g_hash_table_lookup (self->live_identity, slot);
  if (!tokens)
    return NULL;

  return find_key_by_identity (self, (const gchar * const *) tokens,
                               g_strv_length (tokens));
}

/* Key of the group identified by whatever we know of this display's live
 * identity, or NULL. This is the ONLY matcher that works for a display that is
 * merely discovered: the neighbour table is empty (mDNS is multicast) and the
 * name is protocol-dependent, so both of the weaker matchers can miss.
 *
 * Tokens are noted under both the address and the name, and BOTH are tried: a
 * different device that inherited this address overwrites the address slot, and
 * the name slot must still be able to find the right display (and vice versa). */
/* The slot for tokens noted under exactly this name AND address, or NULL. */
static gchar *
pair_slot (const gchar *name, const gchar *ip)
{
  if (!name || !*name || !ip || !*ip)
    return NULL;
  return g_strconcat (name, "\x1f", ip, NULL);
}

static gchar *
find_key_by_live_identity (NdDisplayStore *self, const gchar *name, const gchar *ip)
{
  g_autofree gchar *pair = pair_slot (name, ip);
  gchar *key;

  /* Noted under this very name and address: those are this display's tokens.
   * The address and name slots each hold whichever display was noted under
   * them last, which can be a different device. */
  if (pair && g_hash_table_contains (self->live_identity, pair))
    return find_key_by_noted_identity (self, pair);

  key = find_key_by_noted_identity (self, ip);
  return key ? key : find_key_by_noted_identity (self, name);
}

/* The live identity noted for this display (borrowed), or NULL. */
static const gchar * const *
live_tokens_for (NdDisplayStore *self, const gchar *name, const gchar *ip)
{
  g_autofree gchar *pair = pair_slot (name, ip);
  GStrv tokens = NULL;

  if (pair)
    tokens = g_hash_table_lookup (self->live_identity, pair);
  if (!tokens && ip && *ip)
    tokens = g_hash_table_lookup (self->live_identity, ip);
  if (!tokens && name && *name)
    tokens = g_hash_table_lookup (self->live_identity, name);
  return (const gchar * const *) tokens;
}

/* FALSE when @key's stored identity proves it belongs to a device other than
 * the live one: a name or an address alone must never pick such an entry. */
static gboolean
entry_may_be (NdDisplayStore *self, const gchar *key, const gchar *name, const gchar *ip)
{
  const gchar * const *live = live_tokens_for (self, name, ip);

  g_auto(GStrv) stored = NULL;
  gsize n_stored = 0;

  if (!live)
    return TRUE;

  stored = g_key_file_get_string_list (self->keyfile, key, "identity", &n_stored, NULL);
  return nd_display_store_identity_corroborate ((const gchar * const *) stored, n_stored,
                                                live, g_strv_length ((GStrv) live));
}

/* The key for a display no entry is known for: its name, unless a group of
* that name belongs to another device; then a key from its own identity. */
static gchar *
unclaimed_key (NdDisplayStore *self, const gchar *name, const gchar *ip)
{
  const gchar * const *live = live_tokens_for (self, name, ip);

  if (!g_key_file_has_group (self->keyfile, name) || entry_may_be (self, name, name, ip))
    return g_strdup (name);

  for (guint i = 0; live && live[i]; i++)
    if (*live[i] && !g_hostname_is_ip_address (live[i]))
      return g_strconcat ("id:", live[i], NULL);

  return g_strdup (name);
}

/* Key of the group whose display name equals @name, or NULL. */
static gchar *
find_key_by_name (NdDisplayStore *self, const gchar *name)
{
  g_auto(GStrv) groups = NULL;

  if (!name)
    return NULL;

  groups = g_key_file_get_groups (self->keyfile, NULL);
  for (guint i = 0; groups && groups[i]; i++)
    {
      g_autofree gchar *n = group_display_name (self, groups[i]);

      if (g_strcmp0 (n, name) == 0)
        return g_strdup (groups[i]);
    }
  return NULL;
}

/* Group key of the entry last seen at @ip, or NULL. Disambiguates same-named
 * displays when a live MAC is not available. */
static gchar *
find_key_by_last_ip (NdDisplayStore *self, const gchar *ip)
{
  g_auto(GStrv) groups = NULL;

  if (!ip || !*ip)
    return NULL;

  groups = g_key_file_get_groups (self->keyfile, NULL);
  for (guint i = 0; groups && groups[i]; i++)
    {
      g_autofree gchar *gip = g_key_file_get_string (self->keyfile, groups[i], "last-ip", NULL);

      if (g_strcmp0 (gip, ip) == 0)
        return g_strdup (groups[i]);
    }
  return NULL;
}

/* The group key for a MAC. Prefixed so a hardware address can never collide with
 * a legacy name-keyed group whose name happens to look like a MAC. */
static gchar *
mac_to_key (const gchar *mac)
{
  return g_strconcat ("mac:", mac, NULL);
}

/* Resolve (@name, @ip) to a canonical entry key. Prefers the MAC (from @ip, when
 * resolvable) so any protocol's name for one display maps to a single entry; else
 * this display's stable identity; else, when the IP is known, the entry last seen
 * at that IP (so two same-named displays are not confused); else a remembered
 * name; else @name itself. Never creates a group; the returned key may not exist
 * yet. Newly allocated. */
static gchar *
resolve_key (NdDisplayStore *self, const gchar *name, const gchar *ip)
{
  g_autofree gchar *mac = NULL;
  gchar *key;

  mac = resolve_mac_for_ip (ip);
  if (mac)
    {
      key = find_key_by_mac (self, mac);
      if (key)
        return key;
    }

  /* Identity: as definitive as the MAC, and — unlike the MAC — actually
   * available while the display is merely discovered (the neighbour table is
   * empty until we talk to it, because mDNS is multicast). Checked before
   * minting a mac: key so a display we already know does not get a SECOND entry
   * just because this is the first time we learned its hardware address. */
  key = find_key_by_live_identity (self, name, ip);
  if (key)
    return key;

  if (mac)
    return mac_to_key (mac);

  if (ip && *ip)
    {
      key = find_key_by_last_ip (self, ip);
      if (key)
        {
          g_autofree gchar *gname = group_display_name (self, key);

          /* Corroborate the name, as the read resolve does: an address is
           * recycled, so the entry last seen here can belong to a DIFFERENT
           * display — and writing through it would hijack and overwrite that
           * display's saved settings. */
          if (g_strcmp0 (gname, name) == 0 && entry_may_be (self, key, name, ip))
            return key;
          g_free (key);
        }
    }

  key = find_key_by_name (self, name);
  if (key && entry_may_be (self, key, name, ip))
    return key;
  g_free (key);

  return unclaimed_key (self, name, ip);
}

/* Union @key's integer list from @from into @to. The folded group is deleted
 * straight after, so a plain copy-if-absent would silently drop whichever side
 * lost — the abilities of both must survive. */
static void
merge_int_list_into (NdDisplayStore *self, const gchar *from, const gchar *to, const gchar *key)
{
  g_autofree gint *a = NULL;
  g_autofree gint *b = NULL;

  g_autoptr(GArray) merged = NULL;
  gsize na = 0, nb = 0;

  a = g_key_file_get_integer_list (self->keyfile, from, key, &na, NULL);
  if (!a || na == 0)
    return;

  b = g_key_file_get_integer_list (self->keyfile, to, key, &nb, NULL);
  merged = g_array_new (FALSE, FALSE, sizeof (gint));
  for (gsize i = 0; i < nb; i++)
    g_array_append_val (merged, b[i]);
  for (gsize i = 0; i < na; i++)
    {
      gboolean known = FALSE;

      for (guint j = 0; j < merged->len && !known; j++)
        known = (g_array_index (merged, gint, j) == a[i]);
      if (!known)
        g_array_append_val (merged, a[i]);
    }

  g_key_file_set_integer_list (self->keyfile, to, key, (gint *) merged->data, merged->len);
}

/* As above, for a string list (the identity tokens). */
static void
merge_str_list_into (NdDisplayStore *self, const gchar *from, const gchar *to, const gchar *key)
{
  g_auto(GStrv) a = NULL;
  g_auto(GStrv) b = NULL;
  g_autoptr(GPtrArray) merged = NULL;

  a = g_key_file_get_string_list (self->keyfile, from, key, NULL, NULL);
  if (!a || !a[0])
    return;

  b = g_key_file_get_string_list (self->keyfile, to, key, NULL, NULL);
  merged = g_ptr_array_new_with_free_func (g_free);
  for (guint i = 0; b && b[i]; i++)
    g_ptr_array_add (merged, g_strdup (b[i]));
  for (guint i = 0; a[i]; i++)
    {
      gboolean known = FALSE;

      for (guint j = 0; j < merged->len && !known; j++)
        known = (g_ascii_strcasecmp (a[i], g_ptr_array_index (merged, j)) == 0);
      if (!known)
        g_ptr_array_add (merged, g_strdup (a[i]));
    }

  g_key_file_set_string_list (self->keyfile, to, key,
                              (const gchar * const *) merged->pdata, merged->len);
}

/* Resolve (@name, @ip) to an EXISTING entry, for a READ.
 *
 * Unlike resolve_key() this never mints a key: a read must not resolve to a
 * group that does not exist, nor to one just created and still empty — it would
 * report the display as having no remembered settings at all. Prefers the MAC
 * (definitive), then the address the entry was last seen at, and finally the
 * remembered name.
 *
 * The last-address hit is only accepted when that entry carries this @name too:
 * a display that inherited a recycled DHCP lease must not read the settings of
 * whichever display used to hold it. Two displays that DO share a name are still
 * told apart, because they differ by address.
 *
 * And when this display's hardware address IS known but no entry claims it, the
 * weaker name/address fallbacks must not match an entry that carries some OTHER
 * address: that is provably a different device. Only an entry with NO address at
 * all can still be this display — its legacy, pre-identity record. Without this,
 * an unsaved display would resolve to a same-named saved display's entry and be
 * reported as saved. */
static gchar *
resolve_key_read (NdDisplayStore *self, const gchar *name, const gchar *ip)
{
  g_autofree gchar *mac = NULL;
  gboolean known_mac;
  gchar *key;

  /* With no live address, @name is a canonical entry key straight from
   * nd_display_store_list() (the offline list, and forgetting from it). If it
   * names a group, that group IS the entry — do NOT re-resolve it by name: a
   * DIFFERENT group whose "name" attribute happens to equal this key would be
   * returned instead, and forgetting one display would delete another. */
  if ((!ip || !*ip) && g_key_file_has_group (self->keyfile, name))
    return g_strdup (name);

  mac = resolve_mac_for_ip (ip);
  if (mac)
    {
      key = find_key_by_mac (self, mac);
      if (key)
        return key;   /* definitive */
    }
  known_mac = (mac != NULL);

  /* Identity: equally definitive, and (unlike the MAC) actually available for a
   * display that is only discovered. Without this, a display presented under one
   * protocol's name cannot reach the entry saved under another's — so it reads as
   * unsaved while ALSO being drawn as an offline saved row. Checked ahead of the
   * name/address fallbacks, which are the ones that get this wrong. */
  key = find_key_by_live_identity (self, name, ip);
  if (key)
    return key;

  if (ip && *ip)
    {
      key = find_key_by_last_ip (self, ip);
      if (key)
        {
          g_autofree gchar *gname = group_display_name (self, key);
          g_autofree gchar *gmac = known_mac ? group_mac (self, key) : NULL;

          if (g_strcmp0 (gname, name) == 0 && gmac == NULL &&
              entry_may_be (self, key, name, ip))
            return key;
          g_free (key);   /* a recycled address, or provably a different device */
        }
    }

  key = find_key_by_name (self, name);
  if (key)
    {
      g_autofree gchar *gmac = known_mac ? group_mac (self, key) : NULL;

      if (gmac == NULL && entry_may_be (self, key, name, ip))
        return key;
      g_free (key);   /* a different device that merely shares the name */
    }

  return unclaimed_key (self, name, ip);
}

/* Copy width/height/framerate/protocol from @from into @to for any key @to does
 * not already have, and UNION the list-valued keys, so merging a stale duplicate
 * keeps the user's settings. @from is removed right after, so anything not
 * carried across here is destroyed. */
static void
merge_settings_into (NdDisplayStore *self, const gchar *from, const gchar *to)
{
  const gchar *ints[] = { "width", "height", "protocol", NULL };

  for (guint i = 0; ints[i]; i++)
    if (g_key_file_has_key (self->keyfile, from, ints[i], NULL) &&
        !g_key_file_has_key (self->keyfile, to, ints[i], NULL))
      g_key_file_set_integer (self->keyfile, to, ints[i],
                              g_key_file_get_integer (self->keyfile, from, ints[i], NULL));

  if (g_key_file_has_key (self->keyfile, from, "framerate", NULL) &&
      !g_key_file_has_key (self->keyfile, to, "framerate", NULL))
    g_key_file_set_double (self->keyfile, to, "framerate",
                           g_key_file_get_double (self->keyfile, from, "framerate", NULL));

  merge_int_list_into (self, from, to, "protocols");
  merge_str_list_into (self, from, to, "identity");
}

/* Fold every group that is provably the same physical display as @key into it,
 * then delete it — collapsing duplicates saved under different protocol names in
 * earlier sessions. "Provably the same" means the same MAC (definitive), or a
 * legacy entry with no MAC last seen at the same @ip AND carrying the same @name.
 * A group with a DIFFERENT MAC is a different display even if it shares a name or
 * IP; a no-MAC group needs both address and name to agree, as an address can be
 * recycled by a different display (destroying it) and two displays can share a
 * name. */
static gboolean
consolidate_into (NdDisplayStore *self, const gchar *key, const gchar *mac, const gchar *ip,
                  const gchar *name)
{
  g_auto(GStrv) groups = NULL;
  gboolean merged = FALSE;

  groups = g_key_file_get_groups (self->keyfile, NULL);
  for (guint i = 0; groups && groups[i]; i++)
    {
      g_autofree gchar *gmac = NULL;
      g_autofree gchar *gip = NULL;
      g_autofree gchar *gname = NULL;

      if (g_strcmp0 (groups[i], key) == 0)
        continue;

      gmac = group_mac (self, groups[i]);
      gip = g_key_file_get_string (self->keyfile, groups[i], "last-ip", NULL);
      gname = group_display_name (self, groups[i]);

      if ((mac && gmac && g_strcmp0 (gmac, mac) == 0) ||
          (!gmac && ip && *ip && g_strcmp0 (gip, ip) == 0 &&
           g_strcmp0 (gname, name) == 0))
        {
          merge_settings_into (self, groups[i], key);
          g_key_file_remove_group (self->keyfile, groups[i], NULL);
          merged = TRUE;
        }
    }
  return merged;
}

/* One-time startup cleanup: fold a legacy no-MAC group saved under @name into
 * the MAC-keyed @canonical entry. A no-MAC group that shares a MAC-keyed
 * display's name is a pre-identity duplicate of it. A group that has its own MAC
 * is a different device and is left alone. */
static gboolean
fold_name_duplicates_into (NdDisplayStore *self, const gchar *canonical, const gchar *name)
{
  g_auto(GStrv) groups = NULL;
  gboolean merged = FALSE;

  if (!name || !*name)
    return FALSE;

  groups = g_key_file_get_groups (self->keyfile, NULL);
  for (guint i = 0; groups && groups[i]; i++)
    {
      g_autofree gchar *gmac = NULL;
      g_autofree gchar *gname = NULL;

      if (g_strcmp0 (groups[i], canonical) == 0)
        continue;

      gmac = group_mac (self, groups[i]);
      if (gmac)
        continue;   /* has its own MAC → a different device */

      gname = group_display_name (self, groups[i]);
      if (g_strcmp0 (gname, name) == 0)
        {
          merge_settings_into (self, groups[i], canonical);
          g_key_file_remove_group (self->keyfile, groups[i], NULL);
          merged = TRUE;
        }
    }
  return merged;
}

/* ---- lifecycle ----------------------------------------------------------- */

static void
nd_display_store_flush (NdDisplayStore *self)
{
  g_autofree gchar *dir = g_path_get_dirname (self->path);

  g_autoptr(GError) error = NULL;

  g_mkdir_with_parents (dir, 0755);
  if (!g_key_file_save_to_file (self->keyfile, self->path, &error))
    g_warning ("NdDisplayStore: could not save %s: %s", self->path, error->message);
}

/* Merge groups that already share a MAC (e.g. saved under different protocol
 * names before this identity scheme existed), keeping the MAC-keyed one. */
static void
nd_display_store_reconcile (NdDisplayStore *self)
{
  g_auto(GStrv) groups = NULL;
  gboolean changed = FALSE;

  groups = g_key_file_get_groups (self->keyfile, NULL);
  for (guint i = 0; groups && groups[i]; i++)
    {
      g_autofree gchar *mac = NULL;
      g_autofree gchar *canonical = NULL;
      g_autofree gchar *name = NULL;

      /* Skip groups already merged away in an earlier iteration. */
      if (!g_key_file_has_group (self->keyfile, groups[i]))
        continue;

      mac = group_mac (self, groups[i]);
      if (!mac)
        continue;

      /* Canonical key for this MAC is the "mac:" key; migrate a name-keyed entry
       * to it and fold in any other group with the same MAC. */
      canonical = mac_to_key (mac);
      name = group_display_name (self, groups[i]);

      if (g_strcmp0 (groups[i], canonical) != 0)
        {
          merge_settings_into (self, groups[i], canonical);
          if (!g_key_file_has_key (self->keyfile, canonical, "name", NULL))
            g_key_file_set_string (self->keyfile, canonical, "name", name);
          g_key_file_set_string (self->keyfile, canonical, "mac", mac);
          if (g_key_file_has_key (self->keyfile, groups[i], "last-ip", NULL))
            {
              g_autofree gchar *ip = g_key_file_get_string (self->keyfile, groups[i], "last-ip", NULL);
              g_key_file_set_string (self->keyfile, canonical, "last-ip", ip);
            }
          g_key_file_remove_group (self->keyfile, groups[i], NULL);
          changed = TRUE;
        }

      /* Only when something actually moved — this runs at startup, and an
      * unconditional flush would rewrite displays.ini on every launch. */
      changed |= consolidate_into (self, canonical, mac, NULL, name);
      changed |= fold_name_duplicates_into (self, canonical, name);
    }

  if (changed)
    nd_display_store_flush (self);
}

static void
nd_display_store_finalize (GObject *object)
{
  NdDisplayStore *self = ND_DISPLAY_STORE (object);

  g_clear_pointer (&self->keyfile, g_key_file_free);
  g_clear_pointer (&self->path, g_free);
  g_clear_pointer (&self->live_identity, g_hash_table_unref);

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
  self->live_identity = g_hash_table_new_full (g_str_hash, g_str_equal,
                                               g_free, (GDestroyNotify) g_strfreev);
  self->path = g_build_filename (g_get_user_config_dir (), "gnome-network-displays",
                                 "displays.ini", NULL);

  if (!g_key_file_load_from_file (self->keyfile, self->path, G_KEY_FILE_KEEP_COMMENTS, NULL))
    g_debug ("NdDisplayStore: no saved displays at %s (yet)", self->path);
  else
    nd_display_store_reconcile (self);
}

NdDisplayStore *
nd_display_store_new (void)
{
  return g_object_new (ND_TYPE_DISPLAY_STORE, NULL);
}

/* ---- public API ---------------------------------------------------------- */

gboolean
nd_display_store_load (NdDisplayStore *self, const gchar *key,
                       const gchar *ip, NdDisplaySettings *out)
{
  g_autofree gchar *rk = NULL;

  g_return_val_if_fail (ND_IS_DISPLAY_STORE (self), FALSE);
  g_return_val_if_fail (key && out, FALSE);

  /* @key may be a display name (streaming path) or a real entry key (from
   * nd_display_store_list); resolve it to the canonical group either way. When
   * @ip is known it disambiguates two displays that share a name — resolving by
   * name alone would return the wrong one's settings. A read resolves only to an
   * EXISTING entry (never mints one), so a display is not reported as having no
   * remembered settings just because its canonical key is new. */
  rk = resolve_key_read (self, key, ip);
  if (!g_key_file_has_group (self->keyfile, rk))
    return FALSE;

  out->width = g_key_file_get_integer (self->keyfile, rk, "width", NULL);
  out->height = g_key_file_get_integer (self->keyfile, rk, "height", NULL);
  out->framerate = g_key_file_get_double (self->keyfile, rk, "framerate", NULL);
  if (g_key_file_has_key (self->keyfile, rk, "protocol", NULL))
    out->preferred_protocol = g_key_file_get_integer (self->keyfile, rk, "protocol", NULL);
  else
    out->preferred_protocol = -1;
  out->mac = g_key_file_get_string (self->keyfile, rk, "mac", NULL);
  out->last_ip = g_key_file_get_string (self->keyfile, rk, "last-ip", NULL);
  out->name = group_display_name (self, rk);
  out->protocols = g_key_file_get_integer_list (self->keyfile, rk, "protocols",
                                                &out->n_protocols, NULL);
  out->identity = g_key_file_get_string_list (self->keyfile, rk, "identity",
                                              &out->n_identity, NULL);
  return TRUE;
}

void
nd_display_store_save (NdDisplayStore *self, const gchar *key, const gchar *ip,
                       const NdDisplaySettings *settings)
{
  g_autofree gchar *rk = NULL;

  g_return_if_fail (ND_IS_DISPLAY_STORE (self));
  g_return_if_fail (key && settings);

  rk = resolve_key (self, key, ip);

  g_key_file_set_integer (self->keyfile, rk, "width", settings->width);
  g_key_file_set_integer (self->keyfile, rk, "height", settings->height);
  g_key_file_set_double (self->keyfile, rk, "framerate", settings->framerate);
  if (settings->preferred_protocol >= 0)
    g_key_file_set_integer (self->keyfile, rk, "protocol", settings->preferred_protocol);
  else
    g_key_file_remove_key (self->keyfile, rk, "protocol", NULL);
  if (settings->mac)
    g_key_file_set_string (self->keyfile, rk, "mac", settings->mac);
  if (settings->last_ip)
    g_key_file_set_string (self->keyfile, rk, "last-ip", settings->last_ip);
  if (settings->name)
    g_key_file_set_string (self->keyfile, rk, "name", settings->name);
  if (settings->protocols && settings->n_protocols)
    g_key_file_set_integer_list (self->keyfile, rk, "protocols",
                                 settings->protocols, settings->n_protocols);
  if (settings->identity && settings->n_identity)
    g_key_file_set_string_list (self->keyfile, rk, "identity",
                                (const gchar * const *) settings->identity,
                                settings->n_identity);

  nd_display_store_flush (self);
}

void
nd_display_store_save_resolution (NdDisplayStore *self, const gchar *key, const gchar *ip,
                                  guint width, guint height, gdouble framerate)
{
  g_autofree gchar *rk = NULL;

  g_return_if_fail (ND_IS_DISPLAY_STORE (self));
  g_return_if_fail (key);

  rk = resolve_key (self, key, ip);
  g_key_file_set_integer (self->keyfile, rk, "width", width);
  g_key_file_set_integer (self->keyfile, rk, "height", height);
  g_key_file_set_double (self->keyfile, rk, "framerate", framerate);
  nd_display_store_flush (self);
}

void
nd_display_store_save_protocol (NdDisplayStore *self, const gchar *key, const gchar *ip,
                                gint protocol)
{
  g_autofree gchar *rk = NULL;

  g_return_if_fail (ND_IS_DISPLAY_STORE (self));
  g_return_if_fail (key);

  rk = resolve_key (self, key, ip);
  if (protocol >= 0)
    g_key_file_set_integer (self->keyfile, rk, "protocol", protocol);
  else
    g_key_file_remove_key (self->keyfile, rk, "protocol", NULL);
  nd_display_store_flush (self);
}

void
nd_display_store_save_protocols (NdDisplayStore *self, const gchar *key, const gchar *ip,
                                 const gint *protocols, gsize n_protocols)
{
  g_autofree gchar *rk = NULL;

  g_return_if_fail (ND_IS_DISPLAY_STORE (self));
  g_return_if_fail (key);

  rk = resolve_key (self, key, ip);
  if (protocols && n_protocols)
    g_key_file_set_integer_list (self->keyfile, rk, "protocols",
                                 (gint *) protocols, n_protocols);
  else
    g_key_file_remove_key (self->keyfile, rk, "protocols", NULL);
  nd_display_store_flush (self);
}

void
nd_display_store_save_identity (NdDisplayStore *self, const gchar *key, const gchar *ip,
                                const gchar * const *matches, gsize n_matches)
{
  g_autofree gchar *rk = NULL;

  g_auto(GStrv) existing = NULL;
  g_autoptr(GPtrArray) merged = NULL;
  gboolean added = FALSE;

  g_return_if_fail (ND_IS_DISPLAY_STORE (self));
  g_return_if_fail (key);

  if (!matches || !n_matches)
    return;   /* never erase: a transient discovery drop must not lose identity */

  /* Resolve with the IP so the MAC branch picks the right entry. Two displays
   * can share a name, and resolving by name alone could write one device's token
   * into the other's group — which would then corroborate both, defeating the
   * whole check. */
  rk = resolve_key (self, key, ip);

  /* Merge the new stable tokens with any already stored (union), so identity
   * only ever grows. The IP tokens are dropped: they are not a stable identity. */
  merged = g_ptr_array_new_with_free_func (g_free);
  existing = g_key_file_get_string_list (self->keyfile, rk, "identity", NULL, NULL);
  for (guint i = 0; existing && existing[i]; i++)
    g_ptr_array_add (merged, g_strdup (existing[i]));

  for (gsize i = 0; i < n_matches; i++)
    {
      gboolean dup = FALSE;

      if (!matches[i] || !*matches[i] || g_hostname_is_ip_address (matches[i]))
        continue;
      /* Case-insensitively, matching how identity_corroborate() compares, so a
       * differently-cased spelling of a token is not stored twice. */
      for (guint k = 0; k < merged->len; k++)
        if (g_ascii_strcasecmp (matches[i], g_ptr_array_index (merged, k)) == 0)
          {
            dup = TRUE;
            break;
          }
      if (!dup)
        {
          g_ptr_array_add (merged, g_strdup (matches[i]));
          added = TRUE;
        }
    }

  /* Nothing stable to store (e.g. a Chromecast with no id), or nothing new —
   * do not rewrite the file on every discovery update. */
  if (!added || merged->len == 0)
    return;

  g_key_file_set_string_list (self->keyfile, rk, "identity",
                              (const gchar * const *) merged->pdata, merged->len);
  nd_display_store_flush (self);
}

void
nd_display_store_note_identity (NdDisplayStore      *self,
                                const gchar         *name,
                                const gchar         *ip,
                                const gchar * const *matches,
                                gsize                n_matches)
{
  g_autoptr(GStrvBuilder) builder = NULL;

  g_auto(GStrv) tokens = NULL;

  g_return_if_fail (ND_IS_DISPLAY_STORE (self));

  if (!matches || n_matches == 0)
    return;

  builder = g_strv_builder_new ();
  for (gsize i = 0; i < n_matches; i++)
    if (matches[i] && *matches[i])
      g_strv_builder_add (builder, matches[i]);

  tokens = g_strv_builder_end (builder);
  if (!tokens || !tokens[0])
    return;

  /* Key by BOTH the address and the (protocol-dependent) name: a later resolve
   * may be handed either, and it is the same display regardless. */
  if (ip && *ip)
    g_hash_table_insert (self->live_identity, g_strdup (ip), g_strdupv (tokens));
  if (name && *name)
    g_hash_table_insert (self->live_identity, g_strdup (name), g_strdupv (tokens));
  if (ip && *ip && name && *name)
    g_hash_table_insert (self->live_identity, pair_slot (name, ip), g_strdupv (tokens));
}

/* Identity tokens come in kinds that cannot coincide across protocols (a P2P
 * MAC, a Cast id, an AirPlay protocol key), so two tokens of different kinds
 * prove nothing either way. Bare hex is told apart by length. */
static guint
identity_token_kind (const gchar *token)
{
  gsize len = strlen (token);
  gsize i;

  if (len == 17)
    {
      gboolean mac = TRUE;

      for (i = 0; i < len && mac; i++)
        mac = (i % 3 == 2) ? (token[i] == ':' || token[i] == '-') : g_ascii_isxdigit (token[i]);
      if (mac)
        return 1;
    }

  for (i = 0; i < len && g_ascii_isxdigit (token[i]); i++)
    ;
  if (i == len)
    return 100 + len;

  return 2;
}

gboolean
nd_display_store_identity_corroborate (const gchar * const *stored, gsize n_stored,
                                       const gchar * const *live, gsize n_live)
{
  gboolean common_kind = FALSE;

  for (gsize i = 0; i < n_stored; i++)
    {
      if (!stored || !stored[i] || !*stored[i] || g_hostname_is_ip_address (stored[i]))
        continue;
      for (gsize j = 0; j < n_live; j++)
        {
          if (!live || !live[j] || !*live[j] || g_hostname_is_ip_address (live[j]))
            continue;
          if (g_ascii_strcasecmp (stored[i], live[j]) == 0)
            return TRUE;   /* a shared stable token: the same physical display */
          if (identity_token_kind (stored[i]) == identity_token_kind (live[j]))
            common_kind = TRUE;
        }
    }

  /* Provably a different device only when both sides carry a stable token of
   * the same kind and none of them matches. Otherwise — a legacy entry with no
   * stored identity, a live device with no stable token (e.g. Chromecast
   * pre-id), or identity seen over different protocols — trust and inherit. */
  return !common_kind;
}

void
nd_display_store_note_online (NdDisplayStore *self, const gchar *name, const gchar *ip)
{
  g_autofree gchar *mac = NULL;
  g_autofree gchar *key = NULL;
  gboolean changed;

  g_return_if_fail (ND_IS_DISPLAY_STORE (self));
  g_return_if_fail (name);

  mac = resolve_mac_for_ip (ip);

  /* Canonical key: the MAC when a group already carries it, else this display's
   * stable identity, else a freshly minted mac: key, else a group already known
   * at this IP, else a remembered/plain name.
   *
   * Identity is consulted before minting a mac: key: a display we already know
   * (by its AirPlay/Cast/WFD token) must not gain a SECOND entry merely because
   * this is the first time its hardware address became readable. And it is
   * consulted before the name/address fallbacks because those are exactly the
   * ones that miss — the name is protocol-dependent. */
  if (mac)
    key = find_key_by_mac (self, mac);

  if (!key)
    key = find_key_by_live_identity (self, name, ip);

  if (!key && mac)
    key = mac_to_key (mac);

  if (!key)
    {
      if (ip && *ip)
        {
          key = find_key_by_last_ip (self, ip);
          if (key)
            {
              g_autofree gchar *gname = group_display_name (self, key);

              /* Corroborate the name before adopting the entry: an address is
               * recycled, so the group last seen here can belong to a DIFFERENT
               * display, and the update below would rename it and hijack that
               * display's saved settings. */
              if (g_strcmp0 (gname, name) != 0 || !entry_may_be (self, key, name, ip))
                g_clear_pointer (&key, g_free);
            }
        }
      if (!key)
        {
          key = find_key_by_name (self, name);
          if (key && !entry_may_be (self, key, name, ip))
            g_clear_pointer (&key, g_free);
        }
      if (!key)
        key = unclaimed_key (self, name, ip);
    }

  /* Fold any duplicate entries for this display (old protocol names, or a
   * name-keyed entry now that we know the MAC) into the canonical one. */
  changed = consolidate_into (self, key, mac, ip, name);

  /* consolidate_into() only adopts a no-MAC group that was last seen at THIS
   * address, so a legacy entry whose display has since moved (a new DHCP lease)
   * — or that predates last-ip entirely — is left behind. Now that the MAC
   * identifies the canonical entry, adopt it by name too, exactly as the startup
   * reconcile does. Without this the freshly minted mac: entry stays EMPTY, and
   * a load() resolving by MAC reads back none of the user's remembered settings.
   * A group carrying its own MAC is a different device and is left alone. */
  if (mac)
    changed |= fold_name_duplicates_into (self, key, name);

  /* Only write the name/IP/MAC (and flush) when they actually change, so this
   * can run on every sink update to keep the entry current without churn. */
  {
    g_autofree gchar *old_name = group_display_name (self, key);   /* key when no name attr */
    g_autofree gchar *old_ip = g_key_file_get_string (self->keyfile, key, "last-ip", NULL);
    g_autofree gchar *old_mac = group_mac (self, key);

    if (g_strcmp0 (old_name, name) != 0)
      {
        g_key_file_set_string (self->keyfile, key, "name", name);
        changed = TRUE;
      }
    if (ip && *ip && g_strcmp0 (old_ip, ip) != 0)
      {
        g_key_file_set_string (self->keyfile, key, "last-ip", ip);
        changed = TRUE;
      }
    if (mac && g_strcmp0 (old_mac, mac) != 0)
      {
        g_key_file_set_string (self->keyfile, key, "mac", mac);
        changed = TRUE;
      }
  }

  if (changed)
    nd_display_store_flush (self);
}

GStrv
nd_display_store_list (NdDisplayStore *self)
{
  g_return_val_if_fail (ND_IS_DISPLAY_STORE (self), NULL);

  return g_key_file_get_groups (self->keyfile, NULL);
}

gchar *
nd_display_store_online_key (NdDisplayStore *self, const gchar *name, const gchar *ip)
{
  g_return_val_if_fail (ND_IS_DISPLAY_STORE (self), NULL);

  return resolve_key (self, name, ip);
}

gboolean
nd_display_store_can_identify (NdDisplayStore *self, const gchar *ip)
{
  g_autofree gchar *mac = NULL;

  g_return_val_if_fail (ND_IS_DISPLAY_STORE (self), FALSE);

  /* The hardware address is only readable from the neighbour table while the
   * display is online. Callers ask BEFORE saving, so they never have to undo a
   * note_online() that may have ADOPTED an existing entry rather than created
   * one — undoing that would delete settings the user did not mean to lose. */
  mac = resolve_mac_for_ip (ip);
  return mac != NULL;
}

gboolean
nd_display_store_is_saved (NdDisplayStore *self, const gchar *key, const gchar *ip)
{
  g_autofree gchar *rk = NULL;

  g_return_val_if_fail (ND_IS_DISPLAY_STORE (self), FALSE);
  g_return_val_if_fail (key, FALSE);

  /* A read resolve: it must not mint a key, or an unsaved display would look
   * saved. The entry's existence IS the saved state. */
  rk = resolve_key_read (self, key, ip);
  return g_key_file_has_group (self->keyfile, rk);
}

void
nd_display_store_remove (NdDisplayStore *self, const gchar *key, const gchar *ip)
{
  g_autofree gchar *rk = NULL;

  g_return_if_fail (ND_IS_DISPLAY_STORE (self));
  g_return_if_fail (key);

  rk = resolve_key_read (self, key, ip);
  if (g_key_file_remove_group (self->keyfile, rk, NULL))
    nd_display_store_flush (self);
}
