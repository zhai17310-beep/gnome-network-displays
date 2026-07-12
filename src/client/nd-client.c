/*
 * nd-client.c
 *
 * GNOME Network Displays client.
 * Lists displays from the Manager.Displays property.
 * Row activation starts streaming; a red stop button stops streaming.
 */

#include <glib.h>
#include <gio/gio.h>
#include <gtk/gtk.h>
#include <adwaita.h>
#include <glib/gi18n.h>

#include "gnome-network-displays-config.h"
#include "nd-dbus-manager.h"
#include "nd-client.h"
#include "nd-sink.h"
#include "nd-ui-helpers.h"
#include "nd-display-store.h"
#include "nd-wol.h"

/* ------------------------------------------------------------
 * DisplayInfo: local representation of a display
 * ------------------------------------------------------------ */
typedef struct
{
  char   *uuid;
  char   *display_name;
  guint32 priority;
  guint32 state;
  guint32 protocol;

  /* Protocols this display is reachable by (elements are gint / NdSinkProtocol)
   * and the daemon's currently-preferred one (-1 = automatic). Only populated
   * when the display is reachable by more than one protocol. */
  GArray *protocols_available;
  gint    preferred_protocol;

  /* Protocols forced via ForceDisplayProtocol that have not carried a
   * successful stream yet — selectable, but never recorded as abilities. */
  GArray *protocols_unproven;

  /* Last-seen IP address, used to learn the MAC for Wake-on-LAN (may be NULL) */
  char *ip;

  /* Stable identity tokens (the sink's "matches"), used to tell this display
   * apart from a different device reusing its name/IP before inheriting saved
   * settings. NULL when the daemon published none. */
  GStrv identity;

  /* Diagnostics exported by the daemon (may be NULL) */
  char *missing_video_codecs;
  char *missing_audio_codecs;
  char *missing_muxer_codecs;
  char *missing_firewall_zone;
} DisplayInfo;

static void
display_info_free (gpointer data)
{
  DisplayInfo *s = data;

  if (!s)
    return;
  g_free (s->uuid);
  g_free (s->display_name);
  g_clear_pointer (&s->protocols_available, g_array_unref);
  g_clear_pointer (&s->protocols_unproven, g_array_unref);
  g_free (s->ip);
  g_clear_pointer (&s->identity, g_strfreev);
  g_free (s->missing_video_codecs);
  g_free (s->missing_audio_codecs);
  g_free (s->missing_muxer_codecs);
  g_free (s->missing_firewall_zone);
  g_free (s);
}

/* ------------------------------------------------------------
 * NdDisplayEntry: UI row + info
 * ------------------------------------------------------------ */
typedef struct
{
  AdwActionRow        *row;
  DisplayInfo         *info;
  AdwPreferencesGroup *group;

  /* Suffix widgets */
  GtkStack        *suffix_stack;           /* "idle" / "streaming" */
  GtkToggleButton *save_button;            /* star: remember this display */
  GtkButton       *settings_button;        /* opens the per-display settings dialog */
  GtkButton       *stop_button;

  /* Menu models for the settings dialog, rebuilt by update_resolution_menu().
   * @protocol_menu is NULL when the display has no protocol to choose. */
  GMenuModel *resolution_menu;
  GMenuModel *protocol_menu;

  /* The open settings dialog, or NULL; weak (the dialog destroys itself). */
  GtkWidget *settings_dialog;

  /* The preference in force before a protocol was forced, so a failure can put it
   * back even for a display that is not saved (the store has nothing for those). */
  gint pre_force_protocol;

  /* Selected resolution (0 = auto) */
  guint   width;
  guint   height;
  gdouble frequency;

  /* Last known stream unit name (returned from StartStream) */
  char *stream_unit_name;

  /* TRUE once the entry was dropped from the displays table; in-flight
   * D-Bus callbacks may still hold a reference. */
  gboolean  removed;

  grefcount ref_count;
} NdDisplayEntry;

static NdDisplayEntry *
nd_display_entry_ref (NdDisplayEntry *entry)
{
  g_ref_count_inc (&entry->ref_count);
  return entry;
}

/* Close the entry's settings dialog, if open. */
static void
nd_display_entry_close_settings (NdDisplayEntry *entry)
{
  GtkWidget *dialog = entry->settings_dialog;

  if (!dialog)
    return;

  /* Drop the weak pointer first, then close: the dialog must not outlive the
   * row it configures, and its self-destruction must not write back here. */
  g_object_remove_weak_pointer (G_OBJECT (dialog), (gpointer *) &entry->settings_dialog);
  entry->settings_dialog = NULL;
  adw_dialog_force_close (ADW_DIALOG (dialog));
}

static void
nd_display_entry_unref (gpointer data)
{
  NdDisplayEntry *entry = data;

  if (!entry || !g_ref_count_dec (&entry->ref_count))
    return;

  nd_display_entry_close_settings (entry);

  g_clear_object (&entry->resolution_menu);
  g_clear_object (&entry->protocol_menu);
  g_clear_pointer (&entry->stream_unit_name, g_free);
  display_info_free (entry->info);
  g_free (entry);
}

/* Value-destroy for the displays table: async StartStream/StopStream
 * replies may arrive after the display vanished, so only mark the entry
 * removed and drop the table's reference instead of freeing outright. */
static void
_nd_display_entry_removed (gpointer data)
{
  NdDisplayEntry *entry = data;

  if (!entry)
    return;

  entry->removed = TRUE;
  /* Now, not at the last unref: a pending reply can keep the entry alive, and
   * its dialog's actions find the display by uuid, which a returning daemon
   * reuses for a new entry. */
  nd_display_entry_close_settings (entry);
  nd_display_entry_unref (entry);
}

/* ------------------------------------------------------------
 * NdClient object
 * ------------------------------------------------------------ */
struct _NdClient
{
  AdwApplicationWindow parent_instance;

  /* Main UI stack for different states */
  AdwToastOverlay     *toast_overlay;
  AdwViewStack        *main_stack;
  AdwSpinner          *find_spinner;

  AdwPreferencesPage  *preferences_page;
  AdwPreferencesGroup *displays_group;
  AdwActionRow        *placeholder_row;

  /* Protocol enable switches (rows in the preferences dialog, built in C) */
  AdwSwitchRow   *cc_enabled_switch;
  AdwSwitchRow   *ap_enabled_switch;
  AdwSwitchRow   *wfd_p2p_enabled_switch;
  AdwSwitchRow   *wfd_mice_enabled_switch;
  AdwDialog      *preferences_dialog;

  GHashTable     *displays;            /* uuid → NdDisplayEntry* */
  NdDBusManager  *manager;             /* Manager interface */

  NdDisplayStore *display_store;       /* remembered per-display resolution */

  /* Rows shown for saved-but-offline displays (borrowed; owned by the group) */
  GPtrArray *offline_rows;

  /* Stream unit name → its open pairing-code dialog (held): dedup, and
   * closing the prompts when the daemon that asked goes away. */
  GHashTable   *pin_prompts;
  /* Units whose prompt was dismissed: no catch-up while they still wait. */
  GHashTable   *pin_dismissed;

  guint         name_watch_id;
  GCancellable *cancellable;
  gboolean      disposing;
  guint         manager_generation;
};


struct _NdClientClass
{
  AdwApplicationWindowClass parent_class;
};

G_DEFINE_TYPE (NdClient, nd_client, ADW_TYPE_APPLICATION_WINDOW)


/* ------------------------------------------------------------
 * Update visible stack page based on state
 * ------------------------------------------------------------ */
static void
update_visible_page (NdClient *self)
{
  if (!self->main_stack)
    return;

  /* No daemon running? */
  if (!self->manager)
    {
      g_debug ("NdClient: Switching to page 'no-daemon'");
      adw_view_stack_set_visible_child_name (self->main_stack, "no-daemon");
      gtk_widget_set_visible (GTK_WIDGET (self->find_spinner), FALSE);
      return;
    }

  /* Check if we have network adapters */
  gboolean has_providers = nd_dbus_manager_get_has_providers (self->manager);
  if (!has_providers)
    {
      g_debug ("NdClient: Switching to page 'no-adapter' (has_providers=%d)", has_providers);
      adw_view_stack_set_visible_child_name (self->main_stack, "no-adapter");
      gtk_widget_set_visible (GTK_WIDGET (self->find_spinner), FALSE);
      return;
    }

  /* Check if any protocol is enabled */
  gboolean cc_enabled = nd_dbus_manager_get_cc_enabled (self->manager);
  gboolean ap_enabled = nd_dbus_manager_get_ap_enabled (self->manager);
  gboolean wfd_p2p_enabled = nd_dbus_manager_get_wfd_p2p_enabled (self->manager);
  gboolean wfd_mice_enabled = nd_dbus_manager_get_wfd_mice_enabled (self->manager);

  if (!cc_enabled && !ap_enabled && !wfd_p2p_enabled && !wfd_mice_enabled)
    {
      g_debug ("NdClient: Switching to page 'no-protocols' (cc=%d, airplay=%d, p2p=%d, mice=%d)",
               cc_enabled, ap_enabled, wfd_p2p_enabled, wfd_mice_enabled);
      adw_view_stack_set_visible_child_name (self->main_stack, "no-protocols");
      gtk_widget_set_visible (GTK_WIDGET (self->find_spinner), FALSE);
      return;
    }

  /* Show the displays page */
  guint num_displays = g_hash_table_size (self->displays);
  g_debug ("NdClient: Switching to page 'displays' (num_displays=%u)", num_displays);
  adw_view_stack_set_visible_child_name (self->main_stack, "displays");

  /* Show placeholder row when no displays are found */
  gboolean has_displays = num_displays > 0;
  gtk_widget_set_visible (GTK_WIDGET (self->placeholder_row), !has_displays);

  /* Show spinner when WFD P2P is enabled and actively discovering */
  gboolean discovering = nd_dbus_manager_get_discovering (self->manager);
  gtk_widget_set_visible (GTK_WIDGET (self->find_spinner), wfd_p2p_enabled && discovering);
}

/* ------------------------------------------------------------
 * Clear all display rows
 * ------------------------------------------------------------ */
static void
clear_display_rows (NdClient *self)
{
  if (!self->displays)
    return;

  GHashTableIter iter;
  gpointer key, value;
  g_hash_table_iter_init (&iter, self->displays);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      NdDisplayEntry *entry = value;
      if (entry->row)
        adw_preferences_group_remove (self->displays_group,
                                      GTK_WIDGET (entry->row));
    }

  g_hash_table_remove_all (self->displays);
}

/* True while a connection is being set up or is live: the row should show the
 * stop control and must not be re-activatable (else a second activation issues a
 * duplicate StartStream). Mirrors the monolith's is_busy. */
static gboolean
nd_display_state_is_active (guint state)
{
  return state != ND_SINK_STATE_DISCONNECTED && !(state & ND_SINK_STATE_ERROR);
}

/* TRUE when @protocols (a gint array, possibly NULL) contains @protocol. */
static gboolean
protocols_array_contains (GArray *protocols, gint protocol)
{
  for (guint i = 0; protocols && i < protocols->len; i++)
    if (g_array_index (protocols, gint, i) == protocol)
      return TRUE;
  return FALSE;
}

static void nd_client_prompt_pin (NdClient    *self,
                                  const gchar *stream_unit_name);

static void update_save_button (NdClient       *self,
                                NdDisplayEntry *entry);

/* TRUE when the user has saved (starred) this display — i.e. it has an entry in
 * the store. Displays are NOT remembered by default, so every store write must
 * be gated on this: the save_* calls would otherwise create the entry as a side
 * effect and persist every display that was merely discovered. */
static gboolean
display_is_saved (NdClient *self, const gchar *display_name, const gchar *ip)
{
  if (!display_name || !*display_name)
    return FALSE;

  return nd_display_store_is_saved (self->display_store, display_name, ip);
}

/* Transient in-window notification. Takes ownership of @message. */
static void
nd_client_show_toast (NdClient *self, gchar *message)
{
  g_autofree gchar *owned = message;
  AdwToast *toast;

  if (!self->toast_overlay)
    return;

  /* Plain text: messages carry display names. */
  toast = adw_toast_new (owned);
  adw_toast_set_use_markup (toast, FALSE);
  adw_toast_overlay_add_toast (self->toast_overlay, toast);
}

