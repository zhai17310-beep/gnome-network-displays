#include <gio/gio.h>
#include <gst/rtsp/gstrtspconnection.h>
#include <string.h>

#include "wfd-client.h"

static void
free_message (gpointer data)
{
  gst_rtsp_message_free (data);
}

static gboolean
capture_message (GstRTSPClient *client,
                 GstRTSPMessage *message,
                 gboolean close,
                 gpointer user_data)
{
  GstRTSPMessage *copy = NULL;

  g_assert_cmpint (gst_rtsp_message_copy (message, &copy), ==, GST_RTSP_OK);
  g_ptr_array_add (user_data, copy);
  return TRUE;
}

static void
drain_default_context (void)
{
  while (g_main_context_iteration (NULL, FALSE));
}

static GstRTSPStatusCode
run_pending_work_before_reply (GstRTSPClient *client,
                               GstRTSPContext *ctx,
                               gpointer user_data)
{
  /* Reproduce another context running GND's M3 idle before the RTSP
   * worker has queued its M2 response, without relying on thread timing. */
  drain_default_context ();
  return GST_RTSP_STS_OK;
}

static void
handle_options (GstRTSPClient *client, const gchar *cseq)
{
  GstRTSPMessage request = { 0 };

  gst_rtsp_message_init_request (&request, GST_RTSP_OPTIONS, "*");
  gst_rtsp_message_add_header (&request, GST_RTSP_HDR_CSEQ, cseq);
  gst_rtsp_message_add_header (&request, GST_RTSP_HDR_REQUIRE, "org.wfa.wfd1.0");
  g_assert_cmpint (gst_rtsp_client_handle_message (client, &request), ==, GST_RTSP_OK);
  gst_rtsp_message_unset (&request);
  drain_default_context ();
}

static void
assert_options_reply (GstRTSPMessage *message, const gchar *cseq)
{
  gchar *actual_cseq = NULL;
  gchar *methods = NULL;

  g_assert_cmpint (gst_rtsp_message_get_type (message), ==, GST_RTSP_MESSAGE_RESPONSE);
  g_assert_cmpint (message->type_data.response.code, ==, GST_RTSP_STS_OK);
  g_assert_cmpint (gst_rtsp_message_get_header (message, GST_RTSP_HDR_CSEQ,
                                              &actual_cseq, 0), ==, GST_RTSP_OK);
  g_assert_cmpstr (actual_cseq, ==, cseq);
  g_assert_cmpint (gst_rtsp_message_get_header (message, GST_RTSP_HDR_PUBLIC,
                                              &methods, 0), ==, GST_RTSP_OK);
  g_assert_nonnull (strstr (methods, "org.wfa.wfd1.0"));
}

static void
assert_m3 (GstRTSPMessage *message)
{
  guint8 *body = NULL;
  guint size = 0;

  g_assert_cmpint (gst_rtsp_message_get_type (message), ==, GST_RTSP_MESSAGE_REQUEST);
  g_assert_cmpint (message->type_data.request.method, ==, GST_RTSP_GET_PARAMETER);
  g_assert_cmpint (gst_rtsp_message_get_body (message, &body, &size), ==, GST_RTSP_OK);
  g_assert_cmpuint (size, >, 0);
  g_assert_nonnull (g_strstr_len ((gchar *) body, size, "wfd_video_formats"));
}

