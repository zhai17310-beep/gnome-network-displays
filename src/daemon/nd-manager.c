/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <gio/gio.h>
#include <glib-object.h>

#include "gnome-network-displays-config.h"
#include "nd-manager.h"
#include "nd-dbus-manager.h"
#include "nd-dbus-stream.h"
#include "nd-dbus-stream-manager.h"
#include "nd-dbus-systemd.h"
#include "nd-provider.h"
#include "nd-sink.h"
#include "nd-meta-sink.h"
#include "daemon/nd-live-sink.h"
#include "daemon/nd-live-provider.h"
#include "nd-ui-helpers.h"

struct _NdManager
{
  GObject             parent_instance;

  NdProvider         *provider;
  NdLiveProvider     *live_provider;
  NdMetaProvider     *meta_provider;
  NdNMDeviceRegistry *nm_device_registry;
  NdConfig           *config;

#ifdef HAVE_AVAHI
  NdCCProvider      *cc_provider;
  NdWFDMiceProvider *mice_provider;
  NdApProvider      *ap_provider;
#endif

  gboolean                             wfd_p2p_enabled;
  gboolean                             wfd_mice_enabled;
  gboolean                             cc_enabled;
  gboolean                             ap_enabled;
  gboolean                             discovering; /* Some client requests discovery. */
  GHashTable                          *discovery_requests; /* client unique name → name watch id */
  guint                                pending_starts;

  GDBusConnection                     *bus;
  GDBusObjectManagerServer            *object_manager;
  NdDBusStreamManager                 *stream_manager_proxy;
  NdDBusManager                       *manager_proxy;
  NdDBusOrgFreedesktopSystemd1Manager *systemd_proxy;
  guint                                systemd_name_watch_id;
  guint                                bus_name_owner_id;
};

enum {
  PROP_PROVIDER = 1,
  PROP_LAST,
};

G_DEFINE_TYPE (NdManager, nd_manager, G_TYPE_OBJECT)

static void nd_manager_resync_displays (NdManager *manager);

static GParamSpec * props[PROP_LAST] = { NULL, };

/* Clients may request discovery while another client is casting. Only the
 * radio owner can enforce the inhibition across pending starts and all units.
 * An unavailable inventory is unknown, never evidence that no stream exists. */
static void
nd_manager_update_discovery (NdManager *manager)
{
  gboolean discover = manager->discovering && manager->wfd_p2p_enabled &&
                      manager->pending_starts == 0 && manager->live_provider &&
                      nd_live_provider_is_ready (manager->live_provider) &&
                      !nd_live_provider_is_busy (manager->live_provider);

  /* Meta-provider insertion synchronizes its discover value onto new radio
   * providers. Keep it effective too, or hotplug could briefly start a scan. */
  if (manager->meta_provider)
    g_object_set (manager->meta_provider, "discover", discover, NULL);
  if (manager->nm_device_registry)
    nd_nm_device_registry_set_wfd_p2p_discover (manager->nm_device_registry, discover);

  /* What the clients show as searching: requested, and something looks for
   * displays: Wi-Fi P2P, or a protocol that browses all the time. */
  gboolean searching = manager->discovering &&
                       (discover || manager->cc_enabled || manager->ap_enabled ||
                        manager->wfd_mice_enabled);

  if (manager->manager_proxy &&
      nd_dbus_manager_get_discovering (manager->manager_proxy) != searching)
    nd_dbus_manager_set_discovering (manager->manager_proxy, searching);
}

static void
live_provider_state_changed (GObject *object, GParamSpec *pspec, NdManager *manager)
{
  nd_manager_update_discovery (manager);
}

/* Find the NdSink corresponding to a given UUID in the current provider */
static NdSink *
nd_manager_find_sink_by_uuid (NdManager   *manager,
                              const gchar *uuid)
{
  g_autoptr(GList) list = NULL;

  if (!manager->provider || !uuid || !*uuid)
    return NULL;

  list = nd_provider_get_sinks (manager->provider);

  for (GList *item = list; item != NULL; item = item->next)
    {
      g_autofree gchar *sink_uuid = NULL;
      g_object_get (ND_SINK (item->data), "uuid", &sink_uuid, NULL);

      if (sink_uuid && g_strcmp0 (sink_uuid, uuid) == 0)
        return ND_SINK (item->data);
    }

  return NULL;
}


/* ---------------------------------------------------------------------- */
/* StartStream / StopStream handlers                                      */
/* ---------------------------------------------------------------------- */
static gboolean
handle_start_stream_cb (NdDBusManager         *manager_proxy,
                        GDBusMethodInvocation *invocation,
                        const gchar           *sink_uuid,
                        guint                  width,
                        guint                  height,
                        gdouble                frequency,
                        gpointer               user_data)
{
  NdManager *manager = ND_MANAGER (user_data);

  g_debug ("NdManager: StartStream uuid=%s res=%ux%u@%.0f",
           sink_uuid, width, height, frequency);

  NdSink *sink = nd_manager_find_sink_by_uuid (manager, sink_uuid);
  if (!sink)
    {
      g_warning ("NdManager: StartStream called for unknown sink %s", sink_uuid);
      g_dbus_method_invocation_return_error_literal (invocation, G_IO_ERROR,
                                                     G_IO_ERROR_NOT_FOUND,
                                                     "Unknown display");
      return TRUE;
    }

  if (!manager->systemd_proxy)
    {
      g_warning ("NdManager: StartStream called but no systemd proxy");
      g_dbus_method_invocation_return_error_literal (invocation, G_IO_ERROR,
                                                     G_IO_ERROR_NOT_INITIALIZED,
                                                     "The service manager is unavailable");
      return TRUE;
    }

  if (!manager->live_provider)
    {
      g_dbus_method_invocation_return_error_literal (invocation, G_IO_ERROR,
                                                     G_IO_ERROR_NOT_INITIALIZED,
                                                     "Stream inventory is unavailable");
      return TRUE;
    }

  /* Do not start a second stream to a display that is streaming. The display
   * owns its live sinks, including ones found again after a daemon restart
   * (their own uuid is not the display's); a stopping unit is no longer
   * listed, and may overlap the new one. */
  g_autoptr(GList) active = nd_provider_get_sinks (ND_PROVIDER (manager->live_provider));
  for (GList *l = active; l; l = l->next)
    {
      gboolean same_display;

      if (ND_IS_META_SINK (sink))
        same_display = nd_meta_sink_has_sink (ND_META_SINK (sink), l->data);
      else
        {
          g_autofree gchar *uuid = NULL;
          g_object_get (l->data, "uuid", &uuid, NULL);
          same_display = g_strcmp0 (uuid, sink_uuid) == 0;
        }

      if (same_display && !nd_live_sink_is_unit_terminal (ND_LIVE_SINK (l->data)))
        {
          g_dbus_method_invocation_return_error_literal (invocation, G_IO_ERROR,
                                                         G_IO_ERROR_BUSY,
                                                         "A stream for this display is still active");
          return TRUE;
        }
    }

  /* Reserve before wrapper construction/addition: replacing a terminal error
   * row must not briefly restart discovery between removal and addition. */
  manager->pending_starts++;
  nd_manager_update_discovery (manager);

  /* Create a live sink that wraps this sink for streaming */
  NdLiveSink *live_sink = nd_live_sink_new_for_sink (sink, manager->systemd_proxy,
                                                     width, height, frequency);
  if (!live_sink)
    {
      manager->pending_starts--;
      nd_manager_update_discovery (manager);
      g_warning ("NdManager: Failed to create live sink for %s", sink_uuid);
      g_dbus_method_invocation_return_error_literal (invocation, G_IO_ERROR,
                                                     G_IO_ERROR_HOST_UNREACHABLE,
                                                     "The display cannot be reached");
      return TRUE;
    }

  const gchar *unit_name = nd_live_sink_get_unit_name (live_sink);
  const gchar *stream_path = nd_live_sink_get_stream_path (live_sink);

  g_debug ("NdManager: Starting stream for %s, unit=%s, path=%s",
           sink_uuid, unit_name, stream_path);

  /* Add the live sink to the live provider so it's visible in the meta
   * provider; never start a unit the provider would not track. */
  if (!nd_live_provider_add_sink (manager->live_provider, live_sink))
    {
      manager->pending_starts--;
      nd_manager_update_discovery (manager);
      g_object_unref (live_sink);
      g_dbus_method_invocation_return_error_literal (invocation, G_IO_ERROR,
                                                     G_IO_ERROR_BUSY,
                                                     "A stream for this display is still active");
      return TRUE;
    }

  /* Start the stream (this kicks off the transient unit).
   * nd_sink_start_stream() returns a new reference on the streaming
   * sink; the live provider already holds ours, so drop it. */
  g_autoptr(NdSink) stream_sink = nd_sink_start_stream (ND_SINK (live_sink));

  manager->pending_starts--;
  nd_manager_update_discovery (manager);

  /* Complete the D-Bus call with the unit name */
  nd_dbus_manager_complete_start_stream (manager_proxy, invocation, unit_name);

  g_object_unref (live_sink);

  return TRUE;
}

/* Find the NdLiveSink that owns @stream_unit_name in the live provider */
static NdLiveSink *
find_live_sink_by_unit_name (NdManager   *manager,
                             const gchar *stream_unit_name)
{
  if (!manager->live_provider)
    return NULL;

  g_autoptr(GList) sinks = nd_provider_get_sinks (ND_PROVIDER (manager->live_provider));

  for (GList *l = sinks; l != NULL; l = l->next)
    {
      NdLiveSink *sink = ND_LIVE_SINK (l->data);
      const gchar *unit_name = nd_live_sink_get_unit_name (sink);

      if (g_strcmp0 (unit_name, stream_unit_name) == 0)
        return sink;
    }

  return NULL;
}


