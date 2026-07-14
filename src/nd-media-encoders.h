/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <gst/gst.h>

G_BEGIN_DECLS

/*
 * Encoder helpers shared between the WFD and CC media factories.
 */

/* Cached lookup whether a GStreamer element factory is available. */
gboolean nd_media_element_present (const gchar *factory_name);

typedef enum {
  ND_MEDIA_RATE_CONTROL_UNKNOWN = 0,
  ND_MEDIA_RATE_CONTROL_CBR,
  ND_MEDIA_RATE_CONTROL_VBR,
  ND_MEDIA_RATE_CONTROL_CQP,
} NdMediaRateControl;

/* Select a usable rate-control mode on a gst-va encoder (see the
 * implementation for why this must not be used with gstreamer-vaapi
 * elements). Returns the mode that was applied. */
NdMediaRateControl nd_media_encoder_apply_rate_control (GstElement *encoder);

/* Whether the "bitrate" property has any effect under @rate_control */
gboolean nd_media_rate_control_uses_bitrate (NdMediaRateControl rate_control);

/* Target video bitrate (bps) for a given send size; one pixel-area-based
 * ladder shared by all protocols so they stream in the same bandwidth
 * neighbourhood (portrait phone panels included). */
gint nd_media_video_bitrate_for_size (guint width,
                                      guint height);

G_END_DECLS
