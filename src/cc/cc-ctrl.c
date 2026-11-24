/* cc-ctrl.c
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

#include <math.h>

#include "gnome-network-displays-config.h"
#include "cc-ctrl.h"
#include "cc-comm.h"
#include "cc-webrtc.h"
#include "cc-mirror-factory.h"

/* AUTO pre-flight: fall back to the media receiver if the GET_APP_AVAILABILITY
 * reply has not arrived in this many seconds, rather than hanging. */
#define CC_AVAILABILITY_TIMEOUT_S 4

/* Post-LAUNCH liveness watchdog: fail the connection if the receiver has not
 * opened the launched app within this many seconds, rather than hanging on a
 * non-conforming receiver that ignores an unknown appId LAUNCH silently. */
#define CC_LAUNCH_TIMEOUT_S 10

/* FUNCTION DECLS */

static void cc_ctrl_close_connection (CcCtrl *ctrl,
                                      GError *error);
static void cc_ctrl_drop_volume (CcCtrl *ctrl);
static void cc_ctrl_select_and_launch (CcCtrl  *ctrl,
                                       gboolean mirror_available,
                                       gboolean emit_unsupported_log);
static gboolean cc_ctrl_send_ping (CcCtrl *ctrl);
static gboolean cc_ctrl_launch_timeout_cb (gpointer userdata);

/* Which receiver app to launch/adopt for the resolved path: the low-latency
 * Cast Streaming mirroring app when mirroring was chosen, otherwise the Default
 * Media Receiver (the untouched HTTP-muxed path). @ctrl->use_mirroring is set
 * before this is ever consulted (immediately for FORCE_ON/FORCE_OFF, at the
 * pre-flight decision for AUTO). */
static const gchar *
cc_ctrl_target_app_id (CcCtrl *ctrl)
{
  return ctrl->use_mirroring ? CC_MIRROR_APP_ID : CC_APP_ID;
}

/* Arm the 5 s heartbeat that keeps the CASTV2 connection alive. Guarded so it
 * is armed at most once per connection regardless of which path primed it. */
static void
cc_ctrl_arm_ping (CcCtrl *ctrl)
{
  g_clear_handle_id (&ctrl->ping_timeout_handle, g_source_remove);
  ctrl->ping_timeout_handle = g_timeout_add_seconds (5, G_SOURCE_FUNC (cc_ctrl_send_ping), ctrl);
}

/* Arm (or re-arm) the post-LAUNCH liveness watchdog. Called after every
 * successful LAUNCH — FORCE_ON, FORCE_OFF and AUTO alike — so the connection
 * recovers if the receiver never opens the launched app. Cleared the moment the
 * app opens and in cc_ctrl_finish. */
static void
cc_ctrl_arm_launch_watchdog (CcCtrl *ctrl)
{
  g_clear_handle_id (&ctrl->launch_timeout_handle, g_source_remove);
  ctrl->launch_timeout_handle =
    g_timeout_add_seconds (CC_LAUNCH_TIMEOUT_S, cc_ctrl_launch_timeout_cb, ctrl);
}

/* SEND HELPER FUNCTIONS */

static gboolean
cc_ctrl_send_connect (CcCtrl *ctrl, gchar *destination_id)
{
#ifdef __aarch64__
  gchar *platform = "Wayland; Linux aarch64";
#else
  gchar *platform = "Wayland; Linux x86_64";
#endif
  g_autofree gchar *user_agent = g_strdup_printf ("GND/%s (%s)", PACKAGE_VERSION, platform);
  gchar *json = cc_json_helper_build_string (
    "type", CC_JSON_TYPE_STRING, "CONNECT",
    "userAgent", CC_JSON_TYPE_STRING, user_agent,
    "connType", CC_JSON_TYPE_INT, 0,
    "origin", CC_JSON_TYPE_OBJECT, cc_json_helper_build_node (NULL),
    "senderInfo", CC_JSON_TYPE_OBJECT, cc_json_helper_build_node (
      "sdkType", CC_JSON_TYPE_INT, 2,
      "version", CC_JSON_TYPE_STRING, platform,
      "browserVersion", CC_JSON_TYPE_STRING, platform,
      "platform", CC_JSON_TYPE_INT, 6,
      "connectionType", CC_JSON_TYPE_INT, 1,
      NULL),
    NULL);

  g_debug ("CcCtrl: Sending CONNECT to %s", destination_id);
  if (!cc_comm_send_request (&ctrl->comm,
                             destination_id,
                             CC_MESSAGE_TYPE_CONNECT,
                             json))
    {
      GError *error_ = g_error_new (CC_ERROR,
                                    CC_ERROR_MESSAGE_SEND_FAILED,
                                    "Failed to send the virtual connection message");
      g_warning ("CcCtrl: %s", error_->message);
      cc_ctrl_close_connection (ctrl, error_);
      return FALSE;
    }

  return TRUE;
}

static gboolean
cc_ctrl_send_disconnect (CcCtrl *ctrl, gchar *destination_id)
{
  g_debug ("CcCtrl: Sending DISCONNECT to %s", destination_id);
  gchar *json = cc_json_helper_build_string (
    "type", CC_JSON_TYPE_STRING, "CLOSE",
    NULL);

  if (!cc_comm_send_request (&ctrl->comm,
                             destination_id,
                             CC_MESSAGE_TYPE_DISCONNECT,
                             json))
    {
      GError *error_ = g_error_new (CC_ERROR,
                                    CC_ERROR_MESSAGE_SEND_FAILED,
                                    "Failed to send the disconnect message");
      g_warning ("CcCtrl: %s", error_->message);
      cc_ctrl_close_connection (ctrl, error_);
      return FALSE;
    }

  return TRUE;
}

static gboolean
cc_ctrl_send_ping (CcCtrl *ctrl)
{
  /* Don't send if connection is already in error state */
  if (ctrl->state == CC_CTRL_STATE_ERROR || ctrl->state == CC_CTRL_STATE_DISCONNECTED)
    {
      g_debug ("CcCtrl: Skipping PING, connection state=%d", ctrl->state);
      return G_SOURCE_REMOVE;
    }

  g_debug ("CcCtrl: Sending PING");
  gchar *json = cc_json_helper_build_string (
    "type", CC_JSON_TYPE_STRING, "PING",
    "requestId", CC_JSON_TYPE_INT, ctrl->request_id++,
    NULL);

  if (!cc_comm_send_request (&ctrl->comm,
                             CC_DEFAULT_RECEIVER_ID,
                             CC_MESSAGE_TYPE_PING,
                             json))
    {
      GError *error_;

      /* Mid-mirroring the channel is only a heartbeat carrier; losing it must
       * not stop the UDP mirror (see cc_ctrl_error_close_connection_cb). */
      if (ctrl->state == CC_CTRL_STATE_MIRRORING)
        {
          g_message ("CcCtrl: PING failed mid-mirroring; dropping the cast channel, mirror continues");
          ctrl->ping_timeout_handle = 0;   /* removed by returning G_SOURCE_REMOVE */
          ctrl->channel_lost = TRUE;
          cc_ctrl_drop_volume (ctrl);
          return G_SOURCE_REMOVE;
        }

      error_ = g_error_new (CC_ERROR,
                            CC_ERROR_MESSAGE_SEND_FAILED,
                            "Connection lost (ping failed)");
      g_debug ("CcCtrl: %s", error_->message);
      cc_ctrl_close_connection (ctrl, error_);
      return G_SOURCE_REMOVE;
    }

  return G_SOURCE_CONTINUE;
}

