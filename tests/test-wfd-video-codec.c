/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The WFD mode tables, and snapping a (size, rate) pair to a mode they can
 * express. Includes the implementation for its private table lookup. */
#include "../src/wfd/wfd-video-codec.c"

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

/* The VESA support bits (Wi-Fi Display Table 35): 1920x1200 p30/p60 at 28/29,
 * 2560x1440 at 30/31. */
static void
test_vesa_bits (void)
{
  const WfdResolution wuxga30 = { 1920, 1200, 30, FALSE };
  const WfdResolution wuxga60 = { 1920, 1200, 60, FALSE };
  const WfdResolution qhd30 = { 2560, 1440, 30, FALSE };
  const WfdResolution qhd60 = { 2560, 1440, 60, FALSE };

  g_assert_cmphex (sup_for_resolution (RESOLUTION_TABLE_VESA, &wuxga30), ==, 1U << 28);
  g_assert_cmphex (sup_for_resolution (RESOLUTION_TABLE_VESA, &wuxga60), ==, 1U << 29);
  g_assert_cmphex (sup_for_resolution (RESOLUTION_TABLE_VESA, &qhd30), ==, 1U << 30);
  g_assert_cmphex (sup_for_resolution (RESOLUTION_TABLE_VESA, &qhd60), ==, 1U << 31);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/wfd/video-codec/snap", test_snap);
  g_test_add_func ("/wfd/video-codec/vesa-bits", test_vesa_bits);
  return g_test_run ();
}
