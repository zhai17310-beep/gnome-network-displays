/* nd-cc-provider.c
 *
 * Copyright 2022 Christian Glombek <lorbus@fedoraproject.org>
 * Copyright 2022 Anupam Kumar <kyteinsky@gmail.com>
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
#include <avahi-common/strlst.h>
#include "gnome-network-displays-config.h"
#include "nd-cc-provider.h"
#include "nd-sink.h"
#include "nd-cc-sink.h"
#include "nd-provider-deferred-removal.h"

#define RESOLVE_ATTEMPT_KEY "nd-resolve-attempt"
#define RESOLVE_MAX_ATTEMPTS 3
#define RESOLVE_RETRY_INTERVAL_SECONDS 2

struct _NdCCProvider
{
  GObject           parent_instance;

  GPtrArray        *sinks;
  GaClient         *avahi_client;
  GaServiceBrowser *browser;
  GSocketClient    *signalling_client;

  /* Source ids of scheduled resolve retries (guint as pointer) */
  GPtrArray *resolve_retries;

  /* In-flight service resolvers (owned) */
  GPtrArray         *resolvers;

  gboolean           discover;

  NdDeferredRemoval *deferred_removal;
};

enum {
  PROP_CLIENT = 1,

  PROP_DISCOVER,

  PROP_LAST = PROP_DISCOVER,
};

static void nd_cc_provider_provider_iface_init (NdProviderIface *iface);
static GList *nd_cc_provider_provider_get_sinks (NdProvider *provider);
static void nd_cc_provider_dispose (GObject *object);

G_DEFINE_TYPE_EXTENDED (NdCCProvider, nd_cc_provider, G_TYPE_OBJECT, 0,
                        G_IMPLEMENT_INTERFACE (ND_TYPE_PROVIDER,
                                               nd_cc_provider_provider_iface_init);
                       )

static GParamSpec *props[PROP_LAST] = {
  NULL,
};