static gboolean
cc_ctrl_send_get_status (CcCtrl *ctrl, gchar *destination_id)
{
  g_debug ("CcCtrl: Sending GET_STATUS to %s", destination_id);
  gchar *json = cc_json_helper_build_string (
    "type", CC_JSON_TYPE_STRING, "GET_STATUS",
    "requestId", CC_JSON_TYPE_INT, ctrl->request_id++,
    NULL);

  if (!cc_comm_send_request (&ctrl->comm,
                             destination_id,
                             CC_MESSAGE_TYPE_RECEIVER,
                             json))
    {
      GError *error_ = g_error_new (CC_ERROR,
                                    CC_ERROR_MESSAGE_SEND_FAILED,
                                    "Failed to send the get status message");
      g_warning ("CcCtrl: %s", error_->message);
      cc_ctrl_close_connection (ctrl, error_);
      return FALSE;
    }

  /* keeps the connection alive */
  cc_ctrl_arm_ping (ctrl);

  return TRUE;
}

/* ---- volume ----
 *
 * Mirrors NdSinkVolumeCaps (nd-sink.h); kept as raw bits so cc/ does not depend
 * on the sink layer. */
#define CC_VOLUME_CAP_SET (1 << 0)
#define CC_VOLUME_CAP_MUTE (1 << 1)
#define CC_VOLUME_CAP_NOTIFY (1 << 2)
#define CC_VOLUME_CAP_MUTE_NOTIFY (1 << 3)

/* A slider drag emits a volume change per pixel, and CcComm writes TLS
 * SYNCHRONOUSLY on the main loop; unthrottled that stalls the loop and provokes
 * a status broadcast storm back at us. One send per window, plus a trailing send
 * so the position the user actually let go on always lands. */
#define CC_VOLUME_SEND_INTERVAL_MS 150

/* Device volume is a receiver-0 concept — the mirroring app has no volume
 * namespace — so this must never be addressed to the session/transport id.
 *
 * Failure is SOFT. Every other send helper here closes the connection on a
 * failed write; doing that in this path would tear down a mirror that
 * deliberately survives cast-channel loss, the moment the user nudged the
 * slider. */
static void
cc_ctrl_send_set_volume (CcCtrl *ctrl, gdouble level)
{
  g_autofree gchar *json = NULL;

  json = cc_json_helper_build_string (
    "type", CC_JSON_TYPE_STRING, "SET_VOLUME",
    "volume", CC_JSON_TYPE_OBJECT, cc_json_helper_build_node (
      "level", CC_JSON_TYPE_DOUBLE, level,
      NULL),
    "requestId", CC_JSON_TYPE_INT, ++ctrl->request_id,
    NULL);

  g_debug ("CcCtrl: SET_VOLUME level=%.3f", level);

  ctrl->vol.sent[ctrl->vol.n_sent++ % G_N_ELEMENTS (ctrl->vol.sent)] = level;
  ctrl->vol.sent_until_us = g_get_monotonic_time () + 2 * G_USEC_PER_SEC;

  if (!cc_comm_send_request (&ctrl->comm,
                             CC_DEFAULT_RECEIVER_ID,
                             CC_MESSAGE_TYPE_RECEIVER,
                             json))
    g_debug ("CcCtrl: SET_VOLUME send failed (ignored, mirror kept alive)");
}

static void
cc_ctrl_send_set_mute (CcCtrl *ctrl, gboolean muted)
{
  g_autofree gchar *json = NULL;

  json = cc_json_helper_build_string (
    "type", CC_JSON_TYPE_STRING, "SET_VOLUME",
    "volume", CC_JSON_TYPE_OBJECT, cc_json_helper_build_node (
      "muted", CC_JSON_TYPE_BOOLEAN, muted,
      NULL),
    "requestId", CC_JSON_TYPE_INT, ++ctrl->request_id,
    NULL);

  g_debug ("CcCtrl: SET_VOLUME muted=%d", muted);

  if (!cc_comm_send_request (&ctrl->comm,
                             CC_DEFAULT_RECEIVER_ID,
                             CC_MESSAGE_TYPE_RECEIVER,
                             json))
    g_debug ("CcCtrl: SET_VOLUME (mute) send failed (ignored, mirror kept alive)");
}

static gboolean
cc_ctrl_volume_flush_cb (gpointer userdata)
{
  CcCtrl *ctrl = userdata;

  if (!ctrl->pending_dirty)
    {
      /* A quiet window: the drag is over and the last value already went out. */
      ctrl->volume_send_handle = 0;
      return G_SOURCE_REMOVE;
    }

  ctrl->pending_dirty = FALSE;
  cc_ctrl_send_set_volume (ctrl, ctrl->pending_level);

  return G_SOURCE_CONTINUE;
}

gboolean
cc_ctrl_set_volume (CcCtrl *ctrl, gdouble level, gboolean muted)
{
  gboolean mute_changed;
  gdouble eps;

  g_return_val_if_fail (ctrl != NULL, FALSE);

  /* Refuse until the receiver has told us its own volume. A freshly created
   * virtual sink node sits at unity, and forwarding THAT before we know the
   * receiver's level would slam it to 100% at session start. The receiver wins
   * at start; the desktop only ever wins on a later user gesture. */
  if (!ctrl->vol.valid)
    return FALSE;

  /* controlType=fixed: the receiver ignores SET_VOLUME. Do not fight it — the
  * caller leaves the gain to PipeWire, so the slider still does something. */
  if (ctrl->vol.fixed)
    return FALSE;

  level = CLAMP (level, 0.0, 1.0);
  if (ctrl->vol.step > 0.0)
    level = CLAMP (round (level / ctrl->vol.step) * ctrl->vol.step, 0.0, 1.0);

  eps = MAX (ctrl->vol.step / 2.0, 1e-3);
  mute_changed = (muted != ctrl->vol.muted);

  /* Already there — including when this IS the receiver's own value coming back
   * around the loop. */
  if (!mute_changed && ABS (level - ctrl->vol.level) < eps)
    return TRUE;

  /* Cache BEFORE sending: the receiver echoes a RECEIVER_STATUS back at us, and
   * the compare in cc_ctrl_handle_volume is what kills it there instead of
   * letting it loop round again. */
  ctrl->vol.level = level;
  ctrl->vol.muted = muted;

  /* Mute is a discrete click, not a drag: send it straight away. */
  if (mute_changed)
    cc_ctrl_send_set_mute (ctrl, muted);

  ctrl->pending_level = level;
  ctrl->pending_muted = muted;

  if (ctrl->volume_send_handle == 0)
    {
      ctrl->pending_dirty = FALSE;
      cc_ctrl_send_set_volume (ctrl, level);
      ctrl->volume_send_handle = g_timeout_add (CC_VOLUME_SEND_INTERVAL_MS,
                                                cc_ctrl_volume_flush_cb,
                                                ctrl);
    }
  else
    ctrl->pending_dirty = TRUE;

  return TRUE;
}

/* @level is the echo of a SET_VOLUME we sent lately. */
static gboolean
cc_ctrl_volume_is_echo (CcCtrl *ctrl, gdouble level, gdouble eps)
{
  if (g_get_monotonic_time () > ctrl->vol.sent_until_us)
    return FALSE;

  for (guint i = 0; i < MIN (ctrl->vol.n_sent, G_N_ELEMENTS (ctrl->vol.sent)); i++)
    if (ABS (level - ctrl->vol.sent[i]) < eps)
      return TRUE;
  return FALSE;
}

