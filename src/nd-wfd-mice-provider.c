/* nd-wfd-mice-provider.c
 *
 * Copyright 2022 Christian Glombek <lorbus@fedoraproject.org>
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

#include <avahi-gobject/ga-service-browser.h>
#include <avahi-gobject/ga-service-resolver.h>
#include <avahi-common/address.h>
#include <avahi-common/malloc.h>
#include "gnome-network-displays-config.h"
#include "nd-wfd-mice-provider.h"
#include "nd-sink.h"
#include "nd-wfd-mice-sink.h"

struct _NdWFDMiceProvider
{
  GObject           parent_instance;

  GPtrArray        *sinks;
  GaClient         *avahi_client;
  GaServiceBrowser *browser;
  GSocketService   *signalling_server;

  gboolean          discover;

  /* Sinks pending removal (key: sink, value: signal handler id as GUINT_TO_POINTER) */
  GHashTable *pending_removal;

  /* In-flight service resolvers (owned) */
  GPtrArray *resolvers;
};

enum {
  PROP_CLIENT = 1,

  PROP_DISCOVER,

  PROP_LAST = PROP_DISCOVER,
};

static void nd_wfd_mice_provider_provider_iface_init (NdProviderIface *iface);
static GList * nd_wfd_mice_provider_provider_get_sinks (NdProvider *provider);
static void nd_wfd_mice_provider_dispose (GObject *object);

G_DEFINE_TYPE_EXTENDED (NdWFDMiceProvider, nd_wfd_mice_provider, G_TYPE_OBJECT, 0,
                        G_IMPLEMENT_INTERFACE (ND_TYPE_PROVIDER,
                                               nd_wfd_mice_provider_provider_iface_init);
                       )

static GParamSpec * props[PROP_LAST] = { NULL, };