static void
nd_cc_provider_get_property (GObject    *object,
                             guint       prop_id,
                             GValue     *value,
                             GParamSpec *pspec)
{
  NdCCProvider *provider = ND_CC_PROVIDER (object);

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
nd_cc_provider_set_property (GObject      *object,
                             guint         prop_id,
                             const GValue *value,
                             GParamSpec   *pspec)
{
  NdCCProvider *provider = ND_CC_PROVIDER (object);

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

static void cancel_resolve_retries (NdCCProvider *provider);
static void cancel_pending_resolvers (NdCCProvider *provider);

static void
nd_cc_provider_dispose (GObject *object)
{
  NdCCProvider *provider = ND_CC_PROVIDER (object);

  cancel_pending_resolvers (provider);
  cancel_resolve_retries (provider);

  g_clear_object (&provider->browser);
  g_clear_object (&provider->avahi_client);
  g_clear_object (&provider->signalling_client);

  G_OBJECT_CLASS (nd_cc_provider_parent_class)->dispose (object);
}

static void
nd_cc_provider_finalize (GObject *object)
{
  NdCCProvider *provider = ND_CC_PROVIDER (object);

  /* Disconnect any pending state change handlers before freeing */
  g_clear_pointer (&provider->deferred_removal, nd_deferred_removal_free);

  g_clear_pointer (&provider->sinks, g_ptr_array_unref);
  g_clear_pointer (&provider->resolve_retries, g_ptr_array_unref);
  g_clear_pointer (&provider->resolvers, g_ptr_array_unref);

  G_OBJECT_CLASS (nd_cc_provider_parent_class)->finalize (object);
}

static void
nd_cc_provider_class_init (NdCCProviderClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = nd_cc_provider_get_property;
  object_class->set_property = nd_cc_provider_set_property;
  object_class->dispose = nd_cc_provider_dispose;
  object_class->finalize = nd_cc_provider_finalize;

  props[PROP_CLIENT] =
    g_param_spec_object ("client", "Client",
                         "The AvahiClient used to find sinks.",
                         GA_TYPE_CLIENT,
                         G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, PROP_LAST, props);

  g_object_class_override_property (object_class, PROP_DISCOVER, "discover");
}

static gboolean
compare_sinks (NdCCSink *a, NdCCSink *b)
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

/* A real service was just discovered for this IP: drop any manually-added
 * placeholder sink for the same IP so the display is not offered twice (the
 * meta sink would otherwise expose two children of the same protocol). The
 * discovered sink is proven, so this also lets the frontends record abilities.
 * Runs before the duplicate-compare check: a manual sink carries the meta-sink
 * display key as its name, so compare_sinks would never match it. */
static void
supersede_manual_sink (NdCCProvider *provider, const gchar *ip)
{
  for (guint i = 0; i < provider->sinks->len; i++)
    {
      NdSink *existing = g_ptr_array_index (provider->sinks, i);
      g_autofree gchar *existing_ip = NULL;

      if (!g_object_get_data (G_OBJECT (existing), ND_SINK_MANUAL_KEY))
        continue;

      g_object_get (existing, "ip", &existing_ip, NULL);
      if (existing_ip == NULL || !g_str_equal (existing_ip, ip))
        continue;

      /* Keep a ref across the removal so the sink-removed signal is safe. */
      g_autoptr(NdSink) ref = g_object_ref (existing);
      nd_deferred_removal_cancel (provider->deferred_removal, existing);
      g_debug ("NdCCProvider: Superseding manual sink (%s) with discovered service", ip);
      g_ptr_array_remove_index (provider->sinks, i);
      g_signal_emit_by_name (provider, "sink-removed", ref);
      return;
    }
}

/* Value of TXT record @key, newly allocated, or NULL when the key is absent or
 * carries no value. Note avahi_string_list_find() also matches a VALUELESS bare
 * key ("id" rather than "id=<hex>"), whose buffer holds no value bytes — so
 * skipping a fixed "key=" prefix would read past the allocation. get_pair() is
 * the safe accessor and yields a NULL value for such a key. */
static gchar *
cc_txt_value (AvahiStringList *txt, const gchar *key)
{
  AvahiStringList *entry = avahi_string_list_find (txt, key);
  gchar *k = NULL, *v = NULL, *out = NULL;

  if (entry == NULL)
    return NULL;
  if (avahi_string_list_get_pair (entry, &k, &v, NULL) < 0)
    return NULL;

  if (v && *v)
    out = g_strdup (v);

  avahi_free (k);
  avahi_free (v);
  return out;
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
                   NdCCProvider       *provider)
{
  NdCCSink *sink = NULL;
  gchar ip[AVAHI_ADDRESS_STR_MAX];

  g_autofree gchar *cc_name = NULL;
  g_autofree gchar *cc_model = NULL;
  g_autofree gchar *cc_id = NULL;
  g_autofree gchar *pretty_name = NULL;
  const gchar *display_name = NULL;
  gint interface = iface;

  if (avahi_address_snprint (ip, sizeof (ip), addr) == NULL)
    g_warning ("NdCCProvider: Failed to convert AvahiAddress to string");

  g_debug ("NdCCProvider: Found entry \"%s\" at %s:%d (%s) on interface %i", name, hostname, port, ip, iface);

  /* chromecast has pretty name and model in txt; "id" is its stable device UUID,
   * so a different Chromecast reusing this IP later is not mistaken for this one. */
  cc_name = cc_txt_value (txt, "fn");
  cc_model = cc_txt_value (txt, "md");
  cc_id = cc_txt_value (txt, "id");

  if (cc_name && cc_model)
    pretty_name = g_strdup_printf ("%s - %s", cc_name, cc_model);
  else if (cc_name)
    pretty_name = g_strdup (cc_name);
  display_name = pretty_name ? pretty_name : name;

  sink = nd_cc_sink_new (provider->signalling_client, name, ip,
                         (gchar *) display_name, interface, cc_id);

  /* Real discovery supersedes a forced manual placeholder for the same IP. */
  supersede_manual_sink (provider, ip);

  guint existing_idx;
  if (g_ptr_array_find_with_equal_func (provider->sinks, sink,
                                        (GEqualFunc) compare_sinks, &existing_idx))
    {
      NdSink *existing = g_ptr_array_index (provider->sinks, existing_idx);

      /* The service re-announced while the sink was pending deferred removal
       * (mDNS withdraw during streaming): keep the sink alive. */
      if (nd_deferred_removal_cancel (provider->deferred_removal, existing))
        g_debug ("NdCCProvider: Cancelled pending removal of \"%s\" (%s) after re-announcement",
                 display_name, ip);

      g_debug ("NdCCProvider: Duplicate entry \"%s\" (%s) on interface %i",
               display_name,
               ip,
               interface);
      g_object_unref (sink);
      g_ptr_array_remove (provider->resolvers, resolver);
      return;
    }
  g_ptr_array_remove (provider->resolvers, resolver);

  g_debug ("NdCCProvider: Creating sink \"%s\" (%s on IP %s) on interface %i", display_name, name, ip, interface);
  g_ptr_array_add (provider->sinks, sink);
  g_signal_emit_by_name (provider, "sink-added", sink);
}

static void create_service_resolver (NdCCProvider *provider,
                                     AvahiIfIndex  iface,
                                     GaProtocol    proto,
                                     const gchar  *name,
                                     const gchar  *type,
                                     const gchar  *domain,
                                     guint         attempt);

typedef struct
{
  NdCCProvider *provider; /* unowned: retries are removed before dispose */
  AvahiIfIndex  iface;
  GaProtocol    proto;
  gchar        *name;
  gchar        *type;
  gchar        *domain;
  guint         attempt;
  guint         source_id;
} ResolveRetryData;

static void
resolve_retry_data_free (gpointer user_data)
{
  ResolveRetryData *data = user_data;

  g_free (data->name);
  g_free (data->type);
  g_free (data->domain);
  g_free (data);
}

static gboolean
resolve_retry_cb (gpointer user_data)
{
  ResolveRetryData *data = user_data;
  NdCCProvider *provider = data->provider;

  g_ptr_array_remove (provider->resolve_retries, GUINT_TO_POINTER (data->source_id));

  g_debug ("NdCCProvider: Retrying resolve of \"%s\" (attempt %u of %u)",
           data->name, data->attempt, RESOLVE_MAX_ATTEMPTS);
  create_service_resolver (provider, data->iface, data->proto,
                           data->name, data->type, data->domain, data->attempt);

  return G_SOURCE_REMOVE;
}

static void
resolver_failure_cb (GaServiceResolver *resolver,
                     GError            *error,
                     NdCCProvider      *provider)
{
  guint attempt = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (resolver),
                                                       RESOLVE_ATTEMPT_KEY));

  /* Only retry while browsing is still active */
  if (attempt < RESOLVE_MAX_ATTEMPTS && provider->browser != NULL)
    {
      ResolveRetryData *data = g_new0 (ResolveRetryData, 1);

      data->provider = provider;
      data->attempt = attempt + 1;
      g_object_get (resolver,
                    "interface", &data->iface,
                    "protocol", &data->proto,
                    "name", &data->name,
                    "type", &data->type,
                    "domain", &data->domain,
                    NULL);

      g_debug ("NdCCProvider: Failed to resolve Avahi service \"%s\" (%s); retrying in %us",
               data->name, error->message, RESOLVE_RETRY_INTERVAL_SECONDS);

      data->source_id = g_timeout_add_seconds_full (G_PRIORITY_DEFAULT,
                                                    RESOLVE_RETRY_INTERVAL_SECONDS,
                                                    resolve_retry_cb,
                                                    data,
                                                    resolve_retry_data_free);
      g_ptr_array_add (provider->resolve_retries, GUINT_TO_POINTER (data->source_id));
    }
  else
    g_warning ("NdCCProvider: Failed to resolve Avahi service: %s", error->message);

  g_ptr_array_remove (provider->resolvers, resolver);
}

