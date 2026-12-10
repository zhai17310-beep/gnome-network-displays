/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <string.h>
#include "../src/wfd/wfd-client.h"

/* The reply of a sink to the M3 query:
 * one H.264 codec, AAC audio and the ports it receives on. */
#define M3_REPLY \
        "wfd_video_formats: 00 00 01 01 00000081 00000000 00000000 00 0000 0000 00 none none\r\n" \
        "wfd_audio_codecs: AAC 00000001 00\r\n" \
        "wfd_client_rtp_ports: RTP/AVP/UDP;unicast 19000 19001 mode=play\r\n"

typedef struct
{
  GstRTSPMethod last_method;
  guint         configure_count;
  GstCaps      *source_caps;
} Exchange;

static gboolean
record_request (GstRTSPClient  *client,
                GstRTSPMessage *message,
                gboolean        close,
                gpointer        user_data)
{
  Exchange *exchange = user_data;
  GstRTSPMethod method;

  if (gst_rtsp_message_get_type (message) != GST_RTSP_MESSAGE_REQUEST)
    return TRUE;

  gst_rtsp_message_parse_request (message, &method, NULL, NULL);
  exchange->last_method = method;
  return TRUE;
}

static void
record_source_caps (WfdClient *client, GstCaps *caps, Exchange *exchange)
{
  exchange->configure_count++;
  gst_caps_replace (&exchange->source_caps, caps);
}

/* Gives the client a TCP connection to a peer playing the sink,
 * so that it can build the presentation URL it sends in M4. */
static GSocket *
connect_sink (WfdClient *client)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GInetAddress) loopback = g_inet_address_new_loopback (G_SOCKET_FAMILY_IPV4);
  g_autoptr(GSocketAddress) any_port = g_inet_socket_address_new (loopback, 0);
  g_autoptr(GSocketAddress) source_address = NULL;
  g_autoptr(GSocketAddress) sink_address = NULL;
  g_autoptr(GSocket) listener = NULL;
  g_autoptr(GSocket) accepted = NULL;
  g_autoptr(GSocket) sink = NULL;
  GstRTSPConnection *connection = NULL;

  listener = g_socket_new (G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, &error);
  g_assert_no_error (error);
  g_socket_bind (listener, any_port, TRUE, &error);
  g_assert_no_error (error);
  g_socket_listen (listener, &error);
  g_assert_no_error (error);
  source_address = g_socket_get_local_address (listener, &error);
  g_assert_no_error (error);

  sink = g_socket_new (G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, &error);
  g_assert_no_error (error);
  g_socket_connect (sink, source_address, NULL, &error);
  g_assert_no_error (error);
  sink_address = g_socket_get_local_address (sink, &error);
  g_assert_no_error (error);

  accepted = g_socket_accept (listener, NULL, &error);
  g_assert_no_error (error);

  g_assert_cmpint (gst_rtsp_connection_create_from_socket (accepted, "127.0.0.1",
                                                           g_inet_socket_address_get_port (G_INET_SOCKET_ADDRESS (sink_address)),
                                                           NULL, &connection), ==, GST_RTSP_OK);
  g_assert_true (gst_rtsp_client_set_connection (GST_RTSP_CLIENT (client), connection));

  return g_steal_pointer (&sink);
}

static void
receive_response (WfdClient *client, const gchar *body)
{
  GstRTSPMessage response = { 0 };

  gst_rtsp_message_init_response (&response, GST_RTSP_STS_OK, "OK", NULL);
  if (body)
    gst_rtsp_message_set_body (&response, (const guint8 *) body, strlen (body));
  gst_rtsp_client_handle_message (GST_RTSP_CLIENT (client), &response);
  gst_rtsp_message_unset (&response);
}

static void
receive_request (WfdClient *client, GstRTSPMethod method)
{
  GstRTSPMessage request = { 0 };

  gst_rtsp_message_init_request (&request, method, "*");
  gst_rtsp_client_handle_message (GST_RTSP_CLIENT (client), &request);
  gst_rtsp_message_unset (&request);
}

static void
drain (void)
{
  while (g_main_context_iteration (NULL, FALSE))
    ;
}

static void
configure_source_emitted_on_format_selection (void)
{
  g_autoptr(WfdClient) client = wfd_client_new ();
  g_autoptr(GSocket) sink = connect_sink (client);
  GstStructure *structure;
  Exchange exchange = { 0 };
  GLogLevelFlags fatal_mask;
  gint width = 0;
  gint height = 0;
  gint rate_numerator = 0;
  gint rate_denominator = 0;

  gst_rtsp_client_set_send_func (GST_RTSP_CLIENT (client), record_request, &exchange, NULL);
  g_signal_connect (client, "configure-source", G_CALLBACK (record_source_caps), &exchange);

  /* M1 asks whether the sink speaks WFD; M2 is the sink's own OPTIONS,
   * after which the source queries the sink's parameters with M3. */
  wfd_client_query_support (client);
  receive_response (client, NULL);
  receive_request (client, GST_RTSP_OPTIONS);
  drain ();
  g_assert_cmpint (exchange.last_method, ==, GST_RTSP_GET_PARAMETER);
  g_assert_cmpuint (exchange.configure_count, ==, 0);

  /* The source selects the format from the reply,
   * long before the sink asks for the media with SETUP.
   * Resolution selection is disabled,
   * so selecting the format warns that it falls back to Full HD;
   * that warning is not what this test checks. */
  fatal_mask = g_log_set_always_fatal (G_LOG_LEVEL_CRITICAL);
  receive_response (client, M3_REPLY);
  g_log_set_always_fatal (fatal_mask);

  g_assert_cmpuint (exchange.configure_count, ==, 1);
  structure = gst_caps_get_structure (exchange.source_caps, 0);
  g_assert_true (gst_structure_get_int (structure, "width", &width));
  g_assert_true (gst_structure_get_int (structure, "height", &height));
  g_assert_true (gst_structure_get_fraction (structure, "max-framerate", &rate_numerator, &rate_denominator));
  g_assert_cmpint (width, ==, 1920);
  g_assert_cmpint (height, ==, 1080);
  g_assert_cmpint (rate_numerator, ==, 30);
  g_assert_cmpint (rate_denominator, ==, 1);

  /* M4 tells the sink the selected format. */
  drain ();
  g_assert_cmpint (exchange.last_method, ==, GST_RTSP_SET_PARAMETER);

  gst_caps_unref (exchange.source_caps);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  gst_init (&argc, &argv);
  g_test_add_func ("/wfd-client/configure-source/emitted-on-format-selection",
                   configure_source_emitted_on_format_selection);
  return g_test_run ();
}
