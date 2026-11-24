/* cc-http-server.c
 *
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

#include <string.h>

#include "cc-http-server.h"
#include "cc-common.h"

/* TODO: check if only audio streams can go through */
const gchar *content_types[ELEMENT_NONE] = {
  [ELEMENT_WEBM] = "video/webm",
  [ELEMENT_MATROSKA] = "video/x-matroska",
  [ELEMENT_MP4] = "video/mp4",
};

struct _CcHttpServer
{
  CcMediaFactory parent_instance;

  SoupServer    *server;
  GMainContext  *context;   /* thread-default context of start_server; Soup and
                             * the stream-started notification both run here */
  gchar         *remote_address;
  guint          port;
  GSource       *stream_started_source;
  gboolean       disposing;
};

G_DEFINE_TYPE (CcHttpServer, cc_http_server, CC_TYPE_MEDIA_FACTORY)

enum {
  PROP_PORT = 1,
  NR_PROPS,
};

static GParamSpec * props[NR_PROPS] = { NULL, };

enum {
  SIGNAL_STREAM_STARTED,
  NR_SIGNALS
};

static guint signals[NR_SIGNALS];

static void
cc_http_server_get_property (GObject    *object,
                             guint       prop_id,
                             GValue     *value,
                             GParamSpec *pspec)
{
  CcHttpServer *self = CC_HTTP_SERVER (object);

  switch (prop_id)
    {
    case PROP_PORT:
      g_value_set_uint (value, self->port);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

/* GSTREAMER */

static void
client_socket_removed_cb (GstElement *multisocketsink,
                          GSocket    *socket,
                          gpointer    unused)
{
  gboolean ok;

  g_autoptr(GError) err = NULL;

  (void) unused;

  /* TODO: using READY or NULL state does not let pipeline start again, needs investigation */
  /*
     GstMessage *message;
     g_autoptr(GstBus) bus = NULL;
     CcMediaFactory *factory;

     factory = CC_MEDIA_FACTORY (self);
     message = gst_message_new_request_state (GST_OBJECT (multisocketsink), GST_STATE_NULL);
     bus = gst_pipeline_get_bus (GST_PIPELINE (factory->pipeline));
     gst_bus_post (bus, message);
   */

  /* close the socket */
  ok = g_socket_close (socket, &err);
  if (!ok)
    g_warning ("CcHttpServer: Error closing the socket: %s",
               err ? err->message : "none");

  /* Release the connection stolen from Soup in wrote_headers_cb. */
  g_object_set_data (G_OBJECT (socket), "cc-http-connection", NULL);
}

/* SOUP SERVER */

static void
server_weak_free (gpointer data)
{
  GWeakRef *weak = data;

  g_weak_ref_clear (weak);
  g_free (weak);
}

static gboolean
set_ui_streaming_state_cb (gpointer data)
{
  g_autoptr(CcHttpServer) self = g_weak_ref_get (data);

  if (!self)
    return G_SOURCE_REMOVE;

  g_clear_pointer (&self->stream_started_source, g_source_unref);
  if (!self->disposing)
    g_signal_emit_by_name (self, "stream-started");
  return G_SOURCE_REMOVE;
}

static void
wrote_headers_cb (SoupServerMessage *msg, CcHttpServer *self)
{
  GIOStream *connection;
  GSocket *socket;
  GstElement *multisocketsink;

  if (self->disposing || !CC_MEDIA_FACTORY (self)->pipeline)
    return;

  socket = soup_server_message_get_socket (msg);
  if (!socket || g_socket_is_closed (socket))
    return;

  /* multisocketsink streams to this socket from its own thread and
   * client_socket_removed_cb closes it, so take the connection away from Soup:
   * otherwise soup_server_disconnect() closes it under the running pipeline,
   * and every dropped client leaves a dead connection behind in Soup. The
   * socket holds the connection until multisocketsink removes the socket. */
  connection = soup_server_message_steal_connection (msg);
  if (!connection)
    return;
  g_object_set_data_full (G_OBJECT (socket), "cc-http-connection",
                          connection, g_object_unref);

  multisocketsink = gst_bin_get_by_name (GST_BIN (CC_MEDIA_FACTORY (self)->pipeline), "cc-multisocketsink");
  g_signal_emit_by_name (multisocketsink, "add", socket);
  gst_object_unref (multisocketsink);

  if (!cc_media_factory_set_pipeline_state (CC_MEDIA_FACTORY (self), GST_STATE_PLAYING))
    return;

  if (!self->stream_started_source)
    {
      g_autoptr(GSource) source = g_idle_source_new ();
      GWeakRef *weak = g_new0 (GWeakRef, 1);

      g_weak_ref_init (weak, self);
      g_source_set_priority (source, G_PRIORITY_DEFAULT);
      g_source_set_callback (source, set_ui_streaming_state_cb,
                             weak, server_weak_free);
      self->stream_started_source = g_source_ref (source);
      g_source_attach (source, self->context);
    }
}

/* Whether @address is the receiver's, also when the dual-stack listener
 * reports an IPv4 peer as an IPv4-mapped IPv6 address. */
static gboolean
cc_http_server_is_receiver (CcHttpServer *self, GInetAddress *address)
{
  static const guint8 v4_mapped_prefix[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };

  g_autoptr(GInetAddress) receiver = NULL;
  g_autoptr(GInetAddress) unmapped = NULL;

  if (self->remote_address == NULL)
    return FALSE;

  receiver = g_inet_address_new_from_string (self->remote_address);
  if (receiver == NULL)
    return FALSE;

  if (g_inet_address_equal (address, receiver))
    return TRUE;

  if (g_inet_address_get_family (address) == G_SOCKET_FAMILY_IPV6 &&
      g_inet_address_get_family (receiver) == G_SOCKET_FAMILY_IPV4 &&
      memcmp (g_inet_address_to_bytes (address), v4_mapped_prefix, sizeof (v4_mapped_prefix)) == 0)
    {
      unmapped = g_inet_address_new_from_bytes (g_inet_address_to_bytes (address) + sizeof (v4_mapped_prefix),
                                                G_SOCKET_FAMILY_IPV4);
      return g_inet_address_equal (unmapped, receiver);
    }

  return FALSE;
}

static void
server_callback (SoupServer        *server,
                 SoupServerMessage *msg,
                 const char        *path,
                 GHashTable        *query,
                 gpointer           user_data)
{
  GInetSocketAddress *inet_sock_addr = NULL;

  g_autoptr(CcHttpServer) self = g_weak_ref_get (user_data);

  if (!self || self->disposing)
    {
      soup_server_message_set_status (msg, SOUP_STATUS_SERVICE_UNAVAILABLE, NULL);
      return;
    }

  if (soup_server_message_get_method (msg) != SOUP_METHOD_GET ||
      g_strcmp0 (path, "/") != 0)
    {
      soup_server_message_set_status (msg, SOUP_STATUS_FORBIDDEN, NULL); /* 403 */
      return;
    }

  inet_sock_addr = G_INET_SOCKET_ADDRESS (soup_server_message_get_remote_address (msg));
  if (!inet_sock_addr)
    {
      soup_server_message_set_status (msg, SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL); /* 500 */
      return;
    }

  /* Serve the screen only to the receiver we cast to; the dummy sink serves
   * any local test player. */
  if (g_strcmp0 (self->remote_address, "dummy-sink") != 0 &&
      !cc_http_server_is_receiver (self, g_inet_socket_address_get_address (inet_sock_addr)))
    {
      soup_server_message_set_status (msg, SOUP_STATUS_FORBIDDEN, NULL); /* 403 */
      return;
    }

  soup_message_headers_set_encoding (soup_server_message_get_response_headers (msg),
                                     SOUP_ENCODING_EOF);
  soup_message_headers_set_content_type (soup_server_message_get_response_headers (msg),
                                         content_types[cc_media_factory_profiles[CC_MEDIA_FACTORY (self)->factory_profile].muxer],
                                         NULL);
  soup_server_message_set_status (msg, SOUP_STATUS_OK, NULL);

  g_signal_connect_object (msg, "wrote-headers", G_CALLBACK (wrote_headers_cb), self, 0);
}

/* PUBLIC FUNCTIONS */

gboolean
cc_http_server_start_server (CcHttpServer *self, GError **error)
{
  g_autoslist (GUri) gslist = NULL;
  g_autoptr(GError) local_error = NULL;
  GUri *soup_uri = NULL;

  CcMediaFactory *factory;
  GstElement *multisocketsink;
  gboolean success;

  factory = (CcMediaFactory *) self;

  g_clear_pointer (&self->context, g_main_context_unref);
  self->context = g_main_context_ref_thread_default ();

  success = cc_media_factory_create_pipeline (factory, &local_error);
  if (!success)
    {
      g_set_error (error,
                   CC_ERROR,
                   CC_ERROR_GST_PIPELINE_CREATION_FAILED,
                   "Unable to create the pipeline: %s", local_error->message);
      return FALSE;
    }

  multisocketsink = gst_bin_get_by_name (GST_BIN (factory->pipeline), "cc-multisocketsink");
  g_signal_connect (multisocketsink,
                    "client-socket-removed",
                    G_CALLBACK (client_socket_removed_cb),
                    NULL);
  gst_object_unref (multisocketsink);

  self->server = soup_server_new ("server-header",
                                  "simple-httpd ",
                                  NULL);

  success = soup_server_listen_all (self->server, 0, 0, &local_error);
  if (!success)
    {
      g_set_error (error,
                   CC_ERROR,
                   CC_ERROR_HTTP_SERVER_LISTEN_FAILED,
                   "Failed to start the HTTP server: %s", local_error->message);
      return FALSE;
    }

  gslist = soup_server_get_uris (self->server);
  soup_uri = (GUri *) gslist->data;
  self->port = (guint) g_uri_get_port (soup_uri);

  g_debug ("CcHttpServer: Listening on port %d", self->port);

  GWeakRef *weak = g_new0 (GWeakRef, 1);
  g_weak_ref_init (weak, self);
  soup_server_add_handler (self->server, NULL,
                           server_callback, weak, server_weak_free);

  return TRUE;
}

CcHttpServer *
cc_http_server_new (gchar *remote_address)
{
  CcHttpServer *self = g_object_new (CC_TYPE_HTTP_SERVER, NULL);

  self->remote_address = g_strdup (remote_address);

  return g_steal_pointer (&self);
}

static void
cc_http_server_dispose (GObject *object)
{
  CcHttpServer *self = CC_HTTP_SERVER (object);

  self->disposing = TRUE;
  if (self->stream_started_source)
    {
      g_source_destroy (self->stream_started_source);
      g_clear_pointer (&self->stream_started_source, g_source_unref);
    }

  if (self->server)
    {
      soup_server_remove_handler (self->server, NULL);
      soup_server_disconnect (self->server);
      g_clear_object (&self->server);
    }

  G_OBJECT_CLASS (cc_http_server_parent_class)->dispose (object);
}

static void
cc_http_server_finalize (GObject *object)
{
  CcHttpServer *self = CC_HTTP_SERVER (object);

  g_debug ("CcHttpServer: Finalizing");

  g_clear_pointer (&self->remote_address, g_free);
  g_clear_pointer (&self->context, g_main_context_unref);

  G_OBJECT_CLASS (cc_http_server_parent_class)->finalize (object);
}

gboolean
cc_http_server_lookup_encoders (CcHttpServer *self,
                                GStrv        *missing_video,
                                GStrv        *missing_audio,
                                GStrv        *missing_muxer)
{
  if (!cc_media_factory_lookup_encoders (CC_MEDIA_FACTORY (self),
                                         PROFILE_LAST,
                                         missing_video,
                                         missing_audio,
                                         missing_muxer))
    return FALSE;

  /* Casting the screen needs video: an audio-only fallback means a missing
   * video encoder, not a working profile. */
  if (cc_media_factory_profiles[CC_MEDIA_FACTORY (self)->factory_profile].video_encoder == ELEMENT_VIDEO_NONE)
    {
      const gchar *missing[] = { "x264enc", NULL };

      g_strfreev (*missing_video);
      *missing_video = g_strdupv ((gchar **) missing);
      return FALSE;
    }

  return TRUE;
}

static void
cc_http_server_class_init (CcHttpServerClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = cc_http_server_get_property;
  object_class->dispose = cc_http_server_dispose;
  object_class->finalize = cc_http_server_finalize;

  props[PROP_PORT] = g_param_spec_uint ("port",
                                        "Port Number",
                                        "Port number on which the HTTP server listens",
                                        0, G_MAXUINT, 0,
                                        G_PARAM_READABLE);

  g_object_class_install_properties (object_class, NR_PROPS, props);

  signals[SIGNAL_STREAM_STARTED] =
    g_signal_new ("stream-started", CC_TYPE_HTTP_SERVER, G_SIGNAL_RUN_LAST,
                  0,
                  NULL, NULL, NULL,
                  G_TYPE_NONE, 0);
}

static void
cc_http_server_init (CcHttpServer *self)
{
}