/* ------------------------------------------------------------
 * Update suffix stack (idle vs streaming)
 * ------------------------------------------------------------ */
static void
update_suffix_for_state (NdDisplayEntry *entry)
{
  if (!entry->suffix_stack || !entry->info)
    return;

  /* Show the stop control while streaming AND during connection setup
   * (WAIT_P2P/WAIT_SOCKET/WAIT_STREAMING/ENSURE_FIREWALL), so the user can
   * abort a connect. */
  gtk_stack_set_visible_child_name (entry->suffix_stack,
                                    nd_display_state_is_active (entry->info->state) ?
                                    "streaming" : "idle");
}

/* ------------------------------------------------------------
 * Render or update a display row
 * ------------------------------------------------------------ */
static void
render_display_from_entry (NdClient *self, NdDisplayEntry *entry)
{
  if (!self || !ND_IS_CLIENT (self) || !entry)
    return;

  if (!entry->row || !ADW_IS_ACTION_ROW (entry->row) || !entry->info)
    return;

  const char *name =
    (entry->info->display_name && *entry->info->display_name) ?
    entry->info->display_name :
    "Unknown Display";

  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (entry->row), name);

  const char *state_str = nd_pretty_state_name (entry->info->state);
  const char *proto_str = nd_pretty_protocol_name (entry->info->protocol);

  /* Surface the daemon's diagnostics so an "Error" row tells the user
  * what is actually wrong (missing encoders, firewalld zone, ...). */
  g_autofree char *diagnostic = NULL;
  if (entry->info->missing_video_codecs || entry->info->missing_audio_codecs ||
      entry->info->missing_muxer_codecs)
    {
      /* A missing muxer is treated like a missing codec: fold all three lists
       * into one comma-separated diagnostic. */
      const char *parts[4];
      guint n = 0;
      g_autofree char *all_codecs = NULL;

      if (entry->info->missing_video_codecs)
        parts[n++] = entry->info->missing_video_codecs;
      if (entry->info->missing_audio_codecs)
        parts[n++] = entry->info->missing_audio_codecs;
      if (entry->info->missing_muxer_codecs)
        parts[n++] = entry->info->missing_muxer_codecs;
      parts[n] = NULL;

      all_codecs = g_strjoinv (", ", (char **) parts);
      diagnostic = g_strdup_printf (_("Missing codecs: %s"), all_codecs);
    }
  else if (entry->info->missing_firewall_zone)
    diagnostic = g_strdup_printf (_("Missing firewalld zone: %s"),
                                  entry->info->missing_firewall_zone);

  char *subtitle;
  if (diagnostic)
    subtitle = g_strdup_printf ("%s • %s\n%s", state_str, proto_str, diagnostic);
  else
    subtitle = g_strdup_printf ("%s • %s", state_str, proto_str);
  adw_action_row_set_subtitle (entry->row, subtitle);
  g_free (subtitle);

  /* Update suffix stack (idle vs streaming) */
  update_suffix_for_state (entry);

  /* Reflect the remembered state: the display's canonical entry only becomes
   * resolvable once its IP (and MAC) are known, which may be a later update. */
  update_save_button (self, entry);

  /* Disable row activation while connecting or streaming (prevents a duplicate
   * StartStream on re-activation). */
  gboolean activatable = !nd_display_state_is_active (entry->info->state);
  gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (entry->row), activatable);

  g_debug ("NdClient: render_display_from_entry → %s, state=%s",
           entry->info->uuid, state_str);
}

/* ------------------------------------------------------------
 * Async completion callbacks for StartStream / StopStream
 * ------------------------------------------------------------ */
static void
on_start_stream_finished (GObject      *source_object,
                          GAsyncResult *res,
                          gpointer      user_data)
{
  NdDBusManager *proxy = ND_DBUS_MANAGER (source_object);
  NdDisplayEntry *entry = user_data;    /* holds a reference */

  g_autoptr(GError) error = NULL;
  gchar *stream_unit_name = NULL;

  if (!nd_dbus_manager_call_start_stream_finish (proxy,
                                                 &stream_unit_name,
                                                 res,
                                                 &error))
    {
      g_warning ("NdClient: StartStream async failed for %s: %s",
                 entry->info ? entry->info->uuid : "(unknown)",
                 error ? error->message : "no error");
      nd_display_entry_unref (entry);
      return;
    }

  g_debug ("NdClient: StartStream async finished for %s → unit %s",
           entry->info ? entry->info->uuid : "(unknown)",
           stream_unit_name ? stream_unit_name : "(null)");

  if (!entry->removed)
    {
      g_clear_pointer (&entry->stream_unit_name, g_free);
      entry->stream_unit_name = g_strdup (stream_unit_name);
    }

  g_free (stream_unit_name);
  nd_display_entry_unref (entry);
}

static void
on_stop_stream_finished (GObject      *source_object,
                         GAsyncResult *res,
                         gpointer      user_data)
{
  NdDBusManager *proxy = ND_DBUS_MANAGER (source_object);
  NdDisplayEntry *entry = user_data;    /* holds a reference */

  g_autoptr(GError) error = NULL;

  if (!nd_dbus_manager_call_stop_stream_finish (proxy,
                                                res,
                                                &error))
    {
      g_warning ("NdClient: StopStream async failed for %s: %s",
                 entry->info ? entry->info->uuid : "(unknown)",
                 error ? error->message : "no error");
      nd_display_entry_unref (entry);
      return;
    }

  g_debug ("NdClient: StopStream async finished for %s",
           entry->info ? entry->info->uuid : "(unknown)");

  if (!entry->removed)
    g_clear_pointer (&entry->stream_unit_name, g_free);

  nd_display_entry_unref (entry);
}

/* ------------------------------------------------------------
 * Stop button handler (StopStream) - async
 * ------------------------------------------------------------ */
static void
on_stop_button_clicked (GtkButton *button, gpointer user_data)
{
  NdClient *self = ND_CLIENT (user_data);

  NdDisplayEntry *entry =
    g_object_get_data (G_OBJECT (button), "nd-entry");

  if (!entry || !self->manager || !entry->stream_unit_name || !*entry->stream_unit_name)
    return;

  g_debug ("NdClient: Stop button clicked for %s → async StopStream unit %s",
           entry->info ? entry->info->uuid : "(unknown)",
           entry->stream_unit_name);

  nd_dbus_manager_call_stop_stream (self->manager,
                                    entry->stream_unit_name,
                                    NULL,
                                    on_stop_stream_finished,
                                    nd_display_entry_ref (entry));
}

/* ------------------------------------------------------------
 * Resolution menu action handler
 * ------------------------------------------------------------ */


/* Forward declaration */
static void update_resolution_menu (NdClient       *self,
                                    NdDisplayEntry *entry);

static void
on_resolution_action_activated (GSimpleAction *action,
                                GVariant      *parameter,
                                gpointer       user_data)
{
  NdClient *self = ND_CLIENT (user_data);

  if (!parameter || !self->manager)
    return;

  const gchar *entry_uuid = NULL;
  guint width = 0, height = 0;
  gdouble frequency = 0.0;

  g_variant_get (parameter, "(&suud)", &entry_uuid, &width, &height, &frequency);

  if (!entry_uuid || !*entry_uuid)
    return;

  NdDisplayEntry *entry = g_hash_table_lookup (self->displays, entry_uuid);
  if (!entry)
    {
      g_warning ("NdClient: Resolution action for unknown entry %s", entry_uuid);
      return;
    }

  /* Always apply the pick for this session */
  entry->width = width;
  entry->height = height;
  entry->frequency = frequency;

  /* Remember it across runs, keyed by the stable display name — but only for a
   * saved display; an unsaved one's pick applies to this session only. */
  if (entry->info && display_is_saved (self, entry->info->display_name, entry->info->ip))
    nd_display_store_save_resolution (self->display_store, entry->info->display_name,
                                      entry->info->ip, width, height, frequency);

  g_debug ("NdClient: Set resolution for %s → %ux%u@%.0f",
           entry_uuid, width, height, frequency);

  /* Update the menu to show the new checkmark */
  update_resolution_menu (self, entry);

  /* Resolution changes are not applied to a live stream: renegotiating
   * mid-session freezes protocols whose resolution is fixed at connect time
   * (Cast Streaming negotiates it in the OFFER/ANSWER). The choice is stored
   * above and takes effect on the next connection. */
  if (entry->stream_unit_name && *entry->stream_unit_name)
    nd_client_show_toast (self,
                          g_strdup (_("Resolution will apply the next time you connect")));
}

/* ------------------------------------------------------------
 * Protocol menu action handler
 * ------------------------------------------------------------ */

/* Async completion for SetDisplayProtocol: the daemon echoes the applied
 * preference back via the Displays property, so here we only log the outcome. */
static void
on_set_protocol_finished (GObject      *source_object,
                          GAsyncResult *res,
                          gpointer      user_data)
{
  g_autoptr(GError) error = NULL;
  gboolean success = FALSE;

  if (!nd_dbus_manager_call_set_display_protocol_finish (ND_DBUS_MANAGER (source_object),
                                                         &success,
                                                         res,
                                                         &error))
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_warning ("NdClient: SetDisplayProtocol call failed: %s",
                   error ? error->message : "no error");
      return;
    }

  g_debug ("NdClient: SetDisplayProtocol %s",
           success ? "succeeded" : "returned FALSE");
}

static void
on_protocol_action_activated (GSimpleAction *action,
                              GVariant      *parameter,
                              gpointer       user_data)
{
  NdClient *self = ND_CLIENT (user_data);

  if (!parameter || !self->manager)
    return;

  const gchar *entry_uuid = NULL;
  gint protocol = -1;

  g_variant_get (parameter, "(&si)", &entry_uuid, &protocol);

  if (!entry_uuid || !*entry_uuid)
    return;

  NdDisplayEntry *entry = g_hash_table_lookup (self->displays, entry_uuid);
  if (!entry || !entry->info)
    {
      g_warning ("NdClient: Protocol action for unknown entry %s", entry_uuid);
      return;
    }

  /* Reflect the choice locally so the checkmark updates immediately; the daemon
   * confirms it on the next Displays update. */
  entry->info->preferred_protocol = protocol;

  nd_dbus_manager_call_set_display_protocol (self->manager,
                                             entry_uuid,
                                             protocol,
                                             self->cancellable,
                                             on_set_protocol_finished,
                                             NULL);

  /* Remember it across runs, keyed by the stable display name — but only for a
   * saved display (an unsaved one's pick applies to this session only), and
   * never a forced-but-unproven choice; the proving path persists it once a
   * stream over it succeeds (see update_displays_from_variant). */
  if (display_is_saved (self, entry->info->display_name, entry->info->ip) &&
      !protocols_array_contains (entry->info->protocols_unproven, protocol))
    nd_display_store_save_protocol (self->display_store,
                                    entry->info->display_name,
                                    entry->info->ip, protocol);

  g_debug ("NdClient: Set preferred protocol for %s → %d",
           entry_uuid, protocol);

  /* Update the menu to move the checkmark. */
  update_resolution_menu (self, entry);
}

static void
on_force_protocol_finished (GObject      *source_object,
                            GAsyncResult *res,
                            gpointer      user_data)
{
  g_autoptr(GError) error = NULL;
  gboolean success = FALSE;

  if (!nd_dbus_manager_call_force_display_protocol_finish (ND_DBUS_MANAGER (source_object),
                                                           &success,
                                                           res,
                                                           &error))
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_warning ("NdClient: ForceDisplayProtocol call failed: %s",
                   error ? error->message : "no error");
      return;
    }

  g_debug ("NdClient: ForceDisplayProtocol %s",
           success ? "succeeded" : "returned FALSE");

  if (!success)
    nd_client_show_toast (ND_CLIENT (user_data),
                          g_strdup (_("Could not force protocol — it may be disabled")));
}

/* Force a protocol discovery has not confirmed onto this display. The daemon
 * echoes the result via protocols-unproven/preferred-protocol on the next
 * Displays update; nothing is persisted until the protocol proves itself
 * with a real stream (see update_displays_from_variant). */
