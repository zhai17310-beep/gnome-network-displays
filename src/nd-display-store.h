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
 * via nd_display_settings_clear). On FALSE the display is unknown.
 *
 * @ip is the address the display is currently reachable at, or NULL. Pass it
 * whenever it is known: two displays can share a name, so resolving by name
 * alone would hand back the WRONG one's settings. With @ip the entry resolves by
 * MAC (definitive), else by the address it was last seen at. Pass NULL only when
 * there is no live device — e.g. iterating the remembered keys from
 * nd_display_store_list(), which already are canonical entry keys. */
gboolean nd_display_store_load (NdDisplayStore    *self,
                                const gchar       *key,
                                const gchar       *ip,
                                NdDisplaySettings *out);

/* Save @settings for @key and flush to disk.
 *
 * Every write takes @ip (the address the display is reachable at, or NULL) and
 * resolves the entry through it, exactly as nd_display_store_load() does — two
 * displays can share a name, so a name-only write would land in the other one's
 * entry and never be read back. */
void nd_display_store_save (NdDisplayStore          *self,
                            const gchar             *key,
                            const gchar             *ip,
                            const NdDisplaySettings *settings);

/* Update only the resolution / preferred protocol of an existing (or new) entry,
 * preserving the other fields. */
void nd_display_store_save_resolution (NdDisplayStore *self,
                                       const gchar    *key,
                                       const gchar    *ip,
                                       guint           width,
                                       guint           height,
                                       gdouble         framerate);
void nd_display_store_save_protocol (NdDisplayStore *self,
                                     const gchar    *key,
                                     const gchar    *ip,
                                     gint            protocol);
/* Record the set of protocols this display is reachable by (its abilities), so a
 * remembered display keeps its full capability set even while offline. */
void nd_display_store_save_protocols (NdDisplayStore *self,
                                      const gchar    *key,
                                      const gchar    *ip,
                                      const gint     *protocols,
                                      gsize           n_protocols);
/* Record the display's stable identity tokens (from a sink's "matches"; the
 * unstable IP tokens are filtered out). Merged with any already stored — a
 * transient discovery drop must not erase a remembered identity — and only
 * written when something new was actually learned. @ip (may be NULL) resolves
 * the canonical entry: two displays can share a name, so keying by name alone
 * could write one device's token into the other's group. */
void nd_display_store_save_identity (NdDisplayStore      *self,
                                     const gchar         *key,
                                     const gchar         *ip,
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

/* Tell the store the stable identity tokens (the sink's "matches") of a display
 * that is online right now, so every later resolve for it can match on identity
 * rather than on its protocol-dependent name. Call this for a live display
 * before asking the store about it. Identity is the only cross-protocol token
 * available while a display is merely discovered: the neighbour table is empty
 * (mDNS is multicast, so the kernel never learns its hardware address) and the
 * name differs per protocol. Cheap and idempotent; safe to call on every
 * update. */
void nd_display_store_note_identity (NdDisplayStore      *self,
                                     const gchar         *name,
                                     const gchar         *ip,
                                     const gchar * const *matches,
                                     gsize                n_matches);
/* Record that the display is currently reachable at @ip (and resolve+store its
 * MAC from the system neighbour table, for later Wake-on-LAN). */
void nd_display_store_note_online (NdDisplayStore *self,
                                   const gchar    *key,
                                   const gchar    *ip);

/* Whether the display at @ip can be identified — i.e. its hardware address is
 * resolvable right now. Only possible while it is online, so a caller that needs
 * a wakeable entry must ask BEFORE saving: undoing a note_online() afterwards
 * could delete an entry it adopted rather than created. A display with no
 * infrastructure address at all (Wi-Fi Direct) cannot have one; do not demand it
 * of them. */
gboolean nd_display_store_can_identify (NdDisplayStore *self,
                                        const gchar    *ip);

/* Whether this display is remembered — i.e. the user has saved it. Displays are
 * NOT saved by default: an entry exists only once the user stars one, so "has an
 * entry" IS the saved state. Every write must be gated on this, since the save_*
 * calls would otherwise create the entry as a side effect. @ip as in load(). */
gboolean nd_display_store_is_saved (NdDisplayStore *self,
                                    const gchar    *key,
                                    const gchar    *ip);

/* All remembered display keys (newly-allocated GStrv, NULL-terminated). A key is
 * opaque — use nd_display_store_load()'s @out->name for a human-readable title. */
GStrv nd_display_store_list (NdDisplayStore *self);
/* Forget @key (the star-off path). @ip as in load(): pass the live address when
 * the display is online, so a display sharing its name is not forgotten instead. */
void nd_display_store_remove (NdDisplayStore *self,
                              const gchar    *key,
                              const gchar    *ip);

/* The canonical entry key a currently-online display (@name at @ip) maps to,
 * resolved by MAC (then remembered name), for matching against the keys from
 * nd_display_store_list(). Newly allocated; never creates an entry. */
gchar *nd_display_store_online_key (NdDisplayStore *self,
                                    const gchar    *name,
                                    const gchar    *ip);

G_END_DECLS
