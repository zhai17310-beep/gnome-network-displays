/* nd-ap-provider.c
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* NdApProvider: discovers AirPlay protocol receivers via Avahi (_airplay._tcp) and
 * creates an NdApSink for each mirroring-capable device. Modelled on
 * NdCCProvider. The TXT semantics (features/statusFlags/pk) mirror what the
 * PipeWire module-raop-discover work established. */

#include <avahi-gobject/ga-service-browser.h>
#include <avahi-gobject/ga-service-resolver.h>
#include <avahi-common/address.h>
#include <avahi-common/malloc.h>
#include "gnome-network-displays-config.h"
#include "nd-ap-provider.h"
#include "nd-sink.h"
#include "nd-ap-sink.h"
#include "nd-provider-deferred-removal.h"

#define AP_SERVICE_TYPE "_airplay._tcp"

/* AirPlay protocol "features" TXT bitmask. Bit 7 advertises screen mirroring support;
 * audio-only receivers (bit 9) that do not set it cannot be mirror targets. */
#define AP_FEATURE_SCREEN_MIRRORING (1ULL << 7)

struct _NdApProvider
{
  GObject            parent_instance;

  GPtrArray         *sinks;
  GaClient          *avahi_client;
  GaServiceBrowser  *browser;

  gboolean           discover;

  NdDeferredRemoval *deferred_removal;

  /* In-flight service resolvers (owned) */
  GPtrArray *resolvers;
};

enum {
  PROP_CLIENT = 1,

  PROP_DISCOVER,

  PROP_LAST = PROP_DISCOVER,
};

static void nd_ap_provider_provider_iface_init (NdProviderIface *iface);
static GList *nd_ap_provider_provider_get_sinks (NdProvider *provider);
static void nd_ap_provider_dispose (GObject *object);

G_DEFINE_TYPE_EXTENDED (NdApProvider, nd_ap_provider, G_TYPE_OBJECT, 0,
                        G_IMPLEMENT_INTERFACE (ND_TYPE_PROVIDER,
                                               nd_ap_provider_provider_iface_init);
                       )

static GParamSpec *props[PROP_LAST] = {
  NULL,
};

