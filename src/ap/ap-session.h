/* ap-session.h — AirPlay 2 screen-mirror session orchestration
 *
 * Drives the full sender-side control flow against an AirPlay 2 receiver:
 *   connect RTSP -> HomeKit pair (verify with a stored identity, or pair-setup
 *   with an on-screen PIN) -> install the control cipher -> session SETUP (with
 *   an NTP timing responder) -> open the event channel -> stream SETUP (screen,
 *   type 110) -> RECORD -> open the ChaCha20-Poly1305 mirror data channel ->
 *   keep the session alive with periodic /feedback.
 *
 * The caller feeds encoded H.264 access units with ap_session_push_au();
 * the session stamps them on the mirror clock and hands them to the transport.
 * This encapsulates everything the standalone test harness did, so a sink only
 * has to supply the video source and map session state onto its own.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib.h>
#include <gio/gio.h>
#include "ap-pairing.h"

G_BEGIN_DECLS

typedef struct _ApSession ApSession;

typedef enum {
  AP_SESSION_INIT,
  AP_SESSION_CONNECTING,
  AP_SESSION_PAIRING,
  AP_SESSION_PAIR_WAIT_PIN,   /* holding for the on-screen code */
  AP_SESSION_SETUP,
  AP_SESSION_STREAMING,
  AP_SESSION_ERROR,
} ApSessionState;

/* Streaming is ready: push_au() will now deliver frames to the receiver. */
typedef void (*ApSessionReadyFunc)  (gpointer user_data);
typedef void (*ApSessionErrorFunc)  (gpointer     user_data,
                                     const gchar *message);
/* The receiver is showing a PIN and pairing is holding: the caller must obtain
 * the code (e.g. a UI prompt) and reply with ap_session_provide_pin(). */
typedef void (*ApSessionPinFunc)    (gpointer user_data);
/* A full pair-setup completed: persist @identity for future code-free reconnects. */
typedef void (*ApSessionPairedFunc) (gpointer              user_data,
                                     const ApPairIdentity *identity);
/* The receiver's display canvas from GET /info (best-effort; @fps is 0 — the
 * panel refresh rate is not a mirror-fps cap). Used to pick the Automatic
 * resolution; never fires when /info is unavailable. */
typedef void (*ApSessionDisplayFunc) (gpointer user_data,
                                      guint    width,
                                      guint    height,
                                      gdouble  fps);

ApSession *ap_session_new (const gchar *host,
                           guint16      port);
/* Stop the session (no further callbacks, connections closed) and drop the
 * creator's reference. */
void ap_session_free (ApSession *self);

/* For a thread that pushes frames: keeps the struct valid across the push. */
ApSession *ap_session_ref (ApSession *self);
void ap_session_unref (ApSession *self);

void ap_session_set_callbacks (ApSession          *self,
                               ApSessionReadyFunc  ready,
                               ApSessionErrorFunc  error,
                               ApSessionPinFunc    pin_required,
                               ApSessionPairedFunc paired,
                               gpointer            user_data);

/* Video was dropped and the encoder should produce an IDR soon. Called on the
 * session's main context. */
typedef void (*ApSessionKeyframeFunc) (gpointer user_data);

void ap_session_set_keyframe_cb (ApSession            *self,
                                 ApSessionKeyframeFunc cb,
                                 gpointer              user_data);

/* Optional: notified with the receiver's display size once GET /info replies,
 * before pairing. Set separately from set_callbacks so existing callers are
 * unaffected. */
void ap_session_set_display_cb (ApSession           *self,
                                ApSessionDisplayFunc display,
                                gpointer             user_data);

/* Output resolution written into the mirror stream's codec-data header. */
void ap_session_set_resolution (ApSession *self,
                                guint16    width,
                                guint16    height);

/* Whether the receiver takes volume changes. That is only knowable from a reply,
 * so it is probed rather than assumed: @supported is TRUE once the receiver
 * reports its volume (GET_PARAMETER) or accepts a SET_PARAMETER volume, FALSE
 * if it refuses one. The sink turns this into volume caps; on FALSE the gain
 * stays with PipeWire, so the slider still works. */
typedef void (*ApSessionVolumeCapsFunc) (gpointer user_data,
                                         gboolean supported);

void ap_session_set_volume_caps_cb (ApSession              *self,
                                    ApSessionVolumeCapsFunc caps,
                                    gpointer                user_data);

/* The receiver's own volume: its reply to the start-of-session probe, and every
 * change it pushes over the decrypted event channel (e.g. from its remote).
 * @level is the slider fraction 0..1. */
typedef void (*ApSessionVolumeFunc) (gpointer user_data,
                                     gdouble  level,
                                     gboolean muted);

void ap_session_set_volume_cb (ApSession          *self,
                               ApSessionVolumeFunc cb,
                               gpointer            user_data);

/* TRUE once the receiver has pushed its volume over the event channel: the
 * notify half of AirPlay protocol volume. The probe reply does not count. */
gboolean ap_session_receiver_pushes_volume (ApSession *self);

/* Set the receiver's volume. @level is the slider fraction 0..1. Held until the
 * session is streaming (RTSP SET_PARAMETER is only meaningful after RECORD) and
 * flushed once on entering it, so a slider moved while connecting is not lost. */
void ap_session_set_volume (ApSession *self,
                            gdouble    level,
                            gboolean   muted);

/* Provide a stored identity for code-free reconnect (pair-verify only). When
 * set, start() skips pair-setup and never raises pin_required. */
void ap_session_set_identity (ApSession            *self,
                              const ApPairIdentity *identity);

/* Begin the session (async). Progress is reported through the callbacks. */
void ap_session_start (ApSession *self);

/* Supply the on-screen PIN after a pin_required callback (persistent pairing). */
void ap_session_provide_pin (ApSession   *self,
                             const gchar *pin);

ApSessionState ap_session_get_state (ApSession *self);
gboolean ap_session_is_ready (ApSession *self);

/* Feed one Annex-B (start-code) H.264 access unit. Thread-safe: it may be called
 * from the GStreamer streaming thread; the buffer is copied and delivered on the
 * session's main context, stamped on the mirror clock. */
void ap_session_push_au (ApSession    *self,
                         const guint8 *annexb,
                         gsize         len,
                         guint64       capture_ntp);

/* Feed interleaved 44100/S16LE/stereo desktop PCM for the AirPlay protocol realtime
 * audio stream (a no-op until the audio stream is negotiated). */
void ap_session_push_audio (ApSession    *self,
                            const guint8 *pcm,
                            gsize         len,
                            guint64       capture_ntp);

G_END_DECLS