/* Read $.status.volume out of a RECEIVER_STATUS. This MUST run before every
 * early return in cc_ctrl_handle_receiver_status: the steady-state mirroring
 * path returns early, and that is precisely when the user reaches for the
 * remote. The receiver broadcasts an unsolicited RECEIVER_STATUS (requestId 0)
 * on a remote-initiated change, so no polling is needed. */
static void
cc_ctrl_handle_volume (CcCtrl *ctrl, JsonParser *parser)
{
  g_autoptr(JsonReader) reader = NULL;
  gboolean have_volume = FALSE;
  gboolean was_valid;
  gdouble level;
  gboolean muted;
  gdouble eps;
  guint caps;

  reader = json_reader_new (json_parser_get_root (parser));

  level = ctrl->vol.level;
  muted = ctrl->vol.muted;

  if (json_reader_read_member (reader, "status"))
    {
      if (json_reader_read_member (reader, "volume"))
        {
          if (json_reader_read_member (reader, "level"))
            {
              level = json_reader_get_double_value (reader);
              have_volume = TRUE;
            }
          json_reader_end_member (reader);

          if (json_reader_read_member (reader, "muted"))
            {
              muted = json_reader_get_boolean_value (reader);
              have_volume = TRUE;
            }
          json_reader_end_member (reader);

          if (json_reader_read_member (reader, "controlType"))
            ctrl->vol.fixed =
              (g_strcmp0 (json_reader_get_string_value (reader), "fixed") == 0);
          json_reader_end_member (reader);

          if (json_reader_read_member (reader, "stepInterval"))
            ctrl->vol.step = json_reader_get_double_value (reader);
          json_reader_end_member (reader);
        }
      json_reader_end_member (reader);
    }
  json_reader_end_member (reader);

  if (!have_volume)
    return;

  was_valid = ctrl->vol.valid;
  level = CLAMP (level, 0.0, 1.0);

  /* What the receiver turns out to support. Announce it whenever it changes —
   * dropping to none hands the gain back to PipeWire. */
  caps = ctrl->vol.fixed ?
         0 :
         (CC_VOLUME_CAP_SET | CC_VOLUME_CAP_MUTE |
          CC_VOLUME_CAP_NOTIFY | CC_VOLUME_CAP_MUTE_NOTIFY);

  ctrl->vol.valid = TRUE;

  if (caps != ctrl->vol.caps)
    {
      ctrl->vol.caps = caps;
      g_debug ("CcCtrl: receiver volume control: %s",
               ctrl->vol.fixed ? "fixed (none)" : "set+mute+notify");
      if (ctrl->closure->volume_caps_changed)
        ctrl->closure->volume_caps_changed (ctrl->closure->userdata, caps);
    }

  /* Suppress the echo of our own SET_VOLUME, and redundant re-broadcasts. The
   * receiver quantises, so exact equality will not hold on the round trip. */
  eps = MAX (ctrl->vol.step / 2.0, 1e-3);
  if (was_valid &&
      (ABS (level - ctrl->vol.level) < eps || cc_ctrl_volume_is_echo (ctrl, level, eps)) &&
      muted == ctrl->vol.muted)
    return;

  ctrl->vol.level = level;
  ctrl->vol.muted = muted;

  g_debug ("CcCtrl: receiver volume: level=%.3f muted=%d%s",
           level, muted, was_valid ? " (remote)" : " (initial)");

  /* A fixed volume is not ours to show: the gain stays with PipeWire. */
  if (ctrl->vol.fixed)
    return;

  if (ctrl->closure->volume_changed)
    ctrl->closure->volume_changed (ctrl->closure->userdata, level, muted);
}

static gboolean
cc_ctrl_send_get_app_availability (CcCtrl              *ctrl,
                                   gchar               *destination_id,
                                   const gchar * const *app_ids,
                                   guint                n_app_ids)
{
  GArray *appIds = g_array_new (FALSE, FALSE, sizeof (gchar *));

  for (guint i = 0; i < n_app_ids; i++)
    {
      gchar *id = (gchar *) app_ids[i];
      g_debug ("CcCtrl: Sending GET_APP_AVAILABILITY for %s to %s", id, destination_id);
      g_array_append_val (appIds, id);
    }

  gchar *json = cc_json_helper_build_string (
    "type", CC_JSON_TYPE_STRING, "GET_APP_AVAILABILITY",
    "appId", CC_JSON_TYPE_ARRAY_STRING, appIds,
    "requestId", CC_JSON_TYPE_INT, ctrl->request_id++,
    NULL);

  if (!cc_comm_send_request (&ctrl->comm,
                             destination_id,
                             CC_MESSAGE_TYPE_RECEIVER,
                             json))
    {
      GError *error_ = g_error_new (CC_ERROR,
                                    CC_ERROR_MESSAGE_SEND_FAILED,
                                    "Failed to send the app availability message");
      g_warning ("CcCtrl: %s", error_->message);
      cc_ctrl_close_connection (ctrl, error_);
      return FALSE;
    }

  return TRUE;
}

/* Best-effort BCP-47 language tag from the user's locale (e.g. "en_US.UTF-8" ->
 * "en-US") for the Cast LAUNCH "language" field, so the receiver app can match
 * the user's language. Falls back to "en-US". */
static gchar *
cc_ctrl_language_tag (void)
{
  const gchar * const *names = g_get_language_names ();

  for (guint i = 0; names && names[i]; i++)
    {
      if (g_strcmp0 (names[i], "C") == 0 || g_strcmp0 (names[i], "POSIX") == 0)
        continue;

      /* Drop any ".encoding"/"@modifier" suffix and normalise "_" -> "-". */
      g_auto(GStrv) parts = g_strsplit_set (names[i], ".@", 2);
      gchar *tag = g_strdelimit (g_strdup (parts[0]), "_", '-');

      if (*tag)
        return tag;
      g_free (tag);
    }

  return g_strdup ("en-US");
}

static gboolean
cc_ctrl_send_launch_app (CcCtrl *ctrl, gchar *appId)
{
  g_debug ("CcCtrl: Sending LAUNCH for app %s", appId);
  g_autofree gchar *language = cc_ctrl_language_tag ();
  gchar *json = cc_json_helper_build_string (
    "type", CC_JSON_TYPE_STRING, "LAUNCH",
    "language", CC_JSON_TYPE_STRING, language,
    "appId", CC_JSON_TYPE_STRING, appId,
    "requestId", CC_JSON_TYPE_INT, ctrl->request_id++,
    NULL);

  if (!cc_comm_send_request (&ctrl->comm,
                             CC_DEFAULT_RECEIVER_ID,
                             CC_MESSAGE_TYPE_RECEIVER,
                             json))
    {
      GError *error_ = g_error_new (CC_ERROR,
                                    CC_ERROR_MESSAGE_SEND_FAILED,
                                    "Failed to send launch app message");
      g_warning ("CcCtrl: %s", error_->message);
      cc_ctrl_close_connection (ctrl, error_);
      return FALSE;
    }

  return TRUE;
}