static gboolean
handle_stop_stream_cb (NdDBusManager         *manager_proxy,
                       GDBusMethodInvocation *invocation,
                       const gchar           *stream_unit_name,
                       gpointer               user_data)
{
  NdManager *manager = ND_MANAGER (user_data);

  if (!stream_unit_name || !*stream_unit_name)
    {
      g_dbus_method_invocation_return_error_literal (
        invocation,
        G_IO_ERROR,
        G_IO_ERROR_FAILED,
        "Invalid stream unit name");
      return TRUE;
    }

  g_debug ("NdManager: StopStream unit %s", stream_unit_name);

  NdLiveSink *live_sink = find_live_sink_by_unit_name (manager, stream_unit_name);

  if (live_sink)
    {
      nd_sink_stop_stream (ND_SINK (live_sink));
      /* The display stops showing the stream now, but discovery stays
       * inhibited until systemd confirms termination: a StopUnit reply only
       * acknowledges its job. */
      nd_live_provider_retire_sink (manager->live_provider, live_sink);
    }
  else
    g_debug ("NdManager: StopStream unit %s → no matching live sink found",
             stream_unit_name);

  nd_dbus_manager_complete_stop_stream (manager_proxy, invocation);
  return TRUE;
}


/* ---------------------------------------------------------------------- */
/* SetStreamResolution handler                                            */
/* ---------------------------------------------------------------------- */

typedef struct
{
  NdDBusManager         *manager_proxy;  /* owned */
  GDBusMethodInvocation *invocation;     /* owned by GDBus until completed */
  guint                  width;
  guint                  height;
  gdouble                frequency;
} SetResolutionContext;

static void
set_resolution_context_free (SetResolutionContext *ctx)
{
  g_clear_object (&ctx->manager_proxy);
  g_free (ctx);
}

static void
on_set_stream_resolution_finished (GObject      *source_object,
                                   GAsyncResult *res,
                                   gpointer      user_data)
{
  SetResolutionContext *ctx = user_data;

  g_autoptr(GError) error = NULL;
  gboolean success = FALSE;

  if (!nd_dbus_stream_call_set_resolution_finish (ND_DBUS_STREAM (source_object),
                                                  &success,
                                                  res,
                                                  &error))
    {
      g_warning ("NdManager: SetStreamResolution call failed: %s", error->message);
      success = FALSE;
    }

  nd_dbus_manager_complete_set_stream_resolution (ctx->manager_proxy, ctx->invocation, success);

  /* Release the stream proxy we kept alive for this async call */
  g_object_unref (source_object);
  set_resolution_context_free (ctx);
}

static void
on_stream_proxy_ready (GObject      *source_object,
                       GAsyncResult *res,
                       gpointer      user_data)
{
  SetResolutionContext *ctx = user_data;

  g_autoptr(GError) error = NULL;

  NdDBusStream *stream_proxy = nd_dbus_stream_proxy_new_finish (res, &error);

  if (!stream_proxy)
    {
      g_warning ("NdManager: Failed to create stream proxy: %s",
                 error ? error->message : "unknown");
      nd_dbus_manager_complete_set_stream_resolution (ctx->manager_proxy,
                                                      ctx->invocation,
                                                      FALSE);
      set_resolution_context_free (ctx);
      return;
    }

  nd_dbus_stream_call_set_resolution (
    stream_proxy,
    ctx->width,
    ctx->height,
    ctx->frequency,
    NULL,
    on_set_stream_resolution_finished,
    ctx);
}

static gboolean
handle_set_stream_resolution_cb (NdDBusManager         *manager_proxy,
                                 GDBusMethodInvocation *invocation,
                                 const gchar           *stream_unit_name,
                                 guint                  width,
                                 guint                  height,
                                 gdouble                frequency,
                                 gpointer               user_data)
{
  NdManager *manager = ND_MANAGER (user_data);

  if (!stream_unit_name || !*stream_unit_name)
    {
      g_warning ("NdManager: SetStreamResolution called with empty stream_unit_name");
      nd_dbus_manager_complete_set_stream_resolution (manager_proxy, invocation, FALSE);
      return TRUE;
    }

  g_debug ("NdManager: SetStreamResolution unit=%s %ux%u@%.2f",
           stream_unit_name, width, height, frequency);

  NdLiveSink *live_sink = find_live_sink_by_unit_name (manager, stream_unit_name);

  if (!live_sink)
    {
      g_warning ("NdManager: SetStreamResolution - no live sink for unit %s", stream_unit_name);
      nd_dbus_manager_complete_set_stream_resolution (manager_proxy, invocation, FALSE);
      return TRUE;
    }

  const gchar *stream_path = nd_live_sink_get_stream_path (live_sink);
  if (!stream_path || !*stream_path)
    {
      g_warning ("NdManager: SetStreamResolution - no stream path for unit %s", stream_unit_name);
      nd_dbus_manager_complete_set_stream_resolution (manager_proxy, invocation, FALSE);
      return TRUE;
    }

  /* Derive the stream's D-Bus bus name from the stream path.
   * stream_path is like "/org/gnome/NetworkDisplays/stream_XXXXXXXX"
   * bus_name should be "org.gnome.NetworkDisplays.stream_XXXXXXXX"
   */
  const gchar *stream_suffix = strrchr (stream_path, '/');
  if (!stream_suffix || !stream_suffix[1])
    {
      g_warning ("NdManager: SetStreamResolution - invalid stream path %s", stream_path);
      nd_dbus_manager_complete_set_stream_resolution (manager_proxy, invocation, FALSE);
      return TRUE;
    }
  stream_suffix++; /* skip the '/' */
  g_autofree gchar *stream_bus_name = g_strdup_printf ("org.gnome.NetworkDisplays.%s", stream_suffix);

  g_debug ("NdManager: Connecting to stream bus_name=%s path=%s", stream_bus_name, stream_path);

  /* Create the stream proxy asynchronously so a slow or dying stream
   * process can't stall the daemon main loop, then call SetResolution
   * from the ready callback. */
  SetResolutionContext *ctx = g_new0 (SetResolutionContext, 1);
  ctx->manager_proxy = g_object_ref (manager_proxy);
  ctx->invocation = invocation;
  ctx->width = width;
  ctx->height = height;
  ctx->frequency = frequency;

  nd_dbus_stream_proxy_new (
    manager->bus,
    G_DBUS_PROXY_FLAGS_NONE,
    stream_bus_name,
    stream_path,
    NULL,
    on_stream_proxy_ready,
    ctx);

  return TRUE;
}

#ifdef HAVE_AVAHI
static void nd_manager_drop_forced_sinks (NdManager  *manager,
                                          NdMetaSink *meta_sink);
#endif

/* Pin (or clear) the preferred protocol for a display reachable by several. */
static gboolean
handle_set_display_protocol_cb (NdDBusManager         *manager_proxy,
                                GDBusMethodInvocation *invocation,
                                const gchar           *sink_uuid,
                                gint                   protocol,
                                gpointer               user_data)
{
  NdManager *manager = ND_MANAGER (user_data);
  NdSink *sink = nd_manager_find_sink_by_uuid (manager, sink_uuid);

  if (sink && ND_IS_META_SINK (sink))
    {
      nd_meta_sink_set_preferred_protocol (ND_META_SINK (sink), protocol);
#ifdef HAVE_AVAHI
      /* Automatic (-1) is a full unforce: also drop any protocol that was only
       * present because it had been forced, so it stops being offered. */
      if (protocol < 0)
        nd_manager_drop_forced_sinks (manager, ND_META_SINK (sink));
#endif
      /* preferred-protocol changed even if the selected sink did not. */
      nd_manager_resync_displays (manager);
      g_debug ("NdManager: SetDisplayProtocol %s -> %d", sink_uuid, protocol);
      nd_dbus_manager_complete_set_display_protocol (manager_proxy, invocation, TRUE);
    }
  else
    {
      g_warning ("NdManager: SetDisplayProtocol - no meta sink for %s", sink_uuid ? sink_uuid : "(null)");
      nd_dbus_manager_complete_set_display_protocol (manager_proxy, invocation, FALSE);
    }
  return TRUE;
}

/* The display's infrastructure IP: scan all child sinks, not just the
 * highest-priority one (a Wi-Fi Direct P2P child has no routable IP). */
static gchar *
nd_manager_sink_get_ip (NdSink *sink)
{
  g_autoptr(GPtrArray) child_sinks = NULL;

  if (!ND_IS_META_SINK (sink))
    return NULL;

  g_object_get (sink, "sinks", &child_sinks, NULL);
  for (guint k = 0; child_sinks && k < child_sinks->len; k++)
    {
      NdSink *child = g_ptr_array_index (child_sinks, k);
      gchar *ip = NULL;

      if (!g_object_class_find_property (G_OBJECT_GET_CLASS (child), "ip"))
        continue;
      g_object_get (child, "ip", &ip, NULL);
      if (ip && *ip)
        return ip;
      g_clear_pointer (&ip, g_free);
    }

  return NULL;
}

/* First child of @meta_sink speaking @protocol that is still marked unproven
 * (borrowed), or NULL. Matching on the unproven flag skips the live sink,
 * which shares the streamed protocol. */
static NdSink *
meta_sink_find_unproven_child (NdMetaSink *meta_sink, gint protocol)
{
  g_autoptr(GPtrArray) children = NULL;

  g_object_get (meta_sink, "sinks", &children, NULL);
  for (guint i = 0; children && i < children->len; i++)
    {
      NdSink *child = g_ptr_array_index (children, i);
      NdSinkProtocol p = 0;

      if (!g_object_get_data (G_OBJECT (child), ND_SINK_UNPROVEN_KEY))
        continue;
      g_object_get (child, "protocol", &p, NULL);
      if ((gint) p == protocol)
        return child;
    }

  return NULL;
}