static void
on_force_protocol_action_activated (GSimpleAction *action,
                                    GVariant      *parameter,
                                    gpointer       user_data)
{
  NdClient *self = ND_CLIENT (user_data);
  const gchar *entry_uuid = NULL;
  gint protocol = -1;

  if (!parameter || !self->manager)
    return;

  g_variant_get (parameter, "(&si)", &entry_uuid, &protocol);

  if (!entry_uuid || !*entry_uuid)
    return;

  /* Remember what to go back to if the forced protocol turns out not to work. */
  {
    NdDisplayEntry *entry = g_hash_table_lookup (self->displays, entry_uuid);

    if (entry && entry->info)
      entry->pre_force_protocol = entry->info->preferred_protocol;
  }

  nd_dbus_manager_call_force_display_protocol (self->manager,
                                               entry_uuid,
                                               protocol,
                                               self->cancellable,
                                               on_force_protocol_finished,
                                               self);

  g_debug ("NdClient: Force protocol for %s → %d", entry_uuid, protocol);
}

/* ------------------------------------------------------------
 * StartStream / StopStream on row activation - async
 * ------------------------------------------------------------ */
static void
on_row_activated (AdwActionRow *row, gpointer user_data)
{
  NdClient *self = ND_CLIENT (user_data);

  const char *uuid = g_object_get_data (G_OBJECT (row), "uuid");

  if (!uuid || !self->manager)
    return;

  NdDisplayEntry *entry =
    g_hash_table_lookup (self->displays, uuid);
  if (!entry || !entry->info)
    return;

  /* Busy (connecting or streaming): stop it if we have the unit name, otherwise
   * ignore the activation — never issue a second StartStream. */
  if (nd_display_state_is_active (entry->info->state))
    {
      if (entry->stream_unit_name && *entry->stream_unit_name)
        {
          g_debug ("NdClient: Row activated for busy sink %s → async StopStream",
                   uuid);
          nd_dbus_manager_call_stop_stream (self->manager,
                                            entry->stream_unit_name,
                                            NULL,
                                            on_stop_stream_finished,
                                            nd_display_entry_ref (entry));
        }
      return;
    }

  /* Otherwise → StartStream with selected resolution */
  g_debug ("NdClient: Row activated for idle sink %s → async StartStream (res=%ux%u@%.0f)",
           uuid, entry->width, entry->height, entry->frequency);

  nd_dbus_manager_call_start_stream (self->manager,
                                     uuid,
                                     entry->width,
                                     entry->height,
                                     entry->frequency,
                                     self->cancellable,
                                     on_start_stream_finished,
                                     nd_display_entry_ref (entry));
}

/* TRUE when @protocol's toggle is on daemon-side (a disabled protocol can be
 * neither forced nor re-injected). */
static gboolean
client_protocol_enabled (NdClient *self, gint protocol)
{
  if (!self->manager)
    return FALSE;

  switch (protocol)
    {
    case ND_SINK_PROTOCOL_WFD_MICE:
      return nd_dbus_manager_get_wfd_mice_enabled (self->manager);

    case ND_SINK_PROTOCOL_CC:
      return nd_dbus_manager_get_cc_enabled (self->manager);

    case ND_SINK_PROTOCOL_AIRPLAY:
      return nd_dbus_manager_get_ap_enabled (self->manager);

    default:
      return FALSE;
    }
}

/* ------------------------------------------------------------
 * Build/update the menu models shown by the per-display settings dialog
 * (resolution, with a checkmark on the selected item, and the protocol
 * chooser). The models live on the entry; an open dialog is refreshed.
 * ------------------------------------------------------------ */
static void
update_resolution_menu (NdClient *self, NdDisplayEntry *entry)
{
  if (!entry || !entry->info)
    return;

  g_autoptr(GMenu) res_menu = nd_resolution_menu_new (entry->info->uuid, entry->width,
                                                      entry->height, entry->frequency);
  g_set_object (&entry->resolution_menu, G_MENU_MODEL (res_menu));

  /* Protocol selector: offered when the display is reachable by more than one
   * protocol (available or forced-but-unproven) or when an undiscovered
   * protocol could still be forced onto its known address. */
  {
    g_autoptr(GArray) protos = g_array_new (FALSE, FALSE, sizeof (gint));
    g_autoptr(GMenu) proto_menu = NULL;
    g_autoptr(GMenu) force_menu = NULL;

    /* Union of available and unproven protocols: unproven ones stay
     * selectable so a forced protocol can be streamed (and proven). */
    for (guint i = 0; entry->info->protocols_available &&
         i < entry->info->protocols_available->len; i++)
      {
        gint proto = g_array_index (entry->info->protocols_available, gint, i);
        if (!protocols_array_contains (protos, proto))
          g_array_append_val (protos, proto);
      }
    for (guint i = 0; entry->info->protocols_unproven &&
         i < entry->info->protocols_unproven->len; i++)
      {
        gint proto = g_array_index (entry->info->protocols_unproven, gint, i);
        if (!protocols_array_contains (protos, proto))
          g_array_append_val (protos, proto);
      }

    if (protos->len > 1)
      {
        gint preferred = entry->info->preferred_protocol;
        g_autofree gchar *auto_label = (preferred < 0) ?
                                       g_strdup_printf ("%s ✓", _("Automatic")) :
                                       g_strdup (_("Automatic"));
        g_autoptr(GMenuItem) auto_item = g_menu_item_new (auto_label, NULL);

        proto_menu = g_menu_new ();
        g_menu_item_set_action_and_target_value (auto_item, "win.set-protocol",
                                                 g_variant_new ("(si)", entry->info->uuid, -1));
        g_menu_append_item (proto_menu, auto_item);

        for (guint i = 0; i < protos->len; i++)
          {
            gint proto = g_array_index (protos, gint, i);
            g_autofree gchar *label = NULL;
            g_autoptr(GMenuItem) item = NULL;

            if (proto == preferred)
              label = g_strdup_printf ("%s ✓", nd_pretty_protocol_name ((NdSinkProtocol) proto));
            else
              label = g_strdup (nd_pretty_protocol_name ((NdSinkProtocol) proto));

            item = g_menu_item_new (label, NULL);
            g_menu_item_set_action_and_target_value (item, "win.set-protocol",
                                                     g_variant_new ("(si)", entry->info->uuid, proto));
            g_menu_append_item (proto_menu, item);
          }
      }

    /* Protocols with no discovered sink the user may still force, when the
     * display has a known IP and the protocol is enabled on the daemon. */
    if (self->manager && entry->info->ip && *entry->info->ip)
      {
        static const gint candidates[] = {
          ND_SINK_PROTOCOL_WFD_MICE, ND_SINK_PROTOCOL_CC, ND_SINK_PROTOCOL_AIRPLAY,
        };

        for (gsize i = 0; i < G_N_ELEMENTS (candidates); i++)
          {
            gint proto = candidates[i];
            g_autoptr(GMenuItem) item = NULL;

            /* The display's own protocol is never forceable: the daemon
             * only publishes the protocol lists for multi-protocol
             * displays, so it may be missing from @protos. */
            if (!client_protocol_enabled (self, proto) ||
                protocols_array_contains (protos, proto) ||
                proto == (gint) entry->info->protocol)
              continue;

            item = g_menu_item_new (nd_pretty_protocol_name ((NdSinkProtocol) proto), NULL);
            g_menu_item_set_action_and_target_value (item, "win.force-protocol",
                                                     g_variant_new ("(si)", entry->info->uuid, proto));
            if (!force_menu)
              force_menu = g_menu_new ();
            g_menu_append_item (force_menu, item);
          }
      }

    if (proto_menu || force_menu)
      {
        g_autoptr(GMenu) menu = g_menu_new ();

        if (proto_menu)
          g_menu_append_section (menu, NULL, G_MENU_MODEL (proto_menu));
        if (force_menu)
          g_menu_append_section (menu, _("Not Detected"), G_MENU_MODEL (force_menu));
        g_set_object (&entry->protocol_menu, G_MENU_MODEL (menu));
      }
    else
      /* Nothing to choose: no model, and the dialog hides the row. */
      g_clear_object (&entry->protocol_menu);
  }

  /* Refresh an open dialog, so its check marks track the current pick. */
  nd_display_settings_dialog_update (entry->settings_dialog,
                                     entry->info ? entry->info->display_name : NULL,
                                     entry->resolution_menu,
                                     entry->protocol_menu);
}

/* Apply a display's remembered resolution + protocol preference to @entry (and
 * ask the daemon to honor the protocol). Called when the entry is created and
 * again once its IP/MAC first becomes resolvable, so settings saved under a
 * different protocol name for the same display still take effect. */
static void
apply_saved_settings (NdClient *self, NdDisplayEntry *entry)
{
  NdDisplaySettings s = { 0, };
  gboolean injected = FALSE;

  if (!entry->info || !entry->info->display_name || !*entry->info->display_name)
    return;
  if (!nd_display_store_load (self->display_store, entry->info->display_name,
                              entry->info->ip, &s))
    return;

  /* Do not inherit (or force-inject) another device's saved data if it merely
   * reused this display's name or IP. */
  if (!nd_display_store_identity_corroborate (
        (const gchar * const *) s.identity, s.n_identity,
        (const gchar * const *) entry->info->identity,
        entry->info->identity ? g_strv_length (entry->info->identity) : 0))
    {
      nd_client_show_toast (self,
                            g_strdup_printf (_("Saved settings for “%s” may be from a different device; ignoring them"),
                                             entry->info->display_name));
      nd_display_settings_clear (&s);
      return;
    }

  entry->width = s.width;
  entry->height = s.height;
  entry->frequency = s.framerate;

  /* Re-inject remembered abilities discovery has not (yet) confirmed, so the
   * display stays streamable over them (they were proven in a past session).
   * Not while connecting/streaming: injection changes the preferred sink. */
  if (self->manager && entry->info->ip && *entry->info->ip &&
      !nd_display_state_is_active (entry->info->state))
    {
      for (gsize i = 0; i < s.n_protocols; i++)
        {
          gint proto = s.protocols[i];

          if (proto != ND_SINK_PROTOCOL_WFD_MICE &&
              proto != ND_SINK_PROTOCOL_CC &&
              proto != ND_SINK_PROTOCOL_AIRPLAY)
            continue;
          /* Skip protocols disabled daemon-side (the force menu does too). */
          if (!client_protocol_enabled (self, proto))
            continue;
          if (protocols_array_contains (entry->info->protocols_available, proto) ||
              protocols_array_contains (entry->info->protocols_unproven, proto) ||
              proto == (gint) entry->info->protocol)
            continue;

          g_debug ("NdClient: Re-injecting remembered protocol %d for %s",
                   proto, entry->info->display_name);
          nd_dbus_manager_call_force_display_protocol (self->manager,
                                                       entry->info->uuid,
                                                       proto,
                                                       self->cancellable,
                                                       on_force_protocol_finished,
                                                       self);
          injected = TRUE;
        }
    }

  /* Re-apply the saved protocol preference so the daemon honors it on reconnect
   * (its meta-sink otherwise defaults to Automatic). Also needed after an
   * injection above, which pins the preference to the injected protocol —
   * queued after the force calls, so the saved preference wins. */
  if (self->manager && (s.preferred_protocol >= 0 || injected))
    {
      entry->info->preferred_protocol = s.preferred_protocol;
      nd_dbus_manager_call_set_display_protocol (self->manager,
                                                 entry->info->uuid,
                                                 s.preferred_protocol,
                                                 self->cancellable,
                                                 on_set_protocol_finished,
                                                 NULL);
    }
  nd_display_settings_clear (&s);
}

/* ------------------------------------------------------------
 * Save (star) toggle: remember this display across runs
 * ------------------------------------------------------------ */

/* Star or un-star @entry's display. Saving is the only path that creates the
 * store entry, so everything this session already knows about the display is
 * persisted here; forgetting drops the entry (and with it every setting). */