static gboolean
cc_ctrl_send_close_app (CcCtrl *ctrl, gchar *sessionId)
{
  g_debug ("CcCtrl: Sending STOP for session %s", sessionId);
  gchar *json = cc_json_helper_build_string (
    "type", CC_JSON_TYPE_STRING, "STOP",
    "sessionId", CC_JSON_TYPE_STRING, sessionId,
    "requestId", CC_JSON_TYPE_INT, ctrl->request_id++,
    NULL);

  if (!cc_comm_send_request (&ctrl->comm,
                             CC_DEFAULT_RECEIVER_ID,
                             CC_MESSAGE_TYPE_RECEIVER,
                             json))
    {
      GError *error_ = g_error_new (CC_ERROR,
                                    CC_ERROR_MESSAGE_SEND_FAILED,
                                    "Failed to send close app message");
      g_warning ("CcCtrl: %s", error_->message);
      cc_ctrl_close_connection (ctrl, error_);
      return FALSE;
    }

  return TRUE;
}

static gboolean
cc_ctrl_send_load (CcCtrl *ctrl, gchar *sessionId)
{
  guint port;
  CcMediaFactory *factory;

  g_return_val_if_fail (ctrl->http_server != NULL, FALSE);

  g_object_get (ctrl->http_server, "port", &port, NULL);
  factory = (CcMediaFactory *) ctrl->http_server;

  g_debug ("CcCtrl: Sending LOAD to session %s, port %u", sessionId, port);

  GArray *tracks = g_array_new (FALSE, FALSE, sizeof (JsonNode *));
  JsonNode *track_node = cc_json_helper_build_node (
    "trackContentType", CC_JSON_TYPE_STRING, content_types[cc_media_factory_profiles[factory->factory_profile].muxer],
    "trackId", CC_JSON_TYPE_INT, 1,
    "type", CC_JSON_TYPE_STRING, "VIDEO",
    NULL);

  g_array_append_val (tracks, track_node);

  g_autofree gchar *content_url = g_strdup_printf ("http://%s:%d/",
                                                   ctrl->comm.local_address,
                                                   port);
  gchar *json = cc_json_helper_build_string (
    "type", CC_JSON_TYPE_STRING, "LOAD",
    "media", CC_JSON_TYPE_OBJECT, cc_json_helper_build_node (
      "contentUrl", CC_JSON_TYPE_STRING, content_url,
      "streamType", CC_JSON_TYPE_STRING, "LIVE",
      "contentType", CC_JSON_TYPE_STRING, content_types[cc_media_factory_profiles[factory->factory_profile].muxer],
      NULL),
    "requestId", CC_JSON_TYPE_INT, ctrl->request_id++,
    NULL);

  if (!cc_comm_send_request (&ctrl->comm,
                             sessionId,
                             CC_MESSAGE_TYPE_MEDIA,
                             json))
    {
      GError *error_ = g_error_new (CC_ERROR,
                                    CC_ERROR_MESSAGE_SEND_FAILED,
                                    "Failed to send load app message");
      g_warning ("CcCtrl: %s", error_->message);
      cc_ctrl_close_connection (ctrl, error_);
      return FALSE;
    }

  return TRUE;
}

/* */

static gboolean
cc_ctrl_app_init (CcCtrl *ctrl, GError **error)
{
  g_debug ("CcCtrl: Initializing app connection for session %s", ctrl->session_id);

  if (ctrl->http_server == NULL)
    {
      g_set_error (error, CC_ERROR, CC_ERROR_APP_COMMUNICATION_FAILED,
                   "No HTTP server to stream from");
      return FALSE;
    }

  /* a new virtual connection for the app */
  if (!cc_ctrl_send_connect (ctrl, ctrl->session_id))
    return FALSE;

  /* start the server before we send a request to the Chromecast */
  if (!cc_http_server_start_server (ctrl->http_server, error))
    return FALSE;

  if (!cc_ctrl_send_load (ctrl, ctrl->session_id))
    return FALSE;

  ctrl->state = CC_CTRL_STATE_STREAMING;

  return TRUE;
}

/* Cast mirroring counterpart of cc_ctrl_app_init: open a virtual connection to
 * the mirroring app's transportId and hand off to cc-webrtc to send the OFFER.
 * Deliberately does NOT call cc_ctrl_send_load (no HTTP-muxed media path). */
static gboolean
cc_ctrl_mirror_init (CcCtrl *ctrl, const gchar *transport_id, GError **error)
{
  g_debug ("CcCtrl: Initializing Cast mirroring to transport %s", transport_id);

  /* a per-destination virtual connection to the app's transportId */
  if (!cc_ctrl_send_connect (ctrl, (gchar *) transport_id))
    return FALSE; /* send_connect already closed the connection */

  if (ctrl->webrtc == NULL)
    ctrl->webrtc = cc_webrtc_new ();

  if (!cc_webrtc_send_offer (ctrl, transport_id))
    {
      g_set_error (error, CC_ERROR, CC_ERROR_APP_COMMUNICATION_FAILED,
                   "Failed to send Cast mirroring OFFER to %s", transport_id);
      return FALSE;
    }

  ctrl->state = CC_CTRL_STATE_WEBRTC_OFFER_SENT;

  return TRUE;
}

/* HANDLE MESSAGE */

/* Read availability["<app_id>"] == "APP_AVAILABLE" from an object the reader is
 * already positioned on. Leaves the reader on the same object. */
static gboolean
cc_ctrl_read_availability (JsonReader *reader, const gchar *app_id)
{
  gboolean available = FALSE;

  if (json_reader_read_member (reader, app_id))
    available = (g_strcmp0 (json_reader_get_string_value (reader), "APP_AVAILABLE") == 0);
  json_reader_end_member (reader);

  return available;
}

static void
cc_ctrl_handle_get_app_availability (CcCtrl *ctrl, JsonReader *reader)
{
  gboolean mirror_available = FALSE;
  gboolean media_available = FALSE;

  /* A LAUNCH has already gone out (the AUTO pre-flight decided, or an earlier
   * reply/fallback launched the app): ignore any late or duplicate reply so it
   * cannot re-enter and send a second LAUNCH. */
  if (ctrl->state >= CC_CTRL_STATE_LAUNCH_SENT)
    return;

  if (!json_reader_read_member (reader, "availability"))
    {
      json_reader_end_member (reader);
      return;
    }

  mirror_available = cc_ctrl_read_availability (reader, CC_MIRROR_APP_ID);
  media_available = cc_ctrl_read_availability (reader, CC_APP_ID);

  json_reader_end_member (reader);   /* availability */

  /* AUTO pre-flight: this reply is the whole decision. Cancel the safety
   * timeout, pick the path and launch. */
  if (ctrl->state == CC_CTRL_STATE_AVAILABILITY_SENT)
    {
      g_clear_handle_id (&ctrl->availability_timeout_handle, g_source_remove);
      cc_ctrl_select_and_launch (ctrl, mirror_available, TRUE);
      return;
    }

  /* FORCE_ON/FORCE_OFF only reach here from the "foreign app open" branch: the
  * path is already fixed, so just launch the chosen app if it is available. */
  {
    const gchar *target_app = cc_ctrl_target_app_id (ctrl);
    gboolean app_available = ctrl->use_mirroring ? mirror_available : media_available;

    if (app_available && cc_ctrl_send_launch_app (ctrl, (gchar *) target_app))
      {
        ctrl->state = CC_CTRL_STATE_LAUNCH_SENT;
        cc_ctrl_arm_launch_watchdog (ctrl);
        return;
      }

    GError *error_ = g_error_new (CC_ERROR,
                                  CC_ERROR_APP_UNAVAILABLE,
                                  "%s app is not available on the Chromecast device",
                                  target_app);
    g_warning ("CcCtrl: %s", error_->message);
    cc_ctrl_close_connection (ctrl, error_);
  }
}

