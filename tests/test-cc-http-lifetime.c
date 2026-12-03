/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Real Soup listener/request lifetime on loopback. */
#include <arpa/inet.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <gst/gst.h>
#include "cc/cc-http-server.h"

/* Inspect the instance owned by this test and drive late message delivery.
 * No production networking policy or peer filter is replaced. */
#include "../src/cc/cc-http-server.c"

typedef struct
{
  GMainContext      *context;
  GMainLoop         *loop;
  GThread           *thread;
  CcHttpServer      *server;
  SoupServer        *retained_soup;
  SoupServerMessage *message;
  guint              port;
  gint               ready, request_seen, wrote_headers, disposed, finalized, destroyed, late_done, streamed;
  gboolean           retain_soup;
  gboolean           destroy_in_headers;
  const gchar       *receiver;
} Fixture;

static void
wait_flag (gint *flag)
{
  gint64 end = g_get_monotonic_time () + 3 * G_USEC_PER_SEC;

  while (!g_atomic_int_get (flag) && g_get_monotonic_time () < end)
    g_usleep (1000);
  g_assert_true (g_atomic_int_get (flag));
}

static GstElement *
video_source (CcMediaFactory *factory, gpointer unused)
{
  (void) factory;
  (void) unused;
  GstElement *source = gst_element_factory_make ("videotestsrc", NULL);

  g_object_set (source, "is-live", TRUE, "pattern", 18, NULL);
  return gst_object_ref_sink (source);
}

/* Without an H.264 encoder the factory falls back to an audio-only profile,
 * which needs an audio source to build any pipeline at all. */
static GstElement *
audio_source (CcMediaFactory *factory, gpointer unused)
{
  (void) factory;
  (void) unused;
  GstElement *source = gst_element_factory_make ("audiotestsrc", NULL);

  g_object_set (source, "is-live", TRUE, "wave", 4 /* silence */, NULL);
  return gst_object_ref_sink (source);
}

static void
disposed (gpointer data, GObject *object)
{
  Fixture *f = data;

  (void) object;
  g_atomic_int_set (&f->disposed, TRUE);
}

/* Object data is released in g_object_finalize, after dispose. */
static void
finalized (gpointer data)
{
  Fixture *f = data;

  g_atomic_int_set (&f->finalized, TRUE);
}

static void
stream_started (CcHttpServer *server, Fixture *f)
{
  (void) server;
  g_atomic_int_inc (&f->streamed);
}

static void
headers_written (SoupServerMessage *message, Fixture *f)
{
  (void) message;
  g_atomic_int_set (&f->wrote_headers, TRUE);
}

/* Runs after wrote_headers_cb, which has queued the stream-started
 * notification on the server's context: drop the server before that
 * notification can be dispatched, and check that dispose cancels it. */
static void
destroy_after_headers (SoupServerMessage *message, Fixture *f)
{
  g_autoptr(GSource) pending = NULL;

  (void) message;
  if (!f->server)
    return;

  g_assert_nonnull (f->server->stream_started_source);
  pending = g_source_ref (f->server->stream_started_source);
  g_clear_object (&f->server);
  g_assert_true (g_source_is_destroyed (pending));
  g_atomic_int_set (&f->destroyed, TRUE);
}

static void
request_started (SoupServer *server, SoupServerMessage *message, Fixture *f)
{
  (void) server;
  if (!f->message)
    f->message = g_object_ref (message);
  g_signal_connect (message, "wrote-headers", G_CALLBACK (headers_written), f);
  if (f->destroy_in_headers)
    g_signal_connect_after (message, "wrote-headers", G_CALLBACK (destroy_after_headers), f);
  g_atomic_int_set (&f->request_seen, TRUE);
}

