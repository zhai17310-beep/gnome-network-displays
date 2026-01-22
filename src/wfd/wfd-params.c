#include "wfd-params.h"

G_DEFINE_BOXED_TYPE (WfdParams, wfd_params, wfd_params_copy, wfd_params_free)

static const gchar * params_m3_mandatory[] = {
  "wfd_client_rtp_ports",
  "wfd_audio_codecs",
  "wfd_video_formats",
};

static const gchar *params_m3_query_extra[] = {
  "wfd_display_edid",
  "wfd_idr_request_capability",
  "microsoft_cursor",
  "microsoft_latency_management_capability",
  "microsoft_rtcp_capability",
  "microsoft_max_bitrate",
  "microsoft_audio_mute",
  "microsoft_video_formats",
};

/**
 * wfd_params_new:
 *
 * Creates a new #WfdParams.
 *
 * Returns: (transfer full): A newly created #WfdParams
 */
WfdParams *
wfd_params_new (void)
{
  WfdParams *self;
  WfdVideoCodec *basic_codec;

  g_autoptr(GList) resolutions = NULL;

  self = g_slice_new0 (WfdParams);

  self->primary_rtp_port = 16384;

  /* Add a default video codec. This will be removed when we get something
   * proper from the client.
   * Doing this is mainly useful for testing with normal RTSP clients. */
  self->video_codecs = g_ptr_array_new_with_free_func ((GDestroyNotify) wfd_video_codec_unref);
  basic_codec = wfd_video_codec_new_from_desc (7 << 3, "01 01 00000081 00000000 00000000 00 0000 0000 00 none none");
  g_ptr_array_add (self->video_codecs, basic_codec);

  self->audio_codecs = g_ptr_array_new_with_free_func ((GDestroyNotify) wfd_audio_codec_unref);

  /* Set a default resolution (for testing purposes) */
  self->selected_codec = wfd_video_codec_ref (basic_codec);
  self->selected_resolution = wfd_resolution_copy (basic_codec->native);

  return self;
}

/**
 * wfd_params_copy:
 * @self: a #WfdParams
 *
 * Makes a deep copy of a #WfdParams.
 *
 * Returns: (transfer full): A newly created #WfdParams with the same
 *   contents as @self
 */
WfdParams *
wfd_params_copy (WfdParams *self)
{
  WfdParams *copy;

  g_return_val_if_fail (self, NULL);

  copy = wfd_params_new ();

  copy->primary_rtp_port = self->primary_rtp_port;
  copy->secondary_rtp_port = self->secondary_rtp_port;
  copy->rtcp_port_invalid = self->rtcp_port_invalid;
  if (self->edid)
    {
      copy->edid = g_byte_array_new ();
      g_byte_array_append (copy->edid, self->edid->data, self->edid->len);
    }

  copy->idr_request_capability = self->idr_request_capability;
  copy->ms_cursor_capability = self->ms_cursor_capability;
  copy->ms_cursor_width = self->ms_cursor_width;
  copy->ms_cursor_height = self->ms_cursor_height;
  copy->ms_cursor_port = self->ms_cursor_port;

  /* MS-WFDPE extensions */
  copy->ms_latency_management_capability = self->ms_latency_management_capability;
  copy->ms_latency_mode = self->ms_latency_mode;
  copy->ms_rtcp_capability = self->ms_rtcp_capability;
  copy->ms_max_bitrate = self->ms_max_bitrate;
  copy->ms_audio_mute_capability = self->ms_audio_mute_capability;
  copy->ms_audio_muted = self->ms_audio_muted;
  copy->ms_video_formats = self->ms_video_formats;

  /* Remove the default codec and all of the ones from the original. */
  g_ptr_array_remove (copy->video_codecs, 0);
  for (guint i = 0; i < self->video_codecs->len; i++)
    {
      WfdVideoCodec *codec = (WfdVideoCodec *) g_ptr_array_index (self->video_codecs, i);
      WfdVideoCodec *new_codec = wfd_video_codec_copy (codec);

      g_ptr_array_add (copy->video_codecs, new_codec);
    }

  for (guint i = 0; i < self->audio_codecs->len; i++)
    {
      WfdAudioCodec *codec = (WfdAudioCodec *) g_ptr_array_index (self->audio_codecs, i);
      WfdAudioCodec *new_codec = wfd_audio_codec_copy (codec);

      g_ptr_array_add (copy->audio_codecs, new_codec);
    }

  if (self->selected_codec)
    copy->selected_codec = wfd_video_codec_copy (self->selected_codec);
  if (self->selected_resolution)
    copy->selected_resolution = wfd_resolution_copy (self->selected_resolution);
  if (self->selected_audio_codec)
    copy->selected_audio_codec = wfd_audio_codec_copy (self->selected_audio_codec);

  return copy;
}

