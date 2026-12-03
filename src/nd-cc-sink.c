/* nd-cc-sink.c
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

#include "cc/cc-ctrl.h"
#include "cc/cc-common.h"
#include "cc/cc-http-server.h"
#include "cc/cc-mirror-factory.h"
#include "cc/cc-webrtc.h"
#include "gnome-network-displays-config.h"
#include "nd-cc-sink.h"
#include "nd-enum-types.h"
#include "nd-media-encoders.h"
#include "nd-uri-helpers.h"

struct _NdCCSink
{
  GObject     parent_instance;

  NdSinkState state;


  GtkStringList *missing_video_codec;
  GtkStringList *missing_audio_codec;
  GtkStringList *missing_muxer_codec;
  char          *missing_firewall_zone;

  gchar         *uuid;
  gchar         *ip;
  gchar         *name;
  gchar         *display_name;
  gchar         *device_id;   /* Chromecast mDNS TXT 'id' — a stable identity, or NULL */
  gint           interface;

  GSocketClient *client;

  CcCtrl         ctrl;

  /* What this receiver turns out to be able to do with its volume. Only known
  * once it has told us (the first RECEIVER_STATUS), and back to NONE when the
  * cast channel goes away — which is what hands the gain back to PipeWire. */
  NdSinkVolumeCaps volume_caps;
  CcHttpServer    *http_server;
  /* Cast mirroring: the encoded-RTP media sender, started once the OFFER/ANSWER
  * negotiation succeeds. NULL on the media-receiver path. The path is chosen at
  * runtime (AUTO default; GND_CC_MIRRORING forces on/off — see cc-webrtc.h). */
  CcMirrorFactory *mirror_factory;

  /* Resolution requested before the server exists (0 = automatic) */
  guint   requested_width;
  guint   requested_height;
  gdouble requested_framerate;
};

enum {
  PROP_CLIENT = 1,
  PROP_NAME,
  PROP_IP,
  PROP_DISPLAY_NAME,
  PROP_INTERFACE,

  PROP_UUID,
  PROP_MATCHES,
  PROP_PRIORITY,
  PROP_STATE,
  PROP_PROTOCOL,
  PROP_MISSING_VIDEO_CODEC,
  PROP_MISSING_AUDIO_CODEC,
  PROP_MISSING_MUXER_CODEC,
  PROP_MISSING_FIREWALL_ZONE,

  PROP_LAST = PROP_UUID,
};

const static NdSinkProtocol protocol = ND_SINK_PROTOCOL_CC;

/* interface related functions */
static void nd_cc_sink_sink_iface_init (NdSinkIface *iface);
static NdSink * nd_cc_sink_sink_start_stream (NdSink *sink);
static void nd_cc_sink_sink_stop_stream (NdSink *sink);
static gchar * nd_cc_sink_sink_to_uri (NdSink *sink);

static void nd_cc_sink_sink_stop_stream_int (NdCCSink *self);

static gboolean nd_cc_sink_mirror_encoders_present_cb (gpointer userdata);
static void nd_cc_sink_volume_changed_cb (gpointer userdata,
                                          gdouble  level,
                                          gboolean muted);
static void nd_cc_sink_volume_caps_changed_cb (gpointer userdata,
                                               guint    caps);
static gboolean nd_cc_sink_set_volume (NdSink  *sink,
                                       gdouble  level,
                                       gboolean muted);
static NdSinkVolumeCaps nd_cc_sink_get_volume_caps (NdSink *sink);
static gboolean nd_cc_sink_build_media_path_cb (gpointer userdata,
                                                gboolean use_mirroring,
                                                GError **error);

G_DEFINE_TYPE_EXTENDED (NdCCSink, nd_cc_sink, G_TYPE_OBJECT, 0,
                        G_IMPLEMENT_INTERFACE (ND_TYPE_SINK,
                                               nd_cc_sink_sink_iface_init);
                       )

static GParamSpec * props[PROP_LAST] = { NULL, };

