/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "gnome-network-displays-config.h"
#include "daemon/nd-live-provider.h"
#include "daemon/nd-live-sink.h"
#include "nd-dbus-systemd.h"
#include "nd-systemd-helpers.h"

/**
 * NdLiveProvider:
 *
 * Discovers running network-displays-stream systemd transient units
 * and exposes them as NdLiveSink instances. This allows the daemon to
 * recover existing streams after a restart.
 *
 * When a unit becomes inactive/failed, the corresponding sink is removed.
 */

struct _NdLiveProvider
{
  GObject                              parent_instance;

  gboolean                             discover;
  gboolean                             ready;
  gboolean                             busy;
  guint                                retry_id;
  guint                                retry_count;

  NdDBusOrgFreedesktopSystemd1Manager *systemd_proxy;
  guint                                systemd_name_watch_id;

  GPtrArray                           *sinks; /* element-type: NdLiveSink */

  /* Sinks whose stream was stopped: no longer listed, but their unit runs
   * until systemd reports it gone. element-type: NdLiveSink */
  GPtrArray *stopping;

  /* The inventory run in flight, if any */
  GCancellable *inventory_cancellable;
};

enum {
  PROP_DISCOVER = 1,
  PROP_READY,
  PROP_BUSY,
  PROP_LAST,
};

static void nd_live_provider_provider_iface_init (NdProviderIface *iface);
static GList * nd_live_provider_provider_get_sinks (NdProvider *provider);

G_DEFINE_TYPE_EXTENDED (NdLiveProvider, nd_live_provider, G_TYPE_OBJECT, 0,
                        G_IMPLEMENT_INTERFACE (ND_TYPE_PROVIDER,
                                               nd_live_provider_provider_iface_init);
                       )

static void on_sink_closed (NdLiveSink     *sink,
                            NdLiveProvider *self);

/* Busy while any tracked unit, listed or stopping, may still be running. */
static void
update_busy (NdLiveProvider *self)
{
  gboolean busy = FALSE;

  for (guint i = 0; !busy && i < self->sinks->len; i++)
    busy = !nd_live_sink_is_unit_terminal (g_ptr_array_index (self->sinks, i));
  for (guint i = 0; !busy && i < self->stopping->len; i++)
    busy = !nd_live_sink_is_unit_terminal (g_ptr_array_index (self->stopping, i));

  if (self->busy == busy)
    return;
  self->busy = busy;
  g_object_notify (G_OBJECT (self), "busy");
}

/* The tracked sink (listed or stopping) for systemd unit @name, if any. */
static NdLiveSink *
nd_live_provider_find_unit (NdLiveProvider *self, const gchar *name)
{
  GPtrArray *tracked[] = { self->sinks, self->stopping };

  for (guint t = 0; t < G_N_ELEMENTS (tracked); t++)
    for (guint i = 0; i < tracked[t]->len; i++)
      {
        NdLiveSink *sink = g_ptr_array_index (tracked[t], i);

        if (g_strcmp0 (nd_live_sink_get_unit_name (sink), name) == 0)
          return sink;
      }

  return NULL;
}

static void
on_sink_state_changed (NdLiveSink *sink, GParamSpec *pspec, NdLiveProvider *self)
{
  update_busy (self);
}

/* Start tracking @sink (a new reference is taken by the caller's array). */
static void
track_sink (NdLiveProvider *self, NdLiveSink *sink)
{
  g_signal_connect_object (sink, "closed", G_CALLBACK (on_sink_closed), self, 0);
  g_signal_connect_object (sink, "notify::state", G_CALLBACK (on_sink_state_changed), self, 0);
}

/* ---------------------------------------------------------------------- */
/* Systemd enumeration                                                     */
/* ---------------------------------------------------------------------- */

static void
set_ready (NdLiveProvider *self, gboolean ready)
{
  if (self->ready == ready)
    return;
  self->ready = ready;
  g_object_notify (G_OBJECT (self), "ready");
}

static void nd_live_provider_enumerate_streams (NdLiveProvider *self);

static void
nd_live_provider_cancel_inventory (NdLiveProvider *self)
{
  g_cancellable_cancel (self->inventory_cancellable);
  g_clear_object (&self->inventory_cancellable);
}