/**
 * wfd_params_free:
 * @self: a #WfdParams
 *
 * Frees a #WfdParams allocated using wfd_params_new()
 * or wfd_params_copy().
 */
void
wfd_params_free (WfdParams *self)
{
  g_return_if_fail (self);

  g_clear_pointer (&self->selected_codec, wfd_video_codec_unref);
  g_clear_pointer (&self->selected_resolution, wfd_resolution_free);
  g_clear_pointer (&self->selected_audio_codec, wfd_audio_codec_unref);

  g_clear_pointer (&self->video_codecs, g_ptr_array_unref);
  g_clear_pointer (&self->audio_codecs, g_ptr_array_unref);
  g_clear_pointer (&self->edid, g_byte_array_unref);
  g_clear_pointer (&self->profile, g_free);

  g_slice_free (WfdParams, self);
}

gchar *
wfd_params_m3_query_params (WfdParams *self)
{
  g_autoptr(GPtrArray) query_params = NULL;

  query_params = g_ptr_array_sized_new (G_N_ELEMENTS (params_m3_mandatory) + G_N_ELEMENTS (params_m3_query_extra) + 1);

  for (gint i = 0; i < G_N_ELEMENTS (params_m3_mandatory); i++)
    g_ptr_array_add (query_params, (gpointer) params_m3_mandatory[i]);

  for (gint i = 0; i < G_N_ELEMENTS (params_m3_query_extra); i++)
    g_ptr_array_add (query_params, (gpointer) params_m3_query_extra[i]);

  /* For a newline at the end. */
  g_ptr_array_add (query_params, (gpointer) "");
  g_ptr_array_add (query_params, NULL);

  return g_strjoinv ("\r\n", (GStrv) query_params->pdata);
}

