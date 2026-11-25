/* nd-window.c
 *
 * Copyright 2018 Benjamin Berg <bberg@redhat.com>
 * Copyright 2025 GNOME Network Displays contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <glib/gi18n.h>
#include <gst/base/base.h>
#include <gst/gst.h>
#include <libportal-gtk4/portal-gtk4.h>
#include "gnome-network-displays-config.h"
#include "nd-dummy-provider.h"
#include "nd-meta-provider.h"
#include "nd-nm-device-registry.h"
#include "nd-pw-sink.h"
#include "nd-sink.h"
#include "nd-ui-helpers.h"
#include "nd-window.h"

#ifdef HAVE_AVAHI
#include <avahi-gobject/ga-client.h>
#include <avahi-gobject/ga-service-browser.h>
#include "nd-cc-provider.h"
#include "nd-ap-provider.h"
#include "nd-wfd-mice-provider.h"
#endif
#include "nd-ap-sink.h"
#include "nd-meta-sink.h"
#include "nd-display-store.h"
#include "daemon/nd-config.h"
#include "nd-wol.h"

/* ------------------------------------------------------------
 * NdSinkEntry: UI row + sink reference
 * ------------------------------------------------------------ */
typedef struct
{
  AdwActionRow        *row;
  NdSink              *sink;           /* The actual sink */
  NdSink              *stream_sink;    /* Streaming sink (may differ) */
  AdwPreferencesGroup *group;

  /* The window this row belongs to (borrowed; it owns the entry and outlives
   * it). The settings dialog hands the entry back as its user data, and the
   * callbacks need the window to reach the store and the providers. */
  NdWindow *window;

  /* Suffix widgets */
  GtkStack        *suffix_stack;       /* "idle" / "streaming" */
  GtkToggleButton *save_button;        /* star: remember this display */
  GtkButton       *settings_button;    /* opens the per-display settings dialog */
  GtkButton       *stop_button;

  /* The resolution and frame-rate menus hosted by the settings dialog. The
   * protocols are not a menu any more: the dialog builds its own orderable
   * priority list from the NdProtocolEntry array we hand it. */
  GMenuModel *resolution_menu;
  GMenuModel *framerate_menu;

  /* The open settings dialog, or NULL. Borrowed: the dialog owns itself and a
   * weak pointer clears this when it closes. */
  GtkWidget *settings_dialog;

  /* The preference in force before a protocol was forced, so a failure can put it
   * back even for a display that is not saved (the store has nothing for those). */
  gint pre_force_protocol;

  /* Selected resolution (0 = auto) */
  guint   width;
  guint   height;
  gdouble frequency;

  /* Signal handler IDs */
  gulong state_handler_id;
  gulong notify_handler_id;
  gulong save_handler_id;   /* on the star toggle; blocked while refreshing it */
} NdSinkEntry;

static void
nd_sink_entry_free (gpointer data)
{
  NdSinkEntry *entry = data;

  if (!entry)
    return;

  if (entry->stream_sink && entry->state_handler_id)
    g_signal_handler_disconnect (entry->stream_sink, entry->state_handler_id);

  if (entry->sink && entry->notify_handler_id)
    g_signal_handler_disconnect (entry->sink, entry->notify_handler_id);

  /* The display went away while its settings dialog was open: drop the weak
   * pointer into this (about to be freed) struct and close the dialog. */
  if (entry->settings_dialog)
    {
      GtkWidget *dialog = entry->settings_dialog;

      g_object_remove_weak_pointer (G_OBJECT (dialog),
                                    (gpointer *) &entry->settings_dialog);
      entry->settings_dialog = NULL;
      adw_dialog_force_close (ADW_DIALOG (dialog));
    }

  g_clear_object (&entry->resolution_menu);
  g_clear_object (&entry->framerate_menu);

  g_clear_object (&entry->stream_sink);
  g_clear_object (&entry->sink);
  g_free (entry);
}

/* ------------------------------------------------------------
 * NdWindow object
 * ------------------------------------------------------------ */
struct _NdWindow
{
  AdwApplicationWindow parent_instance;

#ifdef HAVE_AVAHI
  GaClient           *avahi_client;
  NdCCProvider       *cc_provider;
  NdApProvider       *ap_provider;
  NdWFDMiceProvider  *mice_provider;
#endif
  NdMetaProvider     *meta_provider;
  NdNMDeviceRegistry *nm_device_registry;
  gboolean            dummy_mode;

  /* Screencast */
  XdpPortal             *portal;
  XdpSession            *session;
  NdScreenCastSourceType screencast_type;

  /* Audio */
  NdPwSink     *pulse;
  gboolean      volume_bound; /* stream sink <-> pw sink volume signals wired */

  GCancellable *cancellable;

  /* Hash table of sink entries: uuid → NdSinkEntry* */
  GHashTable *sink_entries;

  /* Persistent per-display settings (resolution, preferred protocol, WoL MAC) */
  NdDisplayStore *display_store;
  NdConfig       *config;   /* persisted protocol toggles (shared with the daemon) */

  /* Rows shown for saved-but-offline displays (borrowed; owned by the group) */
  GPtrArray *offline_rows;

  /* Sink (borrowed) → its open pairing-code dialog (held): dedup, and closing
   * the prompt when the stream ends. */
  GHashTable *pin_prompts;

  /* Currently streaming entry (if any) */
  NdSinkEntry *streaming_entry;

  /* Re-entrancy guard for nd_window_resync_sinks: injecting a manual sink
   * inside the resync loop emits provider signals that call straight back. */
  gboolean resync_in_progress;
  gboolean resync_pending;

  /* Protocol enabled state */
  gboolean cc_enabled;
  gboolean ap_enabled;
  gboolean wfd_p2p_enabled;
  gboolean wfd_mice_enabled;

  /* Template widgets */
  AdwToastOverlay     *toast_overlay;
  GtkStack            *main_stack;
  AdwSpinner          *find_spinner;

  AdwPreferencesPage  *preferences_page;
  AdwPreferencesGroup *displays_group;
  AdwActionRow        *placeholder_row;

  AdwDialog           *preferences_dialog;
};

G_DEFINE_TYPE (NdWindow, gnome_nd_window, ADW_TYPE_APPLICATION_WINDOW)

/* Forward declarations */
static void nd_window_bind_volume (NdWindow *self);
static void update_visible_page (NdWindow *self);
static void update_sink_row (NdWindow    *self,
                             NdSinkEntry *entry);
static void on_sink_added (NdMetaProvider *provider,
                           NdSink         *sink,
                           NdWindow       *self);
static void on_sink_removed (NdMetaProvider *provider,
                             NdSink         *sink,
                             NdWindow       *self);


static void update_resolution_menu (NdWindow    *self,
                                    NdSinkEntry *entry);
static void update_save_button (NdWindow    *self,
                                NdSinkEntry *entry);
static void sync_offline_displays (NdWindow *self);
static gchar * sink_get_ip (NdSink *sink);
static gboolean sink_is_saved (NdWindow *self,
                               NdSink   *sink);
static void save_sink_protocols (NdWindow *self,
                                 NdSink   *sink);
static gboolean sink_corroborates_settings (NdSink                  *sink,
                                            const NdDisplaySettings *s);
static NdSink * meta_sink_find_child_by_protocol (NdMetaSink *meta_sink,
                                                  gint        protocol);
static gboolean window_can_force_protocol (NdWindow *self,
                                           gint      protocol);
static NdSink * window_add_manual_sink (NdWindow    *self,
                                        gint         protocol,
                                        const gchar *name,
                                        const gchar *ip);
static gboolean window_remove_manual_sink (NdWindow *self,
                                           gint      protocol,
                                           NdSink   *sink);

/* The built-in protocol priority, most preferred first (priorities 300 > 200 >
 * 150 > 100). Shown to the user as "the default order" and restored by the
 * settings dialog's "Restore Default Order" row. */
static const gint nd_window_default_protocol_order[] = {
  ND_SINK_PROTOCOL_WFD_P2P,
  ND_SINK_PROTOCOL_WFD_MICE,
  ND_SINK_PROTOCOL_AIRPLAY,
  ND_SINK_PROTOCOL_CC,
};

/* ------------------------------------------------------------
 * Pretty print helpers
 * ------------------------------------------------------------ */

/* ------------------------------------------------------------
 * Update visible page based on state
 * ------------------------------------------------------------ */
static void
update_visible_page (NdWindow *self)
{
  if (!self->main_stack || !self->meta_provider)
    return;

  /* Check if we have network adapters */
  gboolean has_adapters = FALSE;
  if (self->nm_device_registry)
    g_object_get (self->nm_device_registry, "has-adapters", &has_adapters, NULL);

  if (!self->dummy_mode && !has_adapters)
    {
      gtk_stack_set_visible_child_name (self->main_stack, "no-adapter");
      gtk_widget_set_visible (GTK_WIDGET (self->find_spinner), FALSE);
      return;
    }

  /* Check if any protocol is enabled */
  if (!self->dummy_mode &&
      !self->cc_enabled && !self->ap_enabled && !self->wfd_p2p_enabled && !self->wfd_mice_enabled)
    {
      gtk_stack_set_visible_child_name (self->main_stack, "no-protocols");
      gtk_widget_set_visible (GTK_WIDGET (self->find_spinner), FALSE);
      return;
    }

  /* Show displays page */
  gtk_stack_set_visible_child_name (self->main_stack, "displays");

  /* Show placeholder if no sinks */
  guint num_sinks = g_hash_table_size (self->sink_entries);
  gtk_widget_set_visible (GTK_WIDGET (self->placeholder_row), num_sinks == 0);

  /* Show the spinner while discovery is running for ANY enabled protocol: the
   * mDNS-based ones browse for as long as the meta provider is discovering (it
   * is switched off while streaming), and P2P reports its own scan state. */
  gboolean discovering = FALSE;

  if (self->cc_enabled || self->ap_enabled || self->wfd_mice_enabled)
    g_object_get (self->meta_provider, "discover", &discovering, NULL);

  if (!discovering && self->wfd_p2p_enabled && self->nm_device_registry)
    g_object_get (self->nm_device_registry, "wfd-p2p-discovering", &discovering, NULL);

  gtk_widget_set_visible (GTK_WIDGET (self->find_spinner), discovering);
}

/* ------------------------------------------------------------
 * Protocol switch handlers
 * ------------------------------------------------------------ */
#ifdef HAVE_AVAHI
/* Rebuild every row's protocol menu: the "Not Detected" force entries are
 * gated on the provider pointers, so a toggle changes their contents. */
static void
window_update_all_protocol_menus (NdWindow *self)
{
  GHashTableIter iter;
  gpointer value;

  g_hash_table_iter_init (&iter, self->sink_entries);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    update_resolution_menu (self, value);
}

static void
nd_window_set_cc_enabled (NdWindow *self, gboolean enabled)
{
  self->cc_enabled = enabled;
  if (self->config)
    nd_config_set_cc_enabled (self->config, enabled);

  if (enabled && self->cc_provider == NULL && self->avahi_client != NULL)
    {
      g_autoptr(GError) error = NULL;
      self->cc_provider = nd_cc_provider_new (self->avahi_client);
      if (!nd_cc_provider_browse (self->cc_provider, &error))
        {
          g_warning ("NdWindow: CC provider failed to browse: %s",
                     error ? error->message : "unknown error");
          g_clear_object (&self->cc_provider);
          return;
        }
      nd_meta_provider_add_provider (self->meta_provider, ND_PROVIDER (self->cc_provider));
      g_debug ("NdWindow: Enabled Chromecast provider");
    }
  else if (!enabled && self->cc_provider != NULL)
    {
      /* Clear the pointer first so the menu rebuilds triggered by the
       * synchronous sink-removed cascade no longer offer the protocol. */
      NdCCProvider *provider = g_steal_pointer (&self->cc_provider);
      nd_meta_provider_remove_provider (self->meta_provider, ND_PROVIDER (provider));
      g_object_unref (provider);
      g_debug ("NdWindow: Disabled Chromecast provider");
    }

  window_update_all_protocol_menus (self);
  update_visible_page (self);
}

static void
nd_window_set_ap_enabled (NdWindow *self, gboolean enabled)
{
  self->ap_enabled = enabled;
  if (self->config)
    nd_config_set_ap_enabled (self->config, enabled);

  if (enabled && self->ap_provider == NULL && self->avahi_client != NULL)
    {
      g_autoptr(GError) error = NULL;
      self->ap_provider = nd_ap_provider_new (self->avahi_client);
      if (!nd_ap_provider_browse (self->ap_provider, &error))
        {
          g_warning ("NdWindow: AirPlay provider failed to browse: %s",
                     error ? error->message : "unknown error");
          g_clear_object (&self->ap_provider);
          return;
        }
      nd_meta_provider_add_provider (self->meta_provider, ND_PROVIDER (self->ap_provider));
      g_debug ("NdWindow: Enabled AirPlay provider");
    }
  else if (!enabled && self->ap_provider != NULL)
    {
      /* Clear the pointer first so the menu rebuilds triggered by the
       * synchronous sink-removed cascade no longer offer the protocol. */
      NdApProvider *provider = g_steal_pointer (&self->ap_provider);
      nd_meta_provider_remove_provider (self->meta_provider, ND_PROVIDER (provider));
      g_object_unref (provider);
      g_debug ("NdWindow: Disabled AirPlay provider");
    }

  window_update_all_protocol_menus (self);
  update_visible_page (self);
}

static void
nd_window_set_wfd_mice_enabled (NdWindow *self, gboolean enabled)
{
  self->wfd_mice_enabled = enabled;
  if (self->config)
    nd_config_set_wfd_mice_enabled (self->config, enabled);

  if (enabled && self->mice_provider == NULL && self->avahi_client != NULL)
    {
      g_autoptr(GError) error = NULL;
      self->mice_provider = nd_wfd_mice_provider_new (self->avahi_client);
      if (!nd_wfd_mice_provider_browse (self->mice_provider, &error))
        {
          g_warning ("NdWindow: WFD MICE provider failed to browse: %s",
                     error ? error->message : "unknown error");
          g_clear_object (&self->mice_provider);
          return;
        }
      nd_meta_provider_add_provider (self->meta_provider, ND_PROVIDER (self->mice_provider));
      g_debug ("NdWindow: Enabled WFD MICE (Avahi) provider");
    }
  else if (!enabled && self->mice_provider != NULL)
    {
      /* Clear the pointer first so the menu rebuilds triggered by the
       * synchronous sink-removed cascade no longer offer the protocol. */
      NdWFDMiceProvider *provider = g_steal_pointer (&self->mice_provider);
      nd_meta_provider_remove_provider (self->meta_provider, ND_PROVIDER (provider));
      g_object_unref (provider);
      g_debug ("NdWindow: Disabled WFD MICE (Avahi) provider");
    }

  window_update_all_protocol_menus (self);
  update_visible_page (self);
}
#endif

