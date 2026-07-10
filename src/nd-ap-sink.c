/* nd-ap-sink.c
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* NdApSink: streams the local desktop to an AirPlay 2 (screen mirroring)
 * receiver. Structurally modelled on NdCCSink (the other mDNS-discovered
 * network video sink). start_stream drives an ApSession (RTSP control,
 * HomeKit pairing, session/stream SETUP, RECORD, NTP timing, ChaCha20-Poly1305
 * mirror data channel) and feeds it H.264 access units from an
 * ApMediaFactory whose desktop source the app answers via "create-source".
 * First-time pairing raises "pin-required"; the resulting identity is stored so
 * later connections reconnect without a code. */

#include <string.h>
#include <glib/gstdio.h>
#include <libsecret/secret.h>
#include "gnome-network-displays-config.h"
#include "nd-ap-sink.h"
#include "nd-enum-types.h"
#include "nd-uri-helpers.h"
#include "ap/ap-session.h"
#include "ap/ap-media-factory.h"

struct _NdApSink
{
  GObject        parent_instance;

  NdSinkState    state;

  GCancellable  *cancellable;

  GtkStringList *missing_video_codec;
  GtkStringList *missing_audio_codec;
  GtkStringList *missing_muxer_codec;
  char          *missing_firewall_zone;

  gchar         *uuid;
  gchar         *ip;
  guint          port;
  gchar         *name;
  gchar         *display_name;
  gchar         *device_id;
  gint           interface;

  /* Resolution requested before streaming starts (0 = automatic) */
  guint           requested_width;
  guint           requested_height;
  gdouble         requested_framerate;

  ApMediaFactory *factory;
  ApSession      *session;
};

enum {
  SIGNAL_PIN_REQUIRED,
  N_SIGNALS,
};

static guint signals[N_SIGNALS] = { 0, };

