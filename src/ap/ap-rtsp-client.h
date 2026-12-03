/* ap-rtsp-client.h — async RTSP/1.0 client for the AirPlay protocol control channel
 *
 * A GLib/Gio async RTSP client for the AirPlay protocol control channel: it speaks
 * the AirPlay protocol control protocol ("METHOD url RTSP/1.0" requests with a CSeq,
 * matched to replies), over a plain GSocketConnection. After pairing an AEAD
 * block cipher can be installed (a later phase); until then the channel is
 * plaintext, which is what GET /info and pair-setup/pair-verify use.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib.h>
#include <gio/gio.h>
#include "ap-cipher.h"

G_BEGIN_DECLS

typedef struct _ApRtspClient ApRtspClient;

/* Reply to a request. @headers maps header name -> value (both owned by the
 * client, valid only for the call). @body is the response body (may be NULL). */
typedef void (*ApRtspReplyFunc) (gpointer      user_data,
                                 int           status,
                                 GHashTable   *headers,
                                 const guint8 *body,
                                 gsize         body_len);

typedef void (*ApRtspConnectedFunc) (gpointer user_data);
typedef void (*ApRtspErrorFunc) (gpointer     user_data,
                                 const gchar *message);

ApRtspClient *ap_rtsp_client_new (const gchar *host,
                                  guint16      port);
void ap_rtsp_client_free (ApRtspClient *self);

void ap_rtsp_client_set_callbacks (ApRtspClient       *self,
                                   ApRtspConnectedFunc connected,
                                   ApRtspErrorFunc     error,
                                   gpointer            user_data);

/* Begin an asynchronous connect; the connected or error callback fires. */
void ap_rtsp_client_connect (ApRtspClient *self);

gboolean ap_rtsp_client_is_connected (ApRtspClient *self);

/* rtsp://<local-ip>/<session-id>, valid once connected; used as the request
 * URL for the session-scoped methods (SETUP/RECORD). */
const gchar *ap_rtsp_client_get_url (ApRtspClient *self);
const gchar *ap_rtsp_client_get_local_ip (ApRtspClient *self);

/* Install the control-channel AEAD cipher derived after pairing. The client
 * takes ownership; subsequent requests are encrypted and responses decrypted,
 * and the request line switches to HTTP/1.1 (as Apple's clients do). */
void ap_rtsp_client_set_cipher (ApRtspClient *self,
                                ApCipher     *cipher);

/* Send a request. @headers (may be NULL) is a name->value map added verbatim;
 * CSeq is added automatically. @body (may be NULL) is sent with the given
 * content_type. The reply callback fires when the matching response arrives.
 * Returns TRUE if queued. */
gboolean ap_rtsp_client_request (ApRtspClient   *self,
                                 const gchar    *method,
                                 const gchar    *url,
                                 GHashTable     *headers,
                                 const gchar    *content_type,
                                 const guint8   *body,
                                 gsize           body_len,
                                 ApRtspReplyFunc reply,
                                 gpointer        user_data);

G_END_DECLS