#ifdef HAVE_SYSTEMD_RESOLVED
static void
nd_window_set_cc_sd_enabled (NdWindow *self, gboolean enabled)
{
  self->cc_enabled = enabled;
  if (self->config)
    nd_config_set_cc_enabled (self->config, enabled);

  if (self->nm_device_registry != NULL)
    nd_nm_device_registry_set_cc_enabled (self->nm_device_registry, enabled);

  g_debug ("NdWindow: %s Chromecast (systemd-resolved) provider",
           enabled ? "Enabled" : "Disabled");

  update_visible_page (self);
}

static void
nd_window_set_mice_sd_enabled (NdWindow *self, gboolean enabled)
{
  self->wfd_mice_enabled = enabled;
  if (self->config)
    nd_config_set_wfd_mice_enabled (self->config, enabled);

  if (self->nm_device_registry != NULL)
    nd_nm_device_registry_set_wfd_mice_enabled (self->nm_device_registry, enabled);

  g_debug ("NdWindow: %s WFD MICE (systemd-resolved) provider",
           enabled ? "Enabled" : "Disabled");

  update_visible_page (self);
}
#endif

static void
nd_window_set_wfd_p2p_enabled (NdWindow *self, gboolean enabled)
{
  self->wfd_p2p_enabled = enabled;
  if (self->config)
    nd_config_set_wfd_p2p_enabled (self->config, enabled);

  if (self->nm_device_registry != NULL)
    nd_nm_device_registry_set_wfd_p2p_enabled (self->nm_device_registry, enabled);

  g_debug ("NdWindow: %s WFD P2P provider", enabled ? "Enabled" : "Disabled");

  update_visible_page (self);
}

/* Enable or disable a protocol's discovery, dispatching to whichever backends
 * are compiled in (a protocol may have both an Avahi and a systemd-resolved
 * path). The merged Preferences list drives this through one switch per row. */
static void
window_set_protocol_enabled (NdWindow *self, gint protocol, gboolean enabled)
{
  switch (protocol)
    {
    case ND_SINK_PROTOCOL_WFD_P2P:
      nd_window_set_wfd_p2p_enabled (self, enabled);
      break;

    case ND_SINK_PROTOCOL_WFD_MICE:
#ifdef HAVE_AVAHI
      nd_window_set_wfd_mice_enabled (self, enabled);
#endif
#ifdef HAVE_SYSTEMD_RESOLVED
      nd_window_set_mice_sd_enabled (self, enabled);
#endif
      break;

    case ND_SINK_PROTOCOL_CC:
#ifdef HAVE_AVAHI
      nd_window_set_cc_enabled (self, enabled);
#endif
#ifdef HAVE_SYSTEMD_RESOLVED
      nd_window_set_cc_sd_enabled (self, enabled);
#endif
      break;

    case ND_SINK_PROTOCOL_AIRPLAY:
#ifdef HAVE_AVAHI
      nd_window_set_ap_enabled (self, enabled);
#endif
      break;

    default:
      break;
    }
}

static gboolean
window_protocol_is_enabled (NdWindow *self, gint protocol)
{
  switch (protocol)
    {
    case ND_SINK_PROTOCOL_WFD_P2P:  return self->wfd_p2p_enabled;

    case ND_SINK_PROTOCOL_WFD_MICE: return self->wfd_mice_enabled;

    case ND_SINK_PROTOCOL_CC:       return self->cc_enabled;

    case ND_SINK_PROTOCOL_AIRPLAY:  return self->ap_enabled;

    default:                        return FALSE;
    }
}

/* Editor callbacks: seed each row's switch and apply a flip. */
static gboolean
on_global_protocol_enabled (gint protocol, gpointer user_data)
{
  return window_protocol_is_enabled (ND_WINDOW (user_data), protocol);
}

static void
on_global_protocol_toggled (gint protocol, gboolean enabled, gpointer user_data)
{
  window_set_protocol_enabled (ND_WINDOW (user_data), protocol, enabled);
}

/* ------------------------------------------------------------
 * Screencast / video source
 * ------------------------------------------------------------ */
static GstElement *
nd_window_screencast_get_source (NdWindow *self)
{
  g_autoptr(GVariant) stream_properties = NULL;
  GstElement *src = NULL;
  GVariant *streams = NULL;
  GVariantIter iter;
  guint32 node_id;
  guint32 screencast_type;

  if (!self->session)
    {
      g_warning ("XDP session not found!");
      return NULL;
    }

  streams = xdp_session_get_streams (self->session);
  if (streams == NULL)
    {
      g_warning ("XDP session streams not found!");
      return NULL;
    }

  g_variant_iter_init (&iter, streams);
  g_variant_iter_loop (&iter, "(u@a{sv})", &node_id, &stream_properties);
  g_variant_lookup (stream_properties, "source_type", "u", &screencast_type);

  g_debug ("Got a stream with node ID: %d", node_id);
  g_debug ("Got a stream of type: %d", screencast_type);

  switch (screencast_type)
    {
    case ND_SCREEN_CAST_SOURCE_TYPE_MONITOR:
    case ND_SCREEN_CAST_SOURCE_TYPE_WINDOW:
    case ND_SCREEN_CAST_SOURCE_TYPE_VIRTUAL:
      self->screencast_type = screencast_type;
      break;

    default:
      g_warning ("Unknown screencast source type %u", screencast_type);
      return NULL;
    }

  src = gst_element_factory_make ("pipewiresrc", "portal-pipewire-source");
  if (src == NULL)
    {
      g_warning ("GStreamer element \"pipewiresrc\" could not be created!");
      return NULL;
    }

  g_autofree gchar *path_str = g_strdup_printf ("%u", node_id);
  g_object_set (src,
                "fd", xdp_session_open_pipewire_remote (self->session),
                "path", path_str,
                "do-timestamp", TRUE,
                NULL);

  gst_base_src_set_live (GST_BASE_SRC (src), TRUE);

  return g_steal_pointer (&src);
}

static GstElement *
sink_create_source_cb (NdWindow *self, NdSink *sink)
{
  g_autoptr(GstCaps) caps = NULL;
  GstBin *bin;
  GstElement *src, *filter, *dst, *res;

  src = nd_window_screencast_get_source (self);
  if (!src)
    {
      g_warning ("Error creating video source element, likely a missing dependency!");
      return NULL;
    }

  bin = GST_BIN (gst_bin_new ("screencast source bin"));
  gst_bin_add (bin, src);

  dst = gst_element_factory_make ("intervideosink", "inter video sink");
  if (!dst)
    {
      g_warning ("Error creating intervideosink, missing dependency!");
      gst_object_unref (gst_object_ref_sink (bin));
      return NULL;
    }
  g_object_set (dst,
                "channel", "nd-inter-video",
                "max-lateness", (gint64) - 1,
                "sync", FALSE,
                NULL);
  gst_bin_add (bin, dst);

  if (self->screencast_type == ND_SCREEN_CAST_SOURCE_TYPE_VIRTUAL)
    {
      /* Start the virtual display at the resolution selected for the streaming
       * display (falling back to 1080p@30), so a >1080p choice is captured
       * natively rather than upscaled from 1080p. Size and frame rate are chosen
       * independently, so honour a rate even when the size is left Automatic. */
      guint vw = 1920, vh = 1080;
      gint vfps = 30;

      if (self->streaming_entry)
        {
          if (self->streaming_entry->width > 0 && self->streaming_entry->height > 0)
            {
              vw = self->streaming_entry->width;
              vh = self->streaming_entry->height;
            }
          if (self->streaming_entry->frequency > 0.0)
            vfps = (gint) (self->streaming_entry->frequency + 0.5);
        }

      caps = gst_caps_new_simple ("video/x-raw",
                                  "max-framerate", GST_TYPE_FRACTION, vfps, 1,
                                  "width", G_TYPE_INT, (gint) vw,
                                  "height", G_TYPE_INT, (gint) vh,
                                  NULL);
      filter = gst_element_factory_make ("capsfilter", "srcfilter");
      gst_bin_add (bin, filter);
      g_object_set (filter, "caps", caps, NULL);
      g_clear_pointer (&caps, gst_caps_unref);

      gst_element_link_many (src, filter, dst, NULL);
    }
  else
    gst_element_link_many (src, dst, NULL);

  res = gst_element_factory_make ("intervideosrc", "screencastsrc");
  g_object_set (res,
                "do-timestamp", FALSE,
                "timeout", (guint64) G_MAXUINT64,
                "channel", "nd-inter-video",
                NULL);

  gst_bin_add (bin, res);

  {
    g_autoptr(GstPad) src_pad = gst_element_get_static_pad (res, "src");

    gst_element_add_pad (GST_ELEMENT (bin), gst_ghost_pad_new ("src", src_pad));
  }

  g_object_ref_sink (bin);
  return GST_ELEMENT (bin);
}

static GstElement *
sink_create_audio_source_cb (NdWindow *self, NdSink *sink)
{
  GstElement *res;

  if (!self->pulse)
    return NULL;

  res = nd_pw_sink_get_source (self->pulse);

  return g_object_ref_sink (res);
}

/* ------------------------------------------------------------
 * Sink state change handler
 * ------------------------------------------------------------ */

/* Join a string-object list model ("missing codec" lists) for display */
static gchar *
string_list_model_join (GListModel *model)
{
  g_autoptr(GString) str = NULL;
  guint n;

  if (!model || (n = g_list_model_get_n_items (model)) == 0)
    return NULL;

  str = g_string_new (NULL);
  for (guint i = 0; i < n; i++)
    {
      g_autoptr(GObject) item = g_list_model_get_item (model, i);
      g_autofree gchar *s = NULL;

      g_object_get (item, "string", &s, NULL);
      if (!s)
        continue;
      if (str->len)
        g_string_append (str, ", ");
      g_string_append (str, s);
    }

  return g_string_free (g_steal_pointer (&str), FALSE);
}

static void
nd_window_show_toast (NdWindow *self, gchar *message)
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

/* Tell the user WHY streaming failed (the old UI had an error page) */
static void
nd_window_show_stream_error (NdWindow *self, NdSink *sink)
{
  g_autofree gchar *display_name = NULL;
  g_autofree gchar *missing_firewall_zone = NULL;

  g_autoptr(GListModel) missing_video = NULL;
  g_autoptr(GListModel) missing_audio = NULL;
  g_autoptr(GListModel) missing_muxer = NULL;
  g_autofree gchar *video_names = NULL;
  g_autofree gchar *audio_names = NULL;
  g_autofree gchar *muxer_names = NULL;

  g_object_get (sink,
                "display-name", &display_name,
                "missing-video-codec", &missing_video,
                "missing-audio-codec", &missing_audio,
                "missing-muxer-codec", &missing_muxer,
                "missing-firewall-zone", &missing_firewall_zone,
                NULL);

  video_names = string_list_model_join (missing_video);
  audio_names = string_list_model_join (missing_audio);
  muxer_names = string_list_model_join (missing_muxer);

  if (video_names || audio_names || muxer_names)
    {
      /* A missing muxer is treated like a missing codec: fold all three name
       * lists into one comma-separated "missing GStreamer elements" list. */
      const gchar *parts[4];
      guint n = 0;
      g_autofree gchar *all_names = NULL;

      if (video_names)
        parts[n++] = video_names;
      if (audio_names)
        parts[n++] = audio_names;
      if (muxer_names)
        parts[n++] = muxer_names;
      parts[n] = NULL;

      all_names = g_strjoinv (", ", (gchar **) parts);
      g_debug ("NdWindow: Missing GStreamer elements: %s", all_names);

      nd_window_show_toast (self,
                            g_strdup_printf (_("Streaming to “%s” failed — video support is missing"),
                                             display_name ? display_name : "?"));
    }
  else if (missing_firewall_zone && *missing_firewall_zone)
    {
      g_debug ("NdWindow: firewalld zone “%s” is not available", missing_firewall_zone);

      nd_window_show_toast (self,
                            g_strdup_printf (_("Streaming to “%s” failed — the firewall is not set up for streaming"),
                                             display_name ? display_name : "?"));
    }
  else
    nd_window_show_toast (self,
                          g_strdup_printf (_("Streaming to “%s” failed — make sure the display is on, "
                                             "reachable, and accepts this connection"),
                                           display_name ? display_name : "?"));
}

/* ------------------------------------------------------------
 * AirPlay protocol on-screen PIN prompt
 * ------------------------------------------------------------ */
/* What an open pairing-code dialog is prompting for. The sink is held: the
 * dialog only releases this at finalize, which may be after the sink would
 * otherwise have gone. The window is a weak reference: the dialog lives inside
 * it, so holding it would keep both alive forever. */
typedef struct
{
  GWeakRef  window;
  NdApSink *sink;
} NdWindowPinRequest;

static void
nd_window_pin_request_free (gpointer user_data)
{
  NdWindowPinRequest *request = user_data;

  g_weak_ref_clear (&request->window);
  g_clear_object (&request->sink);
  g_free (request);
}

/* The shared pairing-code dialog answers here exactly once: @pin is the
 * four-digit code the user confirmed, or NULL if the prompt was cancelled,
 * dismissed or torn down. */
static void
ap_pin_provided_cb (const gchar *pin, gpointer user_data)
{
  NdWindowPinRequest *request = user_data;

  g_autoptr(NdWindow) window = g_weak_ref_get (&request->window);

  if (pin != NULL)
    nd_ap_sink_provide_pin (request->sink, pin);

  /* Prompt closed: a later ::pin-required for this sink (a wrong code, say)
   * opens a new one. */
  if (window && window->pin_prompts)
    g_hash_table_remove (window->pin_prompts, request->sink);
}

/* The stream on @sink ended: a code typed into its prompt would reach no one. */
static void
nd_window_close_pin_prompt (NdWindow *self, NdSink *sink)
{
  AdwDialog *dialog = NULL;

  if (!self->pin_prompts ||
      !g_hash_table_steal_extended (self->pin_prompts, sink, NULL, (gpointer *) &dialog))
    return;

  adw_dialog_force_close (dialog);
  g_object_unref (dialog);
}

/* An AirPlay protocol receiver showing a code on-screen asks for the PIN mid-pairing.
 * Deduplicated per sink: a repeated ::pin-required (a retried pairing, say)
 * must not stack a second dialog on the first. */
static void
on_ap_pin_required (NdApSink *sink, NdWindow *self)
{
  g_autofree gchar *display_name = NULL;
  NdWindowPinRequest *request;
  AdwDialog *dialog;

  if (self->pin_prompts && g_hash_table_contains (self->pin_prompts, sink))
    {
      g_debug ("NdWindow: A pairing code is already being asked for this sink");
      return;
    }

  g_object_get (sink, "display-name", &display_name, NULL);

  request = g_new0 (NdWindowPinRequest, 1);
  g_weak_ref_init (&request->window, self);
  request->sink = g_object_ref (sink);

  dialog = nd_pin_dialog_present (GTK_WIDGET (self), display_name,
                                  ap_pin_provided_cb,
                                  request, nd_window_pin_request_free);

  /* The key is borrowed; the request above holds the sink for as long as the
   * prompt (and hence the table entry) lives. */
  if (dialog && self->pin_prompts)
    g_hash_table_insert (self->pin_prompts, sink, g_object_ref (dialog));
}

