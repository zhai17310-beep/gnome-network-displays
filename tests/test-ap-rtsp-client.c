/* Unit tests for the AirPlay RTSP client's response parsing
 * (src/ap/ap-rtsp-client.c): what a receiver sends must not make it buffer
 * without bound.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <gio/gio.h>
#include <string.h>
#include "ap-rtsp-client.h"

typedef struct
{
  GSocketService    *service;
  GSocketConnection *peer;
  ApRtspClient      *client;
  gboolean           connected;
  gchar             *error;
  gint               status;
  gsize              body_len;
} Fixture;

static gboolean
incoming_cb (GSocketService *service, GSocketConnection *conn, GObject *source, Fixture *f)
{
  f->peer = g_object_ref (conn);
  return TRUE;
}

static void
connected_cb (gpointer user_data)
{
  ((Fixture *) user_data)->connected = TRUE;
}

static void
error_cb (gpointer user_data, const gchar *message)
{
  Fixture *f = user_data;

  g_free (f->error);
  f->error = g_strdup (message);
}

static void
reply_cb (gpointer user_data, int status, GHashTable *headers, const guint8 *body, gsize body_len)
{
  Fixture *f = user_data;

  f->status = status;
  f->body_len = body_len;
}

static void
fixture_setup (Fixture *f, gconstpointer data)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GInetAddress) lo = g_inet_address_new_loopback (G_SOCKET_FAMILY_IPV4);
  g_autoptr(GSocketAddress) addr = g_inet_socket_address_new (lo, 0);
  g_autoptr(GSocketAddress) bound = NULL;
  gint64 deadline;

  memset (f, 0, sizeof *f);
  f->service = g_socket_service_new ();
  g_socket_listener_add_address (G_SOCKET_LISTENER (f->service), addr,
                                 G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP,
                                 NULL, &bound, &error);
  g_assert_no_error (error);
  g_signal_connect (f->service, "incoming", G_CALLBACK (incoming_cb), f);

  f->client = ap_rtsp_client_new ("127.0.0.1",
                                  g_inet_socket_address_get_port (G_INET_SOCKET_ADDRESS (bound)));
  ap_rtsp_client_set_callbacks (f->client, connected_cb, error_cb, f);
  ap_rtsp_client_connect (f->client);

  deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
  while ((!f->connected || f->peer == NULL) && g_get_monotonic_time () < deadline)
    g_main_context_iteration (NULL, TRUE);
  g_assert_true (f->connected);
  g_assert_nonnull (f->peer);

  g_assert_true (ap_rtsp_client_request (f->client, "GET", "/info", NULL, NULL, NULL, 0,
                                         reply_cb, f));
}

static void
fixture_teardown (Fixture *f, gconstpointer data)
{
  ap_rtsp_client_free (f->client);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_clear_object (&f->peer);
  g_socket_service_stop (f->service);
  g_clear_object (&f->service);
  g_free (f->error);
}

static void
peer_send (Fixture *f, const gchar *bytes, gsize len)
{
  g_autoptr(GError) error = NULL;

  g_output_stream_write_all (g_io_stream_get_output_stream (G_IO_STREAM (f->peer)),
                             bytes, len, NULL, NULL, &error);
  g_assert_no_error (error);
}

static gboolean
timed_out_cb (gpointer user_data)
{
  *(gboolean *) user_data = TRUE;
  return G_SOURCE_REMOVE;
}

/* Until a reply or an error arrives. */
static void
wait_for_outcome (Fixture *f)
{
  gboolean timed_out = FALSE;
  guint id = g_timeout_add_seconds (5, timed_out_cb, &timed_out);

  while (f->status == 0 && f->error == NULL && !timed_out)
    g_main_context_iteration (NULL, TRUE);
  if (!timed_out)
    g_source_remove (id);
}

static void
test_reply (Fixture *f, gconstpointer data)
{
  const gchar *reply = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nContent-Length: 5\r\n\r\nhello";

  peer_send (f, reply, strlen (reply));
  wait_for_outcome (f);
  g_assert_null (f->error);
  g_assert_cmpint (f->status, ==, 200);
  g_assert_cmpuint (f->body_len, ==, 5);
}

static void
expect_malformed (Fixture *f)
{
  wait_for_outcome (f);
  g_assert_cmpstr (f->error, ==, "malformed response");
  g_assert_cmpint (f->status, ==, 0);
}

static void
test_negative_length (Fixture *f, gconstpointer data)
{
  const gchar *reply = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nContent-Length: -1\r\n\r\n";

  peer_send (f, reply, strlen (reply));
  expect_malformed (f);
}

static void
test_oversized_body (Fixture *f, gconstpointer data)
{
  const gchar *reply = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nContent-Length: 2000000\r\n\r\n";

  peer_send (f, reply, strlen (reply));
  expect_malformed (f);
}

static void
test_endless_header (Fixture *f, gconstpointer data)
{
  g_autoptr(GString) flood = g_string_new ("RTSP/1.0 200 OK\r\n");

  while (flood->len < 32 * 1024)
    g_string_append (flood, "X-Filler: yes\r\n");
  peer_send (f, flood->str, flood->len);
  expect_malformed (f);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add ("/ap/rtsp-client/reply", Fixture, NULL,
              fixture_setup, test_reply, fixture_teardown);
  g_test_add ("/ap/rtsp-client/negative-length", Fixture, NULL,
              fixture_setup, test_negative_length, fixture_teardown);
  g_test_add ("/ap/rtsp-client/oversized-body", Fixture, NULL,
              fixture_setup, test_oversized_body, fixture_teardown);
  g_test_add ("/ap/rtsp-client/endless-header", Fixture, NULL,
              fixture_setup, test_endless_header, fixture_teardown);

  return g_test_run ();
}
