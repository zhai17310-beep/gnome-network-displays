/* cc-ctrl.h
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

#pragma once

#include <glib-object.h>
#include "cc-comm.h"
#include "cc-json-helper.h"
#include "cc-common.h"
#include "cc-http-server.h"

G_BEGIN_DECLS

typedef enum {
  CC_CTRL_STATE_DISCONNECTED,
  CC_CTRL_STATE_CONNECTED,
  CC_CTRL_STATE_AVAILABILITY_SENT, /* AUTO pre-flight: GET_APP_AVAILABILITY sent, awaiting reply */
  CC_CTRL_STATE_LAUNCH_SENT,
  CC_CTRL_STATE_APP_OPEN,
  CC_CTRL_STATE_READY,
  CC_CTRL_STATE_STREAMING,
  CC_CTRL_STATE_WEBRTC_OFFER_SENT, /* Cast mirroring: OFFER sent, awaiting ANSWER */
  CC_CTRL_STATE_MIRRORING,         /* Cast mirroring: ANSWER accepted (negotiated) */
  CC_CTRL_STATE_ERROR,
} CcCtrlState;

/* Opaque Cast mirroring negotiation context (see cc-webrtc.h). */
typedef struct _CcWebrtc CcWebrtc;

/* Opaque Cast mirroring media sender (see cc-mirror-factory.h). */
typedef struct _CcMirrorFactory CcMirrorFactory;

struct _CcCtrlClosure
{
  gpointer userdata;
  void     (*end_stream) (gpointer userdata,
                          GError  *error);

  /* Cast Streaming pre-flight (AUTO): does this host have the local encoders the
   * mirror path requires (vp8enc)? opusenc is optional (video-only). Used only
   * to decide the path; may be NULL (treated as "no mirror encoders"). */
  gboolean (*mirror_encoders_present) (gpointer userdata);

  /* Build and wire the media pipeline for the selected path once it is known.
   * @use_mirroring TRUE -> the Cast Streaming mirror factory; FALSE -> the
   * HTTP-muxed media receiver factory. The sink attaches the same
   * create-source / create-audio-source bins to whichever factory it builds and
   * stores it on the ctrl (http_server / mirror_factory). On a missing required
   * codec it populates its missing-codec lists, moves to its ERROR state and
   * returns FALSE with @error set (the ctrl then tears the connection down). */
  gboolean (*build_media_path) (gpointer userdata,
                                gboolean use_mirroring,
                                GError **error);
};

typedef struct _CcCtrlClosure CcCtrlClosure;

struct _CcCtrl
{
  /*< public >*/
  CcComm        comm;
  CcHttpServer *http_server;
  /* Cast mirroring media sender; NULL on the default media path. Owned by the
   * sink (like http_server) — this pointer is borrowed, started by
   * cc-webrtc-session when the ANSWER lands and stopped in cc_ctrl_finish. */
  CcMirrorFactory *mirror_factory;
  GCancellable    *cancellable;
  CcCtrlClosure   *closure;

  /*< private >*/
  CcCtrlState state;
  gchar      *session_id;
  guint       request_id;
  guint       ping_timeout_handle;
  /* Post-LAUNCH liveness watchdog: armed at every successful LAUNCH, fails the
   * connection if the app never opens (a non-conforming receiver that silently
   * ignores an unknown appId). Cleared once the app opens and in finish. */
  guint launch_timeout_handle;

  /* Resolved media path: TRUE once the Cast Streaming mirror path has been
   * chosen (FORCE_ON, or AUTO after the pre-flight), FALSE for the media
   * receiver. Determines which app id is launched and adopted. */
  gboolean use_mirroring;
  /* AUTO pre-flight: fires if the GET_APP_AVAILABILITY reply never arrives, so
   * we fall back to the media receiver instead of hanging. */
  guint availability_timeout_handle;

  /* Cast mirroring (Cast Streaming) negotiation state; NULL on the default
   * media path. Created when the mirroring app opens, freed in cc_ctrl_finish. */
  CcWebrtc *webrtc;

  /* TRUE once the cast channel died mid-mirror and the mirror carried on: the
   * stop must not try to send over it. */
  gboolean channel_lost;
  /* TRUE inside cc_ctrl_finish: a send failing there must not start another
   * teardown. */
  gboolean finishing;
};

typedef struct _CcCtrl CcCtrl;

/* public functions */
gboolean cc_ctrl_connection_init (CcCtrl *ctrl,
                                  gchar  *remote_address);
void cc_ctrl_send_media_request (CcCtrl *ctrl);
void cc_ctrl_finish (CcCtrl *ctrl);

/* Tear the connection down with @error (state -> ERROR, notifies the sink).
 * Exposed so the Cast mirroring negotiator (cc-webrtc) can fail gracefully. */
void cc_ctrl_error_close_connection_cb (gpointer userdata,
                                        GError  *error);

G_END_DECLS