/* ---- volume ----
 *
 * Mirror of the stream process's binding (see nd-stream.c), with one extra
 * obligation: this NdPwSink node is created once at window init and outlives
 * every stream, so the gain MUST be handed back to PipeWire when a stream ends. */
static void
pw_volume_changed_cb (NdWindow *self, gdouble level, gboolean muted)
{
  NdSink *sink;

  if (!self->streaming_entry || !self->streaming_entry->stream_sink)
    return;

  sink = self->streaming_entry->stream_sink;

  /* Ungated by the caps, as in the stream process: a sink may learn whether it
   * can set the receiver's volume only from the first write. Sinks without a
   * volume path return FALSE. */
  nd_sink_set_volume (sink, level, muted);
}

static void
sink_volume_changed_cb (NdWindow *self, gdouble level, gboolean muted)
{
  if (!self->pulse)
    return;

  nd_pw_sink_set_volume (self->pulse, level, muted);
}

static void
sink_volume_caps_changed_cb (NdWindow *self, guint caps)
{
  if (!self->pulse)
    return;

  nd_pw_sink_set_device_volume_control (self->pulse,
                                        (caps & ND_SINK_VOLUME_SET) != 0);
}

static void
nd_window_bind_volume (NdWindow *self)
{
  NdSink *sink;

  if (self->volume_bound || !self->pulse ||
      !self->streaming_entry || !self->streaming_entry->stream_sink)
    return;

  sink = self->streaming_entry->stream_sink;
  self->volume_bound = TRUE;

  g_signal_connect_object (self->pulse, "volume-changed",
                           (GCallback) pw_volume_changed_cb,
                           self, G_CONNECT_SWAPPED);

  g_signal_connect_object (sink, "volume-changed",
                           (GCallback) sink_volume_changed_cb,
                           self, G_CONNECT_SWAPPED);

  g_signal_connect_object (sink, "volume-caps-changed",
                           (GCallback) sink_volume_caps_changed_cb,
                           self, G_CONNECT_SWAPPED);

  sink_volume_caps_changed_cb (self, nd_sink_get_volume_caps (sink));

  g_debug ("NdWindow: volume sync bound");
}

static void
nd_window_unbind_volume (NdWindow *self, NdSink *sink)
{
  if (!self->volume_bound)
    return;

  if (self->pulse)
    g_signal_handlers_disconnect_by_func (self->pulse, pw_volume_changed_cb, self);
  if (sink)
    {
      g_signal_handlers_disconnect_by_func (sink, sink_volume_changed_cb, self);
      g_signal_handlers_disconnect_by_func (sink, sink_volume_caps_changed_cb, self);
    }
  self->volume_bound = FALSE;
}

static void
on_stream_sink_state_changed (NdSink *sink, GParamSpec *pspec, NdWindow *self)
{
  NdSinkState state;

  g_object_get (sink, "state", &state, NULL);

  g_debug ("NdWindow: Stream sink state changed to %s",
           g_enum_to_string (ND_TYPE_SINK_STATE, state));

  /* Find the entry for this sink */
  NdSinkEntry *entry = self->streaming_entry;
  if (!entry || entry->stream_sink != sink)
    return;

  /* Update the row */
  update_sink_row (self, entry);

  /* A forced (unproven) sink that reaches STREAMING is proven: record the
   * ability and persist the protocol selection now. */
  if (state == ND_SINK_STATE_STREAMING && ND_IS_META_SINK (entry->sink))
    {
      NdSinkProtocol proto = ND_SINK_PROTOCOL_META;
      NdSink *child;

      g_object_get (entry->sink, "protocol", &proto, NULL);
      child = meta_sink_find_child_by_protocol (ND_META_SINK (entry->sink), (gint) proto);
      if (child && g_object_get_data (G_OBJECT (child), ND_SINK_UNPROVEN_KEY))
        {
          g_autofree gchar *key = NULL;

          g_debug ("NdWindow: Forced protocol %d proven by a live stream", (gint) proto);
          g_object_set_data (G_OBJECT (child), ND_SINK_UNPROVEN_KEY, NULL);
          save_sink_protocols (self, entry->sink);

          g_autofree gchar *proven_ip = sink_get_ip (entry->sink);

          /* Only a display the user chose to remember is written to the store. */
          g_object_get (entry->sink, "display-name", &key, NULL);
          if (key && *key && sink_is_saved (self, entry->sink))
            nd_display_store_save_protocol (self->display_store, key, proven_ip, (gint) proto);
        }
    }

  /* Handle disconnection or error - clean up streaming state */
  if (state == ND_SINK_STATE_DISCONNECTED || (state & ND_SINK_STATE_ERROR))
    {
      /* Capture a failed forced protocol before tearing the stream down: the
       * manual sink must be dropped and the previous preference restored. */
      gboolean failed_forced = FALSE;
      gint failed_protocol = -1;
      NdSink *failed_child = NULL;

      if ((state & ND_SINK_STATE_ERROR) && ND_IS_META_SINK (entry->sink))
        {
          NdSinkProtocol proto = ND_SINK_PROTOCOL_META;

          g_object_get (entry->sink, "protocol", &proto, NULL);
          failed_child = meta_sink_find_child_by_protocol (ND_META_SINK (entry->sink), (gint) proto);
          if (failed_child &&
              g_object_get_data (G_OBJECT (failed_child), ND_SINK_MANUAL_KEY) &&
              g_object_get_data (G_OBJECT (failed_child), ND_SINK_UNPROVEN_KEY))
            {
              failed_forced = TRUE;
              failed_protocol = (gint) proto;
            }
        }

      g_debug ("NdWindow: Stream ended (state=%s), cleaning up",
               state == ND_SINK_STATE_DISCONNECTED ? "disconnected" : "error");

      if (state & ND_SINK_STATE_ERROR)
        nd_window_show_stream_error (self, sink);

      if (entry->state_handler_id)
        {
          g_signal_handler_disconnect (entry->stream_sink, entry->state_handler_id);
          entry->state_handler_id = 0;
        }

      /* Only call stop_stream on error to reset state - disconnected means already stopped */
      if ((state & ND_SINK_STATE_ERROR) && entry->stream_sink)
        nd_sink_stop_stream (entry->stream_sink);

      /* Take the gain back into PipeWire. Unlike the stream process, this node is
       * created once and outlives every stream, so skipping this would leave it
       * permanently pinned at unity and the volume slider would look dead for
       * every later session. */
      nd_window_unbind_volume (self, entry->stream_sink);
      if (self->pulse)
        nd_pw_sink_set_device_volume_control (self->pulse, FALSE);

      /* Connected per stream in window_start_stream; the sink outlives it. */
      g_signal_handlers_disconnect_by_func (entry->stream_sink, sink_create_source_cb, self);
      g_signal_handlers_disconnect_by_func (entry->stream_sink, sink_create_audio_source_cb, self);
      g_signal_handlers_disconnect_by_func (entry->stream_sink, on_ap_pin_required, self);

      nd_window_close_pin_prompt (self, entry->stream_sink);
      g_clear_object (&entry->stream_sink);
      self->streaming_entry = NULL;

      /* Re-enable discovery */
      g_object_set (self->meta_provider, "discover", TRUE, NULL);
      update_visible_page (self);
      update_sink_row (self, entry);

      /* A forced, still-unproven protocol failed: tell the user, restore the
       * previously saved preference (or automatic) and drop the manual sink.
       * No mid-stream fallback or auto-restart on another protocol. */
      if (failed_forced)
        {
          g_autofree gchar *key = NULL;
          NdDisplaySettings s = { 0, };
          /* Fall back to the session's own pick: an UNSAVED display has nothing
           * in the store, and resetting it to Automatic would silently discard a
           * choice the user made this session. */
          gint restored = entry->pre_force_protocol;

          nd_window_show_toast (self,
                                g_strdup_printf (_("Could not connect via %s — the display may not support it"),
                                                 nd_pretty_protocol_name (failed_protocol)));

          g_autofree gchar *restore_ip = sink_get_ip (entry->sink);

          g_object_get (entry->sink, "display-name", &key, NULL);
          if (key && *key &&
              nd_display_store_load (self->display_store, key, restore_ip, &s) &&
              sink_corroborates_settings (entry->sink, &s))
            restored = s.preferred_protocol;
          nd_display_settings_clear (&s);

          nd_meta_sink_set_preferred_protocol (ND_META_SINK (entry->sink), restored);
          window_remove_manual_sink (self, failed_protocol, failed_child);
        }
    }
}

/* ------------------------------------------------------------
 * Screencast portal callbacks
 * ------------------------------------------------------------ */
static void
nd_screencast_started_cb (GObject      *source_object,
                          GAsyncResult *result,
                          gpointer      user_data)
{
  g_autoptr(GError) error = NULL;
  XdpSession *session = XDP_SESSION (source_object);
  NdWindow *self = ND_WINDOW (user_data);

  if (!xdp_session_start_finish (session, result, &error))
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        {
          g_warning ("Error starting screencast session: %s", error->message);

          if (g_error_matches (error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD))
            g_warning ("Screencasting portal is unavailable!");

          nd_window_show_toast (self,
                                g_strdup (_("Could not start screen sharing — check that screen sharing is allowed in Settings")));
        }

      /* Stop the sink we started for this session, if any */
      if (self->streaming_entry && self->streaming_entry->stream_sink)
        nd_sink_stop_stream (self->streaming_entry->stream_sink);

      /* Never started: the next activation asks for a fresh one. */
      xdp_session_close (session);
      if (self->session == session)
        g_clear_object (&self->session);
      return;
    }
  g_debug ("NdWindow: Screencast session started");
}

static void
session_closed_cb (NdWindow *self)
{
  g_debug ("NdWindow: Session closed");

  if (self->streaming_entry && self->streaming_entry->stream_sink)
    nd_sink_stop_stream (self->streaming_entry->stream_sink);

  g_clear_object (&self->session);
}

static void
nd_screencast_init_cb (GObject      *source_object,
                       GAsyncResult *result,
                       gpointer      user_data)
{
  g_autoptr(GError) error = NULL;
  XdpPortal *portal = XDP_PORTAL (source_object);
  NdWindow *self = ND_WINDOW (user_data);
  XdpParent *parent = NULL;

  self->portal = portal;
  self->session = xdp_portal_create_screencast_session_finish (self->portal, result, &error);
  if (self->session == NULL)
    {
      g_warning ("Failed to create screencast session: %s", error->message);
      return;
    }

  g_signal_connect_object (self->session,
                           "closed",
                           (GCallback) session_closed_cb,
                           self,
                           G_CONNECT_SWAPPED);

  parent = xdp_parent_new_gtk (GTK_WINDOW (self));
  xdp_session_start (self->session, parent, NULL, nd_screencast_started_cb, self);
  xdp_parent_free (parent);
}

/* ------------------------------------------------------------
 * Update sink row display
 * ------------------------------------------------------------ */
static void
update_sink_row (NdWindow *self, NdSinkEntry *entry)
{
  if (!entry || !entry->row || !entry->sink)
    return;

  /* Get sink properties */
  g_autofree gchar *display_name = NULL;
  NdSinkState state = ND_SINK_STATE_DISCONNECTED;
  NdSinkProtocol protocol = ND_SINK_PROTOCOL_WFD_P2P;

  g_object_get (entry->sink,
                "display-name", &display_name,
                "state", &state,
                "protocol", &protocol,
                NULL);

  /* If we have a stream_sink, use its state instead */
  if (entry->stream_sink)
    g_object_get (entry->stream_sink, "state", &state, NULL);

  /* Set title */
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (entry->row),
                                 (display_name && *display_name) ?
                                 display_name : _("Unnamed Display"));

  /* Set subtitle with state and protocol */
  const char *state_str = nd_pretty_state_name (state);
  const char *proto_str = nd_pretty_protocol_name (protocol);
  g_autofree gchar *subtitle = g_strdup_printf ("%s • %s", state_str, proto_str);
  adw_action_row_set_subtitle (entry->row, subtitle);

  /* Update suffix stack - show stop button when streaming or connecting */
  if (entry->suffix_stack)
    {
      gboolean is_streaming = (state == ND_SINK_STATE_STREAMING ||
                               state == ND_SINK_STATE_WAIT_STREAMING ||
                               state == ND_SINK_STATE_WAIT_SOCKET ||
                               state == ND_SINK_STATE_WAIT_P2P ||
                               state == ND_SINK_STATE_ENSURE_FIREWALL);
      gtk_stack_set_visible_child_name (entry->suffix_stack,
                                        is_streaming ? "streaming" : "idle");
    }

  /* Disable row activation while streaming */
  gboolean is_busy = (state != ND_SINK_STATE_DISCONNECTED && !(state & ND_SINK_STATE_ERROR));
  gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (entry->row), !is_busy);

  /* The display name (and hence the store lookup) may have flipped */
  update_save_button (self, entry);
}

/* ------------------------------------------------------------
 * Stop button handler
 * ------------------------------------------------------------ */
static void
on_stop_button_clicked (GtkButton *button, gpointer user_data)
{
  G_GNUC_UNUSED NdWindow *self = ND_WINDOW (user_data);
  NdSinkEntry *entry = g_object_get_data (G_OBJECT (button), "nd-entry");

  if (!entry || !entry->stream_sink)
    return;

  g_debug ("NdWindow: Stop button clicked for sink");
  nd_sink_stop_stream (entry->stream_sink);
}

/* ------------------------------------------------------------
 * Resolution menu
 * ------------------------------------------------------------ */
static void
on_resolution_action_activated (GSimpleAction *action,
                                GVariant      *parameter,
                                gpointer       user_data)
{
  NdWindow *self = ND_WINDOW (user_data);

  if (!parameter)
    return;

  const gchar *sink_uuid = NULL;
  guint width = 0, height = 0;

  g_variant_get (parameter, "(&suu)", &sink_uuid, &width, &height);

  if (!sink_uuid || !*sink_uuid)
    return;

  NdSinkEntry *entry = g_hash_table_lookup (self->sink_entries, sink_uuid);
  if (!entry)
    return;

  /* Resolution (size) only; the frame rate is a separate choice we keep. */
  entry->width = width;
  entry->height = height;

  g_debug ("NdWindow: Set resolution for sink → %ux%u@%.0f", width, height, entry->frequency);

  /* Remember this choice for the display across runs — but only for a display
   * the user saved; for any other it applies to this session only. */
  if (sink_is_saved (self, entry->sink))
    {
      g_autofree gchar *key = NULL;
      g_autofree gchar *ip = sink_get_ip (entry->sink);
      g_object_get (entry->sink, "display-name", &key, NULL);
      if (key && *key)
        nd_display_store_save_resolution (self->display_store, key, ip,
                                          entry->width, entry->height, entry->frequency);
    }

  /* Resolution changes are not applied to a live stream: renegotiating the
   * capture source (and the encoder) mid-session freezes protocols whose
   * resolution is fixed at connect time (Cast Streaming negotiates it in the
   * OFFER/ANSWER). The choice is stored above and takes effect on the next
   * connection, which is what the settings dialog states. */

  update_resolution_menu (self, entry);
}

/* The frame rate is chosen independently of the size; this keeps the size and
 * only changes the rate (0 = automatic, which streams at 30 Hz). */
