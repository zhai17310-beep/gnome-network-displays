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
#include "nd-resolution.h"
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
  GMutex          session_lock; /* guards @session against the streaming threads */

  /* The receiver's display, from GET /info (0 = not known) */
  guint   display_width;
  guint   display_height;
  gdouble display_fps;

  /* SET|MUTE raised once the receiver reports its volume or accepts a volume
   * SET_PARAMETER; NOTIFY|MUTE_NOTIFY added if it pushes its own volume over the
   * (decrypted) event channel. Until either, the gain stays with PipeWire and the
   * slider still works. */
  NdSinkVolumeCaps volume_caps;

  /* Verify -> pair-setup fallback state. When a reconnect with a stored identity
   * is rejected (the receiver no longer holds our controller record), the stale
   * identity is discarded and a fresh pair-setup is attempted exactly once per
   * connect attempt. @retry_source_id defers that restart out of the failing
   * session's RTSP callback. */
  gboolean used_stored_identity;
  gboolean pairing_retry_used;
  guint    retry_source_id;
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

static void ap_session_volume_caps_cb (gpointer user_data,
                                       gboolean supported);
static void ap_session_volume_cb (gpointer user_data,
                                  gdouble  level,
                                  gboolean muted);
static gboolean nd_ap_sink_set_volume (NdSink  *sink,
                                       gdouble  level,
                                       gboolean muted);
static NdSinkVolumeCaps nd_ap_sink_get_volume_caps (NdSink *sink);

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
  g_mutex_clear (&self->session_lock);

  G_OBJECT_CLASS (nd_ap_sink_parent_class)->finalize (object);
}

/* The streaming threads take their own reference on the session for each frame
 * they push, so the main thread can stop and drop it at any time. */
static ApSession *
nd_ap_sink_dup_session (NdApSink *self)
{
  ApSession *session;

  g_mutex_lock (&self->session_lock);
  session = self->session ? ap_session_ref (self->session) : NULL;
  g_mutex_unlock (&self->session_lock);
  return session;
}

static void
nd_ap_sink_set_session (NdApSink *self, ApSession *session)
{
  ApSession *old;

  g_mutex_lock (&self->session_lock);
  old = self->session;
  self->session = session;
  g_mutex_unlock (&self->session_lock);

  /* Stops it: no more callbacks into this sink, connections closed. */
  ap_session_free (old);
}

typedef struct
{
  ApMediaFactory *factory;   /* owned */
} ApTeardown;

/* Force the GStreamer pipelines to NULL and drop the factory. set_state(NULL)
 * blocks until the live pipewiresrc streaming thread stops, which — when the
 * stop was triggered by the ScreenCast portal session closing — can take as
 * long as PipeWire needs to notice its remote is gone. Run off the main thread
 * so the UI does not freeze; the factory is solely owned here by then. */
static gpointer
ap_factory_teardown_thread (gpointer data)
{
  ApTeardown *t = data;

  ap_media_factory_set_pipeline_state (t->factory, GST_STATE_NULL);
  g_object_unref (t->factory);
  g_free (t);
  return NULL;
}

static void
nd_ap_sink_sink_stop_stream_int (NdApSink *self)
{
  if (self->retry_source_id)
    {
      g_source_remove (self->retry_source_id);
      self->retry_source_id = 0;
    }

  g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);

  if (self->factory)
    {
      ApTeardown *t;
      GThread *thread;

      /* Sever the factory's paths back into this sink and the main context
       * before handing it off: stop delivering frames (the new-frame/new-audio
       * handlers push into the session) and detach the bus signal watches. */
      g_signal_handlers_disconnect_by_data (self->factory, self);
      ap_media_factory_detach_bus (self->factory);

      t = g_new0 (ApTeardown, 1);
      t->factory = g_steal_pointer (&self->factory);
      thread = g_thread_new ("ap-teardown", ap_factory_teardown_thread, t);
      g_thread_unref (thread);
    }

  /* A frame already past the handler disconnect holds its own reference. */
  nd_ap_sink_set_session (self, NULL);

  /* The next session finds out afresh what the receiver lets us do. */
  if (self->volume_caps != ND_SINK_VOLUME_NONE)
    {
      self->volume_caps = ND_SINK_VOLUME_NONE;
      g_signal_emit_by_name (self, "volume-caps-changed", (guint) self->volume_caps);
    }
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
  g_mutex_init (&self->session_lock);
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
  /* The stream process rebuilds the sink from this URI and names the desktop
   * audio capture device after it, so carry the human-readable name across. */
  if (self->display_name)
    g_hash_table_insert (params, "display_name", g_strdup (self->display_name));

  return nd_uri_helpers_generate_uri (params);
}