static void
on_save_button_toggled (GtkToggleButton *button, gpointer user_data)
{
  NdClient *self = ND_CLIENT (user_data);

  NdDisplayEntry *entry =
    g_object_get_data (G_OBJECT (button), "nd-entry");

  if (!entry || entry->removed || !entry->info ||
      !entry->info->display_name || !*entry->info->display_name)
    return;

  if (gtk_toggle_button_get_active (button))
    {
      /* note_online() FIRST: it creates the entry (so the gated writes below
       * actually land) and learns the hardware address for Wake-on-LAN, which is
       * only possible while the display is online — i.e. right now. */
      /* A display reachable over the network has to be identifiable and wakeable,
       * and its hardware address can only be read from the neighbour table while
       * it is online — i.e. now. Decide BEFORE touching the store: note_online()
       * may ADOPT an existing entry rather than create one, so undoing it
       * afterwards could delete settings the user never meant to lose.
       *
       * A Wi-Fi Direct display has no infrastructure address at all and cannot
       * ever have one — do not demand it of them. */
      if (entry->info->ip && *entry->info->ip &&
          !nd_display_store_can_identify (self->display_store, entry->info->ip))
        {
          nd_client_show_toast (self,
                                g_strdup_printf (_("Could not remember “%s”: its hardware address is not known yet"),
                                                 entry->info->display_name));
          update_save_button (self, entry);   /* back to unsaved */
          return;
        }

      nd_display_store_note_online (self->display_store, entry->info->display_name,
                                    entry->info->ip);

      /* Persist what this session already picked/learned; the entry exists now. */
      nd_display_store_save_resolution (self->display_store, entry->info->display_name,
                                        entry->info->ip, entry->width, entry->height,
                                        entry->frequency);

      /* Never persist a forced-but-unproven protocol; the proving path records it
       * once a stream over it succeeds (see update_displays_from_variant). */
      if (!protocols_array_contains (entry->info->protocols_unproven,
                                     entry->info->preferred_protocol))
        nd_display_store_save_protocol (self->display_store, entry->info->display_name,
                                        entry->info->ip, entry->info->preferred_protocol);

      /* Like the discovery path, record abilities even for a single-protocol
       * display: skipping those left them with no stored "protocols" at all. */
      if (entry->info->protocols_available && entry->info->protocols_available->len > 0)
        nd_display_store_save_protocols (self->display_store, entry->info->display_name,
                                         entry->info->ip,
                                         (const gint *) entry->info->protocols_available->data,
                                         entry->info->protocols_available->len);

      if (entry->info->identity && entry->info->identity[0])
        nd_display_store_save_identity (self->display_store, entry->info->display_name,
                                        entry->info->ip,
                                        (const gchar * const *) entry->info->identity,
                                        g_strv_length (entry->info->identity));

      g_debug ("NdClient: Remembering display %s (%s)", entry->info->uuid,
               entry->info->display_name);
    }
  else
    {
      nd_display_store_remove (self->display_store, entry->info->display_name,
                               entry->info->ip);

      g_debug ("NdClient: Forgot display %s (%s)", entry->info->uuid,
               entry->info->display_name);
    }

  update_save_button (self, entry);
}

/* Reflect the store's saved state on the star toggle (icon, tooltip, active). */
static void
update_save_button (NdClient *self, NdDisplayEntry *entry)
{
  gboolean saved;

  if (!entry || !entry->save_button || !entry->info)
    return;

  saved = display_is_saved (self, entry->info->display_name, entry->info->ip);

  /* Setting "active" programmatically must not run the save/forget path. */
  g_signal_handlers_block_by_func (entry->save_button, on_save_button_toggled, self);
  gtk_toggle_button_set_active (entry->save_button, saved);
  g_signal_handlers_unblock_by_func (entry->save_button, on_save_button_toggled, self);

  gtk_button_set_icon_name (GTK_BUTTON (entry->save_button),
                            saved ? "starred-symbolic" : "non-starred-symbolic");
  gtk_widget_set_tooltip_text (GTK_WIDGET (entry->save_button),
                               saved ? _("Forget this display") : _("Remember this display"));
}

/* ------------------------------------------------------------
 * Settings button: the per-display settings dialog
 * ------------------------------------------------------------ */
static void
on_settings_button_clicked (GtkButton *button, gpointer user_data)
{
  NdClient *self = ND_CLIENT (user_data);

  NdDisplayEntry *entry =
    g_object_get_data (G_OBJECT (button), "nd-entry");

  if (!entry || entry->removed || !entry->info)
    return;

  /* One dialog per display. */
  if (entry->settings_dialog)
    return;

  /* Menus first, so the dialog opens on the current pick. */
  update_resolution_menu (self, entry);

  entry->settings_dialog = nd_display_settings_dialog_present (GTK_WIDGET (self),
                                                               entry->info->display_name,
                                                               entry->resolution_menu,
                                                               entry->protocol_menu);
  if (entry->settings_dialog)
    g_object_add_weak_pointer (G_OBJECT (entry->settings_dialog),
                               (gpointer *) &entry->settings_dialog);
}

/* ------------------------------------------------------------
 * Create a new display entry with UI
 * ------------------------------------------------------------ */
static NdDisplayEntry *
create_display_entry (NdClient *self, DisplayInfo *info)
{
  NdDisplayEntry *entry = g_new0 (NdDisplayEntry, 1);

  g_ref_count_init (&entry->ref_count);
  entry->info  = info;
  entry->pre_force_protocol = -1;
  entry->group = self->displays_group;

  /* Remembered settings are applied by the caller once the update's IP and
   * protocol sets have been folded into @info (see apply_saved_settings). */

  /* Create the row */
  entry->row = ADW_ACTION_ROW (adw_action_row_new ());
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (entry->row), FALSE);
  adw_preferences_group_add (self->displays_group, GTK_WIDGET (entry->row));

  gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (entry->row), TRUE);

  /* Store UUID on the row */
  g_object_set_data_full (G_OBJECT (entry->row),
                          "uuid",
                          g_strdup (info->uuid),
                          g_free);

  /* Connect activation */
  g_signal_connect (entry->row,
                    "activated",
                    G_CALLBACK (on_row_activated),
                    self);

  /* Save (star) toggle: displays are not remembered until the user stars one. */
  entry->save_button = GTK_TOGGLE_BUTTON (gtk_toggle_button_new ());
  gtk_button_set_icon_name (GTK_BUTTON (entry->save_button), "non-starred-symbolic");
  gtk_widget_add_css_class (GTK_WIDGET (entry->save_button), "flat");
  gtk_widget_set_valign (GTK_WIDGET (entry->save_button), GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (GTK_WIDGET (entry->save_button), _("Remember this display"));

  g_object_set_data (G_OBJECT (entry->save_button), "nd-entry", entry);

  g_signal_connect (entry->save_button,
                    "toggled",
                    G_CALLBACK (on_save_button_toggled),
                    self);

  /* @info carries no IP yet on creation (the caller folds it in), so this
   * reflects a name-keyed match; render_display_from_entry refreshes it once the
   * address — and with it the canonical entry — is known. */
  update_save_button (self, entry);

  adw_action_row_add_suffix (entry->row, GTK_WIDGET (entry->save_button));

  /* Settings button: resolution and streaming protocol live in a per-display
   * dialog, not on the row. */
  entry->settings_button = GTK_BUTTON (gtk_button_new_from_icon_name ("emblem-system-symbolic"));
  gtk_widget_add_css_class (GTK_WIDGET (entry->settings_button), "flat");
  gtk_widget_set_valign (GTK_WIDGET (entry->settings_button), GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (GTK_WIDGET (entry->settings_button), _("Display settings"));

  g_object_set_data (G_OBJECT (entry->settings_button), "nd-entry", entry);

  g_signal_connect (entry->settings_button,
                    "clicked",
                    G_CALLBACK (on_settings_button_clicked),
                    self);

  adw_action_row_add_suffix (entry->row, GTK_WIDGET (entry->settings_button));

  /* Build the menu models (entry->width/height/frequency default to 0 = Auto) */
  update_resolution_menu (self, entry);

  /* Create suffix stack for play/stop indicator */
  entry->suffix_stack = GTK_STACK (gtk_stack_new ());
  gtk_stack_set_transition_type (entry->suffix_stack,
                                 GTK_STACK_TRANSITION_TYPE_CROSSFADE);

  /* Play button (non-interactive, just indicates row is clickable to start) */
  GtkWidget *play_button = gtk_button_new_from_icon_name ("media-playback-start-symbolic");
  gtk_widget_add_css_class (play_button, "suggested-action");
  gtk_widget_add_css_class (play_button, "circular");
  gtk_widget_set_valign (play_button, GTK_ALIGN_CENTER);
  gtk_widget_set_can_focus (play_button, FALSE);
  gtk_widget_set_sensitive (play_button, FALSE);
  gtk_widget_set_tooltip_text (play_button, _("Click row to start streaming"));
  gtk_stack_add_named (entry->suffix_stack, play_button, "idle");

  /* Stop button */
  entry->stop_button =
    GTK_BUTTON (gtk_button_new_from_icon_name ("media-playback-stop-symbolic"));
  gtk_widget_add_css_class (GTK_WIDGET (entry->stop_button), "destructive-action");
  gtk_widget_add_css_class (GTK_WIDGET (entry->stop_button), "circular");
  gtk_widget_set_valign (GTK_WIDGET (entry->stop_button), GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (GTK_WIDGET (entry->stop_button), _("Stop streaming"));

  gtk_stack_add_named (entry->suffix_stack,
                       GTK_WIDGET (entry->stop_button),
                       "streaming");

  adw_action_row_add_suffix (entry->row, GTK_WIDGET (entry->suffix_stack));

  g_object_set_data (G_OBJECT (entry->stop_button), "nd-entry", entry);

  g_signal_connect (entry->stop_button,
                    "clicked",
                    G_CALLBACK (on_stop_button_clicked),
                    self);

  return entry;
}

/* ------------------------------------------------------------
 * Saved-but-offline displays (Wake-on-LAN)
 * ------------------------------------------------------------ */
static void
on_wake_button_clicked (GtkButton *button, gpointer user_data)
{
  NdClient *self = ND_CLIENT (user_data);
  const gchar *mac = g_object_get_data (G_OBJECT (button), "nd-wol-mac");

  g_autoptr(GError) error = NULL;

  if (!mac)
    return;

  if (nd_wol_wake (mac, &error))
    {
      g_debug ("NdClient: Sent a Wake-on-LAN request to %s", mac);
      nd_client_show_toast (self, g_strdup (_("Sent a wake-up request")));
    }
  else
    {
      g_warning ("NdClient: Could not wake the display (%s): %s", mac,
                 error ? error->message : "unknown error");
      nd_client_show_toast (self, g_strdup_printf (_("Could not wake the display: %s"),
                                                   error ? error->message : _("unknown error")));
    }
}

/* Show a dimmed row with a Wake button for each remembered display that has a
 * known MAC and is not currently online, so the user can power it on. Rebuilt on
 * every resync. */
static void sync_offline_displays (NdClient *self);

/* Forget a remembered display from its offline row. A display is only saved
 * while it has an entry, and the star that created it lives on the ONLINE row —
 * so without this the only way to un-save a display would be to wait for it to
 * come back. */
static void
on_forget_button_clicked (GtkButton *button, gpointer user_data)
{
  NdClient *self = user_data;
  const gchar *key = g_object_get_data (G_OBJECT (button), "nd-display-key");

  if (!key)
    return;

  /* The display is offline, so @key is already its canonical entry key. */
  nd_display_store_remove (self->display_store, key, NULL);
  sync_offline_displays (self);
}

static void
sync_offline_displays (NdClient *self)
{
  g_auto(GStrv) saved = NULL;
  g_autoptr(GHashTable) online = NULL;
  g_autoptr(GHashTable) seen = NULL;
  GHashTableIter iter;
  gpointer value;

  if (!self->offline_rows || !self->displays_group)
    return;

  for (guint i = 0; i < self->offline_rows->len; i++)
    adw_preferences_group_remove (self->displays_group,
                                  GTK_WIDGET (g_ptr_array_index (self->offline_rows, i)));
  g_ptr_array_set_size (self->offline_rows, 0);

  /* Canonical identity keys of the displays online right now (matched against
   * saved entry keys), so a display reachable under any protocol is not also
   * shown as an offline saved entry. */
  online = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_hash_table_iter_init (&iter, self->displays);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      NdDisplayEntry *entry = value;
      gchar *key;

      if (!entry->info || !entry->info->display_name || !*entry->info->display_name)
        continue;

      /* Identity first, or a display presented under one protocol's name will not
       * resolve to the entry saved under another's — and would then ALSO be drawn
       * as an offline saved row while sitting right there online. */
      if (entry->info->identity && entry->info->identity[0])
        nd_display_store_note_identity (self->display_store,
                                        entry->info->display_name, entry->info->ip,
                                        (const gchar * const *) entry->info->identity,
                                        g_strv_length (entry->info->identity));

      key = nd_display_store_online_key (self->display_store,
                                         entry->info->display_name, entry->info->ip);
      if (key)
        g_hash_table_add (online, key);
    }

  /* Canonical keys already shown, so stale duplicate groups for one display
   * (e.g. a leftover name-keyed entry) collapse to a single offline row. */
  seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

  saved = nd_display_store_list (self->display_store);
  for (guint i = 0; saved && saved[i]; i++)
    {
      NdDisplaySettings settings = { 0, };
      AdwActionRow *row;
      GtkButton *wake;
      GtkButton *forget;
      g_autofree gchar *canonical = NULL;

      /* saved[i] is already a canonical entry key and the display is offline, so
       * there is no address to resolve it by. A saved display with no MAC cannot
       * be woken, but it must still be listed — otherwise it would vanish from
       * the UI entirely and could never be forgotten. */
      if (!nd_display_store_load (self->display_store, saved[i], NULL, &settings))
        {
          nd_display_settings_clear (&settings);
          continue;
        }

      /* Resolve this (possibly stale name-keyed) entry to its canonical identity;
       * skip if that display is online, or was already listed. */
      canonical = nd_display_store_online_key (self->display_store, saved[i], NULL);
      if (!canonical || g_hash_table_contains (online, canonical) ||
          !g_hash_table_add (seen, g_strdup (canonical)))
        {
          nd_display_settings_clear (&settings);
          continue;
        }

      row = ADW_ACTION_ROW (adw_action_row_new ());
      adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row),
                                     settings.name ? settings.name : saved[i]);
      {
        g_autofree gchar *abilities =
          nd_format_protocol_abilities (settings.protocols, settings.n_protocols);
        /* Every row here comes from the store, so it IS saved: say so whether or
         * not we also know its abilities. Making "saved display" the no-abilities
         * fallback instead read as if only those entries were saved. */
        g_autofree gchar *subtitle = abilities ?
                                     g_strdup_printf (_("Offline — saved display • %s"), abilities) :
                                     g_strdup (_("Offline — saved display"));
        adw_action_row_set_subtitle (row, subtitle);
      }
      /* NOT sensitive=FALSE on the row: sensitivity propagates to its children,
       * which would render the wake and forget buttons unclickable. Make it
       * non-activatable and dim the label instead — it reads as offline while its
       * actions stay usable. */
      gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), FALSE);
      gtk_widget_add_css_class (GTK_WIDGET (row), "dim-label");

      /* Only wakeable when we learned its hardware address while it was online. */
      if (settings.mac)
        {
          wake = GTK_BUTTON (gtk_button_new_from_icon_name ("weather-clear-symbolic"));
          gtk_widget_add_css_class (GTK_WIDGET (wake), "flat");
          gtk_widget_set_valign (GTK_WIDGET (wake), GTK_ALIGN_CENTER);
          gtk_widget_set_tooltip_text (GTK_WIDGET (wake), _("Wake this display"));
          g_object_set_data_full (G_OBJECT (wake), "nd-wol-mac", g_strdup (settings.mac), g_free);
          g_signal_connect (wake, "clicked", G_CALLBACK (on_wake_button_clicked), self);
          adw_action_row_add_suffix (row, GTK_WIDGET (wake));
        }

      forget = GTK_BUTTON (gtk_button_new_from_icon_name ("user-trash-symbolic"));
      gtk_widget_add_css_class (GTK_WIDGET (forget), "flat");
      gtk_widget_set_valign (GTK_WIDGET (forget), GTK_ALIGN_CENTER);
      gtk_widget_set_tooltip_text (GTK_WIDGET (forget), _("Forget this display"));
      g_object_set_data_full (G_OBJECT (forget), "nd-display-key", g_strdup (saved[i]), g_free);
      g_signal_connect (forget, "clicked", G_CALLBACK (on_forget_button_clicked), self);
      adw_action_row_add_suffix (row, GTK_WIDGET (forget));

      adw_preferences_group_add (self->displays_group, GTK_WIDGET (row));
      g_ptr_array_add (self->offline_rows, row);

      nd_display_settings_clear (&settings);
    }
}