static void
options_before_m3 (gconstpointer data)
{
  gboolean coalesced = GPOINTER_TO_INT (data);
  g_autoptr(WfdClient) client = wfd_client_new ();
  g_autoptr(GPtrArray) messages = g_ptr_array_new_with_free_func (free_message);
  GstRTSPClient *rtsp = GST_RTSP_CLIENT (client);

  gst_rtsp_client_set_send_func (rtsp, capture_message, messages, NULL);
  g_signal_connect_after (rtsp, "pre-options-request",
                           G_CALLBACK (run_pending_work_before_reply), NULL);

  wfd_client_query_support (client);
  g_assert_cmpuint (messages->len, ==, 1);
  g_ptr_array_set_size (messages, 0);

  if (coalesced)
    {
      /* M1 response and M2 request supplied in one buffered TCP input.
       * Let GStreamer's real RTSP parser separate the two messages. */
      const gchar *input =
        "RTSP/1.0 200 OK\r\nCSeq: 1\r\n"
        "Public: org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER\r\n\r\n"
        "OPTIONS * RTSP/1.0\r\nCSeq: 6\r\n"
        "Require: org.wfa.wfd1.0\r\n\r\n";
      GstRTSPConnection *connection = NULL;
      g_autoptr(GError) error = NULL;
      g_autoptr(GSocketListener) listener = g_socket_listener_new ();
      g_autoptr(GSocketClient) dialer = g_socket_client_new ();
      g_autoptr(GSocketConnection) peer = NULL;
      g_autoptr(GSocketConnection) accepted = NULL;
      guint16 port = g_socket_listener_add_any_inet_port (listener, NULL, &error);

      g_assert_no_error (error);
      peer = g_socket_client_connect_to_host (dialer, "127.0.0.1", port, NULL, &error);
      g_assert_no_error (error);
      accepted = g_socket_listener_accept (listener, NULL, NULL, &error);
      g_assert_no_error (error);
      g_assert_cmpint (gst_rtsp_connection_create_from_socket (
        g_socket_connection_get_socket (accepted), "127.0.0.1", port,
        input, &connection), ==, GST_RTSP_OK);
      for (guint i = 0; i < 2; i++)
        {
          GstRTSPMessage message = { 0 };
          g_assert_cmpint (gst_rtsp_connection_receive_usec (
            connection, &message, G_USEC_PER_SEC), ==, GST_RTSP_OK);
          g_assert_cmpint (gst_rtsp_client_handle_message (rtsp, &message), ==, GST_RTSP_OK);
          gst_rtsp_message_unset (&message);
        }
      gst_rtsp_connection_free (connection);
    }
  else
    {
      GstRTSPMessage response = { 0 };
      gst_rtsp_message_init_response (&response, GST_RTSP_STS_OK, "OK", NULL);
      gst_rtsp_message_add_header (&response, GST_RTSP_HDR_CSEQ, "1");
      g_assert_cmpint (gst_rtsp_client_handle_message (rtsp, &response), ==, GST_RTSP_OK);
      gst_rtsp_message_unset (&response);
      handle_options (rtsp, "6");
    }

  drain_default_context ();
  g_assert_cmpuint (messages->len, ==, 2);
  assert_options_reply (g_ptr_array_index (messages, 0), "6");
  assert_m3 (g_ptr_array_index (messages, 1));

  /* A repeated OPTIONS must get a response without restarting negotiation. */
  handle_options (rtsp, "7");
  g_assert_cmpuint (messages->len, ==, 3);
  assert_options_reply (g_ptr_array_index (messages, 2), "7");
}

static void
normal_rtsp_options (void)
{
  g_autoptr(WfdClient) client = wfd_client_new ();
  g_autoptr(GPtrArray) messages = g_ptr_array_new_with_free_func (free_message);
  GstRTSPClient *rtsp = GST_RTSP_CLIENT (client);

  gst_rtsp_client_set_send_func (rtsp, capture_message, messages, NULL);
  g_signal_connect_after (rtsp, "pre-options-request",
                           G_CALLBACK (run_pending_work_before_reply), NULL);
  handle_options (rtsp, "1");
  g_assert_cmpuint (messages->len, ==, 1);
  assert_options_reply (g_ptr_array_index (messages, 0), "1");
}

int
main (int argc, char **argv)
{
  gst_init (&argc, &argv);
  g_test_init (&argc, &argv, NULL);
  g_test_add_data_func ("/wfd/rtsp/options-before-m3", GINT_TO_POINTER (FALSE), options_before_m3);
  g_test_add_data_func ("/wfd/rtsp/coalesced-options-before-m3", GINT_TO_POINTER (TRUE), options_before_m3);
  g_test_add_func ("/wfd/rtsp/normal-options", normal_rtsp_options);
  return g_test_run ();
}