static gboolean
retry_inventory (gpointer data)
{
  NdLiveProvider *self = data;

  self->retry_id = 0;
  nd_live_provider_enumerate_streams (self);
  return G_SOURCE_REMOVE;
}

static void
schedule_inventory_retry (NdLiveProvider *self)
{
  if (self->systemd_proxy && !self->retry_id)
    {
      /* Recover with the same owner after any outage. Back off to at most one
       * inventory request per 30s, and saturate the long-lived retry counter. */
      guint delay = MIN (30u, 2u << MIN (self->retry_count / 3, 4u));
      self->retry_count = MIN (self->retry_count + 1, 12u);
      self->retry_id = g_timeout_add_seconds_full (G_PRIORITY_DEFAULT, delay,
                                                   retry_inventory, self, NULL);
    }
}

/* One inventory run: ListUnitsByPatterns, then the Environment of every unit
 * not tracked yet. Starting another run, losing systemd or finalizing cancels
 * it, and a cancelled run never touches the provider. */
typedef struct
{
  NdLiveProvider *self;
  GCancellable   *cancellable;
  GHashTable     *present;     /* names of units that may be running */
  GPtrArray      *candidates;  /* tracked sinks the snapshot can prove gone */
  guint           pending;     /* calls still running, plus one for the list */
  gboolean        listed;
  gboolean        complete;
} Inventory;

typedef struct
{
  Inventory *inventory;
  gchar     *name;
  gchar      shortid[9];
} InventoryUnit;

static void
inventory_free (Inventory *inventory)
{
  g_clear_object (&inventory->cancellable);
  g_clear_pointer (&inventory->present, g_hash_table_unref);
  g_clear_pointer (&inventory->candidates, g_ptr_array_unref);
  g_free (inventory);
}

static gboolean
nd_live_provider_tracks (NdLiveProvider *self, NdLiveSink *sink)
{
  return g_ptr_array_find (self->sinks, sink, NULL) ||
         g_ptr_array_find (self->stopping, sink, NULL);
}

static void
inventory_finish (Inventory *inventory)
{
  NdLiveProvider *self = inventory->self;

  if (g_cancellable_is_cancelled (inventory->cancellable))
    {
      inventory_free (inventory);
      return;
    }

  if (self->inventory_cancellable == inventory->cancellable)
    g_clear_object (&self->inventory_cancellable);

  if (!inventory->listed)
    {
      schedule_inventory_retry (self);
      inventory_free (inventory);
      return;
    }

  /* A complete systemd snapshot also resolves units that disappeared while
   * its bus owner was unavailable. Only sinks that were tracked, and past
   * their start, when the snapshot was asked for can be proven gone by it. */
  for (guint i = 0; i < inventory->candidates->len; i++)
    {
      NdLiveSink *sink = g_ptr_array_index (inventory->candidates, i);

      if (nd_live_provider_tracks (self, sink) &&
          !nd_live_sink_has_pending_start (sink) &&
          !g_hash_table_contains (inventory->present, nd_live_sink_get_unit_name (sink)))
        nd_live_sink_unit_removed (sink);
    }

  set_ready (self, inventory->complete);
  if (inventory->complete)
    self->retry_count = 0;
  else
    schedule_inventory_retry (self);
  g_debug ("NdLiveProvider: stream enumeration complete, %u sinks", self->sinks->len);

  inventory_free (inventory);
}

static void
inventory_done (Inventory *inventory)
{
  if (--inventory->pending == 0)
    inventory_finish (inventory);
}