static void
create_service_resolver (NdCCProvider *provider,
                         AvahiIfIndex  iface,
                         GaProtocol    proto,
                         const gchar  *name,
                         const gchar  *type,
                         const gchar  *domain,
                         guint         attempt)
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

  g_object_set_data (G_OBJECT (resolver), RESOLVE_ATTEMPT_KEY,
                     GUINT_TO_POINTER (attempt));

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
      g_warning ("NdCCProvider: Failed to attach Avahi resolver: %s", error->message);
      g_error_free (error);
      g_object_unref (resolver);
      return;
    }

  g_ptr_array_add (provider->resolvers, resolver);
}

static void
cancel_resolve_retries (NdCCProvider *provider)
{
  for (guint i = 0; i < provider->resolve_retries->len; i++)
    g_source_remove (GPOINTER_TO_UINT (g_ptr_array_index (provider->resolve_retries, i)));
  g_ptr_array_set_size (provider->resolve_retries, 0);
}

static void
cancel_pending_resolvers (NdCCProvider *provider)
{
  /* Dropping the last ref cancels the resolver; the handlers were connected
   * with g_signal_connect_object and disconnect automatically. */
  g_ptr_array_set_size (provider->resolvers, 0);
}

static void
service_added_cb (GaServiceBrowser   *browser,
                  AvahiIfIndex        iface,
                  GaProtocol          proto,
                  gchar              *name,
                  gchar              *type,
                  gchar              *domain,
                  GaLookupResultFlags flags,
                  NdCCProvider       *provider)
{
  create_service_resolver (provider, iface, proto, name, type, domain, 1);
}