static void
on_framerate_action_activated (GSimpleAction *action,
                               GVariant      *parameter,
                               gpointer       user_data)
{
  NdWindow *self = ND_WINDOW (user_data);

  if (!parameter)
    return;

  const gchar *sink_uuid = NULL;
  gdouble frequency = 0.0;

  g_variant_get (parameter, "(&sd)", &sink_uuid, &frequency);

  if (!sink_uuid || !*sink_uuid)
    return;

  NdSinkEntry *entry = g_hash_table_lookup (self->sink_entries, sink_uuid);
  if (!entry)
    return;

  entry->frequency = frequency;

  g_debug ("NdWindow: Set frame rate for sink → %ux%u@%.0f",
           entry->width, entry->height, frequency);

  if (sink_is_saved (self, entry->sink))
    {
      g_autofree gchar *key = NULL;
      g_autofree gchar *ip = sink_get_ip (entry->sink);
      g_object_get (entry->sink, "display-name", &key, NULL);
      if (key && *key)
        nd_display_store_save_resolution (self->display_store, key, ip,
                                          entry->width, entry->height, entry->frequency);
    }

  update_resolution_menu (self, entry);
}

static void
on_protocol_action_activated (GSimpleAction *action,
                              GVariant      *parameter,
                              gpointer       user_data)
{
  NdWindow *self = ND_WINDOW (user_data);
  const gchar *sink_uuid = NULL;
  gint protocol = -1;

  if (!parameter)
    return;

  g_variant_get (parameter, "(&si)", &sink_uuid, &protocol);
  if (!sink_uuid || !*sink_uuid)
    return;

  NdSinkEntry *entry = g_hash_table_lookup (self->sink_entries, sink_uuid);
  if (!entry || !ND_IS_META_SINK (entry->sink))
    return;

  nd_meta_sink_set_preferred_protocol (ND_META_SINK (entry->sink), protocol);

  {
    g_autofree gchar *key = NULL;
    NdSink *child = NULL;

    if (protocol >= 0)
      child = meta_sink_find_child_by_protocol (ND_META_SINK (entry->sink), protocol);

    /* Do not persist a forced-but-unproven choice; the proving path saves it
     * once a stream over it reaches STREAMING. An unsaved display is never
     * written either — the preference above still holds for this session. */
    if (!(child && g_object_get_data (G_OBJECT (child), ND_SINK_UNPROVEN_KEY)) &&
        sink_is_saved (self, entry->sink))
      {
        g_autofree gchar *pref_ip = sink_get_ip (entry->sink);

        g_object_get (entry->sink, "display-name", &key, NULL);
        if (key && *key)
          nd_display_store_save_protocol (self->display_store, key, pref_ip, protocol);
      }
  }

  g_debug ("NdWindow: Set preferred protocol for %s → %d", sink_uuid, protocol);
  update_resolution_menu (self, entry);
}

/* Force a protocol discovery has not confirmed on this (online) display:
 * inject a manual, unproven sink at its known address and pin the preference
 * to it. Nothing is persisted until a stream over it reaches STREAMING.
 *
 * The one force path: both the "win.force-protocol" action and the settings
 * dialog's Force button land here. */
static void
window_force_protocol (NdWindow    *self,
                       NdSinkEntry *entry,
                       gint         protocol)
{
  g_autofree gchar *name = NULL;
  g_autofree gchar *ip = NULL;

  if (!entry || !entry->sink || !ND_IS_META_SINK (entry->sink))
    return;

  g_object_get (entry->sink, "display-name", &name, NULL);
  ip = sink_get_ip (entry->sink);
  if (!name || !*name || !ip)
    return;

  /* Remember what to go back to if the forced protocol turns out not to work. */
  entry->pre_force_protocol = nd_meta_sink_get_preferred_protocol (ND_META_SINK (entry->sink));

  if (!window_add_manual_sink (self, protocol, name, ip))
    {
      g_warning ("NdWindow: Could not force protocol %d for %s", protocol, name);
      nd_window_show_toast (self,
                            g_strdup_printf (_("Could not use %s for “%s”"),
                                             nd_pretty_protocol_name (protocol), name));
      return;
    }

  nd_meta_sink_set_preferred_protocol (ND_META_SINK (entry->sink), protocol);

  g_debug ("NdWindow: Forced protocol for %s → %d", name, protocol);
  update_resolution_menu (self, entry);
}

static void
on_force_protocol_action_activated (GSimpleAction *action,
                                    GVariant      *parameter,
                                    gpointer       user_data)
{
  NdWindow *self = ND_WINDOW (user_data);
  const gchar *sink_uuid = NULL;
  gint protocol = -1;

  if (!parameter)
    return;

  g_variant_get (parameter, "(&si)", &sink_uuid, &protocol);
  if (!sink_uuid || !*sink_uuid)
    return;

  window_force_protocol (self, g_hash_table_lookup (self->sink_entries, sink_uuid), protocol);
}

/* ------------------------------------------------------------
 * Protocols offered for a display (the settings dialog's priority list)
 * ------------------------------------------------------------ */
/* Every protocol this display offers: the ones it announced (a real child sink
 * exists), plus the ones the user could still force onto its known address.
 * One entry per PROTOCOL — the same display seen on two local interfaces yields
 * two children with the same protocol, and would otherwise be listed twice.
 * Emitted in the built-in priority order, which is the order the dialog shows a
 * display that has no ranking of its own. Transfer full (never NULL). */
static GArray *
entry_collect_protocols (NdWindow *self, NdSinkEntry *entry)
{
  GArray *protocols = g_array_new (FALSE, FALSE, sizeof (NdProtocolEntry));

  g_autofree gchar *ip = NULL;

  g_autoptr(GPtrArray) children = NULL;

  if (!entry || !entry->sink || !ND_IS_META_SINK (entry->sink))
    return protocols;

  ip = sink_get_ip (entry->sink);

  for (gsize i = 0; i < G_N_ELEMENTS (nd_window_default_protocol_order); i++)
    {
      gint protocol = nd_window_default_protocol_order[i];
      NdProtocolEntry item = { protocol, FALSE, FALSE, FALSE };
      NdSink *child = meta_sink_find_child_by_protocol (ND_META_SINK (entry->sink), protocol);

      if (child != NULL)
        {
          item.discovered = TRUE;
          /* Forced, and not yet carried a stream: the dialog marks it as such,
           * and nothing about it is persisted until it proves itself. */
          item.unproven = g_object_get_data (G_OBJECT (child), ND_SINK_UNPROVEN_KEY) != NULL;
        }
      else if (ip != NULL && window_can_force_protocol (self, protocol))
        /* Undiscovered, but its provider is running and we know where the
         * display is: the user may force it (an injected manual sink). */
        item.forcible = TRUE;
      else if (!window_protocol_is_enabled (self, protocol))
        /* Not discovered, not forcible, and its discovery is off: not offered. */
        continue;
      /* Otherwise: enabled but neither discovered nor force-injectable (e.g.
       * Miracast P2P, which has no address to force at). Still offer it as a
       * preference — it is used if the display later announces it. */

      g_array_append_val (protocols, item);
    }

  /* Anything the built-in order does not name (the dummy provider's sinks) is
   * still a protocol this display is reachable by; list it after the rest. */
  g_object_get (entry->sink, "sinks", &children, NULL);
  for (guint i = 0; children && i < children->len; i++)
    {
      NdSink *child = g_ptr_array_index (children, i);
      NdSinkProtocol protocol = ND_SINK_PROTOCOL_META;
      NdProtocolEntry item = { 0, TRUE, FALSE, FALSE };
      gboolean listed = FALSE;

      g_object_get (child, "protocol", &protocol, NULL);
      item.protocol = (gint) protocol;

      for (guint j = 0; j < protocols->len && !listed; j++)
        listed = (g_array_index (protocols, NdProtocolEntry, j).protocol == item.protocol);
      if (listed)
        continue;

      item.unproven = g_object_get_data (G_OBJECT (child), ND_SINK_UNPROVEN_KEY) != NULL;
      g_array_append_val (protocols, item);
    }

  return protocols;
}

/* This display's current protocol override, or -1 for Automatic (no override,
 * follow the global order). The meta sink is the live truth. */
static gint
entry_current_override (NdSinkEntry *entry)
{
  if (!entry || !entry->sink || !ND_IS_META_SINK (entry->sink))
    return -1;

  return nd_meta_sink_get_preferred_protocol (ND_META_SINK (entry->sink));
}

/* Persist the per-display protocol override for a saved display (protocol -1
 * clears it). An unsaved display's choice applies to this session only. */
static void
window_save_preferred_protocol (NdWindow *self, NdSinkEntry *entry, gint protocol)
{
  g_autofree gchar *key = NULL;
  g_autofree gchar *ip = NULL;

  if (!sink_is_saved (self, entry->sink))
    return;

  g_object_get (entry->sink, "display-name", &key, NULL);
  ip = sink_get_ip (entry->sink);
  if (key && *key)
    nd_display_store_save_protocol (self->display_store, key, ip, protocol);
}

/* Automatic: drop the pin so the global order decides again, and if the pinned
 * protocol was a forced (manual, unproven) sink, remove that sink too — clearing
 * the pin alone would leave it lingering as a discovered protocol. */
static void
window_unforce (NdWindow *self, NdSinkEntry *entry)
{
  NdMetaSink *meta = ND_META_SINK (entry->sink);

  g_autoptr(GPtrArray) children = NULL;
  g_autoptr(GPtrArray) forced = NULL;

  nd_meta_sink_set_preferred_protocol (meta, -1);
  entry->pre_force_protocol = -1;

  /* Drop every forced (manual, unproven) sink — a display may have been forced
   * onto more than one protocol before landing on Automatic, and clearing the
   * pin alone would leave them lingering as discovered protocols. The "sinks"
   * getter hands back a ref to the meta sink's LIVE array, and removing mutates
   * it, so first snapshot the ones to drop (holding a ref on each), then remove. */
  g_object_get (entry->sink, "sinks", &children, NULL);
  forced = g_ptr_array_new_with_free_func (g_object_unref);
  for (guint i = 0; children != NULL && i < children->len; i++)
    {
      NdSink *child = g_ptr_array_index (children, i);

      if (g_object_get_data (G_OBJECT (child), ND_SINK_MANUAL_KEY) &&
          g_object_get_data (G_OBJECT (child), ND_SINK_UNPROVEN_KEY))
        g_ptr_array_add (forced, g_object_ref (child));
    }

  for (guint i = 0; i < forced->len; i++)
    {
      NdSink *child = g_ptr_array_index (forced, i);
      NdSinkProtocol proto = ND_SINK_PROTOCOL_META;

      g_object_get (child, "protocol", &proto, NULL);
      window_remove_manual_sink (self, (gint) proto, child);
    }

  window_save_preferred_protocol (self, entry, -1);

  update_sink_row (self, entry);
  update_resolution_menu (self, entry);
}

/* The user chose the per-display protocol override in the settings dialog. -1 is
 * Automatic (unforce); a discovered protocol is pinned; a not-yet-detected one
 * is forced (a manual sink is injected). */
static void
on_protocol_override (gint protocol, gpointer user_data)
{
  NdSinkEntry *entry = user_data;
  NdWindow *self;

  if (!entry || !entry->window || !entry->sink || !ND_IS_META_SINK (entry->sink))
    return;

  self = entry->window;

  if (protocol < 0)
    {
      window_unforce (self, entry);
      return;
    }

  /* Never announced but force-injectable (an IP protocol at a known address):
   * force it (a manual sink), which window_force_protocol adds and pins, then
   * refreshes the row. The IP check mirrors entry_collect_protocols's "forcible"
   * condition, so an address-less display (P2P-only) falls through to the pin
   * path below and toasts, instead of window_force_protocol bailing silently. */
  {
    g_autofree gchar *ip = sink_get_ip (entry->sink);

    if (meta_sink_find_child_by_protocol (ND_META_SINK (entry->sink), protocol) == NULL &&
        ip != NULL && window_can_force_protocol (self, protocol))
      {
        window_force_protocol (self, entry, protocol);
        return;
      }
  }

  /* Already announced, or a preference-only protocol we cannot inject (e.g.
   * Miracast P2P, which has no address to force at): pin it. If not present yet,
   * the pin simply takes effect once the display announces the protocol. */
  nd_meta_sink_set_preferred_protocol (ND_META_SINK (entry->sink), protocol);
  window_save_preferred_protocol (self, entry, protocol);

  /* A pinned protocol the display has not announced cannot be used yet; the pin
   * is kept, so it takes effect if the display announces it later. The dialog's
   * protocol row says as much, so no toast repeats it. */
  if (meta_sink_find_child_by_protocol (ND_META_SINK (entry->sink), protocol) == NULL)
    g_debug ("NdWindow: Pinned protocol %d is not announced yet", protocol);

  update_sink_row (self, entry);
  update_resolution_menu (self, entry);
}

/* Rebuild what the per-display settings dialog shows — the resolution menu and
 * the protocol priority list — and push it into the dialog if the user has it
 * open. The dialog only rebuilds its rows when something actually changed, so
 * this is safe to call on every refresh. */
static void
update_resolution_menu (NdWindow *self, NdSinkEntry *entry)
{
  g_autoptr(GMenu) res_menu = NULL;
  g_autoptr(GMenu) fps_menu = NULL;
  g_autoptr(GArray) protocols = NULL;
  g_autofree gchar *uuid = NULL;
  g_autofree gchar *display_name = NULL;

  if (!entry || !entry->sink)
    return;

  g_object_get (entry->sink, "uuid", &uuid, NULL);
  if (!uuid)
    return;

  res_menu = nd_resolution_menu_new (uuid, entry->width, entry->height);
  g_set_object (&entry->resolution_menu, G_MENU_MODEL (res_menu));

  fps_menu = nd_framerate_menu_new (uuid, entry->frequency);
  g_set_object (&entry->framerate_menu, G_MENU_MODEL (fps_menu));

  if (!entry->settings_dialog)
    return;

  protocols = entry_collect_protocols (self, entry);

  g_object_get (entry->sink, "display-name", &display_name, NULL);
  nd_display_settings_dialog_update (entry->settings_dialog, display_name,
                                     entry->resolution_menu,
                                     entry->framerate_menu,
                                     entry->width, entry->height, entry->frequency,
                                     (const NdProtocolEntry *) protocols->data,
                                     protocols->len,
                                     entry_current_override (entry));
}

/* ------------------------------------------------------------
 * Per-display settings dialog
 * ------------------------------------------------------------ */