static gpointer
serve (gpointer data)
{
  Fixture *f = data;
  GStrv video = NULL, audio = NULL, muxer = NULL;

  g_autoptr(GError) error = NULL;
  f->context = g_main_context_new ();
  g_main_context_push_thread_default (f->context);
  f->loop = g_main_loop_new (f->context, FALSE);
  f->server = cc_http_server_new ((gchar *) (f->receiver ? f->receiver : "127.0.0.1"));
  /* The factory lookup also accepts the audio-only fallback, so the test runs
   * without an H.264 encoder too. */
  g_assert_true (cc_media_factory_lookup_encoders (CC_MEDIA_FACTORY (f->server), PROFILE_LAST,
                                                   &video, &audio, &muxer));
  g_strfreev (video);
  g_strfreev (audio);
  g_strfreev (muxer);
  cc_media_factory_set_resolution (CC_MEDIA_FACTORY (f->server), 160, 96, 15);
  g_signal_connect (f->server, "create-source", G_CALLBACK (video_source), NULL);
  g_signal_connect (f->server, "create-audio-source", G_CALLBACK (audio_source), NULL);
  g_signal_connect (f->server, "stream-started", G_CALLBACK (stream_started), f);
  g_object_weak_ref (G_OBJECT (f->server), disposed, f);
  g_object_set_data_full (G_OBJECT (f->server), "test-finalized", f, finalized);
  g_assert_true (cc_http_server_start_server (f->server, &error));
  g_assert_no_error (error);
  f->port = f->server->port;
  g_signal_connect (f->server->server, "request-started", G_CALLBACK (request_started), f);
  if (f->retain_soup)
    f->retained_soup = g_object_ref (f->server->server);
  g_atomic_int_set (&f->ready, TRUE);
  g_main_loop_run (f->loop);
  g_clear_object (&f->server);
  g_clear_object (&f->message);
  g_clear_object (&f->retained_soup);
  g_main_loop_unref (f->loop);
  g_main_context_pop_thread_default (f->context);
  g_main_context_unref (f->context);
  return NULL;
}

static Fixture *
fixture_new (gboolean retain_soup, gboolean destroy_in_headers)
{
  Fixture *f = g_new0 (Fixture, 1);

  f->retain_soup = retain_soup;
  f->destroy_in_headers = destroy_in_headers;
  f->thread = g_thread_new ("http-lifetime", serve, f);
  wait_flag (&f->ready);
  return f;
}

static gboolean
destroy_server (gpointer data)
{
  Fixture *f = data;

  g_clear_object (&f->server);
  g_atomic_int_set (&f->destroyed, TRUE);
  return G_SOURCE_REMOVE;
}

static void
fixture_destroy_server (Fixture *f)
{
  g_main_context_invoke (f->context, destroy_server, f);
  wait_flag (&f->destroyed);
  g_assert_true (g_atomic_int_get (&f->disposed));
  g_assert_true (g_atomic_int_get (&f->finalized));
}

static gboolean
quit_loop (gpointer data)
{
  Fixture *f = data;

  g_main_loop_quit (f->loop);
  return G_SOURCE_REMOVE;
}

static void
fixture_free (Fixture *f)
{
  g_main_context_invoke (f->context, quit_loop, f);
  g_thread_join (f->thread);
  g_free (f);
}

static int
connect_loopback (int family, guint port)
{
  struct sockaddr_storage storage = { 0 };
  struct sockaddr_in *address4 = (struct sockaddr_in *) &storage;
  struct sockaddr_in6 *address6 = (struct sockaddr_in6 *) &storage;
  struct timeval timeout = { 2, 0 };
  socklen_t length;
  int fd = socket (family, SOCK_STREAM, 0);

  if (fd < 0)
    return -1;

  if (family == AF_INET)
    {
      address4->sin_family = AF_INET;
      address4->sin_port = htons (port);
      address4->sin_addr.s_addr = htonl (INADDR_LOOPBACK);
      length = sizeof *address4;
    }
  else
    {
      address6->sin6_family = AF_INET6;
      address6->sin6_port = htons (port);
      address6->sin6_addr = in6addr_loopback;
      length = sizeof *address6;
    }

  if (connect (fd, (struct sockaddr *) &storage, length) < 0)
    {
      int saved = errno;
      close (fd);
      errno = saved;
      return -1;
    }
  setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
  return fd;
}

/* The tests need a working IPv4 loopback (not e.g. a fresh `unshare -n`). */
static gboolean
require_loopback (void)
{
  int fd = connect_loopback (AF_INET, 1);

  if (fd >= 0)
    close (fd);
  else if (errno == ENETUNREACH || errno == EADDRNOTAVAIL)
    {
      g_test_skip ("IPv4 loopback is not available");
      return FALSE;
    }
  return TRUE;
}