/* ------------------------------------------------------------
 * Update displays from Manager.Displays property
 * ------------------------------------------------------------ */
static gboolean
not_in_set_cb (gpointer key, gpointer value, gpointer set)
{
  return !g_hash_table_contains (set, key);
}

static void
update_displays_from_variant (NdClient *self, GVariant *displays_variant)
{
  if (!displays_variant)
    return;

  g_debug ("NdClient: update_displays_from_variant");

  /* Track which UUIDs we've seen */
  GHashTable *seen_uuids = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr(GHashTable) awaiting = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

  GVariantIter iter;
  GVariant *display_dict;

  g_variant_iter_init (&iter, displays_variant);
  while ((display_dict = g_variant_iter_next_value (&iter)) != NULL)
    {
      const gchar *uuid = NULL;
      const gchar *display_name = NULL;
      guint32 priority = 0;
      guint32 state = 0;
      guint32 protocol = 0;

      const gchar *stream_unit_name = NULL;
      g_auto(GStrv) missing_video = NULL;
      g_auto(GStrv) missing_audio = NULL;
      g_auto(GStrv) missing_muxer = NULL;
      g_auto(GStrv) identity = NULL;
      const gchar *missing_firewall_zone = NULL;

      /* Only present when the display is reachable by more than one protocol
       * (protocols-available / preferred-protocol) or when it has an IP. */
      g_autoptr(GVariantIter) protocols_iter = NULL;
      g_autoptr(GVariantIter) unproven_iter = NULL;
      gint preferred_protocol = -1;
      const gchar *ip = NULL;
      gboolean awaiting_pin = FALSE;

      g_variant_lookup (display_dict, "uuid", "&s", &uuid);
      g_variant_lookup (display_dict, "display-name", "&s", &display_name);
      g_variant_lookup (display_dict, "priority", "u", &priority);
      g_variant_lookup (display_dict, "state", "u", &state);
      g_variant_lookup (display_dict, "protocol", "u", &protocol);
      g_variant_lookup (display_dict, "stream-unit-name", "&s", &stream_unit_name);
      g_variant_lookup (display_dict, "awaiting-pin", "b", &awaiting_pin);
      g_variant_lookup (display_dict, "missing-video-codecs", "^as", &missing_video);
      g_variant_lookup (display_dict, "missing-audio-codecs", "^as", &missing_audio);
      g_variant_lookup (display_dict, "missing-muxer-codecs", "^as", &missing_muxer);
      g_variant_lookup (display_dict, "missing-firewall-zone", "&s", &missing_firewall_zone);
      g_variant_lookup (display_dict, "protocols-available", "ai", &protocols_iter);
      g_variant_lookup (display_dict, "protocols-unproven", "ai", &unproven_iter);
      g_variant_lookup (display_dict, "preferred-protocol", "i", &preferred_protocol);
      g_variant_lookup (display_dict, "ip", "&s", &ip);
      g_variant_lookup (display_dict, "identity", "^as", &identity);

      if (!uuid || !*uuid)
        {
          g_variant_unref (display_dict);
          continue;
        }

      g_hash_table_add (seen_uuids, g_strdup (uuid));

      NdDisplayEntry *entry = g_hash_table_lookup (self->displays, uuid);
      guint32 old_state = (entry && entry->info) ? entry->info->state : ND_SINK_STATE_DISCONNECTED;
      const gchar *old_ip = (entry && entry->info) ? entry->info->ip : NULL;
      gboolean ip_first_learned = entry && (!old_ip || !*old_ip) && ip && *ip;
      gboolean is_new = entry == NULL;

      /* Record the display reachable at @ip (learning its MAC) before creating or
       * loading its entry, so saved settings resolve to the canonical (MAC-keyed)
       * entry even under a different protocol's name. Idempotent and only writes
       * on a real change, so it runs on every update to track a name flip. Only
       * for a display the user saved: note_online() creates the entry, so running
       * it here unconditionally would persist every display merely discovered.
       * (The save path itself calls it directly — that is where the entry, and
       * its MAC, are first created.) */
      /* Teach the store this display's stable identity FIRST: display_is_saved()
       * below must be able to reach the saved entry even though the name the
       * display is presented under now may be another protocol's spelling. */
      if (identity && identity[0])
        nd_display_store_note_identity (self->display_store, display_name, ip,
                                        (const gchar * const *) identity,
                                        g_strv_length (identity));

      if (ip && *ip && display_is_saved (self, display_name, ip))
        nd_display_store_note_online (self->display_store, display_name, ip);

      if (!entry)
        {
          /* New display */
          DisplayInfo *info = g_new0 (DisplayInfo, 1);
          info->uuid = g_strdup (uuid);
          info->display_name = g_strdup (display_name);
          info->priority = priority;
          info->state = state;
          info->protocol = protocol;
          info->preferred_protocol = -1;

          entry = create_display_entry (self, info);
          g_hash_table_insert (self->displays, g_strdup (uuid), entry);

          /* Set stream unit name if provided (for live sinks) */
          if (stream_unit_name && *stream_unit_name)
            {
              g_clear_pointer (&entry->stream_unit_name, g_free);
              entry->stream_unit_name = g_strdup (stream_unit_name);
            }

          g_debug ("NdClient: Added new display %s (%s)",
                   uuid, display_name ? display_name : "(unnamed)");
        }
      else
        {
          /* Update existing display */
          g_free (entry->info->display_name);
          entry->info->display_name = g_strdup (display_name);
          entry->info->priority = priority;
          entry->info->state = state;
          entry->info->protocol = protocol;

          /* Update stream unit name if provided (for live sinks); a display
           * no longer connecting or streaming has none. */
          if (stream_unit_name && *stream_unit_name)
            {
              g_clear_pointer (&entry->stream_unit_name, g_free);
              entry->stream_unit_name = g_strdup (stream_unit_name);
            }
          else if (!nd_display_state_is_active (state))
            g_clear_pointer (&entry->stream_unit_name, g_free);

          g_debug ("NdClient: Updated display %s, state=%s",
                   uuid, nd_pretty_state_name (state));
        }

      /* Refresh diagnostics (may appear or clear between updates) */
      g_clear_pointer (&entry->info->missing_video_codecs, g_free);
      g_clear_pointer (&entry->info->missing_audio_codecs, g_free);
      g_clear_pointer (&entry->info->missing_muxer_codecs, g_free);
      g_clear_pointer (&entry->info->missing_firewall_zone, g_free);
      if (missing_video && missing_video[0])
        entry->info->missing_video_codecs = g_strjoinv (", ", missing_video);
      if (missing_audio && missing_audio[0])
        entry->info->missing_audio_codecs = g_strjoinv (", ", missing_audio);
      if (missing_muxer && missing_muxer[0])
        entry->info->missing_muxer_codecs = g_strjoinv (", ", missing_muxer);
      if (missing_firewall_zone && *missing_firewall_zone)
        entry->info->missing_firewall_zone = g_strdup (missing_firewall_zone);

      /* Remember the previous unproven set to detect a forced protocol
       * becoming proven below. */
      g_autoptr(GArray) old_unproven = NULL;
      if (entry->info->protocols_unproven && entry->info->protocols_unproven->len > 0)
        {
          old_unproven = g_array_new (FALSE, FALSE, sizeof (gint));
          g_array_append_vals (old_unproven,
                               entry->info->protocols_unproven->data,
                               entry->info->protocols_unproven->len);
        }

      /* Refresh protocol availability + the daemon's preferred protocol (they
       * appear/change as more sinks for the same display are discovered). */
      if (entry->info->protocols_available)
        g_array_set_size (entry->info->protocols_available, 0);
      else
        entry->info->protocols_available = g_array_new (FALSE, FALSE, sizeof (gint));
      if (protocols_iter)
        {
          gint p;
          while (g_variant_iter_loop (protocols_iter, "i", &p))
            g_array_append_val (entry->info->protocols_available, p);
        }
      if (entry->info->protocols_unproven)
        g_array_set_size (entry->info->protocols_unproven, 0);
      else
        entry->info->protocols_unproven = g_array_new (FALSE, FALSE, sizeof (gint));
      if (unproven_iter)
        {
          gint p;
          while (g_variant_iter_loop (unproven_iter, "i", &p))
            g_array_append_val (entry->info->protocols_unproven, p);
        }
      entry->info->preferred_protocol = preferred_protocol;

      /* A forced protocol just proved itself (moved from unproven to
       * available): persist the user's protocol selection now — abilities are
       * recorded below from protocols-available, which now includes it. Saved
       * displays only; an unsaved display's forced protocol still streams, it is
       * just not written. */
      if (old_unproven && display_is_saved (self, entry->info->display_name, ip))
        for (guint i = 0; i < old_unproven->len; i++)
          {
            gint p = g_array_index (old_unproven, gint, i);

            if (p == entry->info->preferred_protocol &&
                protocols_array_contains (entry->info->protocols_available, p) &&
                !protocols_array_contains (entry->info->protocols_unproven, p))
              nd_display_store_save_protocol (self->display_store,
                                              entry->info->display_name, ip, p);
          }

      /* Remember the identity tokens the daemon published for this display. */
      g_clear_pointer (&entry->info->identity, g_strfreev);
      if (identity && identity[0])
        entry->info->identity = g_strdupv (identity);

      /* Persist the display's protocol abilities (its meta-sink's protocol set)
       * and its identity, so a remembered display keeps its full capability set
       * while offline. Recording is additive-only: merge the stored list with
       * the currently available set — a stored ability is never removed
       * automatically, so a protocols-available list shrunk by transient mDNS
       * failures (or by an injected-but-unproven protocol) cannot erase a
       * remembered ability. Only write when the union actually changed, to avoid
       * churning the file. Skip entirely when the saved entry provably belongs to
       * a different device reusing this name/IP, so its data is not polluted.
       * Saved displays only: both writes below would otherwise create the entry
       * and persist a display the user never asked to remember. */
      if (display_is_saved (self, entry->info->display_name, ip))
        {
          NdDisplaySettings s = { 0, };
          g_autoptr(GArray) merged = g_array_new (FALSE, FALSE, sizeof (gint));
          gboolean loaded, corroborated, changed = FALSE;

          /* @ip is the freshly-unpacked address; entry->info->ip is only updated
           * further below, so it would still be the previous one. */
          loaded = nd_display_store_load (self->display_store,
                                          entry->info->display_name, ip, &s);
          corroborated = !loaded ||
                         nd_display_store_identity_corroborate (
            (const gchar * const *) s.identity, s.n_identity,
            (const gchar * const *) entry->info->identity,
            entry->info->identity ? g_strv_length (entry->info->identity) : 0);

          if (corroborated)
            {
              if (loaded)
                for (gsize i = 0; i < s.n_protocols; i++)
                  g_array_append_val (merged, s.protocols[i]);

              for (guint i = 0; entry->info->protocols_available &&
                   i < entry->info->protocols_available->len; i++)
                {
                  gint p = g_array_index (entry->info->protocols_available, gint, i);

                  if (!protocols_array_contains (merged, p))
                    g_array_append_val (merged, p);
                }

              changed = merged->len > 0 &&
                        !nd_protocol_lists_equal (s.protocols, s.n_protocols,
                                                  (const gint *) merged->data, merged->len);
              if (changed)
                nd_display_store_save_protocols (self->display_store,
                                                 entry->info->display_name, ip,
                                                 (const gint *) merged->data, merged->len);
              /* @ip is the freshly-unpacked address; entry->info->ip is only
               * updated further below, so it would still be the previous one. */
              if (entry->info->identity && entry->info->identity[0])
                nd_display_store_save_identity (self->display_store,
                                                entry->info->display_name,
                                                ip,
                                                (const gchar * const *) entry->info->identity,
                                                g_strv_length (entry->info->identity));
            }
          nd_display_settings_clear (&s);
        }

      /* Surface a generic streaming failure via a toast. Missing-codec and
       * firewall-zone errors already show inline in the row subtitle, so only
       * toast a fresh transition into ERROR that has no such specific diagnostic. */
      if ((state & ND_SINK_STATE_ERROR) && !(old_state & ND_SINK_STATE_ERROR) &&
          !entry->info->missing_video_codecs && !entry->info->missing_audio_codecs &&
          !entry->info->missing_muxer_codecs && !entry->info->missing_firewall_zone)
        nd_client_show_toast (self,
                              g_strdup_printf (_("Streaming to “%s” failed"),
                                               (entry->info->display_name && *entry->info->display_name) ?
                                               entry->info->display_name : _("the display")));

      /* Remember the current IP on the entry (the MAC was already learned via
       * note_online above, before this entry's settings were loaded). */
      g_clear_pointer (&entry->info->ip, g_free);
      if (ip && *ip)
        entry->info->ip = g_strdup (ip);

      /* Apply remembered settings for a new entry now that its IP and protocol
      * sets are folded in (so remembered abilities can be re-injected), and
      * again when a later update first carries an IP — only then are the
      * canonical (MAC-keyed) settings resolvable, so a resolution/protocol
      * saved under another protocol's name still takes effect this session. */
      if (is_new || ip_first_learned)
        apply_saved_settings (self, entry);

      /* Rebuild the menu so the Protocol section and checkmarks track the
       * current availability/preference. */
      update_resolution_menu (self, entry);

      render_display_from_entry (self, entry);

      /* Catch-up: if the daemon reports this stream is holding for its on-screen
       * code (e.g. this client connected after the one-shot PinRequired), prompt
       * now. nd_client_prompt_pin dedups against an already-open dialog. */
      if (awaiting_pin && entry->stream_unit_name && *entry->stream_unit_name)
        {
          g_hash_table_add (awaiting, g_strdup (entry->stream_unit_name));
          if (!self->pin_dismissed ||
              !g_hash_table_contains (self->pin_dismissed, entry->stream_unit_name))
            nd_client_prompt_pin (self, entry->stream_unit_name);
        }

      g_variant_unref (display_dict);
    }

  /* Remove displays that are no longer present */
  GHashTableIter hash_iter;
  gpointer key, value;
  GList *to_remove = NULL;

  g_hash_table_iter_init (&hash_iter, self->displays);
  while (g_hash_table_iter_next (&hash_iter, &key, &value))
    {
      const gchar *uuid = key;
      if (!g_hash_table_contains (seen_uuids, uuid))
        {
          NdDisplayEntry *entry = value;
          if (entry->row)
            adw_preferences_group_remove (self->displays_group,
                                          GTK_WIDGET (entry->row));
          to_remove = g_list_prepend (to_remove, g_strdup (uuid));
        }
    }

  for (GList *l = to_remove; l; l = l->next)
    {
      g_debug ("NdClient: Removing display %s", (char *) l->data);
      g_hash_table_remove (self->displays, l->data);
    }

  g_list_free_full (to_remove, g_free);
  g_hash_table_unref (seen_uuids);

  /* A dismissal lasts until its stream stops waiting for a code. */
  if (self->pin_dismissed)
    g_hash_table_foreach_remove (self->pin_dismissed, not_in_set_cb, awaiting);

  /* Rebuild the dimmed rows for saved-but-offline displays now that the online
   * set has settled. */
  sync_offline_displays (self);
}