static void
nd_cc_sink_get_property (GObject    * object,
                         guint        prop_id,
                         GValue     * value,
                         GParamSpec * pspec)
{
  NdCCSink *self = ND_CC_SINK (object);

  switch (prop_id)
    {
    case PROP_CLIENT:
      g_value_set_object (value, self->client);
      break;

    case PROP_NAME:
      g_value_set_string (value, self->name);
      break;

    case PROP_IP:
      g_value_set_string (value, self->ip);
      break;

    case PROP_UUID:
      g_value_set_string (value, self->uuid);
      break;

    case PROP_DISPLAY_NAME:
      g_value_set_string (value, self->display_name);
      break;

    case PROP_INTERFACE:
      g_value_set_int (value, self->interface);
      break;

    case PROP_MATCHES:
      {
        g_autoptr(GPtrArray) res = NULL;
        res = g_ptr_array_new_with_free_func (g_free);

        /* Stable device id first (so a recycled IP does not masquerade as the
         * same Chromecast); the IP follows for cross-protocol de-duplication. */
        if (self->device_id)
          g_ptr_array_add (res, g_strdup (self->device_id));
        if (self->ip)
          {
            g_debug ("NdCCSink: Adding IP %s to match list", self->ip);
            g_ptr_array_add (res, g_strdup (self->ip));
          }

        g_value_take_boxed (value, g_steal_pointer (&res));
        break;
      }

    case PROP_PRIORITY:
      g_value_set_int (value, 100);
      break;

    case PROP_STATE:
      g_value_set_enum (value, self->state);
      break;

    case PROP_PROTOCOL:
      g_value_set_enum (value, protocol);
      break;

    case PROP_MISSING_VIDEO_CODEC:
      g_value_set_object (value, self->missing_video_codec);
      break;

    case PROP_MISSING_MUXER_CODEC:
      g_value_set_object (value, self->missing_muxer_codec);
      break;

    case PROP_MISSING_AUDIO_CODEC:
      g_value_set_object (value, self->missing_audio_codec);
      break;

    case PROP_MISSING_FIREWALL_ZONE:
      g_value_set_string (value, self->missing_firewall_zone);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
nd_cc_sink_set_property (GObject      *object,
                         guint         prop_id,
                         const GValue *value,
                         GParamSpec   *pspec)
{
  NdCCSink *self = ND_CC_SINK (object);

  switch (prop_id)
    {
    case PROP_CLIENT:
      /* Construct only */
      self->client = g_value_dup_object (value);
      break;

    case PROP_NAME:
      self->name = g_value_dup_string (value);
      break;

    case PROP_IP:
      g_assert (self->ip == NULL);
      self->ip = g_value_dup_string (value);
      break;

    case PROP_DISPLAY_NAME:
      g_assert (self->display_name == NULL);
      self->display_name = g_value_dup_string (value);
      break;

    case PROP_INTERFACE:
      self->interface = g_value_get_int (value);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

void
nd_cc_sink_finalize (GObject *object)
{
  NdCCSink *self = ND_CC_SINK (object);

  g_debug ("NdCCSink: Finalizing");

  nd_cc_sink_sink_stop_stream_int (self);

  g_clear_object (&self->missing_video_codec);
  g_clear_object (&self->missing_audio_codec);
  g_clear_object (&self->missing_muxer_codec);
  g_clear_pointer (&self->missing_firewall_zone, g_free);

  g_clear_pointer (&self->uuid, g_free);
  g_clear_pointer (&self->ip, g_free);
  g_clear_pointer (&self->name, g_free);
  g_clear_pointer (&self->display_name, g_free);
  g_clear_pointer (&self->device_id, g_free);

  g_clear_object (&self->client);

  G_OBJECT_CLASS (nd_cc_sink_parent_class)->finalize (object);
}

static void
stream_started_callback (gpointer userdata)
{
  NdCCSink *self = (NdCCSink *) userdata;

  self->state = ND_SINK_STATE_STREAMING;
  g_object_notify (G_OBJECT (self), "state");
}

static void
end_stream_callback (gpointer userdata, GError *error)
{
  NdCCSink *self = ND_CC_SINK (userdata);

  /* A NULL error is a normal stop (e.g. the user ended the stream): tear down
   * to DISCONNECTED as before. */
  if (error == NULL)
    {
      nd_cc_sink_sink_stop_stream (ND_SINK (self));
      return;
    }

  /* Anything else is a failure after the path was already decided (OFFER/ANSWER
   * failure, a receiver CLOSE mid-mirroring, a pipeline/UDP fault): surface it
   * as ERROR so nd-window show_stream_error and the daemon's state mirror report
   * it, rather than a silent disconnect. */
  g_debug ("NdCCSink: Error received: %s", error->message);

  nd_cc_sink_sink_stop_stream_int (self);

  self->state = ND_SINK_STATE_ERROR;
  g_object_notify (G_OBJECT (self), "state");
}

/* The controller's end_stream hands over its error; end_stream_callback also
 * serves the factories' "end-stream" signal, whose emitter keeps it. */
static void
ctrl_end_stream_callback (gpointer userdata, GError *error)
{
  end_stream_callback (userdata, error);
  g_clear_error (&error);
}

static void
nd_cc_sink_sink_stop_stream_int (NdCCSink *self)
{
  cc_ctrl_finish (&self->ctrl);

  /* The controller only borrows the server. */
  self->ctrl.http_server = NULL;
  g_clear_object (&self->http_server);

  /* cc_ctrl_finish already stopped it (pipelines to NULL, UDP socket closed)
   * and cleared the ctrl's borrowed pointer; drop the owning ref. */
  self->ctrl.mirror_factory = NULL;
  g_clear_object (&self->mirror_factory);
}

static void
nd_cc_sink_sink_stop_stream (NdSink *sink)
{
  NdCCSink *self = ND_CC_SINK (sink);

  if (self->state == ND_SINK_STATE_DISCONNECTED)
    return;

  nd_cc_sink_sink_stop_stream_int (self);

  self->state = ND_SINK_STATE_DISCONNECTED;
  g_object_notify (G_OBJECT (self), "state");
}

static void
nd_cc_sink_class_init (NdCCSinkClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = nd_cc_sink_get_property;
  object_class->set_property = nd_cc_sink_set_property;
  object_class->finalize = nd_cc_sink_finalize;

  props[PROP_CLIENT] =
    g_param_spec_object ("client", "Communication Client",
                         "Unused client",
                         G_TYPE_SOCKET_CLIENT,
                         G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

  props[PROP_NAME] =
    g_param_spec_string ("name", "Sink Name",
                         "The sink name found by the Avahi Client.",
                         NULL,
                         G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

  props[PROP_IP] =
    g_param_spec_string ("ip", "Sink IP Address",
                         "The IP address the sink was found on.",
                         NULL,
                         G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

  props[PROP_DISPLAY_NAME] =
    g_param_spec_string ("display-name", "Sink Display Name",
                         "The human-readable display name of the sink",
                         NULL,
                         G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

  props[PROP_INTERFACE] =
    g_param_spec_int ("interface", "Network Interface",
                      "The network interface Avahi discovered this entry on",
                      0, G_MAXINT, 0,
                      G_PARAM_READWRITE);

  g_object_class_install_properties (object_class, PROP_LAST, props);

  g_object_class_override_property (object_class, PROP_UUID, "uuid");
  g_object_class_override_property (object_class, PROP_MATCHES, "matches");
  g_object_class_override_property (object_class, PROP_PRIORITY, "priority");
  g_object_class_override_property (object_class, PROP_STATE, "state");
  g_object_class_override_property (object_class, PROP_PROTOCOL, "protocol");
  g_object_class_override_property (object_class, PROP_MISSING_VIDEO_CODEC, "missing-video-codec");
  g_object_class_override_property (object_class, PROP_MISSING_AUDIO_CODEC, "missing-audio-codec");
  g_object_class_override_property (object_class, PROP_MISSING_MUXER_CODEC, "missing-muxer-codec");
  g_object_class_override_property (object_class, PROP_MISSING_FIREWALL_ZONE, "missing-firewall-zone");
}

static void
nd_cc_sink_init (NdCCSink *self)
{
  CcCtrlClosure *closure;

  self->uuid = g_uuid_string_random ();
  self->state = ND_SINK_STATE_DISCONNECTED;
  self->interface = 0;
  self->ctrl.state = CC_CTRL_STATE_DISCONNECTED;
  self->ctrl.comm.owner = G_OBJECT (self);

  closure = (CcCtrlClosure *) g_malloc (sizeof (CcCtrlClosure));
  closure->userdata = self;
  closure->end_stream = ctrl_end_stream_callback;
  closure->mirror_encoders_present = nd_cc_sink_mirror_encoders_present_cb;
  closure->build_media_path = nd_cc_sink_build_media_path_cb;
  closure->volume_changed = nd_cc_sink_volume_changed_cb;
  closure->volume_caps_changed = nd_cc_sink_volume_caps_changed_cb;
  self->ctrl.closure = closure;

  srand (time (NULL));
}

static gchar *
nd_cc_sink_sink_to_uri (NdSink *sink)
{
  NdCCSink *self = ND_CC_SINK (sink);

  g_autoptr(GHashTable) params = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, g_free);

  /* protocol */
  g_hash_table_insert (params, "protocol", g_strdup_printf ("%d", protocol));

  /* remote name */
  g_hash_table_insert (params, "name", g_strdup (self->name));

  /* remote address */
  g_hash_table_insert (params, "ip", g_strdup (self->ip));

  /* The stream process rebuilds the sink from this URI and names the desktop
   * audio capture device after it, so carry the human-readable name across. */
  if (self->display_name)
    g_hash_table_insert (params, "display_name", g_strdup (self->display_name));

  return nd_uri_helpers_generate_uri (params);
}

/******************************************************************
* NdSink interface implementation
******************************************************************/

static gboolean
nd_cc_sink_set_resolution (NdSink *sink,
                           guint   width,
                           guint   height,
                           gdouble framerate)
{
  NdCCSink *self = ND_CC_SINK (sink);

  g_debug ("NdCCSink: Applying output resolution %ux%u@%.2f",
           width, height, framerate);

  /* Remember the request for whichever media factory is built later; the path
   * (Cast Streaming mirror vs HTTP media receiver) is a runtime choice. */
  self->requested_width = width;
  self->requested_height = height;
  self->requested_framerate = framerate;

  /* Cast Streaming mirror path: forward to the mirror factory (stored for its
   * next build; a running session keeps its negotiated size). */
  if (self->mirror_factory != NULL)
    return cc_mirror_factory_set_resolution (self->mirror_factory,
                                             width, height, framerate);

  if (self->http_server != NULL)
    return cc_media_factory_set_resolution (CC_MEDIA_FACTORY (self->http_server),
                                            width, height, framerate);

  /* Neither factory exists yet: the stored request is applied when one is built. */
  g_debug ("NdCCSink: No media factory yet; storing requested resolution");
  return TRUE;
}

/* ---- volume ----
 *
 * The receiver's volume changed at the receiver (someone used its remote).
 * Re-emit on the NdSink interface; the stream wires that to the PipeWire sink,
 * which moves GNOME's slider. */
static void
nd_cc_sink_volume_changed_cb (gpointer userdata,
                              gdouble  level,
                              gboolean muted)
{
  NdCCSink *self = ND_CC_SINK (userdata);

  g_signal_emit_by_name (self, "volume-changed", level, muted);
}

static void
nd_cc_sink_volume_caps_changed_cb (gpointer userdata,
                                   guint    caps)
{
  NdCCSink *self = ND_CC_SINK (userdata);

  /* CcCtrl deliberately speaks raw bits (it must not depend on nd-sink.h); the
   * values are the NdSinkVolumeCaps ones. */
  self->volume_caps = (NdSinkVolumeCaps) caps;

  g_debug ("NdCCSink: volume caps now 0x%x", caps);
  g_signal_emit_by_name (self, "volume-caps-changed", caps);
}

static gboolean
nd_cc_sink_set_volume (NdSink  *sink,
                       gdouble  level,
                       gboolean muted)
{
  NdCCSink *self = ND_CC_SINK (sink);

  return cc_ctrl_set_volume (&self->ctrl, level, muted);
}

static NdSinkVolumeCaps
nd_cc_sink_get_volume_caps (NdSink *sink)
{
  NdCCSink *self = ND_CC_SINK (sink);

  return self->volume_caps;
}

static void
nd_cc_sink_sink_iface_init (NdSinkIface *iface)
{
  iface->start_stream = nd_cc_sink_sink_start_stream;
  iface->stop_stream = nd_cc_sink_sink_stop_stream;
  iface->to_uri = nd_cc_sink_sink_to_uri;
  iface->set_resolution = nd_cc_sink_set_resolution;
  iface->set_volume = nd_cc_sink_set_volume;
  iface->get_volume_caps = nd_cc_sink_get_volume_caps;
}

static GstElement *
server_create_source_cb (NdCCSink *self, CcHttpServer *server)
{
  GstElement *res;

  g_signal_emit_by_name (self, "create-source", &res);
  g_debug ("NdCCSink: Create source signal emitted");

  return res;
}

static GstElement *
server_create_audio_source_cb (NdCCSink *self, CcHttpServer *server)
{
  GstElement *res;

  g_signal_emit_by_name (self, "create-audio-source", &res);
  g_debug ("NdCCSink: Create audio source signal emitted");

  return res;
}

/* Cast mirroring: relay the mirror factory's source requests to the same
 * NdSink-level signals the default path uses, so the app/daemon feed the
 * identical screencast and audio source bins. */
static GstElement *
mirror_create_source_cb (NdCCSink *self, CcMirrorFactory *factory)
{
  GstElement *res;

  g_signal_emit_by_name (self, "create-source", &res);
  g_debug ("NdCCSink: Create source signal emitted (mirroring)");

  return res;
}

static GstElement *
mirror_create_audio_source_cb (NdCCSink *self, CcMirrorFactory *factory)
{
  GstElement *res;

  g_signal_emit_by_name (self, "create-audio-source", &res);
  g_debug ("NdCCSink: Create audio source signal emitted (mirroring)");

  return res;
}

/* Move the sink to ERROR with @list as the sole missing video codec, so the UI
 * reports which codec is missing. Used by the deferred path builders below. */
static void
nd_cc_sink_fail_missing_video_codec (NdCCSink          *self,
                                     const char *const *missing)
{
  g_clear_object (&self->missing_video_codec);
  self->missing_video_codec = gtk_string_list_new (missing);
  g_object_notify (G_OBJECT (self), "missing-video-codec");

  self->state = ND_SINK_STATE_ERROR;
  g_object_notify (G_OBJECT (self), "state");
}

/* Build + wire the HTTP-muxed media receiver factory (the default path). This
 * is the exact factory/resolution/encoder-lookup/create-source wiring the sink
 * used before the path became a runtime choice; it is just deferred until the
 * pre-flight has chosen this path. On a missing essential codec it populates the
 * missing-codec lists, moves to ERROR and returns FALSE. */
static gboolean
nd_cc_sink_build_media_receiver_path (NdCCSink *self, GError **error)
{
  gboolean have_cc_codecs;

  g_auto(GStrv) missing_video = NULL;
  g_auto(GStrv) missing_audio = NULL;
  g_auto(GStrv) missing_muxer = NULL;

  g_assert (self->http_server == NULL);
  self->http_server = cc_http_server_new (self->ip);

  if (self->requested_width > 0 && self->requested_height > 0)
    cc_media_factory_set_resolution (CC_MEDIA_FACTORY (self->http_server),
                                     self->requested_width,
                                     self->requested_height,
                                     self->requested_framerate);

  have_cc_codecs = cc_http_server_lookup_encoders (self->http_server,
                                                   &missing_video,
                                                   &missing_audio,
                                                   &missing_muxer);

  g_clear_object (&self->missing_video_codec);
  g_clear_object (&self->missing_audio_codec);
  g_clear_object (&self->missing_muxer_codec);

  self->missing_video_codec = gtk_string_list_new ((const char *const *) missing_video);
  self->missing_audio_codec = gtk_string_list_new ((const char *const *) missing_audio);
  self->missing_muxer_codec = gtk_string_list_new ((const char *const *) missing_muxer);

  g_object_notify (G_OBJECT (self), "missing-video-codec");
  g_object_notify (G_OBJECT (self), "missing-audio-codec");
  g_object_notify (G_OBJECT (self), "missing-muxer-codec");

  if (!have_cc_codecs)
    {
      g_warning ("NdCCSink: Essential codecs are missing!");
      self->state = ND_SINK_STATE_ERROR;
      g_object_notify (G_OBJECT (self), "state");
      g_set_error (error, CC_ERROR, CC_ERROR_GST_PIPELINE_CREATION_FAILED,
                   "Essential media-receiver codecs are missing");
      /* leave no half-built factory dangling on the failed sink */
      self->ctrl.http_server = NULL;
      g_clear_object (&self->http_server);
      g_clear_object (&self->mirror_factory);
      return FALSE;
    }

  /* copy the pointer to ctrl */
  self->ctrl.http_server = self->http_server;

  g_signal_connect_object (self->http_server,
                           "create-source",
                           (GCallback) server_create_source_cb,
                           self,
                           G_CONNECT_SWAPPED);

  g_signal_connect_object (self->http_server,
                           "create-audio-source",
                           (GCallback) server_create_audio_source_cb,
                           self,
                           G_CONNECT_SWAPPED);

  g_signal_connect_object (self->http_server,
                           "stream-started",
                           (GCallback) stream_started_callback,
                           self,
                           G_CONNECT_SWAPPED);

  g_signal_connect_object (self->http_server,
                           "end-stream",
                           (GCallback) end_stream_callback,
                           self,
                           G_CONNECT_SWAPPED);

  return TRUE;
}

/* Build + wire the Cast Streaming mirror factory. vp8enc is hard-required (Cast
 * Streaming video is VP8); opusenc is best-effort — without it the mirror is
 * video-only. On a missing vp8enc it populates the missing-video-codec list,
 * moves to ERROR and returns FALSE. The HTTP media receiver is never created on
 * this path, so it does not need the muxer/legacy encoders. */
static gboolean
nd_cc_sink_build_mirror_path (NdCCSink *self, GError **error)
{
  g_assert (self->mirror_factory == NULL);

  if (!nd_media_element_present ("vp8enc"))
    {
      const char *missing[] = { "vp8enc", NULL };

      g_warning ("NdCCSink: vp8enc is missing; cannot start Cast mirroring");
      nd_cc_sink_fail_missing_video_codec (self, (const char *const *) missing);
      g_set_error (error, CC_ERROR, CC_ERROR_GST_PIPELINE_CREATION_FAILED,
                   "vp8enc is missing; cannot start Cast mirroring");
      /* leave no half-built factory dangling on the failed sink */
      self->ctrl.http_server = NULL;
      g_clear_object (&self->http_server);
      g_clear_object (&self->mirror_factory);
      return FALSE;
    }

  /* Clear any stale missing-codec state from a previous (media-receiver) build
   * so no video/audio/muxer entries linger in the error UI. The mirror path has
   * no muxer and only optional audio, so all three are reset to empty. */
  g_clear_object (&self->missing_video_codec);
  self->missing_video_codec = gtk_string_list_new (NULL);
  g_object_notify (G_OBJECT (self), "missing-video-codec");

  g_clear_object (&self->missing_audio_codec);
  self->missing_audio_codec = gtk_string_list_new (NULL);
  g_object_notify (G_OBJECT (self), "missing-audio-codec");

  g_clear_object (&self->missing_muxer_codec);
  self->missing_muxer_codec = gtk_string_list_new (NULL);
  g_object_notify (G_OBJECT (self), "missing-muxer-codec");

  self->mirror_factory = cc_mirror_factory_new ();
  self->ctrl.mirror_factory = self->mirror_factory;

  /* Apply any resolution requested before the path was chosen; 0 stays
   * automatic (the display-derived default picked once the ANSWER lands). */
  if (self->requested_width > 0 && self->requested_height > 0)
    cc_mirror_factory_set_resolution (self->mirror_factory,
                                      self->requested_width,
                                      self->requested_height,
                                      self->requested_framerate);

  if (!nd_media_element_present ("opusenc"))
    {
      g_warning ("NdCCSink: opusenc is missing; Cast mirroring will be video-only");
      cc_mirror_factory_set_audio_enabled (self->mirror_factory, FALSE);
    }

  g_signal_connect_object (self->mirror_factory,
                           "create-source",
                           (GCallback) mirror_create_source_cb,
                           self,
                           G_CONNECT_SWAPPED);

  g_signal_connect_object (self->mirror_factory,
                           "create-audio-source",
                           (GCallback) mirror_create_audio_source_cb,
                           self,
                           G_CONNECT_SWAPPED);

  g_signal_connect_object (self->mirror_factory,
                           "stream-started",
                           (GCallback) stream_started_callback,
                           self,
                           G_CONNECT_SWAPPED);

  g_signal_connect_object (self->mirror_factory,
                           "end-stream",
                           (GCallback) end_stream_callback,
                           self,
                           G_CONNECT_SWAPPED);

  return TRUE;
}

/* cc-ctrl pre-flight input (AUTO): do we have the local encoders the Cast
* Streaming mirror path needs? vp8enc is required; opusenc is optional. */
static gboolean
nd_cc_sink_mirror_encoders_present_cb (gpointer userdata)
{
  return nd_media_element_present ("vp8enc");
}

/* cc-ctrl asks the sink to build the pipeline for the path it selected. */
static gboolean
nd_cc_sink_build_media_path_cb (gpointer userdata,
                                gboolean use_mirroring,
                                GError **error)
{
  NdCCSink *self = ND_CC_SINK (userdata);

  if (use_mirroring)
    return nd_cc_sink_build_mirror_path (self, error);

  return nd_cc_sink_build_media_receiver_path (self, error);
}

static NdSink *
nd_cc_sink_sink_start_stream (NdSink *sink)
{
  NdCCSink *self = ND_CC_SINK (sink);

  g_return_val_if_fail (self->state == ND_SINK_STATE_DISCONNECTED, NULL);

  g_assert (self->http_server == NULL);
  g_assert (self->mirror_factory == NULL);

  /* The media pipeline is built later, once the connection's pre-flight has
   * chosen the path (Cast Streaming mirroring vs the HTTP-muxed media
   * receiver): cc-ctrl calls back into nd_cc_sink_build_media_path_cb. Any
   * resolution requested before then stays in self->requested_* and is applied
   * when the (media receiver) factory is built. */

  self->state = ND_SINK_STATE_WAIT_SOCKET;
  g_object_notify (G_OBJECT (self), "state");

  /* The controller owns the cancellable; cc_ctrl_finish drops it. */
  self->ctrl.cancellable = g_cancellable_new ();
  self->ctrl.comm.cancellable = self->ctrl.cancellable;

  g_debug ("NdCCSink: Attempting connection to Chromecast %s at IP %s", self->name, self->ip);
  if (!cc_ctrl_connection_init (&self->ctrl, self->ip))
    {
      g_warning ("NdCCSink: Failed to init cc-ctrl");
      goto error;
    }

  return g_object_ref (sink);

error:
  g_warning ("NdCCSink: Error starting screencast!");
  self->state = ND_SINK_STATE_ERROR;
  g_object_notify (G_OBJECT (self), "state");

  return g_object_ref (sink);
}

/******************************************************************
* NdCCSink public functions
******************************************************************/

/* XXX: no use for client */
NdCCSink *
nd_cc_sink_new (GSocketClient *client,
                gchar         *name,
                gchar         *ip,
                gchar         *display_name,
                gint           interface,
                const gchar   *device_id)
{
  NdCCSink *sink = g_object_new (ND_TYPE_CC_SINK,
                                 "client", client,
                                 "name", name,
                                 "ip", ip,
                                 "display-name", display_name,
                                 "interface", interface,
                                 NULL);

  sink->device_id = (device_id && *device_id) ? g_strdup (device_id) : NULL;
  return sink;
}

/**
 * nd_cc_sink_from_uri
 * @uri: a URI string
 *
 * Construct a #NdCCSink using the information encoded in the URI string
 *
 * Returns: The newly constructed #NdCCSink or #NULL if failed
 */
NdCCSink *
nd_cc_sink_from_uri (gchar *uri)
{
  g_autoptr(GHashTable) params = nd_uri_helpers_parse_uri (uri);
  const gchar *protocol_in_uri_str = g_hash_table_lookup (params, "protocol");
  NdSinkProtocol protocol_in_uri;
  GSocketClient *client;
  gchar *name, *ip;

  /* protocol */
  if (!protocol_in_uri_str)
    {
      g_warning ("NdCCSink: URI %s has no protocol", uri);
      return NULL;
    }
  protocol_in_uri = g_ascii_strtoll (protocol_in_uri_str, NULL, 10);
  if (protocol != protocol_in_uri)
    {
      g_warning ("NdCCSink: Attempted to create sink whose protocol (%s) doesn't match the URI (%s)",
                 g_enum_to_string (ND_TYPE_SINK_PROTOCOL, protocol),
                 g_enum_to_string (ND_TYPE_SINK_PROTOCOL, protocol_in_uri));
      return NULL;
    }

  /* Look everything up before creating the client, so no error path leaks it. */
  name = g_hash_table_lookup (params, "name");
  if (!name)
    {
      g_warning ("NdCCSink: Failed to find remote name in the URI %s", uri);
      return NULL;
    }

  ip = g_hash_table_lookup (params, "ip");
  if (!ip)
    {
      g_warning ("NdCCSink: Failed to find remote IP address in the URI %s", uri);
      return NULL;
    }

  client = g_socket_client_new ();
  if (!client)
    {
      g_warning ("NdCCSink: Failed to instantiate GSocketClient");
      return NULL;
    }

  /* Fall back to the mDNS instance name so a URI written before display_name was
   * carried still yields a usable name rather than NULL. */
  gchar *display_name = g_hash_table_lookup (params, "display_name");

  return nd_cc_sink_new (client, name, ip, display_name ? display_name : name, 0, NULL);
}