/* Is the session we adopted still among the receiver's open apps?
 *
 * @app_status is the JsonPath match for $.status.applications, so it arrives
 * wrapped: [ [ {app}, ... ] ]. Every app is checked, not just the first — the
 * receiver may have opened something else alongside (or instead of) ours. */
static gboolean
cc_ctrl_session_is_open (CcCtrl *ctrl, JsonNode *app_status)
{
  g_autoptr(JsonReader) reader = json_reader_new (app_status);
  gboolean found = FALSE;
  gint n_apps;

  if (!json_reader_read_element (reader, 0))
    {
      json_reader_end_element (reader);
      return FALSE;
    }

  n_apps = json_reader_count_elements (reader);

  for (gint i = 0; i < n_apps && !found; i++)
    {
      if (json_reader_read_element (reader, i))
        {
          if (json_reader_read_member (reader, "sessionId"))
            found = (g_strcmp0 (json_reader_get_string_value (reader),
                                ctrl->session_id) == 0);
          json_reader_end_member (reader);
        }
      json_reader_end_element (reader);
    }

  json_reader_end_element (reader);

  return found;
}

/* handler messages for received messages */
/* reports all the open apps (the relevant stuff) */
static void
cc_ctrl_handle_receiver_status (CcCtrl *ctrl, JsonParser *parser)
{
  g_autoptr(JsonNode) app_status = NULL;
  g_autoptr(JsonPath) path = json_path_new ();

  g_autofree gchar *parsed_payload = NULL;

  /* FIRST, before every early return below. The receiver reports its volume on
   * every RECEIVER_STATUS, and it broadcasts one unsolicited whenever its remote
   * changes the volume — but most of this function's early returns fire during
   * steady-state mirroring, which is exactly when that happens. */
  cc_ctrl_handle_volume (ctrl, parser);

  /* AUTO pre-flight in progress: the path is not decided yet and the only thing
   * we are waiting on is the GET_APP_AVAILABILITY reply. Ignore any receiver
   * status until the decision (and the resulting LAUNCH) has been made. */
  if (ctrl->state == CC_CTRL_STATE_AVAILABILITY_SENT)
    {
      g_debug ("CcCtrl: Ignoring RECEIVER_STATUS during availability pre-flight");
      return;
    }

  json_path_compile (path, "$.status.applications", NULL);
  app_status = json_path_match (path, json_parser_get_root (parser));

  g_autoptr(JsonGenerator) generator = json_generator_new ();
  json_generator_set_root (generator, app_status);

  parsed_payload = json_generator_to_data (generator, NULL);

  /* The session we adopted is no longer listed: the receiver ended it — it
   * stopped our app, or another app took the screen. Not every receiver sends a
   * CLOSE when it does this, so the status is the only notice we get, and
   * ignoring it left the mirror running against a receiver that had stopped
   * listening. The channel is healthy, so this is a normal end of session rather
   * than a failure. */
  if (ctrl->state >= CC_CTRL_STATE_APP_OPEN &&
      ctrl->session_id != NULL &&
      !cc_ctrl_session_is_open (ctrl, app_status))
    {
      g_message ("CcCtrl: the receiver ended our session (%s); stopping the stream",
                 ctrl->session_id);
      cc_ctrl_close_connection (ctrl, NULL);
      return;
    }

  /* applications key not found = []
   * applications key found but empty = [[]]
   */
  if (g_str_equal (parsed_payload, "[]") || g_str_equal (parsed_payload, "[[]]"))
    {
      g_debug ("CcCtrl: No apps open");
      /* Our app was never open (the check above covers the case where it was), so
       * this is a launch still in flight. */
      if (ctrl->state >= CC_CTRL_STATE_LAUNCH_SENT)
        return;

      if (!cc_ctrl_send_launch_app (ctrl, (gchar *) cc_ctrl_target_app_id (ctrl)))
        return;

      ctrl->state = CC_CTRL_STATE_LAUNCH_SENT;
      cc_ctrl_arm_launch_watchdog (ctrl);
      return;
    }

  /* one or more apps is/are open */
  g_autoptr(JsonReader) reader = json_reader_new (app_status);

  if (json_reader_read_element (reader, 0) && json_reader_read_element (reader, 0))
    {
      const gchar *target_app = cc_ctrl_target_app_id (ctrl);

      g_autofree gchar *appId = NULL;
      g_autofree gchar *sessionId = NULL;
      g_autofree gchar *transportId = NULL;

      if (json_reader_read_member (reader, "appId"))
        appId = g_strdup (json_reader_get_string_value (reader));
      json_reader_end_member (reader);

      if (json_reader_read_member (reader, "sessionId"))
        sessionId = g_strdup (json_reader_get_string_value (reader));
      json_reader_end_member (reader);

      /* transportId is only consumed on the Cast mirroring path (OFFER
       * destination); the default media path uses the sessionId. */
      if (json_reader_read_member (reader, "transportId"))
        transportId = g_strdup (json_reader_get_string_value (reader));
      json_reader_end_member (reader);

      if (appId == NULL || sessionId == NULL)
        return;

      g_debug ("CcCtrl: Session id for app %s: %s", appId, sessionId);

      if (g_strcmp0 (appId, target_app) == 0)
        {
          GError *error = NULL;

          /* The receiver emits several RECEIVER_STATUS updates as an app
           * starts. Initialise only on the first: re-running would leak
           * session_id and re-send CONNECT/LOAD (default) or a second OFFER
           * (mirroring). */
          if (ctrl->state >= CC_CTRL_STATE_APP_OPEN)
            return;

          g_debug ("CcCtrl: App is open");
          ctrl->state = CC_CTRL_STATE_APP_OPEN;
          /* The launched app opened: the liveness watchdog has done its job. */
          g_clear_handle_id (&ctrl->launch_timeout_handle, g_source_remove);
          ctrl->session_id = g_strdup (sessionId);

          /* Cast mirroring: negotiate over the webrtc namespace instead of
           * loading HTTP-muxed media. target_app is
           * CC_MIRROR_APP_ID here exactly when the mirror path was chosen. */
          if (ctrl->use_mirroring)
            {
              if (transportId == NULL)
                {
                  error = g_error_new (CC_ERROR,
                                       CC_ERROR_APP_COMMUNICATION_FAILED,
                                       "Mirroring app open but RECEIVER_STATUS has no transportId");
                  g_warning ("CcCtrl: %s", error->message);
                  cc_ctrl_close_connection (ctrl, error);
                  return;
                }

              if (!cc_ctrl_mirror_init (ctrl, transportId, &error))
                {
                  if (error)
                    {
                      g_warning ("CcCtrl: %s", error->message);
                      cc_ctrl_close_connection (ctrl, error);
                    }
                  return;
                }

              /* state is now WEBRTC_OFFER_SENT; await the ANSWER */
              return;
            }

          if (!cc_ctrl_app_init (ctrl, &error))
            {
              if (!error)
                {
                  error = g_error_new (CC_ERROR,
                                       CC_ERROR_APP_COMMUNICATION_FAILED,
                                       "Could not initialize \"%s\" app",
                                       target_app);
                }
              g_warning ("CcCtrl: %s", error->message);
              cc_ctrl_close_connection (ctrl, error);
              return;
            }

          ctrl->state = CC_CTRL_STATE_READY;
          return;
        }

      /* A LAUNCH has already gone out (the AUTO pre-flight decided, or the
       * foreign-app availability reply launched the target app): a transient
       * status still showing the previous app is nothing to act on. */
      if (ctrl->state >= CC_CTRL_STATE_LAUNCH_SENT)
        return;

      /* some other app is open, check if the target app is available */
      const gchar *probe_ids[] = { target_app };
      if (!cc_ctrl_send_get_app_availability (ctrl, CC_DEFAULT_RECEIVER_ID, probe_ids, 1))
        return;
    }
}

