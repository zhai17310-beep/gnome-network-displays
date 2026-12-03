/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "nd-resolution.h"

/* The Automatic cap: the default stream never exceeds 1080p, even on a larger
 * panel. A manual override may still go above this (see the header). */
#define ND_RESOLUTION_CAP_WIDTH 1920
#define ND_RESOLUTION_CAP_HEIGHT 1080
#define ND_RESOLUTION_DEFAULT_FPS 30.0

void
nd_resolution_compute_effective (guint    announced_width,
                                 guint    announced_height,
                                 gdouble  announced_fps,
                                 guint    requested_width,
                                 guint    requested_height,
                                 gdouble  requested_fps,
                                 guint   *out_width,
                                 guint   *out_height,
                                 gdouble *out_fps)
{
  guint width, height;

  if (requested_width > 0 && requested_height > 0)
    {
      /* A manual override wins uncapped. */
      width = requested_width;
      height = requested_height;
    }
  else if (announced_width > 0 && announced_height > 0)
    {
      /* Automatic: the announced maximum, capped at 1080p. Snap a larger panel
       * down; keep a smaller one as-is so it is never upscaled. */
      if (announced_width > ND_RESOLUTION_CAP_WIDTH ||
          announced_height > ND_RESOLUTION_CAP_HEIGHT)
        {
          width = ND_RESOLUTION_CAP_WIDTH;
          height = ND_RESOLUTION_CAP_HEIGHT;
        }
      else
        {
          width = announced_width;
          height = announced_height;
        }
    }
  else
    {
      /* Nothing announced: Full HD. */
      width = ND_RESOLUTION_CAP_WIDTH;
      height = ND_RESOLUTION_CAP_HEIGHT;
    }

  if (out_width != NULL)
    *out_width = width;
  if (out_height != NULL)
    *out_height = height;
  if (out_fps != NULL)
    *out_fps = requested_fps > 0.0 ? requested_fps :
               (announced_fps > 0.0 ? announced_fps : ND_RESOLUTION_DEFAULT_FPS);
}
