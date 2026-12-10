/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "../src/wfd/wfd-media-factory.h"

static void
construct_refuses_media_without_source (void)
{
  g_autoptr(WfdMediaFactory) factory = wfd_media_factory_new ();
  g_autoptr(GstRTSPUrl) url = NULL;
  g_autoptr(GstRTSPMedia) media = NULL;

  g_assert_cmpint (gst_rtsp_url_parse ("rtsp://localhost:7236/wfd1.0", &url), ==, GST_RTSP_OK);

  /* Nothing answers "create-source", as once the sink has stopped streaming.
   * gst-rtsp-server reports the missing element and fails the request. */
  g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*No video source*");
  g_test_expect_message ("GStreamer-RTSP-Server", G_LOG_LEVEL_CRITICAL, "could not create element");
  media = gst_rtsp_media_factory_construct (GST_RTSP_MEDIA_FACTORY (factory), url);
  g_test_assert_expected_messages ();

  g_assert_null (media);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  gst_init (&argc, &argv);
  g_test_add_func ("/wfd-media-factory/construct/refuses-media-without-source",
                   construct_refuses_media_without_source);
  return g_test_run ();
}
