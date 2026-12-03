/* ap-media-factory.h
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib-object.h>
#include <gst/gst.h>

G_BEGIN_DECLS

#define AP_TYPE_MEDIA_FACTORY (ap_media_factory_get_type ())
G_DECLARE_FINAL_TYPE (ApMediaFactory, ap_media_factory, AP, MEDIA_FACTORY, GObject)

/* H.264 encoder candidates, tried in order of preference (hardware first,
* then software: x264 if available, else the widely-packaged openh264). */
typedef enum {
  AP_ELEMENT_VAH264,
  AP_ELEMENT_VAAPIH264,
  AP_ELEMENT_X264,
  AP_ELEMENT_OPENH264,
  AP_ELEMENT_VIDEO_NONE,
} ApGstElement;

ApMediaFactory * ap_media_factory_new (void);

/* Select a usable H.264 encoder. Returns TRUE on success; on failure fills
 * @missing_video with the names of the elements that would be needed.
 * @missing_audio is always cleared: realtime audio is sent as PCM, whose
 * GStreamer elements are always present. */
gboolean ap_media_factory_lookup_encoders (ApMediaFactory *self,
                                           GStrv          *missing_video,
                                           GStrv          *missing_audio);

gboolean ap_media_factory_create_pipeline (ApMediaFactory *self);

void ap_media_factory_detach_bus (ApMediaFactory *self);

gboolean ap_media_factory_set_pipeline_state (ApMediaFactory *self,
                                              GstState        state);

/* Apply an output resolution: before the pipeline exists it configures the
 * initial caps; afterwards it renegotiates the running pipeline. */
gboolean ap_media_factory_set_resolution (ApMediaFactory *self,
                                          guint           width,
                                          guint           height,
                                          gdouble         framerate);

void ap_media_factory_force_key_unit (ApMediaFactory *self);

G_END_DECLS
