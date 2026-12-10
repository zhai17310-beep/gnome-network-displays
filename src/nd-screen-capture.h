/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <gst/gst.h>
#include <libportal/portal.h>

G_BEGIN_DECLS

#define ND_TYPE_SCREEN_CAPTURE (nd_screen_capture_get_type ())
G_DECLARE_FINAL_TYPE (NdScreenCapture, nd_screen_capture, ND, SCREEN_CAPTURE, GObject)

/**
 * NdScreenCapturePacing:
 * @ND_SCREEN_CAPTURE_PACING_PRODUCER: The producer decides when frames arrive,
 *   as a compositor does for a screencast stream.
 *   The capture runs without a clock.
 * @ND_SCREEN_CAPTURE_PACING_CLOCK: The source paces itself
 *   on the pipeline clock.
 *
 * Who decides when the capture takes a frame.
 */
typedef enum {
  ND_SCREEN_CAPTURE_PACING_PRODUCER,
  ND_SCREEN_CAPTURE_PACING_CLOCK,
} NdScreenCapturePacing;

NdScreenCapture *nd_screen_capture_new (GstElement           *source,
                                        NdScreenCapturePacing pacing,
                                        GstCaps              *requested_format,
                                        GError              **error);
void             nd_screen_capture_new_for_session_async (XdpSession         *session,
                                                          GCancellable       *cancellable,
                                                          GAsyncReadyCallback callback,
                                                          gpointer            user_data);
NdScreenCapture *nd_screen_capture_new_for_session_finish (GAsyncResult *result,
                                                           GError      **error);
NdScreenCapture *nd_screen_capture_new_for_x11 (GError **error);

GstElement      *nd_screen_capture_create_source (NdScreenCapture *self);
void             nd_screen_capture_configure (NdScreenCapture *self,
                                              GstCaps         *caps);
void             nd_screen_capture_stop (NdScreenCapture *self);

G_END_DECLS