#ifdef HAVE_AVAHI
/* Dispatch to the provider able to host a manual sink for @protocol (weak
 * refs stored by nd_manager_set_avahi_providers). */
static NdSink *
nd_manager_add_manual_sink (NdManager   *manager,
                            gint         protocol,
                            const gchar *name,
                            const gchar *ip)
{
  switch (protocol)
    {
    case ND_SINK_PROTOCOL_WFD_MICE:
      if (manager->mice_provider)
        return nd_wfd_mice_provider_add_manual_sink (manager->mice_provider, name, ip);
      break;

    case ND_SINK_PROTOCOL_CC:
      if (manager->cc_provider)
        return nd_cc_provider_add_manual_sink (manager->cc_provider, name, ip);
      break;

    case ND_SINK_PROTOCOL_AIRPLAY:
      if (manager->ap_provider)
        return nd_ap_provider_add_manual_sink (manager->ap_provider, name, ip);
      break;

    default:
      break;
    }
  return NULL;
}

static gboolean
nd_manager_remove_manual_sink (NdManager *manager,
                               gint       protocol,
                               NdSink    *sink)
{
  switch (protocol)
    {
    case ND_SINK_PROTOCOL_WFD_MICE:
      if (manager->mice_provider)
        return nd_wfd_mice_provider_remove_manual_sink (manager->mice_provider, sink);
      break;

    case ND_SINK_PROTOCOL_CC:
      if (manager->cc_provider)
        return nd_cc_provider_remove_manual_sink (manager->cc_provider, sink);
      break;

    case ND_SINK_PROTOCOL_AIRPLAY:
      if (manager->ap_provider)
        return nd_ap_provider_remove_manual_sink (manager->ap_provider, sink);
      break;

    default:
      break;
    }
  return FALSE;
}

/* Drop every forced (manual, unproven) sink of @meta_sink — the "Automatic"
 * unforce. A proven manual sink (its UNPROVEN flag already cleared) is a real
 * ability now and is kept. Iterates a snapshot copy, since removal mutates the
 * meta sink's own list. */
static void
nd_manager_drop_forced_sinks (NdManager *manager, NdMetaSink *meta_sink)
{
  g_autoptr(GPtrArray) children = NULL;
  g_autoptr(GPtrArray) forced = NULL;

  /* The "sinks" getter hands back a ref to the meta sink's LIVE array, and
   * removing mutates it — so snapshot the forced children (holding a ref on
   * each) before removing, or the shift-down would skip a sibling. */
  g_object_get (meta_sink, "sinks", &children, NULL);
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
      nd_manager_remove_manual_sink (manager, (gint) proto, child);
    }
}

/* TRUE when @protocol's toggle is on: a disabled protocol must not accept
 * forced sinks (the provider weak refs outlive the disable, which only stops
 * browsing and detaches the provider from the meta provider). */
static gboolean
nd_manager_protocol_enabled (NdManager *manager, gint protocol)
{
  switch (protocol)
    {
    case ND_SINK_PROTOCOL_WFD_MICE:
      return manager->wfd_mice_enabled;

    case ND_SINK_PROTOCOL_CC:
      return manager->cc_enabled;

    case ND_SINK_PROTOCOL_AIRPLAY:
      return manager->ap_enabled;

    default:
      return FALSE;
    }
}
#endif

#ifdef HAVE_AVAHI
/* A manual sink for @protocol at @sink's known address; NULL if there is none
 * or the protocol is turned off. */
static NdSink *
nd_manager_inject_protocol (NdManager *manager, NdSink *sink, gint protocol)
{
  g_autofree gchar *name = NULL;
  g_autofree gchar *ip = NULL;

  g_object_get (sink, "display-name", &name, NULL);
  ip = nd_manager_sink_get_ip (sink);

  if (!name || !*name || !ip || !nd_manager_protocol_enabled (manager, protocol))
    return NULL;
  return nd_manager_add_manual_sink (manager, protocol, name, ip);
}
#endif

/* Inject a manual, unproven sink so a client can stream to a display over a
 * protocol mDNS discovery has not (yet) confirmed. The protocol is published
 * in protocols-unproven until a stream over it reaches STREAMING. */
static gboolean
handle_force_display_protocol_cb (NdDBusManager         *manager_proxy,
                                  GDBusMethodInvocation *invocation,
                                  const gchar           *sink_uuid,
                                  gint                   protocol,
                                  gpointer               user_data)
{
  NdManager *manager = ND_MANAGER (user_data);
  NdSink *sink = nd_manager_find_sink_by_uuid (manager, sink_uuid);
  gboolean success = FALSE;

  if (sink && ND_IS_META_SINK (sink))
    {
#ifdef HAVE_AVAHI
      if (nd_manager_inject_protocol (manager, sink, protocol))
        {
          nd_meta_sink_set_preferred_protocol (ND_META_SINK (sink), protocol);
          nd_manager_resync_displays (manager);
          g_debug ("NdManager: ForceDisplayProtocol %s -> %d", sink_uuid, protocol);
          success = TRUE;
        }
#endif
      if (!success)
        g_warning ("NdManager: ForceDisplayProtocol - could not inject protocol %d for %s",
                   protocol, sink_uuid);
    }
  else
    g_warning ("NdManager: ForceDisplayProtocol - no meta sink for %s",
               sink_uuid ? sink_uuid : "(null)");

  nd_dbus_manager_complete_force_display_protocol (manager_proxy, invocation, success);
  return TRUE;
}

/* Re-add a protocol the client remembers as proven for this display: a manual
 * sink that is not marked unproven, with the preference left alone. */
static gboolean
handle_restore_display_protocol_cb (NdDBusManager         *manager_proxy,
                                    GDBusMethodInvocation *invocation,
                                    const gchar           *sink_uuid,
                                    gint                   protocol,
                                    gpointer               user_data)
{
  NdManager *manager = ND_MANAGER (user_data);
  NdSink *sink = nd_manager_find_sink_by_uuid (manager, sink_uuid);
  gboolean success = FALSE;

  if (sink && ND_IS_META_SINK (sink))
    {
#ifdef HAVE_AVAHI
      NdSink *added = nd_manager_inject_protocol (manager, sink, protocol);

      if (added)
        {
          g_object_set_data (G_OBJECT (added), ND_SINK_UNPROVEN_KEY, NULL);
          nd_manager_resync_displays (manager);
          g_debug ("NdManager: RestoreDisplayProtocol %s -> %d", sink_uuid, protocol);
          success = TRUE;
        }
#endif
    }

  nd_dbus_manager_complete_restore_display_protocol (manager_proxy, invocation, success);
  return TRUE;
}

/* A live sink's stream is asking for a first-time pairing code; surface it to
 * the client as a Manager signal keyed by the stream's unit name. Connected to
 * each live sink in sink_added_cb. */
static void
sink_pin_required_cb (NdLiveSink *live_sink,
                      NdManager  *manager)
{
  const gchar *unit_name = nd_live_sink_get_unit_name (live_sink);

  g_debug ("NdManager: relaying pairing prompt for unit %s to the client",
           unit_name ? unit_name : "(null)");

  if (manager->manager_proxy && unit_name)
    nd_dbus_manager_emit_pin_required (manager->manager_proxy, unit_name);
}

/* Forward a pairing code the client supplied down to the streaming sink. */
static gboolean
handle_provide_pin_cb (NdDBusManager         *manager_proxy,
                       GDBusMethodInvocation *invocation,
                       const gchar           *stream_unit_name,
                       const gchar           *pin,
                       gpointer               user_data)
{
  NdManager *manager = ND_MANAGER (user_data);
  NdLiveSink *live_sink = find_live_sink_by_unit_name (manager, stream_unit_name);

  if (live_sink)
    {
      g_debug ("NdManager: ProvidePin for unit %s",
               stream_unit_name ? stream_unit_name : "(null)");
      nd_live_sink_provide_pin (live_sink, pin);
    }
  else
    g_warning ("NdManager: ProvidePin - no live sink for unit %s",
               stream_unit_name ? stream_unit_name : "(null)");

  nd_dbus_manager_complete_provide_pin (manager_proxy, invocation);
  return TRUE;
}

/* The live provider surfaces the raw NdLiveSink at birth (before it is merged
 * into a display's meta-sink), so connect the pairing-prompt relay here rather
 * than on the meta provider — which delivers merged live sinks as a
 * sink-added(NULL) that never reaches find_live_sink(). */

/* Re-publish the Displays table when a live sink's awaiting-pin flips, so the
 * per-display awaiting-pin field appears (prompt raised) and clears (paired)
 * for a client that connected after the one-shot PinRequired signal. */
static void
sink_awaiting_pin_notify_cb (GObject    *object,
                             GParamSpec *pspec,
                             NdManager  *manager)
{
  nd_manager_resync_displays (manager);
}

static void
live_sink_added_cb (NdProvider *provider,
                    NdSink     *sink,
                    NdManager  *manager)
{
  if (!sink || !ND_IS_LIVE_SINK (sink))
    return;

  nd_manager_update_discovery (manager);

  /* A re-announced sink must not get a second handler (double prompt). */
  if (g_signal_handler_find (sink,
                             G_SIGNAL_MATCH_FUNC | G_SIGNAL_MATCH_DATA,
                             0, 0, NULL,
                             G_CALLBACK (sink_pin_required_cb), manager) != 0)
    return;

  /* connect_object so the handler is torn down if the manager goes first,
   * independent of provider/sink finalize ordering. */
  g_signal_connect_object (sink, "pin-required",
                           G_CALLBACK (sink_pin_required_cb), manager, 0);
  g_signal_connect_object (sink, "notify::awaiting-pin",
                           G_CALLBACK (sink_awaiting_pin_notify_cb), manager, 0);
}