static void
service_removed_cb (GaServiceBrowser   *browser,
                    AvahiIfIndex        iface,
                    GaProtocol          proto,
                    gchar              *name,
                    gchar              *type,
                    gchar              *domain,
                    GaLookupResultFlags flags,
                    NdCCProvider       *provider)
{
  g_debug ("NdCCProvider: mDNS service \"%s\" removed from interface %i", name, iface);

  for (gint i = 0; i < provider->sinks->len; i++)
    {
      g_autoptr(NdCCSink) sink = g_object_ref (g_ptr_array_index (provider->sinks, i));

      /* Manually added sinks are not tied to mDNS announcements */
      if (g_object_get_data (G_OBJECT (sink), ND_SINK_MANUAL_KEY))
        continue;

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
          if (nd_deferred_removal_schedule (provider->deferred_removal, ND_SINK (sink)))
            {
              g_free (remote_name);
              return;
            }

          g_debug ("NdCCProvider: Removing sink \"%s\" from interface %i", remote_name, interface);
          g_ptr_array_remove_index (provider->sinks, i);
          g_signal_emit_by_name (provider, "sink-removed", sink);
          g_free (remote_name);
          break;
        }
      else
        g_debug ("NdCCProvider: Keeping sink \"%s\" on interface %i", remote_name, interface);

      g_free (remote_name);
    }
}

static void
nd_cc_provider_init (NdCCProvider *provider)
{
  provider->discover = TRUE;
  provider->sinks = g_ptr_array_new_with_free_func (g_object_unref);
  provider->resolve_retries = g_ptr_array_new ();
  provider->resolvers = g_ptr_array_new_with_free_func (g_object_unref);
  provider->signalling_client = g_socket_client_new ();
  provider->browser = NULL;
  provider->deferred_removal = nd_deferred_removal_new (G_OBJECT (provider),
                                                        provider->sinks);
}

/******************************************************************
* NdProvider interface implementation
******************************************************************/

static gboolean
nd_cc_provider_provider_remove_manual_sink (NdProvider *provider,
                                            NdSink     *sink)
{
  return nd_cc_provider_remove_manual_sink (ND_CC_PROVIDER (provider), sink);
}

static void
nd_cc_provider_provider_iface_init (NdProviderIface *iface)
{
  iface->get_sinks = nd_cc_provider_provider_get_sinks;
  iface->remove_manual_sink = nd_cc_provider_provider_remove_manual_sink;
}

static GList *
nd_cc_provider_provider_get_sinks (NdProvider *provider)
{
  NdCCProvider *cc_provider = ND_CC_PROVIDER (provider);
  GList *res = NULL;

  for (gint i = 0; i < cc_provider->sinks->len; i++)
    res = g_list_prepend (res, g_ptr_array_index (cc_provider->sinks, i));

  return res;
}

/******************************************************************
* NdCCProvider public functions
******************************************************************/

GaClient *
nd_cc_provider_get_client (NdCCProvider *provider)
{
  return provider->avahi_client;
}

GSocketClient *
nd_cc_provider_get_signalling_client (NdCCProvider *provider)
{
  return provider->signalling_client;
}

NdCCProvider *
nd_cc_provider_new (GaClient *client)
{
  return g_object_new (ND_TYPE_CC_PROVIDER,
                       "client", client,
                       NULL);
}

gboolean
nd_cc_provider_is_browsing (NdCCProvider *provider)
{
  return provider->browser != NULL;
}

