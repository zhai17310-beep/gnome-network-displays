/*
 * nd-client.c
 *
 * GNOME Network Displays client.
 * Lists displays from the Manager.Displays property.
 * Row activation (or the play button) starts streaming; the stop button ends it.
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

  /* The window that owns this entry (borrowed): the settings dialog's callbacks
   * are handed the entry, and they need the client to reach the store and the
   * daemon. The entry never outlives the client's use of it — the dialog is
   * force-closed when the entry drops. */
  NdClient *client;

  /* Suffix widgets */
  GtkStack        *suffix_stack;           /* "idle" / "streaming" */
  GtkToggleButton *save_button;            /* star: remember this display */
  GtkButton       *settings_button;        /* opens the per-display settings dialog */
  GtkButton       *stop_button;

  /* What the settings dialog shows, rebuilt by update_display_settings(). */
  GMenuModel *resolution_menu;
  GMenuModel *framerate_menu;
  GArray     *protocols;                   /* NdProtocolEntry: every protocol offered */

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
  g_clear_object (&entry->framerate_menu);
  g_clear_pointer (&entry->protocols, g_array_unref);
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
  GtkStack            *main_stack;
  AdwSpinner          *find_spinner;

  AdwPreferencesPage  *preferences_page;
  AdwPreferencesGroup *displays_group;
  AdwActionRow        *placeholder_row;

  /* Protocol enable switches (rows in the preferences dialog, built in C) */
  GtkWidget      *protocol_editor;  /* the merged enable + priority list */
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
      gtk_stack_set_visible_child_name (self->main_stack, "no-daemon");
      gtk_widget_set_visible (GTK_WIDGET (self->find_spinner), FALSE);
      return;
    }

  /* Check if we have network adapters */
  gboolean has_providers = nd_dbus_manager_get_has_providers (self->manager);
  if (!has_providers)
    {
      g_debug ("NdClient: Switching to page 'no-adapter' (has_providers=%d)", has_providers);
      gtk_stack_set_visible_child_name (self->main_stack, "no-adapter");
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
      gtk_stack_set_visible_child_name (self->main_stack, "no-protocols");
      gtk_widget_set_visible (GTK_WIDGET (self->find_spinner), FALSE);
      return;
    }

  /* Show the displays page */
  guint num_displays = g_hash_table_size (self->displays);
  g_debug ("NdClient: Switching to page 'displays' (num_displays=%u)", num_displays);
  gtk_stack_set_visible_child_name (self->main_stack, "displays");

  /* Show placeholder row when no displays are found */
  gboolean has_displays = num_displays > 0;
  gtk_widget_set_visible (GTK_WIDGET (self->placeholder_row), !has_displays);

  /* Show the spinner whenever discovery is running: reaching here means at least
   * one protocol is enabled, and any of them may still turn up a display. */
  gboolean discovering = nd_dbus_manager_get_discovering (self->manager);
  gtk_widget_set_visible (GTK_WIDGET (self->find_spinner), discovering);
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

/* Show a dimmed row with a Wake button for each remembered display that has a
 * known MAC and is not currently online, so the user can power it on. Rebuilt on
 * every resync. */
static void sync_offline_displays (NdClient *self);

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
 * Forgetting a display, with an undo
 * ------------------------------------------------------------ */

/* A forgotten display's stored settings, snapshotted before its entry is
 * dropped. Owned by the toast that offers the undo, so it goes away with it. */
typedef struct
{
  gchar            *key;
  gchar            *ip;
  NdDisplaySettings settings;
} NdForgottenDisplay;

static void
nd_forgotten_display_free (gpointer data)
{
  NdForgottenDisplay *forgotten = data;

  nd_display_settings_clear (&forgotten->settings);
  g_free (forgotten->key);
  g_free (forgotten->ip);
  g_free (forgotten);
}

static void
on_undo_forget_clicked (AdwToast *toast, gpointer user_data)
{
  NdClient *self = ND_CLIENT (user_data);
  NdForgottenDisplay *forgotten = g_object_get_data (G_OBJECT (toast), "nd-forgotten");
  GHashTableIter iter;
  gpointer value;

  if (!forgotten)
    return;

  nd_display_store_save (self->display_store, forgotten->key, forgotten->ip,
                         &forgotten->settings);

  g_debug ("NdClient: Restored forgotten display %s", forgotten->key);

  /* Put the stars — and the saved-but-offline rows — back in step with the store. */
  g_hash_table_iter_init (&iter, self->displays);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    update_save_button (self, value);
  sync_offline_displays (self);
}

/* Like nd_client_show_toast(), but with an Undo button that restores
 * @forgotten. Takes ownership of @message and of @forgotten. */
