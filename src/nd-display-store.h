/* nd-display-store.h — persistent per-display settings
 *
 * Remembers displays the user has interacted with and their preferences across
 * runs: chosen resolution, preferred streaming protocol, and the hardware
 * address (for Wake-on-LAN). Backed by a GKeyFile under the user config dir,
 * matching the daemon's NdConfig persistence.
 *
 * A single physical display can be reached over several protocols (Chromecast,
 * AirPlay protocol, Miracast), each advertising a different name, so entries are keyed by
 * a stable cross-protocol identity — the MAC address resolved from the display's
 * IP — with the human-readable name kept as an attribute. A caller still passes
 * whatever name it currently knows; the store resolves it (via the MAC, or a
 * remembered name) to the one canonical entry. Displays never seen online (no
 * MAC yet) fall back to being keyed by name.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib-object.h>

G_BEGIN_DECLS

#define ND_TYPE_DISPLAY_STORE (nd_display_store_get_type ())
G_DECLARE_FINAL_TYPE (NdDisplayStore, nd_display_store, ND, DISPLAY_STORE, GObject)

typedef struct
{
  guint   width;
  guint   height;
  gdouble framerate;
  gint    preferred_protocol;   /* NdSinkProtocol, or -1 for automatic (highest priority) */
  gchar  *mac;                  /* hardware address for Wake-on-LAN, or NULL */
  gchar  *last_ip;              /* last-seen address, or NULL */
  gchar  *name;                 /* human-readable display name, or NULL */
  gint   *protocols;            /* NdSinkProtocol values this display is reachable by, or NULL */
  gsize   n_protocols;          /* length of @protocols */
  gchar **identity;             /* stable identity tokens (AirPlay protocol pk, WFD MAC, CC id), or NULL */
  gsize   n_identity;           /* length of @identity */
} NdDisplaySettings;

void nd_display_settings_clear (NdDisplaySettings *settings);

NdDisplayStore *nd_display_store_new (void);

/* Look up @key. On TRUE, @out is filled (caller frees @out->mac/@out->last_ip
 * via nd_display_settings_clear). On FALSE the display is unknown. */
gboolean nd_display_store_load (NdDisplayStore    *self,
                                const gchar       *key,
                                NdDisplaySettings *out);

/* Save @settings for @key and flush to disk. */
void nd_display_store_save (NdDisplayStore          *self,
                            const gchar             *key,
                            const NdDisplaySettings *settings);

/* Update only the resolution / preferred protocol of an existing (or new) entry,
 * preserving the other fields. */
void nd_display_store_save_resolution (NdDisplayStore *self,
                                       const gchar    *key,
                                       guint           width,
                                       guint           height,
                                       gdouble         framerate);
void nd_display_store_save_protocol (NdDisplayStore *self,
                                     const gchar    *key,
                                     gint            protocol);
/* Record the set of protocols this display is reachable by (its abilities), so a
 * remembered display keeps its full capability set even while offline. */
void nd_display_store_save_protocols (NdDisplayStore *self,
                                      const gchar    *key,
                                      const gint     *protocols,
                                      gsize           n_protocols);
/* Record the display's stable identity tokens (from a sink's "matches"; the
 * unstable IP tokens are filtered out). Merged with any already stored — a
 * transient discovery drop must not erase a remembered identity. */
void nd_display_store_save_identity (NdDisplayStore      *self,
                                     const gchar         *key,
                                     const gchar * const *matches,
                                     gsize                n_matches);

/* Whether a live device (its raw sink "matches") is the same display as a saved
 * entry (its stored @identity). Compares only STABLE tokens — a different device
 * reusing an old IP shares the IP, so IPs are ignored. Returns TRUE (trust, and
 * inherit as before) unless BOTH sides carry stable tokens and none match; only
 * then is it provably a different device. A saved entry with no stored identity
 * (legacy) always corroborates, so upgrades never lose settings. Pure. */
gboolean nd_display_store_identity_corroborate (const gchar * const *stored,
                                                gsize                n_stored,
                                                const gchar * const *live,
                                                gsize                n_live);
/* Record that the display is currently reachable at @ip (and resolve+store its
 * MAC from the system neighbour table, for later Wake-on-LAN). */
void nd_display_store_note_online (NdDisplayStore *self,
                                   const gchar    *key,
                                   const gchar    *ip);

/* All remembered display keys (newly-allocated GStrv, NULL-terminated). A key is
 * opaque — use nd_display_store_load()'s @out->name for a human-readable title. */
GStrv nd_display_store_list (NdDisplayStore *self);
void nd_display_store_remove (NdDisplayStore *self,
                              const gchar    *key);

/* The canonical entry key a currently-online display (@name at @ip) maps to,
 * resolved by MAC (then remembered name), for matching against the keys from
 * nd_display_store_list(). Newly allocated; never creates an entry. */
gchar *nd_display_store_online_key (NdDisplayStore *self,
                                    const gchar    *name,
                                    const gchar    *ip);

G_END_DECLS
