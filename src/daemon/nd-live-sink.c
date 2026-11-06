/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "gnome-network-displays-config.h"
#include "nd-live-sink.h"
#include "nd-dbus-systemd.h"
#include "nd-dbus-stream.h"
#include "nd-systemd-helpers.h"
#include "nd-meta-sink.h"

/**
 * NdLiveSink:
 *
 * Represents a network-displays-stream systemd transient unit.
 * This sink can be:
 * 1. Discovered by NdLiveProvider when enumerating running stream units
 *    from systemd on daemon startup/restart.
 * 2. Created when starting a new stream via nd_live_sink_new_for_sink().
 *
 * The sink handles starting and stopping the transient systemd unit.
 */

struct _NdLiveSink
{
  GObject                              parent_instance;

  gchar                               *uuid;
  gchar                               *display_name;
  gchar                               *ip_address;
  gchar                               *uri;
  gchar                               *unit_name;
  gchar                               *stream_path;
  gchar                               *p2p_mac;

  GPtrArray                           *matches;

  GDBusProxy                          *unit_proxy;
  NdDBusStream                        *stream_proxy;
  NdDBusOrgFreedesktopSystemd1Manager *systemd_proxy;

  NdSinkState                          state;
  guint32                              protocol;

  /* Resolution (0 = auto) */
  guint   width;
  guint   height;
  gdouble frequency;

  /* TRUE if this sink was created for a new stream (not discovered) */
  gboolean pending_start;
  gboolean unit_terminal;
  gboolean stop_requested;

  /* Retrying GetUnit after a transient failure, with the start flag to retry
   * it with: without a unit proxy nothing would notice the unit's death. */
  guint    monitor_retry_id;
  guint    monitor_retries;
  gboolean monitor_starting;

  /* TRUE while the stream is holding for an on-screen pairing code. Mirrored
   * from the stream proxy so a client that connects mid-pairing can re-prompt. */
  gboolean awaiting_pin;

  /* Pending deferred 'closed' emission after an ERROR death. The Displays
   * table is a coalescing D-Bus property: publishing ERROR and removing the
   * sink in the same dispatch would emit only the final (removed) value, so
   * the error state must stay visible for a moment before the removal. */
  guint closed_timeout_id;
};

enum {
  PROP_0,
  PROP_UUID,
  PROP_DISPLAY_NAME,
  PROP_MATCHES,
  PROP_PRIORITY,
  PROP_STATE,
  PROP_PROTOCOL,
  PROP_MISSING_VIDEO_CODEC,
  PROP_MISSING_AUDIO_CODEC,
  PROP_MISSING_MUXER_CODEC,
  PROP_MISSING_FIREWALL_ZONE,
  PROP_IP,
  PROP_AWAITING_PIN,
  N_PROPS
};

enum {
  SIGNAL_CLOSED,
  SIGNAL_PIN_REQUIRED,
  N_SIGNALS
};

static guint signals[N_SIGNALS];

static void nd_live_sink_sink_iface_init (NdSinkIface *iface);

G_DEFINE_TYPE_WITH_CODE (NdLiveSink, nd_live_sink, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (ND_TYPE_SINK,
                                                nd_live_sink_sink_iface_init))

static void
make_shortid (const gchar *uuid, gchar out[9])
{
  if (!uuid || strlen (uuid) < 8)
    memcpy (out, "deadbeef", 8);
  else
    memcpy (out, uuid, 8);
  out[8] = '\0';
}

/* The stream process derives its D-Bus identity from ND_STREAM_INSTANCE
 * (see build_properties). Build the object path from the same instance
 * string so the daemon can always reach the right stream process, even
 * when units for the same sink overlap. A NULL @instance means a stream
 * started before ND_STREAM_INSTANCE existed → legacy uuid-derived path. */
static gchar *
make_stream_path (const gchar *uuid, const gchar *instance)
{
  if (instance && *instance)
    return g_strdup_printf ("/org/gnome/NetworkDisplays/stream_%s", instance);

  /* Legacy fallback: uuid-derived path */
  gchar shortid[9];
  make_shortid (uuid, shortid);
  return g_strdup_printf ("/org/gnome/NetworkDisplays/stream_%s", shortid);
}