static void
nd_client_show_undo_toast (NdClient           *self,
                           gchar              *message,
                           NdForgottenDisplay *forgotten)
{
  g_autofree gchar *owned = message;
  AdwToast *toast;

  if (!self->toast_overlay)
    {
      nd_forgotten_display_free (forgotten);
      return;
    }

  toast = adw_toast_new (owned);
  adw_toast_set_use_markup (toast, FALSE);
  adw_toast_set_button_label (toast, _("Undo"));
  g_object_set_data_full (G_OBJECT (toast), "nd-forgotten", forgotten,
                          nd_forgotten_display_free);
  /* A toast can outlive the window it was raised on; tie the handler to it. */
  g_signal_connect_object (toast, "button-clicked",
                           G_CALLBACK (on_undo_forget_clicked), self, 0);

  adw_toast_overlay_add_toast (self->toast_overlay, toast);
}

/* Drop the display saved as @key (reachable at @ip, or NULL while offline) from
 * the store, offering an undo: the entry holds the resolution, protocol ranking,
 * abilities, identity and hardware address, none of which can be recovered. */
static void
nd_client_forget_display (NdClient    *self,
                          const gchar *key,
                          const gchar *ip)
{
  NdForgottenDisplay *forgotten = g_new0 (NdForgottenDisplay, 1);
  const gchar *name;

  forgotten->key = g_strdup (key);
  forgotten->ip = g_strdup (ip);
  /* A load that finds nothing leaves the snapshot untouched, and 0 is a real
   * protocol — so seed the "automatic" preference rather than protocol 0. */
  forgotten->settings.preferred_protocol = -1;
  nd_display_store_load (self->display_store, key, ip, &forgotten->settings);

  nd_display_store_remove (self->display_store, key, ip);

  name = forgotten->settings.name ? forgotten->settings.name : key;
  nd_client_show_undo_toast (self,
                             g_strdup_printf (_("“%s” forgotten"), name),
                             forgotten);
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
    _("Unnamed Display");

  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (entry->row), name);

  const char *state_str = nd_pretty_state_name (entry->info->state);
  const char *proto_str = nd_pretty_protocol_name (entry->info->protocol);

  /* Surface the daemon's diagnostics so an "Error" row tells the user what is
   * actually wrong (missing encoders, firewalld zone, ...). A missing muxer is
   * treated like a missing codec. The codec and zone names the daemon reports are
   * developer detail; they stay in the log. */
  g_autofree char *diagnostic = NULL;
  if (entry->info->missing_video_codecs || entry->info->missing_audio_codecs ||
      entry->info->missing_muxer_codecs)
    diagnostic = g_strdup (_("Video support is missing"));
  else if (entry->info->missing_firewall_zone)
    diagnostic = g_strdup (_("The firewall is not set up for streaming"));

  /* One line: the row's subtitle is capped at a single line, so a second one
   * would simply never be shown. */
  char *subtitle;
  if (diagnostic)
    subtitle = g_strdup_printf ("%s • %s • %s", state_str, proto_str, diagnostic);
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

      /* The stream never started, so no ERROR state will arrive to toast for us.
       * A cancelled call (the client is shutting down) is not a failure to report. */
      if (entry->client && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        nd_client_show_toast (entry->client,
                              g_strdup_printf (_("Could not start streaming to “%s”"),
                                               (entry->info && entry->info->display_name &&
                                                *entry->info->display_name) ?
                                               entry->info->display_name : _("the display")));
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
static void update_display_settings (NdClient       *self,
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

  g_variant_get (parameter, "(&suu)", &entry_uuid, &width, &height);

  if (!entry_uuid || !*entry_uuid)
    return;

  NdDisplayEntry *entry = g_hash_table_lookup (self->displays, entry_uuid);
  if (!entry)
    {
      g_warning ("NdClient: Resolution action for unknown entry %s", entry_uuid);
      return;
    }

  /* Apply the size for this session; the frame rate is a separate choice we keep. */
  entry->width = width;
  entry->height = height;

  /* Remember it across runs, keyed by the stable display name — but only for a
   * saved display; an unsaved one's pick applies to this session only. */
  if (entry->info && display_is_saved (self, entry->info->display_name, entry->info->ip))
    nd_display_store_save_resolution (self->display_store, entry->info->display_name,
                                      entry->info->ip, entry->width, entry->height,
                                      entry->frequency);

  g_debug ("NdClient: Set resolution for %s → %ux%u@%.0f",
           entry_uuid, width, height, entry->frequency);

  /* Rebuild the resolution menu, so the checkmark moves to the new pick. */
  update_display_settings (self, entry);

  /* Resolution changes are not applied to a live stream: renegotiating
   * mid-session freezes protocols whose resolution is fixed at connect time
   * (Cast Streaming negotiates it in the OFFER/ANSWER). The choice is stored
   * above and takes effect on the next connection; the settings dialog says so. */
}

/* The frame rate is chosen independently of the size; this keeps the size and
 * only changes the rate (0 = automatic, which streams at 30 Hz). */
static void
on_framerate_action_activated (GSimpleAction *action,
                               GVariant      *parameter,
                               gpointer       user_data)
{
  NdClient *self = ND_CLIENT (user_data);

  if (!parameter || !self->manager)
    return;

  const gchar *entry_uuid = NULL;
  gdouble frequency = 0.0;

  g_variant_get (parameter, "(&sd)", &entry_uuid, &frequency);

  if (!entry_uuid || !*entry_uuid)
    return;

  NdDisplayEntry *entry = g_hash_table_lookup (self->displays, entry_uuid);
  if (!entry)
    {
      g_warning ("NdClient: Frame-rate action for unknown entry %s", entry_uuid);
      return;
    }

  entry->frequency = frequency;

  if (entry->info && display_is_saved (self, entry->info->display_name, entry->info->ip))
    nd_display_store_save_resolution (self->display_store, entry->info->display_name,
                                      entry->info->ip, entry->width, entry->height,
                                      entry->frequency);

  g_debug ("NdClient: Set frame rate for %s → %ux%u@%.0f",
           entry_uuid, entry->width, entry->height, frequency);

  update_display_settings (self, entry);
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

  /* Rebuild what the settings dialog shows for this display. */
  update_display_settings (self, entry);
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
                          g_strdup (_("Could not use that protocol — it may be turned off in Preferences")));
}