static int
request (Fixture *f, gboolean complete)
{
  int fd = connect_loopback (AF_INET, f->port);
  const char *text = complete ? "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n" : "GET / HTTP/1.1\r\nHost: localhost\r\n";

  g_assert_cmpint (fd, >=, 0);
  g_assert_cmpint (send (fd, text, strlen (text), 0), ==, strlen (text));
  if (complete)
    {
      char response[2048] = {0};
      g_assert_cmpint (recv (fd, response, sizeof response - 1, 0), >, 0);
      g_assert_true (g_str_has_prefix (response, "HTTP/1.1 200"));
      wait_flag (&f->wrote_headers);
    }
  return fd;
}

/* Whether whatever accepted a connection on our port is a CcHttpServer. */
static gboolean
answer_is_ours (int fd)
{
  const char *text = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
  char response[2048] = {0};

  if (send (fd, text, strlen (text), 0) < 0 ||
      recv (fd, response, sizeof response - 1, 0) <= 0)
    return FALSE;
  return strstr (response, "simple-httpd") != NULL;
}

/* soup_server_listen_all() listens on IPv4 and IPv6, so probe both. Returns
 * FALSE (and skips the test) if another process took the port meanwhile. */
static gboolean
assert_listener_closed (guint port)
{
  const int families[] = { AF_INET, AF_INET6 };

  for (guint i = 0; i < G_N_ELEMENTS (families); i++)
    {
      int fd = connect_loopback (families[i], port);
      gboolean ours;

      if (fd < 0)
        {
          /* No IPv6 loopback on this host. */
          if (families[i] == AF_INET6 &&
              (errno == EAFNOSUPPORT || errno == EADDRNOTAVAIL || errno == ENETUNREACH))
            continue;
          g_assert_cmpint (errno, ==, ECONNREFUSED);
          continue;
        }

      ours = answer_is_ours (fd);
      close (fd);
      g_assert_false (ours);
      g_test_skip ("Another process is listening on the released port");
      return FALSE;
    }
  return TRUE;
}

/* Read until the server closes the connection. */
static void
assert_closed_by_server (int fd)
{
  gint64 end = g_get_monotonic_time () + 3 * G_USEC_PER_SEC;
  char buffer[4096];
  ssize_t count;

  do
    count = recv (fd, buffer, sizeof buffer, 0);
  while (count > 0 && g_get_monotonic_time () < end);
  g_assert_true (count == 0 || (count < 0 && errno == ECONNRESET));
}

static void
listener_closed (void)
{
  if (!require_loopback ())
    return;

  for (guint i = 0; i < 4; i++)
    {
      Fixture *f = fixture_new (FALSE, FALSE);
      gboolean checked;

      fixture_destroy_server (f);
      checked = assert_listener_closed (f->port);
      fixture_free (f);
      if (!checked)
        return;
    }
}

static void
pending_client_closed (void)
{
  if (!require_loopback ())
    return;

  Fixture *f = fixture_new (TRUE, FALSE);
  int fd = request (f, FALSE);

  /* The incomplete request is active while its handler owner is released. */
  wait_flag (&f->request_seen);
  fixture_destroy_server (f);
  assert_closed_by_server (fd);
  assert_listener_closed (f->port);
  close (fd);
  fixture_free (f);
}

static gboolean
emit_late_headers (gpointer data)
{
  Fixture *f = data;

  g_signal_emit_by_name (f->message, "wrote-headers");
  g_atomic_int_set (&f->late_done, TRUE);
  return G_SOURCE_REMOVE;
}

static void
late_message (void)
{
  if (!require_loopback ())
    return;

  Fixture *f = fixture_new (TRUE, FALSE);
  int fd = request (f, TRUE);
  gint streamed;

  fixture_destroy_server (f);
  streamed = g_atomic_int_get (&f->streamed);

  /* A retained message emitting wrote-headers after the server is gone must
   * neither crash nor start a stream. */
  g_main_context_invoke (f->context, emit_late_headers, f);
  wait_flag (&f->late_done);
  g_usleep (100 * 1000);
  g_assert_cmpint (g_atomic_int_get (&f->streamed), ==, streamed);
  assert_listener_closed (f->port);
  close (fd);
  fixture_free (f);
}