static void
nd_wfd_mice_provider_get_property (GObject    *object,
                                   guint       prop_id,
                                   GValue     *value,
                                   GParamSpec *pspec)
{
  NdWFDMiceProvider *provider = ND_WFD_MICE_PROVIDER (object);

  switch (prop_id)
    {
    case PROP_CLIENT:
      g_value_set_object (value, provider->avahi_client);
      break;

    case PROP_DISCOVER:
      g_value_set_boolean (value, provider->discover);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}


static void
nd_wfd_mice_provider_set_property (GObject      *object,
                                   guint         prop_id,
                                   const GValue *value,
                                   GParamSpec   *pspec)
{
  NdWFDMiceProvider *provider = ND_WFD_MICE_PROVIDER (object);

  switch (prop_id)
    {
    case PROP_CLIENT:
      /* Construct only */
      provider->avahi_client = g_value_dup_object (value);
      break;

    case PROP_DISCOVER:
      provider->discover = g_value_get_boolean (value);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}


static void cancel_pending_resolvers (NdWFDMiceProvider *provider);

static void
nd_wfd_mice_provider_dispose (GObject *object)
{
  NdWFDMiceProvider *provider = ND_WFD_MICE_PROVIDER (object);

  cancel_pending_resolvers (provider);

  /* Stop and release the signalling server to free the socket */
  if (provider->signalling_server)
    {
      g_socket_service_stop (provider->signalling_server);
      g_socket_listener_close (G_SOCKET_LISTENER (provider->signalling_server));
      g_clear_object (&provider->signalling_server);
    }

  g_clear_object (&provider->browser);
  g_clear_object (&provider->avahi_client);

  G_OBJECT_CLASS (nd_wfd_mice_provider_parent_class)->dispose (object);
}

static void
nd_wfd_mice_provider_finalize (GObject *object)
{
  NdWFDMiceProvider *provider = ND_WFD_MICE_PROVIDER (object);

  /* Disconnect any pending state change handlers before freeing */
  if (provider->pending_removal)
    {
      GHashTableIter iter;
      gpointer key, value;
      g_hash_table_iter_init (&iter, provider->pending_removal);
      while (g_hash_table_iter_next (&iter, &key, &value))
        {
          NdWFDMiceSink *sink = ND_WFD_MICE_SINK (key);
          gulong handler_id = GPOINTER_TO_UINT (value);
          g_signal_handler_disconnect (sink, handler_id);
        }
      g_hash_table_destroy (provider->pending_removal);
    }

  g_clear_pointer (&provider->sinks, g_ptr_array_unref);
  g_clear_pointer (&provider->resolvers, g_ptr_array_unref);

  G_OBJECT_CLASS (nd_wfd_mice_provider_parent_class)->finalize (object);
}

static void
nd_wfd_mice_provider_class_init (NdWFDMiceProviderClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = nd_wfd_mice_provider_get_property;
  object_class->set_property = nd_wfd_mice_provider_set_property;
  object_class->dispose = nd_wfd_mice_provider_dispose;
  object_class->finalize = nd_wfd_mice_provider_finalize;

  props[PROP_CLIENT] =
    g_param_spec_object ("client", "Client",
                         "The AvahiClient used to find sinks.",
                         GA_TYPE_CLIENT,
                         G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, PROP_LAST, props);

  g_object_class_override_property (object_class, PROP_DISCOVER, "discover");
}

static gboolean
compare_sinks (NdWFDMiceSink *a, NdWFDMiceSink *b)
{
  gchar *a_name = NULL;
  gchar *b_name = NULL;
  gchar *a_ip = NULL;
  gchar *b_ip = NULL;
  gint a_iface = 0;
  gint b_iface = 0;

  g_object_get (a, "name", &a_name, NULL);
  g_object_get (b, "name", &b_name, NULL);
  g_object_get (a, "ip", &a_ip, NULL);
  g_object_get (b, "ip", &b_ip, NULL);
  g_object_get (a, "interface", &a_iface, NULL);
  g_object_get (b, "interface", &b_iface, NULL);

  return g_str_equal (a_name, b_name) &&
         g_str_equal (a_ip, b_ip) &&
         (a_iface == b_iface);
}

static void
resolver_found_cb (GaServiceResolver  *resolver,
                   AvahiIfIndex        iface,
                   GaProtocol          proto,
                   gchar              *name,
                   gchar              *type,
                   gchar              *domain,
                   gchar              *hostname,
                   AvahiAddress       *addr,
                   gint                port,
                   AvahiStringList    *txt,
                   GaLookupResultFlags flags,
                   NdWFDMiceProvider  *provider)
{
  NdWFDMiceSink * sink = NULL;
  AvahiStringList *l;
  gchar ip[AVAHI_ADDRESS_STR_MAX];
  gchar *p2p_mac = NULL;
  gint interface = iface;

  if (avahi_address_snprint (ip, sizeof (ip), addr) == NULL)
    g_warning ("NdWFDMiceProvider: Failed to convert AvahiAddress to string");

  g_debug ("NdWFDMiceProvider: Found entry \"%s\" at %s:%d (%s) on interface %i", name, hostname, port, ip, iface);

  for (l = txt; l; l = l->next)
    {
      char *key, *value;

      if (avahi_string_list_get_pair (l, &key, &value, NULL) != 0)
        break;

      if (g_str_equal (key, "p2pMAC"))
        p2p_mac = g_strdup (value);

      avahi_free (key);
      avahi_free (value);
    }

  sink = nd_wfd_mice_sink_new (name, ip, p2p_mac, interface);
  guint existing_idx;
  if (g_ptr_array_find_with_equal_func (provider->sinks, sink,
                                        (GEqualFunc) compare_sinks, &existing_idx))
    {
      gpointer existing = g_ptr_array_index (provider->sinks, existing_idx);
      gpointer handler = g_hash_table_lookup (provider->pending_removal, existing);

      /* The service re-announced while the sink was pending deferred removal
       * (mDNS withdraw during streaming): keep the sink alive. */
      if (handler)
        {
          g_signal_handler_disconnect (existing, GPOINTER_TO_UINT (handler));
          g_hash_table_remove (provider->pending_removal, existing);
          g_debug ("NdWFDMiceProvider: Cancelled pending removal of \"%s\" (%s) after re-announcement",
                   name, ip);
        }

      g_debug ("NdWFDMiceProvider: Duplicate entry \"%s\" (%s) on interface %i",
               name,
               ip,
               interface);
      g_object_unref (sink);
      g_ptr_array_remove (provider->resolvers, resolver);
      return;
    }
  g_ptr_array_remove (provider->resolvers, resolver);

  g_debug ("NdWFDMiceProvider: Creating sink \"%s\" (%s) on interface %i", name, ip, interface);
  g_ptr_array_add (provider->sinks, sink);
  g_signal_emit_by_name (provider, "sink-added", sink);
}

static void
resolver_failure_cb (GaServiceResolver *resolver,
                     GError            *error,
                     NdWFDMiceProvider *provider)
{
  g_warning ("NdWFDMiceProvider: Failed to resolve Avahi service: %s", error->message);
  g_ptr_array_remove (provider->resolvers, resolver);
}

static void
service_added_cb (GaServiceBrowser   *browser,
                  AvahiIfIndex        iface,
                  GaProtocol          proto,
                  gchar              *name,
                  gchar              *type,
                  gchar              *domain,
                  GaLookupResultFlags flags,
                  NdWFDMiceProvider  *provider)
{
  GaServiceResolver *resolver;
  GError *error = NULL;

  resolver = ga_service_resolver_new (iface,
                                      proto,
                                      name,
                                      type,
                                      domain,
                                      GA_PROTOCOL_INET,
                                      GA_LOOKUP_NO_FLAGS);

  g_signal_connect_object (resolver,
                           "found",
                           (GCallback) resolver_found_cb,
                           provider,
                           0);

  g_signal_connect_object (resolver,
                           "failure",
                           (GCallback) resolver_failure_cb,
                           provider,
                           0);

  if (!ga_service_resolver_attach (resolver,
                                   provider->avahi_client,
                                   &error))
    {
      g_warning ("NdWFDMiceProvider: Failed to attach Avahi resolver: %s", error->message);
      g_error_free (error);
      g_object_unref (resolver);
      return;
    }

  g_ptr_array_add (provider->resolvers, resolver);
}

static void
cancel_pending_resolvers (NdWFDMiceProvider *provider)
{
  /* Dropping the last ref cancels the resolver; the handlers were connected
   * with g_signal_connect_object and disconnect automatically. */
  g_ptr_array_set_size (provider->resolvers, 0);
}

/* ---------------- Deferred removal for streaming sinks ---------------- */

typedef struct
{
  NdWFDMiceProvider *provider;
  NdWFDMiceSink     *sink;
} DeferredRemovalData;

static void sink_state_changed_cb (GObject    *object,
                                   GParamSpec *pspec,
                                   gpointer    user_data);

static gboolean
deferred_removal_idle_cb (gpointer user_data)
{
  DeferredRemovalData *data = user_data;
  NdWFDMiceProvider *provider = data->provider;
  NdWFDMiceSink *sink = data->sink;
  guint idx;

  g_debug ("NdWFDMiceProvider: deferred_removal_idle_cb for sink %p", (void *) sink);

  /* Perform the actual removal */
  if (g_ptr_array_find (provider->sinks, sink, &idx))
    {
      gchar *sink_name = NULL;
      g_object_get (sink, "name", &sink_name, NULL);

      g_debug ("NdWFDMiceProvider: Removing sink '%s' in idle callback",
               sink_name ? sink_name : "(null)");

      g_ptr_array_remove_index (provider->sinks, idx);
      g_signal_emit_by_name (provider, "sink-removed", sink);

      g_free (sink_name);
    }
  else
    g_debug ("NdWFDMiceProvider: Sink %p not found in sinks array during idle removal",
             (void *) sink);

  g_object_unref (sink);
  g_object_unref (provider);
  g_free (data);

  return G_SOURCE_REMOVE;
}

static void
sink_state_changed_cb (GObject    *object,
                       GParamSpec *pspec,
                       gpointer    user_data)
{
  NdWFDMiceSink *sink = ND_WFD_MICE_SINK (object);
  NdWFDMiceProvider *provider = ND_WFD_MICE_PROVIDER (user_data);
  gint sink_state = 0;
  gchar *sink_name = NULL;

  g_object_get (sink, "state", &sink_state, "name", &sink_name, NULL);

  g_debug ("NdWFDMiceProvider: sink_state_changed_cb for sink %p '%s', new state=%d (0x%x)",
           (void *) sink, sink_name ? sink_name : "(null)", sink_state, sink_state);

  /* Only proceed if no longer in streaming states */
  if (sink_state == ND_SINK_STATE_WAIT_STREAMING || sink_state == ND_SINK_STATE_STREAMING)
    {
      g_free (sink_name);
      return;
    }

  /* Disconnect the signal handler and remove from pending table */
  gpointer handler_ptr = g_hash_table_lookup (provider->pending_removal, sink);
  if (handler_ptr)
    {
      gulong handler_id = GPOINTER_TO_UINT (handler_ptr);
      g_signal_handler_disconnect (sink, handler_id);
      g_hash_table_remove (provider->pending_removal, sink);
    }

  g_debug ("NdWFDMiceProvider: Scheduling deferred removal of sink '%s' (state=%d)",
           sink_name ? sink_name : "(null)", sink_state);

  /* Schedule removal in an idle callback to avoid re-entrancy issues.
   * Use G_PRIORITY_LOW to ensure GTK has finished its frame processing. */
  DeferredRemovalData *data = g_new0 (DeferredRemovalData, 1);
  data->provider = g_object_ref (provider);
  data->sink = g_object_ref (sink);
  g_idle_add_full (G_PRIORITY_LOW, deferred_removal_idle_cb, data, NULL);

  g_free (sink_name);
}

static void
service_removed_cb (GaServiceBrowser   *browser,
                    AvahiIfIndex        iface,
                    GaProtocol          proto,
                    gchar              *name,
                    gchar              *type,
                    gchar              *domain,
                    GaLookupResultFlags flags,
                    NdWFDMiceProvider  *provider)
{
  g_debug ("NdWFDMiceProvider: mDNS service \"%s\" removed from interface %i", name, iface);

  for (gint i = 0; i < provider->sinks->len; i++)
    {
      g_autoptr(NdWFDMiceSink) sink = g_object_ref (g_ptr_array_index (provider->sinks, i));

      gchar *remote_name = NULL;
      gint interface = 0;
      gint sink_state = 0;
      g_object_get (sink,
                    "name", &remote_name,
                    "interface", &interface,
                    "state", &sink_state,
                    NULL);

      if (g_str_equal (remote_name, name) && (iface == interface))
        {
          /* Do not remove sinks that are actively trying to stream or streaming.
           * Instead, mark them for deferred removal when streaming ends. */
          if (sink_state == ND_SINK_STATE_WAIT_STREAMING || sink_state == ND_SINK_STATE_STREAMING)
            {
              /* Check if already pending removal */
              if (g_hash_table_contains (provider->pending_removal, sink))
                {
                  g_debug ("NdWFDMiceProvider: Sink '%s' already pending removal",
                           remote_name ? remote_name : "(null)");
                  g_free (remote_name);
                  return;
                }

              g_debug ("NdWFDMiceProvider: Found sink '%s' in active state (%d); deferring removal",
                       remote_name ? remote_name : "(null)", sink_state);

              /* Connect to state changes so we can remove when streaming ends */
              gulong handler_id = g_signal_connect (sink,
                                                    "notify::state",
                                                    G_CALLBACK (sink_state_changed_cb),
                                                    provider);
              g_hash_table_insert (provider->pending_removal,
                                   g_object_ref (sink),
                                   GUINT_TO_POINTER (handler_id));

              g_free (remote_name);
              return;
            }

          g_debug ("NdWFDMiceProvider: Removing sink \"%s\" from interface %i", remote_name, interface);
          g_ptr_array_remove_index (provider->sinks, i);
          g_signal_emit_by_name (provider, "sink-removed", sink);
          g_free (remote_name);
          break;
        }
      else
        g_debug ("NdWFDMiceProvider: Keeping sink \"%s\" on interface %i", remote_name, interface);

      g_free (remote_name);
    }
}

typedef struct
{
  /* GSocketService drops its reference to the connection as soon as the
   * ::incoming handler returns; hold our own so the stream stays open
   * until the sink's message has been read. */
  GSocketConnection *connection;
  gchar             *buffer;
} SignallingReadData;

static void
signalling_read_data_free (SignallingReadData *data)
{
  g_clear_object (&data->connection);
  g_free (data->buffer);
  g_free (data);
}

static void
signalling_read_cb (GObject      *source_object,
                    GAsyncResult *result,
                    gpointer      user_data)
{
  SignallingReadData *data = user_data;
  gchar *buffer = data->buffer;

  g_autoptr(GError) error = NULL;
  gssize n_read;

  n_read = g_input_stream_read_finish (G_INPUT_STREAM (source_object),
                                       result,
                                       &error);

  if (n_read < 0)
    {
      g_warning ("NdWFDMiceProvider: Failed to read signalling message: %s",
                 error->message);
      signalling_read_data_free (data);
      return;
    }

  /* Null‑terminate buffer for debug output */
  buffer[n_read < 1023 ? n_read : 1023] = '\0';

  g_debug ("NdWFDMiceProvider: Received Message: %s", buffer);
  signalling_read_data_free (data);
}


static void
signalling_incoming_cb (GSocketService    *service,
                        GSocketConnection *connection,
                        GObject           *source,
                        gpointer           user_data)
{
  GInputStream *istream;
  SignallingReadData *data;

  data = g_new0 (SignallingReadData, 1);
  data->connection = g_object_ref (connection);
  data->buffer = g_malloc0 (1024);

  istream = g_io_stream_get_input_stream (G_IO_STREAM (connection));

  g_input_stream_read_async (istream,
                             data->buffer,
                             1024,
                             G_PRIORITY_DEFAULT,
                             NULL, /* cancellable */
                             signalling_read_cb,
                             data);
}

static void
nd_wfd_mice_provider_init (NdWFDMiceProvider *provider)
{
  g_autoptr(GError) error = NULL;
  GSocketService * server;

  provider->discover = TRUE;
  provider->sinks = g_ptr_array_new_with_free_func (g_object_unref);
  provider->resolvers = g_ptr_array_new_with_free_func (g_object_unref);
  provider->pending_removal = g_hash_table_new_full (g_direct_hash,
                                                     g_direct_equal,
                                                     g_object_unref,
                                                     NULL);
  server = g_socket_service_new ();

  g_socket_listener_add_inet_port ((GSocketListener *) server,
                                   7250,
                                   NULL,
                                   &error);
  if (error != NULL)
    {
      g_warning ("NdWFDMiceProvider: Error starting signal listener: %s", error->message);
      return;
    }

  g_signal_connect (server,
                    "incoming",
                    G_CALLBACK (signalling_incoming_cb),
                    provider);

  g_socket_service_start (server);

  provider->signalling_server = server;
}

/******************************************************************
* NdProvider interface implementation
******************************************************************/

static void
nd_wfd_mice_provider_provider_iface_init (NdProviderIface *iface)
{
  iface->get_sinks = nd_wfd_mice_provider_provider_get_sinks;
}

static GList *
nd_wfd_mice_provider_provider_get_sinks (NdProvider *provider)
{
  NdWFDMiceProvider *wfd_mice_provider = ND_WFD_MICE_PROVIDER (provider);
  GList *res = NULL;

  for (gint i = 0; i < wfd_mice_provider->sinks->len; i++)
    res = g_list_prepend (res, g_ptr_array_index (wfd_mice_provider->sinks, i));

  return res;
}

/******************************************************************
* NdWFDMiceProvider public functions
******************************************************************/

GaClient *
nd_wfd_mice_provider_get_client (NdWFDMiceProvider *provider)
{
  return provider->avahi_client;
}

GSocketService *
nd_wfd_mice_provider_get_signalling_server (NdWFDMiceProvider *provider)
{
  return provider->signalling_server;
}

NdWFDMiceProvider *
nd_wfd_mice_provider_new (GaClient *client)
{
  return g_object_new (ND_TYPE_WFD_MICE_PROVIDER,
                       "client", client,
                       NULL);
}

gboolean
nd_wfd_mice_provider_is_browsing (NdWFDMiceProvider *provider)
{
  return provider->browser != NULL;
}

gboolean
nd_wfd_mice_provider_browse (NdWFDMiceProvider *provider, GError **error)
{
  if (provider->avahi_client == NULL)
    {
      g_warning ("NdWFDMiceProvider: No Avahi client found");
      return FALSE;
    }

  if (provider->browser)
    {
      g_debug ("NdWFDMiceProvider: Already browsing");
      return TRUE;
    }

  provider->browser = ga_service_browser_new ("_display._tcp");

  g_signal_connect (provider->browser,
                    "new-service",
                    (GCallback) service_added_cb,
                    provider);

  g_signal_connect (provider->browser,
                    "removed-service",
                    (GCallback) service_removed_cb,
                    provider);

  if (!ga_service_browser_attach (provider->browser,
                                  provider->avahi_client,
                                  error))
    {
      g_warning ("NdWFDMiceProvider: Failed to attach Avahi Service Browser: %s",
                 error && *error ? (*error)->message : "unknown error");

      g_clear_object (&provider->browser);
      return FALSE;
    }

  g_debug ("NdWFDMiceProvider: Started browsing for MICE devices");
  return TRUE;
}

void
nd_wfd_mice_provider_stop_browsing (NdWFDMiceProvider *provider)
{
  if (!provider->browser)
    {
      g_debug ("NdWFDMiceProvider: Not browsing, nothing to stop");
      return;
    }

  g_debug ("NdWFDMiceProvider: Stopping browsing for MICE devices");

  /* Disconnect signal handlers before destroying the browser */
  g_signal_handlers_disconnect_by_data (provider->browser, provider);

  /* Clear the browser - this stops mDNS browsing */
  g_clear_object (&provider->browser);

  /* Cancel in-flight resolvers */
  cancel_pending_resolvers (provider);

  /* Remove all discovered sinks */
  while (provider->sinks->len > 0)
    {
      g_autoptr(NdWFDMiceSink) sink = g_object_ref (g_ptr_array_index (provider->sinks, 0));
      g_debug ("NdWFDMiceProvider: Removing sink during stop_browsing");
      g_ptr_array_remove_index (provider->sinks, 0);
      g_signal_emit_by_name (provider, "sink-removed", sink);
    }

  /* Clear pending removals */
  if (provider->pending_removal)
    {
      GHashTableIter iter;
      gpointer key, value;
      g_hash_table_iter_init (&iter, provider->pending_removal);
      while (g_hash_table_iter_next (&iter, &key, &value))
        {
          NdWFDMiceSink *sink = ND_WFD_MICE_SINK (key);
          gulong handler_id = GPOINTER_TO_UINT (value);
          g_signal_handler_disconnect (sink, handler_id);
        }
      g_hash_table_remove_all (provider->pending_removal);
    }
}