static void
on_restore_protocol_finished (GObject      *source_object,
                              GAsyncResult *res,
                              gpointer      user_data)
{
  g_autoptr(GError) error = NULL;
  gboolean success = FALSE;

  if (!nd_dbus_manager_call_restore_display_protocol_finish (ND_DBUS_MANAGER (source_object),
                                                             &success,
                                                             res,
                                                             &error))
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_warning ("NdClient: RestoreDisplayProtocol call failed: %s",
                   error ? error->message : "no error");
      return;
    }

  g_debug ("NdClient: RestoreDisplayProtocol %s",
           success ? "succeeded" : "returned FALSE");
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

/* Start streaming to @entry's display. Both the row's activation and its play
 * button land here, so the two stay in step. */
static void
nd_client_toggle_stream (NdClient *self, NdDisplayEntry *entry)
{
  if (!entry || entry->removed || !entry->info || !self->manager)
    return;

  /* Busy (connecting or streaming): stop it if we have the unit name, otherwise
   * ignore the activation — never issue a second StartStream. */
  if (nd_display_state_is_active (entry->info->state))
    {
      if (entry->stream_unit_name && *entry->stream_unit_name)
        {
          g_debug ("NdClient: Activated busy sink %s → async StopStream",
                   entry->info->uuid);
          nd_dbus_manager_call_stop_stream (self->manager,
                                            entry->stream_unit_name,
                                            NULL,
                                            on_stop_stream_finished,
                                            nd_display_entry_ref (entry));
        }
      return;
    }

  /* Otherwise → StartStream with selected resolution */
  g_debug ("NdClient: Activated idle sink %s → async StartStream (res=%ux%u@%.0f)",
           entry->info->uuid, entry->width, entry->height, entry->frequency);

  nd_dbus_manager_call_start_stream (self->manager,
                                     entry->info->uuid,
                                     entry->width,
                                     entry->height,
                                     entry->frequency,
                                     self->cancellable,
                                     on_start_stream_finished,
                                     nd_display_entry_ref (entry));
}

static void
on_row_activated (AdwActionRow *row, gpointer user_data)
{
  NdClient *self = ND_CLIENT (user_data);

  const char *uuid = g_object_get_data (G_OBJECT (row), "uuid");

  if (!uuid || !self->displays)
    return;

  nd_client_toggle_stream (self, g_hash_table_lookup (self->displays, uuid));
}

