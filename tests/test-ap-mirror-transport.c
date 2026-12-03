/* Unit tests for the AirPlay mirror data channel's send queue
 * (src/ap/ap-mirror-transport.c): it must not grow without bound behind a
 * receiver that stops reading, and must resume only at an IDR.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <gio/gio.h>
#include <string.h>
#include "ap-mirror-transport.h"

typedef struct
{
  GSocketService    *service;
  GSocketConnection *peer;
  guint16            port;
  ApMirrorTransport *transport;
  GCancellable      *cancel;
  guint8             rbuf[65536];
  gboolean           reading;
} Fixture;

static gboolean
incoming_cb (GSocketService    *service,
             GSocketConnection *conn,
             GObject           *source,
             Fixture           *f)
{
  f->peer = g_object_ref (conn);
  return TRUE;
}

static void
read_cb (GObject *src, GAsyncResult *res, gpointer data)
{
  Fixture *f = data;
  gssize n = g_input_stream_read_finish (G_INPUT_STREAM (src), res, NULL);

  if (n > 0)
    g_input_stream_read_async (G_INPUT_STREAM (src), f->rbuf, sizeof f->rbuf,
                               G_PRIORITY_DEFAULT, f->cancel, read_cb, f);
  else
    f->reading = FALSE;
}

static void
start_draining (Fixture *f)
{
  f->reading = TRUE;
  g_input_stream_read_async (g_io_stream_get_input_stream (G_IO_STREAM (f->peer)),
                             f->rbuf, sizeof f->rbuf, G_PRIORITY_DEFAULT, f->cancel,
                             read_cb, f);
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
  f->cancel = g_cancellable_new ();
  f->service = g_socket_service_new ();
  g_socket_listener_add_address (G_SOCKET_LISTENER (f->service), addr,
                                 G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP,
                                 NULL, &bound, &error);
  g_assert_no_error (error);
  f->port = g_inet_socket_address_get_port (G_INET_SOCKET_ADDRESS (bound));
  g_signal_connect (f->service, "incoming", G_CALLBACK (incoming_cb), f);

  f->transport = ap_mirror_transport_new ("127.0.0.1", f->port, 1,
                                          AP_MIRROR_ENC_NONE, NULL, 0);
  ap_mirror_transport_connect (f->transport);

  deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
  while ((!ap_mirror_transport_is_ready (f->transport) || f->peer == NULL) &&
         g_get_monotonic_time () < deadline)
    g_main_context_iteration (NULL, TRUE);
  g_assert_true (ap_mirror_transport_is_ready (f->transport));
  g_assert_nonnull (f->peer);
}

static void
fixture_teardown (Fixture *f, gconstpointer data)
{
  ap_mirror_transport_free (f->transport);
  g_cancellable_cancel (f->cancel);
  while (f->reading)
    g_main_context_iteration (NULL, TRUE);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_clear_object (&f->cancel);
  g_clear_object (&f->peer);
  g_socket_service_stop (f->service);
  g_clear_object (&f->service);
}

/* One access unit: a start code, a NAL header of @nal_type, then @size bytes
 * that contain no start code. */
static GByteArray *
make_au (guint8 nal_type, gsize size)
{
  GByteArray *au = g_byte_array_sized_new (size + 5);
  guint8 head[5] = { 0, 0, 0, 1, (guint8) (0x60 | nal_type) };

  g_byte_array_append (au, head, sizeof head);
  g_byte_array_set_size (au, size + 5);
  memset (au->data + 5, 0xab, size);
  return au;
}

static gboolean
push_au (Fixture *f, guint8 nal_type, gsize size)
{
  g_autoptr(GByteArray) au = make_au (nal_type, size);

  return ap_mirror_transport_send_au (f->transport, au->data, au->len, 0);
}

static void
test_resync (Fixture *f, gconstpointer data)
{
  start_draining (f);

  g_assert_true (push_au (f, 5, 1000));
  g_assert_true (push_au (f, 1, 1000));

  ap_mirror_transport_resync (f->transport);
  g_assert_false (push_au (f, 1, 1000));
  g_assert_false (push_au (f, 1, 1000));
  g_assert_true (push_au (f, 5, 1000));
  g_assert_true (push_au (f, 1, 1000));
}

static void
test_stalled_receiver (Fixture *f, gconstpointer data)
{
  const gsize frame = 1024 * 1024;
  gboolean dropped = FALSE;
  gint64 deadline;

  /* The peer reads nothing: once the socket buffers are full, frames pile up
   * in the transport until it starts dropping them. */
  for (guint i = 0; i < 128 && !dropped; i++)
    {
      dropped = !push_au (f, i == 0 ? 5 : 1, frame);
      while (g_main_context_iteration (NULL, FALSE))
        ;
    }
  g_assert_true (dropped);

  /* Still backed up: not even an IDR gets through. */
  g_assert_false (push_au (f, 5, frame));

  /* Once the receiver catches up, the stream resumes at an IDR, not before. */
  start_draining (f);
  deadline = g_get_monotonic_time () + 10 * G_USEC_PER_SEC;
  while (!push_au (f, 5, 1000))
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      g_main_context_iteration (NULL, TRUE);
    }
  g_assert_true (push_au (f, 1, 1000));
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add ("/ap/mirror-transport/resync", Fixture, NULL,
              fixture_setup, test_resync, fixture_teardown);
  g_test_add ("/ap/mirror-transport/stalled-receiver", Fixture, NULL,
              fixture_setup, test_stalled_receiver, fixture_teardown);

  return g_test_run ();
}