static void
cc_ctrl_handle_media_status (CcCtrl *ctrl, Cast__Channel__CastMessage *message, JsonReader *reader)
{
}

static void
cc_ctrl_handle_close (CcCtrl *ctrl, Cast__Channel__CastMessage *message)
{
  if (g_strcmp0 (message->source_id, CC_DEFAULT_RECEIVER_ID) == 0)
    {
      GError *error_ = g_error_new (CC_ERROR,
                                    CC_ERROR_HTTP_SERVER_LISTEN_FAILED,
                                    "Receiver closed the connection");
      g_warning ("CcCtrl: %s", error_->message);
      cc_ctrl_close_connection (ctrl, error_);
      return;
    }

  /* Cast mirroring: a CLOSE from the app transport mid-session means the
   * receiver ENDED mirroring — it stopped the app, on its own or because the
   * user did. Tear everything down (mirror factory, webrtc context, sink state).
   *
   * This must NOT go through cc_ctrl_error_close_connection_cb: that path
   * deliberately SURVIVES a lost cast channel while mirroring, on the assumption
   * the receiver is still rendering and only the TCP side died. Here the channel
   * is fine and the receiver is telling us the opposite — the session is over. A
   * socket dying and the receiver saying "I stopped" are not the same event, and
   * routing this through the survival path made us ignore it and keep pushing UDP
   * at a receiver that had stopped listening. */
  if (ctrl->state == CC_CTRL_STATE_WEBRTC_OFFER_SENT ||
      ctrl->state == CC_CTRL_STATE_MIRRORING)
    {
      GError *error_ = g_error_new (CC_ERROR,
                                    CC_ERROR_APP_COMMUNICATION_FAILED,
                                    "Receiver closed the mirroring session");
      g_warning ("CcCtrl: %s", error_->message);
      cc_ctrl_close_connection (ctrl, error_);
      return;
    }

  /* Our app closed after we adopted its session: the receiver ended it, like a
   * RECEIVER_STATUS no longer listing the session. Relaunching would leave a
   * fresh app on the TV that nothing connects to. */
  if (ctrl->state >= CC_CTRL_STATE_APP_OPEN)
    {
      g_message ("CcCtrl: the receiver closed our app; stopping the stream");
      cc_ctrl_close_connection (ctrl, NULL);
      return;
    }

  /* the app closed before it opened for us */
  g_debug ("CcCtrl: App sent a close message, launching again");
  cc_ctrl_send_launch_app (ctrl, (gchar *) cc_ctrl_target_app_id (ctrl));
}

void
cc_ctrl_handle_received_msg (gpointer                    userdata,
                             Cast__Channel__CastMessage *message)
{
  CcCtrl *ctrl = (CcCtrl *) userdata;

  GError *error_;

  g_autoptr(GError) error = NULL;
  g_autoptr(JsonParser) parser = NULL;
  g_autoptr(JsonReader) reader = NULL;
  CcReceivedMessageTypeEnum type;

  if (message->payload_utf8 == NULL)
    {
      g_warning ("CcCtrl: Received message with no payload");
      cc_json_helper_dump_message (message, TRUE);
      return;
    }

  parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, message->payload_utf8, -1, &error))
    {
      g_warning ("CcCtrl: Error parsing received messaage JSON: %s",
                 error ? error->message : "none");
      cc_json_helper_dump_message (message, TRUE);
      return;
    }

  reader = json_reader_new (json_parser_get_root (parser));
  type = cc_json_helper_get_message_type (message, reader);

  if (!(type == CC_REC_MSG_TYPE_PING || type == CC_REC_MSG_TYPE_PONG))
    {
      g_debug ("CcComm: Received message:");
      cc_json_helper_dump_message (message, FALSE);
    }

  switch (type)
    {
    case CC_REC_MSG_TYPE_RECEIVER_STATUS:
      cc_ctrl_handle_receiver_status (ctrl, parser);
      break;

    case CC_REC_MSG_TYPE_GET_APP_AVAILABILITY:
      cc_ctrl_handle_get_app_availability (ctrl, reader);
      break;

    case CC_REC_MSG_TYPE_LAUNCH_ERROR:
      error_ = g_error_new (CC_ERROR,
                            CC_ERROR_LAUNCH_ERROR_MSG_RECEIVED,
                            "Failed to launch app");
      g_warning ("CcCtrl: %s", error_->message);
      cc_ctrl_close_connection (ctrl, error_);
      break;

    /* more info on what each error code stands for are listed here:
       https://developers.google.com/cast/docs/web_receiver/error_codes */
    /* TODO: parse and return error code in error struct */
    case CC_REC_MSG_TYPE_ERROR:
      error_ = g_error_new (CC_ERROR,
                            CC_ERROR_ERROR_MSG_RECEIVED,
                            "Some error occurred");
      g_warning ("CcCtrl: %s", error_->message);
      cc_ctrl_close_connection (ctrl, error_);
      break;

    case CC_REC_MSG_TYPE_LOAD_FAILED:
      error_ = g_error_new (CC_ERROR,
                            CC_ERROR_LOAD_FAILED_MSG_RECEIVED,
                            "Media load failed");
      g_warning ("CcCtrl: %s", error_->message);
      cc_ctrl_close_connection (ctrl, error_);
      break;

    case CC_REC_MSG_TYPE_MEDIA_STATUS:
      cc_ctrl_handle_media_status (ctrl, message, reader);
      break;

    case CC_REC_MSG_TYPE_ANSWER:
      cc_webrtc_handle_answer (ctrl, message->payload_utf8);
      break;

    case CC_REC_MSG_TYPE_CAPABILITIES_RESPONSE:
      g_debug ("CcCtrl: Received CAPABILITIES_RESPONSE");
      break;

    case CC_REC_MSG_TYPE_PING:
      {
        /* The receiver heartbeats us too; leaving its PING unanswered gets the
         * whole cast channel closed a few seconds into a session. */
        g_autofree gchar *pong = cc_json_helper_build_string (
          "type", CC_JSON_TYPE_STRING, "PONG",
          NULL);

        if (!cc_comm_send_request (&ctrl->comm,
                                   message->source_id ? message->source_id :
                                   CC_DEFAULT_RECEIVER_ID,
                                   CC_MESSAGE_TYPE_PONG,
                                   pong))
          g_debug ("CcCtrl: Failed to answer the receiver's PING");
        break;
      }

    case CC_REC_MSG_TYPE_PONG:
      break;

    case CC_REC_MSG_TYPE_CLOSE:
      cc_ctrl_handle_close (ctrl, message);
      break;

    case CC_REC_MSG_TYPE_UNKNOWN:
    default:
      g_debug ("CcCtrl: Unknown message type");
      break;
    }
}

/* Forget what the receiver could do with its volume, and drop a coalesced send:
 * with the channel gone we cannot set its volume any more, so the caller must
 * take the gain back into PipeWire or the slider would go dead. */