static void
on_play_button_clicked (GtkButton *button, gpointer user_data)
{
  NdClient *self = ND_CLIENT (user_data);

  nd_client_toggle_stream (self, g_object_get_data (G_OBJECT (button), "nd-entry"));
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

/* TRUE when @protocol's discovery is enabled daemon-side. Unlike
 * client_protocol_enabled(), this includes Miracast P2P — it cannot be forced at
 * an address, but may still be offered per display as a preference. */
static gboolean
client_protocol_discovery_enabled (NdClient *self, gint protocol)
{
  if (!self->manager)
    return FALSE;

  if (protocol == ND_SINK_PROTOCOL_WFD_P2P)
    return nd_dbus_manager_get_wfd_p2p_enabled (self->manager);

  return client_protocol_enabled (self, protocol);
}

/* The built-in protocol priority, most preferred first (300 > 200 > 150 > 100).
 * Shown as the default in the settings dialog and restored by it. */
static const gint default_protocol_order[] = {
  ND_SINK_PROTOCOL_WFD_P2P,
  ND_SINK_PROTOCOL_WFD_MICE,
  ND_SINK_PROTOCOL_AIRPLAY,
  ND_SINK_PROTOCOL_CC,
};

/* ------------------------------------------------------------
 * Rebuild what the per-display settings dialog shows: the resolution menu
 * model (with a checkmark on the selected item) and the list of protocols
 * offered for this display. Both live on the entry; an open dialog is
 * refreshed with them.
 * ------------------------------------------------------------ */
static void
update_display_settings (NdClient *self, NdDisplayEntry *entry)
{
  if (!entry || !entry->info)
    return;

  g_autoptr(GMenu) res_menu = nd_resolution_menu_new (entry->info->uuid, entry->width,
                                                      entry->height);
  g_set_object (&entry->resolution_menu, G_MENU_MODEL (res_menu));

  g_autoptr(GMenu) fps_menu = nd_framerate_menu_new (entry->info->uuid, entry->frequency);
  g_set_object (&entry->framerate_menu, G_MENU_MODEL (fps_menu));

  /* Every protocol offered for this display: the ones the daemon discovered a
  * sink for, the ones forced but not proven yet, and the ones that could still
  * be forced onto its known address. Laid out in the built-in default order —
  * the dialog reorders it by the user's ranking and leaves the rest as-is. */
  {
    g_autoptr(GArray) protocols = g_array_new (FALSE, FALSE, sizeof (NdProtocolEntry));

    for (gsize i = 0; i < G_N_ELEMENTS (default_protocol_order); i++)
      {
        gint proto = default_protocol_order[i];
        NdProtocolEntry pe = { .protocol = proto, };

        /* The daemon only publishes the protocol lists for a display reachable
         * by more than one protocol, so a single-protocol display's own
         * protocol is only named by "protocol". */
        pe.discovered = protocols_array_contains (entry->info->protocols_available, proto) ||
                        proto == (gint) entry->info->protocol;

        /* A forced-but-unproven protocol has a real (manual) child sink too, so
         * it counts as discovered — the dialog spells the pair out as
         * "Forced — not yet confirmed". The daemon publishes it separately
         * precisely so it is not recorded as an ability. */
        if (protocols_array_contains (entry->info->protocols_unproven, proto))
          {
            pe.discovered = TRUE;
            pe.unproven = TRUE;
          }

        /* Nothing announced it, but the user may still force it: the daemon has
         * the protocol enabled and the display has an address to reach. */
        pe.forcible = !pe.discovered && self->manager != NULL &&
                      entry->info->ip && *entry->info->ip &&
                      client_protocol_enabled (self, proto);

        /* Offer any enabled protocol as a preference even when it is neither
         * discovered nor force-injectable (e.g. Miracast P2P, which has no
         * address to force at) — picking it pins the choice for when it appears. */
        if (pe.discovered || pe.forcible || client_protocol_discovery_enabled (self, proto))
          g_array_append_val (protocols, pe);
      }

    if (entry->protocols)
      g_array_unref (entry->protocols);
    entry->protocols = g_array_ref (protocols);
  }

  /* Refresh an open dialog, so it tracks the display while the user has it
   * open (a protocol can be announced, or prove itself, mid-session). */
  nd_display_settings_dialog_update (entry->settings_dialog,
                                     entry->info->display_name,
                                     entry->resolution_menu,
                                     entry->framerate_menu,
                                     entry->width, entry->height, entry->frequency,
                                     (const NdProtocolEntry *) entry->protocols->data,
                                     entry->protocols->len,
                                     entry->info->preferred_protocol);
}

/* Apply a display's remembered resolution + protocol preference to @entry (and
 * ask the daemon to honor the protocol). Called when the entry is created and
 * again once its IP/MAC first becomes resolvable, so settings saved under a
 * different protocol name for the same display still take effect. */
static void
apply_saved_settings (NdClient *self, NdDisplayEntry *entry)
{
  NdDisplaySettings s = { 0, };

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
                            g_strdup_printf (_("Ignored saved settings for “%s” — they belong to a different device"),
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
          nd_dbus_manager_call_restore_display_protocol (self->manager,
                                                         entry->info->uuid,
                                                         proto,
                                                         self->cancellable,
                                                         on_restore_protocol_finished,
                                                         NULL);
        }
    }

  /* Re-apply the saved protocol preference so the daemon honors it on reconnect
   * (its meta-sink otherwise defaults to Automatic); queued after the restore
   * calls, so a saved preference for a restored protocol finds it. */
  if (self->manager && s.preferred_protocol >= 0)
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
                                g_strdup_printf (_("Could not remember “%s” yet — try again once it has connected"),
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
      nd_client_forget_display (self, entry->info->display_name, entry->info->ip);

      g_debug ("NdClient: Forgot display %s (%s)", entry->info->uuid,
               entry->info->display_name);
    }

  update_save_button (self, entry);
}

