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
 * Build the per-display resolution chooser menu model: an "Automatic" entry in
 * its own section, a short section of common resolutions, and a "More
 * Resolutions" submenu holding the rest. @uuid is the "win.set-resolution"
 * action target key; the option matching @width/@height/@frequency
 * (0/0/0 = automatic) is marked as selected. Transfer full.
 */
GMenu * nd_resolution_menu_new (const gchar *uuid,
                                guint        width,
                                guint        height,
                                gdouble      frequency);

/* Human-readable comma-separated list of the protocols a display is reachable by
 * (e.g. "Chromecast, AirPlay protocol"), or NULL when empty. Newly allocated. */
gchar * nd_format_protocol_abilities (const gint *protocols,
                                      gsize       n_protocols);

/*
 * The per-display settings dialog: resolution, and the streaming protocol when
 * there is a choice. @resolution_menu and @protocol_menu are menu models the
 * caller built from its own actions ("win.set-resolution", "win.set-protocol",
 * "win.force-protocol"), so the app applies them in-process and the client over
 * D-Bus without this helper knowing the difference. @protocol_menu may be NULL,
 * which hides that row (a single-protocol display has nothing to choose).
 *
 * Returns the dialog, borrowed — it owns itself once presented. Keep it only to
 * refresh the menus while it is open, and drop the pointer when it closes (use a
 * weak ref; the dialog is destroyed on close).
 */
GtkWidget * nd_display_settings_dialog_present (GtkWidget   *parent,
                                                const gchar *display_name,
                                                GMenuModel  *resolution_menu,
                                                GMenuModel  *protocol_menu);

/* Push a rebuilt name and menus into an open settings dialog, so its title and
 * check marks track the display while the user has it open. A display can rename
 * itself mid-session. No-op when @dialog is NULL. */
void nd_display_settings_dialog_update (GtkWidget   *dialog,
                                        const gchar *display_name,
                                        GMenuModel  *resolution_menu,
                                        GMenuModel  *protocol_menu);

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