static void
nd_ap_provider_get_property (GObject    *object,
                             guint       prop_id,
                             GValue     *value,
                             GParamSpec *pspec)
{
  NdApProvider *provider = ND_AP_PROVIDER (object);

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
nd_ap_provider_set_property (GObject      *object,
                             guint         prop_id,
                             const GValue *value,
                             GParamSpec   *pspec)
{
  NdApProvider *provider = ND_AP_PROVIDER (object);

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

static void cancel_pending_resolvers (NdApProvider *provider);

static void
nd_ap_provider_dispose (GObject *object)
{
  NdApProvider *provider = ND_AP_PROVIDER (object);

  cancel_pending_resolvers (provider);

  g_clear_object (&provider->browser);
  g_clear_object (&provider->avahi_client);

  G_OBJECT_CLASS (nd_ap_provider_parent_class)->dispose (object);
}

static void
nd_ap_provider_finalize (GObject *object)
{
  NdApProvider *provider = ND_AP_PROVIDER (object);

  /* Disconnect any pending state change handlers before freeing */
  g_clear_pointer (&provider->deferred_removal, nd_deferred_removal_free);

  g_clear_pointer (&provider->sinks, g_ptr_array_unref);
  g_clear_pointer (&provider->resolvers, g_ptr_array_unref);

  G_OBJECT_CLASS (nd_ap_provider_parent_class)->finalize (object);
}

static void
nd_ap_provider_class_init (NdApProviderClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = nd_ap_provider_get_property;
  object_class->set_property = nd_ap_provider_set_property;
  object_class->dispose = nd_ap_provider_dispose;
  object_class->finalize = nd_ap_provider_finalize;

  props[PROP_CLIENT] =
    g_param_spec_object ("client", "Client",
                         "The AvahiClient used to find sinks.",
                         GA_TYPE_CLIENT,
                         G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, PROP_LAST, props);

  g_object_class_override_property (object_class, PROP_DISCOVER, "discover");
}

/* Two records are the same device when their public keys (pk) match; fall back
 * to name+ip+interface when a device advertises no pk. */
static gboolean
compare_sinks (NdApSink *a, NdApSink *b)
{
  g_autofree gchar *a_id = NULL, *b_id = NULL;
  g_autofree gchar *a_name = NULL, *b_name = NULL;
  g_autofree gchar *a_ip = NULL, *b_ip = NULL;
  gint a_iface = 0, b_iface = 0;

  g_object_get (a, "device-id", &a_id, NULL);
  g_object_get (b, "device-id", &b_id, NULL);
  if (a_id && b_id)
    return g_str_equal (a_id, b_id);

  g_object_get (a, "name", &a_name, "ip", &a_ip, "interface", &a_iface, NULL);
  g_object_get (b, "name", &b_name, "ip", &b_ip, "interface", &b_iface, NULL);

  return g_str_equal (a_name, b_name) &&
         g_str_equal (a_ip, b_ip) &&
         (a_iface == b_iface);
}

/* Parse the AirPlay protocol "features" TXT value. It is either a single hex word
 * (0xNNNNNNNN) or two comma-separated 32-bit words (low,high). The screen bit
 * lives in the low word, so parsing the first word is sufficient here. */
static guint64
parse_features (const gchar *value)
{
  guint64 lo = 0, hi = 0;
  gchar **parts;

  if (value == NULL)
    return 0;

  parts = g_strsplit (value, ",", 2);
  if (parts[0])
    lo = g_ascii_strtoull (parts[0], NULL, 0);
  if (parts[0] && parts[1])
    hi = g_ascii_strtoull (parts[1], NULL, 0);
  g_strfreev (parts);

  return lo | (hi << 32);
}

static gchar *
txt_dup_value (AvahiStringList *txt, const gchar *key)
{
  AvahiStringList *e = avahi_string_list_find (txt, key);
  char *k = NULL, *v = NULL;
  size_t vlen = 0;
  gchar *res = NULL;

  if (e == NULL)
    return NULL;
  if (avahi_string_list_get_pair (e, &k, &v, &vlen) < 0)
    return NULL;
  if (v != NULL)
    res = g_strndup (v, vlen);
  avahi_free (k);
  avahi_free (v);
  return res;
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
                   NdApProvider       *provider)
{
  NdApSink *sink = NULL;
  gchar ip[AVAHI_ADDRESS_STR_MAX];
  gint interface = iface;
  g_autofree gchar *features_str = NULL;
  g_autofree gchar *model = NULL;
  g_autofree gchar *pk = NULL;
  g_autofree gchar *display_name = NULL;
  guint64 features;

  if (avahi_address_snprint (ip, sizeof (ip), addr) == NULL)
    g_warning ("NdApProvider: Failed to convert AvahiAddress to string");

  features_str = txt_dup_value (txt, "features");
  model = txt_dup_value (txt, "model");
  /* The device public key: identical across the device's _airplay and _raop
   * records, so it doubles as a stable de-duplication key. */
  pk = txt_dup_value (txt, "pk");
  features = parse_features (features_str);

  g_debug ("NdApProvider: Found \"%s\" at %s:%d (%s) iface %i features=0x%" G_GINT64_MODIFIER "x model=%s",
           name, hostname, port, ip, iface, features, model ? model : "?");

  /* Only mirroring-capable receivers are usable as a screen-share target. */
  if (!(features & AP_FEATURE_SCREEN_MIRRORING))
    {
      g_debug ("NdApProvider: \"%s\" does not advertise screen mirroring (features=0x%"
               G_GINT64_MODIFIER "x); skipping", name, features);
      g_ptr_array_remove (provider->resolvers, resolver);
      return;
    }

  /* For _airplay._tcp the mDNS instance name is the friendly device name. */
  if (model)
    display_name = g_strdup_printf ("%s (%s)", name, model);
  else
    display_name = g_strdup (name);

  sink = nd_ap_sink_new (name, ip, (guint) port, display_name, pk, interface);
  guint existing_idx;
  if (g_ptr_array_find_with_equal_func (provider->sinks, sink,
                                        (GEqualFunc) compare_sinks, &existing_idx))
    {
      NdSink *existing = g_ptr_array_index (provider->sinks, existing_idx);

      /* The service re-announced while the sink was pending deferred removal
       * (mDNS withdraw during streaming): keep the sink alive. */
      if (nd_deferred_removal_cancel (provider->deferred_removal, existing))
        g_debug ("NdApProvider: Cancelled pending removal of \"%s\" (%s) after re-announcement",
                 display_name, ip);

      g_debug ("NdApProvider: Duplicate entry \"%s\" (%s) on interface %i",
               display_name, ip, interface);
      g_object_unref (sink);
      g_ptr_array_remove (provider->resolvers, resolver);
      return;
    }
  g_ptr_array_remove (provider->resolvers, resolver);

  g_debug ("NdApProvider: Creating sink \"%s\" (%s on IP %s:%d) iface %i",
           display_name, name, ip, port, interface);
  g_ptr_array_add (provider->sinks, sink);
  g_signal_emit_by_name (provider, "sink-added", sink);
}

static void
resolver_failure_cb (GaServiceResolver *resolver,
                     GError            *error,
                     NdApProvider      *provider)
{
  g_warning ("NdApProvider: Failed to resolve Avahi service: %s", error->message);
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
                  NdApProvider       *provider)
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
      g_warning ("NdApProvider: Failed to attach Avahi resolver: %s", error->message);
      g_error_free (error);
      g_object_unref (resolver);
      return;
    }

  g_ptr_array_add (provider->resolvers, resolver);
}

