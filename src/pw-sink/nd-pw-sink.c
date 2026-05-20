/* nd-stream.c
 *
 * Copyright 2024 Pedro Sader Azevedo <pedro.saderazevedo@proton.me>
 * Copyright 2024 Christian Glombek <lorbus@fedoraproject.org>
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

#include <avahi-gobject/ga-client.h>
#include <avahi-gobject/ga-service-browser.h>
#include <glib/gi18n.h>
#include <glib-unix.h>
#include <libportal-gtk4/portal-gtk4.h>
#include <gst/base/base.h>
#include <gst/gst.h>

#include "gnome-network-displays-config.h"
#include "nd-pw-sink.h"
#include "nd-pulseaudio.h"
#include "nd-sink.h"

struct _NdPWSink
{
  GApplication           parent_instance;

  GSource               *sigterm_source;
  GSource               *sigint_source;

  GCancellable          *cancellable;

  NdSink                *sink;
};

enum {
  PROP_SINK = 1,
  PROP_LAST,
};

G_DEFINE_TYPE (NdPWSink, nd_pw_sink, G_TYPE_APPLICATION)

static GParamSpec * props[PROP_LAST] = { NULL, };

static void nd_pw_sink_sink_available_cb (NdPWSink *self);

static void
nd_pw_sink_get_property (GObject    *object,
                         guint       prop_id,
                         GValue     *value,
                         GParamSpec *pspec)
{
  NdPWSink *self = ND_PW_SINK (object);

  switch (prop_id)
    {
    case PROP_SINK:
      g_value_set_object (value, self->sink);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
nd_pw_sink_set_property (GObject      *object,
                        guint         prop_id,
                        const GValue *value,
                        GParamSpec   *pspec)
{
  NdPWSink *self = ND_PW_SINK (object);

  switch (prop_id)
    {
    case PROP_SINK:
      if (!self->sink)
        {
          self->sink = g_value_dup_object (value);
          nd_pw_sink_sink_available_cb (self);
          g_object_notify (G_OBJECT (self), "sink");
        }
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

void
session_closed_cb (NdPWSink * self, NdSink * sink)
{
  g_debug ("NdPWSink: Session closed cb");

  if (self->sink)
    nd_sink_stop_stream (self->sink);
}

static GstElement*
create_pw_source(const gchar* name)
{
  g_autoptr(GstElement) src = gst_element_factory_make ("pipewiresrc", name);
  if (src == NULL)
    g_error ("GStreamer element \"pipewiresrc\" with name \"%s\" could not be created!", name);

  g_object_set (src,
                "do-timestamp", TRUE,
                NULL);

  return g_steal_pointer (&src);
}

static GstElement *
sink_create_source_cb (NdPWSink * self, NdSink * sink)
{
  g_debug ("NdPWSink: Sink create source cb");

  return create_pw_source("pipewire-video-source");
}

static GstElement *
sink_create_audio_source_cb (NdPWSink * self, NdSink * sink)
{
  g_debug ("NdPWSink: Sink create audio source cb");

  return create_pw_source("pipewire-audio-source");
}

static void
nd_pw_sink_cleanup (GApplication *app)
{
  NdPWSink *self = ND_PW_SINK (app);

  g_debug ("NdPWSink: Cleanup");

  g_clear_object (&self->sink);

  if (self->sigterm_source)
    {
      g_source_destroy (self->sigterm_source);
      g_clear_pointer (&self->sigterm_source, g_source_unref);
    }

  if (self->sigint_source)
    {
      g_source_destroy (self->sigint_source);
      g_clear_pointer (&self->sigint_source, g_source_unref);
    }

  g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);
}

static void
nd_pw_sink_startup (GApplication *app)
{
  g_debug ("NdPWSink: Startup");
  /* Run indefinitely, until told to exit. */
  g_application_hold (app);

  G_APPLICATION_CLASS (nd_pw_sink_parent_class)->startup (app);
}

static void
nd_pw_sink_shutdown (GApplication *app)
{
  nd_pw_sink_cleanup (app);

  g_debug ("NdPWSink: Shutdown");
  G_APPLICATION_CLASS (nd_pw_sink_parent_class)->shutdown (app);
  /* Stop running */

  g_debug ("NdPWSink: Release");
  g_application_release (app);
}

static void
nd_pw_sink_class_init (NdPWSinkClass *klass)
{
  GApplicationClass *g_application_class = G_APPLICATION_CLASS (klass);
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  g_application_class->startup = nd_pw_sink_startup;
  g_application_class->shutdown = nd_pw_sink_shutdown;

  object_class->set_property = nd_pw_sink_set_property;
  object_class->get_property = nd_pw_sink_get_property;

  props[PROP_SINK] =
    g_param_spec_object ("sink", "The stream sink",
                         "The sink used to stream, usually not a MetaSink",
                         ND_TYPE_SINK,
                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, PROP_LAST, props);
}