static void
on_settings_button_clicked (GtkButton *button, gpointer user_data)
{
  NdWindow *self = ND_WINDOW (user_data);
  NdSinkEntry *entry = g_object_get_data (G_OBJECT (button), "nd-entry");
  g_autofree gchar *display_name = NULL;

  g_autoptr(GArray) protocols = NULL;

  if (!entry || !entry->sink)
    return;

  /* One dialog per display at a time. */
  if (entry->settings_dialog)
    return;

  /* Open on the current picks: they may be stale (a protocol appeared, a
   * resolution was chosen elsewhere). */
  update_resolution_menu (self, entry);

  g_object_get (entry->sink, "display-name", &display_name, NULL);

  protocols = entry_collect_protocols (self, entry);

  /* @entry is the callbacks' user data: it is borrowed, and outlives the dialog
   * — nd_sink_entry_free() force-closes an open one before it is freed. */
  entry->settings_dialog =
    nd_display_settings_dialog_present (GTK_WIDGET (self),
                                        display_name,
                                        entry->resolution_menu,
                                        entry->framerate_menu,
                                        entry->width, entry->height, entry->frequency,
                                        (const NdProtocolEntry *) protocols->data,
                                        protocols->len,
                                        entry_current_override (entry),
                                        on_protocol_override,
                                        entry);
  if (entry->settings_dialog)
    g_object_add_weak_pointer (G_OBJECT (entry->settings_dialog),
                               (gpointer *) &entry->settings_dialog);
}

/* ------------------------------------------------------------
 * Start streaming (row activation and the Play button)
 * ------------------------------------------------------------ */
static void
window_start_stream (NdWindow *self, NdSinkEntry *entry)
{
  if (!entry || !entry->sink)
    return;

  /* One active stream at a time: the row list stays visible while streaming, so
   * a second activation would clobber streaming_entry and orphan the first
   * stream. streaming_entry stays set for the whole connecting+streaming life. */
  if (self->streaming_entry)
    return;

  /* Check if we need to create a portal session */
  if (!self->portal)
    {
      g_warning ("Cannot start streaming - no portal!");
      nd_window_show_toast (self,
                            g_strdup (_("Could not start screen sharing — check that screen sharing is allowed in Settings")));
      return;
    }

  if (!self->session)
    {
      xdp_portal_create_screencast_session (self->portal,
                                            XDP_OUTPUT_MONITOR | XDP_OUTPUT_WINDOW | XDP_OUTPUT_VIRTUAL,
                                            XDP_SCREENCAST_FLAG_NONE,
                                            XDP_CURSOR_MODE_EMBEDDED,
                                            XDP_PERSIST_MODE_NONE,
                                            NULL,
                                            self->cancellable,
                                            nd_screencast_init_cb,
                                            self);
      g_debug ("NdWindow: Re-creating portal session");
      return;
    }

  g_debug ("NdWindow: Starting stream to sink");

  /* Set streaming entry before starting so state handler can find it */
  self->streaming_entry = entry;

  /* Pause before invoking a sink: connection setup may run synchronously. */
  g_object_set (self->meta_provider, "discover", FALSE, NULL);

  /* Start streaming */
  entry->stream_sink = nd_sink_start_stream (entry->sink);
  if (!entry->stream_sink)
    {
      g_autofree gchar *name = NULL;

      g_warning ("NdWindow: Failed to start stream!");
      self->streaming_entry = NULL;
      g_object_set (self->meta_provider, "discover", TRUE, NULL);

      g_object_get (entry->sink, "display-name", &name, NULL);
      nd_window_show_toast (self,
                            g_strdup_printf (_("Could not start streaming to “%s”"),
                                             (name && *name) ? name : _("the display")));
      return;
    }

  /* Hand the selected resolution and/or frame rate to the streaming sink; it is
   * stored and honored during protocol negotiation when no media exists yet.
   * Size and rate are chosen independently, so a rate alone (Automatic size,
   * width/height 0) must still reach the sink — the sink's own policy fills the
   * unset axis. */
  if (entry->width > 0 || entry->height > 0 || entry->frequency > 0.0)
    nd_sink_set_resolution (entry->stream_sink,
                            entry->width, entry->height, entry->frequency);

  /* Connect state handler immediately to catch all state changes */
  entry->state_handler_id = g_signal_connect (entry->stream_sink,
                                              "notify::state",
                                              G_CALLBACK (on_stream_sink_state_changed),
                                              self);

  /* Check if state already changed to error during start_stream */
  {
    NdSinkState current_state;
    g_object_get (entry->stream_sink, "state", &current_state, NULL);
    if (current_state & ND_SINK_STATE_ERROR)
      {
        g_debug ("NdWindow: Stream already in error state, cleaning up");
        /* The async handler never runs for an error raised during start, so
         * surface it here — the sink carries the missing-codec / firewall
         * diagnostics the toast needs. */
        nd_window_show_stream_error (self, entry->sink);
        if (entry->state_handler_id)
          {
            g_signal_handler_disconnect (entry->stream_sink, entry->state_handler_id);
            entry->state_handler_id = 0;
          }
        /* Call stop_stream on the streaming sink to reset its state */
        nd_sink_stop_stream (entry->stream_sink);
        g_clear_object (&entry->stream_sink);
        self->streaming_entry = NULL;
        g_object_set (self->meta_provider, "discover", TRUE, NULL);
        update_sink_row (self, entry);
        return;
      }
  }

  /* Connect other signals */
  g_signal_connect_object (entry->stream_sink,
                           "create-source",
                           (GCallback) sink_create_source_cb,
                           self,
                           G_CONNECT_SWAPPED);

  g_signal_connect_object (entry->stream_sink,
                           "create-audio-source",
                           (GCallback) sink_create_audio_source_cb,
                           self,
                           G_CONNECT_SWAPPED);

  nd_window_bind_volume (self);

  /* AirPlay protocol receivers that show a code on-screen ask for the PIN mid-pairing. */
  if (ND_IS_AP_SINK (entry->stream_sink))
    g_signal_connect_object (entry->stream_sink,
                             "pin-required",
                             (GCallback) on_ap_pin_required,
                             self,
                             0);

  /* Update UI */
  update_sink_row (self, entry);
  update_visible_page (self);
}

static void
on_row_activated (AdwActionRow *row, gpointer user_data)
{
  NdWindow *self = ND_WINDOW (user_data);

  window_start_stream (self, g_object_get_data (G_OBJECT (row), "nd-entry"));
}

static void
on_play_button_clicked (GtkButton *button, gpointer user_data)
{
  NdWindow *self = ND_WINDOW (user_data);

  window_start_stream (self, g_object_get_data (G_OBJECT (button), "nd-entry"));
}

/* ------------------------------------------------------------
 * Sink display-name changed handler
 * ------------------------------------------------------------ */
static void
on_sink_display_name_changed (NdSink *sink, GParamSpec *pspec, NdWindow *self)
{
  g_autofree gchar *uuid = NULL;

  g_object_get (sink, "uuid", &uuid, NULL);

  if (!uuid)
    return;

  NdSinkEntry *entry = g_hash_table_lookup (self->sink_entries, uuid);
  if (entry)
    {
      g_debug ("NdWindow: Sink display-name changed, updating row for %s", uuid);
      update_sink_row (self, entry);
    }
}

/* ------------------------------------------------------------
 * Create sink entry with UI
 * ------------------------------------------------------------ */
/* An underlying sink's infrastructure IP, if any, used to learn the MAC for
 * Wake-on-LAN and as the display's stable identity. A meta-sink forwards to
 * several protocol sinks; the highest-priority one (e.g. Wi-Fi Direct P2P) may
 * have no routable IP — and its P2P interface MAC is not the WoL-usable one — so
 * scan all children and prefer any that exposes an infrastructure IP. */
static gchar *
sink_get_ip (NdSink *sink)
{
  gchar *ip = NULL;

  if (ND_IS_META_SINK (sink))
    {
      g_autoptr(GPtrArray) children = NULL;

      g_object_get (sink, "sinks", &children, NULL);
      for (guint i = 0; children && i < children->len; i++)
        {
          NdSink *child = g_ptr_array_index (children, i);

          if (!g_object_class_find_property (G_OBJECT_GET_CLASS (child), "ip"))
            continue;
          g_object_get (child, "ip", &ip, NULL);
          if (ip && *ip)
            return ip;
          g_clear_pointer (&ip, g_free);
        }
      return NULL;
    }

  if (g_object_class_find_property (G_OBJECT_GET_CLASS (sink), "ip"))
    g_object_get (sink, "ip", &ip, NULL);
  return ip;
}

/* Whether the user asked for this display to be remembered — i.e. whether the
 * store holds an entry for it. Discovery alone must persist nothing, so EVERY
 * store write is gated on this: the save_* calls create their group as a side
 * effect, which is exactly how an unsaved display would end up in displays.ini. */
static gboolean
sink_is_saved (NdWindow *self, NdSink *sink)
{
  g_autofree gchar *name = NULL;
  g_autofree gchar *ip = NULL;

  if (!self->display_store || !sink)
    return FALSE;

  g_object_get (sink, "display-name", &name, NULL);
  if (!name || !*name)
    return FALSE;

  ip = sink_get_ip (sink);

  return nd_display_store_is_saved (self->display_store, name, ip);
}

/* First child of @meta_sink speaking @protocol (borrowed), or NULL. */
static NdSink *
meta_sink_find_child_by_protocol (NdMetaSink *meta_sink, gint protocol)
{
  g_autoptr(GPtrArray) children = NULL;

  g_object_get (meta_sink, "sinks", &children, NULL);
  for (guint i = 0; children && i < children->len; i++)
    {
      NdSink *child = g_ptr_array_index (children, i);
      NdSinkProtocol p;

      g_object_get (child, "protocol", &p, NULL);
      if ((gint) p == protocol)
        return child;
    }

  return NULL;
}

/* TRUE when a manual sink for @protocol could be injected right now (the
 * matching mDNS provider is enabled and running). */
static gboolean
window_can_force_protocol (NdWindow *self, gint protocol)
{
#ifdef HAVE_AVAHI
  switch (protocol)
    {
    case ND_SINK_PROTOCOL_WFD_MICE:
      return self->mice_provider != NULL;

    case ND_SINK_PROTOCOL_CC:
      return self->cc_provider != NULL;

    case ND_SINK_PROTOCOL_AIRPLAY:
      return self->ap_provider != NULL;

    default:
      return FALSE;
    }
#else
  return FALSE;
#endif
}

/* Inject (or return the already-known) manual sink for @protocol at @ip. */
static NdSink *
window_add_manual_sink (NdWindow    *self,
                        gint         protocol,
                        const gchar *name,
                        const gchar *ip)
{
#ifdef HAVE_AVAHI
  switch (protocol)
    {
    case ND_SINK_PROTOCOL_WFD_MICE:
      if (self->mice_provider)
        return nd_wfd_mice_provider_add_manual_sink (self->mice_provider, name, ip);
      break;

    case ND_SINK_PROTOCOL_CC:
      if (self->cc_provider)
        return nd_cc_provider_add_manual_sink (self->cc_provider, name, ip);
      break;

    case ND_SINK_PROTOCOL_AIRPLAY:
      if (self->ap_provider)
        return nd_ap_provider_add_manual_sink (self->ap_provider, name, ip);
      break;

    default:
      break;
    }
#endif
  return NULL;
}

static gboolean
window_remove_manual_sink (NdWindow *self,
                           gint      protocol,
                           NdSink   *sink)
{
#ifdef HAVE_AVAHI
  switch (protocol)
    {
    case ND_SINK_PROTOCOL_WFD_MICE:
      if (self->mice_provider)
        return nd_wfd_mice_provider_remove_manual_sink (self->mice_provider, sink);
      break;

    case ND_SINK_PROTOCOL_CC:
      if (self->cc_provider)
        return nd_cc_provider_remove_manual_sink (self->cc_provider, sink);
      break;

    case ND_SINK_PROTOCOL_AIRPLAY:
      if (self->ap_provider)
        return nd_ap_provider_remove_manual_sink (self->ap_provider, sink);
      break;

    default:
      break;
    }
#endif
  return FALSE;
}

/* Hand the store this live display's stable identity tokens, so that resolving
 * it finds the saved entry even when the name it is currently presented under is
 * a different protocol's spelling of it. Must run before we ask the store about
 * the display. */
static void
note_sink_identity (NdWindow *self, NdSink *sink, const gchar *name, const gchar *ip)
{
  g_autoptr(GPtrArray) matches = NULL;

  if (!sink)
    return;

  g_object_get (sink, "matches", &matches, NULL);
  if (!matches || matches->len == 0)
    return;

  nd_display_store_note_identity (self->display_store, name, ip,
                                  (const gchar * const *) matches->pdata,
                                  matches->len);
}

/* Whether the live @sink corroborates a saved entry's stored identity (@s). A
 * FALSE result means the saved data provably belongs to a DIFFERENT device that
 * is reusing this display's name or (recycled) IP, so its settings/abilities
 * must not be inherited or force-injected. Legacy entries and devices without a
 * stable token corroborate (behave as before). */
static gboolean
sink_corroborates_settings (NdSink *sink, const NdDisplaySettings *s)
{
  g_autoptr(GPtrArray) matches = NULL;

  g_object_get (sink, "matches", &matches, NULL);
  return nd_display_store_identity_corroborate (
    (const gchar * const *) s->identity, s->n_identity,
    matches ? (const gchar * const *) matches->pdata : NULL,
    matches ? matches->len : 0);
}

/* Persist the display's stable identity tokens (its meta-sink "matches") so a
 * later session can tell it apart from a different device reusing its name/IP.
 * Additive and unrestricted (even single-protocol displays need a token). */
static void
save_sink_identity (NdWindow *self, NdSink *sink)
{
  g_autofree gchar *name = NULL;
  g_autofree gchar *ip = NULL;

  g_autoptr(GPtrArray) matches = NULL;

  if (!ND_IS_META_SINK (sink))
    return;

  g_object_get (sink, "display-name", &name, NULL);
  if (!name || !*name)
    return;

  /* The IP lets the store resolve the canonical (MAC-keyed) entry, so a token is
   * never written into a different display that happens to share this name. */
  ip = sink_get_ip (sink);

  /* Nothing is persisted for a display the user has not saved. */
  if (!nd_display_store_is_saved (self->display_store, name, ip))
    return;

  g_object_get (sink, "matches", &matches, NULL);
  if (matches && matches->len)
    nd_display_store_save_identity (self->display_store, name, ip,
                                    (const gchar * const *) matches->pdata, matches->len);
}

/* Inject manual sinks for the store-recorded protocol abilities that have no
 * discovered child yet (mDNS may fail while the display is clearly online).
 * Idempotent; these abilities were proven in a past session, so the injected
 * sinks are not marked unproven.
 *
 * Must never run inside a provider signal emission: a discovered sink
 * superseding a manual placeholder emits sink-removed before sink-added, and
 * an injection in that gap re-creates the placeholder it is replacing. Use
 * schedule_inject_saved_protocol_sinks() from resync paths. */