/* Track the unit, now that its Environment is known. */
static void
inventory_add_unit (Inventory     *inventory,
                    InventoryUnit *unit,
                    GVariant      *env_reply)
{
  NdLiveProvider *self = inventory->self;

  g_autoptr(GVariant) env_var = NULL;
  g_variant_get (env_reply, "(v)", &env_var);

  g_auto(GStrv) envp = g_variant_dup_strv (env_var, NULL);

  g_autofree gchar *meta_ip           = nd_env_get_value (envp, "ND_IP");
  g_autofree gchar *meta_p2pmac       = nd_env_get_value (envp, "ND_P2PMAC");
  g_autofree gchar *meta_display_name = nd_env_get_value (envp, "ND_DISPLAY_NAME");
  g_autofree gchar *meta_protocol_str = nd_env_get_value (envp, "ND_PROTOCOL");
  g_autofree gchar *meta_stream_id    = nd_env_get_value (envp, "ND_STREAM_ID");
  g_autofree gchar *meta_instance     = nd_env_get_value (envp, "ND_STREAM_INSTANCE");
  g_autofree gchar *meta_matches      = nd_env_get_value (envp, "ND_MATCHES");
  g_auto(GStrv) matches = meta_matches && *meta_matches ?
                          g_strsplit (meta_matches, "\t", -1) : NULL;

  guint32 meta_protocol = 0;
  if (meta_protocol_str)
    meta_protocol = (guint32) g_ascii_strtoll (meta_protocol_str, NULL, 10);

  g_debug ("NdLiveProvider: unit %s metadata: ip=%s, p2pmac=%s, name=%s, protocol=%u, stream_id=%s",
           unit->name,
           meta_ip ? meta_ip : "(none)",
           meta_p2pmac ? meta_p2pmac : "(none)",
           meta_display_name ? meta_display_name : "(none)",
           meta_protocol,
           meta_stream_id ? meta_stream_id : "(none)");

  /* Build UUID: prefer stream_id if available, otherwise construct from shortid + p2pmac */
  g_autofree gchar *uuid = NULL;
  if (meta_stream_id && *meta_stream_id)
    uuid = g_strdup (meta_stream_id);
  else if (meta_p2pmac && *meta_p2pmac)
    uuid = g_strdup_printf ("%s-%s", unit->shortid, meta_p2pmac);
  else
    {
      inventory->complete = FALSE;
      g_debug ("NdLiveProvider: cannot build UUID for unit %s", unit->name);
      return;
    }

  /* The sink watches its own unit's ActiveState and emits 'closed' when the
   * unit dies, as freshly started sinks do. */
  NdLiveSink *sink = nd_live_sink_new (uuid,
                                       meta_display_name,
                                       meta_ip,
                                       meta_p2pmac,
                                       meta_protocol,
                                       unit->name,
                                       meta_instance,
                                       (const gchar * const *) matches,
                                       self->systemd_proxy);

  track_sink (self, sink);
  g_ptr_array_add (self->sinks, sink);
  g_signal_emit_by_name (self, "sink-added", sink);
  update_busy (self);

  g_debug ("NdLiveProvider: emitted sink-added for %s", uuid);
}

static void
on_unit_environment (GObject      *source,
                     GAsyncResult *res,
                     gpointer      user_data)
{
  InventoryUnit *unit = user_data;
  Inventory *inventory = unit->inventory;

  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) env_reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), res, &error);

  if (g_cancellable_is_cancelled (inventory->cancellable))
    ;
  else if (!env_reply)
    {
      inventory->complete = FALSE;
      g_warning ("NdLiveProvider: Failed to read Environment of %s: %s",
                 unit->name, error ? error->message : "no error");
    }
  else if (!nd_live_provider_find_unit (inventory->self, unit->name))
    inventory_add_unit (inventory, unit, env_reply);

  g_free (unit->name);
  g_free (unit);
  inventory_done (inventory);
}