/******************************************************************
* NdSink interface implementation
******************************************************************/

/* Drive the encoder and the mirror header from the request and the receiver's
 * display under the shared policy: a manual override wins, Automatic follows
 * the receiver capped at 1080p. */
static void
apply_resolution (NdApSink *self)
{
  guint eff_w = 0, eff_h = 0;
  gdouble eff_fps = 0.0;

  nd_resolution_compute_effective (self->display_width, self->display_height, self->display_fps,
                                   self->requested_width, self->requested_height,
                                   self->requested_framerate,
                                   &eff_w, &eff_h, &eff_fps);

  g_debug ("NdApSink: effective resolution %ux%u@%.2f", eff_w, eff_h, eff_fps);

  if (self->factory)
    ap_media_factory_set_resolution (self->factory, eff_w, eff_h, eff_fps);
  if (self->session)
    ap_session_set_resolution (self->session, (guint16) eff_w, (guint16) eff_h);
}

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
  apply_resolution (self);

  return TRUE;
}

/* The session learned the receiver's display size from GET /info (before
 * pairing). Only ever narrows Automatic below 1080p on a sub-1080p receiver; a
 * >=1080p panel resolves to the same 1920x1080 as an unknown one. */
static void
ap_session_display_cb (gpointer user_data, guint width, guint height, gdouble fps)
{
  NdApSink *self = ND_AP_SINK (user_data);

  g_debug ("NdApSink: receiver display %ux%u", width, height);

  self->display_width = width;
  self->display_height = height;
  self->display_fps = fps;
  apply_resolution (self);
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
save_identity_file (const gchar *path, const ApPairIdentity *id)
{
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

/* Keyring calls are asynchronous: a locked keyring prompts, and the session's
 * RTSP and timers must keep running meanwhile. */
typedef struct
{
  NdApSink      *self;         /* owned */
  GCancellable  *cancellable;  /* owned: the stream this lookup is for */
  gchar         *path;         /* file fallback */
  ApPairIdentity id;           /* to store */
} IdentityOp;

static void
identity_op_free (IdentityOp *op)
{
  g_clear_object (&op->self);
  g_clear_object (&op->cancellable);
  g_free (op->path);
  explicit_bzero (&op->id, sizeof (op->id));
  g_free (op);
}

/* The stored identity (keyring first, then the file) is known: start the
 * session, reconnecting without a code when there is one. */
static void
identity_lookup_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
  IdentityOp *op = user_data;
  NdApSink *self = op->self;

  g_autoptr(GError) error = NULL;
  gchar *secret = secret_password_lookup_finish (res, &error);
  ApPairIdentity id;
  gboolean found = FALSE;

  if (secret)
    {
      gsize raw_len = 0;
      guchar *raw = g_base64_decode (secret, &raw_len);

      found = identity_from_bytes (&id, raw, raw_len);
      explicit_bzero (raw, raw_len);
      g_free (raw);
      secret_password_free (secret);
    }
  else if (error)
    g_debug ("NdApSink: keyring lookup unavailable (%s); trying file", error->message);

  /* Stopped (or restarted) meanwhile. */
  if (g_cancellable_is_cancelled (op->cancellable) || !self->session)
    {
      explicit_bzero (&id, sizeof (id));
      identity_op_free (op);
      return;
    }

  if (!found)
    found = load_identity_file (self, &id);
  if (found)
    {
      g_debug ("NdApSink: reconnecting with stored identity (device_id=%s)", id.device_id);
      ap_session_set_identity (self->session, &id);
      self->used_stored_identity = TRUE;
      explicit_bzero (&id, sizeof (id));
    }

  identity_op_free (op);
  ap_session_start (self->session);
}

static void
load_identity_and_start (NdApSink *self)
{
  IdentityOp *op;

  if (!ap_identity_key (self))
    {
      ap_session_start (self->session);
      return;
    }

  op = g_new0 (IdentityOp, 1);
  op->self = g_object_ref (self);
  op->cancellable = g_object_ref (self->cancellable);
  secret_password_lookup (ap_identity_schema (), op->cancellable, identity_lookup_cb, op,
                          "device", ap_identity_key (self), NULL);
}

static void
identity_store_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
  IdentityOp *op = user_data;

  g_autoptr(GError) error = NULL;

  if (secret_password_store_finish (res, &error))
    g_debug ("NdApSink: stored pairing identity in the keyring");
  else
    {
      g_debug ("NdApSink: keyring store unavailable (%s); using file fallback",
               error ? error->message : "unknown error");
      save_identity_file (op->path, &op->id);
    }
  identity_op_free (op);
}