static void
inject_saved_protocol_sinks (NdWindow *self, NdSink *sink)
{
  g_autofree gchar *key = NULL;
  g_autofree gchar *ip = NULL;
  NdDisplaySettings settings = { 0, };

  if (!ND_IS_META_SINK (sink))
    return;

  g_object_get (sink, "display-name", &key, NULL);
  ip = sink_get_ip (sink);
  if (!key || !*key || !ip)
    return;

  if (!nd_display_store_load (self->display_store, key, ip, &settings))
    return;

  /* Never force protocols from an entry that belongs to a different device. */
  if (!sink_corroborates_settings (sink, &settings))
    {
      nd_display_settings_clear (&settings);
      return;
    }

  for (gsize i = 0; i < settings.n_protocols; i++)
    {
      gint proto = settings.protocols[i];
      NdSink *added;

      if (proto != ND_SINK_PROTOCOL_WFD_MICE &&
          proto != ND_SINK_PROTOCOL_CC &&
          proto != ND_SINK_PROTOCOL_AIRPLAY)
        continue;
      if (meta_sink_find_child_by_protocol (ND_META_SINK (sink), proto))
        continue;

      added = window_add_manual_sink (self, proto, key, ip);
      if (added)
        g_object_set_data (G_OBJECT (added), ND_SINK_UNPROVEN_KEY, NULL);
    }

  nd_display_settings_clear (&settings);
}

typedef struct
{
  NdWindow *self;
  NdSink   *sink;
} InjectIdleData;

static void
inject_idle_data_free (gpointer user_data)
{
  InjectIdleData *data = user_data;

  g_object_unref (data->sink);
  g_object_unref (data->self);
  g_free (data);
}

static gboolean
inject_saved_protocol_sinks_idle_cb (gpointer user_data)
{
  InjectIdleData *data = user_data;
  g_autofree gchar *uuid = NULL;

  /* The meta sink may have gone away while this idle was pending. */
  g_object_get (data->sink, "uuid", &uuid, NULL);
  if (uuid && g_hash_table_contains (data->self->sink_entries, uuid))
    inject_saved_protocol_sinks (data->self, data->sink);

  return G_SOURCE_REMOVE;
}

static void
schedule_inject_saved_protocol_sinks (NdWindow *self, NdSink *sink)
{
  InjectIdleData *data;

  data = g_new0 (InjectIdleData, 1);
  data->self = g_object_ref (self);
  data->sink = g_object_ref (sink);
  g_idle_add_full (G_PRIORITY_DEFAULT_IDLE,
                   inject_saved_protocol_sinks_idle_cb,
                   data, inject_idle_data_free);
}

/* Persist the display's protocol abilities (its meta-sink's protocol set) as
 * they are proven, so a remembered display keeps its capabilities while
 * offline. Recording is additive-only: the stored list is merged with the
 * currently proven set and a stored ability is never removed automatically. */
static void
save_sink_protocols (NdWindow *self, NdSink *sink)
{
  g_autofree gchar *name = NULL;
  g_autofree gchar *ip = NULL;

  g_autoptr(GPtrArray) children = NULL;
  g_autoptr(GArray) protos = NULL;
  NdDisplaySettings s = { 0, };
  gboolean changed;

  if (!ND_IS_META_SINK (sink))
    return;

  g_object_get (sink, "display-name", &name, NULL);
  if (!name || !*name)
    return;

  /* The address resolves the canonical entry: two displays can share a name. */
  ip = sink_get_ip (sink);

  /* Nothing is persisted for a display the user has not saved. */
  if (!nd_display_store_is_saved (self->display_store, name, ip))
    return;

  g_object_get (sink, "sinks", &children, NULL);
  if (!children)
    return;

  /* Start from the stored abilities and add the newly proven protocols. */
  protos = g_array_new (FALSE, FALSE, sizeof (gint));
  if (nd_display_store_load (self->display_store, name, ip, &s))
    {
      /* Do not merge this device's abilities into an entry that provably
       * belongs to a different device reusing the name/IP. */
      if (!sink_corroborates_settings (sink, &s))
        {
          nd_display_settings_clear (&s);
          return;
        }
      for (gsize i = 0; i < s.n_protocols; i++)
        g_array_append_val (protos, s.protocols[i]);
    }

  for (guint i = 0; i < children->len; i++)
    {
      NdSink *child = g_ptr_array_index (children, i);
      NdSinkProtocol p = 0;
      gint pi;
      gboolean known = FALSE;

      /* Forced-but-unproven sinks are not abilities (yet). */
      if (g_object_get_data (G_OBJECT (child), ND_SINK_UNPROVEN_KEY))
        continue;

      g_object_get (child, "protocol", &p, NULL);
      pi = (gint) p;
      for (guint j = 0; j < protos->len && !known; j++)
        known = (g_array_index (protos, gint, j) == pi);
      if (!known)
        g_array_append_val (protos, pi);
    }

  /* Record abilities even for a single-protocol display: a Chromecast-only TV is
   * no less able than a three-protocol one, and skipping it left its saved entry
   * with no "protocols" at all — so it listed no abilities and its protocol could
   * never be re-injected when it came back. */
  if (protos->len == 0)
    {
      nd_display_settings_clear (&s);
      return;
    }

  changed = !nd_protocol_lists_equal (s.protocols, s.n_protocols,
                                      (const gint *) protos->data, protos->len);
  nd_display_settings_clear (&s);

  if (changed)
    nd_display_store_save_protocols (self->display_store, name, ip,
                                     (const gint *) protos->data, protos->len);
}

/* ------------------------------------------------------------
 * Save (remember) toggle
 * ------------------------------------------------------------ */
/* Reflect the store's current state on the star. The handler is blocked: this
 * is a refresh, not a user action. */
static void
update_save_button (NdWindow *self, NdSinkEntry *entry)
{
  gboolean saved;
  const gchar *label;

  if (!entry || !entry->save_button || !entry->sink)
    return;

  saved = sink_is_saved (self, entry->sink);

  if (entry->save_handler_id)
    g_signal_handler_block (entry->save_button, entry->save_handler_id);
  gtk_toggle_button_set_active (entry->save_button, saved);
  if (entry->save_handler_id)
    g_signal_handler_unblock (entry->save_button, entry->save_handler_id);

  gtk_button_set_icon_name (GTK_BUTTON (entry->save_button),
                            saved ? "starred-symbolic" : "non-starred-symbolic");

  label = saved ? _("Forget Display") : _("Remember Display");
  gtk_widget_set_tooltip_text (GTK_WIDGET (entry->save_button), label);
  gtk_accessible_update_property (GTK_ACCESSIBLE (entry->save_button),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
}

/* ------------------------------------------------------------
 * Forgetting a display (with undo)
 * ------------------------------------------------------------ */
/* Everything a forgotten display had stored, so the toast's Undo button can put
 * it back exactly as it was. Owned by the toast and freed with it. */
typedef struct
{
  NdWindow         *window;
  gchar            *key;
  gchar            *ip;
  gchar            *uuid;    /* the sink behind its online row, or NULL */
  NdDisplaySettings settings;
} NdForgottenDisplay;

static void
nd_forgotten_display_free (gpointer user_data)
{
  NdForgottenDisplay *forgotten = user_data;

  nd_display_settings_clear (&forgotten->settings);
  g_free (forgotten->key);
  g_free (forgotten->ip);
  g_free (forgotten->uuid);
  g_clear_object (&forgotten->window);
  g_free (forgotten);
}

static void
on_forget_undo_clicked (AdwToast *toast, gpointer user_data)
{
  NdForgottenDisplay *forgotten = g_object_get_data (G_OBJECT (toast), "nd-forgotten");
  NdWindow *self;
  NdSinkEntry *entry = NULL;

  if (!forgotten)
    return;

  self = forgotten->window;
  nd_display_store_save (self->display_store, forgotten->key, forgotten->ip,
                         &forgotten->settings);
  g_debug ("NdWindow: Restored forgotten display %s", forgotten->key);

  if (forgotten->uuid)
    entry = g_hash_table_lookup (self->sink_entries, forgotten->uuid);
  if (entry)
    update_save_button (self, entry);

  sync_offline_displays (self);
}

/* Forget the remembered display @key and offer an Undo that re-saves everything
 * it had stored — resolution, frame rate, protocols, hardware address and
 * identity are only readable while the entry exists, so they are snapshotted
 * before it goes. @ip is the live address (NULL while the display is offline),
 * @uuid the sink behind its online row (NULL for an offline one) and @name the
 * title to name in the toast (NULL uses the remembered one). */
static void
window_forget_display (NdWindow    *self,
                       const gchar *key,
                       const gchar *ip,
                       const gchar *uuid,
                       const gchar *name)
{
  g_autofree gchar *message = NULL;
  NdForgottenDisplay *forgotten;
  AdwToast *toast;

  forgotten = g_new0 (NdForgottenDisplay, 1);
  forgotten->window = g_object_ref (self);
  forgotten->key = g_strdup (key);
  forgotten->ip = g_strdup (ip);
  forgotten->uuid = g_strdup (uuid);

  if (!nd_display_store_load (self->display_store, key, ip, &forgotten->settings))
    {
      /* Nothing is stored for it, so there is nothing to lose (or to undo). */
      nd_forgotten_display_free (forgotten);
      return;
    }

  nd_display_store_remove (self->display_store, key, ip);
  g_debug ("NdWindow: Forgot display %s", key);

  if (!name)
    name = forgotten->settings.name ? forgotten->settings.name : key;

  if (!self->toast_overlay)
    {
      nd_forgotten_display_free (forgotten);
      return;
    }

  message = g_strdup_printf (_("“%s” forgotten"), name);
  toast = adw_toast_new (message);
  adw_toast_set_use_markup (toast, FALSE);
  adw_toast_set_button_label (toast, _("Undo"));
  g_object_set_data_full (G_OBJECT (toast), "nd-forgotten", forgotten,
                          nd_forgotten_display_free);
  g_signal_connect (toast, "button-clicked", G_CALLBACK (on_forget_undo_clicked), NULL);
  adw_toast_overlay_add_toast (self->toast_overlay, toast);
}

/* Remember (or forget) the display. Saving can only happen while it is online:
 * note_online() creates the entry, learns the Wake-on-LAN MAC and canonicalises
 * the key that load() resolves through — so it runs FIRST, and only then do the
 * (saved-gated) writes below actually persist what this session already knows. */
static void
on_save_button_toggled (GtkToggleButton *button, gpointer user_data)
{
  NdWindow *self = ND_WINDOW (user_data);
  NdSinkEntry *entry = g_object_get_data (G_OBJECT (button), "nd-entry");
  g_autofree gchar *name = NULL;
  g_autofree gchar *ip = NULL;

  if (!entry || !entry->sink || !self->display_store)
    return;

  g_object_get (entry->sink, "display-name", &name, NULL);
  if (!name || !*name)
    return;

  ip = sink_get_ip (entry->sink);

  if (gtk_toggle_button_get_active (button))
    {
      /* A display reachable over the network has to be identifiable and wakeable,
       * and its hardware address can only be read from the neighbour table while
       * it is online — i.e. now. Decide BEFORE touching the store: note_online()
       * may ADOPT an existing entry rather than create one, so undoing it
       * afterwards could delete settings the user never meant to lose.
       *
       * A Wi-Fi Direct display has no infrastructure address at all and cannot
       * ever have one — do not demand it of them. */
      if (ip && *ip && !nd_display_store_can_identify (self->display_store, ip))
        {
          nd_window_show_toast (self,
                                g_strdup_printf (_("Could not remember “%s” yet — try again once it has connected"),
                                                 name));
          update_save_button (self, entry);   /* back to unsaved */
          return;
        }

      /* Creates the entry (so the gates below open) and learns the MAC. */
      nd_display_store_note_online (self->display_store, name, ip);

      /* Persist any explicit video pick — including a frame rate chosen with the
       * size left Automatic (width/height 0), which the client saves too. */
      if (entry->width > 0 || entry->height > 0 || entry->frequency > 0.0)
        nd_display_store_save_resolution (self->display_store, name, ip,
                                          entry->width, entry->height, entry->frequency);

      if (ND_IS_META_SINK (entry->sink))
        {
          gint preferred = nd_meta_sink_get_preferred_protocol (ND_META_SINK (entry->sink));
          NdSink *child = NULL;

          if (preferred >= 0)
            child = meta_sink_find_child_by_protocol (ND_META_SINK (entry->sink), preferred);

          /* As in the protocol menu: a forced-but-unproven choice is not
           * persisted; the proving path saves it once a stream reaches
           * STREAMING (this display is saved by then). */
          if (preferred >= 0 &&
              !(child && g_object_get_data (G_OBJECT (child), ND_SINK_UNPROVEN_KEY)))
            nd_display_store_save_protocol (self->display_store, name, ip, preferred);

          save_sink_protocols (self, entry->sink);
          save_sink_identity (self, entry->sink);
        }

      g_debug ("NdWindow: Remembering display %s", name);
    }
  else
    {
      g_autofree gchar *uuid = NULL;

      g_object_get (entry->sink, "uuid", &uuid, NULL);
      window_forget_display (self, name, ip, uuid, name);
    }

  update_save_button (self, entry);
}

/* Apply the global protocol priority order (from config) to a meta sink, so
 * every display ranks its protocols the same way. A per-display override
 * (preferred protocol) still wins over the order. */
static void
window_apply_global_protocol_order (NdWindow *self, NdSink *sink)
{
  gsize n = 0;
  const gint *order;

  if (!ND_IS_META_SINK (sink) || self->config == NULL)
    return;

  order = nd_config_get_protocol_order (self->config, &n);
  nd_meta_sink_set_protocol_order (ND_META_SINK (sink), order, n);
}

/* Re-apply the global order to every known display, after it is changed. */
static void
window_apply_global_protocol_order_all (NdWindow *self)
{
  GHashTableIter iter;
  gpointer value;

  g_hash_table_iter_init (&iter, self->sink_entries);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      NdSinkEntry *entry = value;

      if (entry != NULL && entry->sink != NULL)
        window_apply_global_protocol_order (self, entry->sink);
    }
}