static void
on_list_units (GObject      *source,
               GAsyncResult *res,
               gpointer      user_data)
{
  Inventory *inventory = user_data;
  NdLiveProvider *self = inventory->self;

  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) units = NULL;

  if (!nd_dbus_org_freedesktop_systemd1_manager_call_list_units_by_patterns_finish (
        ND_DBUS_ORG_FREEDESKTOP_SYSTEMD1_MANAGER (source), &units, res, &error))
    {
      if (!g_cancellable_is_cancelled (inventory->cancellable))
        g_warning ("NdLiveProvider: Failed to list units: %s",
                   error ? error->message : "none");
      inventory_done (inventory);
      return;
    }

  if (g_cancellable_is_cancelled (inventory->cancellable))
    {
      inventory_done (inventory);
      return;
    }

  inventory->listed = TRUE;

  GVariantIter iter;
  g_variant_iter_init (&iter, units);

  const gchar *name = NULL;
  const gchar *desc = NULL;
  const gchar *load_state = NULL;
  const gchar *active_state = NULL;
  const gchar *sub_state = NULL;
  const gchar *following = NULL;
  const gchar *unit_object_path = NULL;
  guint32 job_id = 0;
  const gchar *job_object_path = NULL;
  const gchar *job_type = NULL;

  while (g_variant_iter_loop (&iter,
                              "(&s&s&s&s&s&s&ouso)",
                              &name,
                              &desc,
                              &load_state,
                              &active_state,
                              &sub_state,
                              &following,
                              &unit_object_path,
                              &job_id,
                              &job_object_path,
                              &job_type))
    {
      if (!name || !g_str_has_prefix (name, "network-displays-stream-"))
        continue;

      g_debug ("NdLiveProvider: found stream unit %s (ActiveState=%s, SubState=%s)",
               name, active_state, sub_state);

      /* Terminal units do not protect a radio connection. A unit whose start
       * job is still queued is "inactive" too, but about to run. */
      if (g_strcmp0 (active_state, "failed") == 0 ||
          (g_strcmp0 (active_state, "inactive") == 0 && job_id == 0))
        {
          g_debug ("NdLiveProvider: skipping terminal unit %s", name);
          continue;
        }

      g_hash_table_add (inventory->present, g_strdup (name));

      if (nd_live_provider_find_unit (self, name))
        {
          g_debug ("NdLiveProvider: already have sink for unit %s", name);
          continue;
        }

      /* Extract shortid from unit name: network-displays-stream-XXXXXXXX-XXXXX.service
       * or legacy format: network-displays-stream-XXXXXXXX.service
       * We only need the first 8 characters (the UUID prefix) */
      const gchar *p = name + strlen ("network-displays-stream-");
      const gchar *dot = strrchr (p, '.');
      if (!dot || dot <= p)
        {
          inventory->complete = FALSE;
          continue;
        }

      gsize id_len = (gsize) (dot - p);
      /* Accept either 8 (legacy) or 14 (new format: 8 + '-' + 5) */
      if (id_len != 8 && id_len != 14)
        {
          inventory->complete = FALSE;
          continue;
        }

      InventoryUnit *unit = g_new0 (InventoryUnit, 1);
      unit->inventory = inventory;
      unit->name = g_strdup (name);
      memcpy (unit->shortid, p, 8);
      unit->shortid[8] = '\0';
      inventory->pending++;

      /* Fetch just the Environment property; a full GDBusProxy would
       * pull systemd's entire Service property set per unit. */
      g_dbus_connection_call (g_dbus_proxy_get_connection (G_DBUS_PROXY (self->systemd_proxy)),
                              "org.freedesktop.systemd1",
                              unit_object_path,
                              "org.freedesktop.DBus.Properties",
                              "Get",
                              g_variant_new ("(ss)",
                                             "org.freedesktop.systemd1.Service",
                                             "Environment"),
                              G_VARIANT_TYPE ("(v)"),
                              G_DBUS_CALL_FLAGS_NONE,
                              -1,
                              inventory->cancellable,
                              on_unit_environment,
                              unit);
    }

  inventory_done (inventory);
}

static void
nd_live_provider_enumerate_streams (NdLiveProvider *self)
{
  Inventory *inventory;
  GPtrArray *tracked[] = { self->sinks, self->stopping };

  const gchar *states[]   = { NULL };
  const gchar *patterns[] = { "network-displays-stream-*.service", NULL };

  set_ready (self, FALSE);
  nd_live_provider_cancel_inventory (self);
  /* This run supersedes a retry still pending from an earlier one. */
  g_clear_handle_id (&self->retry_id, g_source_remove);
  if (!self->systemd_proxy)
    return;

  g_debug ("NdLiveProvider: enumerating streams from systemd");

  inventory = g_new0 (Inventory, 1);
  inventory->self = self;
  inventory->cancellable = g_cancellable_new ();
  inventory->present = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  inventory->candidates = g_ptr_array_new_with_free_func (g_object_unref);
  inventory->pending = 1;
  inventory->complete = TRUE;
  self->inventory_cancellable = g_object_ref (inventory->cancellable);

  /* A sink whose start is still pending may get its unit after systemd took
   * this snapshot. */
  for (guint t = 0; t < G_N_ELEMENTS (tracked); t++)
    for (guint i = 0; i < tracked[t]->len; i++)
      if (!nd_live_sink_has_pending_start (g_ptr_array_index (tracked[t], i)))
        g_ptr_array_add (inventory->candidates, g_object_ref (g_ptr_array_index (tracked[t], i)));

  nd_dbus_org_freedesktop_systemd1_manager_call_list_units_by_patterns (
    self->systemd_proxy,
    states,
    patterns,
    inventory->cancellable,
    on_list_units,
    inventory);
}