/* Reflect the store's saved state on the star toggle (icon, name, active). */
static void
update_save_button (NdClient *self, NdDisplayEntry *entry)
{
  gboolean saved;
  const gchar *label;

  if (!entry || !entry->save_button || !entry->info)
    return;

  saved = display_is_saved (self, entry->info->display_name, entry->info->ip);

  /* Setting "active" programmatically must not run the save/forget path. */
  g_signal_handlers_block_by_func (entry->save_button, on_save_button_toggled, self);
  gtk_toggle_button_set_active (entry->save_button, saved);
  g_signal_handlers_unblock_by_func (entry->save_button, on_save_button_toggled, self);

  gtk_button_set_icon_name (GTK_BUTTON (entry->save_button),
                            saved ? "starred-symbolic" : "non-starred-symbolic");

  label = saved ? _("Forget Display") : _("Remember Display");
  gtk_widget_set_tooltip_text (GTK_WIDGET (entry->save_button), label);
  gtk_accessible_update_property (GTK_ACCESSIBLE (entry->save_button),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL,
                                  label,
                                  -1);
}

/* ------------------------------------------------------------
 * Settings button: the per-display settings dialog
 * ------------------------------------------------------------ */

/* The user chose the per-display protocol override in the settings dialog. -1 is
 * Automatic (clears the pin; the daemon also drops any forced sink, a full
 * unforce). A discovered protocol is set as preferred; a not-yet-detected one is
 * forced — decided from the offered set the dialog was built from. */