static NdSinkEntry *
create_sink_entry (NdWindow *self, NdSink *sink)
{
  NdSinkEntry *entry = g_new0 (NdSinkEntry, 1);

  entry->sink = g_object_ref (sink);
  entry->group = self->displays_group;
  entry->window = self;
  entry->pre_force_protocol = -1;

  /* Rank this display's protocols by the global order (a per-display override
   * still wins). Applied to every display, saved or not. */
  window_apply_global_protocol_order (self, sink);

  /* Restore this display's remembered settings and, if it is one the user saved,
   * note it reachable now (so it can be woken later). Keyed by the stable
   * display name. A display that was merely discovered is NOT written to the
   * store — load() simply finds nothing for it and nothing is inherited. */
  {
    g_autofree gchar *key = NULL;
    g_autofree gchar *ip = NULL;
    NdDisplaySettings settings = { 0, };

    g_object_get (sink, "display-name", &key, NULL);
    if (key && *key)
      {
        gboolean stale = FALSE;

        ip = sink_get_ip (sink);
        /* Identity first: is_saved() and load() must match an entry saved under
         * a different protocol's name for the same display. */
        note_sink_identity (self, sink, key, ip);
        /* Record a saved display reachable first, so load() can resolve this name
         * to the canonical (MAC-keyed) entry even if the settings were saved
         * under a different protocol's name for the same display. note_online()
         * CREATES the entry, so it must not run for an unsaved display. */
        if (nd_display_store_is_saved (self->display_store, key, ip))
          nd_display_store_note_online (self->display_store, key, ip);

        if (nd_display_store_load (self->display_store, key, ip, &settings))
          {
            /* Only inherit when the saved entry is this display, not a different
             * device that reused its name or IP. */
            if (sink_corroborates_settings (sink, &settings))
              {
                entry->width = settings.width;
                entry->height = settings.height;
                entry->frequency = settings.framerate;
                /* The per-display override (protocol ranking is now global). */
                if (ND_IS_META_SINK (sink) && settings.preferred_protocol >= 0)
                  nd_meta_sink_set_preferred_protocol (ND_META_SINK (sink),
                                                       settings.preferred_protocol);
              }
            else
              {
                stale = TRUE;
                nd_window_show_toast (self,
                                      g_strdup_printf (_("Ignored saved settings for “%s” — they belong to a different device"),
                                                       key));
              }
            nd_display_settings_clear (&settings);
          }

        /* A mismatched entry is another device's: do not record this display's
         * abilities/identity into it, nor force its protocols onto this device. */
        if (!stale)
          {
            save_sink_protocols (self, sink);
            save_sink_identity (self, sink);
            schedule_inject_saved_protocol_sinks (self, sink);
          }
      }
  }

  /* Create row */
  entry->row = ADW_ACTION_ROW (adw_action_row_new ());
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (entry->row), FALSE);
  /* Ellipsize a long "state • protocol" subtitle instead of widening the window. */
  adw_action_row_set_subtitle_lines (entry->row, 1);
  adw_preferences_group_add (self->displays_group, GTK_WIDGET (entry->row));

  gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (entry->row), TRUE);

  /* Store entry on row */
  g_object_set_data (G_OBJECT (entry->row), "nd-entry", entry);

  /* Connect activation */
  g_signal_connect (entry->row, "activated", G_CALLBACK (on_row_activated), self);

  /* Save (star) toggle: only a remembered display is persisted. An unsaved
   * display's picks still apply, just for this session. */
  entry->save_button = GTK_TOGGLE_BUTTON (gtk_toggle_button_new ());
  gtk_widget_add_css_class (GTK_WIDGET (entry->save_button), "flat");
  gtk_widget_set_valign (GTK_WIDGET (entry->save_button), GTK_ALIGN_CENTER);
  g_object_set_data (G_OBJECT (entry->save_button), "nd-entry", entry);
  entry->save_handler_id = g_signal_connect (entry->save_button, "toggled",
                                             G_CALLBACK (on_save_button_toggled), self);
  update_save_button (self, entry);
  adw_action_row_add_suffix (entry->row, GTK_WIDGET (entry->save_button));

  /* The per-display settings (resolution, streaming protocol) live in their own
   * dialog; the row just opens it. */
  entry->settings_button = GTK_BUTTON (gtk_button_new_from_icon_name ("preferences-system-symbolic"));
  gtk_widget_add_css_class (GTK_WIDGET (entry->settings_button), "flat");
  gtk_widget_set_valign (GTK_WIDGET (entry->settings_button), GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (GTK_WIDGET (entry->settings_button), _("Display Settings"));
  gtk_accessible_update_property (GTK_ACCESSIBLE (entry->settings_button),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, _("Display Settings"), -1);
  g_object_set_data (G_OBJECT (entry->settings_button), "nd-entry", entry);
  g_signal_connect (entry->settings_button, "clicked",
                    G_CALLBACK (on_settings_button_clicked), self);
  adw_action_row_add_suffix (entry->row, GTK_WIDGET (entry->settings_button));

  /* Build the menus the dialog hosts (it is opened with whatever is current). */
  update_resolution_menu (self, entry);

  /* Suffix stack for play/stop */
  entry->suffix_stack = GTK_STACK (gtk_stack_new ());
  gtk_stack_set_transition_type (entry->suffix_stack, GTK_STACK_TRANSITION_TYPE_CROSSFADE);

  /* Play button: starts the stream, exactly as activating the row does */
  GtkWidget *play_button = gtk_button_new_from_icon_name ("media-playback-start-symbolic");
  gtk_widget_add_css_class (play_button, "circular");
  gtk_widget_set_valign (play_button, GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (play_button, _("Start Streaming"));
  gtk_accessible_update_property (GTK_ACCESSIBLE (play_button),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, _("Start Streaming"), -1);
  g_object_set_data (G_OBJECT (play_button), "nd-entry", entry);
  g_signal_connect (play_button, "clicked", G_CALLBACK (on_play_button_clicked), self);
  gtk_stack_add_named (entry->suffix_stack, play_button, "idle");

  /* Stop button */
  entry->stop_button = GTK_BUTTON (gtk_button_new_from_icon_name ("media-playback-stop-symbolic"));
  gtk_widget_add_css_class (GTK_WIDGET (entry->stop_button), "circular");
  gtk_widget_set_valign (GTK_WIDGET (entry->stop_button), GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (GTK_WIDGET (entry->stop_button), _("Stop Streaming"));
  gtk_accessible_update_property (GTK_ACCESSIBLE (entry->stop_button),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, _("Stop Streaming"), -1);
  gtk_stack_add_named (entry->suffix_stack, GTK_WIDGET (entry->stop_button), "streaming");

  g_object_set_data (G_OBJECT (entry->stop_button), "nd-entry", entry);
  g_signal_connect (entry->stop_button, "clicked", G_CALLBACK (on_stop_button_clicked), self);

  adw_action_row_add_suffix (entry->row, GTK_WIDGET (entry->suffix_stack));

  /* Connect to display-name changes (meta_sink priority changes) */
  entry->notify_handler_id = g_signal_connect (sink,
                                               "notify::display-name",
                                               G_CALLBACK (on_sink_display_name_changed),
                                               self);

  /* Update display */
  update_sink_row (self, entry);

  return entry;
}

/* ------------------------------------------------------------
 * Saved-but-offline displays (Wake-on-LAN)
 * ------------------------------------------------------------ */
static void
on_wake_button_clicked (GtkButton *button, NdWindow *self)
{
  const gchar *mac = g_object_get_data (G_OBJECT (button), "nd-wol-mac");

  g_autoptr(GError) error = NULL;

  if (!mac)
    return;

  if (nd_wol_wake (mac, &error))
    nd_window_show_toast (self, g_strdup (_("Sent a wake-up request")));
  else
    {
      g_debug ("NdWindow: Wake-on-LAN failed: %s", error->message);
      nd_window_show_toast (self,
                            g_strdup (_("Could not wake the display — it may not support waking over the network")));
    }
}

static gboolean
sync_offline_displays_idle_cb (gpointer user_data)
{
  sync_offline_displays (ND_WINDOW (user_data));

  return G_SOURCE_REMOVE;
}

/* Forget a remembered display from its offline row. A display is only saved
 * while it has an entry, and the star that created it lives on the ONLINE row —
 * so without this the only way to un-save a display would be to wait for it to
 * come back. */
static void
on_forget_button_clicked (GtkButton *button, NdWindow *self)
{
  const gchar *key = g_object_get_data (G_OBJECT (button), "nd-display-key");

  if (!key)
    return;

  /* The display is offline, so @key is already its canonical entry key. */
  window_forget_display (self, key, NULL, NULL, NULL);

  /* Rebuilding the offline rows destroys this very button — doing so inside its
  * own handler drops keyboard focus to the window — so let the click finish. */
  g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, sync_offline_displays_idle_cb,
                   g_object_ref (self), g_object_unref);
}

/* Show a dimmed row with a Wake button for each remembered display that has a
 * known MAC and is not currently online, so the user can power it on. Rebuilt on
 * every resync. */
static void
sync_offline_displays (NdWindow *self)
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
  g_hash_table_iter_init (&iter, self->sink_entries);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      NdSinkEntry *entry = value;
      g_autofree gchar *name = NULL;
      g_autofree gchar *ip = NULL;
      gchar *key;

      g_object_get (entry->sink, "display-name", &name, NULL);
      ip = sink_get_ip (entry->sink);
      /* Identity first, or a display presented under one protocol's name will
       * not resolve to the entry saved under another's — and would then ALSO be
       * drawn as an offline saved row while sitting right there online. */
      note_sink_identity (self, entry->sink, name, ip);
      key = nd_display_store_online_key (self->display_store, name, ip);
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
      /* Ellipsize the (long) abilities subtitle instead of widening the window. */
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
                                          GTK_ACCESSIBLE_PROPERTY_LABEL, _("Wake Display"), -1);
          g_object_set_data_full (G_OBJECT (wake), "nd-wol-mac", g_strdup (settings.mac), g_free);
          g_signal_connect (wake, "clicked", G_CALLBACK (on_wake_button_clicked), self);
          adw_action_row_add_suffix (row, GTK_WIDGET (wake));
        }

      forget = GTK_BUTTON (gtk_button_new_from_icon_name ("user-trash-symbolic"));
      gtk_widget_add_css_class (GTK_WIDGET (forget), "flat");
      gtk_widget_set_valign (GTK_WIDGET (forget), GTK_ALIGN_CENTER);
      gtk_widget_set_tooltip_text (GTK_WIDGET (forget), _("Forget Display"));
      gtk_accessible_update_property (GTK_ACCESSIBLE (forget),
                                      GTK_ACCESSIBLE_PROPERTY_LABEL, _("Forget Display"), -1);
      g_object_set_data_full (G_OBJECT (forget), "nd-display-key", g_strdup (saved[i]), g_free);
      g_signal_connect (forget, "clicked", G_CALLBACK (on_forget_button_clicked), self);
      adw_action_row_add_suffix (row, GTK_WIDGET (forget));

      adw_preferences_group_add (self->displays_group, GTK_WIDGET (row));
      g_ptr_array_add (self->offline_rows, row);

      nd_display_settings_clear (&settings);
    }
}

/* ------------------------------------------------------------
 * Resync sinks from provider (like daemon approach)
 * ------------------------------------------------------------ */
static void nd_window_resync_sinks_locked (NdWindow *self);

static void
nd_window_resync_sinks (NdWindow *self)
{
  if (!self->meta_provider || !self->displays_group)
    {
      g_debug ("NdWindow: resync_sinks early return - meta_provider=%p displays_group=%p",
               (void *) self->meta_provider, (void *) self->displays_group);
      return;
    }

  /* Injecting a manual sink inside the resync loop emits provider signals
   * that re-enter this function; defer the nested run until the current pass
   * is done, or a new row would be created twice. */
  if (self->resync_in_progress)
    {
      self->resync_pending = TRUE;
      return;
    }

  self->resync_in_progress = TRUE;
  do
    {
      self->resync_pending = FALSE;
      nd_window_resync_sinks_locked (self);
    }
  while (self->resync_pending);
  self->resync_in_progress = FALSE;
}

static void
nd_window_resync_sinks_locked (NdWindow *self)
{
  g_debug ("NdWindow: Resyncing sinks from provider");

  /* Get current sinks from provider */
  g_autoptr(GList) current_sinks = nd_provider_get_sinks (ND_PROVIDER (self->meta_provider));
  g_debug ("NdWindow: Got %u sinks from provider", g_list_length (current_sinks));

  /* Build a set of current UUIDs */
  g_autoptr(GHashTable) current_uuids = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  for (GList *l = current_sinks; l != NULL; l = l->next)
    {
      NdSink *sink = ND_SINK (l->data);
      g_autofree gchar *uuid = NULL;
      g_object_get (sink, "uuid", &uuid, NULL);
      if (uuid)
        g_hash_table_add (current_uuids, g_strdup (uuid));
    }

  /* Remove entries that are no longer in provider */
  GHashTableIter iter;
  gpointer key, value;
  GList *to_remove = NULL;

  g_hash_table_iter_init (&iter, self->sink_entries);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      const gchar *uuid = key;
      if (!g_hash_table_contains (current_uuids, uuid))
        to_remove = g_list_prepend (to_remove, g_strdup (uuid));
    }

  for (GList *l = to_remove; l != NULL; l = l->next)
    {
      const gchar *uuid = l->data;
      NdSinkEntry *entry = g_hash_table_lookup (self->sink_entries, uuid);

      /* Never drop the actively streaming entry: starting a stream turns
       * discovery off, which makes P2P sinks vanish from the provider.
       * Freeing it here would leave self->streaming_entry dangling and
       * remove the stop control mid-stream; it is cleaned up when the
       * stream ends and the next resync runs. */
      if (entry && entry == self->streaming_entry)
        {
          g_debug ("NdWindow: Keeping streaming sink %s despite removal", uuid);
          continue;
        }

      if (entry && entry->row)
        adw_preferences_group_remove (self->displays_group, GTK_WIDGET (entry->row));
      g_hash_table_remove (self->sink_entries, uuid);
      g_debug ("NdWindow: Removed stale sink: %s", uuid);
    }
  g_list_free_full (to_remove, g_free);

  /* Add new sinks */
  for (GList *l = current_sinks; l != NULL; l = l->next)
    {
      NdSink *sink = ND_SINK (l->data);
      g_autofree gchar *uuid = NULL;
      g_object_get (sink, "uuid", &uuid, NULL);

      if (!uuid)
        continue;

      if (!g_hash_table_contains (self->sink_entries, uuid))
        {
          g_debug ("NdWindow: Adding new sink: %s", uuid);
          NdSinkEntry *entry = create_sink_entry (self, sink);
          g_hash_table_insert (self->sink_entries, g_strdup (uuid), entry);
        }
      else
        {
          /* Existing row: refresh its title/subtitle and rebuild the
           * resolution/protocol menu. A newly-discovered protocol for the same
           * device merges into the existing meta-sink (same UUID), so the
           * per-display "Protocol" section must be re-evaluated here or it never
           * appears (mirrors the split client, which rebuilds on every update). */
          NdSinkEntry *entry = g_hash_table_lookup (self->sink_entries, uuid);
          if (entry)
            {
              g_autofree gchar *ip = sink_get_ip (entry->sink);
              g_autofree gchar *dn = NULL;

              /* Keep a saved display's stored identity current: its name may have
               * flipped (protocol-priority change) and its IP/MAC may only be
               * resolvable now. note_online is idempotent and only writes on a
               * real change — but it CREATES the entry, so it stays gated on the
               * display being one the user saved. */
              g_object_get (entry->sink, "display-name", &dn, NULL);
              /* Teach the store this display's identity FIRST: is_saved() below
               * must be able to match the saved entry even though the name it is
               * presented under now may be a different protocol's spelling. */
              note_sink_identity (self, entry->sink, dn, ip);
              if (dn && *dn &&
                  nd_display_store_is_saved (self->display_store, dn, ip))
                nd_display_store_note_online (self->display_store, dn, ip);

              update_sink_row (self, entry);
              update_resolution_menu (self, entry);
              save_sink_protocols (self, entry->sink);
              schedule_inject_saved_protocol_sinks (self, entry->sink);
            }
        }
    }

  sync_offline_displays (self);

  update_visible_page (self);
}

/* ------------------------------------------------------------
 * Sink added/removed handlers - just trigger resync
 * ------------------------------------------------------------ */
static void
on_sink_added (NdMetaProvider *provider, NdSink *sink, NdWindow *self)
{
  g_debug ("NdWindow: on_sink_added signal received, sink=%p", (void *) sink);
  nd_window_resync_sinks (self);
}