/* ---------------------------------------------------------------------- */
/* Systemd bus watching                                                    */
/* ---------------------------------------------------------------------- */

static void
on_subscribe_finished (GObject      *source,
                       GAsyncResult *res,
                       gpointer      user_data)
{
  g_autoptr(GError) error = NULL;

  if (!nd_dbus_org_freedesktop_systemd1_manager_call_subscribe_finish (
        ND_DBUS_ORG_FREEDESKTOP_SYSTEMD1_MANAGER (source), res, &error))
    g_warning ("NdLiveProvider: systemd Subscribe() failed "
               "(unit state changes will not be detected): %s",
               error ? error->message : "unknown");
}

static void
on_unit_removed (NdDBusOrgFreedesktopSystemd1Manager *proxy,
                 const gchar *name, const gchar *path, NdLiveProvider *self)
{
  if (proxy != self->systemd_proxy)
    return; /* An externally retained sink can keep a previous proxy alive. */

  /* systemd also sends UnitRemoved for every unit it reloads: have the sink
   * check that its unit is really gone. */
  NdLiveSink *sink = nd_live_provider_find_unit (self, name);

  if (sink)
    nd_live_sink_confirm_unit (sink);

  /* An unreadable unit may never have become a sink. Its removal still asks
   * for a fresh inventory; the event alone never certifies an empty system. */
  if (!self->ready && g_str_has_prefix (name, "network-displays-stream-"))
    {
      g_clear_handle_id (&self->retry_id, g_source_remove);
      self->retry_count = 0;
      schedule_inventory_retry (self);
    }

}

static void
on_systemd_name_appeared (GDBusConnection *connection,
                          const char      *name,
                          const char      *name_owner,
                          gpointer         user_data)
{
  NdLiveProvider *self = ND_LIVE_PROVIDER (user_data);

  g_autoptr(GError) error = NULL;

  self->systemd_proxy =
    nd_dbus_org_freedesktop_systemd1_manager_proxy_new_sync (
      connection,
      /* Only methods and signals are used, never Manager properties */
      G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES,
      "org.freedesktop.systemd1",
      "/org/freedesktop/systemd1",
      NULL,
      &error);

  if (!self->systemd_proxy)
    {
      g_warning ("NdLiveProvider: Failed to acquire systemd1.Manager proxy: %s",
                 error ? error->message : "none");
      return;
    }

  g_info ("NdLiveProvider: Acquired systemd1.Manager proxy");

  /* systemd only emits unit PropertiesChanged (ActiveState etc.) to
   * subscribed clients; without this the live sinks would never learn
   * that their unit died. */
  nd_dbus_org_freedesktop_systemd1_manager_call_subscribe (
    self->systemd_proxy, NULL, on_subscribe_finished, NULL);

  self->retry_count = 0;
  g_signal_connect_object (self->systemd_proxy, "unit-removed", G_CALLBACK (on_unit_removed), self, 0);
  nd_live_provider_enumerate_streams (self);
}

static void
on_systemd_name_vanished (GDBusConnection *connection,
                          const char      *name,
                          gpointer         user_data)
{
  NdLiveProvider *self = ND_LIVE_PROVIDER (user_data);

  g_clear_handle_id (&self->retry_id, g_source_remove);
  nd_live_provider_cancel_inventory (self);
  g_clear_object (&self->systemd_proxy);

  /* Losing the control service is not proof its media children died. Keep
   * the attempts and inhibit discovery until a fresh inventory resolves them. */
  set_ready (self, FALSE);
}