enum {
  PROP_NAME = 1,
  PROP_IP,
  PROP_PORT,
  PROP_DISPLAY_NAME,
  PROP_DEVICE_ID,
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

const static NdSinkProtocol protocol = ND_SINK_PROTOCOL_AIRPLAY;

/* interface related functions */
static void nd_ap_sink_sink_iface_init (NdSinkIface *iface);
static NdSink * nd_ap_sink_sink_start_stream (NdSink *sink);
static void nd_ap_sink_sink_stop_stream (NdSink *sink);
static gchar * nd_ap_sink_sink_to_uri (NdSink *sink);

static void nd_ap_sink_sink_stop_stream_int (NdApSink *self);

G_DEFINE_TYPE_EXTENDED (NdApSink, nd_ap_sink, G_TYPE_OBJECT, 0,
                        G_IMPLEMENT_INTERFACE (ND_TYPE_SINK,
                                               nd_ap_sink_sink_iface_init);
                       )

static GParamSpec * props[PROP_LAST] = { NULL, };

static void
nd_ap_sink_get_property (GObject    * object,
                         guint        prop_id,
                         GValue     * value,
                         GParamSpec * pspec)
{
  NdApSink *self = ND_AP_SINK (object);

  switch (prop_id)
    {
    case PROP_NAME:
      g_value_set_string (value, self->name);
      break;

    case PROP_IP:
      g_value_set_string (value, self->ip);
      break;

    case PROP_PORT:
      g_value_set_uint (value, self->port);
      break;

    case PROP_UUID:
      g_value_set_string (value, self->uuid);
      break;

    case PROP_DISPLAY_NAME:
      g_value_set_string (value, self->display_name);
      break;

    case PROP_DEVICE_ID:
      g_value_set_string (value, self->device_id);
      break;

    case PROP_INTERFACE:
      g_value_set_int (value, self->interface);
      break;

    case PROP_MATCHES:
      {
        g_autoptr(GPtrArray) res = NULL;
        res = g_ptr_array_new_with_free_func (g_free);

        /* Match on the device id (stable across the _ap/_raop records) AND
         * the IP, so this sink de-duplicates against the Chromecast and Miracast
         * sinks for the same device, which match on IP. */
        if (self->device_id)
          g_ptr_array_add (res, g_strdup (self->device_id));
        if (self->ip)
          g_ptr_array_add (res, g_strdup (self->ip));

        g_value_take_boxed (value, g_steal_pointer (&res));
        break;
      }

    case PROP_PRIORITY:
      /* Priority orders a multi-protocol device's default: P2P-direct beats
       * infrastructure, then by quality of support here. 300 = WFD-P2P,
       * 200 = WFD-MICE, 150 = AirPlay protocol, 100 = Chromecast. */
      g_value_set_int (value, 150);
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
nd_ap_sink_set_property (GObject      *object,
                         guint         prop_id,
                         const GValue *value,
                         GParamSpec   *pspec)
{
  NdApSink *self = ND_AP_SINK (object);

  switch (prop_id)
    {
    case PROP_NAME:
      self->name = g_value_dup_string (value);
      break;

    case PROP_IP:
      g_assert (self->ip == NULL);
      self->ip = g_value_dup_string (value);
      break;

    case PROP_PORT:
      self->port = g_value_get_uint (value);
      break;

    case PROP_DISPLAY_NAME:
      g_assert (self->display_name == NULL);
      self->display_name = g_value_dup_string (value);
      break;

    case PROP_DEVICE_ID:
      g_assert (self->device_id == NULL);
      self->device_id = g_value_dup_string (value);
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
nd_ap_sink_finalize (GObject *object)
{
  NdApSink *self = ND_AP_SINK (object);

  g_debug ("NdApSink: Finalizing");

  nd_ap_sink_sink_stop_stream_int (self);

  g_clear_object (&self->missing_video_codec);
  g_clear_object (&self->missing_audio_codec);
  g_clear_object (&self->missing_muxer_codec);
  g_clear_pointer (&self->missing_firewall_zone, g_free);

  g_clear_pointer (&self->uuid, g_free);
  g_clear_pointer (&self->ip, g_free);
  g_clear_pointer (&self->name, g_free);
  g_clear_pointer (&self->display_name, g_free);
  g_clear_pointer (&self->device_id, g_free);

  G_OBJECT_CLASS (nd_ap_sink_parent_class)->finalize (object);
}

static void
nd_ap_sink_sink_stop_stream_int (NdApSink *self)
{
  g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);

  if (self->factory)
    {
      ap_media_factory_set_pipeline_state (self->factory, GST_STATE_NULL);
      g_clear_object (&self->factory);
    }
  g_clear_pointer (&self->session, ap_session_free);
}

static void
nd_ap_sink_sink_stop_stream (NdSink *sink)
{
  NdApSink *self = ND_AP_SINK (sink);

  if (self->state == ND_SINK_STATE_DISCONNECTED)
    return;

  nd_ap_sink_sink_stop_stream_int (self);

  self->state = ND_SINK_STATE_DISCONNECTED;
  g_object_notify (G_OBJECT (self), "state");
}

static void
nd_ap_sink_class_init (NdApSinkClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = nd_ap_sink_get_property;
  object_class->set_property = nd_ap_sink_set_property;
  object_class->finalize = nd_ap_sink_finalize;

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

  props[PROP_PORT] =
    g_param_spec_uint ("port", "Sink Port",
                       "The AirPlay control port (_airplay._tcp).",
                       0, G_MAXUINT16, 7000,
                       G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

  props[PROP_DISPLAY_NAME] =
    g_param_spec_string ("display-name", "Sink Display Name",
                         "The human-readable display name of the sink",
                         NULL,
                         G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

  props[PROP_DEVICE_ID] =
    g_param_spec_string ("device-id", "Device ID",
                         "The device public key (pk), used to de-duplicate the "
                         "_airplay and _raop records for the same device.",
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

  /* Emitted for first-time pairing when the receiver shows a code on its own
   * screen; a handler prompts the user and replies via
   * nd_ap_sink_provide_pin(). */
  signals[SIGNAL_PIN_REQUIRED] =
    g_signal_new ("pin-required",
                  ND_TYPE_AP_SINK,
                  G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL,
                  G_TYPE_NONE, 0);
}

static void
nd_ap_sink_init (NdApSink *self)
{
  self->uuid = g_uuid_string_random ();
  self->state = ND_SINK_STATE_DISCONNECTED;
  self->port = 7000;
  self->interface = 0;
}

static gchar *
nd_ap_sink_sink_to_uri (NdSink *sink)
{
  NdApSink *self = ND_AP_SINK (sink);

  g_autoptr(GHashTable) params = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, g_free);

  g_hash_table_insert (params, "protocol", g_strdup_printf ("%d", protocol));
  g_hash_table_insert (params, "name", g_strdup (self->name));
  g_hash_table_insert (params, "ip", g_strdup (self->ip));
  g_hash_table_insert (params, "port", g_strdup_printf ("%u", self->port));
  if (self->device_id)
    g_hash_table_insert (params, "device_id", g_strdup (self->device_id));

  return nd_uri_helpers_generate_uri (params);
}

/******************************************************************
* NdSink interface implementation
******************************************************************/

static gboolean
nd_ap_sink_set_resolution (NdSink *sink,
                           guint   width,
                           guint   height,
                           gdouble framerate)
{
  NdApSink *self = ND_AP_SINK (sink);

  g_debug ("NdApSink: Setting output resolution %ux%u@%.2f", width, height, framerate);

  self->requested_width = width;
  self->requested_height = height;
  self->requested_framerate = framerate;

  if (self->factory)
    ap_media_factory_set_resolution (self->factory, width, height, framerate);
  if (self->session)
    ap_session_set_resolution (self->session, (guint16) width, (guint16) height);

  return TRUE;
}

/* The stored controller identity lets us reconnect to a known receiver without
 * re-entering an on-screen code. It holds a long-term Ed25519 private key, so it
 * is kept in the Secret Service (GNOME Keyring) — the idiomatic place for a
 * secret. When no Secret Service is reachable (a headless daemon/stream binary),
 * fall back to a private file under the user config dir. Both are keyed by the
 * device's public key. */
static const SecretSchema *
ap_identity_schema (void)
{
  static const SecretSchema schema = {
    "org.gnome.NetworkDisplays.ApIdentity", SECRET_SCHEMA_NONE,
    {
      { "device", SECRET_SCHEMA_ATTRIBUTE_STRING },
      { "NULL", 0 },
    }
  };

  return &schema;
}

static const gchar *
ap_identity_key (NdApSink *self)
{
  return self->device_id ? self->device_id : self->ip;
}

/* Named by a hash of the key: the key comes from the receiver's mDNS record. */
static gchar *
ap_identity_path (NdApSink *self)
{
  const gchar *key = ap_identity_key (self);
  g_autofree gchar *hash = g_compute_checksum_for_string (G_CHECKSUM_SHA256,
                                                          key ? key : "unknown", -1);
  g_autofree gchar *file = g_strconcat (hash, ".identity", NULL);

  return g_build_filename (g_get_user_config_dir (), "gnome-network-displays",
                           "ap", file, NULL);
}

/* Restore @id from @len stored bytes; FALSE unless they hold a whole, valid
 * identity whose pairing id is a terminated string. */
static gboolean
identity_from_bytes (ApPairIdentity *id, const void *bytes, gsize len)
{
  if (len != sizeof (*id))
    return FALSE;

  memcpy (id, bytes, sizeof (*id));
  if (!id->valid || !memchr (id->device_id, '\0', sizeof (id->device_id)))
    {
      explicit_bzero (id, sizeof (*id));
      return FALSE;
    }
  return TRUE;
}

static gboolean
load_identity_file (NdApSink *self, ApPairIdentity *id)
{
  g_autofree gchar *path = ap_identity_path (self);
  g_autofree gchar *buf = NULL;
  gboolean ok;
  gsize len = 0;

  if (!g_file_get_contents (path, &buf, &len, NULL))
    return FALSE;

  ok = identity_from_bytes (id, buf, len);
  explicit_bzero (buf, len);
  return ok;
}

static void
save_identity_file (NdApSink *self, const ApPairIdentity *id)
{
  g_autofree gchar *path = ap_identity_path (self);
  g_autofree gchar *dir = g_path_get_dirname (path);

  g_mkdir_with_parents (dir, 0700);
  /* The identity holds a long-term private key: create the file 0600 so it is
   * never group/world-readable, independent of umask. */
  if (g_file_set_contents_full (path, (const char *) id, sizeof (*id),
                                G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL))
    g_debug ("NdApSink: saved pairing identity to %s", path);
  else
    g_warning ("NdApSink: could not save pairing identity to %s", path);
}

static gboolean
load_identity (NdApSink *self, ApPairIdentity *id)
{
  const gchar *key = ap_identity_key (self);

  g_autoptr(GError) error = NULL;
  gchar *secret;

  if (key &&
      (secret = secret_password_lookup_sync (ap_identity_schema (), NULL, &error,
                                             "device", key, NULL)) != NULL)
    {
      gsize raw_len = 0;
      guchar *raw = g_base64_decode (secret, &raw_len);
      gboolean ok = FALSE;

      ok = identity_from_bytes (id, raw, raw_len);
      if (raw)
        {
          explicit_bzero (raw, raw_len);
          g_free (raw);
        }
      secret_password_free (secret);
      if (ok)
        return TRUE;
    }
  if (error)
    g_debug ("NdApSink: keyring lookup unavailable (%s); trying file", error->message);

  return load_identity_file (self, id);
}

static void
save_identity (NdApSink *self, const ApPairIdentity *id)
{
  const gchar *key = ap_identity_key (self);
  g_autofree gchar *b64 = g_base64_encode ((const guchar *) id, sizeof (*id));

  g_autoptr(GError) error = NULL;

  if (key &&
      secret_password_store_sync (ap_identity_schema (), SECRET_COLLECTION_DEFAULT,
                                  "GNOME Network Displays AirPlay identity", b64,
                                  NULL, &error, "device", key, NULL))
    {
      g_debug ("NdApSink: stored pairing identity in the keyring");
      return;
    }
  if (error)
    g_debug ("NdApSink: keyring store unavailable (%s); using file fallback", error->message);

  save_identity_file (self, id);
}

/* The media factory needs a desktop video source: relay its request up to the
 * sink's own "create-source", which the app answers (XDG screencast portal). */
static GstElement *
factory_create_source_cb (NdApSink *self, ApMediaFactory *factory)
{
  GstElement *res = NULL;

  g_signal_emit_by_name (self, "create-source", &res);
  return res;
}

/* One encoded H.264 access unit from the factory: hand it to the session, which
 * stamps and encrypts it onto the mirror data channel. */
static void
factory_new_frame_cb (ApMediaFactory *factory, GstSample *sample, NdApSink *self)
{
  GstBuffer *buf = sample ? gst_sample_get_buffer (sample) : NULL;
  GstMapInfo map;

  if (!self->session || !buf)
    return;
  if (gst_buffer_map (buf, &map, GST_MAP_READ))
    {
      ap_session_push_au (self->session, map.data, map.size);
      gst_buffer_unmap (buf, &map);
    }
}

/* The encode pipeline reported EOS or a fault via the factory's "end-stream":
 * the mirror is over, so drive the sink out of STREAMING rather than leaving the
 * UI pointed at a dead pipeline. A NULL error is a normal stop (-> DISCONNECTED);
 * anything else surfaces as ERROR so nd-window and the daemon report the fault. */
static void
factory_end_stream_cb (ApMediaFactory *factory, GError *error, NdApSink *self)
{
  if (error == NULL)
    {
      nd_ap_sink_sink_stop_stream (ND_SINK (self));
      return;
    }

  g_debug ("NdApSink: encode pipeline ended: %s", error->message);

  nd_ap_sink_sink_stop_stream_int (self);

  self->state = ND_SINK_STATE_ERROR;
  g_object_notify (G_OBJECT (self), "state");
}

/* The factory needs a desktop audio source: relay to the sink's own
 * "create-audio-source", which the app/stream answers (PulseAudio monitor). */
static GstElement *
factory_create_audio_source_cb (NdApSink *self, ApMediaFactory *factory)
{
  GstElement *res = NULL;

  g_signal_emit_by_name (self, "create-audio-source", &res);
  return res;
}

/* One realtime audio frame (44100/S16LE/stereo PCM) from the factory. The
 * session repacketizes it onto the type-96 RTP audio channel; it is a no-op
 * until that stream has been negotiated in SETUP. */
static void
factory_new_audio_frame_cb (ApMediaFactory *factory, GstSample *sample, NdApSink *self)
{
  GstBuffer *buf = sample ? gst_sample_get_buffer (sample) : NULL;
  GstMapInfo map;

  if (!self->session || !buf)
    return;
  if (gst_buffer_map (buf, &map, GST_MAP_READ))
    {
      ap_session_push_audio (self->session, map.data, map.size);
      gst_buffer_unmap (buf, &map);
    }
}

static void
ap_session_keyframe_cb (gpointer user_data)
{
  NdApSink *self = user_data;

  if (self->factory)
    ap_media_factory_force_key_unit (self->factory);
}

static void session_error_cb (gpointer     user_data,
                              const gchar *message);

static void
session_ready_cb (gpointer user_data)
{
  NdApSink *self = user_data;

  /* Start encoding now, not in start_stream: the media factory emits
   * "create-source" while building its pipeline, and the app only connects that
   * signal after start_stream returns. Building it here (after pairing/SETUP)
   * guarantees the desktop source is available. */
  if (!ap_media_factory_create_pipeline (self->factory) ||
      !ap_media_factory_set_pipeline_state (self->factory, GST_STATE_PLAYING))
    {
      session_error_cb (self, "failed to start the H.264 encode pipeline");
      return;
    }

  self->state = ND_SINK_STATE_STREAMING;
  g_object_notify (G_OBJECT (self), "state");
}

static void
session_error_cb (gpointer user_data, const gchar *message)
{
  NdApSink *self = user_data;

  g_warning ("NdApSink: %s", message ? message : "session error");
  self->state = ND_SINK_STATE_ERROR;
  g_object_notify (G_OBJECT (self), "state");
}

static void
session_pin_cb (gpointer user_data)
{
  NdApSink *self = user_data;

  g_debug ("NdApSink: the receiver is showing a pairing code; awaiting the PIN");
  g_signal_emit (self, signals[SIGNAL_PIN_REQUIRED], 0);
}

static void
session_paired_cb (gpointer user_data, const ApPairIdentity *identity)
{
  save_identity (ND_AP_SINK (user_data), identity);
}

static NdSink *
nd_ap_sink_sink_start_stream (NdSink *sink)
{
  NdApSink *self = ND_AP_SINK (sink);
  GStrv missing_video = NULL;
  GStrv missing_audio = NULL;
  gboolean have_codecs;
  ApPairIdentity id;

  g_return_val_if_fail (self->state == ND_SINK_STATE_DISCONNECTED, NULL);
  g_assert (self->factory == NULL && self->session == NULL);

  /* H.264 encode pipeline; its desktop source comes from the app via create-source. */
  self->factory = ap_media_factory_new ();

  if (self->requested_width > 0 && self->requested_height > 0)
    ap_media_factory_set_resolution (self->factory, self->requested_width,
                                     self->requested_height, self->requested_framerate);

  have_codecs = ap_media_factory_lookup_encoders (self->factory, &missing_video, &missing_audio);

  g_clear_object (&self->missing_video_codec);
  self->missing_video_codec = gtk_string_list_new ((const char *const *) missing_video);
  g_strfreev (missing_video);
  g_object_notify (G_OBJECT (self), "missing-video-codec");

  g_clear_object (&self->missing_audio_codec);
  self->missing_audio_codec = gtk_string_list_new ((const char *const *) missing_audio);
  g_strfreev (missing_audio);
  g_object_notify (G_OBJECT (self), "missing-audio-codec");

  if (!have_codecs)
    {
      g_warning ("NdApSink: no usable H.264 encoder found");
      goto error;
    }

  g_signal_connect_object (self->factory, "create-source",
                           (GCallback) factory_create_source_cb, self, G_CONNECT_SWAPPED);
  g_signal_connect_object (self->factory, "create-audio-source",
                           (GCallback) factory_create_audio_source_cb, self, G_CONNECT_SWAPPED);
  g_signal_connect_object (self->factory, "new-frame",
                           (GCallback) factory_new_frame_cb, self, 0);
  g_signal_connect_object (self->factory, "end-stream",
                           (GCallback) factory_end_stream_cb, self, 0);
  g_signal_connect_object (self->factory, "new-audio-frame",
                           (GCallback) factory_new_audio_frame_cb, self, 0);

  /* AirPlay protocol control session: pair (reusing a stored identity when we have one),
   * SETUP/RECORD, then open the ChaCha20-Poly1305 mirror data channel. */
  self->session = ap_session_new (self->ip, self->port);
  ap_session_set_callbacks (self->session,
                            session_ready_cb, session_error_cb,
                            session_pin_cb, session_paired_cb, self);
  ap_session_set_keyframe_cb (self->session, ap_session_keyframe_cb, self);
  if (self->requested_width > 0 && self->requested_height > 0)
    ap_session_set_resolution (self->session, (guint16) self->requested_width,
                               (guint16) self->requested_height);

  if (load_identity (self, &id))
    {
      g_debug ("NdApSink: reconnecting with stored identity (device_id=%s)", id.device_id);
      ap_session_set_identity (self->session, &id);
      explicit_bzero (&id, sizeof (id));
    }

  self->state = ND_SINK_STATE_WAIT_SOCKET;
  g_object_notify (G_OBJECT (self), "state");

  self->cancellable = g_cancellable_new ();

  /* The encode pipeline is built later, in session_ready_cb, once pairing and
   * SETUP have completed and the app has connected our "create-source". */
  ap_session_start (self->session);

  return g_object_ref (sink);

error:
  nd_ap_sink_sink_stop_stream_int (self);
  self->state = ND_SINK_STATE_ERROR;
  g_object_notify (G_OBJECT (self), "state");

  return g_object_ref (sink);
}

static void
nd_ap_sink_sink_iface_init (NdSinkIface *iface)
{
  iface->start_stream = nd_ap_sink_sink_start_stream;
  iface->stop_stream = nd_ap_sink_sink_stop_stream;
  iface->to_uri = nd_ap_sink_sink_to_uri;
  iface->set_resolution = nd_ap_sink_set_resolution;
}

/******************************************************************
* NdApSink public functions
******************************************************************/

NdApSink *
nd_ap_sink_new (gchar *name,
                gchar *ip,
                guint  port,
                gchar *display_name,
                gchar *device_id,
                gint   interface)
{
  return g_object_new (ND_TYPE_AP_SINK,
                       "name", name,
                       "ip", ip,
                       "port", port,
                       "display-name", display_name,
                       "device-id", device_id,
                       "interface", interface,
                       NULL);
}

/**
 * nd_ap_sink_from_uri
 * @uri: a URI string
 *
 * Construct a #NdApSink using the information encoded in the URI string
 *
 * Returns: The newly constructed #NdApSink or #NULL if failed
 */
NdApSink *
nd_ap_sink_from_uri (gchar *uri)
{
  g_autoptr(GHashTable) params = nd_uri_helpers_parse_uri (uri);

  const gchar *protocol_in_uri_str = g_hash_table_lookup (params, "protocol");
  NdSinkProtocol protocol_in_uri = g_ascii_strtoll (protocol_in_uri_str, NULL, 10);

  if (protocol != protocol_in_uri)
    {
      g_warning ("NdApSink: Attempted to create sink whose protocol (%s) doesn't match the URI (%s)",
                 g_enum_to_string (ND_TYPE_SINK_PROTOCOL, protocol),
                 g_enum_to_string (ND_TYPE_SINK_PROTOCOL, protocol_in_uri));
      return NULL;
    }

  gchar *name = g_hash_table_lookup (params, "name");
  if (!name)
    {
      g_warning ("NdApSink: Failed to find remote name in the URI %s", uri);
      return NULL;
    }

  gchar *ip = g_hash_table_lookup (params, "ip");
  if (!ip)
    {
      g_warning ("NdApSink: Failed to find remote IP address in the URI %s", uri);
      return NULL;
    }

  const gchar *port_str = g_hash_table_lookup (params, "port");
  guint port = port_str ? (guint) g_ascii_strtoull (port_str, NULL, 10) : 7000;

  gchar *device_id = g_hash_table_lookup (params, "device_id");

  return nd_ap_sink_new (name, ip, port, NULL, device_id, 0);
}

void
nd_ap_sink_provide_pin (NdApSink *self, const gchar *pin)
{
  g_return_if_fail (ND_IS_AP_SINK (self));

  if (self->session)
    ap_session_provide_pin (self->session, pin);
}