static void
live_sink_removed_cb (NdProvider *provider,
                      NdSink     *sink,
                      NdManager  *manager)
{
  nd_manager_update_discovery (manager);
  if (sink && ND_IS_LIVE_SINK (sink))
    {
      g_signal_handlers_disconnect_by_func (sink,
                                            G_CALLBACK (sink_pin_required_cb),
                                            manager);
      g_signal_handlers_disconnect_by_func (sink,
                                            G_CALLBACK (sink_awaiting_pin_notify_cb),
                                            manager);
    }
}


/* ---------------------------------------------------------------------- */
/* Resync logic                                                            */
/* ---------------------------------------------------------------------- */

/**
 * find_live_sink:
 * @sink: A sink, which may be an NdMetaSink or NdLiveSink
 *
 * If @sink is an NdLiveSink, returns it directly.
 * If @sink is an NdMetaSink, searches its constituent sinks for an NdLiveSink.
 *
 * Returns: (transfer none) (nullable): The NdLiveSink, or NULL if not found.
 */
static NdLiveSink *
find_live_sink (NdSink *sink)
{
  if (ND_IS_LIVE_SINK (sink))
    return ND_LIVE_SINK (sink);

  if (ND_IS_META_SINK (sink))
    {
      g_autoptr(GPtrArray) sinks = NULL;
      g_object_get (sink, "sinks", &sinks, NULL);

      if (sinks)
        {
          for (guint i = 0; i < sinks->len; i++)
            {
              NdSink *inner = g_ptr_array_index (sinks, i);
              if (ND_IS_LIVE_SINK (inner))
                return ND_LIVE_SINK (inner);
            }
        }
    }

  return NULL;
}

/* Serialize a string-object list model (e.g. the sinks' missing-codec
 * GtkStringList) into an "as" variant; NULL when the model is empty. */
static GVariant *
string_list_model_to_variant (GListModel *model)
{
  GVariantBuilder builder;
  guint n;

  if (!model)
    return NULL;

  n = g_list_model_get_n_items (model);
  if (n == 0)
    return NULL;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("as"));
  for (guint i = 0; i < n; i++)
    {
      g_autoptr(GObject) item = g_list_model_get_item (model, i);
      g_autofree gchar *str = NULL;

      g_object_get (item, "string", &str, NULL);
      g_variant_builder_add (&builder, "s", str ? str : "");
    }

  return g_variant_builder_end (&builder);
}

static void
nd_manager_update_displays_property (NdManager *manager)
{
  if (!manager->manager_proxy)
    return;

  GVariantBuilder displays_builder;
  g_variant_builder_init (&displays_builder, G_VARIANT_TYPE ("aa{sv}"));

  g_autoptr(GList) sinks = nd_provider_get_sinks (manager->provider);
  for (GList *l = sinks; l != NULL; l = l->next)
    {
      NdSink *sink = ND_SINK (l->data);
      g_autofree gchar *uuid = NULL;
      g_autofree gchar *display_name = NULL;
      g_autofree gchar *missing_firewall_zone = NULL;
      g_autoptr(GListModel) missing_video = NULL;
      g_autoptr(GListModel) missing_audio = NULL;
      g_autoptr(GListModel) missing_muxer = NULL;
      NdSinkState state = ND_SINK_STATE_DISCONNECTED;
      guint priority = 0;
      guint protocol = 0;

      /* All of these are declared on the NdSink interface */
      g_object_get (sink,
                    "uuid", &uuid,
                    "display-name", &display_name,
                    "state", &state,
                    "priority", &priority,
                    "protocol", &protocol,
                    "missing-video-codec", &missing_video,
                    "missing-audio-codec", &missing_audio,
                    "missing-muxer-codec", &missing_muxer,
                    "missing-firewall-zone", &missing_firewall_zone,
                    NULL);

      g_debug ("NdManager: building display entry for '%s' (%s): state=%d, priority=%u",
               display_name ? display_name : "(null)",
               G_OBJECT_TYPE_NAME (sink), state, priority);

      if (!uuid || !*uuid)
        continue;

      GVariantBuilder dict_builder;
      g_variant_builder_init (&dict_builder, G_VARIANT_TYPE ("a{sv}"));

      g_variant_builder_add (&dict_builder, "{sv}", "uuid",
                             g_variant_new_string (uuid));
      g_variant_builder_add (&dict_builder, "{sv}", "display-name",
                             g_variant_new_string (display_name ? display_name : ""));
      g_variant_builder_add (&dict_builder, "{sv}", "priority",
                             g_variant_new_uint32 (priority));
      g_variant_builder_add (&dict_builder, "{sv}", "state",
                             g_variant_new_uint32 ((guint32) state));
      g_variant_builder_add (&dict_builder, "{sv}", "protocol",
                             g_variant_new_uint32 (protocol));

      /* Semantic fields so clients (extension, third parties) don't have
       * to mirror the sink state machine or the label tables. */
      g_variant_builder_add (&dict_builder, "{sv}", "state-name",
                             g_variant_new_string (nd_pretty_state_name (state)));
      g_variant_builder_add (&dict_builder, "{sv}", "protocol-name",
                             g_variant_new_string (nd_pretty_protocol_name (protocol)));
      g_variant_builder_add (&dict_builder, "{sv}", "streaming",
                             g_variant_new_boolean ((state & ND_SINK_STATE_STREAMING) != 0));
      g_variant_builder_add (&dict_builder, "{sv}", "connecting",
                             g_variant_new_boolean (state != ND_SINK_STATE_DISCONNECTED &&
                                                    !(state & (ND_SINK_STATE_STREAMING |
                                                               ND_SINK_STATE_ERROR))));

      /* Diagnostics so clients can tell the user WHY a sink errored */
      GVariant *missing_video_v = string_list_model_to_variant (missing_video);
      if (missing_video_v)
        g_variant_builder_add (&dict_builder, "{sv}", "missing-video-codecs",
                               missing_video_v);

      GVariant *missing_audio_v = string_list_model_to_variant (missing_audio);
      if (missing_audio_v)
        g_variant_builder_add (&dict_builder, "{sv}", "missing-audio-codecs",
                               missing_audio_v);

      GVariant *missing_muxer_v = string_list_model_to_variant (missing_muxer);
      if (missing_muxer_v)
        g_variant_builder_add (&dict_builder, "{sv}", "missing-muxer-codecs",
                               missing_muxer_v);

      if (missing_firewall_zone && *missing_firewall_zone)
        g_variant_builder_add (&dict_builder, "{sv}", "missing-firewall-zone",
                               g_variant_new_string (missing_firewall_zone));

      /* Expose the protocols this display is reachable by (so a client can offer
       * a choice) and the currently-pinned preference, plus the address (so a
       * client can learn the MAC for Wake-on-LAN). */
      if (ND_IS_META_SINK (sink))
        {
          g_autoptr(GPtrArray) child_sinks = NULL;
          NdSink *current = nd_meta_sink_get_sink (ND_META_SINK (sink));

          g_object_get (sink, "sinks", &child_sinks, NULL);
          if (child_sinks && child_sinks->len > 1)
            {
              GVariantBuilder pb, ub;
              guint n_unproven = 0;

              g_variant_builder_init (&pb, G_VARIANT_TYPE ("ai"));
              g_variant_builder_init (&ub, G_VARIANT_TYPE ("ai"));

              /* One entry per PROTOCOL, not per child sink. The same display seen
               * on two local interfaces yields two children with the same
               * protocol, which would otherwise be published (and then listed,
               * and recorded as an ability) twice over. */
              {
                g_autoptr(GArray) seen_avail = g_array_new (FALSE, FALSE, sizeof (gint));
                g_autoptr(GArray) seen_unproven = g_array_new (FALSE, FALSE, sizeof (gint));

                for (guint k = 0; k < child_sinks->len; k++)
                  {
                    NdSink *child = g_ptr_array_index (child_sinks, k);
                    NdSinkProtocol p = 0;
                    GArray *seen;
                    gboolean known = FALSE;
                    gint pi;

                    /* The live sink mirrors the streamed child's protocol; listing
                     * it would duplicate the entry (and leak a forced-but-unproven
                     * protocol into the available list mid-connect). */
                    if (ND_IS_LIVE_SINK (child))
                      continue;

                    g_object_get (child, "protocol", &p, NULL);
                    pi = (gint) p;

                    /* Forced-but-unproven sinks are published separately so
                     * clients do not record them as abilities. */
                    seen = g_object_get_data (G_OBJECT (child), ND_SINK_UNPROVEN_KEY) ?
                           seen_unproven : seen_avail;

                    for (guint m = 0; m < seen->len && !known; m++)
                      known = (g_array_index (seen, gint, m) == pi);
                    if (known)
                      continue;
                    g_array_append_val (seen, pi);

                    if (seen == seen_unproven)
                      {
                        g_variant_builder_add (&ub, "i", pi);
                        n_unproven++;
                      }
                    else
                      g_variant_builder_add (&pb, "i", pi);
                  }
              }
              g_variant_builder_add (&dict_builder, "{sv}", "protocols-available",
                                     g_variant_builder_end (&pb));
              if (n_unproven > 0)
                g_variant_builder_add (&dict_builder, "{sv}", "protocols-unproven",
                                       g_variant_builder_end (&ub));
              else
                g_variant_builder_clear (&ub);
              g_variant_builder_add (&dict_builder, "{sv}", "preferred-protocol",
                                     g_variant_new_int32 (nd_meta_sink_get_preferred_protocol (ND_META_SINK (sink))));
            }

          /* The address for Wake-on-LAN / identity: scan all child sinks, not
           * just the highest-priority one. A Wi-Fi Direct P2P child has no
           * routable IP (and its P2P interface MAC is not the WoL-usable one),
           * so prefer any child that exposes an infrastructure IP. */
          {
            g_autofree gchar *ip = nd_manager_sink_get_ip (sink);

            if (ip && *ip)
              g_variant_builder_add (&dict_builder, "{sv}", "ip", g_variant_new_string (ip));
          }

          /* The display's identity tokens (its "matches"), so the client can
           * tell it apart from a different device that reused its name or IP. */
          {
            g_autoptr(GPtrArray) matches = NULL;

            g_object_get (sink, "matches", &matches, NULL);
            if (matches && matches->len)
              {
                GVariantBuilder mb;

                g_variant_builder_init (&mb, G_VARIANT_TYPE ("as"));
                for (guint k = 0; k < matches->len; k++)
                  g_variant_builder_add (&mb, "s", (const gchar *) g_ptr_array_index (matches, k));
                g_variant_builder_add (&dict_builder, "{sv}", "identity",
                                       g_variant_builder_end (&mb));
              }
          }

          /* Whether the stream is holding for an on-screen pairing code, so a
           * client that connected after the one-shot PinRequired can re-prompt. */
          if (current && g_object_class_find_property (G_OBJECT_GET_CLASS (current), "awaiting-pin"))
            {
              gboolean awaiting_pin = FALSE;
              g_object_get (current, "awaiting-pin", &awaiting_pin, NULL);
              if (awaiting_pin)
                g_variant_builder_add (&dict_builder, "{sv}", "awaiting-pin",
                                       g_variant_new_boolean (TRUE));
            }
        }

      /* Include stream-unit-name for live sinks so clients can stop them.
       * The sink may be wrapped in an NdMetaSink, so we need to look inside. */
      NdLiveSink *live_sink = find_live_sink (sink);
      if (live_sink)
        {
          const gchar *unit_name = nd_live_sink_get_unit_name (live_sink);
          if (unit_name && *unit_name)
            g_variant_builder_add (&dict_builder, "{sv}", "stream-unit-name",
                                   g_variant_new_string (unit_name));
        }

      g_variant_builder_add (&displays_builder, "a{sv}",
                             &dict_builder);
    }

  GVariant *displays = g_variant_builder_end (&displays_builder);
  nd_dbus_manager_set_displays (manager->manager_proxy, displays);
}

