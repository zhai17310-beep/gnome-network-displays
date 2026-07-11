/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Snapping a (size, rate) pair to a mode the WFD tables can express. */
#include "wfd-video-codec.h"

static void
check_snap (gint w, gint h, gint rate, gboolean ok, gint want_rate)
{
  WfdResolution r = { w, h, rate, FALSE };

  g_assert_cmpint (wfd_video_codec_snap_resolution (&r), ==, ok);
  g_assert_cmpint (r.width, ==, w);
  g_assert_cmpint (r.height, ==, h);
  g_assert_cmpint (r.refresh_rate, ==, want_rate);
  g_assert_false (r.interlaced);
}

static void
test_snap (void)
{
  check_snap (1920, 1080, 60, TRUE, 60);   /* already a mode */
  check_snap (1920, 1080, 40, TRUE, 30);   /* 30 and 50 equally near: the lower */
  check_snap (1920, 1080, 48, TRUE, 50);
  check_snap (720, 576, 30, TRUE, 50);     /* PAL SD has no 30 Hz */
  check_snap (640, 480, 30, TRUE, 60);
  check_snap (1234, 567, 30, FALSE, 30);   /* no mode at all: untouched */
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/wfd/video-codec/snap", test_snap);
  return g_test_run ();
}
