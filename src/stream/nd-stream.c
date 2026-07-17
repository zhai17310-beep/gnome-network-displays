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
#include "nd-stream.h"
#include "nd-pw-sink.h"
#include "nd-sink.h"
#include "nd-ap-sink.h"
#include "nd-dbus-stream.h"
#include "nd-dbus-stream-manager.h"

struct _NdStream
{
  GApplication           parent_instance;

  GSource               *sigterm_source;
  GSource               *sigint_source;

  XdpPortal             *portal;
  XdpSession            *session;
  NdDBusStream          *stream_proxy;
  NdPwSink              *pulse;
  gboolean               volume_bound; /* sink <-> pw sink volume signals wired */
  NdScreenCastSourceType screencast_type;
  gboolean               have_requested_resolution;
  gboolean               held;         /* TRUE once g_application_hold ran */
  GstElement            *video_bin;
  GstElement            *srcfilter;

  GCancellable          *cancellable;

  NdSink                *sink;

  guint                  width;
  guint                  height;
  gdouble                frequency;
  gchar                 *uuid;         /* shortid, e.g. "3a2f5b9c" */
  gchar                 *object_path;  /* /org/gnome/NetworkDisplays/stream_<shortid> */
  guint                  state;        /* NdSinkState as unsigned int */
  gboolean               had_error;    /* sink hit ERROR; exit non-zero so the unit fails */
};

enum {
  PROP_SINK = 1,
  PROP_WIDTH,
  PROP_HEIGHT,
  PROP_FREQUENCY,
  PROP_LAST,
};

static void nd_stream_bind_volume (NdStream *self);

G_DEFINE_TYPE (NdStream, nd_stream, G_TYPE_APPLICATION)

static GParamSpec * props[PROP_LAST] = { NULL, };