static void
nd_manager_resync_displays (NdManager *manager)
{
  if (!manager->bus || !manager->provider)
    return;

  g_debug ("NdManager: resyncing displays");

  /* Update the Manager.Displays property */
  nd_manager_update_displays_property (manager);

  g_debug ("NdManager: resync complete");
}

static void
nd_manager_update_has_providers (NdManager *manager)
{
  if (!manager->manager_proxy)
    return;

  /* Check if there are any suitable network adapters available.
   * This queries NetworkManager directly, independent of whether
   * protocols are enabled. This way we can distinguish between:
   * - No adapters available → show "no-adapter" page
   * - Adapters available but no protocols enabled → show "no-protocols" page
   */
  gboolean has_adapters = FALSE;
  if (manager->nm_device_registry)
    has_adapters = nd_nm_device_registry_has_adapters (manager->nm_device_registry);

  /* Also consider live sinks - if we have an active stream, adapters are available */
  gboolean has_live_sinks = FALSE;
  if (manager->live_provider)
    {
      g_autoptr(GList) sinks = nd_provider_get_sinks (ND_PROVIDER (manager->live_provider));
      has_live_sinks = (sinks != NULL);
    }

  gboolean has_providers = has_adapters || has_live_sinks;

  g_debug ("NdManager: update_has_providers: adapters=%d, live_sinks=%d, result=%d",
           has_adapters, has_live_sinks, has_providers);

  nd_dbus_manager_set_has_providers (manager->manager_proxy, has_providers);
}


/* ---------------------------------------------------------------------- */
/* Provider callbacks                                                      */
/* ---------------------------------------------------------------------- */

/* Track forced (manual, unproven) sinks through the stream state machine:
 * STREAMING proves the protocol (it moves into protocols-available on the
 * next property update); ERROR removes the manual sink, resets the preference
 * to automatic and notifies clients via DisplayProtocolFailed. */
static void
nd_manager_track_forced_protocol (NdManager  *manager,
                                  NdMetaSink *meta_sink)
{
  NdSinkState state = ND_SINK_STATE_DISCONNECTED;
  NdSinkProtocol protocol = ND_SINK_PROTOCOL_META;
  NdSink *child;

  g_object_get (meta_sink, "state", &state, "protocol", &protocol, NULL);

  if (state != ND_SINK_STATE_STREAMING && !(state & ND_SINK_STATE_ERROR))
    return;

  child = meta_sink_find_unproven_child (meta_sink, (gint) protocol);
  if (!child)
    return;

  if (state == ND_SINK_STATE_STREAMING)
    {
      g_debug ("NdManager: forced protocol %d proven by a live stream", (gint) protocol);
      g_object_set_data (G_OBJECT (child), ND_SINK_UNPROVEN_KEY, NULL);
    }
  else if (g_object_get_data (G_OBJECT (child), ND_SINK_MANUAL_KEY))
    {
#ifdef HAVE_AVAHI
      g_autofree gchar *uuid = NULL;

      g_object_get (meta_sink, "uuid", &uuid, NULL);
      g_debug ("NdManager: forced protocol %d failed for %s",
               (gint) protocol, uuid ? uuid : "(null)");

      nd_meta_sink_set_preferred_protocol (meta_sink, -1);
      nd_manager_remove_manual_sink (manager, (gint) protocol, child);

      if (manager->manager_proxy && uuid)
        nd_dbus_manager_emit_display_protocol_failed (manager->manager_proxy,
                                                      uuid,
                                                      (gint) protocol,
                                                      nd_pretty_protocol_name (protocol));
#endif
    }
}

static void
sink_state_notify_cb (GObject    *object,
                      GParamSpec *pspec,
                      NdManager  *manager)
{
  g_debug ("NdManager: sink state changed, resyncing displays");

  if (ND_IS_META_SINK (object))
    nd_manager_track_forced_protocol (manager, ND_META_SINK (object));

  nd_manager_resync_displays (manager);
}

static void
sink_added_cb (NdProvider *provider,
               NdSink     *sink,
               NdManager  *manager)
{
  g_debug ("NdManager: sink-added signal received");

  /* NULL sink means a sink was merged into an existing meta_sink.
   * Just resync displays - the meta_sink already handles state propagation. */
  if (!sink)
    {
      g_debug ("NdManager: sink-added with NULL sink (merge into existing meta_sink)");
      nd_manager_resync_displays (manager);
      return;
    }

  if (!ND_IS_SINK (sink))
    {
      g_warning ("NdManager: sink-added called with invalid sink type");
      return;
    }

  /* Rank a newly grouped display by the global protocol order, so the client's
   * displays honour the same order the app writes to the shared config. A
   * per-display override (set via SetDisplayProtocol) still wins over it. */
  if (ND_IS_META_SINK (sink) && manager->config != NULL)
    {
      gsize n = 0;
      const gint *order = nd_config_get_protocol_order (manager->config, &n);

      nd_meta_sink_set_protocol_order (ND_META_SINK (sink), order, n);
    }

  /* Connect to sink state changes to update displays when streaming starts/stops */
  g_signal_connect_object (sink,
                           "notify::state",
                           G_CALLBACK (sink_state_notify_cb),
                           manager,
                           0);

  nd_manager_resync_displays (manager);

  /* If a live sink was added, update HasProviders */
  if (ND_IS_LIVE_SINK (sink))
    nd_manager_update_has_providers (manager);
}

static void
sink_removed_cb (NdProvider *provider,
                 NdSink     *sink,
                 NdManager  *manager)
{
  g_debug ("NdManager: sink-removed signal received");

  /* NULL sink means a sink was removed from a meta_sink.
   * Just resync displays. */
  if (!sink)
    {
      g_debug ("NdManager: sink-removed with NULL sink");
      nd_manager_resync_displays (manager);
      return;
    }

  if (!ND_IS_SINK (sink))
    {
      g_warning ("NdManager: sink-removed called with invalid sink type");
      return;
    }

  /* Disconnect the state notify handler */
  g_signal_handlers_disconnect_by_func (sink,
                                        G_CALLBACK (sink_state_notify_cb),
                                        manager);

  nd_manager_resync_displays (manager);

  /* If a live sink was removed, update HasProviders */
  if (ND_IS_LIVE_SINK (sink))
    nd_manager_update_has_providers (manager);
}

/* ---------------------------------------------------------------------- */
/* GObject properties                                                      */
/* ---------------------------------------------------------------------- */