static void
cancel_pending_resolvers (NdApProvider *provider)
{
  /* Dropping the last ref cancels the resolver; the handlers were connected
   * with g_signal_connect_object and disconnect automatically. */
  g_ptr_array_set_size (provider->resolvers, 0);
}

static void
service_removed_cb (GaServiceBrowser   *browser,
                    AvahiIfIndex        iface,
                    GaProtocol          proto,
                    gchar              *name,
                    gchar              *type,
                    gchar              *domain,
                    GaLookupResultFlags flags,
                    NdApProvider       *provider)
{
  g_debug ("NdApProvider: mDNS service \"%s\" removed from interface %i", name, iface);

  for (gint i = 0; i < provider->sinks->len; i++)
    {
      g_autoptr(NdApSink) sink = g_object_ref (g_ptr_array_index (provider->sinks, i));

      gchar *remote_name = NULL;
      gint interface = 0;
      g_object_get (sink,
                    "name", &remote_name,
                    "interface", &interface,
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

          g_debug ("NdApProvider: Removing sink \"%s\" from interface %i", remote_name, interface);
          g_ptr_array_remove_index (provider->sinks, i);
          g_signal_emit_by_name (provider, "sink-removed", sink);
          g_free (remote_name);
          break;
        }

      g_free (remote_name);
    }
}

static void
nd_ap_provider_init (NdApProvider *provider)
{
  provider->discover = TRUE;
  provider->sinks = g_ptr_array_new_with_free_func (g_object_unref);
  provider->resolvers = g_ptr_array_new_with_free_func (g_object_unref);
  provider->browser = NULL;
  provider->deferred_removal = nd_deferred_removal_new (G_OBJECT (provider),
                                                        provider->sinks);
}

/******************************************************************
* NdProvider interface implementation
******************************************************************/

static void
nd_ap_provider_provider_iface_init (NdProviderIface *iface)
{
  iface->get_sinks = nd_ap_provider_provider_get_sinks;
}

static GList *
nd_ap_provider_provider_get_sinks (NdProvider *provider)
{
  NdApProvider *ap_provider = ND_AP_PROVIDER (provider);
  GList *res = NULL;

  for (gint i = 0; i < ap_provider->sinks->len; i++)
    res = g_list_prepend (res, g_ptr_array_index (ap_provider->sinks, i));

  return res;
}

/******************************************************************
* NdApProvider public functions
******************************************************************/

GaClient *
nd_ap_provider_get_client (NdApProvider *provider)
{
  return provider->avahi_client;
}

NdApProvider *
nd_ap_provider_new (GaClient *client)
{
  return g_object_new (ND_TYPE_AP_PROVIDER,
                       "client", client,
                       NULL);
}

gboolean
nd_ap_provider_is_browsing (NdApProvider *provider)
{
  return provider->browser != NULL;
}

gboolean
nd_ap_provider_browse (NdApProvider *provider, GError **error)
{
  if (!provider->avahi_client)
    {
      g_warning ("NdApProvider: No Avahi client found");
      return FALSE;
    }

  if (provider->browser)
    {
      g_debug ("NdApProvider: Already browsing");
      return TRUE;
    }

  provider->browser = ga_service_browser_new (AP_SERVICE_TYPE);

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
      g_warning ("NdApProvider: Failed to attach Avahi Service Browser: %s",
                 error && *error ? (*error)->message : "unknown error");

      g_clear_object (&provider->browser);
      return FALSE;
    }

  g_debug ("NdApProvider: Started browsing for AirPlay devices");
  return TRUE;
}

void
nd_ap_provider_stop_browsing (NdApProvider *provider)
{
  if (!provider->browser)
    {
      g_debug ("NdApProvider: Not browsing, nothing to stop");
      return;
    }

  g_debug ("NdApProvider: Stopping browsing for AirPlay devices");

  /* Disconnect signal handlers before destroying the browser */
  g_signal_handlers_disconnect_by_data (provider->browser, provider);

  /* Clear the browser - this stops mDNS browsing */
  g_clear_object (&provider->browser);

  /* Cancel in-flight resolvers */
  cancel_pending_resolvers (provider);

  /* Remove all discovered sinks */
  while (provider->sinks->len > 0)
    {
      g_autoptr(NdApSink) sink = g_object_ref (g_ptr_array_index (provider->sinks, 0));
      g_debug ("NdApProvider: Removing sink during stop_browsing");
      g_ptr_array_remove_index (provider->sinks, 0);
      g_signal_emit_by_name (provider, "sink-removed", sink);
    }

  /* Clear pending removals */
  nd_deferred_removal_cancel_all (provider->deferred_removal);
}
