/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <glib.h>
#include <gtk/gtk.h>
#include <adwaita.h>
#include "nd-sink.h"

G_BEGIN_DECLS

/*
 * Shared user-visible labels and resolution choices for the app and the
 * client UIs, so the two frontends cannot drift apart.
 */

/* Where a resolution choice sits in the per-display menu: the single
 * "Automatic" entry, the short list of common resolutions, or the rest. */
typedef enum {
  ND_RESOLUTION_GROUP_AUTOMATIC,
  ND_RESOLUTION_GROUP_COMMON,
  ND_RESOLUTION_GROUP_MORE,
} NdResolutionGroup;

typedef struct
{
  guint             width;      /* 0 = automatic */
  guint             height;
  gdouble           frequency;
  const char       *label;
  NdResolutionGroup group;
} NdResolutionOption;

const gchar * nd_pretty_state_name (NdSinkState state);
const gchar * nd_pretty_protocol_name (NdSinkProtocol protocol);
const NdResolutionOption * nd_resolution_options_get (gsize *n_options);

/*
 * Build the per-display resolution (size) chooser menu model: an "Automatic"
 * entry in its own section, a short section of common sizes, and a "More
 * Resolutions" submenu holding the rest. @uuid is the "win.set-resolution"
 * action target key ("(suu)" = uuid, width, height); the size matching
 * @width/@height (0/0 = automatic) is marked as selected. Frame rate is chosen
 * separately (nd_framerate_menu_new). Transfer full.
 */
GMenu * nd_resolution_menu_new (const gchar *uuid,
                                guint        width,
                                guint        height);

/*
 * Build the per-display frame-rate chooser menu model: an "Automatic" entry
 * in its own section, then the explicit rates. @uuid is the
 * "win.set-framerate" action target key ("(sd)" = uuid, frequency); the rate
 * matching @frequency (0 = automatic) is marked as selected. Transfer full.
 */
GMenu * nd_framerate_menu_new (const gchar *uuid,
                               gdouble      frequency);

/* Human-readable comma-separated list of the protocols a display is reachable by
 * (e.g. "Chromecast, AirPlay protocol"), or NULL when empty. Newly allocated. */
gchar * nd_format_protocol_abilities (const gint *protocols,
                                      gsize       n_protocols);

/* One protocol offered for this display. */
typedef struct
{
  gint     protocol;     /* NdSinkProtocol */
  gboolean discovered;   /* a real child sink exists (the display announced it) */
  gboolean unproven;     /* forced, but no successful stream over it yet */
  gboolean forcible;     /* not discovered, but the user MAY force it */
} NdProtocolEntry;

/* The user chose the per-display protocol override in the settings dialog.
 * @protocol is an NdSinkProtocol to pin (forcing it if the display has not
 * announced it), or -1 for "Automatic" — no override, follow the global order,
 * and drop any protocol that was being forced. */
typedef void (*NdProtocolOverrideFunc) (gint     protocol,
                                        gpointer user_data);

/* The global protocol-priority editor was reordered (most preferred first), or
 * reset — @n_order == 0 means "back to the built-in default order". */
typedef void (*NdProtocolOrderFunc) (const gint *order,
                                     gsize       n_order,
                                     gpointer    user_data);

/* Whether @protocol's discovery is currently enabled (seeds its row switch). */
typedef gboolean (*NdProtocolEnabledFunc) (gint     protocol,
                                           gpointer user_data);

/* The user flipped @protocol's enable switch. */
typedef void (*NdProtocolToggledFunc) (gint     protocol,
                                       gboolean enabled,
                                       gpointer user_data);

/*
 * A drag-to-reorder (and Ctrl+Up/Ctrl+Down) priority list of @protocols, most
 * preferred first, for the app/client Preferences. @order is the current order
 * (NULL/empty falls back to @default_order); protocols named in neither keep the
 * order they appear in @protocols. Reordering, or the "Restore Default Order"
 * row, calls @on_changed with the new order — or (NULL, 0) on restore, the
 * "drop the override, back to the built-in default" signal.
 *
 * When both @enabled_fn and @on_toggled are given, each row also carries an
 * enable switch (seeded from @enabled_fn, flips call @on_toggled), so the one
 * list does double duty for priority and discovery on/off. Pass NULL for both to
 * omit the switches. Returns a widget to drop into a preferences group;
 * @user_data is borrowed and must outlive it.
 */
GtkWidget * nd_protocol_order_editor_new (const gint           *protocols,
                                          gsize                 n_protocols,
                                          const gint           *order,
                                          gsize                 n_order,
                                          const gint           *default_order,
                                          gsize                 n_default_order,
                                          NdProtocolOrderFunc   on_changed,
                                          NdProtocolEnabledFunc enabled_fn,
                                          NdProtocolToggledFunc on_toggled,
                                          gpointer              user_data);

/* Re-seed the editor's enable switches from @enabled_fn (given at construction),
 * for a caller that learns the enabled state asynchronously — e.g. the client
 * once the daemon reports it. No-op when @editor is NULL or has no switches. */
void nd_protocol_order_editor_refresh_switches (GtkWidget *editor);

/* Re-lay the editor's rows to @order (NULL/empty = built-in default), for a
 * caller that learns the order asynchronously — e.g. the client once the daemon
 * reports it. Does not call the change callback. No-op when @editor is NULL. */