static void
save_identity (NdApSink *self, const ApPairIdentity *id)
{
  IdentityOp *op;
  g_autofree gchar *b64 = NULL;

  if (!ap_identity_key (self))
    return;

  op = g_new0 (IdentityOp, 1);
  b64 = g_base64_encode ((const guchar *) id, sizeof (*id));
  op->path = ap_identity_path (self);
  op->id = *id;
  secret_password_store (ap_identity_schema (), SECRET_COLLECTION_DEFAULT,
                         "GNOME Network Displays AirPlay identity", b64,
                         NULL, identity_store_cb, op, "device", ap_identity_key (self), NULL);
  explicit_bzero (b64, strlen (b64));
}

static void
identity_clear_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
  secret_password_clear_finish (res, NULL);
}

/* Drop a stored identity the receiver has rejected, from both backends (the
 * keyring entry and the file fallback), so the next connect starts a clean
 * pair-setup instead of re-attempting the dead pair-verify. */
static void
delete_identity (NdApSink *self)
{
  g_autofree gchar *path = ap_identity_path (self);

  if (ap_identity_key (self))
    secret_password_clear (ap_identity_schema (), NULL, identity_clear_cb, NULL,
                           "device", ap_identity_key (self), NULL);
  if (g_unlink (path) == 0)
    g_debug ("NdApSink: removed stale pairing identity file %s", path);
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
factory_new_frame_cb (ApMediaFactory *factory, GstSample *sample, guint64 capture_ntp, NdApSink *self)
{
  GstBuffer *buf = sample ? gst_sample_get_buffer (sample) : NULL;
  ApSession *session;
  GstMapInfo map;

  if (!buf || !(session = nd_ap_sink_dup_session (self)))
    return;
  if (gst_buffer_map (buf, &map, GST_MAP_READ))
    {
      ap_session_push_au (session, map.data, map.size, capture_ntp);
      gst_buffer_unmap (buf, &map);
    }
  ap_session_unref (session);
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
 * "create-audio-source", which the app/stream answers (a PipeWire virtual sink). */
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
factory_new_audio_frame_cb (ApMediaFactory *factory, GstSample *sample, guint64 capture_ntp, NdApSink *self)
{
  GstBuffer *buf = sample ? gst_sample_get_buffer (sample) : NULL;
  ApSession *session;
  GstMapInfo map;

  if (!buf || !(session = nd_ap_sink_dup_session (self)))
    return;
  if (gst_buffer_map (buf, &map, GST_MAP_READ))
    {
      ap_session_push_audio (session, map.data, map.size, capture_ntp);
      gst_buffer_unmap (buf, &map);
    }
  ap_session_unref (session);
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

static gboolean ap_pairing_retry_cb (gpointer user_data);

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

  /* Already re-pairing after an earlier rejection: ignore any late error from
   * the spent session so it cannot clobber the pending restart into ERROR. */
  if (self->retry_source_id)
    return;

  /* Reconnecting with a stored identity that the receiver no longer recognizes:
   * it rejected our pair-verify with an Authentication error. Discard the stale
   * identity and fall back ONCE to a fresh persistent pair-setup, which re-
   * registers the controller (prompting for the on-screen PIN if the device
   * asks) and persists the new identity on success. A second auth failure, or
   * any non-auth error (network, protocol), stays terminal as before. */
  if (self->used_stored_identity && !self->pairing_retry_used &&
      ap_pairing_error_is_auth (message))
    {
      g_debug ("NdApSink: stored identity rejected by the receiver; "
               "discarding it and re-pairing from scratch");
      self->pairing_retry_used = TRUE;
      self->used_stored_identity = FALSE;
      delete_identity (self);

      /* Defer the teardown: this runs inside the failing session's RTSP reply
       * callback, so the session must not be freed synchronously here. */
      self->retry_source_id = g_idle_add (ap_pairing_retry_cb, self);

      self->state = ND_SINK_STATE_WAIT_SOCKET;
      g_object_notify (G_OBJECT (self), "state");
      return;
    }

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

/* Deferred verify -> pair-setup fallback: tear down the rejected session (its
 * RTSP connection is spent) and reconnect for a fresh persistent pair-setup. No
 * identity is set on the new session, so ap_session_start() runs pair-setup
 * (raising pin-required if the receiver shows a code) and persists the new
 * identity via session_paired_cb on success. Runs on the main loop, after the
 * failing session's callback has unwound, so freeing that session is safe. */
static gboolean
ap_pairing_retry_cb (gpointer user_data)
{
  NdApSink *self = user_data;

  self->retry_source_id = 0;

  nd_ap_sink_set_session (self, ap_session_new (self->ip, self->port));
  ap_session_set_callbacks (self->session,
                            session_ready_cb, session_error_cb,
                            session_pin_cb, session_paired_cb, self);
  ap_session_set_keyframe_cb (self->session, ap_session_keyframe_cb, self);
  ap_session_set_display_cb (self->session, ap_session_display_cb, self);
  ap_session_set_volume_caps_cb (self->session, ap_session_volume_caps_cb, self);
  ap_session_set_volume_cb (self->session, ap_session_volume_cb, self);
  apply_resolution (self);

  ap_session_start (self->session);

  return G_SOURCE_REMOVE;
}

static NdSink *
nd_ap_sink_sink_start_stream (NdSink *sink)
{
  NdApSink *self = ND_AP_SINK (sink);
  GStrv missing_video = NULL;
  GStrv missing_audio = NULL;
  gboolean have_codecs;

  g_return_val_if_fail (self->state == ND_SINK_STATE_DISCONNECTED, NULL);
  g_assert (self->factory == NULL && self->session == NULL);

  /* H.264 encode pipeline; its desktop source comes from the app via create-source. */
  self->factory = ap_media_factory_new ();

  /* GET /info reports the display afresh. */
  self->display_width = 0;
  self->display_height = 0;
  self->display_fps = 0.0;
  apply_resolution (self);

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
  nd_ap_sink_set_session (self, ap_session_new (self->ip, self->port));
  ap_session_set_callbacks (self->session,
                            session_ready_cb, session_error_cb,
                            session_pin_cb, session_paired_cb, self);
  ap_session_set_keyframe_cb (self->session, ap_session_keyframe_cb, self);
  ap_session_set_display_cb (self->session, ap_session_display_cb, self);
  ap_session_set_volume_caps_cb (self->session, ap_session_volume_caps_cb, self);
  ap_session_set_volume_cb (self->session, ap_session_volume_cb, self);
  apply_resolution (self);

  self->used_stored_identity = FALSE;
  self->state = ND_SINK_STATE_WAIT_SOCKET;
  g_object_notify (G_OBJECT (self), "state");

  self->pairing_retry_used = FALSE;
  self->cancellable = g_cancellable_new ();

  /* The session starts once any stored identity is loaded. The encode pipeline
   * is built later, in session_ready_cb, once pairing and SETUP have completed
   * and the app has connected our "create-source". */
  load_identity_and_start (self);

  return g_object_ref (sink);

error:
  nd_ap_sink_sink_stop_stream_int (self);
  self->state = ND_SINK_STATE_ERROR;
  g_object_notify (G_OBJECT (self), "state");

  return g_object_ref (sink);
}

/* ---- volume ---- */

/* The SET_PARAMETER probe answered: (un)set the send/mute bits, but keep any
 * notify bits the event channel already established. */
static void
ap_session_volume_caps_cb (gpointer user_data, gboolean supported)
{
  NdApSink *self = ND_AP_SINK (user_data);
  NdSinkVolumeCaps notify = self->volume_caps &
                            (ND_SINK_VOLUME_NOTIFY | ND_SINK_VOLUME_MUTE_NOTIFY);

  self->volume_caps = notify |
                      (supported ? (ND_SINK_VOLUME_SET | ND_SINK_VOLUME_MUTE) : 0);

  g_debug ("NdApSink: volume caps now 0x%x", self->volume_caps);
  g_signal_emit_by_name (self, "volume-caps-changed", (guint) self->volume_caps);
}

/* The receiver reported its own volume: the probe reply at the start, or a push
 * off the decrypted event channel. Only a push proves the notify capability;
 * every report moves GNOME's slider. */
static void
ap_session_volume_cb (gpointer user_data, gdouble level, gboolean muted)
{
  NdApSink *self = ND_AP_SINK (user_data);

  if (!(self->volume_caps & ND_SINK_VOLUME_NOTIFY) && self->session &&
      ap_session_receiver_pushes_volume (self->session))
    {
      self->volume_caps |= ND_SINK_VOLUME_NOTIFY | ND_SINK_VOLUME_MUTE_NOTIFY;
      g_debug ("NdApSink: volume caps now 0x%x (receiver notifies)", self->volume_caps);
      g_signal_emit_by_name (self, "volume-caps-changed", (guint) self->volume_caps);
    }

  g_signal_emit_by_name (self, "volume-changed", level, muted);
}

static gboolean
nd_ap_sink_set_volume (NdSink  *sink,
                       gdouble  level,
                       gboolean muted)
{
  NdApSink *self = ND_AP_SINK (sink);

  if (!self->session)
    return FALSE;

  ap_session_set_volume (self->session, level, muted);

  return TRUE;
}

static NdSinkVolumeCaps
nd_ap_sink_get_volume_caps (NdSink *sink)
{
  NdApSink *self = ND_AP_SINK (sink);

  return self->volume_caps;
}

static void
nd_ap_sink_sink_iface_init (NdSinkIface *iface)
{
  iface->start_stream = nd_ap_sink_sink_start_stream;
  iface->stop_stream = nd_ap_sink_sink_stop_stream;
  iface->to_uri = nd_ap_sink_sink_to_uri;
  iface->set_resolution = nd_ap_sink_set_resolution;
  iface->set_volume = nd_ap_sink_set_volume;
  iface->get_volume_caps = nd_ap_sink_get_volume_caps;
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
  /* Fall back to the mDNS instance name so a URI written before display_name was
   * carried still yields a usable name rather than NULL. */
  gchar *display_name = g_hash_table_lookup (params, "display_name");

  return nd_ap_sink_new (name, ip, port,
                         display_name ? display_name : name,
                         device_id, 0);
}

void
nd_ap_sink_provide_pin (NdApSink *self, const gchar *pin)
{
  g_return_if_fail (ND_IS_AP_SINK (self));

  if (self->session)
    ap_session_provide_pin (self->session, pin);
}