/* ------------------------------------------------------------
 * Manager properties changed callback
 * ------------------------------------------------------------ */
static void
on_manager_properties_changed (GDBusProxy *proxy,
                               GVariant   *changed_properties,
                               GStrv       invalidated_properties,
                               gpointer    user_data)
{
  NdClient *self = ND_CLIENT (user_data);
  gboolean need_page_update = FALSE;
  gboolean protocols_toggled = FALSE;

  g_debug ("NdClient: on_manager_properties_changed called");

  GVariant *displays = g_variant_lookup_value (changed_properties,
                                               "Displays",
                                               G_VARIANT_TYPE ("aa{sv}"));
  if (displays)
    {
      g_debug ("NdClient: Displays property changed");
      update_displays_from_variant (self, displays);
      g_variant_unref (displays);
      need_page_update = TRUE;
    }

  /* Check for properties that affect page visibility */
  GVariant *v;
  if ((v = g_variant_lookup_value (changed_properties, "HasProviders", NULL)))
    {
      g_variant_unref (v);
      need_page_update = TRUE;
    }
  if ((v = g_variant_lookup_value (changed_properties, "CcEnabled", NULL)))
    {
      /* The switches follow a change made by another client too. */
      adw_switch_row_set_active (self->cc_enabled_switch, g_variant_get_boolean (v));
      g_variant_unref (v);
      need_page_update = TRUE;
      protocols_toggled = TRUE;
    }
  if ((v = g_variant_lookup_value (changed_properties, "ApEnabled", NULL)))
    {
      adw_switch_row_set_active (self->ap_enabled_switch, g_variant_get_boolean (v));
      g_variant_unref (v);
      need_page_update = TRUE;
      protocols_toggled = TRUE;
    }
  if ((v = g_variant_lookup_value (changed_properties, "WfdP2pEnabled", NULL)))
    {
      adw_switch_row_set_active (self->wfd_p2p_enabled_switch, g_variant_get_boolean (v));
      g_variant_unref (v);
      need_page_update = TRUE;
      protocols_toggled = TRUE;
    }
  if ((v = g_variant_lookup_value (changed_properties, "WfdMiceEnabled", NULL)))
    {
      adw_switch_row_set_active (self->wfd_mice_enabled_switch, g_variant_get_boolean (v));
      g_variant_unref (v);
      need_page_update = TRUE;
      protocols_toggled = TRUE;
    }
  if ((v = g_variant_lookup_value (changed_properties, "Discovering", NULL)))
    {
      g_variant_unref (v);
      need_page_update = TRUE;
    }

  /* Rebuild each row's protocol menu: the "Not Detected" force entries are
   * gated on the daemon's *Enabled properties, so a toggle changes them even
   * without an accompanying Displays update. */
  if (protocols_toggled)
    {
      GHashTableIter iter;
      gpointer value;

      g_hash_table_iter_init (&iter, self->displays);
      while (g_hash_table_iter_next (&iter, NULL, &value))
        update_resolution_menu (self, value);
    }

  if (need_page_update)
    update_visible_page (self);
}

/* ------------------------------------------------------------
 * Protocol enable switch handlers
 * ------------------------------------------------------------ */
static void
on_cc_enabled_switch_toggled (AdwSwitchRow *row, GParamSpec *pspec, NdClient *self)
{
  if (!self->manager)
    return;

  gboolean enabled = adw_switch_row_get_active (row);
  nd_dbus_manager_set_cc_enabled (self->manager, enabled);
  g_debug ("NdClient: Set Chromecast enabled = %s", enabled ? "true" : "false");
}

static void
on_ap_enabled_switch_toggled (AdwSwitchRow *row, GParamSpec *pspec, NdClient *self)
{
  if (!self->manager)
    return;

  gboolean enabled = adw_switch_row_get_active (row);
  nd_dbus_manager_set_ap_enabled (self->manager, enabled);
  g_debug ("NdClient: Set AirPlay enabled = %s", enabled ? "true" : "false");
}

static void
on_wfd_p2p_enabled_switch_toggled (AdwSwitchRow *row, GParamSpec *pspec, NdClient *self)
{
  if (!self->manager)
    return;

  gboolean enabled = adw_switch_row_get_active (row);
  nd_dbus_manager_set_wfd_p2p_enabled (self->manager, enabled);
  g_debug ("NdClient: Set Miracast Wi-Fi P2P enabled = %s", enabled ? "true" : "false");
}

static void
on_wfd_mice_enabled_switch_toggled (AdwSwitchRow *row, GParamSpec *pspec, NdClient *self)
{
  if (!self->manager)
    return;

  gboolean enabled = adw_switch_row_get_active (row);
  nd_dbus_manager_set_wfd_mice_enabled (self->manager, enabled);
  g_debug ("NdClient: Set Miracast mDNS enabled = %s", enabled ? "true" : "false");
}

/* ------------------------------------------------------------
 * Window focus changed - enable/disable discovery
 * ------------------------------------------------------------ */