static void
on_sink_removed (NdMetaProvider *provider, NdSink *sink, NdWindow *self)
{
  nd_window_resync_sinks (self);
}

/* ------------------------------------------------------------
 * Provider changed handler
 * ------------------------------------------------------------ */
static void
on_has_providers_changed (NdWindow *self, GParamSpec *pspec, NdMetaProvider *provider)
{
  update_visible_page (self);
}

/* ------------------------------------------------------------
 * Audio sink init callback
 * ------------------------------------------------------------ */
static void
nd_pw_sink_init_async_cb (GObject      *source_object,
                          GAsyncResult *res,
                          gpointer      user_data)
{
  NdWindow *self = ND_WINDOW (user_data);

  g_autoptr(GError) error = NULL;

  if (!g_async_initable_init_finish (G_ASYNC_INITABLE (source_object), res, &error))
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_warning ("Error initializing audio sink: %s", error->message);
      g_object_unref (source_object);
      return;
    }

  self->pulse = ND_PW_SINK (source_object);

  /* A stream may already be running: the node's init is independent of it. */
  nd_window_bind_volume (self);
}

/* ------------------------------------------------------------
 * GObject lifecycle
 * ------------------------------------------------------------ */
static void
gnome_nd_window_constructed (GObject *obj)
{
  G_OBJECT_CLASS (gnome_nd_window_parent_class)->constructed (obj);

  NdWindow *self = ND_WINDOW (obj);

  /* Add dummy provider if requested */
  if (self->dummy_mode)
    {
      g_autoptr(NdDummyProvider) dummy_provider = NULL;
      g_debug ("Adding dummy provider");
      dummy_provider = nd_dummy_provider_new ();
      nd_meta_provider_add_provider (self->meta_provider, ND_PROVIDER (dummy_provider));
    }

#ifdef HAVE_AVAHI
  /* Initialize Avahi providers */
  {
    g_autoptr(GError) error = NULL;

    self->avahi_client = ga_client_new (GA_CLIENT_FLAG_NO_FLAGS);
    if (!ga_client_start (self->avahi_client, &error))
      {
        g_warning ("NdWindow: Failed to start Avahi Client: %s",
                   error ? error->message : "unknown error");
        return;
      }

    g_debug ("NdWindow: Avahi client started");

    /* Create providers based on the persisted protocol toggles */
    if (self->cc_enabled)
      nd_window_set_cc_enabled (self, TRUE);

    if (self->ap_enabled)
      nd_window_set_ap_enabled (self, TRUE);

    if (self->wfd_mice_enabled)
      nd_window_set_wfd_mice_enabled (self, TRUE);
  }
#endif

  /* Show remembered displays (with a Wake button) right away, before any live
   * sink is discovered, so an offline saved display can always be woken. */
  sync_offline_displays (self);

  update_visible_page (self);
}

static void
gnome_nd_window_finalize (GObject *obj)
{
  NdWindow *self = ND_WINDOW (obj);

  g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);

  if (self->pulse)
    nd_pw_sink_unload (self->pulse);
  g_clear_object (&self->pulse);
  g_clear_object (&self->portal);

  g_clear_pointer (&self->sink_entries, g_hash_table_unref);
  g_clear_pointer (&self->offline_rows, g_ptr_array_unref);
  /* Drops the dialogs; they close with the window, and their requests find
   * the window gone. */
  g_clear_pointer (&self->pin_prompts, g_hash_table_unref);

  g_clear_object (&self->display_store);
  g_clear_object (&self->config);

  g_clear_object (&self->meta_provider);
  g_clear_object (&self->nm_device_registry);

#ifdef HAVE_AVAHI
  g_clear_object (&self->cc_provider);
  g_clear_object (&self->ap_provider);
  g_clear_object (&self->mice_provider);
  g_clear_object (&self->avahi_client);
#endif

  if (self->session)
    xdp_session_close (self->session);
  g_clear_object (&self->session);

  G_OBJECT_CLASS (gnome_nd_window_parent_class)->finalize (obj);
}

static void
gnome_nd_window_dispose (GObject *obj)
{
  NdWindow *self = ND_WINDOW (obj);

  g_clear_object (&self->preferences_dialog);

  /* Do NOT g_object_run_dispose() the shared Avahi client here. dispose() runs
   * before finalize(), and forcing it would free the underlying AvahiClient
   * (and its DBus connection) while the providers' service browsers still
   * reference it — finalize() then frees those browsers and avahi_service_
   * browser_free() dereferences the dangling client (crash on window close).
   * finalize() already tears down in the right order: the providers (and their
   * browsers) first, then the client last. */

  G_OBJECT_CLASS (gnome_nd_window_parent_class)->dispose (obj);
}

static void
gnome_nd_window_class_init (NdWindowClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->constructed = gnome_nd_window_constructed;
  object_class->finalize = gnome_nd_window_finalize;
  object_class->dispose = gnome_nd_window_dispose;

  gtk_widget_class_set_template_from_resource (widget_class,
                                               "/org/gnome/NetworkDisplays/nd-app.ui");
  gtk_widget_class_bind_template_child (widget_class, NdWindow, toast_overlay);
  gtk_widget_class_bind_template_child (widget_class, NdWindow, main_stack);
  gtk_widget_class_bind_template_child (widget_class, NdWindow, find_spinner);
  gtk_widget_class_bind_template_child (widget_class, NdWindow, preferences_page);
  gtk_widget_class_bind_template_child (widget_class, NdWindow, displays_group);
  gtk_widget_class_bind_template_child (widget_class, NdWindow, placeholder_row);
}

/* ------------------------------------------------------------
 * Preferences dialog (protocol toggles) + primary-menu actions
 * ------------------------------------------------------------ */

/* The global protocol priority order was reordered (or reset). Persist it and
 * re-rank every known display by it at once. */
static void
on_global_protocol_order_changed (const gint *order, gsize n_order, gpointer user_data)
{
  NdWindow *self = ND_WINDOW (user_data);

  nd_config_set_protocol_order (self->config, order, n_order);
  window_apply_global_protocol_order_all (self);

  g_debug ("NdWindow: Global protocol order changed (%" G_GSIZE_FORMAT " ranked)", n_order);
}

static void
nd_window_build_preferences (NdWindow *self)
{
  AdwPreferencesPage *page;
  AdwPreferencesGroup *group;
  GtkWidget *order_editor;
  const gint *order;
  gsize n_order = 0;

  self->preferences_dialog = ADW_DIALOG (adw_preferences_dialog_new ());

  page = ADW_PREFERENCES_PAGE (adw_preferences_page_new ());

  /* One "Streaming Protocols" list. Each row is a protocol: its switch turns
   * discovery on or off, and dragging it sets the order protocols are tried
   * (most preferred first). A per-display Preferred Protocol override still wins
   * over the order. */
  group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (group, _("Streaming Protocols"));
  adw_preferences_group_set_description (
    group, _("Drag a protocol, or press Ctrl+Up or Ctrl+Down, to set the order they are tried"));

  order = nd_config_get_protocol_order (self->config, &n_order);
  order_editor = nd_protocol_order_editor_new (nd_window_default_protocol_order,
                                               G_N_ELEMENTS (nd_window_default_protocol_order),
                                               order, n_order,
                                               nd_window_default_protocol_order,
                                               G_N_ELEMENTS (nd_window_default_protocol_order),
                                               on_global_protocol_order_changed,
                                               on_global_protocol_enabled,
                                               on_global_protocol_toggled,
                                               self);
  adw_preferences_group_add (group, order_editor);
  adw_preferences_page_add (page, group);

  adw_preferences_dialog_add (ADW_PREFERENCES_DIALOG (self->preferences_dialog), page);

  /* Held by the window so it can be presented repeatedly. */
  g_object_ref_sink (self->preferences_dialog);
}

static void
on_preferences_action_activated (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  NdWindow *self = ND_WINDOW (user_data);

  if (!self->preferences_dialog)
    nd_window_build_preferences (self);

  adw_dialog_present (self->preferences_dialog, GTK_WIDGET (self));
}

static void
on_about_action_activated (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  NdWindow *self = ND_WINDOW (user_data);
  AdwDialog *about = adw_about_dialog_new ();
  const char *developers[] = {
    "Benjamin Berg",
    "Christian Glombek",
    "The GNOME Network Displays Contributors",
    NULL
  };

  adw_about_dialog_set_application_name (ADW_ABOUT_DIALOG (about), _("GNOME Network Displays"));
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
gnome_nd_window_init (NdWindow *self)
{
  g_autoptr(GError) error = NULL;
  NdPwSink *pulse;

  self->dummy_mode = g_strcmp0 (g_getenv ("NETWORK_DISPLAYS_DUMMY"), "1") == 0;

  g_debug ("NdWindow: Initializing (v%s)", PACKAGE_VERSION);

  self->cancellable = g_cancellable_new ();

  gtk_widget_init_template (GTK_WIDGET (self));

  /* Initialize sink entries hash table */
  self->sink_entries = g_hash_table_new_full (g_str_hash, g_str_equal,
                                              g_free, nd_sink_entry_free);

  /* Remembered per-display settings (resolution, preferred protocol, WoL). */
  self->display_store = nd_display_store_new ();
  self->offline_rows = g_ptr_array_new ();

  /* One open pairing-code dialog per sink. */
  self->pin_prompts = g_hash_table_new_full (g_direct_hash, g_direct_equal,
                                             NULL, g_object_unref);

  /* Persisted protocol toggles (same config.ini the daemon uses). The
   * preferences dialog rows are built from these on first presentation. */
  self->config = nd_config_new ();
  self->cc_enabled = nd_config_get_cc_enabled (self->config);
  self->ap_enabled = nd_config_get_ap_enabled (self->config);
  self->wfd_p2p_enabled = nd_config_get_wfd_p2p_enabled (self->config);
  self->wfd_mice_enabled = nd_config_get_wfd_mice_enabled (self->config);

  /* Create meta provider */
  self->meta_provider = nd_meta_provider_new ();
  g_signal_connect_object (self->meta_provider,
                           "notify::has-providers",
                           (GCallback) on_has_providers_changed,
                           self,
                           G_CONNECT_SWAPPED);

  g_signal_connect_object (self->meta_provider,
                           "sink-added",
                           (GCallback) on_sink_added,
                           self,
                           0);

  g_signal_connect_object (self->meta_provider,
                           "sink-removed",
                           (GCallback) on_sink_removed,
                           self,
                           0);

  /* Create NM device registry (handles WFD P2P and systemd-resolved providers).
   * The registry enables every protocol by default; sync it to the stored
   * configuration before any adapter is seen, so a protocol disabled in the
   * config never has a provider created (and thus never starts discovery). */
  self->nm_device_registry = nd_nm_device_registry_new (self->meta_provider);
  nd_nm_device_registry_set_wfd_p2p_enabled (self->nm_device_registry, self->wfd_p2p_enabled);
  nd_nm_device_registry_set_wfd_mice_enabled (self->nm_device_registry, self->wfd_mice_enabled);
  nd_nm_device_registry_set_cc_enabled (self->nm_device_registry, self->cc_enabled);

  /* Update page when adapter availability changes */
  g_signal_connect_object (self->nm_device_registry,
                           "notify::has-adapters",
                           (GCallback) on_has_providers_changed,
                           self,
                           G_CONNECT_SWAPPED);

  /* Update spinner when P2P discovery state changes */
  g_signal_connect_object (self->nm_device_registry,
                           "notify::wfd-p2p-discovering",
                           (GCallback) on_has_providers_changed,
                           self,
                           G_CONNECT_SWAPPED);

  /* Style the displays group */
  gtk_widget_add_css_class (GTK_WIDGET (self->displays_group), "boxed-list");

  /* Add resolution (size) action */
  GSimpleAction *res_action = g_simple_action_new ("set-resolution", G_VARIANT_TYPE ("(suu)"));
  g_signal_connect (res_action, "activate", G_CALLBACK (on_resolution_action_activated), self);
  g_action_map_add_action (G_ACTION_MAP (self), G_ACTION (res_action));
  g_object_unref (res_action);

  /* Add frame-rate action */
  GSimpleAction *fps_action = g_simple_action_new ("set-framerate", G_VARIANT_TYPE ("(sd)"));
  g_signal_connect (fps_action, "activate", G_CALLBACK (on_framerate_action_activated), self);
  g_action_map_add_action (G_ACTION_MAP (self), G_ACTION (fps_action));
  g_object_unref (fps_action);

  /* Add per-display protocol-selection action */
  GSimpleAction *proto_action = g_simple_action_new ("set-protocol", G_VARIANT_TYPE ("(si)"));
  g_signal_connect (proto_action, "activate", G_CALLBACK (on_protocol_action_activated), self);
  g_action_map_add_action (G_ACTION_MAP (self), G_ACTION (proto_action));
  g_object_unref (proto_action);

  /* Force an undiscovered protocol onto an online display */
  GSimpleAction *force_action = g_simple_action_new ("force-protocol", G_VARIANT_TYPE ("(si)"));
  g_signal_connect (force_action, "activate", G_CALLBACK (on_force_protocol_action_activated), self);
  g_action_map_add_action (G_ACTION_MAP (self), G_ACTION (force_action));
  g_object_unref (force_action);

  /* Primary-menu actions (the preferences dialog itself is built lazily). */
  GSimpleAction *prefs_action = g_simple_action_new ("preferences", NULL);
  g_signal_connect (prefs_action, "activate", G_CALLBACK (on_preferences_action_activated), self);
  g_action_map_add_action (G_ACTION_MAP (self), G_ACTION (prefs_action));
  g_object_unref (prefs_action);

  GSimpleAction *about_action = g_simple_action_new ("about", NULL);
  g_signal_connect (about_action, "activate", G_CALLBACK (on_about_action_activated), self);
  g_action_map_add_action (G_ACTION_MAP (self), G_ACTION (about_action));
  g_object_unref (about_action);

  /* Initialize portal */
  self->portal = xdp_portal_initable_new (&error);
  if (error)
    {
      g_warning ("Failed to create screencast portal: %s", error->message);
      g_clear_object (&self->portal);
    }

  if (self->portal)
    {
      xdp_portal_create_screencast_session (self->portal,
                                            XDP_OUTPUT_MONITOR | XDP_OUTPUT_WINDOW | XDP_OUTPUT_VIRTUAL,
                                            XDP_SCREENCAST_FLAG_NONE,
                                            XDP_CURSOR_MODE_EMBEDDED,
                                            XDP_PERSIST_MODE_NONE,
                                            NULL,
                                            self->cancellable,
                                            nd_screencast_init_cb,
                                            self);
      g_debug ("NdWindow: Creating portal session");
    }

  /* Initialize PulseAudio */
  pulse = nd_pw_sink_new ("GNOME Network Displays", "gnome-network-displays");
  g_async_initable_init_async (G_ASYNC_INITABLE (pulse),
                               G_PRIORITY_LOW,
                               self->cancellable,
                               nd_pw_sink_init_async_cb,
                               self);

  /* Enable discovery */
  g_object_set (self->meta_provider, "discover", TRUE, NULL);

  update_visible_page (self);
}
