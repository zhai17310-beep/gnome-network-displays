/* nd-daemon.c
 *
 * Copyright 2023 Pedro Sader Azevedo <pedro.saderazevedo@proton.me>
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

#include <gst/gst.h>
#include <glib-object.h>

#include "gnome-network-displays-config.h"
#include "nd-daemon.h"
#include "nd-config.h"
#include "nd-manager.h"
#include "nd-meta-provider.h"
#include "nd-nm-device-registry.h"
#include "nd-dummy-provider.h"
#include "nd-live-provider.h"

#ifdef HAVE_AVAHI
#include <avahi-gobject/ga-client.h>
#include <avahi-gobject/ga-service-browser.h>
#include "nd-wfd-mice-provider.h"
#include "nd-cc-provider.h"
#include "nd-ap-provider.h"
#endif

struct _NdDaemon
{
  GApplication        parent_instance;

  NdConfig           *config;
#ifdef HAVE_AVAHI
  GaClient           *avahi_client;
  NdCCProvider       *cc_provider;
  NdWFDMiceProvider  *mice_provider;
  NdApProvider       *ap_provider;
#endif
  NdNMDeviceRegistry *nm_device_registry;
  NdMetaProvider     *meta_provider;
  NdManager          *manager;
};

G_DEFINE_TYPE (NdDaemon, nd_daemon, G_TYPE_APPLICATION)

static void
nd_daemon_constructed (GObject *obj)
{
  NdDaemon *self = ND_DAEMON (obj);

  g_autoptr(NdDummyProvider) dummy_provider = NULL;
  g_autoptr(NdLiveProvider) live_provider = NULL;

  G_OBJECT_CLASS (nd_daemon_parent_class)->constructed (obj);

  live_provider = nd_live_provider_new ();
  nd_meta_provider_add_provider (self->meta_provider, ND_PROVIDER (live_provider));
  nd_manager_set_live_provider (self->manager, live_provider);

  if (g_strcmp0 (g_getenv ("NETWORK_DISPLAYS_DUMMY"), "1") == 0)
    {
      g_debug ("NdDaemon: Adding dummy provider");
      dummy_provider = nd_dummy_provider_new ();
      nd_meta_provider_add_provider (self->meta_provider, ND_PROVIDER (dummy_provider));
    }

  self->nm_device_registry = nd_nm_device_registry_new (self->meta_provider);

  /* Give the manager access to providers for protocol enable/disable */
  nd_manager_set_meta_provider (self->manager, self->meta_provider);
  nd_manager_set_nm_device_registry (self->manager, self->nm_device_registry);

#ifdef HAVE_AVAHI
  {
    g_autoptr(GError) error = NULL;

    self->avahi_client = ga_client_new (GA_CLIENT_FLAG_NO_FLAGS);

    if (!ga_client_start (self->avahi_client, &error))
      {
        g_warning ("NdDaemon: Failed to start Avahi Client");
        if (error != NULL)
          g_warning ("NdDaemon: Error: %s", error->message);
        return;
      }

    g_debug ("NdDaemon: Got avahi client");

    /* Create providers - they will be used when protocols are enabled */
    self->mice_provider = nd_wfd_mice_provider_new (self->avahi_client);
    self->cc_provider = nd_cc_provider_new (self->avahi_client);
    self->ap_provider = nd_ap_provider_new (self->avahi_client);

    /* Only start browsing and add to meta_provider for protocols that are enabled in config */
    if (nd_config_get_wfd_mice_enabled (self->config))
      {
        if (!nd_wfd_mice_provider_browse (self->mice_provider, &error))
          {
            g_warning ("NdDaemon: Avahi MICE provider failed to browse: %s", error->message);
            g_clear_error (&error);
          }
        else
          nd_meta_provider_add_provider (self->meta_provider, ND_PROVIDER (self->mice_provider));
      }

    if (nd_config_get_cc_enabled (self->config))
      {
        if (!nd_cc_provider_browse (self->cc_provider, &error))
          {
            g_warning ("NdDaemon: Avahi CC provider failed to browse: %s", error->message);
            g_clear_error (&error);
          }
        else
          nd_meta_provider_add_provider (self->meta_provider, ND_PROVIDER (self->cc_provider));
      }

    if (nd_config_get_ap_enabled (self->config))
      {
        if (!nd_ap_provider_browse (self->ap_provider, &error))
          {
            g_warning ("NdDaemon: Avahi AirPlay provider failed to browse: %s", error->message);
            g_clear_error (&error);
          }
        else
          nd_meta_provider_add_provider (self->meta_provider, ND_PROVIDER (self->ap_provider));
      }

    g_debug ("NdDaemon: Got avahi browser");
  }

  nd_manager_set_avahi_providers (self->manager, self->cc_provider, self->mice_provider,
                                  self->ap_provider);
#endif
}

static void
nd_daemon_finalize (GObject *obj)
{
  NdDaemon *self = ND_DAEMON (obj);

  g_clear_object (&self->nm_device_registry);
#ifdef HAVE_AVAHI
  g_clear_object (&self->cc_provider);
  g_clear_object (&self->mice_provider);
  g_clear_object (&self->ap_provider);
  g_clear_object (&self->avahi_client);
#endif
  g_clear_object (&self->meta_provider);
  g_clear_object (&self->manager);
  g_clear_object (&self->config);

  G_OBJECT_CLASS (nd_daemon_parent_class)->finalize (obj);
}

#ifdef HAVE_AVAHI
static void
nd_daemon_dispose (GObject *obj)
{
  /* Do NOT g_object_run_dispose() the shared Avahi client here: dispose() runs
   * before finalize(), and forcing it frees the underlying AvahiClient while the
   * providers' service browsers still reference it, crashing when finalize()
   * later frees those browsers. finalize() tears down in the right order (the
   * providers first, the client last). */
  G_OBJECT_CLASS (nd_daemon_parent_class)->dispose (obj);
}
#endif

static void
nd_daemon_startup (GApplication *app)
{
  g_debug ("NdDaemon: Startup");

  /* Run indefinitely, until told to exit. */
  g_application_hold (app);

  G_APPLICATION_CLASS (nd_daemon_parent_class)->startup (app);
}

static void
nd_daemon_shutdown (GApplication *app)
{
  g_debug ("NdDaemon: Shutdown");

  G_APPLICATION_CLASS (nd_daemon_parent_class)->shutdown (app);

  /* Stop running */
  g_application_release (app);

  g_debug ("NdDaemon: Released application hold");
}

static void
nd_daemon_class_init (NdDaemonClass *klass)
{
  GApplicationClass *g_application_class = G_APPLICATION_CLASS (klass);
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  g_application_class->startup = nd_daemon_startup;
  g_application_class->shutdown = nd_daemon_shutdown;

  object_class->constructed = nd_daemon_constructed;
  object_class->finalize = nd_daemon_finalize;
#ifdef HAVE_AVAHI
  object_class->dispose = nd_daemon_dispose;
#endif
}


static void
nd_daemon_init (NdDaemon *self)
{
  g_debug ("GNOME Network Displays Daemon v%s started", PACKAGE_VERSION);

  /* Load configuration from config files */
  self->config = nd_config_new ();

  /* Meta-provider aggregates all discovery backends */
  self->meta_provider = nd_meta_provider_new ();

  /* Manager owns the D-Bus API for Displays and Streams */
  self->manager = nd_manager_new (ND_PROVIDER (self->meta_provider));

  /* Apply config to manager (sets initial protocol enabled states) */
  nd_manager_set_config (self->manager, self->config);
}