static void
on_window_active_changed (NdClient *self, GParamSpec *pspec, gpointer user_data)
{
  if (!self->manager)
    return;

  gboolean is_active = gtk_window_is_active (GTK_WINDOW (self));
  gboolean is_visible = gtk_widget_get_visible (GTK_WIDGET (self));

  /* Only discover when window is visible AND focused */
  gboolean should_discover = is_active && is_visible;
  nd_dbus_manager_set_discovering (self->manager, should_discover);
  g_debug ("NdClient: Window active=%s visible=%s, set discovery = %s",
           is_active ? "true" : "false",
           is_visible ? "true" : "false",
           should_discover ? "true" : "false");
}

/* ------------------------------------------------------------
 * Manager proxy ready callback
 * ------------------------------------------------------------ */
/* ------------------------------------------------------------
 * AirPlay protocol on-screen PIN prompt (relayed from the daemon)
 * ------------------------------------------------------------ */
static void
on_provide_pin_finished (GObject      *source,
                         GAsyncResult *res,
                         gpointer      user_data)
{
  NdDBusManager *proxy = ND_DBUS_MANAGER (source);

  g_autoptr(GError) error = NULL;

  if (!nd_dbus_manager_call_provide_pin_finish (proxy, res, &error) &&
      !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    g_warning ("NdClient: ProvidePin async failed: %s",
               error ? error->message : "no error");
}

/* What the shared pairing-code dialog is prompting for. The client is a weak
 * reference: the dialog lives inside the window, so holding the window would
 * keep both alive forever, and the dialog's final callback can come after the
 * window has gone. */
typedef struct
{
  GWeakRef client;
  gchar   *stream_unit_name;
} NdClientPinRequest;

static void
nd_client_pin_request_free (gpointer user_data)
{
  NdClientPinRequest *request = user_data;

  g_weak_ref_clear (&request->client);
  g_free (request->stream_unit_name);
  g_free (request);
}

/* The dialog answers here exactly once: @pin is the four-digit code the user
 * confirmed, or NULL if the prompt was cancelled or dismissed. */
static void
on_client_pin_provided_cb (const gchar *pin, gpointer user_data)
{
  NdClientPinRequest *request = user_data;

  g_autoptr(NdClient) self = g_weak_ref_get (&request->client);

  if (!self)
    return;

  if (pin != NULL && self->manager)
    nd_dbus_manager_call_provide_pin (self->manager, request->stream_unit_name, pin,
                                      self->cancellable,
                                      on_provide_pin_finished, NULL);

  /* Dialog closed: allow a later re-prompt for this stream (e.g. wrong code). */
  if (self->pin_prompts)
    g_hash_table_remove (self->pin_prompts, request->stream_unit_name);
  if (pin == NULL && self->pin_dismissed)
    g_hash_table_add (self->pin_dismissed, g_strdup (request->stream_unit_name));
}

/* Ask the user for the code shown on the receiver and send it back via
 * Manager.ProvidePin, keyed by @stream_unit_name. Deduplicated: a live
 * PinRequired signal and the awaiting-pin catch-up cannot open two dialogs for
 * the same stream. */
static void
nd_client_prompt_pin (NdClient    *self,
                      const gchar *stream_unit_name)
{
  NdClientPinRequest *request;
  AdwDialog *dialog;
  const char *display_name = NULL;

  if (!stream_unit_name || !*stream_unit_name)
    return;

  /* One dialog per stream unit. */
  if (self->pin_prompts && g_hash_table_contains (self->pin_prompts, stream_unit_name))
    return;

  /* Resolve the display this stream belongs to (for a friendlier prompt); the
   * displays table is uuid-keyed, so match on the stored stream unit name. */
  if (stream_unit_name && *stream_unit_name && self->displays)
    {
      GHashTableIter iter;
      gpointer value;

      g_hash_table_iter_init (&iter, self->displays);
      while (g_hash_table_iter_next (&iter, NULL, &value))
        {
          NdDisplayEntry *e = value;

          if (e->stream_unit_name &&
              g_strcmp0 (e->stream_unit_name, stream_unit_name) == 0)
            {
              display_name = e->info ? e->info->display_name : NULL;
              break;
            }
        }
    }

  request = g_new0 (NdClientPinRequest, 1);
  g_weak_ref_init (&request->client, self);
  request->stream_unit_name = g_strdup (stream_unit_name);

  dialog = nd_pin_dialog_present (GTK_WIDGET (self), display_name,
                                  on_client_pin_provided_cb,
                                  request, nd_client_pin_request_free);
  if (dialog && self->pin_prompts)
    g_hash_table_insert (self->pin_prompts, g_strdup (stream_unit_name),
                         g_object_ref (dialog));
}

/* Close every open pairing-code prompt: the daemon that asked is gone, and a
 * code typed into one would reach its successor, or nobody. */
static void
nd_client_close_pin_prompts (NdClient *self)
{
  g_autoptr(GPtrArray) dialogs = NULL;
  GHashTableIter iter;
  gpointer dialog;

  if (!self->pin_prompts)
    return;

  /* Empty the table first: each prompt answers (and removes itself) as it closes. */
  dialogs = g_ptr_array_new_with_free_func (g_object_unref);
  g_hash_table_iter_init (&iter, self->pin_prompts);
  while (g_hash_table_iter_next (&iter, NULL, &dialog))
    g_ptr_array_add (dialogs, g_object_ref (dialog));
  g_hash_table_remove_all (self->pin_prompts);

  for (guint i = 0; i < dialogs->len; i++)
    adw_dialog_force_close (ADW_DIALOG (g_ptr_array_index (dialogs, i)));
}

/* Live relay: the daemon fired PinRequired for a stream present in this session. */
static void
on_manager_pin_required (NdDBusManager *proxy,
                         const gchar   *stream_unit_name,
                         gpointer       user_data)
{
  NdClient *self = ND_CLIENT (user_data);

  g_debug ("NdClient: pairing code requested for stream unit %s",
           stream_unit_name ? stream_unit_name : "(null)");
  /* A fresh request from the daemon, even after a dismissal. */
  if (stream_unit_name && self->pin_dismissed)
    g_hash_table_remove (self->pin_dismissed, stream_unit_name);
  nd_client_prompt_pin (self, stream_unit_name);
}

/* The daemon dropped a forced protocol whose stream ended in an error (the
* manual sink is already removed and the preference reset to automatic). */
static void
on_manager_display_protocol_failed (NdDBusManager *proxy,
                                    const gchar   *sink_uuid,
                                    gint           protocol,
                                    const gchar   *protocol_name,
                                    gpointer       user_data)
{
  NdClient *self = ND_CLIENT (user_data);

  g_debug ("NdClient: forced protocol %d failed for %s",
           protocol, sink_uuid ? sink_uuid : "(null)");

  nd_client_show_toast (self,
                        g_strdup_printf (_("Could not connect via %s. The display may not support it."),
                                         (protocol_name && *protocol_name) ?
                                         protocol_name :
                                         nd_pretty_protocol_name ((NdSinkProtocol) protocol)));

  /* Mirror the monolith: the daemon reset the preference to automatic when it
   * dropped the forced sink, so restore the previously saved preference. */
  if (self->manager && sink_uuid && *sink_uuid)
    {
      NdDisplayEntry *entry = g_hash_table_lookup (self->displays, sink_uuid);

      if (entry && entry->info &&
          entry->info->display_name && *entry->info->display_name)
        {
          NdDisplaySettings s = { 0, };
          /* Fall back to the session's own pick: an UNSAVED display has nothing
           * in the store, and resetting it to Automatic would silently discard a
           * choice the user made this session. */
          gint restored = entry->pre_force_protocol;

          if (nd_display_store_load (self->display_store,
                                     entry->info->display_name,
                                     entry->info->ip, &s) &&
              s.preferred_protocol >= 0)
            restored = s.preferred_protocol;
          nd_display_settings_clear (&s);

          if (restored >= 0)
            {
              entry->info->preferred_protocol = restored;
              nd_dbus_manager_call_set_display_protocol (self->manager,
                                                         sink_uuid,
                                                         restored,
                                                         self->cancellable,
                                                         on_set_protocol_finished,
                                                         NULL);
            }
        }
    }
}

typedef struct
{
  GWeakRef client;
  guint    generation;
  gchar   *owner;
} NdClientManagerRequest;

static void
nd_client_manager_request_free (NdClientManagerRequest *request)
{
  g_weak_ref_clear (&request->client);
  g_free (request->owner);
  g_free (request);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (NdClientManagerRequest, nd_client_manager_request_free)

static void
nd_client_clear_manager (NdClient *self)
{
  if (self->manager)
    g_signal_handlers_disconnect_by_data (self->manager, self);
  g_clear_object (&self->manager);
}

/* Forget the current daemon: its proxy, a proxy construction still in flight
 * and the calls still pending on the old proxy. */
static void
nd_client_reset_manager (NdClient *self)
{
  self->manager_generation++;
  nd_client_clear_manager (self);

  g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);
  if (!self->disposing)
    self->cancellable = g_cancellable_new ();
}

static void
on_manager_ready (GObject      *source,
                  GAsyncResult *res,
                  gpointer      user_data)
{
  g_autoptr(NdClientManagerRequest) request = user_data;
  g_autoptr(GError) error = NULL;
  g_autoptr(NdDBusManager) proxy =
    nd_dbus_manager_proxy_new_for_bus_finish (res, &error);
  g_autoptr(NdClient) self = g_weak_ref_get (&request->client);
  NdDBusManager *mgr = proxy;

  /* Always finish the async operation, even after close or daemon replacement. */
  if (!self || request->generation != self->manager_generation)
    return;

  if (!mgr)
    {
      g_warning ("NdClient: Failed to create Manager proxy: %s",
                 error ? error->message : "no error");
      return;
    }

  g_autofree gchar *owner = g_dbus_proxy_get_name_owner (G_DBUS_PROXY (mgr));
  if (g_strcmp0 (owner, request->owner) != 0)
    return;

  nd_client_clear_manager (self);
  self->manager = g_steal_pointer (&proxy);

  g_debug ("NdClient: Manager proxy ready");

  /* Connect to properties changed */
  g_signal_connect_object (self->manager,
                           "g-properties-changed",
                           G_CALLBACK (on_manager_properties_changed),
                           self, 0);

  /* First-time AirPlay protocol pairing: the daemon relays the stream's prompt here.
   * Per-proxy, so it re-attaches whenever the daemon reappears. */
  g_signal_connect_object (self->manager,
                           "pin-required",
                           G_CALLBACK (on_manager_pin_required),
                           self, 0);

  /* A forced (unproven) protocol failed to stream: surface the error. */
  g_signal_connect_object (self->manager,
                           "display-protocol-failed",
                           G_CALLBACK (on_manager_display_protocol_failed),
                           self, 0);

  /* Sync protocol enable switches from daemon state */
  adw_switch_row_set_active (self->cc_enabled_switch,
                             nd_dbus_manager_get_cc_enabled (mgr));
  adw_switch_row_set_active (self->ap_enabled_switch,
                             nd_dbus_manager_get_ap_enabled (mgr));
  adw_switch_row_set_active (self->wfd_p2p_enabled_switch,
                             nd_dbus_manager_get_wfd_p2p_enabled (mgr));
  adw_switch_row_set_active (self->wfd_mice_enabled_switch,
                             nd_dbus_manager_get_wfd_mice_enabled (mgr));

  /* Enable discovery if window is currently active and visible */
  gboolean is_active = gtk_window_is_active (GTK_WINDOW (self));
  gboolean is_visible = gtk_widget_get_visible (GTK_WIDGET (self));
  gboolean should_discover = is_active && is_visible;
  nd_dbus_manager_set_discovering (mgr, should_discover);
  g_debug ("NdClient: Set discovery = %s (active=%s, visible=%s)",
           should_discover ? "true" : "false",
           is_active ? "true" : "false",
           is_visible ? "true" : "false");

  /* Initial load of displays */
  GVariant *displays = nd_dbus_manager_get_displays (self->manager);
  if (displays)
    update_displays_from_variant (self, displays);

  /* Update the visible page based on current state */
  update_visible_page (self);
}

/* ------------------------------------------------------------
 * Watch for daemon appearing/disappearing
 * ------------------------------------------------------------ */
static void
on_daemon_appeared (GDBusConnection *connection,
                    const gchar     *name,
                    const gchar     *name_owner,
                    gpointer         user_data)
{
  NdClient *self = ND_CLIENT (user_data);

  if (self->disposing)
    return;

  nd_client_reset_manager (self);

  NdClientManagerRequest *request = g_new0 (NdClientManagerRequest, 1);
  g_weak_ref_init (&request->client, self);
  request->generation = self->manager_generation;
  request->owner = g_strdup (name_owner);

  g_debug ("NdClient: Daemon appeared (%s)", name_owner);

  /* Create Manager proxy */
  nd_dbus_manager_proxy_new_for_bus (
    G_BUS_TYPE_SESSION,
    G_DBUS_PROXY_FLAGS_NONE,
    "org.gnome.NetworkDisplays.Manager",
    "/org/gnome/NetworkDisplays/Manager",
    self->cancellable,
    (GAsyncReadyCallback) on_manager_ready,
    request);
}

static void
on_daemon_vanished (GDBusConnection *connection,
                    const gchar     *name,
                    gpointer         user_data)
{
  NdClient *self = ND_CLIENT (user_data);

  if (self->disposing)
    return;

  g_debug ("NdClient: Daemon vanished");

  nd_client_close_pin_prompts (self);
  clear_display_rows (self);
  nd_client_reset_manager (self);

  update_visible_page (self);
}

/* ------------------------------------------------------------
 * Dispose + class/instance init
 * ------------------------------------------------------------ */
static void
nd_client_dispose (GObject *object)
{
  NdClient *self = ND_CLIENT (object);

  self->disposing = TRUE;

  if (self->name_watch_id)
    {
      g_bus_unwatch_name (self->name_watch_id);
      self->name_watch_id = 0;
    }

  /* Only while still shown: hiding the window already turned discovery off. */
  if (self->manager && gtk_widget_get_visible (GTK_WIDGET (self)))
    {
      nd_dbus_manager_set_discovering (self->manager, FALSE);
      g_debug ("NdClient: Disabled discovery");
    }
  nd_client_reset_manager (self);

  if (self->displays)
    {
      clear_display_rows (self);
      g_hash_table_unref (self->displays);
      self->displays = NULL;
    }

  g_clear_pointer (&self->offline_rows, g_ptr_array_unref);
  g_clear_pointer (&self->pin_prompts, g_hash_table_unref);
  g_clear_pointer (&self->pin_dismissed, g_hash_table_unref);

  g_clear_object (&self->display_store);
  g_clear_object (&self->preferences_dialog);

  G_OBJECT_CLASS (nd_client_parent_class)->dispose (object);
}

static void
nd_client_class_init (NdClientClass *klass)
{
  GObjectClass *oclass = G_OBJECT_CLASS (klass);

  oclass->dispose = nd_client_dispose;

  gtk_widget_class_set_template_from_resource (GTK_WIDGET_CLASS (klass),
                                               "/org/gnome/NetworkDisplays/Client/nd-client.ui");
  gtk_widget_class_bind_template_child (GTK_WIDGET_CLASS (klass), NdClient, toast_overlay);
  gtk_widget_class_bind_template_child (GTK_WIDGET_CLASS (klass), NdClient, main_stack);
  gtk_widget_class_bind_template_child (GTK_WIDGET_CLASS (klass), NdClient, find_spinner);
  gtk_widget_class_bind_template_child (GTK_WIDGET_CLASS (klass), NdClient, preferences_page);
  gtk_widget_class_bind_template_child (GTK_WIDGET_CLASS (klass), NdClient, displays_group);
  gtk_widget_class_bind_template_child (GTK_WIDGET_CLASS (klass), NdClient, placeholder_row);
}

/* ------------------------------------------------------------
 * Preferences dialog + primary-menu actions
 * ------------------------------------------------------------ */
static void
nd_client_build_preferences (NdClient *self)
{
  AdwPreferencesPage *page;
  AdwPreferencesGroup *group;

  self->preferences_dialog = ADW_DIALOG (adw_preferences_dialog_new ());

  page = ADW_PREFERENCES_PAGE (adw_preferences_page_new ());

  group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (group, _("Discovery Protocols"));
  adw_preferences_group_set_description (
    group, _("Choose which protocols to use when searching for displays."));

  self->wfd_p2p_enabled_switch = ADW_SWITCH_ROW (adw_switch_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->wfd_p2p_enabled_switch),
                                 _("Miracast (Wi-Fi Direct)"));
  adw_switch_row_set_active (self->wfd_p2p_enabled_switch, TRUE);
  adw_preferences_group_add (group, GTK_WIDGET (self->wfd_p2p_enabled_switch));

  self->wfd_mice_enabled_switch = ADW_SWITCH_ROW (adw_switch_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->wfd_mice_enabled_switch),
                                 _("Miracast (mDNS)"));
  adw_switch_row_set_active (self->wfd_mice_enabled_switch, TRUE);
  adw_preferences_group_add (group, GTK_WIDGET (self->wfd_mice_enabled_switch));

  self->cc_enabled_switch = ADW_SWITCH_ROW (adw_switch_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->cc_enabled_switch),
                                 _("Chromecast (mDNS)"));
  adw_switch_row_set_active (self->cc_enabled_switch, TRUE);
  adw_preferences_group_add (group, GTK_WIDGET (self->cc_enabled_switch));

  self->ap_enabled_switch = ADW_SWITCH_ROW (adw_switch_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->ap_enabled_switch),
                                 _("AirPlay protocol (mDNS)"));
  adw_switch_row_set_active (self->ap_enabled_switch, TRUE);
  adw_preferences_group_add (group, GTK_WIDGET (self->ap_enabled_switch));

  adw_preferences_page_add (page, group);
  adw_preferences_dialog_add (ADW_PREFERENCES_DIALOG (self->preferences_dialog), page);

  /* Held by the client so it can be presented repeatedly. */
  g_object_ref_sink (self->preferences_dialog);
}