static void
cc_ctrl_drop_volume (CcCtrl *ctrl)
{
  g_clear_handle_id (&ctrl->volume_send_handle, g_source_remove);
  ctrl->pending_dirty = FALSE;
  ctrl->vol.n_sent = 0;
  ctrl->vol.sent_until_us = 0;
  if (ctrl->vol.valid || ctrl->vol.caps != 0)
    {
      ctrl->vol.valid = FALSE;
      ctrl->vol.caps = 0;
      if (ctrl->closure->volume_caps_changed)
        ctrl->closure->volume_caps_changed (ctrl->closure->userdata, 0);
    }
}

static void
cc_ctrl_close_connection (CcCtrl *ctrl, GError *error)
{
  /* A send failing inside cc_ctrl_finish: the teardown is already running. */
  if (ctrl->finishing)
    {
      g_clear_error (&error);
      return;
    }

  /* avoid multiple calls */
  if (ctrl->state == CC_CTRL_STATE_ERROR)
    {
      g_debug ("CcCtrl: close_connection called but already in ERROR state");
      return;
    }

  g_debug ("CcCtrl: Closing connection, error=%s",
           error ? error->message : "none");

  /* Set state BEFORE calling callback to prevent recursion if the callback
   * triggers cc_ctrl_finish which would call cc_ctrl_send_disconnect */
  ctrl->state = CC_CTRL_STATE_ERROR;

  /* Stop the ping timer to prevent sending on a dead connection */
  g_clear_handle_id (&ctrl->ping_timeout_handle, g_source_remove);

  cc_ctrl_drop_volume (ctrl);

  /* Drop the AUTO pre-flight fallback timer if it is still pending */
  g_clear_handle_id (&ctrl->availability_timeout_handle, g_source_remove);

  /* Drop the post-LAUNCH liveness watchdog if it is still pending */
  g_clear_handle_id (&ctrl->launch_timeout_handle, g_source_remove);

  ctrl->closure->end_stream (ctrl->closure->userdata, error);
}

void
cc_ctrl_error_close_connection_cb (gpointer userdata, GError *error)
{
  CcCtrl *ctrl = (CcCtrl *) userdata;

  /* Once the mirror is running it lives on its own UDP session: the TCP cast
   * channel only carries heartbeat/status. Losing the channel mid-mirror (the
   * receiver closes or resets it — some do while busy rendering) must NOT tear
   * the stream down and leave the TV frozen on the last frame; drop the channel,
   * stop heartbeating, and let the mirror run. A later user stop skips the sends
   * (channel_lost), and the receiver exits on UDP silence. */
  if (ctrl->state == CC_CTRL_STATE_MIRRORING)
    {
      g_message ("CcCtrl: cast channel lost mid-mirroring (%s); continuing the UDP mirror without it",
                 error ? error->message : "no error");
      g_clear_handle_id (&ctrl->ping_timeout_handle, g_source_remove);
      ctrl->channel_lost = TRUE;
      cc_ctrl_drop_volume (ctrl);
      g_clear_error (&error);
      return;
    }

  cc_ctrl_close_connection (ctrl, error);
}

/* Ask the sink to build + wire the pipeline for the already-decided path
 * (ctrl->use_mirroring). Returns TRUE once it is built; on FALSE the caller must
 * stop — the connection has already been torn down.
 *
 * A build failure means a required codec is missing: the sink has populated its
 * missing-codec lists and moved to its own ERROR state to surface that. We must
 * NOT route this through cc_ctrl_close_connection -> end_stream, because that
 * resets the sink state and would stomp the ERROR before the UI/D-Bus sees it.
 * Just close the transport with cc_ctrl_finish (no end_stream callback). */
static gboolean
cc_ctrl_build_media_path (CcCtrl *ctrl)
{
  g_autoptr(GError) error = NULL;

  if (ctrl->closure->build_media_path == NULL)
    {
      /* No builder wired (should never happen): fall back to the generic
       * error-close so the connection does not dangle. */
      GError *error_ = g_error_new (CC_ERROR, CC_ERROR_GST_PIPELINE_CREATION_FAILED,
                                    "No media-path builder is configured");
      g_warning ("CcCtrl: %s", error_->message);
      cc_ctrl_close_connection (ctrl, error_);
      return FALSE;
    }

  if (ctrl->closure->build_media_path (ctrl->closure->userdata, ctrl->use_mirroring, &error))
    return TRUE;

  g_warning ("CcCtrl: Could not build the %s media path: %s",
             ctrl->use_mirroring ? "Cast mirroring" : "media receiver",
             error ? error->message : "unknown error");
  cc_ctrl_finish (ctrl);
  return FALSE;
}

/* AUTO pre-flight resolution: combine the receiver's mirror-app availability
 * with the local encoder capability, pick the path, have the sink build it and
 * launch the chosen app. Also the availability-timeout fallback (called with
 * mirror_available = FALSE, forcing the media receiver).
 *
 * @emit_unsupported_log gates the "receiver does not support Cast mirroring"
 * message so it is emitted only for a genuine unavailable decision (a real
 * GET_APP_AVAILABILITY reply), not the availability-timeout fallback — that path
 * logs its own timeout reason and does not actually know the receiver's support. */
static void
cc_ctrl_select_and_launch (CcCtrl  *ctrl,
                           gboolean mirror_available,
                           gboolean emit_unsupported_log)
{
  gboolean local_ok;

  local_ok = ctrl->closure->mirror_encoders_present != NULL &&
             ctrl->closure->mirror_encoders_present (ctrl->closure->userdata);
  ctrl->use_mirroring = mirror_available && local_ok;

  if (ctrl->use_mirroring)
    g_debug ("CcCtrl: receiver supports Cast mirroring; using the low-latency mirroring path");
  else if (!mirror_available)
    {
      if (emit_unsupported_log)
        g_debug ("CcCtrl: receiver does not support Cast mirroring; using the media receiver (higher latency)");
    }
  else
    g_debug ("CcCtrl: no Cast mirroring encoder is available; using the media receiver (higher latency)");

  if (!cc_ctrl_build_media_path (ctrl))
    return;

  if (!cc_ctrl_send_launch_app (ctrl, (gchar *) cc_ctrl_target_app_id (ctrl)))
    return;

  ctrl->state = CC_CTRL_STATE_LAUNCH_SENT;
  cc_ctrl_arm_launch_watchdog (ctrl);
}

static gboolean
cc_ctrl_availability_timeout_cb (gpointer userdata)
{
  CcCtrl *ctrl = (CcCtrl *) userdata;

  ctrl->availability_timeout_handle = 0;

  /* the reply already arrived (or we are tearing down): nothing to do */
  if (ctrl->state != CC_CTRL_STATE_AVAILABILITY_SENT)
    return G_SOURCE_REMOVE;

  g_debug ("CcCtrl: Cast mirroring availability probe timed out; using the media receiver (higher latency)");
  cc_ctrl_select_and_launch (ctrl, FALSE, FALSE);

  return G_SOURCE_REMOVE;
}

/* Post-LAUNCH liveness watchdog: a conforming receiver opens the app and emits
 * a RECEIVER_STATUS (state -> APP_OPEN) well within CC_LAUNCH_TIMEOUT_S. If it
 * has not, the LAUNCH went nowhere (e.g. an unknown appId silently dropped
 * without a LAUNCH_ERROR); fail rather than hang. */
