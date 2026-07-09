/* nd-display-store.h — persistent per-display settings
 *
 * Remembers displays the user has interacted with and their preferences across
 * runs: chosen resolution, preferred streaming protocol, and the hardware
 * address (for Wake-on-LAN). Backed by a GKeyFile under the user config dir,
 * matching the daemon's NdConfig persistence. Displays are keyed by their stable
 * human-readable name (the per-session sink UUID is not stable across runs).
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
/* Record that the display is currently reachable at @ip (and resolve+store its
 * MAC from the system neighbour table, for later Wake-on-LAN). */
void nd_display_store_note_online (NdDisplayStore *self,
                                   const gchar    *key,
                                   const gchar    *ip);

/* All remembered display keys (newly-allocated GStrv, NULL-terminated). */
GStrv nd_display_store_list (NdDisplayStore *self);
void nd_display_store_remove (NdDisplayStore *self,
                              const gchar    *key);

G_END_DECLS