NdSink *
nd_cc_provider_add_manual_sink (NdCCProvider *provider,
                                const gchar  *name,
                                const gchar  *ip)
{
  NdCCSink *sink;

  g_return_val_if_fail (ND_IS_CC_PROVIDER (provider), NULL);
  g_return_val_if_fail (name != NULL && ip != NULL, NULL);

  /* Idempotent: any existing sink with the same IP wins over a new manual one */
  for (gint i = 0; i < provider->sinks->len; i++)
    {
      NdSink *existing = g_ptr_array_index (provider->sinks, i);
      g_autofree gchar *existing_ip = NULL;

      g_object_get (existing, "ip", &existing_ip, NULL);
      if (existing_ip && g_str_equal (existing_ip, ip))
        {
          /* Forced again while its removal waits for a stream to end. */
          if (g_object_get_data (G_OBJECT (existing), ND_SINK_MANUAL_KEY))
            nd_deferred_removal_cancel (provider->deferred_removal, existing);
          return existing;
        }
    }

  sink = nd_cc_sink_new (provider->signalling_client, (gchar *) name, (gchar *) ip, (gchar *) name, 0, NULL);
  g_object_set_data (G_OBJECT (sink), ND_SINK_MANUAL_KEY, GINT_TO_POINTER (1));
  g_object_set_data (G_OBJECT (sink), ND_SINK_UNPROVEN_KEY, GINT_TO_POINTER (1));

  g_debug ("NdCCProvider: Adding manual sink \"%s\" (%s)", name, ip);
  g_ptr_array_add (provider->sinks, sink);
  g_signal_emit_by_name (provider, "sink-added", sink);

  return ND_SINK (sink);
}

gboolean
nd_cc_provider_remove_manual_sink (NdCCProvider *provider,
                                   NdSink       *sink)
{
  guint idx;

  g_return_val_if_fail (ND_IS_CC_PROVIDER (provider), FALSE);
  g_return_val_if_fail (ND_IS_SINK (sink), FALSE);

  if (!g_object_get_data (G_OBJECT (sink), ND_SINK_MANUAL_KEY))
    return FALSE;

  if (!g_ptr_array_find (provider->sinks, sink, &idx))
    return FALSE;

  /* A stream over it keeps it until the stream ends. */
  if (nd_deferred_removal_schedule (provider->deferred_removal, sink))
    return TRUE;

  g_autoptr(NdSink) ref = g_object_ref (sink);
  g_debug ("NdCCProvider: Removing manual sink %p", (void *) sink);
  g_ptr_array_remove_index (provider->sinks, idx);
  g_signal_emit_by_name (provider, "sink-removed", sink);

  return TRUE;
}

gboolean
nd_cc_provider_browse (NdCCProvider *provider, GError **error)
{
  if (!provider->avahi_client)
    {
      g_warning ("NdCCProvider: No Avahi client found");
      return FALSE;
    }

  if (provider->browser)
    {
      g_debug ("NdCCProvider: Already browsing");
      return TRUE;
    }

  provider->browser = ga_service_browser_new ("_googlecast._tcp");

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
      g_warning ("NdCCProvider: Failed to attach Avahi Service Browser: %s",
                 error && *error ? (*error)->message : "unknown error");

      g_clear_object (&provider->browser);
      return FALSE;
    }

  g_debug ("NdCCProvider: Started browsing for Chromecast devices");
  return TRUE;
}

void
nd_cc_provider_stop_browsing (NdCCProvider *provider)
{
  if (!provider->browser)
    {
      g_debug ("NdCCProvider: Not browsing, nothing to stop");
      return;
    }

  g_debug ("NdCCProvider: Stopping browsing for Chromecast devices");

  /* Cancel in-flight resolvers and drop scheduled resolve retries */
  cancel_pending_resolvers (provider);
  cancel_resolve_retries (provider);

  /* Disconnect signal handlers before destroying the browser */
  g_signal_handlers_disconnect_by_data (provider->browser, provider);

  /* Clear the browser - this stops mDNS browsing */
  g_clear_object (&provider->browser);

  /* Remove all discovered sinks */
  while (provider->sinks->len > 0)
    {
      g_autoptr(NdCCSink) sink = g_object_ref (g_ptr_array_index (provider->sinks, 0));
      g_debug ("NdCCProvider: Removing sink during stop_browsing");
      g_ptr_array_remove_index (provider->sinks, 0);
      g_signal_emit_by_name (provider, "sink-removed", sink);
    }

  /* Clear pending removals */
  nd_deferred_removal_cancel_all (provider->deferred_removal);
}