static void
sink_notify_state_cb (NdPWSink *self, GParamSpec *pspec, NdSink *sink)
{
  NdSinkState state;

  g_object_get (sink, "state", &state, NULL);
  g_debug ("NdPWSink: State changed to %s",
           g_enum_to_string (ND_TYPE_SINK_STATE, state));

  switch (state)
    {
    case ND_SINK_STATE_ENSURE_FIREWALL:
      g_debug ("NdPWSink: Checking and installing required firewall zones.");
      break;

    case ND_SINK_STATE_WAIT_P2P:
      g_debug ("NdPWSink: Waiting for P2P connection");
      break;

    case ND_SINK_STATE_WAIT_SOCKET:
      g_debug ("NdPWSink: Establishing connection to sink");
      break;

    case ND_SINK_STATE_WAIT_STREAMING:
      g_debug ("NdPWSink: Starting to stream");
      break;

    case ND_SINK_STATE_STREAMING:
      g_debug ("NdPWSink: Streaming");
      break;

    case ND_SINK_STATE_ERROR:
      g_warning ("NdPWSink: Sink error");

    case ND_SINK_STATE_DISCONNECTED:
      g_debug ("NdPWSink: Sink disconnected");

      /* Quit the application */
      g_debug ("NdPWSink: Quitting");
      g_application_quit (G_APPLICATION (self));

      break;
    }
}

static void
nd_pw_sink_sink_available_cb (NdPWSink *self)
{
  /* change pointer from meta_sink to current_sink */
  self->sink = nd_sink_start_stream (self->sink);

  if (!self->sink)
    {
      g_warning ("NdPWSink: Could not start streaming! Quitting...");
      g_application_quit (G_APPLICATION (self));
      return;
    }

  g_signal_connect_object (self->sink,
                           "create-source",
                           (GCallback) sink_create_source_cb,
                           self,
                           G_CONNECT_SWAPPED);

  g_signal_connect_object (self->sink,
                           "create-audio-source",
                           (GCallback) sink_create_audio_source_cb,
                           self,
                           G_CONNECT_SWAPPED);

  g_signal_connect_object (self->sink,
                           "notify::state",
                           (GCallback) sink_notify_state_cb,
                           self,
                           G_CONNECT_SWAPPED);

  /* We might have moved into the error state in the meantime. */
  sink_notify_state_cb (self, NULL, self->sink);
}

static void
nd_pw_sink_init (NdPWSink *self)
{
  g_autoptr(GError) error = NULL;
  self->cancellable = g_cancellable_new ();

  g_debug ("GNOME Network Displays Stream v%s started", PACKAGE_VERSION);
}

static gboolean
on_signal (NdPWSink *self, GSource *source, const char *signal_name)
{
  g_debug ("NdPWSink: Received %s signal. Exiting...", signal_name);

  nd_sink_stop_stream (self->sink);

  return G_SOURCE_REMOVE;
}

static gboolean
on_sigterm (gpointer user_data)
{
  NdPWSink *self = ND_PW_SINK (user_data);

  return on_signal (self, self->sigterm_source, "SIGTERM");
}

static gboolean
on_sigint (gpointer user_data)
{
  NdPWSink *self = ND_PW_SINK (user_data);

  return on_signal (self, self->sigint_source, "SIGINT");
}

void
nd_pw_sink_register_unix_signals (NdPWSink *self)
{
  self->sigterm_source = g_unix_signal_source_new (SIGTERM);
  g_source_set_callback (self->sigterm_source, on_sigterm, self, NULL);
  g_source_attach (self->sigterm_source, NULL);

  self->sigint_source = g_unix_signal_source_new (SIGINT);
  g_source_set_callback (self->sigint_source, on_sigint, self, NULL);
  g_source_attach (self->sigint_source, NULL);
}

NdPWSink *
nd_pw_sink_new ()
{
  NdPWSink *pw_sink;
  g_autofree gchar *uuid = g_uuid_string_random ();
  g_autofree gchar *id = g_strdup_printf ("org.gnome.NetworkDisplays.Stream_%.8s", uuid);

  g_debug ("NdPWSink: Starting with app-id: %s", id);
  pw_sink = g_object_new (ND_TYPE_PW_SINK,
                          "application-id", id,
                          "flags", G_APPLICATION_HANDLES_OPEN,
                          NULL);

  if (!pw_sink)
    {
      g_warning ("NdPWSink: Failed to construct NdPWSink object");
      return NULL;
    }

  nd_pw_sink_register_unix_signals (pw_sink);

  return pw_sink;
}
