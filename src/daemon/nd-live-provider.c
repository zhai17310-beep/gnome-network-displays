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

  NdDBusOrgFreedesktopSystemd1Manager *systemd_proxy;
  guint                                systemd_name_watch_id;

  GPtrArray                           *sinks; /* element-type: NdLiveSink */
};

enum {
  PROP_DISCOVER = 1,
  PROP_LAST = PROP_DISCOVER,
};

static void nd_live_provider_provider_iface_init (NdProviderIface *iface);
static GList * nd_live_provider_provider_get_sinks (NdProvider *provider);

G_DEFINE_TYPE_EXTENDED (NdLiveProvider, nd_live_provider, G_TYPE_OBJECT, 0,
                        G_IMPLEMENT_INTERFACE (ND_TYPE_PROVIDER,
                                               nd_live_provider_provider_iface_init);
                       )

static void on_sink_closed (NdLiveSink     *sink,
                            NdLiveProvider *self);

/* ---------------------------------------------------------------------- */
/* Systemd enumeration                                                     */
/* ---------------------------------------------------------------------- */

static void
nd_live_provider_enumerate_streams (NdLiveProvider *self)
{
  if (!self->systemd_proxy)
    return;

  g_debug ("NdLiveProvider: enumerating streams from systemd");

  g_autoptr(GError) error = NULL;
  GVariant *units = NULL;

  const gchar *states[]   = { NULL };
  const gchar *patterns[] = { "network-displays-stream-*.service", NULL };

  if (!nd_dbus_org_freedesktop_systemd1_manager_call_list_units_by_patterns_sync (
        self->systemd_proxy,
        states,
        patterns,
        &units,
        NULL,
        &error))
    {
      g_warning ("NdLiveProvider: Failed to list units: %s",
                 error ? error->message : "none");
      if (units)
        g_variant_unref (units);
      return;
    }

  if (!units)
    {
      g_debug ("NdLiveProvider: ListUnitsByPatterns returned no units");
      return;
    }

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

      /* Skip failed units */
      if (g_strcmp0 (active_state, "failed") == 0)
        {
          g_debug ("NdLiveProvider: skipping failed unit %s", name);
          continue;
        }

      /* Extract shortid from unit name: network-displays-stream-XXXXXXXX-XXXXX.service
       * or legacy format: network-displays-stream-XXXXXXXX.service
       * We only need the first 8 characters (the UUID prefix) */
      const gchar *p = name + strlen ("network-displays-stream-");
      const gchar *dot = strrchr (p, '.');
      if (!dot || dot <= p)
        continue;

      gsize id_len = (gsize) (dot - p);
      /* Accept either 8 (legacy) or 14 (new format: 8 + '-' + 5) */
      if (id_len != 8 && id_len != 14)
        continue;

      gchar shortid[9];
      memcpy (shortid, p, 8);
      shortid[8] = '\0';

      /* Fetch just the Environment property; a full GDBusProxy would
       * pull systemd's entire Service property set per unit. */
      g_autoptr(GError) uerr = NULL;
      g_autoptr(GVariant) env_reply =
        g_dbus_connection_call_sync (g_dbus_proxy_get_connection (G_DBUS_PROXY (self->systemd_proxy)),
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
                                     NULL,
                                     &uerr);

      if (!env_reply)
        {
          g_warning ("NdLiveProvider: Failed to read Environment of %s: %s",
                     name, uerr ? uerr->message : "no error");
          continue;
        }

      g_autoptr(GVariant) env_var = NULL;
      g_variant_get (env_reply, "(v)", &env_var);

      GStrv envp = g_variant_dup_strv (env_var, NULL);

      g_autofree gchar *meta_ip           = nd_env_get_value (envp, "ND_IP");
      g_autofree gchar *meta_p2pmac       = nd_env_get_value (envp, "ND_P2PMAC");
      g_autofree gchar *meta_display_name = nd_env_get_value (envp, "ND_DISPLAY_NAME");
      g_autofree gchar *meta_protocol_str = nd_env_get_value (envp, "ND_PROTOCOL");
      g_autofree gchar *meta_stream_id    = nd_env_get_value (envp, "ND_STREAM_ID");
      g_autofree gchar *meta_instance     = nd_env_get_value (envp, "ND_STREAM_INSTANCE");

      guint32 meta_protocol = 0;
      if (meta_protocol_str)
        meta_protocol = (guint32) g_ascii_strtoll (meta_protocol_str, NULL, 10);

      g_strfreev (envp);

      g_debug ("NdLiveProvider: unit %s metadata: ip=%s, p2pmac=%s, name=%s, protocol=%u, stream_id=%s",
               name,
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
        uuid = g_strdup_printf ("%s-%s", shortid, meta_p2pmac);
      else
        {
          g_debug ("NdLiveProvider: cannot build UUID for unit %s", name);
          continue;
        }

      /* Check if we already have a sink with this UUID */
      gboolean already_have = FALSE;
      for (guint i = 0; i < self->sinks->len; i++)
        {
          g_autofree gchar *existing_uuid = NULL;
          g_object_get (g_ptr_array_index (self->sinks, i), "uuid", &existing_uuid, NULL);
          if (g_strcmp0 (existing_uuid, uuid) == 0)
            {
              already_have = TRUE;
              break;
            }
        }

      if (already_have)
        {
          g_debug ("NdLiveProvider: already have sink for uuid %s", uuid);
          continue;
        }

      /* Create sink; it monitors its own unit's ActiveState and emits
      * 'closed' when the unit dies, same as freshly started sinks. */
      NdLiveSink *sink = nd_live_sink_new (uuid,
                                           meta_display_name,
                                           meta_ip,
                                           meta_p2pmac,
                                           meta_protocol,
                                           name,
                                           meta_instance,
                                           self->systemd_proxy);

      g_signal_connect (sink, "closed", G_CALLBACK (on_sink_closed), self);

      g_ptr_array_add (self->sinks, sink);
      g_signal_emit_by_name (self, "sink-added", sink);

      g_debug ("NdLiveProvider: emitted sink-added for %s", uuid);
    }

  g_variant_unref (units);

  g_debug ("NdLiveProvider: stream enumeration complete, %u sinks", self->sinks->len);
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

  if (self->discover)
    nd_live_provider_enumerate_streams (self);
}