static void
on_display_protocol_override (gint     protocol,
                              gpointer user_data)
{
  NdDisplayEntry *entry = user_data;
  NdClient *self = entry->client;
  gboolean forcible = FALSE;

  if (entry->removed || !entry->info || !entry->info->uuid || !self->manager)
    return;

  if (protocol < 0)
    {
      g_action_group_activate_action (G_ACTION_GROUP (self), "set-protocol",
                                      g_variant_new ("(si)", entry->info->uuid, -1));
      return;
    }

  for (guint i = 0; entry->protocols != NULL && i < entry->protocols->len; i++)
    {
      const NdProtocolEntry *e = &g_array_index (entry->protocols, NdProtocolEntry, i);

      if (e->protocol == protocol)
        {
          forcible = e->forcible;
          break;
        }
    }

  /* A not-yet-detected but force-injectable protocol is forced; a discovered one
   * or a preference-only protocol (e.g. Miracast P2P) is simply pinned — the
   * dialog's own subtitle says a pinned protocol waits until it is detected. */
  g_action_group_activate_action (G_ACTION_GROUP (self),
                                  forcible ? "force-protocol" : "set-protocol",
                                  g_variant_new ("(si)", entry->info->uuid, protocol));
}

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

  /* Rebuild first, so the dialog opens on the current pick. */
  update_display_settings (self, entry);

  entry->settings_dialog =
    nd_display_settings_dialog_present (GTK_WIDGET (self),
                                        entry->info->display_name,
                                        entry->resolution_menu,
                                        entry->framerate_menu,
                                        entry->width, entry->height, entry->frequency,
                                        (const NdProtocolEntry *) entry->protocols->data,
                                        entry->protocols->len,
                                        entry->info->preferred_protocol,
                                        on_display_protocol_override,
                                        entry);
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
  entry->client = self;

  /* Remembered settings are applied by the caller once the update's IP and
   * protocol sets have been folded into @info (see apply_saved_settings). */

  /* Create the row */
  entry->row = ADW_ACTION_ROW (adw_action_row_new ());
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (entry->row), FALSE);
  /* A long state/protocol/diagnostic line must ellipsize, not widen the window. */
  adw_action_row_set_subtitle_lines (entry->row, 1);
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
  gtk_widget_set_tooltip_text (GTK_WIDGET (entry->save_button), _("Remember Display"));
  gtk_accessible_update_property (GTK_ACCESSIBLE (entry->save_button),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL,
                                  _("Remember Display"),
                                  -1);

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
  entry->settings_button = GTK_BUTTON (gtk_button_new_from_icon_name ("preferences-system-symbolic"));
  gtk_widget_add_css_class (GTK_WIDGET (entry->settings_button), "flat");
  gtk_widget_set_valign (GTK_WIDGET (entry->settings_button), GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (GTK_WIDGET (entry->settings_button), _("Display Settings"));
  gtk_accessible_update_property (GTK_ACCESSIBLE (entry->settings_button),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL,
                                  _("Display Settings"),
                                  -1);

  g_object_set_data (G_OBJECT (entry->settings_button), "nd-entry", entry);

  g_signal_connect (entry->settings_button,
                    "clicked",
                    G_CALLBACK (on_settings_button_clicked),
                    self);

  adw_action_row_add_suffix (entry->row, GTK_WIDGET (entry->settings_button));

  /* Build the settings dialog's models (width/height/frequency are 0 = Auto) */
  update_display_settings (self, entry);

  /* Create suffix stack for play/stop indicator */
  entry->suffix_stack = GTK_STACK (gtk_stack_new ());
  gtk_stack_set_transition_type (entry->suffix_stack,
                                 GTK_STACK_TRANSITION_TYPE_CROSSFADE);

  /* Play button: the same start as activating the row, reachable by keyboard. */
  GtkWidget *play_button = gtk_button_new_from_icon_name ("media-playback-start-symbolic");
  gtk_widget_add_css_class (play_button, "circular");
  gtk_widget_set_valign (play_button, GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (play_button, _("Start Streaming"));
  gtk_accessible_update_property (GTK_ACCESSIBLE (play_button),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL,
                                  _("Start Streaming"),
                                  -1);

  g_object_set_data (G_OBJECT (play_button), "nd-entry", entry);

  g_signal_connect (play_button,
                    "clicked",
                    G_CALLBACK (on_play_button_clicked),
                    self);

  gtk_stack_add_named (entry->suffix_stack, play_button, "idle");

  /* Stop button */
  entry->stop_button =
    GTK_BUTTON (gtk_button_new_from_icon_name ("media-playback-stop-symbolic"));
  gtk_widget_add_css_class (GTK_WIDGET (entry->stop_button), "circular");
  gtk_widget_set_valign (GTK_WIDGET (entry->stop_button), GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (GTK_WIDGET (entry->stop_button), _("Stop Streaming"));
  gtk_accessible_update_property (GTK_ACCESSIBLE (entry->stop_button),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL,
                                  _("Stop Streaming"),
                                  -1);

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
      nd_client_show_toast (self,
                            g_strdup (_("Could not wake the display — it may not support waking over the network")));
    }
}

static gboolean
resync_offline_displays_idle (gpointer user_data)
{
  sync_offline_displays (ND_CLIENT (user_data));

  return G_SOURCE_REMOVE;
}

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
  nd_client_forget_display (self, key, NULL);

  /* The resync rebuilds every offline row, destroying this very button — inside
   * its own handler, which would drop the keyboard focus to the window root. */
  g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, resync_offline_displays_idle,
                   g_object_ref (self), g_object_unref);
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
      adw_action_row_set_subtitle_lines (row, 1);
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
          wake = GTK_BUTTON (gtk_button_new_from_icon_name ("system-shutdown-symbolic"));
          gtk_widget_add_css_class (GTK_WIDGET (wake), "flat");
          gtk_widget_set_valign (GTK_WIDGET (wake), GTK_ALIGN_CENTER);
          gtk_widget_set_tooltip_text (GTK_WIDGET (wake), _("Wake Display"));
          gtk_accessible_update_property (GTK_ACCESSIBLE (wake),
                                          GTK_ACCESSIBLE_PROPERTY_LABEL,
                                          _("Wake Display"),
                                          -1);
          g_object_set_data_full (G_OBJECT (wake), "nd-wol-mac", g_strdup (settings.mac), g_free);
          g_signal_connect (wake, "clicked", G_CALLBACK (on_wake_button_clicked), self);
          adw_action_row_add_suffix (row, GTK_WIDGET (wake));
        }

      forget = GTK_BUTTON (gtk_button_new_from_icon_name ("user-trash-symbolic"));
      gtk_widget_add_css_class (GTK_WIDGET (forget), "flat");
      gtk_widget_set_valign (GTK_WIDGET (forget), GTK_ALIGN_CENTER);
      gtk_widget_set_tooltip_text (GTK_WIDGET (forget), _("Forget Display"));
      gtk_accessible_update_property (GTK_ACCESSIBLE (forget),
                                      GTK_ACCESSIBLE_PROPERTY_LABEL,
                                      _("Forget Display"),
                                      -1);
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
                              g_strdup_printf (_("Streaming to “%s” failed — make sure it is on, reachable, and accepts this connection"),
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

      /* Rebuild the protocol list (and the resolution menu), so an open dialog
       * tracks the display's current availability. */
      update_display_settings (self, entry);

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

/* Re-seed the Preferences protocol list (enable switches and priority order)
 * from the daemon, and lock it while there is no daemon to send edits to. No-op
 * if Preferences was never opened. */
static void
nd_client_sync_protocol_editor (NdClient *self)
{
  g_autoptr(GVariant) ov = NULL;
  const gint *ord = NULL;
  gsize n_ord = 0;

  if (!self->protocol_editor)
    return;

  gtk_widget_set_sensitive (self->protocol_editor, self->manager != NULL);
  if (!self->manager)
    return;

  nd_protocol_order_editor_refresh_switches (self->protocol_editor);

  ov = nd_dbus_manager_dup_protocol_order (self->manager);
  if (ov)
    ord = g_variant_get_fixed_array (ov, &n_ord, sizeof (gint));
  nd_protocol_order_editor_set_order (self->protocol_editor, ord, n_ord);
}

static void
on_manager_properties_changed (GDBusProxy *proxy,
                               GVariant   *changed_properties,
                               GStrv       invalidated_properties,
                               gpointer    user_data)
{
  NdClient *self = ND_CLIENT (user_data);
  gboolean need_page_update = FALSE;
  gboolean protocols_toggled = FALSE;
  gboolean order_changed = FALSE;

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
      g_variant_unref (v);
      need_page_update = TRUE;
      protocols_toggled = TRUE;
    }
  if ((v = g_variant_lookup_value (changed_properties, "ApEnabled", NULL)))
    {
      g_variant_unref (v);
      need_page_update = TRUE;
      protocols_toggled = TRUE;
    }
  if ((v = g_variant_lookup_value (changed_properties, "WfdP2pEnabled", NULL)))
    {
      g_variant_unref (v);
      need_page_update = TRUE;
      protocols_toggled = TRUE;
    }
  if ((v = g_variant_lookup_value (changed_properties, "WfdMiceEnabled", NULL)))
    {
      g_variant_unref (v);
      need_page_update = TRUE;
      protocols_toggled = TRUE;
    }
  if ((v = g_variant_lookup_value (changed_properties, "Discovering", NULL)))
    {
      g_variant_unref (v);
      need_page_update = TRUE;
    }
  if ((v = g_variant_lookup_value (changed_properties, "ProtocolOrder", NULL)))
    {
      g_variant_unref (v);
      order_changed = TRUE;
    }

  /* Rebuild each display's protocol list: whether an undiscovered protocol can
   * be forced is gated on the daemon's *Enabled properties, so a toggle changes
   * it even without an accompanying Displays update. */
  if (protocols_toggled)
    {
      GHashTableIter iter;
      gpointer value;

      g_hash_table_iter_init (&iter, self->displays);
      while (g_hash_table_iter_next (&iter, NULL, &value))
        update_display_settings (self, value);
    }

  /* Another client (or the daemon itself) may have made the change. */
  if (protocols_toggled || order_changed)
    nd_client_sync_protocol_editor (self);

  if (need_page_update)
    update_visible_page (self);
}