static void
nd_stream_get_property (GObject    *object,
                        guint       prop_id,
                        GValue     *value,
                        GParamSpec *pspec)
{
  NdStream *self = ND_STREAM (object);

  switch (prop_id)
    {
    case PROP_SINK:
      g_value_set_object (value, self->sink);
      break;

    case PROP_WIDTH:
      g_value_set_uint (value, self->width);
      break;

    case PROP_HEIGHT:
      g_value_set_uint (value, self->height);
      break;

    case PROP_FREQUENCY:
      g_value_set_double (value, self->frequency);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
nd_stream_set_property (GObject      *object,
                        guint         prop_id,
                        const GValue *value,
                        GParamSpec   *pspec)
{
  NdStream *self = ND_STREAM (object);

  switch (prop_id)
    {
    case PROP_SINK:
      if (!self->sink)
        {
          self->sink = g_value_dup_object (value);
          g_object_notify (G_OBJECT (self), "sink");
        }
      break;

    case PROP_WIDTH:
      self->width = g_value_get_uint (value);
      break;

    case PROP_HEIGHT:
      self->height = g_value_get_uint (value);
      break;

    case PROP_FREQUENCY:
      self->frequency = g_value_get_double (value);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static GstElement *
nd_stream_get_source (NdStream *self,
                      guint    *out_src_width,
                      guint    *out_src_height)
{
  g_autoptr(GVariant) stream_properties = NULL;
  GstElement *src = NULL;
  GVariant *streams = NULL;
  GVariantIter iter;
  gchar *uuid = NULL;
  guint32 node_id;
  guint32 screencast_type;
  gint32 src_w = 0;
  gint32 src_h = 0;

  g_debug ("NdStream: Getting a source");

  if (!self->session)
    g_error ("NdStream: XDP session not found!");

  streams = xdp_session_get_streams (self->session);
  if (streams == NULL)
    g_error ("NdStream: XDP session streams not found!");

  g_variant_iter_init (&iter, streams);
  g_variant_iter_loop (&iter, "(u@a{sv})", &node_id, &stream_properties);
  g_variant_lookup (stream_properties, "source_type", "u", &screencast_type);
  g_variant_lookup (stream_properties, "size", "(ii)", &src_w, &src_h);

  g_debug ("NdStream: Got stream source:");
  g_debug ("NdStream:  - node_id: %u", node_id);
  g_debug ("NdStream:  - screencast_type: %u", screencast_type);
  g_debug ("NdStream:  - resolution: %dx%d", src_w, src_h);

  switch (screencast_type)
    {
    case ND_SCREEN_CAST_SOURCE_TYPE_MONITOR:
    case ND_SCREEN_CAST_SOURCE_TYPE_WINDOW:
    case ND_SCREEN_CAST_SOURCE_TYPE_VIRTUAL:
      self->screencast_type = screencast_type;
      break;

    default:
      g_assert_not_reached ();
    }

  if (out_src_width)
    *out_src_width = src_w > 0 ? (guint) src_w : 1920;
  if (out_src_height)
    *out_src_height = src_h > 0 ? (guint) src_h : 1080;

  g_assert (ND_IS_SINK (self->sink));

  g_object_get (self->sink, "uuid", &uuid, NULL);

  g_autofree gchar *element_name = g_strdup_printf ("portal-pipewire-source-%.8s", uuid);
  src = gst_element_factory_make ("pipewiresrc", element_name);
  if (src == NULL)
    g_error ("GStreamer element \"pipewiresrc\" could not be created!");

  g_autofree gchar *path_str = g_strdup_printf ("%u", node_id);
  g_object_set (src,
                "fd", xdp_session_open_pipewire_remote (self->session),
                "path", path_str,
                "do-timestamp", TRUE,
                NULL);
  g_free (uuid);

  gst_base_src_set_live (GST_BASE_SRC (src), TRUE);

  return g_steal_pointer (&src);
}

/* ---- volume ----
 *
 * The desktop slider moved: tell the receiver. Always forwarded, NOT gated on
 * the volume caps: every sink drops an unusable set safely (no vfunc, or a
 * path it has not validated yet), and a sink that PROBES its volume path with
 * the first write must keep receiving these even while its caps are still
 * NONE — gating here would starve the probe and freeze the forwarded value at
 * whatever the node reported first (WirePlumber restores the real volume
 * moments AFTER our bind-time seed). While the caps stay NONE PipeWire is
 * also applying the gain itself, so a forwarded set that a sink drops loses
 * nothing. */
static void
pw_volume_changed_cb (NdStream *self, gdouble level, gboolean muted)
{
  if (!self->sink)
    return;

  nd_sink_set_volume (self->sink, level, muted);
}

/* The receiver's volume changed at the receiver (its remote): move the slider. */
static void
sink_volume_changed_cb (NdStream *self, gdouble level, gboolean muted)
{
  if (!self->pulse)
    return;

  nd_pw_sink_set_volume (self->pulse, level, muted);
}

/* We now know what the receiver can do. If it can set its own volume, hand the
 * gain over to it (PipeWire's own gain goes to unity, so it is not applied
 * twice). If it cannot — or it could and just lost the channel — take the gain
 * back, or the slider goes dead. */
static void
sink_volume_caps_changed_cb (NdStream *self, guint caps)
{
  if (!self->pulse)
    return;

  nd_pw_sink_set_device_volume_control (self->pulse,
                                        (caps & ND_SINK_VOLUME_SET) != 0);
}

/* Both halves arrive asynchronously and in no guaranteed order (the sink appears
 * when the stream starts, the PipeWire node when its async init lands), so this
 * is called from both and must be idempotent. */
static void
nd_stream_bind_volume (NdStream *self)
{
  if (self->volume_bound || !self->sink || !self->pulse)
    return;

  self->volume_bound = TRUE;

  g_signal_connect_object (self->pulse, "volume-changed",
                           (GCallback) pw_volume_changed_cb,
                           self, G_CONNECT_SWAPPED);

  g_signal_connect_object (self->sink, "volume-changed",
                           (GCallback) sink_volume_changed_cb,
                           self, G_CONNECT_SWAPPED);

  g_signal_connect_object (self->sink, "volume-caps-changed",
                           (GCallback) sink_volume_caps_changed_cb,
                           self, G_CONNECT_SWAPPED);

  /* The receiver may already have reported its volume before both halves
   * existed. */
  sink_volume_caps_changed_cb (self, nd_sink_get_volume_caps (self->sink));

  /* No initial write: this node starts at unity, which would send the receiver
   * to full volume. The receiver keeps its own level until the user moves the
   * slider. */

  g_debug ("NdStream: volume sync bound");
}

void
session_closed_cb (NdStream * self, NdSink * sink)
{
  g_debug ("NdStream: Session closed cb (portal cancelled or closed)");

  if (self->sink)
    nd_sink_stop_stream (self->sink);

  g_clear_object (&self->session);
}

static GstElement *
sink_create_source_cb (NdStream * self, NdSink * sink)
{
  GstCaps *caps = NULL;
  GstBin *bin;
  GstElement *src, *dst, *res;

  g_debug ("NdStream: Sink create source cb (type=%d)", self->screencast_type);

  bin = GST_BIN (gst_bin_new ("screencast source bin"));
  self->video_bin = GST_ELEMENT (bin);

  guint src_width = 0;
  guint src_height = 0;

  src = nd_stream_get_source (self, &src_width, &src_height);
  if (!src)
    g_error ("NdStream: Error creating video source element, likely a missing dependency!");

  gst_bin_add (bin, src);

  dst = gst_element_factory_make ("intervideosink", "inter video sink");
  if (!dst)
    g_error ("NdStream: Error creating intervideosink, missing dependency!");
  g_object_set (dst,
                "channel", "nd-inter-video",
                "max-lateness", (gint64) - 1,
                "sync", FALSE,
                NULL);
  gst_bin_add (bin, dst);

  if (self->screencast_type == ND_SCREEN_CAST_SOURCE_TYPE_VIRTUAL)
    {
      /* Initial caps for virtual display */
      self->srcfilter = gst_element_factory_make ("capsfilter", "srcfilter");
      gst_bin_add (bin, self->srcfilter);

      guint width = self->width ? self->width : 1920;
      guint height = self->height ? self->height : 1080;

      caps = gst_caps_new_simple ("video/x-raw",
                                  "max-framerate", GST_TYPE_FRACTION, 30, 1,
                                  "width", G_TYPE_INT, width,
                                  "height", G_TYPE_INT, height,
                                  NULL);
      g_object_set (self->srcfilter, "caps", caps, NULL);
      gst_caps_unref (caps);

      gst_element_link_many (src, self->srcfilter, dst, NULL);
    }
  else
    {
      self->srcfilter = NULL;
      gst_element_link (src, dst);
    }
  res = gst_element_factory_make ("intervideosrc", "screencastsrc");
  g_object_set (res,
                "do-timestamp", FALSE,
                "timeout", (guint64) G_MAXUINT64,
                "channel", "nd-inter-video",
                NULL);

  gst_bin_add (bin, res);

  gst_element_add_pad (GST_ELEMENT (bin),
                       gst_ghost_pad_new ("src",
                                          gst_element_get_static_pad (res,
                                                                      "src")));

  g_object_ref_sink (bin);

  GST_DEBUG_BIN_TO_DOT_FILE (bin,
                             GST_DEBUG_GRAPH_SHOW_ALL,
                             "nd-stream-screencast-bin");

  g_debug ("NdStream: screencast source bin created, returning bin");

  return GST_ELEMENT (bin);
}

static GstElement *
sink_create_audio_source_cb (NdStream * self, NdSink * sink)
{
  GstElement *res;

  g_debug ("NdStream: Sink create audio source cb");

  if (!self->pulse)
    return NULL;

  res = nd_pw_sink_get_source (self->pulse);

  return g_object_ref_sink (res);
}

static void
nd_stream_cleanup (GApplication *app)
{
  NdStream *self = ND_STREAM (app);

  g_debug ("NdStream: Cleanup");

  if (self->stream_proxy)
    {
      g_dbus_interface_skeleton_unexport (G_DBUS_INTERFACE_SKELETON (self->stream_proxy));
      g_clear_object (&self->stream_proxy);
    }

  self->video_bin = NULL;
  self->srcfilter = NULL;

  g_clear_object (&self->portal);
  if (self->session)
    {
      g_debug ("NdStream: Closing screencast session");
      xdp_session_close (self->session);
    }
  g_clear_object (&self->session);

  /* Destroy the sink first: it owns the GStreamer pipeline whose appsrc the
   * PipeWire sink feeds. Disconnecting the sink out from under a live appsrc is
   * a use-after-removal, so tear the pipeline down before it. */
  g_clear_object (&self->sink);

  if (self->pulse)
    {
      g_debug ("NdStream: Unloading PipeWire sink");
      nd_pw_sink_unload (self->pulse);
      g_clear_object (&self->pulse);
    }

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

  if (self->cancellable)
    {
      g_cancellable_cancel (self->cancellable);
      g_clear_object (&self->cancellable);
    }

  g_clear_pointer (&self->uuid, g_free);
  g_clear_pointer (&self->object_path, g_free);
}

/* ------------------------------------------------------------------------ */
/* D-Bus method handlers                                                    */
/* ------------------------------------------------------------------------ */
static gboolean
handle_set_resolution (NdDBusStream          *skeleton,
                       GDBusMethodInvocation *invocation,
                       guint                  width,
                       guint                  height,
                       gdouble                frequency,
                       gpointer               user_data)
{
  NdStream *self = ND_STREAM (user_data);

  g_debug ("NdStream: SetResolution request: %ux%u@%.2f",
           width, height, frequency);

  /* Update internal state */
  self->width = width;
  self->height = height;
  self->frequency = frequency;

  /* ------------------------------------------------------------
   * CASE 1: Virtual display (XDP virtual monitor)
   * ------------------------------------------------------------ */
  if (self->screencast_type == ND_SCREEN_CAST_SOURCE_TYPE_VIRTUAL)
    {
      if (self->srcfilter == NULL)
        g_warning ("NdStream: SetResolution called but srcfilter is NULL (stream not ready yet)");
      else
        {
          /* XXX: Hardcode to 30Hz */
          gint fr = 30;

          /* 0 means "auto" (e.g. the client's Auto entry); fall back to
           * the initial-caps defaults — 0×0 caps would break negotiation
           * mid-stream. */
          guint caps_width = width ? width : 1920;
          guint caps_height = height ? height : 1080;

          GstCaps *caps = gst_caps_new_simple ("video/x-raw",
                                               "width",  G_TYPE_INT, caps_width,
                                               "height", G_TYPE_INT, caps_height,
                                               "max-framerate", GST_TYPE_FRACTION, fr, 1,
                                               NULL);

          g_object_set (self->srcfilter, "caps", caps, NULL);
          gst_caps_unref (caps);

          g_debug ("NdStream: Updated virtual srcfilter caps to %ux%u@%d",
                   caps_width, caps_height, fr);
        }

      nd_dbus_stream_complete_set_resolution (self->stream_proxy,
                                              invocation,
                                              TRUE);
      return TRUE;
    }

  /* ------------------------------------------------------------
   * CASE 2: Real monitor or window
   * ------------------------------------------------------------ */
  if (self->screencast_type == ND_SCREEN_CAST_SOURCE_TYPE_MONITOR ||
      self->screencast_type == ND_SCREEN_CAST_SOURCE_TYPE_WINDOW)
    {
      gboolean applied = FALSE;

      if (!self->sink)
        g_warning ("NdStream: SetResolution for real monitor but sink is NULL");
      else
        {
          /* Forward to sink implementation (GND pipeline) */
          applied = nd_sink_set_resolution (self->sink, width, height, frequency);
          if (!applied)
            g_warning ("NdStream: Sink refused SetResolution");
          else
            g_debug ("NdStream: Forwarded SetResolution to sink (%ux%u@%.2f)",
                     width, height, frequency);
        }

      /* Report the real outcome so the daemon/client don't pretend the
       * resolution changed when the sink refused it. */
      nd_dbus_stream_complete_set_resolution (self->stream_proxy,
                                              invocation,
                                              applied);
      return TRUE;
    }

  g_warning ("NdStream: SetResolution called for unsupported screencast type %u",
             self->screencast_type);

  nd_dbus_stream_complete_set_resolution (self->stream_proxy,
                                          invocation,
                                          FALSE);
  return TRUE;
}



static gboolean
handle_get_resolution (NdDBusStream          *skeleton,
                       GDBusMethodInvocation *invocation,
                       gpointer               user_data)
{
  NdStream *self = ND_STREAM (user_data);

  nd_dbus_stream_complete_get_resolution (self->stream_proxy,
                                          invocation,
                                          self->width,
                                          self->height,
                                          self->frequency);

  g_debug ("NdStream: handling_get_resolution: Got resolution %ux%u@%.2fHz",
           self->width, self->height, self->frequency);
  return TRUE;
}

/* The client read a first-time pairing code off the receiver and sent it back
 * down; hand it to the concrete sink to resume pairing. Fire-and-forget: the
 * sink forwards it into the pairing state machine, so we complete the call
 * immediately rather than blocking on pairing success. */
static gboolean
handle_provide_pin (NdDBusStream          *skeleton,
                    GDBusMethodInvocation *invocation,
                    const gchar           *pin,
                    gpointer               user_data)
{
  NdStream *self = ND_STREAM (user_data);

  if (ND_IS_AP_SINK (self->sink))
    {
      g_debug ("NdStream: forwarding the pairing code to the AirPlay sink");
      nd_ap_sink_provide_pin (ND_AP_SINK (self->sink), pin);
    }
  else
    g_warning ("NdStream: ProvidePin called but the sink takes no pairing code");

  /* No longer waiting on the user; clear the latch. A wrong code makes the sink
   * raise pin-required again, which re-latches it. */
  nd_dbus_stream_set_awaiting_pin (self->stream_proxy, FALSE);

  nd_dbus_stream_complete_provide_pin (self->stream_proxy, invocation);
  return TRUE;
}

/* The concrete AirPlay protocol sink is waiting for a first-time pairing code; ask the
 * client (via the daemon) to prompt. Connected G_CONNECT_SWAPPED, so the
 * instance arrives as the second argument. */
static void
sink_pin_required_cb (NdStream *self,
                      NdSink   *sink)
{
  g_debug ("NdStream: the receiver is showing a pairing code; requesting it");

  if (self->stream_proxy)
    {
      /* Latch first — a daemon that attaches after this one-shot signal reads
       * the property to catch up — then emit the live prompt. */
      nd_dbus_stream_set_awaiting_pin (self->stream_proxy, TRUE);
      nd_dbus_stream_emit_pin_required (self->stream_proxy);
    }
}

static void
sink_notify_state_cb (NdStream   *self,
                      GParamSpec *pspec,
                      NdSink     *sink)
{
  NdSinkState state;

  g_object_get (sink, "state", &state, NULL);
  g_debug ("NdStream: State changed to %s",
           g_enum_to_string (ND_TYPE_SINK_STATE, state));

  /* Mirror sink state into the Stream D-Bus property */
  self->state = (guint) state;

  if (self->stream_proxy)
    nd_dbus_stream_set_state (self->stream_proxy, self->state);

  switch (state)
    {
    case ND_SINK_STATE_ENSURE_FIREWALL:
      g_debug ("NdStream: Checking and installing required firewall zones.");
      break;

    case ND_SINK_STATE_WAIT_P2P:
      g_debug ("NdStream: Waiting for P2P connection");
      break;

    case ND_SINK_STATE_WAIT_SOCKET:
      g_debug ("NdStream: Establishing connection to sink");
      break;

    case ND_SINK_STATE_WAIT_STREAMING:
      g_debug ("NdStream: Starting to stream");
      break;

    case ND_SINK_STATE_STREAMING:
      g_debug ("NdStream: Streaming");
      break;

    case ND_SINK_STATE_ERROR:
      g_warning ("NdStream: Sink error");
      self->had_error = TRUE;

      /* We are about to quit, and the codegen skeleton only emits
       * PropertiesChanged from an idle that will never run (cleanup unexports
       * the skeleton first). Flush the ERROR state onto the bus NOW, or the
       * daemon never learns the stream failed and the user gets no error. */
      if (self->stream_proxy)
        {
          GDBusConnection *conn =
            g_dbus_interface_skeleton_get_connection (G_DBUS_INTERFACE_SKELETON (self->stream_proxy));

          g_dbus_interface_skeleton_flush (G_DBUS_INTERFACE_SKELETON (self->stream_proxy));
          if (conn)
            g_dbus_connection_flush_sync (conn, NULL, NULL);
        }
    /* fallthrough */

    case ND_SINK_STATE_DISCONNECTED:
      g_debug ("NdStream: Sink disconnected");

      self->video_bin = NULL;
      self->srcfilter = NULL;

      g_debug ("NdStream: Quitting");
      g_application_quit (G_APPLICATION (self));

      break;
    }
}

/* ------------------------------------------------------------------------ */
/* Portal callbacks                                                         */
/* ------------------------------------------------------------------------ */

static void
nd_screencast_started_cb (GObject      *source_object,
                          GAsyncResult *result,
                          gpointer      user_data)
{
  g_autoptr(GError) error = NULL;
  XdpSession *session = XDP_SESSION (source_object);
  NdStream *self = ND_STREAM (user_data);

  g_debug ("NdStream: Screencast started cb");

  if (!xdp_session_start_finish (session, result, &error))
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        {
          g_warning ("NdStream: Error initializing screencast portal: %s",
                     error->message);

          /* Unknown method means the portal does not exist, give a slightly
           * more specific warning then.
           */
          if (g_error_matches (error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD))
            g_warning ("NdStream: Screencasting portal is unavailable! It is required to select the monitor to stream!");
        }

      g_warning ("NdStream: Failed to start screencast session: %s\nNdStream: Quitting...",
                 error->message);
      g_application_quit (G_APPLICATION (self));
      return;
    }

  g_debug ("NdStream: Created screencast session");
  g_signal_connect_object (self->session,
                           "closed",
                           (GCallback) session_closed_cb,
                           self,
                           G_CONNECT_SWAPPED);

  /* change pointer from meta_sink to current_sink */
  self->sink = nd_sink_start_stream (self->sink);

  if (!self->sink)
    {
      g_warning ("NdStream: Could not start streaming! Quitting...");
      g_application_quit (G_APPLICATION (self));
      return;
    }

  nd_stream_bind_volume (self);

  /* Hand the requested resolution to the concrete sink; before any media
   * exists this is stored and honored during protocol negotiation. */
  if (self->have_requested_resolution &&
      !nd_sink_set_resolution (self->sink, self->width, self->height, self->frequency))
    g_debug ("NdStream: Sink does not support a requested resolution");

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

  /* First-time AirPlay protocol pairing raises "pin-required" asynchronously during
   * pairing; connect it now (before the session can raise it) since, unlike
   * state, a missed one-shot signal cannot be replayed. Only NdApSink
   * carries this signal, so guard on the concrete type. */
  if (ND_IS_AP_SINK (self->sink))
    g_signal_connect_object (self->sink,
                             "pin-required",
                             (GCallback) sink_pin_required_cb,
                             self,
                             G_CONNECT_SWAPPED);

  /* We might have moved into the error state in the meantime. */
  sink_notify_state_cb (self, NULL, self->sink);
}

static void
nd_pw_sink_init_async_cb (GObject      *source_object,
                          GAsyncResult *res,
                          gpointer      user_data)
{
  g_autoptr(GError) error = NULL;
  NdStream *self = ND_STREAM (user_data);

  g_debug ("NdStream: PipeWire sink init async cb");

  if (!g_async_initable_init_finish (G_ASYNC_INITABLE (source_object),
                                     res,
                                     &error))
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_warning ("NdStream: Error initializing audio sink: %s",
                   error->message);

      /* Drop our reference; the GTask will drop its own when destroyed. */
      g_clear_object (&self->pulse);
      return;
    }

  nd_stream_bind_volume (self);
}

static void
nd_screencast_init_cb (GObject      *source_object,
                       GAsyncResult *result,
                       gpointer      user_data)
{
  g_autoptr(GError) error = NULL;
  XdpPortal *portal = XDP_PORTAL (source_object);
  NdStream *self = ND_STREAM (user_data);
  NdSink *sink = ND_SINK (self->sink);
  gchar *name = NULL;
  gchar *uuid = NULL;

  g_debug ("NdStream: Screencast init cb");

  g_assert (ND_IS_SINK (sink));

  self->portal = portal;
  self->session =
    xdp_portal_create_screencast_session_finish (self->portal,
                                                 result,
                                                 &error);
  if (self->session == NULL)
    {
      g_warning ("NdStream: Failed to create screencast session: %s",
                 error->message);
      g_application_quit (G_APPLICATION (self));
      return;
    }

  xdp_session_start (self->session,
                     NULL,
                     NULL,
                     nd_screencast_started_cb,
                     self);

  g_object_get (sink, "display-name", &name, NULL);
  g_object_get (sink, "uuid", &uuid, NULL);

  self->pulse = nd_pw_sink_new (name, uuid);
  g_async_initable_init_async (G_ASYNC_INITABLE (self->pulse),
                               G_PRIORITY_LOW,
                               self->cancellable,
                               nd_pw_sink_init_async_cb,
                               self);
}

static void
nd_stream_startup (GApplication *app)
{
  NdStream *self = ND_STREAM (app);

  g_autoptr(GError) error = NULL;

  g_debug ("NdStream: Startup");

  G_APPLICATION_CLASS (nd_stream_parent_class)->startup (app);

  /* D-Bus skeleton export – now that the app is registered */
  self->stream_proxy = nd_dbus_stream_skeleton_new ();
  g_signal_connect (self->stream_proxy, "handle-set-resolution",
                    G_CALLBACK (handle_set_resolution), self);
  g_signal_connect (self->stream_proxy, "handle-get-resolution",
                    G_CALLBACK (handle_get_resolution), self);
  g_signal_connect (self->stream_proxy, "handle-provide-pin",
                    G_CALLBACK (handle_provide_pin), self);

  /* Initialize D-Bus state to DISCONNECTED */
  self->state = ND_SINK_STATE_DISCONNECTED;
  nd_dbus_stream_set_state (self->stream_proxy, self->state);
  nd_dbus_stream_set_awaiting_pin (self->stream_proxy, FALSE);

  GDBusConnection *conn = g_application_get_dbus_connection (app);
  if (!conn)
    {
      g_critical ("NdStream: No D-Bus connection");
      return;
    }

  if (!g_dbus_interface_skeleton_export (G_DBUS_INTERFACE_SKELETON (self->stream_proxy),
                                         conn,
                                         self->object_path,
                                         NULL))
    {
      g_critical ("NdStream: Failed to export D-Bus object at %s",
                  self->object_path);
      return;
    }

  g_debug ("NdStream: Exported D-Bus object at %s", self->object_path);

  /* 0 = automatic; the virtual-monitor caps substitute their defaults. */
  self->width = 0;
  self->height = 0;
  self->frequency = 0.0;
  self->video_bin = NULL;
  self->srcfilter = NULL;

  /* The daemon passes the requested resolution via the unit environment;
   * this is the only place it is parsed. It is applied to the sink after
   * start_stream (real monitors/windows) and to the virtual display caps. */
  {
    const gchar *env_width = g_getenv ("ND_WIDTH");
    const gchar *env_height = g_getenv ("ND_HEIGHT");
    const gchar *env_frequency = g_getenv ("ND_FREQUENCY");

    /* Size and rate are requested independently; an axis left at 0 is
     * filled in by the sink's policy. */
    guint width = env_width ? (guint) g_ascii_strtoull (env_width, NULL, 10) : 0;
    guint height = env_height ? (guint) g_ascii_strtoull (env_height, NULL, 10) : 0;
    gdouble frequency = env_frequency ? g_ascii_strtod (env_frequency, NULL) : 0.0;

    if (width > 0 || height > 0 || frequency > 0.0)
      {
        g_debug ("NdStream: Requested resolution from environment: %ux%u@%.2f",
                 width, height, frequency);
        self->width = width;
        self->height = height;
        self->frequency = frequency;
        self->have_requested_resolution = TRUE;
      }
  }

  self->cancellable = g_cancellable_new ();

  self->portal = xdp_portal_initable_new (&error);
  if (error)
    {
      g_warning ("NdStream: Failed to create screencast portal: %s",
                 error->message);
      g_application_quit (app);
      return;
    }

  if (!self->portal)
    {
      g_debug ("NdStream: Couldn't acquire portal. Quitting...");
      g_application_quit (app);
      return;
    }

  xdp_portal_create_screencast_session (self->portal,
                                        XDP_OUTPUT_MONITOR |
                                        XDP_OUTPUT_WINDOW |
                                        XDP_OUTPUT_VIRTUAL,
                                        XDP_SCREENCAST_FLAG_NONE,
                                        XDP_CURSOR_MODE_EMBEDDED,
                                        XDP_PERSIST_MODE_NONE,
                                        NULL,
                                        self->cancellable,
                                        nd_screencast_init_cb,
                                        self);

  g_debug ("NdStream: Got a portal");

  /* Run until told to exit */
  g_application_hold (app);
  self->held = TRUE;
}

static void
nd_stream_shutdown (GApplication *app)
{
  NdStream *self = ND_STREAM (app);

  nd_stream_cleanup (app);

  g_debug ("NdStream: Shutdown");
  G_APPLICATION_CLASS (nd_stream_parent_class)->shutdown (app);
  /* Stop running */

  if (self->held)
    {
      g_debug ("NdStream: Release");
      g_application_release (app);
    }
}

static void
nd_stream_class_init (NdStreamClass *klass)
{
  GApplicationClass *g_application_class = G_APPLICATION_CLASS (klass);
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  g_application_class->startup = nd_stream_startup;
  g_application_class->shutdown = nd_stream_shutdown;

  object_class->set_property = nd_stream_set_property;
  object_class->get_property = nd_stream_get_property;

  props[PROP_SINK] =
    g_param_spec_object ("sink", "The stream sink",
                         "The sink used to stream, usually not a MetaSink",
                         ND_TYPE_SINK,
                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

  props[PROP_WIDTH] =
    g_param_spec_uint ("width", "Width",
                       "The width of the stream",
                       1, G_MAXUINT, 1920,
                       G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

  props[PROP_HEIGHT] =
    g_param_spec_uint ("height", "Height",
                       "The height of the stream",
                       1, G_MAXUINT, 1080,
                       G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

  props[PROP_FREQUENCY] =
    g_param_spec_double ("frequency", "Frequency",
                         "The frequency of the stream",
                         0.1, 240.0, 60.0,
                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, PROP_LAST, props);
}


static void
nd_stream_init (NdStream *self)
{
  g_debug ("GNOME Network Displays Stream v%s started", PACKAGE_VERSION);

  /* Start as DISCONNECTED; will be updated from sink_notify_state_cb */
  self->state = ND_SINK_STATE_DISCONNECTED;
}

/* ------------------------------------------------------------------------ */
/* Unix signal handling                                                     */
/* ------------------------------------------------------------------------ */

static gboolean
on_signal (NdStream *self, GSource *source, const char *signal_name)
{
  g_debug ("NdStream: Received %s signal. Exiting...", signal_name);

  if (self->sink)
    nd_sink_stop_stream (self->sink);

  return G_SOURCE_REMOVE;
}

static gboolean
on_sigterm (gpointer user_data)
{
  NdStream *self = ND_STREAM (user_data);

  return on_signal (self, self->sigterm_source, "SIGTERM");
}

static gboolean
on_sigint (gpointer user_data)
{
  NdStream *self = ND_STREAM (user_data);

  return on_signal (self, self->sigint_source, "SIGINT");
}

void
nd_stream_register_unix_signals (NdStream *self)
{
  self->sigterm_source = g_unix_signal_source_new (SIGTERM);
  g_source_set_callback (self->sigterm_source, on_sigterm, self, NULL);
  g_source_attach (self->sigterm_source, NULL);

  self->sigint_source = g_unix_signal_source_new (SIGINT);
  g_source_set_callback (self->sigint_source, on_sigint, self, NULL);
  g_source_attach (self->sigint_source, NULL);
}

gboolean
nd_stream_had_error (NdStream *self)
{
  g_return_val_if_fail (ND_IS_STREAM (self), FALSE);

  return self->had_error;
}

NdStream *
nd_stream_new (void)
{
  NdStream *stream;

  const gchar *forced_id = g_getenv ("ND_STREAM_ID");
  const gchar *instance = g_getenv ("ND_STREAM_INSTANCE");
  gchar shortid[9];

  if (forced_id && strlen (forced_id) == 8)
    {
      memcpy (shortid, forced_id, 8);
      shortid[8] = '\0';
      g_debug ("NdStream: Using manager-provided shortid '%s'", shortid);
    }
  else
    {
      memcpy (shortid, "deadbeef", 8);
      shortid[8] = '\0';
      g_debug ("NdStream: Using fallback shortid '%s'", shortid);
    }

  /* The daemon provides a per-unit instance string so that overlapping
   * streams for the same sink (quick stop + restart) don't collide on
   * the bus name; fall back to the plain shortid for legacy units. */
  if (!instance || !*instance)
    instance = shortid;

  g_autofree gchar *app_id = g_strdup_printf ("org.gnome.NetworkDisplays.stream_%s", instance);
  g_autofree gchar *path   = g_strdup_printf ("/org/gnome/NetworkDisplays/stream_%s", instance);

  if (!g_application_id_is_valid (app_id))
    {
      g_warning ("NdStream: INVALID app-id '%s', falling back to shortid", app_id);
      g_free (app_id);
      g_free (path);
      app_id = g_strdup_printf ("org.gnome.NetworkDisplays.stream_%s", shortid);
      path   = g_strdup_printf ("/org/gnome/NetworkDisplays/stream_%s", shortid);
    }
  else
    g_debug ("NdStream: VALID app-id '%s'", app_id);

  g_debug ("NdStream: Starting with app-id '%s', object-path '%s'",
           app_id, path);

  stream = g_object_new (ND_TYPE_STREAM,
                         "application-id", app_id,
                         "flags", G_APPLICATION_HANDLES_OPEN,
                         NULL);

  if (!stream)
    {
      g_warning ("NdStream: Failed to construct NdStream object");
      return NULL;
    }

  stream->uuid        = g_strdup (shortid);
  stream->object_path = g_strdup (path);

  nd_stream_register_unix_signals (stream);

  return stream;
}