/* ---------------------------------------------------------------------- */
/* GObject                                                                */
/* ---------------------------------------------------------------------- */

static void
nd_live_provider_get_property (GObject    *object,
                               guint       prop_id,
                               GValue     *value,
                               GParamSpec *pspec)
{
  NdLiveProvider *self = ND_LIVE_PROVIDER (object);

  switch (prop_id)
    {
    case PROP_DISCOVER:
      g_value_set_boolean (value, self->discover);
      break;

    case PROP_READY:
      g_value_set_boolean (value, self->ready);
      break;

    case PROP_BUSY:
      g_value_set_boolean (value, self->busy);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
nd_live_provider_set_property (GObject      *object,
                               guint         prop_id,
                               const GValue *value,
                               GParamSpec   *pspec)
{
  NdLiveProvider *self = ND_LIVE_PROVIDER (object);

  switch (prop_id)
    {
    case PROP_DISCOVER:
      {
        gboolean new_discover = g_value_get_boolean (value);

        if (new_discover != self->discover)
          {
            self->discover = new_discover;

            /* Unit monitoring is independent of receiver/radio discovery.
             * Enumerate on systemd owner acquisition, never a scan request. */
          }
        break;
      }

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
nd_live_provider_constructed (GObject *object)
{
  NdLiveProvider *self = ND_LIVE_PROVIDER (object);

  G_OBJECT_CLASS (nd_live_provider_parent_class)->constructed (object);

  /* Watch for systemd */
  self->systemd_name_watch_id =
    g_bus_watch_name (G_BUS_TYPE_SESSION,
                      "org.freedesktop.systemd1",
                      G_BUS_NAME_WATCHER_FLAGS_NONE,
                      on_systemd_name_appeared,
                      on_systemd_name_vanished,
                      self,
                      NULL);
}

static void
nd_live_provider_finalize (GObject *object)
{
  NdLiveProvider *self = ND_LIVE_PROVIDER (object);

  if (self->systemd_name_watch_id)
    g_bus_unwatch_name (self->systemd_name_watch_id);

  g_clear_handle_id (&self->retry_id, g_source_remove);
  nd_live_provider_cancel_inventory (self);
  g_clear_object (&self->systemd_proxy);
  g_clear_pointer (&self->sinks, g_ptr_array_unref);
  g_clear_pointer (&self->stopping, g_ptr_array_unref);

  G_OBJECT_CLASS (nd_live_provider_parent_class)->finalize (object);
}

static void
nd_live_provider_class_init (NdLiveProviderClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = nd_live_provider_get_property;
  object_class->set_property = nd_live_provider_set_property;
  object_class->constructed = nd_live_provider_constructed;
  object_class->finalize = nd_live_provider_finalize;

  g_object_class_override_property (object_class, PROP_DISCOVER, "discover");
  g_object_class_install_property (object_class, PROP_READY,
                                   g_param_spec_boolean ("ready", "Ready", "Current systemd inventory is complete",
                                                         FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (object_class, PROP_BUSY,
                                   g_param_spec_boolean ("busy", "Busy", "A tracked stream unit may still be running",
                                                         FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));
}

static void
nd_live_provider_init (NdLiveProvider *self)
{
  self->discover = TRUE;
  self->sinks = g_ptr_array_new_with_free_func (g_object_unref);
  self->stopping = g_ptr_array_new_with_free_func (g_object_unref);
}

/* ---------------------------------------------------------------------- */
/* NdProvider interface                                                   */
/* ---------------------------------------------------------------------- */

static void
nd_live_provider_provider_iface_init (NdProviderIface *iface)
{
  iface->get_sinks = nd_live_provider_provider_get_sinks;
}

static GList *
nd_live_provider_provider_get_sinks (NdProvider *provider)
{
  NdLiveProvider *self = ND_LIVE_PROVIDER (provider);
  GList *res = NULL;

  for (gint i = 0; i < self->sinks->len; i++)
    res = g_list_prepend (res, self->sinks->pdata[i]);

  return res;
}

/* ---------------------------------------------------------------------- */
/* Public API                                                             */
/* ---------------------------------------------------------------------- */

void
nd_live_provider_refresh (NdLiveProvider *self)
{
  self->retry_count = 0;
  nd_live_provider_enumerate_streams (self);
}

gboolean
nd_live_provider_is_ready (NdLiveProvider *self)
{
  return self->ready;
}

gboolean
nd_live_provider_is_busy (NdLiveProvider *self)
{
  return self->busy;
}

NdLiveProvider *
nd_live_provider_new (void)
{
  return g_object_new (ND_TYPE_LIVE_PROVIDER, NULL);
}

static void
on_sink_closed (NdLiveSink     *sink,
                NdLiveProvider *self)
{
  guint i;

  g_debug ("NdLiveProvider: unit %s closed", nd_live_sink_get_unit_name (sink));

  g_signal_handlers_disconnect_by_data (sink, self);

  if (g_ptr_array_find (self->stopping, sink, &i))
    g_ptr_array_remove_index (self->stopping, i);
  else if (g_ptr_array_find (self->sinks, sink, &i))
    {
      g_object_ref (sink);
      g_ptr_array_remove_index (self->sinks, i);
      g_signal_emit_by_name (self, "sink-removed", sink);
      g_object_unref (sink);
    }

  update_busy (self);
}

/**
 * nd_live_provider_add_sink:
 * @self: a #NdLiveProvider
 * @sink: a #NdLiveSink to add
 *
 * Adds a live sink to the provider and emits sink-added.
 * This is used when a new stream is started to immediately
 * make the live sink visible in the meta provider.
 */
gboolean
nd_live_provider_add_sink (NdLiveProvider *self,
                           NdLiveSink     *sink)
{
  g_return_val_if_fail (ND_IS_LIVE_PROVIDER (self), FALSE);
  g_return_val_if_fail (ND_IS_LIVE_SINK (sink), FALSE);

  /* Check if we already have this sink */
  g_autofree gchar *uuid = NULL;
  g_object_get (sink, "uuid", &uuid, NULL);

  for (guint i = 0; i < self->sinks->len; i++)
    {
      NdLiveSink *existing = g_ptr_array_index (self->sinks, i);

      g_autofree gchar *existing_uuid = NULL;
      g_object_get (existing, "uuid", &existing_uuid, NULL);
      if (g_strcmp0 (existing_uuid, uuid) == 0)
        {
          NdSinkState state = ND_SINK_STATE_DISCONNECTED;

          /* A failed sink lingers for a moment so its ERROR stays visible.
           * A StartStream retry inside that window must not be swallowed by
           * this dedup: close the failed sink now (removing it synchronously
           * via our 'closed' handler) and accept the replacement. */
          g_object_get (existing, "state", &state, NULL);
          if ((state & ND_SINK_STATE_ERROR) && nd_live_sink_is_unit_terminal (existing))
            {
              g_debug ("NdLiveProvider: replacing errored sink %s with a retry", uuid);
              nd_live_sink_force_close (existing);
              break;
            }

          g_debug ("NdLiveProvider: sink %s already exists, not adding", uuid);
          return FALSE;
        }
    }

  g_debug ("NdLiveProvider: adding sink %s", uuid);

  /* Remove the sink when its unit dies */
  track_sink (self, sink);
  g_ptr_array_add (self->sinks, g_object_ref (sink));
  g_signal_emit_by_name (self, "sink-added", sink);
  update_busy (self);
  return TRUE;
}

/**
 * nd_live_provider_retire_sink:
 * @self: a #NdLiveProvider
 * @sink: a listed #NdLiveSink whose stream was asked to stop
 *
 * Stops listing @sink (emitting sink-removed), so the display no longer shows
 * the stream, but keeps tracking its unit, and stays busy, until systemd
 * reports the unit gone.
 */
void
nd_live_provider_retire_sink (NdLiveProvider *self,
                              NdLiveSink     *sink)
{
  guint i;

  g_return_if_fail (ND_IS_LIVE_PROVIDER (self));
  g_return_if_fail (ND_IS_LIVE_SINK (sink));

  if (!g_ptr_array_find (self->sinks, sink, &i))
    return;

  g_ptr_array_add (self->stopping, g_ptr_array_steal_index (self->sinks, i));
  g_signal_emit_by_name (self, "sink-removed", sink);
}