static void
nd_live_sink_get_property (GObject    *object,
                           guint       prop_id,
                           GValue     *value,
                           GParamSpec *pspec)
{
  NdLiveSink *self = ND_LIVE_SINK (object);

  switch (prop_id)
    {
    case PROP_UUID:
      g_value_set_string (value, self->uuid);
      break;

    case PROP_DISPLAY_NAME:
      g_value_set_string (value, self->display_name);
      break;

    case PROP_MATCHES:
      {
        g_autoptr(GPtrArray) res = g_ptr_array_new_with_free_func (g_free);
        /* Return inherited matches if we have them, otherwise just our UUID */
        if (self->matches && self->matches->len > 0)
          for (guint i = 0; i < self->matches->len; i++)
            g_ptr_array_add (res, g_strdup (g_ptr_array_index (self->matches, i)));
        else if (self->p2p_mac)
          /* Use P2P MAC as match identifier */
          g_ptr_array_add (res, g_strdup (self->p2p_mac));
        else if (self->uuid)
          g_ptr_array_add (res, g_strdup (self->uuid));
        g_value_take_boxed (value, g_steal_pointer (&res));
        break;
      }

    case PROP_PRIORITY:
      /* High priority so it appears at the top when streaming */
      g_value_set_int (value, 999);
      break;

    case PROP_STATE:
      g_value_set_enum (value, self->state);
      break;

    case PROP_PROTOCOL:
      g_value_set_enum (value, self->protocol);
      break;

    case PROP_MISSING_VIDEO_CODEC:
    case PROP_MISSING_AUDIO_CODEC:
    case PROP_MISSING_MUXER_CODEC:
      g_value_set_object (value, NULL);
      break;

    case PROP_MISSING_FIREWALL_ZONE:
      g_value_set_static_string (value, NULL);
      break;

    case PROP_IP:
      g_value_set_string (value, self->ip_address);
      break;

    case PROP_AWAITING_PIN:
      g_value_set_boolean (value, self->awaiting_pin);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
nd_live_sink_finalize (GObject *object)
{
  NdLiveSink *self = ND_LIVE_SINK (object);

  /* Cannot normally be pending here (the timeout holds a ref), but be safe. */
  g_clear_handle_id (&self->closed_timeout_id, g_source_remove);
  g_clear_handle_id (&self->monitor_retry_id, g_source_remove);

  if (self->unit_proxy)
    {
      g_signal_handlers_disconnect_by_data (self->unit_proxy, self);
      g_clear_object (&self->unit_proxy);
    }

  if (self->stream_proxy)
    {
      g_signal_handlers_disconnect_by_data (self->stream_proxy, self);
      g_clear_object (&self->stream_proxy);
    }

  g_clear_pointer (&self->uuid, g_free);
  g_clear_pointer (&self->display_name, g_free);
  g_clear_pointer (&self->ip_address, g_free);
  g_clear_pointer (&self->uri, g_free);
  g_clear_pointer (&self->unit_name, g_free);
  g_clear_pointer (&self->stream_path, g_free);
  g_clear_pointer (&self->p2p_mac, g_free);
  g_clear_pointer (&self->matches, g_ptr_array_unref);
  g_clear_object (&self->systemd_proxy);

  G_OBJECT_CLASS (nd_live_sink_parent_class)->finalize (object);
}

static void
nd_live_sink_class_init (NdLiveSinkClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = nd_live_sink_get_property;
  object_class->finalize = nd_live_sink_finalize;

  g_object_class_override_property (object_class, PROP_UUID, "uuid");
  g_object_class_override_property (object_class, PROP_DISPLAY_NAME, "display-name");
  g_object_class_override_property (object_class, PROP_MATCHES, "matches");
  g_object_class_override_property (object_class, PROP_PRIORITY, "priority");
  g_object_class_override_property (object_class, PROP_STATE, "state");
  g_object_class_override_property (object_class, PROP_PROTOCOL, "protocol");
  g_object_class_override_property (object_class, PROP_MISSING_VIDEO_CODEC, "missing-video-codec");
  g_object_class_override_property (object_class, PROP_MISSING_AUDIO_CODEC, "missing-audio-codec");
  g_object_class_override_property (object_class, PROP_MISSING_MUXER_CODEC, "missing-muxer-codec");
  g_object_class_override_property (object_class, PROP_MISSING_FIREWALL_ZONE, "missing-firewall-zone");

  g_object_class_install_property (object_class,
                                   PROP_IP,
                                   g_param_spec_string ("ip", "IP", "IP address",
                                                        NULL,
                                                        G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (object_class,
                                   PROP_AWAITING_PIN,
                                   g_param_spec_boolean ("awaiting-pin", "Awaiting PIN",
                                                         "Whether the stream is holding for an on-screen pairing code",
                                                         FALSE,
                                                         G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

  /**
   * NdLiveSink::closed:
   * @self: The #NdLiveSink that was closed
   *
   * Emitted when the underlying systemd unit becomes inactive or failed.
   * Listeners should remove this sink from any provider lists.
   */
  signals[SIGNAL_CLOSED] =
    g_signal_new ("closed",
                  G_TYPE_FROM_CLASS (klass),
                  G_SIGNAL_RUN_LAST,
                  0,
                  NULL, NULL,
                  NULL,
                  G_TYPE_NONE, 0);

  /**
   * NdLiveSink::pin-required:
   * @self: The #NdLiveSink whose stream needs a pairing code
   *
   * Relayed from the stream subprocess's Stream.PinRequired signal: the
   * receiver is showing a first-time pairing code. The manager forwards this
   * to the client, which prompts and replies via nd_live_sink_provide_pin().
   */
  signals[SIGNAL_PIN_REQUIRED] =
    g_signal_new ("pin-required",
                  G_TYPE_FROM_CLASS (klass),
                  G_SIGNAL_RUN_LAST,
                  0,
                  NULL, NULL,
                  NULL,
                  G_TYPE_NONE, 0);
}

static void
nd_live_sink_init (NdLiveSink *self)
{
  /* Default state is STREAMING for discovered sinks;
   * will be set to DISCONNECTED for new sinks pending start */
  self->state = ND_SINK_STATE_STREAMING;
  self->pending_start = FALSE;
}

/* ---------------------------------------------------------------------- */
/* Async start transient unit                                             */
/* ---------------------------------------------------------------------- */

/* Note: sinks do not watch the systemd bus name themselves. If systemd
 * vanishes, NdLiveProvider keeps them and takes a fresh inventory once it is
 * back, so a per-sink watch (and per-sink Manager proxy) would only duplicate
 * that logic. */

typedef struct
{
  NdLiveSink *sink;
  /* TRUE when monitoring is set up as part of start_stream (the sink
   * still has to transition to STREAMING); FALSE for discovered sinks
   * that are already streaming. */
  gboolean starting;
} StartUnitContext;

static void
start_unit_context_free (StartUnitContext *ctx)
{
  g_clear_object (&ctx->sink);
  g_free (ctx);
}

/* The ERROR state has been visible in the Displays table for a moment; now
 * emit 'closed' so the provider removes the sink. The timeout owns a ref on
 * @user_data (released by its GDestroyNotify). */
static gboolean
emit_closed_after_error_cb (gpointer user_data)
{
  NdLiveSink *self = ND_LIVE_SINK (user_data);

  self->closed_timeout_id = 0;
  g_signal_emit (self, signals[SIGNAL_CLOSED], 0);
  return G_SOURCE_REMOVE;
}

void
nd_live_sink_force_close (NdLiveSink *self)
{
  g_return_if_fail (ND_IS_LIVE_SINK (self));

  /* Removing the pending source drops its ref via the GDestroyNotify; the
   * caller (the provider) still holds one. */
  g_clear_handle_id (&self->closed_timeout_id, g_source_remove);
  g_signal_emit (self, signals[SIGNAL_CLOSED], 0);
}

gboolean
nd_live_sink_has_pending_start (NdLiveSink *self)
{
  return self->pending_start;
}

gboolean
nd_live_sink_is_unit_terminal (NdLiveSink *self)
{
  return self->unit_terminal;
}

void
nd_live_sink_unit_removed (NdLiveSink *self)
{
  self->pending_start = FALSE;
  self->unit_terminal = TRUE;
  g_clear_handle_id (&self->monitor_retry_id, g_source_remove);

  /* A failed unit is collected at once; its error is still being shown and
   * the sink closes when that ends. */
  if (self->closed_timeout_id)
    return;
  nd_live_sink_force_close (self);
}

/* The unit died with an error, or never got going: show ERROR for a moment,
 * then emit 'closed' so the provider removes the sink. The timeout holds a
 * reference. */
static void
nd_live_sink_surface_error (NdLiveSink *self)
{
  self->pending_start = FALSE;
  self->unit_terminal = TRUE;
  g_clear_handle_id (&self->monitor_retry_id, g_source_remove);

  if (self->closed_timeout_id)
    return; /* error death already being surfaced */

  self->state = ND_SINK_STATE_ERROR;
  g_object_notify (G_OBJECT (self), "state");

  /* Let the manager publish the ERROR state (its own idle flush) and give the
   * client a moment to show it before the sink disappears. */
  self->closed_timeout_id =
    g_timeout_add_seconds_full (G_PRIORITY_DEFAULT, 3,
                                emit_closed_after_error_cb,
                                g_object_ref (self),
                                g_object_unref);
}

/* systemd reports a unit whose start job is still queued as "inactive" too. */
static gboolean
unit_has_job (GDBusProxy *unit_proxy)
{
  g_autoptr(GVariant) job = g_dbus_proxy_get_cached_property (unit_proxy, "Job");
  guint32 id = 0;

  if (job && g_variant_is_of_type (job, G_VARIANT_TYPE ("(uo)")))
    g_variant_get (job, "(u&o)", &id, NULL);

  return id != 0;
}

/* Act on the unit's current ActiveState (and pending job) in the proxy cache. */
static void
nd_live_sink_check_unit (NdLiveSink *self)
{
  g_autoptr(GVariant) active = g_dbus_proxy_get_cached_property (self->unit_proxy, "ActiveState");
  const gchar *active_state;
  gboolean errored;

  if (!active || !g_variant_is_of_type (active, G_VARIANT_TYPE_STRING))
    return;

  active_state = g_variant_get_string (active, NULL);

  g_debug ("NdLiveSink: Unit %s ActiveState is %s (current state=%d)",
           self->unit_name, active_state, self->state);

  if (g_strcmp0 (active_state, "failed") != 0 &&
      (g_strcmp0 (active_state, "inactive") != 0 || unit_has_job (self->unit_proxy)))
    return;

  if (self->unit_terminal)
    return; /* death already handled */

  /* A stream that hit a sink error exits non-zero (unit "failed") and flushes
   * State=ERROR before quitting; either signal means this was a failure, not a
   * user-initiated stop or portal cancel. */
  errored = g_strcmp0 (active_state, "failed") == 0 ||
            (self->stream_proxy &&
             (nd_dbus_stream_get_state (self->stream_proxy) & ND_SINK_STATE_ERROR));

  if (errored)
    {
      g_debug ("NdLiveSink: Unit %s died with an error; surfacing it before removal",
               self->unit_name);
      nd_live_sink_surface_error (self);
      return;
    }

  g_debug ("NdLiveSink: Unit %s is dead, emitting 'closed' signal", self->unit_name);

  self->unit_terminal = TRUE;
  self->state = ND_SINK_STATE_DISCONNECTED;
  g_object_notify (G_OBJECT (self), "state");

  g_signal_emit (self, signals[SIGNAL_CLOSED], 0);
}

static void
on_unit_properties_changed (GDBusProxy *proxy,
                            GVariant   *changed,
                            GStrv       invalidated,
                            gpointer    user_data)
{
  NdLiveSink *self = ND_LIVE_SINK (user_data);

  g_autoptr(GVariant) active = g_variant_lookup_value (changed, "ActiveState", NULL);
  g_autoptr(GVariant) job = g_variant_lookup_value (changed, "Job", NULL);

  /* The cache already holds the new values; a finished stop job can arrive on
   * its own, after ActiveState went "inactive". */
  if (active || job)
    nd_live_sink_check_unit (self);
}

/* Relay the stream subprocess's Stream.PinRequired up as our own signal so the
 * manager can surface it to the client. */
static void
on_stream_pin_required (NdDBusStream *stream_proxy,
                        gpointer      user_data)
{
  NdLiveSink *self = ND_LIVE_SINK (user_data);

  g_debug ("NdLiveSink: stream for %s is requesting a pairing code",
           self->uuid ? self->uuid : "(unknown)");
  g_signal_emit (self, signals[SIGNAL_PIN_REQUIRED], 0);
}

/* Mirror the stream proxy's awaiting-pin into our own property so a client that
 * connects mid-pairing sees it in the manager's Displays table and can prompt.
 * (The one-shot pin-required signal reaches only clients present when it fired.) */
static void
on_stream_awaiting_pin_notify (GObject    *obj,
                               GParamSpec *pspec,
                               gpointer    user_data)
{
  NdLiveSink *self = ND_LIVE_SINK (user_data);
  gboolean awaiting = nd_dbus_stream_get_awaiting_pin (ND_DBUS_STREAM (obj));

  if (self->awaiting_pin == awaiting)
    return;

  self->awaiting_pin = awaiting;
  g_object_notify (G_OBJECT (self), "awaiting-pin");
}

static void
on_stream_proxy_ready (GObject      *source,
                       GAsyncResult *res,
                       gpointer      user_data)
{
  NdLiveSink *self = user_data; /* owns a ref taken for this async call */

  g_autoptr(GError) error = NULL;
  NdDBusStream *proxy = nd_dbus_stream_proxy_new_for_bus_finish (res, &error);

  if (!proxy)
    {
      g_debug ("NdLiveSink: no stream proxy for %s (%s); pairing prompts unavailable",
               self->unit_name ? self->unit_name : "(null)",
               error ? error->message : "unknown");
      g_object_unref (self);
      return;
    }

  self->stream_proxy = proxy;
  g_signal_connect (self->stream_proxy, "pin-required",
                    G_CALLBACK (on_stream_pin_required), self);
  g_signal_connect (self->stream_proxy, "notify::awaiting-pin",
                    G_CALLBACK (on_stream_awaiting_pin_notify), self);

  /* Mirror the initial awaiting-pin state for the read-only property (used by a
   * client that connects mid-pairing); notify::awaiting-pin tracks changes. */
  self->awaiting_pin = nd_dbus_stream_get_awaiting_pin (self->stream_proxy);

  /* Catch-up latch: the stream may already be awaiting a code (e.g. this is a
   * freshly (re)started daemon attaching to a stream that raised the one-shot
   * PinRequired before this proxy existed). The proxy loads properties on
   * creation, so relay the live "pin-required" signal now if the latch is set. */
  if (self->awaiting_pin)
    {
      g_debug ("NdLiveSink: stream %s was already awaiting a pairing code",
               self->unit_name ? self->unit_name : "(null)");
      g_signal_emit (self, signals[SIGNAL_PIN_REQUIRED], 0);
    }

  g_object_unref (self);
}

static void schedule_get_unit (NdLiveSink *self,
                               gboolean    starting);

static void
on_unit_proxy_ready (GObject      *source,
                     GAsyncResult *res,
                     gpointer      user_data)
{
  StartUnitContext *ctx = user_data;
  NdLiveSink *self = ctx->sink;

  g_autoptr(GError) error = NULL;

  GDBusProxy *unit_proxy = g_dbus_proxy_new_for_bus_finish (res, &error);

  if (self->unit_terminal)
    {
      g_clear_object (&unit_proxy);
      start_unit_context_free (ctx);
      return;
    }

  /* A re-check after UnitRemoved replaces the proxy of the same unit path. */
  if (self->unit_proxy)
    {
      g_signal_handlers_disconnect_by_data (self->unit_proxy, self);
      g_clear_object (&self->unit_proxy);
    }
  self->unit_proxy = unit_proxy;

  if (!self->unit_proxy)
    {
      g_warning ("NdLiveSink: Failed to create unit proxy: %s",
                 error ? error->message : "unknown");
      /* Stream anyway, and keep trying to set up the death watch. */
      schedule_get_unit (self, FALSE);
    }

  /* Also a start whose lookup was redone by confirm_unit (which does not
   * know it is starting) while the sink still waits for it. */
  if ((ctx->starting || self->state == ND_SINK_STATE_WAIT_STREAMING) &&
      !self->stop_requested)
    {
      /* Set state to streaming BEFORE connecting to property changes.
       * This ensures we're in STREAMING state when we start receiving
       * ActiveState notifications, so we can properly detect when the
       * unit becomes inactive. */
      self->state = ND_SINK_STATE_STREAMING;
      self->pending_start = FALSE;
      g_object_notify (G_OBJECT (self), "state");

      g_debug ("NdLiveSink: Stream started for %s", self->uuid);
    }

  /* Now connect to property changes - any "inactive" notification
   * received will be from actual unit death, not stale cache. */
  if (self->unit_proxy)
    {
      g_signal_connect (self->unit_proxy,
                        "g-properties-changed",
                        G_CALLBACK (on_unit_properties_changed),
                        self);
      /* A unit may already be terminal before this proxy is ready. The
       * initial property cache is authoritative for this exact unit path. */
      nd_live_sink_check_unit (self);
    }

  /* Also proxy the stream's own Stream object so we can relay its pairing
   * prompt (PinRequired) up to the manager and forward the code back down.
   * The bus name mirrors the object path's last segment:
   * .../stream_XXXX -> org.gnome.NetworkDisplays.stream_XXXX. */
  if (!self->stop_requested && !self->unit_terminal &&
      self->stream_path && *self->stream_path && !self->stream_proxy)
    {
      const gchar *suffix = g_strrstr (self->stream_path, "/");

      if (suffix && suffix[1])
        {
          g_autofree gchar *bus_name =
            g_strdup_printf ("org.gnome.NetworkDisplays.%s", suffix + 1);

          nd_dbus_stream_proxy_new_for_bus (G_BUS_TYPE_SESSION,
                                            G_DBUS_PROXY_FLAGS_NONE,
                                            bus_name,
                                            self->stream_path,
                                            NULL,
                                            on_stream_proxy_ready,
                                            g_object_ref (self));
        }
    }

  start_unit_context_free (ctx);
}

static void
on_get_unit_finished (GObject      *source,
                      GAsyncResult *res,
                      gpointer      user_data)
{
  StartUnitContext *ctx = user_data;
  NdLiveSink *self = ctx->sink;

  g_autoptr(GError) error = NULL;
  g_autofree gchar *object_path = NULL;

  if (!nd_dbus_org_freedesktop_systemd1_manager_call_get_unit_finish (
        ND_DBUS_ORG_FREEDESKTOP_SYSTEMD1_MANAGER (source),
        &object_path,
        res,
        &error))
    {
      g_warning ("NdLiveSink: Failed to get unit object path for %s: %s",
                 self->unit_name ? self->unit_name : "(null)",
                 error ? error->message : "no error");

      g_autofree gchar *remote = g_dbus_error_get_remote_error (error);

      if (g_strcmp0 (remote, "org.freedesktop.systemd1.NoSuchUnit") != 0 &&
          !g_error_matches (error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_OBJECT))
        {
          /* A timeout or bus error is not proof the unit is absent: keep the
           * state, and the attempt inhibiting discovery, and ask again. */
          if (!self->unit_terminal)
            schedule_get_unit (self, ctx->starting);
        }
      else if (self->state == ND_SINK_STATE_STREAMING && !ctx->starting)
        {
          /* A running stream's unit has gone: it ended. */
          self->state = ND_SINK_STATE_DISCONNECTED;
          g_object_notify (G_OBJECT (self), "state");
          nd_live_sink_unit_removed (self);
        }
      else
        nd_live_sink_surface_error (self); /* never got going */

      start_unit_context_free (ctx);
      return;
    }

  self->monitor_retries = 0;

  g_debug ("NdLiveSink: Got unit object path %s for %s",
           object_path, self->unit_name);

  /* Create unit proxy for monitoring asynchronously.
   * This avoids caching stale properties from a previous unit instance. */
  g_dbus_proxy_new_for_bus (
    G_BUS_TYPE_SESSION,
    G_DBUS_PROXY_FLAGS_NONE,
    NULL,
    "org.freedesktop.systemd1",
    object_path,
    "org.freedesktop.systemd1.Unit",
    NULL,
    on_unit_proxy_ready,
    ctx);
}

static gboolean
retry_get_unit_cb (gpointer user_data)
{
  NdLiveSink *self = ND_LIVE_SINK (user_data);
  StartUnitContext *ctx;

  self->monitor_retry_id = 0;
  if (self->unit_terminal || !self->systemd_proxy)
    return G_SOURCE_REMOVE;

  ctx = g_new0 (StartUnitContext, 1);
  ctx->sink = g_object_ref (self);
  ctx->starting = self->monitor_starting;

  nd_dbus_org_freedesktop_systemd1_manager_call_get_unit (
    self->systemd_proxy, self->unit_name, NULL, on_get_unit_finished, ctx);
  return G_SOURCE_REMOVE;
}

static void
schedule_get_unit (NdLiveSink *self, gboolean starting)
{
  guint delay;

  if (self->monitor_retry_id)
    return;

  /* 1, 2, 4 … 30 s: systemd may be busy for a while (a daemon-reload, say). */
  delay = MIN (30u, 1u << MIN (self->monitor_retries, 5u));
  self->monitor_retries = MIN (self->monitor_retries + 1, 5u);
  self->monitor_starting = starting;
  self->monitor_retry_id = g_timeout_add_seconds (delay, retry_get_unit_cb, self);
}

void
nd_live_sink_confirm_unit (NdLiveSink *self)
{
  g_return_if_fail (ND_IS_LIVE_SINK (self));

  if (self->unit_terminal || self->pending_start || !self->systemd_proxy)
    return;

  /* Look the unit up again: absent means gone, present means a fresh proxy
   * (and a fresh look at its state). */
  g_clear_handle_id (&self->monitor_retry_id, g_source_remove);
  self->monitor_retries = 0;
  self->monitor_starting = FALSE;
  retry_get_unit_cb (self);
}

static void
on_start_transient_unit_finished (GObject      *source,
                                  GAsyncResult *res,
                                  gpointer      user_data)
{
  StartUnitContext *ctx = user_data;
  NdLiveSink *self = ctx->sink;

  g_autoptr(GError) error = NULL;
  g_autofree gchar *job = NULL;

  self->pending_start = FALSE;
  if (!nd_dbus_org_freedesktop_systemd1_manager_call_start_transient_unit_finish (
        ND_DBUS_ORG_FREEDESKTOP_SYSTEMD1_MANAGER (source),
        &job,
        res,
        &error))
    {
      g_warning ("NdLiveSink: StartTransientUnit failed for %s: %s",
                 self->unit_name ? self->unit_name : "(null)",
                 error ? error->message : "unknown");
      self->state = ND_SINK_STATE_ERROR;
      g_object_notify (G_OBJECT (self), "state");
      ctx->starting = FALSE;
      nd_dbus_org_freedesktop_systemd1_manager_call_get_unit (
        self->systemd_proxy, self->unit_name, NULL, on_get_unit_finished, ctx);
      return;
    }

  if (self->stop_requested)
    nd_sink_stop_stream (ND_SINK (self)); /* Cancel a start accepted after Stop. */

  g_debug ("NdLiveSink: StartTransientUnit succeeded for %s, job=%s",
           self->unit_name, job ? job : "(none)");

  /* Now get the unit object path */
  nd_dbus_org_freedesktop_systemd1_manager_call_get_unit (
    self->systemd_proxy,
    self->unit_name,
    NULL,
    on_get_unit_finished,
    ctx);
}

/* Set up ActiveState monitoring for a unit that is already running
 * (sink discovered by NdLiveProvider). Emits 'closed' when the unit
 * goes inactive/failed, same as the start_stream path. */
static void
nd_live_sink_monitor_unit (NdLiveSink *self)
{
  StartUnitContext *ctx;

  if (!self->systemd_proxy || self->unit_proxy)
    return;

  ctx = g_new0 (StartUnitContext, 1);
  ctx->sink = g_object_ref (self);
  ctx->starting = FALSE;

  nd_dbus_org_freedesktop_systemd1_manager_call_get_unit (
    self->systemd_proxy,
    self->unit_name,
    NULL,
    on_get_unit_finished,
    ctx);
}

/* ---------------------------------------------------------------------- */
/* NdSink interface                                                       */
/* ---------------------------------------------------------------------- */

static NdSink *
nd_live_sink_start_stream (NdSink *sink)
{
  NdLiveSink *self = ND_LIVE_SINK (sink);

  /* If already streaming, nothing to do */
  if (self->state == ND_SINK_STATE_STREAMING)
    {
      g_debug ("NdLiveSink: start_stream called but already streaming for %s",
               self->uuid);
      return g_object_ref (sink);
    }

  /* If we don't have a URI, we can't start a new stream */
  if (!self->uri || !*self->uri)
    {
      g_warning ("NdLiveSink: start_stream called but no URI for %s", self->uuid);
      nd_live_sink_unit_removed (self); /* No start request was issued. */
      return g_object_ref (sink);
    }

  if (!self->systemd_proxy)
    {
      g_warning ("NdLiveSink: start_stream called but no systemd proxy for %s",
                 self->uuid);
      nd_live_sink_unit_removed (self); /* No start request was issued. */
      return g_object_ref (sink);
    }

  g_debug ("NdLiveSink: Starting transient unit %s for %s",
           self->unit_name, self->uuid);

  self->state = ND_SINK_STATE_WAIT_STREAMING;
  g_object_notify (G_OBJECT (self), "state");

  GVariant *properties = build_properties (self->uuid,
                                           self->uri,
                                           self->display_name,
                                           self->ip_address,
                                           self->p2p_mac,
                                           self->matches,
                                           self->protocol,
                                           self->unit_name,
                                           self->width,
                                           self->height,
                                           self->frequency);

  GVariant *aux = build_aux ();

  StartUnitContext *ctx = g_new0 (StartUnitContext, 1);
  ctx->sink = g_object_ref (self);
  ctx->starting = TRUE;

  nd_dbus_org_freedesktop_systemd1_manager_call_start_transient_unit (
    self->systemd_proxy,
    self->unit_name,
    "replace",
    properties,
    aux,
    NULL,
    on_start_transient_unit_finished,
    ctx);

  return g_object_ref (sink);
}

/* A StopUnit in flight. It holds the sink weakly: retries end with the sink. */
typedef struct
{
  GWeakRef sink;
  gchar   *unit_name;
  guint    attempt;
} StopUnitRequest;

static void
stop_unit_request_free (StopUnitRequest *req)
{
  g_weak_ref_clear (&req->sink);
  g_free (req->unit_name);
  g_free (req);
}

static void send_stop_unit (NdLiveSink      *self,
                            StopUnitRequest *req);

static gboolean
retry_stop_unit_cb (gpointer user_data)
{
  StopUnitRequest *req = user_data;

  g_autoptr(NdLiveSink) self = g_weak_ref_get (&req->sink);

  if (!self || self->unit_terminal || !self->systemd_proxy)
    stop_unit_request_free (req);
  else
    send_stop_unit (self, req);
  return G_SOURCE_REMOVE;
}

static void
on_stop_unit_finished (GObject      *source,
                       GAsyncResult *res,
                       gpointer      user_data)
{
  StopUnitRequest *req = user_data;

  g_autoptr(GError) error = NULL;
  g_autofree gchar *job = NULL;

  if (!nd_dbus_org_freedesktop_systemd1_manager_call_stop_unit_finish (
        ND_DBUS_ORG_FREEDESKTOP_SYSTEMD1_MANAGER (source),
        &job,
        res,
        &error))
    {
      g_autofree gchar *remote = g_dbus_error_get_remote_error (error);

      g_warning ("NdLiveSink: Error stopping unit %s: %s",
                 req->unit_name, error ? error->message : "unknown error");

      /* A retired sink is out of the display list, so nobody could ask again:
       * keep asking until the unit is gone (its death watch ends this). */
      if (g_strcmp0 (remote, "org.freedesktop.systemd1.NoSuchUnit") != 0 &&
          !g_error_matches (error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_OBJECT))
        {
          guint delay = MIN (30u, 1u << MIN (req->attempt, 5u));

          req->attempt++;
          g_timeout_add_seconds (delay, retry_stop_unit_cb, req);
          return;
        }
    }
  else
    g_debug ("NdLiveSink: StopUnit request for %s returned job %s",
             req->unit_name, job ? job : "(none)");

  stop_unit_request_free (req);
}

static void
send_stop_unit (NdLiveSink *self, StopUnitRequest *req)
{
  /* Don't block the daemon main loop on the systemd round trip. */
  nd_dbus_org_freedesktop_systemd1_manager_call_stop_unit (
    self->systemd_proxy,
    req->unit_name,
    "replace",
    NULL,
    on_stop_unit_finished,
    req);
}

static void
nd_live_sink_stop_stream (NdSink *sink)
{
  NdLiveSink *self = ND_LIVE_SINK (sink);
  StopUnitRequest *req;

  self->stop_requested = TRUE;

  if (!self->unit_name || !*self->unit_name)
    {
      g_warning ("NdLiveSink: stop_stream called but no unit_name");
      return;
    }

  if (!self->systemd_proxy)
    {
      g_warning ("NdLiveSink: stop_stream called but no systemd proxy for %s",
                 self->uuid);
      return;
    }

  g_debug ("NdLiveSink: stopping unit %s for %s", self->unit_name, self->uuid);

  req = g_new0 (StopUnitRequest, 1);
  g_weak_ref_init (&req->sink, self);
  req->unit_name = g_strdup (self->unit_name);
  send_stop_unit (self, req);
}

static gchar *
nd_live_sink_to_uri (NdSink *sink)
{
  /* Live sinks don't support URI serialization */
  return NULL;
}

static void
nd_live_sink_sink_iface_init (NdSinkIface *iface)
{
  iface->start_stream = nd_live_sink_start_stream;
  iface->stop_stream = nd_live_sink_stop_stream;
  iface->to_uri = nd_live_sink_to_uri;
}

/* ---------------------------------------------------------------------- */
/* Public API                                                             */
/* ---------------------------------------------------------------------- */

/* Create a unique unit name suffix combining sink UUID prefix and current time.
 * This avoids unit collisions when re-streaming to the same sink before
 * the previous unit has fully stopped. */
static gchar *
make_unique_unit_name (const gchar *uuid)
{
  gchar shortid[9];
  gint64 time_us;
  guint32 time_suffix;

  make_shortid (uuid, shortid);

  /* Use lower 20 bits of microsecond time for uniqueness within same sink */
  time_us = g_get_monotonic_time ();
  time_suffix = (guint32) (time_us & 0xFFFFF);

  return g_strdup_printf ("network-displays-stream-%s-%05x.service",
                          shortid, time_suffix);
}

NdLiveSink *
nd_live_sink_new (const gchar                         *uuid,
                  const gchar                         *display_name,
                  const gchar                         *ip_address,
                  const gchar                         *p2p_mac,
                  guint32                              protocol,
                  const gchar                         *unit_name,
                  const gchar                         *stream_instance,
                  const gchar * const                 *matches,
                  NdDBusOrgFreedesktopSystemd1Manager *systemd_proxy)
{
  NdLiveSink *self;

  g_return_val_if_fail (uuid != NULL && *uuid != '\0', NULL);
  g_return_val_if_fail (unit_name != NULL && *unit_name != '\0', NULL);

  self = g_object_new (ND_TYPE_LIVE_SINK, NULL);

  self->uuid = g_strdup (uuid);
  /* Leave it empty rather than inventing a name here: the daemon has no UI
  * locale, and every client already substitutes its own translated one. */
  self->display_name = g_strdup (display_name ? display_name : "");
  self->ip_address = g_strdup (ip_address);
  self->p2p_mac = g_strdup (p2p_mac);
  self->protocol = protocol;
  self->unit_name = g_strdup (unit_name);
  self->stream_path = make_stream_path (uuid, stream_instance);

  /* The display's own matches, so the stream groups with it again. */
  if (matches && matches[0])
    {
      self->matches = g_ptr_array_new_with_free_func (g_free);
      for (guint i = 0; matches[i]; i++)
        g_ptr_array_add (self->matches, g_strdup (matches[i]));
    }

  if (systemd_proxy)
    self->systemd_proxy = g_object_ref (systemd_proxy);

  /* Watch the unit's ActiveState so we emit 'closed' when it dies */
  nd_live_sink_monitor_unit (self);

  g_debug ("NdLiveSink: created sink for uuid=%s, unit=%s, stream_path=%s, p2p_mac=%s",
           self->uuid, self->unit_name, self->stream_path,
           self->p2p_mac ? self->p2p_mac : "(none)");

  return self;
}

/* Fetch an optional string property that is not part of the NdSink
 * interface (e.g. "ip", "p2p-mac"); returns NULL when the sink type
 * doesn't provide it. */
static gchar *
get_optional_string_property (NdSink *sink, const gchar *name)
{
  gchar *value = NULL;

  if (g_object_class_find_property (G_OBJECT_GET_CLASS (sink), name))
    g_object_get (sink, name, &value, NULL);

  return value;
}

/**
 * nd_live_sink_new_for_sink:
 * @sink: The source sink to wrap
 * @systemd_proxy: The systemd1 Manager proxy
 * @width: Desired width (0 for auto)
 * @height: Desired height (0 for auto)
 * @frequency: Desired refresh rate (0 for auto)
 *
 * Creates a new NdLiveSink that wraps another sink for streaming.
 * The sink will be in DISCONNECTED state; call nd_sink_start_stream()
 * to start the transient systemd unit.
 *
 * Returns: (transfer full): A new NdLiveSink
 */
NdLiveSink *
nd_live_sink_new_for_sink (NdSink                              *sink,
                           NdDBusOrgFreedesktopSystemd1Manager *systemd_proxy,
                           guint                                width,
                           guint                                height,
                           gdouble                              frequency)
{
  NdLiveSink *self;
  g_autofree gchar *uuid = NULL;
  g_autofree gchar *display_name = NULL;
  g_autofree gchar *ip_address = NULL;
  g_autofree gchar *p2p_mac = NULL;

  g_autoptr(GPtrArray) source_matches = NULL;
  g_autofree gchar *uri = NULL;
  NdSink *source = sink;
  gint protocol = 0;

  g_return_val_if_fail (ND_IS_SINK (sink), NULL);
  g_return_val_if_fail (systemd_proxy != NULL, NULL);

  /* A display can still have a live sink selected (an errored one, shown for
   * a moment), which has no URI to stream to: start from the discovery sink
   * that would be selected without it. */
  if (ND_IS_META_SINK (sink))
    source = nd_meta_sink_get_best_sink_excluding (ND_META_SINK (sink), ND_TYPE_LIVE_SINK);

  /* "uuid", "display-name", "matches" and "protocol" are declared on the
   * NdSink interface, so every sink implementation has them. */
  g_object_get (sink,
                "uuid", &uuid,
                "display-name", &display_name,
                "matches", &source_matches,
                NULL);

  if (!uuid || !*uuid)
    {
      g_warning ("NdLiveSink: Cannot create live sink - source sink has no UUID");
      return NULL;
    }

  uri = source ? nd_sink_to_uri (source) : NULL;
  if (!uri || !*uri)
    {
      g_warning ("NdLiveSink: Cannot create live sink - no reachable sink for %s", uuid);
      return NULL;
    }

  g_object_get (source, "protocol", &protocol, NULL);
  ip_address = get_optional_string_property (source, "ip");
  p2p_mac = get_optional_string_property (source, "p2p-mac");

  self = g_object_new (ND_TYPE_LIVE_SINK, NULL);

  self->uuid = g_strdup (uuid);
  /* Leave it empty rather than inventing a name here: the daemon has no UI
  * locale, and every client already substitutes its own translated one. */
  self->display_name = g_strdup (display_name ? display_name : "");
  self->ip_address = g_strdup (ip_address);
  self->p2p_mac = g_strdup (p2p_mac);
  self->protocol = protocol;
  self->uri = g_steal_pointer (&uri);

  /* Copy source sink's matches so we group with the original protocol sink */
  if (source_matches && source_matches->len > 0)
    {
      self->matches = g_ptr_array_new_with_free_func (g_free);
      for (guint i = 0; i < source_matches->len; i++)
        g_ptr_array_add (self->matches, g_strdup (g_ptr_array_index (source_matches, i)));

      g_debug ("NdLiveSink: inherited %u matches from source sink", source_matches->len);
    }

  self->unit_name = make_unique_unit_name (uuid);

  /* Same derivation as build_properties' ND_STREAM_INSTANCE so the
   * stream process and this path agree on the D-Bus identity. */
  g_autofree gchar *instance = nd_stream_instance_from_unit_name (self->unit_name);
  self->stream_path = make_stream_path (uuid, instance);

  self->systemd_proxy = g_object_ref (systemd_proxy);

  /* Resolution (0 = auto) */
  self->width = width;
  self->height = height;
  self->frequency = frequency;

  /* New sinks start in DISCONNECTED state until start_stream is called */
  self->state = ND_SINK_STATE_DISCONNECTED;
  self->pending_start = TRUE;

  g_debug ("NdLiveSink: created new sink for streaming uuid=%s, unit=%s, uri=%s, p2p_mac=%s, res=%ux%u@%.0f",
           self->uuid, self->unit_name, self->uri ? self->uri : "(null)",
           self->p2p_mac ? self->p2p_mac : "(none)",
           self->width, self->height, self->frequency);

  return self;
}

const gchar *
nd_live_sink_get_unit_name (NdLiveSink *self)
{
  g_return_val_if_fail (ND_IS_LIVE_SINK (self), NULL);
  return self->unit_name;
}

const gchar *
nd_live_sink_get_stream_path (NdLiveSink *self)
{
  g_return_val_if_fail (ND_IS_LIVE_SINK (self), NULL);
  return self->stream_path;
}

static void
on_stream_provide_pin_done (GObject      *source,
                            GAsyncResult *res,
                            gpointer      user_data)
{
  g_autoptr(GError) error = NULL;

  if (!nd_dbus_stream_call_provide_pin_finish (ND_DBUS_STREAM (source), res, &error))
    g_warning ("NdLiveSink: forwarding the pairing code to the stream failed: %s",
               error ? error->message : "unknown");
}

/* Forward a pairing code the client supplied down to the stream subprocess.
 * Fire-and-forget: nd_ap_sink_provide_pin only resumes the pairing state
 * machine, so there is no result to wait on. */
void
nd_live_sink_provide_pin (NdLiveSink  *self,
                          const gchar *pin)
{
  g_return_if_fail (ND_IS_LIVE_SINK (self));

  if (!self->stream_proxy)
    {
      g_warning ("NdLiveSink: ProvidePin for %s but the stream proxy is not ready",
                 self->unit_name ? self->unit_name : "(null)");
      return;
    }

  nd_dbus_stream_call_provide_pin (self->stream_proxy,
                                   pin ? pin : "",
                                   NULL,
                                   on_stream_provide_pin_done,
                                   NULL);
}
