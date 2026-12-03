/* Unit tests for the shared effective-resolution policy (src/nd-resolution.c).
 * Pure and display-free, so it runs in CI.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib.h>
#include "nd-resolution.h"

/* A manual override wins verbatim, uncapped: a user may request a mode the
 * display never announced (e.g. 4K on a panel that only advertised 1080p). */
static void
test_manual_override_wins_uncapped (void)
{
  guint w = 0, h = 0;
  gdouble fps = 0.0;

  nd_resolution_compute_effective (1920, 1080, 60.0,      /* announced 1080p */
                                   3840, 2160, 60.0,      /* manual 4K */
                                   &w, &h, &fps);
  g_assert_cmpuint (w, ==, 3840);
  g_assert_cmpuint (h, ==, 2160);
  g_assert_cmpfloat (fps, ==, 60.0);
}

/* A manual override below the announced size still wins (it is not clamped up
 * to the announced max). */
static void
test_manual_override_below_announced (void)
{
  guint w = 0, h = 0;
  gdouble fps = 0.0;

  nd_resolution_compute_effective (3840, 2160, 60.0,      /* announced 4K */
                                   1280, 720, 30.0,       /* manual 720p */
                                   &w, &h, &fps);
  g_assert_cmpuint (w, ==, 1280);
  g_assert_cmpuint (h, ==, 720);
  g_assert_cmpfloat (fps, ==, 30.0);
}

/* Automatic on a 4K panel caps to 1080p (do not drive native 4K by default). */
static void
test_automatic_4k_panel_caps_to_1080p (void)
{
  guint w = 0, h = 0;

  nd_resolution_compute_effective (3840, 2160, 60.0,
                                   0, 0, 0.0,
                                   &w, &h, NULL);
  g_assert_cmpuint (w, ==, 1920);
  g_assert_cmpuint (h, ==, 1080);
}

/* Automatic on a 1080p panel keeps 1080p. */
static void
test_automatic_1080p_panel_verbatim (void)
{
  guint w = 0, h = 0;

  nd_resolution_compute_effective (1920, 1080, 60.0,
                                   0, 0, 0.0,
                                   &w, &h, NULL);
  g_assert_cmpuint (w, ==, 1920);
  g_assert_cmpuint (h, ==, 1080);
}

/* Automatic on a sub-1080p panel keeps its native mode — never upscales. */
static void
test_automatic_720p_panel_not_upscaled (void)
{
  guint w = 0, h = 0;

  nd_resolution_compute_effective (1280, 720, 60.0,
                                   0, 0, 0.0,
                                   &w, &h, NULL);
  g_assert_cmpuint (w, ==, 1280);
  g_assert_cmpuint (h, ==, 720);
}

/* A panel wider than 1920 but not taller than 1080 (ultrawide) still caps: the
 * cap triggers on either dimension exceeding 1080p. */
static void
test_automatic_ultrawide_caps (void)
{
  guint w = 0, h = 0;

  nd_resolution_compute_effective (2560, 1080, 60.0,
                                   0, 0, 0.0,
                                   &w, &h, NULL);
  g_assert_cmpuint (w, ==, 1920);
  g_assert_cmpuint (h, ==, 1080);
}

/* A 16:10 panel taller than 1080 caps too. */
static void
test_automatic_tall_panel_caps (void)
{
  guint w = 0, h = 0;

  nd_resolution_compute_effective (1920, 1200, 60.0,
                                   0, 0, 0.0,
                                   &w, &h, NULL);
  g_assert_cmpuint (w, ==, 1920);
  g_assert_cmpuint (h, ==, 1080);
}

/* Nothing announced and no override: Full HD. */
static void
test_nothing_announced_falls_back_to_1080p (void)
{
  guint w = 0, h = 0;

  nd_resolution_compute_effective (0, 0, 0.0,
                                   0, 0, 0.0,
                                   &w, &h, NULL);
  g_assert_cmpuint (w, ==, 1920);
  g_assert_cmpuint (h, ==, 1080);
}

/* Framerate: requested wins, else announced, else the 30 default. */
static void
test_framerate_precedence (void)
{
  gdouble fps = 0.0;

  /* Requested wins. */
  nd_resolution_compute_effective (1920, 1080, 50.0, 1920, 1080, 24.0, NULL, NULL, &fps);
  g_assert_cmpfloat (fps, ==, 24.0);

  /* No requested fps: fall to announced. */
  nd_resolution_compute_effective (1920, 1080, 50.0, 0, 0, 0.0, NULL, NULL, &fps);
  g_assert_cmpfloat (fps, ==, 50.0);

  /* Neither: the 30 default. */
  nd_resolution_compute_effective (0, 0, 0.0, 0, 0, 0.0, NULL, NULL, &fps);
  g_assert_cmpfloat (fps, ==, 30.0);
}

/* A partial (width-only) override is not a valid manual override: both
 * dimensions must be set, else Automatic applies. */
static void
test_partial_override_ignored (void)
{
  guint w = 0, h = 0;

  nd_resolution_compute_effective (1280, 720, 60.0,
                                   3840, 0, 60.0,        /* height missing */
                                   &w, &h, NULL);
  g_assert_cmpuint (w, ==, 1280);
  g_assert_cmpuint (h, ==, 720);
}

/* All out-pointers optional: passing NULL for each must not crash. */
static void
test_null_out_pointers (void)
{
  nd_resolution_compute_effective (3840, 2160, 60.0, 0, 0, 0.0, NULL, NULL, NULL);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/nd-resolution/manual-override-wins-uncapped", test_manual_override_wins_uncapped);
  g_test_add_func ("/nd-resolution/manual-override-below-announced", test_manual_override_below_announced);
  g_test_add_func ("/nd-resolution/automatic-4k-caps-to-1080p", test_automatic_4k_panel_caps_to_1080p);
  g_test_add_func ("/nd-resolution/automatic-1080p-verbatim", test_automatic_1080p_panel_verbatim);
  g_test_add_func ("/nd-resolution/automatic-720p-not-upscaled", test_automatic_720p_panel_not_upscaled);
  g_test_add_func ("/nd-resolution/automatic-ultrawide-caps", test_automatic_ultrawide_caps);
  g_test_add_func ("/nd-resolution/automatic-tall-panel-caps", test_automatic_tall_panel_caps);
  g_test_add_func ("/nd-resolution/nothing-announced-1080p", test_nothing_announced_falls_back_to_1080p);
  g_test_add_func ("/nd-resolution/framerate-precedence", test_framerate_precedence);
  g_test_add_func ("/nd-resolution/partial-override-ignored", test_partial_override_ignored);
  g_test_add_func ("/nd-resolution/null-out-pointers", test_null_out_pointers);

  return g_test_run ();
}