static gboolean
cc_ctrl_launch_timeout_cb (gpointer userdata)
{
  CcCtrl *ctrl = (CcCtrl *) userdata;

  ctrl->launch_timeout_handle = 0;

  /* the app opened (or we are already tearing down): nothing to do */
  if (ctrl->state >= CC_CTRL_STATE_APP_OPEN)
    return G_SOURCE_REMOVE;

  GError *error_ = g_error_new (CC_ERROR,
                                CC_ERROR_APP_UNAVAILABLE,
                                "Receiver did not open the launched app within %d s",
                                CC_LAUNCH_TIMEOUT_S);
  g_warning ("CcCtrl: %s", error_->message);
  cc_ctrl_close_connection (ctrl, error_);

  return G_SOURCE_REMOVE;
}

void
cc_ctrl_handshake_completed (gpointer userdata)
{
  CcCtrl *ctrl = (CcCtrl *) userdata;
  CcMirroringPref pref;

  g_debug ("CcCtrl: TLS handshake completed");

  /* No AUTH: many third-party Cast devices don't implement the deviceauth
   * namespace and close the connection on an AUTH challenge. */
  if (!cc_ctrl_send_connect (ctrl, CC_DEFAULT_RECEIVER_ID))
    return;

  /* since all network write calls are synchronous */
  ctrl->state = CC_CTRL_STATE_CONNECTED;

  pref = cc_mirroring_preference ();

  if (pref == CC_MIRRORING_PREF_AUTO)
    {
      /* Pre-flight: probe BOTH apps and let the reply (or the safety timeout)
       * decide the path before anything is launched or built. This GET_APP_-
       * AVAILABILITY replaces the GET_STATUS that used to prime the keepalive,
       * so arm the ping here. */
      const gchar *probe_ids[] = { CC_MIRROR_APP_ID, CC_APP_ID };

      if (!cc_ctrl_send_get_app_availability (ctrl, CC_DEFAULT_RECEIVER_ID,
                                              probe_ids, G_N_ELEMENTS (probe_ids)))
        return;

      ctrl->state = CC_CTRL_STATE_AVAILABILITY_SENT;
      cc_ctrl_arm_ping (ctrl);
      ctrl->availability_timeout_handle =
        g_timeout_add_seconds (CC_AVAILABILITY_TIMEOUT_S,
                               cc_ctrl_availability_timeout_cb, ctrl);
      return;
    }

  /* FORCE_ON / FORCE_OFF: the path is fixed up front, so skip the probe/gate.
   * Build the pipeline now, then drive the original GET_STATUS -> RECEIVER_-
   * STATUS -> LAUNCH flow unchanged (this keeps the media-receiver path
   * byte-identical to before). */
  ctrl->use_mirroring = (pref == CC_MIRRORING_PREF_FORCE_ON);

  if (!cc_ctrl_build_media_path (ctrl))
    return;

  /* we can skip some message interchange if the app is already up */
  if (!cc_ctrl_send_get_status (ctrl, CC_DEFAULT_RECEIVER_ID))
    return;
}

static void
register_all_closures (CcCtrl *ctrl)
{
  CcCommClosure *comm_closure = (CcCommClosure *) g_malloc (sizeof (CcCommClosure));

  comm_closure->userdata = ctrl;
  comm_closure->message_received_cb = cc_ctrl_handle_received_msg;
  comm_closure->handshake_completed = cc_ctrl_handshake_completed;
  comm_closure->error_close_connection_cb = cc_ctrl_error_close_connection_cb;

  ctrl->comm.closure = comm_closure;
}

gboolean
cc_ctrl_connection_init (CcCtrl *ctrl, gchar *remote_address)
{
  g_autoptr(GError) error = NULL;

  g_debug ("CcCtrl: Initializing connection to %s", remote_address);

  /* The sink reuses this CcCtrl across streams. If a prior session did not
   * settle back to DISCONNECTED (e.g. it ended in ERROR), tear the residue down
   * here rather than aborting on a stale state. */
  if (ctrl->state != CC_CTRL_STATE_DISCONNECTED)
    cc_ctrl_finish (ctrl);

  register_all_closures (ctrl);

  if (!cc_comm_make_connection (&ctrl->comm, remote_address, &error))
    {
      if (error != NULL)
        g_warning ("CcCtrl: Failed to make connection to %s: %s", remote_address, error->message);
      else
        g_warning ("CcCtrl: Failed to make connection to %s", remote_address);
      return FALSE;
    }

  return TRUE;
}

void
cc_ctrl_finish (CcCtrl *ctrl)
{
  /* free the Cast mirroring negotiation context on every teardown path */
  g_clear_pointer (&ctrl->webrtc, cc_webrtc_free);

  /* Stop the Cast mirroring media sender on every teardown path: pipelines to
   * NULL and the UDP socket closed. The factory object itself is owned (and
   * freed) by the sink; this pointer is only borrowed. */
  if (ctrl->mirror_factory != NULL)
    {
      cc_mirror_factory_stop (ctrl->mirror_factory);
      ctrl->mirror_factory = NULL;
    }

  if (ctrl->state == CC_CTRL_STATE_DISCONNECTED)
    {
      /* A connection whose TLS handshake is still running has not left
       * DISCONNECTED yet: cancel the handshake and drop the transport. */
      if (ctrl->cancellable != NULL || ctrl->comm.con != NULL)
        {
          g_cancellable_cancel (ctrl->cancellable);
          g_clear_object (&ctrl->cancellable);
          ctrl->comm.cancellable = NULL;
          cc_comm_finish (&ctrl->comm);
          g_clear_pointer (&ctrl->comm.closure, g_free);
        }
      return;
    }

  g_debug ("CcCtrl: Finishing");
  ctrl->finishing = TRUE;

  g_clear_handle_id (&ctrl->ping_timeout_handle, g_source_remove);
  g_clear_handle_id (&ctrl->availability_timeout_handle, g_source_remove);
  g_clear_handle_id (&ctrl->launch_timeout_handle, g_source_remove);

  /* As in cc_ctrl_close_connection: with the channel gone a later desktop
   * volume change must not try to reach the receiver. */
  cc_ctrl_drop_volume (ctrl);

  /* On a clean teardown, gracefully close the app and the virtual connection
   * over the still-live connection. On the ERROR path the connection is already
   * dead, so skip those sends — but still tear the transport down and reset the
   * state below, so the CcCtrl (which the sink reuses across streams) is
   * connectable again rather than stuck in ERROR. */
  if (ctrl->state != CC_CTRL_STATE_ERROR && !ctrl->channel_lost)
    {
      if (ctrl->state >= CC_CTRL_STATE_APP_OPEN &&
          !cc_ctrl_send_close_app (ctrl, ctrl->session_id))
        g_warning ("CcCtrl: Error closing app");

      cc_ctrl_send_disconnect (ctrl, CC_DEFAULT_RECEIVER_ID);
    }

  g_clear_pointer (&ctrl->session_id, g_free);

  g_cancellable_cancel (ctrl->cancellable);
  g_clear_object (&ctrl->cancellable);
  ctrl->comm.cancellable = NULL;

  /* cleanup comm */
  cc_comm_finish (&ctrl->comm);
  g_clear_pointer (&ctrl->comm.closure, g_free);

  ctrl->channel_lost = FALSE;
  ctrl->finishing = FALSE;
  ctrl->state = CC_CTRL_STATE_DISCONNECTED;
}