/* ------------------------------------------------------------
 * The merged "Streaming Protocols" list: enable + priority
 * ------------------------------------------------------------ */

/* Seed a row's enable switch from the daemon's current state. */
static gboolean
on_client_protocol_enabled (gint protocol, gpointer user_data)
{
  NdClient *self = user_data;

  if (!self->manager)
    return TRUE;

  switch (protocol)
    {
    case ND_SINK_PROTOCOL_WFD_P2P:  return nd_dbus_manager_get_wfd_p2p_enabled (self->manager);

    case ND_SINK_PROTOCOL_WFD_MICE: return nd_dbus_manager_get_wfd_mice_enabled (self->manager);

    case ND_SINK_PROTOCOL_CC:       return nd_dbus_manager_get_cc_enabled (self->manager);

    case ND_SINK_PROTOCOL_AIRPLAY:  return nd_dbus_manager_get_ap_enabled (self->manager);

    default:                        return TRUE;
    }
}

/* The user flipped a protocol's enable switch. */
static void
on_client_protocol_toggled (gint protocol, gboolean enabled, gpointer user_data)
{
  NdClient *self = user_data;

  if (!self->manager)
    return;

  switch (protocol)
    {
    case ND_SINK_PROTOCOL_WFD_P2P:  nd_dbus_manager_set_wfd_p2p_enabled (self->manager, enabled);
      break;

    case ND_SINK_PROTOCOL_WFD_MICE: nd_dbus_manager_set_wfd_mice_enabled (self->manager, enabled);
      break;

    case ND_SINK_PROTOCOL_CC:       nd_dbus_manager_set_cc_enabled (self->manager, enabled);
      break;

    case ND_SINK_PROTOCOL_AIRPLAY:  nd_dbus_manager_set_ap_enabled (self->manager, enabled);
      break;

    default: return;
    }

  g_debug ("NdClient: Set protocol %d enabled = %s", protocol, enabled ? "true" : "false");
}

/* The user reordered the global priority (or reset it): hand it to the daemon,
 * which persists it and re-ranks every display. */
static void
on_client_protocol_order_changed (const gint *order, gsize n_order, gpointer user_data)
{
  NdClient *self = user_data;

  if (!self->manager)
    return;

  nd_dbus_manager_set_protocol_order (
    self->manager,
    g_variant_new_fixed_array (G_VARIANT_TYPE_INT32, order, n_order, sizeof (gint)));

  g_debug ("NdClient: Global protocol order changed (%" G_GSIZE_FORMAT " entries)", n_order);
}

/* ------------------------------------------------------------
 * Window focus changed - enable/disable discovery
 * ------------------------------------------------------------ */

/* No reply wanted: the daemon also drops the request when this client leaves. */
static void
nd_client_request_discovery (NdDBusManager *manager, gboolean requested)
{
  nd_dbus_manager_call_request_discovery (manager, requested, NULL, NULL, NULL);
}

