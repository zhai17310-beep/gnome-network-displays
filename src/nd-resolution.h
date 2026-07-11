/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/*
 * The shared "effective resolution" policy, so the protocols resolve the stream
 * resolution the same way at connect/SETUP-build time (resolution changes while
 * streaming stay deferred). Cast Streaming applies the same rules in
 * cc_mirror_factory_send_resolution, as its display size only arrives with the
 * ANSWER to an OFFER that already had to advertise one.
 *
 *   1. A manual override wins, uncapped: when @requested_width and
 *      @requested_height are both non-zero they are used verbatim, so a user can
 *      pick a mode the display never announced (TVs commonly accept 4K they do
 *      not advertise).
 *   2. Otherwise "Automatic": the display's announced maximum, capped at 1080p.
 *      A larger panel is snapped down to 1920x1080; a smaller one is kept as-is
 *      and never upscaled (a 720p display stays 720p).
 *   3. Otherwise (nothing announced): 1920x1080.
 *
 * The framerate is the requested one, else the announced one, else 30.
 *
 * Each caller supplies its own "announced" values (WFD: the sink's native mode;
 * AirPlay protocol: the receiver's /info display, or 0) and consumes the @out_*
 * results to size both the shared source-bin capsfilter and its own encoder
 * caps. Any @out_ pointer may be NULL.
 *
 * Note: the 1080p cap snaps to exactly 1920x1080 and does not preserve the
 * announced aspect ratio; callers that need a specific pixel geometry (WFD's
 * table-legal CEA modes; AirPlay protocol's/Cast's letterboxing) apply that on top.
 */
void nd_resolution_compute_effective (guint    announced_width,
                                      guint    announced_height,
                                      gdouble  announced_fps,
                                      guint    requested_width,
                                      guint    requested_height,
                                      gdouble  requested_fps,
                                      guint   *out_width,
                                      guint   *out_height,
                                      gdouble *out_fps);

G_END_DECLS