void
wfd_params_from_sink (WfdParams *self, const guint8 *body, gsize body_size)
{
  g_auto(GStrv) lines = NULL;
  gchar **line;
  g_autofree gchar *body_str = NULL;

  /* Empty body is probably testing, just keep the current values. */
  if (body == NULL)
    return;

  body_str = g_strndup ((gchar *) body, body_size);
  lines = g_strsplit (body_str, "\n", 0);

  for (line = lines; *line; line++)
    {
      g_auto(GStrv) split_line = NULL;
      gchar *option;
      gchar *value;

      g_strstrip (*line);

      /* Ignore empty lines */
      if (**line == '\0')
        continue;

      split_line = g_strsplit (*line, ":", 2);
      if (g_strv_length (split_line) != 2)
        continue;

      option = g_strstrip (split_line[0]);
      value = g_strstrip (split_line[1]);

      /* Now, handle the different options (that we support) */
      if (g_str_equal (option, "wfd_client_rtp_ports"))
        {
          g_auto(GStrv) split_value = NULL;
          split_value = g_strsplit (value, " ", 0);
          if (g_strv_length (split_value) != 4)
            {
              g_warning ("WfdParams: Ivalid value wfd_client_rtp_ports: %s", value);
              continue;
            }

          if (!g_str_equal (split_value[0], "RTP/AVP/UDP;unicast"))
            {
              g_warning ("WfdParams: Ivalid profile: %s", split_value[0]);
              continue;
            }

          if (!g_str_equal (split_value[3], "mode=play"))
            {
              g_warning ("WfdParams: Ivalid mode: %s", split_value[3]);
              continue;
            }

          g_clear_pointer (&self->profile, g_free);
          self->profile = g_strdup (split_value[0]);

          self->primary_rtp_port = g_ascii_strtoll (split_value[1], NULL, 10);
          self->secondary_rtp_port = g_ascii_strtoll (split_value[2], NULL, 10);

          if (self->secondary_rtp_port == 0)
            {
              g_warning ("WfdParams: Missing RTCP port (secondary_rtp_port=0, primary_rtp_port=%u). "
                         "Auto-correcting to primary_rtp_port + 1.",
                         self->primary_rtp_port);
              self->rtcp_port_invalid = TRUE;
              self->secondary_rtp_port = self->primary_rtp_port + 1;
            }
          else if (self->secondary_rtp_port == self->primary_rtp_port)
            {
              g_warning ("WfdParams: Invalid RTCP port (secondary_rtp_port=%u equals primary_rtp_port=%u). "
                         "Auto-correcting to primary_rtp_port + 1.",
                         self->secondary_rtp_port, self->primary_rtp_port);
              self->rtcp_port_invalid = TRUE;
              self->secondary_rtp_port = self->primary_rtp_port + 1;
            }

          g_debug ("WfdParams: RTP ports - primary=%u, secondary (RTCP)=%u",
                   self->primary_rtp_port, self->secondary_rtp_port);
        }
      else if (g_str_equal (option, "wfd_video_formats"))
        {
          g_auto(GStrv) split_value = NULL;
          g_auto(GStrv) codec_descriptors = NULL;
          char **codec_descriptor;
          guint16 native;

          /* Clear video codecs to fill them up again. */
          g_clear_pointer (&self->selected_codec, wfd_video_codec_unref);
          g_clear_pointer (&self->selected_resolution, wfd_resolution_free);
          g_ptr_array_unref (self->video_codecs);
          self->video_codecs = g_ptr_array_new_with_free_func ((GDestroyNotify) wfd_video_codec_unref);

          if (!g_str_equal (value, "none"))
            {
              split_value = g_strsplit (value, " ", 3);

              if (g_strv_length (split_value) != 3)
                g_warning ("WfdParams: wfd_video_formats is invalid: %s", value);
              else
                {
                  native = g_ascii_strtoll (split_value[0], NULL, 16);
                  /* split_value[1] is the perfered display mode (WFD 1.0 specific), we just ignore it */

                  codec_descriptors = g_strsplit (split_value[2], ",", 0);
                  for (codec_descriptor = codec_descriptors; *codec_descriptor; codec_descriptor++)
                    {
                      g_autoptr(WfdVideoCodec) codec = NULL;

                      g_strstrip (*codec_descriptor);
                      codec = wfd_video_codec_new_from_desc (native, *codec_descriptor);
                      if (codec)
                        {
                          /* Apply any previously parsed ms_video_formats */
                          codec->ms_sup = self->ms_video_formats;
                          g_debug ("Add codec to params:");
                          wfd_video_codec_dump (codec);
                          g_ptr_array_add (self->video_codecs, g_steal_pointer (&codec));
                        }
                      else
                        g_warning ("WfdParams: Could not parse codec descriptor: %s", *codec_descriptor);
                    }
                }
            }

          /* Every WFD sink must support the baseline CEA modes; keep the
           * constructor's guarantee that video_codecs is never empty so
           * codec selection cannot run on an empty list when the sink
           * sent "none" or only unparseable descriptors. */
          if (self->video_codecs->len == 0)
            {
              g_warning ("WfdParams: sink provided no usable video format, "
                         "falling back to the mandatory baseline codec");
              g_ptr_array_add (self->video_codecs,
                               wfd_video_codec_new_from_desc (7 << 3, "01 01 00000081 00000000 00000000 00 0000 0000 00 none none"));
            }
        }
      else if (g_str_equal (option, "wfd_audio_codecs"))
        {
          g_auto(GStrv) codec_descriptors = NULL;
          char **codec_descriptor;

          /* Clear audio codecs to fill them up again. */
          g_clear_pointer (&self->selected_audio_codec, wfd_audio_codec_unref);
          g_ptr_array_unref (self->audio_codecs);
          self->audio_codecs = g_ptr_array_new_with_free_func ((GDestroyNotify) wfd_audio_codec_unref);

          if (g_str_equal (value, "none"))
            continue;

          codec_descriptors = g_strsplit (value, ",", 0);
          for (codec_descriptor = codec_descriptors; *codec_descriptor; codec_descriptor++)
            {
              g_autoptr(WfdAudioCodec) codec = NULL;

              g_strstrip (*codec_descriptor);
              codec = wfd_audio_codec_new_from_desc (*codec_descriptor);
              if (codec)
                {
                  g_debug ("Add audio codec to params:");
                  wfd_audio_codec_dump (codec);
                  g_ptr_array_add (self->audio_codecs, g_steal_pointer (&codec));
                }
              else
                g_warning ("WfdParams: Could not parse codec descriptor: %s", *codec_descriptor);
            }
        }
      else if (g_str_equal (option, "wfd_display_edid"))
        {
          guint length;
          g_auto(GStrv) split_value = NULL;

          g_clear_pointer (&self->edid, g_byte_array_unref);

          if (g_str_equal (value, "none"))
            continue;

          split_value = g_strsplit (value, " ", 2);
          if (g_strv_length (split_value) != 2)
            {
              g_warning ("WfdParams: Invalid EDID specifier: %s", value);
              continue;
            }

          length = g_ascii_strtoll (split_value[0], NULL, 10);

          if (128 * 2 * length != strlen (split_value[1]))
            {
              g_warning ("WfdParams: EDID hex string should be %u characters but is %lu characters",
                         128 * 2 * length, strlen (split_value[1]));
              continue;
            }

          g_clear_pointer (&self->edid, g_byte_array_unref);
          /* Convert to binary, two characters at the time from the back, NUL
           * terminating in the process. */
          self->edid = g_byte_array_sized_new (128 * length);
          for (gint i = 128 * length - 1; i >= 0; i--)
            {
              gchar byte = (gchar) g_ascii_strtoll (&split_value[1][i * 2], NULL, 16);
              split_value[1][i * 2] = '\0';
              self->edid->data[i] = byte;
            }
        }
      else if (g_str_equal (option, "wfd_idr_request_capability"))
        /* Assume IDR request capable if it is the string one */
        self->idr_request_capability = g_str_equal (value, "1");
      else if (g_str_equal (option, "microsoft_cursor"))
        {
          g_auto(GStrv) split_value = NULL;

          self->ms_cursor_capability = FALSE;

          if (g_str_equal (value, "none"))
            continue;

          split_value = g_strsplit (value, " ", 5);
          if (g_strv_length (split_value) != 4)
            {
              g_warning ("WfdParams: Unknown microsoft_cursor value %s", value);
              continue;
            }

          /* The first argument is either "none" or "full" where "full" means that
           * the hardware supports XOR blending (which we don't support). */
          self->ms_cursor_width = g_ascii_strtoll (split_value[1], NULL, 16);
          self->ms_cursor_height = g_ascii_strtoll (split_value[2], NULL, 16);
          self->ms_cursor_port = g_ascii_strtoll (split_value[3], NULL, 16);

          /* Do some sanity checks, and set capable to TRUE if everything is good. */
          if (self->ms_cursor_width >= 32 && self->ms_cursor_height >= 32 && self->ms_cursor_port >= 0)
            self->ms_cursor_capability = TRUE;
          else
            g_warning ("WfdParams: microsoft_cursor extension has odd values: \"%s\"", value);
        }
      /* MS-WFDPE: Latency management (section 2.4) */
      else if (g_str_equal (option, "microsoft_latency_management_capability"))
        {
          if (g_str_equal (value, "supported"))
            {
              self->ms_latency_management_capability = TRUE;
              self->ms_latency_mode = WFD_LATENCY_MODE_NORMAL;
            }
          else if (g_str_equal (value, "low"))
            {
              self->ms_latency_management_capability = TRUE;
              self->ms_latency_mode = WFD_LATENCY_MODE_LOW;
            }
          else if (g_str_equal (value, "normal"))
            {
              self->ms_latency_management_capability = TRUE;
              self->ms_latency_mode = WFD_LATENCY_MODE_NORMAL;
            }
          else if (g_str_equal (value, "high"))
            {
              self->ms_latency_management_capability = TRUE;
              self->ms_latency_mode = WFD_LATENCY_MODE_HIGH;
            }
          else
            {
              self->ms_latency_management_capability = FALSE;
              self->ms_latency_mode = WFD_LATENCY_MODE_UNKNOWN;
            }
          g_debug ("WfdParams: microsoft_latency_management_capability = %s (mode=%d)",
                   self->ms_latency_management_capability ? "supported" : "not supported",
                   self->ms_latency_mode);
        }
      /* MS-WFDPE: RTCP support (section 2.8) */
      else if (g_str_equal (option, "microsoft_rtcp_capability"))
        {
          self->ms_rtcp_capability = g_str_equal (value, "supported");
          g_debug ("WfdParams: microsoft_rtcp_capability = %s",
                   self->ms_rtcp_capability ? "supported" : "not supported");
        }
      /* MS-WFDPE: Maximum supported bitrate (section 2.10) */
      else if (g_str_equal (option, "microsoft_max_bitrate"))
        {
          guint64 v = 0;

          /* Out of range or garbage: as if absent. */
          if (!g_ascii_string_to_unsigned (value, 10, 0, G_MAXUINT32, &v, NULL))
            v = 0;
          self->ms_max_bitrate = (guint32) v;
          g_debug ("WfdParams: microsoft_max_bitrate = %u bps", self->ms_max_bitrate);
        }
      /* MS-WFDPE: Source audio mute (section 2.12) */
      else if (g_str_equal (option, "microsoft_audio_mute"))
        {
          if (g_str_equal (value, "supported"))
            {
              self->ms_audio_mute_capability = TRUE;
              self->ms_audio_muted = FALSE;
            }
          else if (g_str_equal (value, "0"))
            {
              self->ms_audio_mute_capability = TRUE;
              self->ms_audio_muted = FALSE;
            }
          else if (g_str_equal (value, "1"))
            {
              self->ms_audio_mute_capability = TRUE;
              self->ms_audio_muted = TRUE;
            }
          else
            self->ms_audio_mute_capability = FALSE;
          g_debug ("WfdParams: microsoft_audio_mute = %s (muted=%d)",
                   self->ms_audio_mute_capability ? "supported" : "not supported",
                   self->ms_audio_muted);
        }
      /* MS-WFDPE: Extended video formats (section 2.7.1.2) */
      else if (g_str_equal (option, "microsoft_video_formats"))
        {
          self->ms_video_formats = g_ascii_strtoull (value, NULL, 16);
          g_debug ("WfdParams: microsoft_video_formats = 0x%" G_GINT64_MODIFIER "x",
                   self->ms_video_formats);

          /* Apply ms_video_formats to all existing video codecs */
          for (guint i = 0; i < self->video_codecs->len; i++)
            {
              WfdVideoCodec *codec = g_ptr_array_index (self->video_codecs, i);
              codec->ms_sup = self->ms_video_formats;
            }
        }
      else
        g_debug ("WfdParams: Not handling option %s", option);
    }
}