static void
on_systemd_name_vanished (GDBusConnection *connection,
                          const char      *name,
                          gpointer         user_data)
{
  NdLiveProvider *self = ND_LIVE_PROVIDER (user_data);

  g_clear_object (&self->systemd_proxy);

  /* Remove all sinks when systemd goes away */
  while (self->sinks->len > 0)
    {
      NdLiveSink *sink = g_ptr_array_index (self->sinks, 0);
      g_object_ref (sink);
      g_ptr_array_remove_index (self->sinks, 0);
      g_signal_emit_by_name (self, "sink-removed", sink);
      g_object_unref (sink);
    }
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

            if (self->discover && self->systemd_proxy)
              nd_live_provider_enumerate_streams (self);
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

  g_clear_object (&self->systemd_proxy);
  g_clear_pointer (&self->sinks, g_ptr_array_unref);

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
}

static void
nd_live_provider_init (NdLiveProvider *self)
{
  self->discover = TRUE;
  self->sinks = g_ptr_array_new_with_free_func (g_object_unref);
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

NdLiveProvider *
nd_live_provider_new (void)
{
  return g_object_new (ND_TYPE_LIVE_PROVIDER, NULL);
}

static void
on_sink_closed (NdLiveSink     *sink,
                NdLiveProvider *self)
{
  g_autofree gchar *uuid = NULL;

  g_object_get (sink, "uuid", &uuid, NULL);

  g_debug ("NdLiveProvider: received 'closed' signal for sink %s", uuid);

  /* Remove the sink from our list */
  for (guint i = 0; i < self->sinks->len; i++)
    {
      NdLiveSink *existing = g_ptr_array_index (self->sinks, i);
      if (existing == sink)
        {
          g_debug ("NdLiveProvider: removing closed sink %s", uuid);

          g_signal_handlers_disconnect_by_func (sink, on_sink_closed, self);

          g_object_ref (sink);
          g_ptr_array_remove_index (self->sinks, i);
          g_signal_emit_by_name (self, "sink-removed", sink);
          g_object_unref (sink);
          return;
        }
    }

  g_debug ("NdLiveProvider: closed sink %s not found in list", uuid);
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
          if (state & ND_SINK_STATE_ERROR)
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

  /* Connect to the 'closed' signal so we can remove the sink when its unit dies */
  g_signal_connect (sink, "closed", G_CALLBACK (on_sink_closed), self);

  g_ptr_array_add (self->sinks, g_object_ref (sink));
  g_signal_emit_by_name (self, "sink-added", sink);
  return TRUE;
}

/**
 * nd_live_provider_remove_sink:
 * @self: a #NdLiveProvider
 * @sink: a #NdLiveSink to remove
 *
 * Removes a live sink from the provider and emits sink-removed.
 * This is used when a stream is stopped to remove the live sink
 * from the meta provider.
 */
void
nd_live_provider_remove_sink (NdLiveProvider *self,
                              NdLiveSink     *sink)
{
  g_return_if_fail (ND_IS_LIVE_PROVIDER (self));
  g_return_if_fail (ND_IS_LIVE_SINK (sink));

  g_autofree gchar *uuid = NULL;
  g_object_get (sink, "uuid", &uuid, NULL);

  for (guint i = 0; i < self->sinks->len; i++)
    {
      NdLiveSink *existing = g_ptr_array_index (self->sinks, i);
      g_autofree gchar *existing_uuid = NULL;
      g_object_get (existing, "uuid", &existing_uuid, NULL);

      if (g_strcmp0 (existing_uuid, uuid) == 0)
        {
          g_debug ("NdLiveProvider: removing sink %s", uuid);

          g_signal_handlers_disconnect_by_func (existing, on_sink_closed, self);

          g_object_ref (existing);
          g_ptr_array_remove_index (self->sinks, i);
          g_signal_emit_by_name (self, "sink-removed", existing);
          g_object_unref (existing);
          return;
        }
    }

  g_debug ("NdLiveProvider: sink %s not found for removal", uuid);
}