void nd_protocol_order_editor_set_order (GtkWidget  *editor,
                                         const gint *order,
                                         gsize       n_order);

/*
 * The per-display settings dialog: an AdwPreferencesDialog titled after the
 * display, with a "Video" group (resolution + frame rate) and a "Streaming
 * Protocol" group holding a single "Preferred Protocol" override chooser.
 *
 * @resolution_menu and @framerate_menu are menu models the caller built from its
 * own actions ("win.set-resolution" / "win.set-framerate"), so the app applies
 * them in-process and the client over D-Bus without this helper knowing the
 * difference. Resolution (size) and frame rate are independent choices.
 *
 * @protocols lists every protocol offered for this display (discovered, forced,
 * or forcible). @current_override is the protocol pinned for this display, or -1
 * for "Automatic" (follow the global protocol order). The chooser offers
 * "Automatic" plus each offered protocol; a not-yet-detected but forcible one is
 * marked so picking it means "force it". Choosing an entry calls @on_override
 * with the protocol (or -1 for Automatic, which also unforces). @user_data is
 * borrowed and must outlive the dialog.
 *
 * Returns the dialog, borrowed — it owns itself once presented. Keep it only to
 * refresh it while it is open, and drop the pointer when it closes (use a weak
 * ref; the dialog is destroyed on close).
 */
GtkWidget * nd_display_settings_dialog_present (GtkWidget             *parent,
                                                const gchar           *display_name,
                                                GMenuModel            *resolution_menu,
                                                GMenuModel            *framerate_menu,
                                                guint                  width,
                                                guint                  height,
                                                gdouble                frequency,
                                                const NdProtocolEntry *protocols,
                                                gsize                  n_protocols,
                                                gint                   current_override,
                                                NdProtocolOverrideFunc on_override,
                                                gpointer               user_data);

/* Push a rebuilt name, resolution/frame-rate menus, offered protocols and
 * current override into an open settings dialog, so it tracks the display while
 * the user has it open: a display can rename itself, announce a new protocol or
 * confirm a forced one mid-session. Nothing is rebuilt when nothing changed, so
 * a periodic refresh does not disturb an open chooser. No-op when @dialog is
 * NULL. */
void nd_display_settings_dialog_update (GtkWidget             *dialog,
                                        const gchar           *display_name,
                                        GMenuModel            *resolution_menu,
                                        GMenuModel            *framerate_menu,
                                        guint                  width,
                                        guint                  height,
                                        gdouble                frequency,
                                        const NdProtocolEntry *protocols,
                                        gsize                  n_protocols,
                                        gint                   current_override);

/* Whether two protocol-value lists hold the same set (order-independent). */
gboolean nd_protocol_lists_equal (const gint *a,
                                  gsize       na,
                                  const gint *b,
                                  gsize       nb);

/* ------------------------------------------------------------
 * NdPinEntry: the AirPlay protocol pairing-code field
 * ------------------------------------------------------------
 *
 * Four single-digit slots that only accept 0-9, auto-advance as the code is
 * typed and walk back on backspace. Both frontends use it through
 * nd_pin_dialog_present() below, so the pairing prompt is one implementation.
 *
 * Signals:
 *   ::changed   the code was edited (use nd_pin_entry_is_complete() to react)
 *   ::completed the user finished the code: the fourth digit landed, or Enter
 *               was pressed on a full code. This is the "confirm" event.
 */

#define ND_PIN_ENTRY_LENGTH 4

#define ND_TYPE_PIN_ENTRY (nd_pin_entry_get_type ())
G_DECLARE_FINAL_TYPE (NdPinEntry, nd_pin_entry, ND, PIN_ENTRY, GtkWidget)

GtkWidget   * nd_pin_entry_new (void);

/* The digits entered so far; never NULL, valid while the widget lives. Only
 * meaningful as a pairing code once nd_pin_entry_is_complete() is TRUE. */
const gchar * nd_pin_entry_get_text (NdPinEntry *self);
gboolean      nd_pin_entry_is_complete (NdPinEntry *self);
void          nd_pin_entry_focus_first (NdPinEntry *self);

/*
 * Called exactly once per pairing prompt: with the four-digit code when the
 * user confirmed it, or with NULL when the prompt was cancelled, dismissed or
 * torn down. @user_data is released with the GDestroyNotify afterwards.
 */
typedef void (*NdPinDialogFunc) (const gchar *pin,
                                 gpointer     user_data);

/*
 * Present the shared AirPlay protocol pairing-code dialog on @parent. @display_name is
 * the receiver to name in the body text, or NULL for a generic wording.
 * Confirming (fourth digit, Enter, or the Pair button) hands the code to
 * @callback; Escape, Cancel and teardown hand it NULL.
 *
 * Returns the dialog, borrowed (it owns itself once presented), so the caller
 * can close a prompt that has gone stale; NULL if nothing was presented.
 */
AdwDialog * nd_pin_dialog_present (GtkWidget      *parent,
                                   const gchar    *display_name,
                                   NdPinDialogFunc callback,
                                   gpointer        user_data,
                                   GDestroyNotify  user_data_destroy);

G_END_DECLS