static void
queued_notification (void)
{
  if (!require_loopback ())
    return;

  Fixture *f = fixture_new (TRUE, TRUE);
  int fd = request (f, TRUE);

  wait_flag (&f->destroyed);
  g_assert_true (g_atomic_int_get (&f->finalized));
  /* Give the server context a chance to dispatch anything left behind. */
  g_usleep (100 * 1000);
  g_assert_cmpint (g_atomic_int_get (&f->streamed), ==, 0);
  assert_listener_closed (f->port);
  close (fd);
  fixture_free (f);
}

static void
normal_request (void)
{
  if (!require_loopback ())
    return;

  Fixture *f = fixture_new (FALSE, FALSE);
  int fd = request (f, TRUE);

  wait_flag (&f->streamed);
  g_assert_cmpint (g_atomic_int_get (&f->streamed), ==, 1);
  fixture_destroy_server (f);
  /* The streamed socket belongs to multisocketsink, which closes it when the
   * pipeline stops. */
  assert_closed_by_server (fd);
  assert_listener_closed (f->port);
  close (fd);
  fixture_free (f);
}

/* Without any source to encode, starting the server reports an error instead
 * of aborting the process. */
static void
no_source_fails (void)
{
  g_autoptr(CcHttpServer) server = cc_http_server_new ("127.0.0.1");
  g_autoptr(GError) error = NULL;
  GStrv video = NULL, audio = NULL, muxer = NULL;

  if (!cc_media_factory_lookup_encoders (CC_MEDIA_FACTORY (server), PROFILE_AUDIO_VORBIS,
                                         &video, &audio, &muxer))
    {
      g_strfreev (video);
      g_strfreev (audio);
      g_strfreev (muxer);
      g_test_skip ("No Vorbis/WebM elements installed");
      return;
    }

  g_assert_false (cc_http_server_start_server (server, &error));
  g_assert_error (error, CC_ERROR, CC_ERROR_GST_PIPELINE_CREATION_FAILED);
  g_assert_null (CC_MEDIA_FACTORY (server)->pipeline);
}

/* Only the receiver being cast to may fetch the stream. */
static void
foreign_peer_refused (void)
{
  if (!require_loopback ())
    return;

  Fixture *f = g_new0 (Fixture, 1);
  const char *text = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
  char response[2048] = {0};
  int fd;

  f->receiver = "192.0.2.7";
  f->thread = g_thread_new ("http-lifetime", serve, f);
  wait_flag (&f->ready);
  fd = connect_loopback (AF_INET, f->port);
  g_assert_cmpint (fd, >=, 0);
  g_assert_cmpint (send (fd, text, strlen (text), 0), ==, strlen (text));
  g_assert_cmpint (recv (fd, response, sizeof response - 1, 0), >, 0);
  g_assert_true (g_str_has_prefix (response, "HTTP/1.1 403"));
  g_assert_cmpint (g_atomic_int_get (&f->streamed), ==, 0);
  close (fd);
  fixture_destroy_server (f);
  fixture_free (f);
}

static void
receiver_address_match (void)
{
  g_autoptr(CcHttpServer) server = cc_http_server_new ("127.0.0.1");
  const struct
  {
    const gchar *peer;
    gboolean     match;
  } cases[] = {
    { "127.0.0.1", TRUE },
    { "::ffff:127.0.0.1", TRUE },
    { "127.0.0.2", FALSE },
    { "::ffff:127.0.0.2", FALSE },
    { "::1", FALSE },
  };

  for (guint i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      g_autoptr(GInetAddress) peer = g_inet_address_new_from_string (cases[i].peer);

      g_assert_cmpint (cc_http_server_is_receiver (server, peer), ==, cases[i].match);
    }
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  gst_init (&argc, &argv);
  g_log_set_always_fatal (G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL);
  g_test_add_func ("/cc-http-lifetime/listener-closes", listener_closed);
  g_test_add_func ("/cc-http-lifetime/pending-client-closes", pending_client_closed);
  g_test_add_func ("/cc-http-lifetime/late-message-safe", late_message);
  g_test_add_func ("/cc-http-lifetime/queued-notification-cancelled", queued_notification);
  g_test_add_func ("/cc-http-lifetime/normal-request", normal_request);
  g_test_add_func ("/cc-http-lifetime/no-source-fails", no_source_fails);
  g_test_add_func ("/cc-http-lifetime/foreign-peer-refused", foreign_peer_refused);
  g_test_add_func ("/cc-http-lifetime/receiver-address-match", receiver_address_match);
  return g_test_run ();
}