static void
nd_manager_get_property (GObject    *object,
                         guint       prop_id,
                         GValue     *value,
                         GParamSpec *pspec)
{
  NdManager *manager = ND_MANAGER (object);

  switch (prop_id)
    {
    case PROP_PROVIDER:
      g_value_set_object (value, manager->provider);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

void
nd_manager_set_provider (NdManager  *manager,
                         NdProvider *provider)
{
  if (manager->provider)
    {
      g_signal_handlers_disconnect_by_data (manager->provider, manager);
      g_clear_object (&manager->provider);
    }

  if (provider)
    {
      manager->provider = g_object_ref (provider);

      g_signal_connect_object (manager->provider,
                               "sink-added",
                               G_CALLBACK (sink_added_cb),
                               manager,
                               0);

      g_signal_connect_object (manager->provider,
                               "sink-removed",
                               G_CALLBACK (sink_removed_cb),
                               manager,
                               0);

      if (manager->bus)
        nd_manager_resync_displays (manager);
    }
}

static void
nd_manager_set_property (GObject      *object,
                         guint         prop_id,
                         const GValue *value,
                         GParamSpec   *pspec)
{
  NdManager *manager = ND_MANAGER (object);

  switch (prop_id)
    {
    case PROP_PROVIDER:
      nd_manager_set_provider (manager, g_value_get_object (value));
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

/* ---------------------------------------------------------------------- */
/* systemd bus watching                                                    */
/* ---------------------------------------------------------------------- */

static void
on_subscribe_finished (GObject      *source,
                       GAsyncResult *res,
                       gpointer      user_data)
{
  g_autoptr(GError) error = NULL;

  if (!nd_dbus_org_freedesktop_systemd1_manager_call_subscribe_finish (
        ND_DBUS_ORG_FREEDESKTOP_SYSTEMD1_MANAGER (source), res, &error))
    g_warning ("NdManager: systemd Subscribe() failed "
               "(unit state changes will not be detected): %s",
               error ? error->message : "unknown");
}

static void
on_systemd_name_appeared (GDBusConnection *connection,
                          const char      *name,
                          const char      *name_owner,
                          gpointer         user_data)
{
  NdManager *manager = ND_MANAGER (user_data);

  g_autoptr(GError) error = NULL;

  manager->systemd_proxy =
    nd_dbus_org_freedesktop_systemd1_manager_proxy_new_sync (
      connection,
      /* Only methods and signals are used, never Manager properties */
      G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES,
      "org.freedesktop.systemd1",
      "/org/freedesktop/systemd1",
      NULL,
      &error);

  if (!manager->systemd_proxy)
    {
      g_warning ("NdManager: Failed to acquire systemd1.Manager proxy: %s",
                 error ? error->message : "none");
      return;
    }

  g_info ("NdManager: Acquired systemd1.Manager proxy");

  /* Live sinks created for new streams monitor their unit's ActiveState;
   * systemd only delivers those PropertiesChanged to subscribed clients. */
  nd_dbus_org_freedesktop_systemd1_manager_call_subscribe (
    manager->systemd_proxy, NULL, on_subscribe_finished, NULL);

  /* NdLiveProvider handles discovery of existing streams from systemd.
   * When it emits sink-added for NdLiveSink instances, the manager will
   * export them and create stream entries automatically.
   */
}


static void
on_systemd_name_vanished (GDBusConnection *connection,
                          const char      *name,
                          gpointer         user_data)
{
  NdManager *manager = ND_MANAGER (user_data);

  g_clear_object (&manager->systemd_proxy);
}

static gboolean
handle_stream_manager_list_streams_cb (NdDBusStreamManager   *iface,
                                       GDBusMethodInvocation *invocation,
                                       gpointer               user_data)
{
  NdManager *manager = ND_MANAGER (user_data);

  g_debug ("NdManager: ListStreams() called — dumping active streams:");

  GPtrArray *paths = g_ptr_array_new_with_free_func (g_free);

  g_autoptr(GList) sinks = NULL;
  if (manager->live_provider)
    sinks = nd_provider_get_sinks (ND_PROVIDER (manager->live_provider));

  for (GList *l = sinks; l != NULL; l = l->next)
    {
      if (!ND_IS_LIVE_SINK (l->data))
        continue;

      NdLiveSink *live_sink = ND_LIVE_SINK (l->data);
      const gchar *stream_path = nd_live_sink_get_stream_path (live_sink);
      const gchar *unit_name = nd_live_sink_get_unit_name (live_sink);

      g_autofree gchar *uuid = NULL;
      g_object_get (live_sink, "uuid", &uuid, NULL);

      g_debug ("  • %s (uuid=%s, unit=%s)",
               stream_path ? stream_path : "(null)",
               uuid ? uuid : "(null)",
               unit_name ? unit_name : "(none)");

      if (stream_path)
        g_ptr_array_add (paths, g_strdup (stream_path));
    }

  g_ptr_array_add (paths, NULL);

  nd_dbus_stream_manager_complete_list_streams (
    iface,
    invocation,
    (const gchar * const *) paths->pdata);

  g_ptr_array_free (paths, TRUE);

  return TRUE;
}


/* ---------------------------------------------------------------------- */
/* Protocol enable/disable handlers                                        */
/* ---------------------------------------------------------------------- */

#ifdef HAVE_AVAHI
typedef gboolean (*NdProviderIsBrowsingFunc) (gpointer provider);
typedef gboolean (*NdProviderBrowseFunc) (gpointer provider,
                                          GError **error);
typedef void (*NdProviderStopBrowsingFunc) (gpointer provider);

static gboolean
cc_provider_is_browsing (gpointer p)
{
  return nd_cc_provider_is_browsing (p);
}
static gboolean
cc_provider_browse (gpointer p, GError **e)
{
  return nd_cc_provider_browse (p, e);
}
static void
cc_provider_stop_browsing (gpointer p)
{
  nd_cc_provider_stop_browsing (p);
}
static gboolean
mice_provider_is_browsing (gpointer p)
{
  return nd_wfd_mice_provider_is_browsing (p);
}
static gboolean
mice_provider_browse (gpointer p, GError **e)
{
  return nd_wfd_mice_provider_browse (p, e);
}
static void
mice_provider_stop_browsing (gpointer p)
{
  nd_wfd_mice_provider_stop_browsing (p);
}
static gboolean
ap_provider_is_browsing (gpointer p)
{
  return nd_ap_provider_is_browsing (p);
}
static gboolean
ap_provider_browse (gpointer p, GError **e)
{
  return nd_ap_provider_browse (p, e);
}
static void
ap_provider_stop_browsing (gpointer p)
{
  nd_ap_provider_stop_browsing (p);
}

/* Shared enable/disable sequence for the Avahi-based providers */
static void
nd_manager_set_avahi_provider_enabled (NdManager                 *manager,
                                       gpointer                   provider,
                                       gboolean                   enabled,
                                       NdProviderIsBrowsingFunc   is_browsing,
                                       NdProviderBrowseFunc       browse,
                                       NdProviderStopBrowsingFunc stop_browsing,
                                       const gchar               *label)
{
  if (!manager->meta_provider || !provider)
    return;

  if (enabled)
    {
      /* Start browsing if not already browsing */
      if (!is_browsing (provider))
        {
          g_autoptr(GError) error = NULL;
          if (!browse (provider, &error))
            g_warning ("NdManager: Failed to start %s browsing: %s",
                       label, error ? error->message : "unknown error");
        }
      nd_meta_provider_add_provider (manager->meta_provider,
                                     ND_PROVIDER (provider));
      g_debug ("NdManager: Enabled %s (Avahi) provider", label);
    }
  else
    {
      /* Stop browsing first to prevent new sinks from being discovered */
      stop_browsing (provider);
      /* Then remove from meta_provider to clean up any remaining meta_sinks */
      nd_meta_provider_remove_provider (manager->meta_provider,
                                        ND_PROVIDER (provider));
      g_debug ("NdManager: Disabled %s (Avahi) provider", label);
    }
}
#endif

/* Re-rank every display's meta sink by the global order. */
static void
nd_manager_apply_protocol_order_all (NdManager  *manager,
                                     const gint *order,
                                     gsize       n_order)
{
  g_autoptr(GList) sinks = nd_provider_get_sinks (manager->provider);

  for (GList *l = sinks; l != NULL; l = l->next)
    if (ND_IS_META_SINK (l->data))
      nd_meta_sink_set_protocol_order (ND_META_SINK (l->data), order, n_order);
}

/* A client set the global protocol order: persist it and re-rank every display. */
static void
on_protocol_order_changed (NdDBusManager *proxy,
                           GParamSpec    *pspec,
                           NdManager     *manager)
{
  g_autoptr(GVariant) v = nd_dbus_manager_dup_protocol_order (proxy);
  gsize n = 0;
  const gint *order = v != NULL ?
                      g_variant_get_fixed_array (v, &n, sizeof (gint)) : NULL;

  if (manager->config)
    nd_config_set_protocol_order (manager->config, order, n);

  nd_manager_apply_protocol_order_all (manager, order, n);

  g_debug ("NdManager: ProtocolOrder changed (%" G_GSIZE_FORMAT " entries)", n);
}

static void
on_cc_enabled_changed (NdDBusManager *proxy,
                       GParamSpec    *pspec,
                       NdManager     *manager)
{
  gboolean enabled = nd_dbus_manager_get_cc_enabled (proxy);

  if (manager->cc_enabled == enabled)
    return;

  manager->cc_enabled = enabled;

  /* Save to user config */
  if (manager->config)
    nd_config_set_cc_enabled (manager->config, enabled);

#ifdef HAVE_AVAHI
  nd_manager_set_avahi_provider_enabled (manager, manager->cc_provider, enabled,
                                         cc_provider_is_browsing,
                                         cc_provider_browse,
                                         cc_provider_stop_browsing,
                                         "Chromecast");
#endif

#ifdef HAVE_SYSTEMD_RESOLVED
  if (manager->nm_device_registry)
    {
      nd_nm_device_registry_set_cc_enabled (manager->nm_device_registry, enabled);
      g_debug ("NdManager: %s Chromecast (systemd-resolved) provider", enabled ? "Enabled" : "Disabled");
    }
#endif

  nd_manager_update_discovery (manager);
  nd_manager_resync_displays (manager);
}

static void
on_ap_enabled_changed (NdDBusManager *proxy,
                       GParamSpec    *pspec,
                       NdManager     *manager)
{
  gboolean enabled = nd_dbus_manager_get_ap_enabled (proxy);

  if (manager->ap_enabled == enabled)
    return;

  manager->ap_enabled = enabled;

  /* Save to user config */
  if (manager->config)
    nd_config_set_ap_enabled (manager->config, enabled);

#ifdef HAVE_AVAHI
  nd_manager_set_avahi_provider_enabled (manager, manager->ap_provider, enabled,
                                         ap_provider_is_browsing,
                                         ap_provider_browse,
                                         ap_provider_stop_browsing,
                                         "AirPlay");
#endif

  nd_manager_update_discovery (manager);
  nd_manager_resync_displays (manager);
}

static void
on_wfd_p2p_enabled_changed (NdDBusManager *proxy,
                            GParamSpec    *pspec,
                            NdManager     *manager)
{
  gboolean enabled = nd_dbus_manager_get_wfd_p2p_enabled (proxy);

  if (manager->wfd_p2p_enabled == enabled)
    return;

  manager->wfd_p2p_enabled = enabled;

  /* Save to user config */
  if (manager->config)
    nd_config_set_wfd_p2p_enabled (manager->config, enabled);

  if (manager->nm_device_registry)
    {
      nd_nm_device_registry_set_wfd_p2p_enabled (manager->nm_device_registry, enabled);
      g_debug ("NdManager: %s Miracast P2P provider", enabled ? "Enabled" : "Disabled");
    }

  /* Protocol enablement masks the standing request; do not overwrite it. */
  nd_manager_update_discovery (manager);

  nd_manager_resync_displays (manager);
}

static void
on_wfd_mice_enabled_changed (NdDBusManager *proxy,
                             GParamSpec    *pspec,
                             NdManager     *manager)
{
  gboolean enabled = nd_dbus_manager_get_wfd_mice_enabled (proxy);

  /* Handle both Avahi MICE and systemd-resolved MICE */

  if (manager->wfd_mice_enabled != enabled)
    {
      manager->wfd_mice_enabled = enabled;

      /* Save to user config */
      if (manager->config)
        nd_config_set_wfd_mice_enabled (manager->config, enabled);

#ifdef HAVE_AVAHI
      nd_manager_set_avahi_provider_enabled (manager, manager->mice_provider, enabled,
                                             mice_provider_is_browsing,
                                             mice_provider_browse,
                                             mice_provider_stop_browsing,
                                             "Miracast MICE");
#endif
#ifdef HAVE_SYSTEMD_RESOLVED
      if (manager->nm_device_registry)
        {
          nd_nm_device_registry_set_wfd_mice_enabled (manager->nm_device_registry, enabled);
          g_debug ("NdManager: %s Miracast MICE (systemd-resolved) provider", enabled ? "Enabled" : "Disabled");
        }
#endif
    }

  nd_manager_update_discovery (manager);
  nd_manager_resync_displays (manager);
}

/* Discovery is requested per client, and a request is dropped when its client
 * leaves the bus: discovery runs while any client wants it, so one client
 * cannot stop it under another, and a crashed one cannot leave it on. */
static void
nd_manager_requests_changed (NdManager *manager)
{
  gboolean discovering = g_hash_table_size (manager->discovery_requests) > 0;

  if (manager->discovering == discovering)
    return;

  manager->discovering = discovering;
  g_debug ("NdManager: Discovery %s", discovering ? "requested" : "no longer requested");

  /* A unit that died unnoticed (its death watch lost, say) would keep
   * inhibiting discovery: re-check them now that discovery is wanted. */
  if (discovering && manager->live_provider &&
      nd_live_provider_is_busy (manager->live_provider))
    nd_live_provider_refresh (manager->live_provider);

  /* Propagate the effective state, including future provider insertion. */
  nd_manager_update_discovery (manager);
}

static void
on_discovery_client_vanished (GDBusConnection *connection,
                              const gchar     *name,
                              gpointer         user_data)
{
  NdManager *manager = ND_MANAGER (user_data);

  g_debug ("NdManager: %s left the bus, dropping its discovery request", name);
  g_hash_table_remove (manager->discovery_requests, name);
  nd_manager_requests_changed (manager);
}

static void
unwatch_discovery_client (gpointer watch_id)
{
  g_bus_unwatch_name (GPOINTER_TO_UINT (watch_id));
}

static gboolean
handle_request_discovery_cb (NdDBusManager         *manager_proxy,
                             GDBusMethodInvocation *invocation,
                             gboolean               requested,
                             gpointer               user_data)
{
  NdManager *manager = ND_MANAGER (user_data);
  const gchar *sender = g_dbus_method_invocation_get_sender (invocation);

  if (!sender)
    {
      g_dbus_method_invocation_return_error_literal (invocation, G_IO_ERROR,
                                                     G_IO_ERROR_NOT_SUPPORTED,
                                                     "Discovery requests need a bus name");
      return TRUE;
    }

  if (!requested)
    g_hash_table_remove (manager->discovery_requests, sender);
  else if (!g_hash_table_contains (manager->discovery_requests, sender))
    g_hash_table_insert (manager->discovery_requests, g_strdup (sender),
                         GUINT_TO_POINTER (g_bus_watch_name_on_connection (
                                             g_dbus_method_invocation_get_connection (invocation),
                                             sender,
                                             G_BUS_NAME_WATCHER_FLAGS_NONE,
                                             NULL,
                                             on_discovery_client_vanished,
                                             manager,
                                             NULL)));

  nd_manager_requests_changed (manager);
  nd_dbus_manager_complete_request_discovery (manager_proxy, invocation);
  return TRUE;
}

static void
on_meta_provider_has_providers_changed (NdMetaProvider *meta_provider,
                                        GParamSpec     *pspec,
                                        NdManager      *manager)
{
  nd_manager_update_has_providers (manager);
}

static void
on_registry_has_adapters_changed (NdNMDeviceRegistry *registry,
                                  GParamSpec         *pspec,
                                  NdManager          *manager)
{
  nd_manager_update_has_providers (manager);
}

/* ---------------------------------------------------------------------- */
/* Bus name ownership                                                      */
/* ---------------------------------------------------------------------- */

static void
on_bus_acquired (GDBusConnection *connection,
                 const char      *name,
                 gpointer         user_data)
{
  NdManager *manager = ND_MANAGER (user_data);

  manager->bus = g_object_ref (connection);

  manager->object_manager =
    g_dbus_object_manager_server_new ("/org/gnome/NetworkDisplays");

  g_dbus_object_manager_server_set_connection (
    manager->object_manager,
    manager->bus);

  /* Create and export StreamManager at a fixed path */
  NdDBusStreamManager *stream_manager_proxy =
    nd_dbus_stream_manager_skeleton_new ();

  GDBusObjectSkeleton *mgr_obj =
    g_dbus_object_skeleton_new ("/org/gnome/NetworkDisplays/StreamManager");

  g_dbus_object_skeleton_add_interface (
    mgr_obj,
    G_DBUS_INTERFACE_SKELETON (stream_manager_proxy));

  g_dbus_object_manager_server_export (manager->object_manager, mgr_obj);
  g_object_unref (mgr_obj);

  manager->stream_manager_proxy = stream_manager_proxy;

  g_signal_connect (stream_manager_proxy,
                    "handle-list-streams",
                    G_CALLBACK (handle_stream_manager_list_streams_cb),
                    manager);

  /* Create and export Manager interface (StartStream/StopStream) */
  NdDBusManager *manager_proxy = nd_dbus_manager_skeleton_new ();

  GDBusObjectSkeleton *manager_obj =
    g_dbus_object_skeleton_new ("/org/gnome/NetworkDisplays/Manager");

  g_dbus_object_skeleton_add_interface (
    manager_obj,
    G_DBUS_INTERFACE_SKELETON (manager_proxy));

  g_dbus_object_manager_server_export (manager->object_manager, manager_obj);
  g_object_unref (manager_obj);

  manager->manager_proxy = manager_proxy;

  g_signal_connect (manager_proxy,
                    "handle-start-stream",
                    G_CALLBACK (handle_start_stream_cb),
                    manager);

  g_signal_connect (manager_proxy,
                    "handle-stop-stream",
                    G_CALLBACK (handle_stop_stream_cb),
                    manager);

  g_signal_connect (manager_proxy,
                    "handle-set-stream-resolution",
                    G_CALLBACK (handle_set_stream_resolution_cb),
                    manager);

  g_signal_connect (manager_proxy,
                    "handle-set-display-protocol",
                    G_CALLBACK (handle_set_display_protocol_cb),
                    manager);

  g_signal_connect (manager_proxy,
                    "handle-force-display-protocol",
                    G_CALLBACK (handle_force_display_protocol_cb),
                    manager);

  g_signal_connect (manager_proxy,
                    "handle-restore-display-protocol",
                    G_CALLBACK (handle_restore_display_protocol_cb),
                    manager);

  g_signal_connect (manager_proxy,
                    "handle-provide-pin",
                    G_CALLBACK (handle_provide_pin_cb),
                    manager);

  /* Set initial protocol enabled states and connect change handlers */
  g_debug ("NdManager: on_bus_acquired setting D-Bus properties: WfdP2p=%s, WfdMice=%s, Cc=%s",
           manager->wfd_p2p_enabled ? "enabled" : "disabled",
           manager->wfd_mice_enabled ? "enabled" : "disabled",
           manager->cc_enabled ? "enabled" : "disabled");
  nd_dbus_manager_set_cc_enabled (manager_proxy, manager->cc_enabled);
  nd_dbus_manager_set_ap_enabled (manager_proxy, manager->ap_enabled);
  nd_dbus_manager_set_wfd_mice_enabled (manager_proxy, manager->wfd_mice_enabled);
  nd_dbus_manager_set_wfd_p2p_enabled (manager_proxy, manager->wfd_p2p_enabled);

  /* Publish the global protocol order from config, so clients open on it. */
  {
    gsize n = 0;
    const gint *order = manager->config ?
                        nd_config_get_protocol_order (manager->config, &n) : NULL;

    nd_dbus_manager_set_protocol_order (
      manager_proxy,
      g_variant_new_fixed_array (G_VARIANT_TYPE_INT32, order, n, sizeof (gint)));
  }

  /* Set initial HasProviders state */
  nd_manager_update_has_providers (manager);

  g_signal_connect (manager_proxy,
                    "notify::protocol-order",
                    G_CALLBACK (on_protocol_order_changed),
                    manager);

  g_signal_connect (manager_proxy,
                    "notify::cc-enabled",
                    G_CALLBACK (on_cc_enabled_changed),
                    manager);

  g_signal_connect (manager_proxy,
                    "notify::ap-enabled",
                    G_CALLBACK (on_ap_enabled_changed),
                    manager);

  g_signal_connect (manager_proxy,
                    "notify::wfd-p2p-enabled",
                    G_CALLBACK (on_wfd_p2p_enabled_changed),
                    manager);

  g_signal_connect (manager_proxy,
                    "notify::wfd-mice-enabled",
                    G_CALLBACK (on_wfd_mice_enabled_changed),
                    manager);

  g_signal_connect (manager_proxy,
                    "handle-request-discovery",
                    G_CALLBACK (handle_request_discovery_cb),
                    manager);

  /* Publish the initial discovering state */
  nd_manager_update_discovery (manager);

  /* Update the Displays property from the current provider */
  if (manager->provider)
    nd_manager_resync_displays (manager);
}


static void
on_name_acquired (GDBusConnection *connection,
                  const char      *name,
                  gpointer         user_data)
{
  g_info ("NdManager: acquired bus name %s", name);
}

static void
on_name_lost (GDBusConnection *connection,
              const char      *name,
              gpointer         user_data)
{
  g_warning ("NdManager: lost bus name %s", name);
}

/* ---------------------------------------------------------------------- */
/* GObject virtual methods                                                 */
/* ---------------------------------------------------------------------- */

static void
nd_manager_constructed (GObject *object)
{
  G_OBJECT_CLASS (nd_manager_parent_class)->constructed (object);

  NdManager *manager = ND_MANAGER (object);

  manager->bus_name_owner_id =
    g_bus_own_name (G_BUS_TYPE_SESSION,
                    "org.gnome.NetworkDisplays.Manager",
                    G_BUS_NAME_OWNER_FLAGS_NONE,
                    on_bus_acquired,
                    on_name_acquired,
                    on_name_lost,
                    manager,
                    NULL);

  manager->systemd_name_watch_id =
    g_bus_watch_name (G_BUS_TYPE_SESSION,
                      "org.freedesktop.systemd1",
                      G_BUS_NAME_WATCHER_FLAGS_NONE,
                      on_systemd_name_appeared,
                      on_systemd_name_vanished,
                      manager,
                      NULL);
}

static void
nd_manager_finalize (GObject *object)
{
  NdManager *self = ND_MANAGER (object);

  if (self->live_provider)
    {
      g_autoptr(GList) sinks = nd_provider_get_sinks (ND_PROVIDER (self->live_provider));
      for (GList *l = sinks; l; l = l->next)
        if (ND_IS_LIVE_SINK (l->data))
          g_signal_handlers_disconnect_by_data (l->data, self);

      g_signal_handlers_disconnect_by_data (self->live_provider, self);
    }

  g_clear_pointer (&self->discovery_requests, g_hash_table_unref);

  if (self->bus_name_owner_id)
    g_bus_unown_name (self->bus_name_owner_id);

  if (self->systemd_name_watch_id)
    g_bus_unwatch_name (self->systemd_name_watch_id);

  if (self->nm_device_registry)
    {
      g_signal_handlers_disconnect_by_data (self->nm_device_registry, self);
      g_clear_object (&self->nm_device_registry);
    }

  if (self->meta_provider)
    g_signal_handlers_disconnect_by_data (self->meta_provider, self);

  g_clear_object (&self->stream_manager_proxy);
  g_clear_object (&self->manager_proxy);
  g_clear_object (&self->object_manager);
  g_clear_object (&self->systemd_proxy);
  g_clear_object (&self->bus);
  g_clear_object (&self->live_provider);
  g_clear_object (&self->meta_provider);
  g_clear_object (&self->config);

  nd_manager_set_provider (self, NULL);

  G_OBJECT_CLASS (nd_manager_parent_class)->finalize (object);
}

static void
nd_manager_class_init (NdManagerClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = nd_manager_get_property;
  object_class->set_property = nd_manager_set_property;
  object_class->constructed  = nd_manager_constructed;
  object_class->finalize     = nd_manager_finalize;

  props[PROP_PROVIDER] =
    g_param_spec_object ("provider", "The sink provider",
                         "The sink provider that finds available sinks.",
                         ND_TYPE_PROVIDER,
                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, PROP_LAST, props);
}

static void
nd_manager_init (NdManager *manager)
{
  /* All protocols enabled by default */
  manager->wfd_p2p_enabled = TRUE;
  manager->wfd_mice_enabled = TRUE;
  manager->cc_enabled = TRUE;
  manager->ap_enabled = TRUE;

  /* Discovery disabled by default - client enables when opened */
  manager->discovering = FALSE;
  manager->discovery_requests = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                                       unwatch_discovery_client);
}

/* ---------------------------------------------------------------------- */
/* Public API                                                              */
/* ---------------------------------------------------------------------- */

NdManager *
nd_manager_new (NdProvider *provider)
{
  return g_object_new (ND_TYPE_MANAGER,
                       "provider", provider,
                       NULL);
}

void
nd_manager_set_live_provider (NdManager      *manager,
                              NdLiveProvider *live_provider)
{
  g_return_if_fail (ND_IS_MANAGER (manager));

  if (manager->live_provider)
    {
      g_signal_handlers_disconnect_by_data (manager->live_provider, manager);
      g_clear_object (&manager->live_provider);
    }

  if (live_provider)
    {
      manager->live_provider = g_object_ref (live_provider);

      /* Wire the first-time pairing-prompt relay onto each live sink as the
      * live provider announces it (see live_sink_added_cb for why here). */
      g_signal_connect (manager->live_provider, "notify::ready",
                        G_CALLBACK (live_provider_state_changed), manager);
      g_signal_connect (manager->live_provider, "notify::busy",
                        G_CALLBACK (live_provider_state_changed), manager);
      g_signal_connect (manager->live_provider, "sink-added",
                        G_CALLBACK (live_sink_added_cb), manager);
      g_signal_connect (manager->live_provider, "sink-removed",
                        G_CALLBACK (live_sink_removed_cb), manager);
    }
  nd_manager_update_discovery (manager);
}

void
nd_manager_set_meta_provider (NdManager      *manager,
                              NdMetaProvider *meta_provider)
{
  g_return_if_fail (ND_IS_MANAGER (manager));

  if (manager->meta_provider)
    g_signal_handlers_disconnect_by_data (manager->meta_provider, manager);

  g_clear_object (&manager->meta_provider);

  if (meta_provider)
    {
      manager->meta_provider = g_object_ref (meta_provider);

      g_signal_connect (meta_provider,
                        "notify::has-providers",
                        G_CALLBACK (on_meta_provider_has_providers_changed),
                        manager);
    }
  nd_manager_update_discovery (manager);
}

void
nd_manager_set_nm_device_registry (NdManager          *manager,
                                   NdNMDeviceRegistry *registry)
{
  g_return_if_fail (ND_IS_MANAGER (manager));

  if (manager->nm_device_registry)
    {
      g_signal_handlers_disconnect_by_data (manager->nm_device_registry, manager);
      g_clear_object (&manager->nm_device_registry);
    }

  /* Hold a strong reference: the manager's finalize disconnects our
   * handlers from the registry, so it must not outlive us regardless
   * of the daemon's teardown order. */
  if (registry)
    manager->nm_device_registry = g_object_ref (registry);

  /* Sync enabled states to registry */
  if (registry)
    {
      nd_nm_device_registry_set_wfd_p2p_enabled (registry, manager->wfd_p2p_enabled);
      nd_manager_update_discovery (manager);
#ifndef HAVE_AVAHI
      nd_nm_device_registry_set_wfd_mice_enabled (registry, manager->wfd_mice_enabled);
      nd_nm_device_registry_set_cc_enabled (registry, manager->cc_enabled);
#endif

      g_signal_connect (registry,
                        "notify::has-adapters",
                        G_CALLBACK (on_registry_has_adapters_changed),
                        manager);

    }
}

#ifdef HAVE_AVAHI
void
nd_manager_set_avahi_providers (NdManager         *manager,
                                NdCCProvider      *cc_provider,
                                NdWFDMiceProvider *mice_provider,
                                NdApProvider      *ap_provider)
{
  g_return_if_fail (ND_IS_MANAGER (manager));

  manager->cc_provider = cc_provider;            /* weak reference */
  manager->mice_provider = mice_provider;        /* weak reference */
  manager->ap_provider = ap_provider;  /* weak reference */

  /* Note: enabled states are NOT set here - they come from config via
   * nd_manager_set_config() which is called before this function.
   * We just store the provider references so we can add/remove them
   * from meta_provider when the user toggles the switches.
   */
}
#endif

void
nd_manager_set_config (NdManager *manager,
                       NdConfig  *config)
{
  g_return_if_fail (ND_IS_MANAGER (manager));
  g_return_if_fail (ND_IS_CONFIG (config));

  /* Store reference to config for saving changes */
  g_clear_object (&manager->config);
  manager->config = g_object_ref (config);

  /* Apply config values */
  manager->wfd_p2p_enabled = nd_config_get_wfd_p2p_enabled (config);
  manager->wfd_mice_enabled = nd_config_get_wfd_mice_enabled (config);
  manager->cc_enabled = nd_config_get_cc_enabled (config);
  manager->ap_enabled = nd_config_get_ap_enabled (config);

  g_debug ("NdManager: Loaded config - WfdP2p=%s, WfdMice=%s, Cc=%s, Ap=%s",
           manager->wfd_p2p_enabled ? "enabled" : "disabled",
           manager->wfd_mice_enabled ? "enabled" : "disabled",
           manager->cc_enabled ? "enabled" : "disabled",
           manager->ap_enabled ? "enabled" : "disabled");
}