static void
on_preferences_action (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  NdClient *self = ND_CLIENT (user_data);

  if (self->preferences_dialog)
    adw_dialog_present (self->preferences_dialog, GTK_WIDGET (self));
}

static void
on_about_action (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  NdClient *self = ND_CLIENT (user_data);
  AdwDialog *about = adw_about_dialog_new ();
  const char *developers[] = {
    "Benjamin Berg",
    "Christian Glombek",
    "The GNOME Network Displays Contributors",
    NULL
  };

  adw_about_dialog_set_application_name (ADW_ABOUT_DIALOG (about), _("Network Displays"));
  adw_about_dialog_set_application_icon (ADW_ABOUT_DIALOG (about), "org.gnome.NetworkDisplays");
  adw_about_dialog_set_developer_name (ADW_ABOUT_DIALOG (about), _("The GNOME Project"));
  adw_about_dialog_set_version (ADW_ABOUT_DIALOG (about), PACKAGE_VERSION);
  adw_about_dialog_set_copyright (ADW_ABOUT_DIALOG (about), "© 2020–2026 The GNOME Project");
  adw_about_dialog_set_developers (ADW_ABOUT_DIALOG (about), developers);
  adw_about_dialog_set_translator_credits (ADW_ABOUT_DIALOG (about), _("translator-credits"));
  adw_about_dialog_set_license_type (ADW_ABOUT_DIALOG (about), GTK_LICENSE_GPL_3_0);
  adw_about_dialog_set_website (ADW_ABOUT_DIALOG (about),
                                "https://gitlab.gnome.org/GNOME/gnome-network-displays");
  adw_about_dialog_set_issue_url (ADW_ABOUT_DIALOG (about),
                                  "https://gitlab.gnome.org/GNOME/gnome-network-displays/-/work_items");
  adw_dialog_present (about, GTK_WIDGET (self));
}

static void
nd_client_init (NdClient *self)
{
  g_debug ("NdClient: initializing");

  self->displays = g_hash_table_new_full (
    g_str_hash,
    g_str_equal,
    g_free,
    _nd_display_entry_removed
                                         );

  self->display_store = nd_display_store_new ();
  self->offline_rows = g_ptr_array_new ();
  self->pin_prompts = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  self->pin_dismissed = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

  self->cancellable = g_cancellable_new ();

  gtk_widget_init_template (GTK_WIDGET (self));

  gtk_window_set_resizable (GTK_WINDOW (self), TRUE);
  gtk_widget_add_css_class (GTK_WIDGET (self->displays_group), "boxed-list");

  /* Add resolution action */
  GSimpleAction *res_action = g_simple_action_new ("set-resolution",
                                                   G_VARIANT_TYPE ("(suud)"));
  g_signal_connect (res_action,
                    "activate",
                    G_CALLBACK (on_resolution_action_activated),
                    self);
  g_action_map_add_action (G_ACTION_MAP (self), G_ACTION (res_action));
  g_object_unref (res_action);

  /* Add per-display protocol-selection action */
  GSimpleAction *proto_action = g_simple_action_new ("set-protocol",
                                                     G_VARIANT_TYPE ("(si)"));
  g_signal_connect (proto_action,
                    "activate",
                    G_CALLBACK (on_protocol_action_activated),
                    self);
  g_action_map_add_action (G_ACTION_MAP (self), G_ACTION (proto_action));
  g_object_unref (proto_action);

  /* Force an undiscovered protocol onto an online display */
  GSimpleAction *force_action = g_simple_action_new ("force-protocol",
                                                     G_VARIANT_TYPE ("(si)"));
  g_signal_connect (force_action,
                    "activate",
                    G_CALLBACK (on_force_protocol_action_activated),
                    self);
  g_action_map_add_action (G_ACTION_MAP (self), G_ACTION (force_action));
  g_object_unref (force_action);

  /* Build the preferences dialog (this creates the protocol switch rows) */
  nd_client_build_preferences (self);

  /* Primary-menu actions */
  GSimpleAction *prefs_action = g_simple_action_new ("preferences", NULL);
  g_signal_connect (prefs_action, "activate", G_CALLBACK (on_preferences_action), self);
  g_action_map_add_action (G_ACTION_MAP (self), G_ACTION (prefs_action));
  g_object_unref (prefs_action);

  GSimpleAction *about_action = g_simple_action_new ("about", NULL);
  g_signal_connect (about_action, "activate", G_CALLBACK (on_about_action), self);
  g_action_map_add_action (G_ACTION_MAP (self), G_ACTION (about_action));
  g_object_unref (about_action);

  /* Initially show the "no daemon" page */
  adw_view_stack_set_visible_child_name (self->main_stack, "no-daemon");

  /* Connect protocol enable switch handlers */
  g_signal_connect (self->cc_enabled_switch,
                    "notify::active",
                    G_CALLBACK (on_cc_enabled_switch_toggled),
                    self);

  g_signal_connect (self->ap_enabled_switch,
                    "notify::active",
                    G_CALLBACK (on_ap_enabled_switch_toggled),
                    self);

  g_signal_connect (self->wfd_p2p_enabled_switch,
                    "notify::active",
                    G_CALLBACK (on_wfd_p2p_enabled_switch_toggled),
                    self);

  g_signal_connect (self->wfd_mice_enabled_switch,
                    "notify::active",
                    G_CALLBACK (on_wfd_mice_enabled_switch_toggled),
                    self);

  /* Track window focus and visibility to enable/disable discovery */
  g_signal_connect (self,
                    "notify::is-active",
                    G_CALLBACK (on_window_active_changed),
                    NULL);
  g_signal_connect (self,
                    "notify::visible",
                    G_CALLBACK (on_window_active_changed),
                    NULL);

  /* Watch for daemon */
  self->name_watch_id = g_bus_watch_name (
    G_BUS_TYPE_SESSION,
    "org.gnome.NetworkDisplays.Manager",
    G_BUS_NAME_WATCHER_FLAGS_NONE,
    on_daemon_appeared,
    on_daemon_vanished,
    self,
    NULL);
}

/* ------------------------------------------------------------
 * Constructor convenience
 * ------------------------------------------------------------ */
NdClient *
nd_client_new (AdwApplication *app)
{
  g_return_val_if_fail (ADW_IS_APPLICATION (app), NULL);
  return g_object_new (ND_TYPE_CLIENT, "application", app, NULL);
}