static void
on_window_active_changed (NdClient *self, GParamSpec *pspec, gpointer user_data)
{
  if (!self->manager)
    return;

  gboolean is_active = gtk_window_is_active (GTK_WINDOW (self));
  gboolean is_visible = gtk_widget_get_visible (GTK_WIDGET (self));

  /* Only discover when window is visible AND focused */
  gboolean should_discover = is_active && is_visible;
  nd_client_request_discovery (self->manager, should_discover);
  g_debug ("NdClient: Window active=%s visible=%s, request discovery = %s",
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
                        g_strdup_printf (_("Could not connect via %s — the display may not support it"),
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

  /* If the preferences list was built before the daemon was up, re-seed both its
   * enable switches and its priority order from the daemon's state now, so it is
   * not left showing placeholder defaults (a later drag would rewrite the saved
   * order from the wrong base). */
  nd_client_sync_protocol_editor (self);

  /* Enable discovery if window is currently active and visible */
  gboolean is_active = gtk_window_is_active (GTK_WINDOW (self));
  gboolean is_visible = gtk_widget_get_visible (GTK_WIDGET (self));
  gboolean should_discover = is_active && is_visible;
  nd_client_request_discovery (mgr, should_discover);
  g_debug ("NdClient: Request discovery = %s (active=%s, visible=%s)",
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
  nd_client_sync_protocol_editor (self);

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
      nd_client_request_discovery (self->manager, FALSE);
      g_debug ("NdClient: Withdrew the discovery request");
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
  /* The editor lives inside the dialog. */
  self->protocol_editor = NULL;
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

  /* One "Streaming Protocols" list: each row is a protocol with an enable switch
   * (discovery on/off) and a drag handle (priority). A per-display Preferred
   * Protocol override still wins over the order. Built lazily once the daemon is
   * connected, so the switches and order open on its live state. */
  group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (group, _("Streaming Protocols"));
  adw_preferences_group_set_description (
    group, _("Drag a protocol, or press Ctrl+Up or Ctrl+Down, to set the order they are tried"));

  {
    g_autoptr(GVariant) ov = self->manager ?
                             nd_dbus_manager_dup_protocol_order (self->manager) : NULL;
    gsize n_ord = 0;
    const gint *ord = ov != NULL ?
                      g_variant_get_fixed_array (ov, &n_ord, sizeof (gint)) : NULL;

    self->protocol_editor =
      nd_protocol_order_editor_new (default_protocol_order,
                                    G_N_ELEMENTS (default_protocol_order),
                                    ord, n_ord,
                                    default_protocol_order,
                                    G_N_ELEMENTS (default_protocol_order),
                                    on_client_protocol_order_changed,
                                    on_client_protocol_enabled,
                                    on_client_protocol_toggled,
                                    self);
    adw_preferences_group_add (group, self->protocol_editor);
    gtk_widget_set_sensitive (self->protocol_editor, self->manager != NULL);
  }

  adw_preferences_page_add (page, group);
  adw_preferences_dialog_add (ADW_PREFERENCES_DIALOG (self->preferences_dialog), page);

  /* Held by the client so it can be presented repeatedly. */
  g_object_ref_sink (self->preferences_dialog);
}

static void
on_preferences_action (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  NdClient *self = ND_CLIENT (user_data);

  /* Built on first open, so the protocol list opens on the daemon's live enable
   * state and order rather than placeholder defaults. */
  if (!self->preferences_dialog)
    nd_client_build_preferences (self);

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

  /* Add resolution (size) action */
  GSimpleAction *res_action = g_simple_action_new ("set-resolution",
                                                   G_VARIANT_TYPE ("(suu)"));
  g_signal_connect (res_action,
                    "activate",
                    G_CALLBACK (on_resolution_action_activated),
                    self);
  g_action_map_add_action (G_ACTION_MAP (self), G_ACTION (res_action));
  g_object_unref (res_action);

  /* Add frame-rate action */
  GSimpleAction *fps_action = g_simple_action_new ("set-framerate",
                                                   G_VARIANT_TYPE ("(sd)"));
  g_signal_connect (fps_action,
                    "activate",
                    G_CALLBACK (on_framerate_action_activated),
                    self);
  g_action_map_add_action (G_ACTION_MAP (self), G_ACTION (fps_action));
  g_object_unref (fps_action);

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

  /* Primary-menu actions. The preferences dialog (with the merged protocol list)
   * is built lazily on first open, so it seeds from the daemon's live state. */
  GSimpleAction *prefs_action = g_simple_action_new ("preferences", NULL);
  g_signal_connect (prefs_action, "activate", G_CALLBACK (on_preferences_action), self);
  g_action_map_add_action (G_ACTION_MAP (self), G_ACTION (prefs_action));
  g_object_unref (prefs_action);

  GSimpleAction *about_action = g_simple_action_new ("about", NULL);
  g_signal_connect (about_action, "activate", G_CALLBACK (on_about_action), self);
  g_action_map_add_action (G_ACTION_MAP (self), G_ACTION (about_action));
  g_object_unref (about_action);

  /* Initially show the "no daemon" page */
  gtk_stack_set_visible_child_name (self->main_stack, "no-daemon");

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
