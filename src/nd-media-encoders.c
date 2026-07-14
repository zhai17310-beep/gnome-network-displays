/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "nd-media-encoders.h"

gboolean
nd_media_element_present (const gchar *factory_name)
{
  /* found: 1, missing: -1 (0 means "not looked up yet") */
  static GHashTable *cache = NULL;
  gpointer cached;

  g_return_val_if_fail (factory_name != NULL, FALSE);

  if (G_UNLIKELY (cache == NULL))
    cache = g_hash_table_new (g_str_hash, g_str_equal);

  cached = g_hash_table_lookup (cache, factory_name);
  if (cached)
    return GPOINTER_TO_INT (cached) == 1;

  g_autoptr(GstElementFactory) factory = gst_element_factory_find (factory_name);

  if (factory)
    g_debug ("NdMediaEncoders: Found %s gst element.", factory_name);

  g_hash_table_insert (cache,
                       (gpointer) g_intern_string (factory_name),
                       GINT_TO_POINTER (factory ? 1 : -1));

  return factory != NULL;
}

/*
 * Selecting a rate-control mode:
 *
 * The gst-va elements (vah264enc, ...) register their "rate-control"
 * property with an enum that only contains the modes the VA driver
 * actually advertises, so probing the enum is a reliable capability
 * check. CBR is preferred (the factories budget a bitrate for the
 * network link), falling back to VBR and finally CQP for drivers that
 * implement nothing else (e.g. certain Intel/iHD setups without HuC
 * firmware, see #495/#497).
 *
 * The legacy gstreamer-vaapi elements (vaapih264enc, ...) register a
 * static per-codec enum that is NOT filtered by driver support — a
 * probe would always find every mode and failures only surface when
 * the VA config is created at runtime. Do not use this helper for
 * them; the factories deliberately leave those elements on their CQP
 * default instead, which every driver supports.
 */
NdMediaRateControl
nd_media_encoder_apply_rate_control (GstElement *encoder)
{
  static const struct
  {
    const gchar       *nick;
    NdMediaRateControl mode;
  } preference[] = {
    { "cbr", ND_MEDIA_RATE_CONTROL_CBR },
    { "vbr", ND_MEDIA_RATE_CONTROL_VBR },
    { "cqp", ND_MEDIA_RATE_CONTROL_CQP },
  };
  GParamSpec *pspec;
  GEnumClass *enum_class;

  g_return_val_if_fail (GST_IS_ELEMENT (encoder), ND_MEDIA_RATE_CONTROL_UNKNOWN);

  pspec = g_object_class_find_property (G_OBJECT_GET_CLASS (encoder), "rate-control");
  if (!pspec || !G_IS_PARAM_SPEC_ENUM (pspec))
    return ND_MEDIA_RATE_CONTROL_UNKNOWN;

  enum_class = G_PARAM_SPEC_ENUM (pspec)->enum_class;

  for (gsize i = 0; i < G_N_ELEMENTS (preference); i++)
    {
      GEnumValue *value = g_enum_get_value_by_nick (enum_class, preference[i].nick);

      if (!value)
        continue;

      g_object_set (encoder,
                    "rate-control", value->value,
                    NULL);

      g_debug ("NdMediaEncoders: Selected %s rate control for %s",
               preference[i].nick, GST_ELEMENT_NAME (encoder));

      return preference[i].mode;
    }

  return ND_MEDIA_RATE_CONTROL_UNKNOWN;
}

gboolean
nd_media_rate_control_uses_bitrate (NdMediaRateControl rate_control)
{
  return rate_control == ND_MEDIA_RATE_CONTROL_CBR ||
         rate_control == ND_MEDIA_RATE_CONTROL_VBR;
}

/* Target video bitrate for a given send size, shared by the mirroring paths
 * so every protocol streams in the same bandwidth neighbourhood. Classed by
 * pixel area rather than height so portrait phone panels land where their
 * pixel count puts them — 1224x2700 (3.3 Mpx) is 1440p-class, not the
 * 4K-class a height rule would make it, and a 408x900 logical size falls
 * through to the bottom rung. */
gint
nd_media_video_bitrate_for_size (guint width, guint height)
{
  guint64 area = (guint64) width * height;

  if (area >= 7000000) /* 4K class: 3840x2160 = 8.3 Mpx */
    return 20000000;
  if (area >= 3000000) /* 1440p class: 2560x1440 = 3.7 Mpx, 1224x2700 = 3.3 Mpx */
    return 12000000;
  if (area >= 1900000) /* 1080p class: 1920x1080 = 2.1 Mpx */
    return 8000000;
  if (area >= 900000) /* 720p class: 1280x720 = 0.9 Mpx */
    return 4000000;
  return 2500000; /* below 720p, e.g. 408x900 logical = 0.37 Mpx */
}
