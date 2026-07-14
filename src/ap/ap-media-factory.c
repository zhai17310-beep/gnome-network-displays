/* ap-media-factory.c
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* ApMediaFactory: owns a GStreamer pipeline that captures the desktop
 * (source supplied via the create-source signal, same as the WFD/CC sinks) and
 * H.264-encodes it into an Annex-B byte stream tapped by an appsink. Each
 * encoded access unit is re-emitted as a "new-frame" signal carrying the
 * GstSample; the AirPlay protocol sink frames + encrypts those NALUs onto the mirror
 * data channel (a later phase). Modelled on CcMediaFactory, minus the muxer and
 * audio bin. */

#include "gnome-network-displays-config.h"
#include "ap-media-factory.h"
#include "../nd-media-encoders.h"

#include <gst/app/gstappsink.h>
#include <gst/video/video.h>
#include <time.h>

struct _ApMediaFactory
{
  GObject     parent_instance;

  GstElement *pipeline;
  /* Realtime audio capture runs in its own pipeline so a capture-source fault
  * cannot fail the video pipeline's state changes or tear the mirror down. */
  GstElement  *audio_pipeline;
  gboolean     bus_watched;  /* signal watches attached to both pipelines' buses */
  ApGstElement video_encoder;

  /* Requested output resolution (0 = automatic; capped to the receiver's
   * advertised display). */
  guint   requested_width;
  guint   requested_height;
  gdouble requested_framerate;

  gint64  last_key_unit_us;
  guint   key_unit_count;

  /* vah264enc's rate control honours "bitrate" */
  gboolean va_uses_bitrate;
};

G_DEFINE_TYPE (ApMediaFactory, ap_media_factory, G_TYPE_OBJECT)

enum {
  SIGNAL_CREATE_SOURCE,
  SIGNAL_CREATE_AUDIO_SOURCE,
  SIGNAL_NEW_FRAME,
  SIGNAL_NEW_AUDIO_FRAME,
  SIGNAL_END_STREAM,
  NR_SIGNALS,
};

static guint signals[NR_SIGNALS];

static const gchar *ap_gst_elements[] = {
  [AP_ELEMENT_VAH264]    = "vah264enc",
  [AP_ELEMENT_VAAPIH264] = "vaapih264enc",
  [AP_ELEMENT_X264]      = "x264enc",
  [AP_ELEMENT_OPENH264]  = "openh264enc",
  [AP_ELEMENT_VIDEO_NONE] = NULL,
};

/* mono NTP (2^32 ticks/s on CLOCK_MONOTONIC) — the mirror clock shared with the
 * session's timing responder and the audio transport's SYNC. */
static guint64
mono_ntp_now (void)
{
  struct timespec t;
  guint64 frac;

  clock_gettime (CLOCK_MONOTONIC, &t);
  frac = (guint64) ((double) t.tv_nsec * 4294967296.0 / 1e9);
  return ((guint64) t.tv_sec << 32) | frac;
}

/* Capture instant of a just-pulled sample, in the mirror mono-NTP domain. The
 * appsink emits post-encode/-queue, so "now" is later than when the frame was
 * captured; subtract the buffer's age in the pipeline clock (now running-time
 * minus the buffer's running-time) to recover the capture time. Both the video
 * and audio appsinks use this, giving one shared, encode-latency-free capture
 * timeline that the receiver can align. Falls back to "now" without a PTS. */
static guint64
sample_capture_ntp (GstAppSink *appsink, GstSample *sample)
{
  guint64 now = mono_ntp_now ();
  GstBuffer *buf = gst_sample_get_buffer (sample);
  GstClockTime pts = buf ? GST_BUFFER_PTS (buf) : GST_CLOCK_TIME_NONE;
  GstSegment *seg;

  g_autoptr(GstClock) clock = NULL;
  GstClockTime base, now_rt, buf_rt;
  GstClockTimeDiff age;

  if (!GST_CLOCK_TIME_IS_VALID (pts))
    return now;

  clock = gst_element_get_clock (GST_ELEMENT (appsink));
  if (!clock)
    return now;

  seg = gst_sample_get_segment (sample);
  buf_rt = seg ? gst_segment_to_running_time (seg, GST_FORMAT_TIME, pts) : pts;
  if (!GST_CLOCK_TIME_IS_VALID (buf_rt))
    return now;

  base = gst_element_get_base_time (GST_ELEMENT (appsink));
  now_rt = gst_clock_get_time (clock) - base;
  age = (GstClockTimeDiff) now_rt - (GstClockTimeDiff) buf_rt;

  /* A non-positive or implausible age means the clock/base-time is not what we
   * assume (e.g. base-time unset, so "age" is the whole clock reading). Fall
   * back to send time rather than emitting a wildly back-dated — or underflowed
   * — timestamp, which the receiver would reject and play nothing at all. */
  if (age <= 0 || age > 5 * GST_SECOND)
    return now;

  /* age (ns) -> NTP 2^32 fixed point, then back-date "now" to capture time. */
  return now - (guint64) ((double) age * 4294967296.0 / 1e9);
}

/* appsink handed us an encoded access unit: re-emit it for the sink to frame
 * and encrypt onto the mirror data channel. */
static GstFlowReturn
on_new_sample (GstAppSink *appsink, gpointer user_data)
{
  ApMediaFactory *self = user_data;

  g_autoptr(GstSample) sample = gst_app_sink_pull_sample (appsink);

  if (sample == NULL)
    return GST_FLOW_OK;

  g_signal_emit (self, signals[SIGNAL_NEW_FRAME], 0, sample,
                 sample_capture_ntp (appsink, sample));
  return GST_FLOW_OK;
}

/* appsink handed us a realtime audio frame: re-emit it for the sink to send on
 * the AirPlay protocol audio channel. */
static GstFlowReturn
on_new_audio_sample (GstAppSink *appsink, gpointer user_data)
{
  ApMediaFactory *self = user_data;

  g_autoptr(GstSample) sample = gst_app_sink_pull_sample (appsink);

  if (sample == NULL)
    return GST_FLOW_OK;

  g_signal_emit (self, signals[SIGNAL_NEW_AUDIO_FRAME], 0, sample,
                 sample_capture_ntp (appsink, sample));
  return GST_FLOW_OK;
}

/* The shared bitrate ladder for the requested size (1080p when automatic);
 * vaapih264enc stays on CQP, where no bitrate applies. */
static void
ap_media_factory_apply_bitrate (ApMediaFactory *self, GstElement *encoder)
{
  guint bitrate = nd_media_video_bitrate_for_size (self->requested_width ? self->requested_width : 1920,
                                                   self->requested_height ? self->requested_height : 1080);

  switch (self->video_encoder)
    {
    case AP_ELEMENT_X264:
      g_object_set (encoder, "bitrate", bitrate / 1000, NULL); /* kbps */
      break;

    case AP_ELEMENT_VAH264:
      if (self->va_uses_bitrate)
        g_object_set (encoder, "bitrate", bitrate / 1000, NULL); /* kbps */
      break;

    case AP_ELEMENT_OPENH264:
      g_object_set (encoder, "bitrate", bitrate, NULL); /* bps */
      break;

    default:
      break;
    }
}

static GstBin *
ap_media_factory_create_video_element (ApMediaFactory *self)
{
  g_autoptr(GstBin) bin = NULL;
  g_autoptr(GstCaps) caps = NULL;
  /* Plain pointer, not g_autoptr: gst_bin_add() below is transfer-full and
   * takes ownership of the (floating) ref the create-source handler returns.
   * An autoptr here would drop a second ref and dispose the source. */
  GstElement *source = NULL;

  GstElement *scale, *sinkfilter, *convert, *queue_pre_encoder;
  GstElement *encoder, *parser, *codecfilter, *appsink;
  gboolean success = TRUE;

  if (self->video_encoder == AP_ELEMENT_VIDEO_NONE)
    return NULL;

  g_signal_emit (self, signals[SIGNAL_CREATE_SOURCE], 0, &source);
  if (!source)
    return NULL;

  bin = GST_BIN (gst_bin_new ("ap-video-bin"));
  success &= gst_bin_add (bin, source);

  scale = gst_element_factory_make ("videoscale", "ap-scale");
  /* Preserve aspect ratio (letterbox) rather than stretch when the source
   * aspect changes, e.g. after a monitor rotation. */
  g_object_set (scale, "add-borders", TRUE, NULL);
  success &= gst_bin_add (bin, scale);

  {
    guint width = self->requested_width ? self->requested_width : 1920;
    guint height = self->requested_height ? self->requested_height : 1080;
    gint framerate = self->requested_framerate > 0.0 ?
                     (gint) (self->requested_framerate + 0.5) : 30;

    /* Pin square pixels: with the size fixed but the pixel-aspect-ratio
     * left open, videoscale satisfies an aspect mismatch (e.g. a portrait
     * phone panel into a 16:9 stream) by going anamorphic instead of adding
     * the borders requested above — and receivers assume square pixels, so
     * the picture arrives stretched. */
    caps = gst_caps_new_simple ("video/x-raw",
                                "framerate", GST_TYPE_FRACTION, framerate, 1,
                                "width", G_TYPE_INT, width,
                                "height", G_TYPE_INT, height,
                                "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1,
                                NULL);
  }
  sinkfilter = gst_element_factory_make ("capsfilter", "ap-sinkfilter");
  g_object_set (sinkfilter, "caps", caps, NULL);
  g_clear_pointer (&caps, gst_caps_unref);
  success &= gst_bin_add (bin, sinkfilter);

  convert = gst_element_factory_make ("videoconvert", "ap-videoconvert");
  success &= gst_bin_add (bin, convert);

  queue_pre_encoder = gst_element_factory_make ("queue", "ap-pre-encoder-queue");
  success &= gst_bin_add (bin, queue_pre_encoder);

  switch (self->video_encoder)
    {
    case AP_ELEMENT_X264:
      encoder = gst_element_factory_make ("x264enc", "ap-video-encoder");
      gst_preset_load_preset (GST_PRESET (encoder), "Zero Latency");
      gst_preset_load_preset (GST_PRESET (encoder), "Profile High");
      g_object_set (encoder,
                    "ref", (guint) 1,
                    "speed-preset", (guint) 1,      /* ultrafast */
                    "tune", 0x00000004,             /* zerolatency */
                    "key-int-max", (guint) 60,
                    NULL);
      break;

    case AP_ELEMENT_VAH264:
      encoder = gst_element_factory_make ("vah264enc", "ap-video-encoder");
      self->va_uses_bitrate =
        nd_media_rate_control_uses_bitrate (nd_media_encoder_apply_rate_control (encoder));
      g_object_set (encoder, "key-int-max", (guint) 60, NULL);
      break;

    case AP_ELEMENT_VAAPIH264:
      encoder = gst_element_factory_make ("vaapih264enc", "ap-video-encoder");
      /* Left on CQP, the only mode every VAAPI driver implements (see the CC
       * media factory's note). */
      g_object_set (encoder,
                    "prediction-type", 1,
                    "compliance-mode", 0,
                    "keyframe-period", (guint) 60,
                    NULL);
      break;

    case AP_ELEMENT_OPENH264:
      encoder = gst_element_factory_make ("openh264enc", "ap-video-encoder");
      g_object_set (encoder,
                    "usage-type", 1,          /* screen content */
                    "rate-control", 1,        /* bitrate */
                    "gop-size", (guint) 60,
                    "complexity", 0,          /* low, for latency */
                    NULL);
      break;

    default:
      g_assert_not_reached ();
    }
  ap_media_factory_apply_bitrate (self, encoder);
  success &= gst_bin_add (bin, encoder);

  /* config-interval=-1 repeats SPS/PPS with every IDR so the receiver can pick
   * up the stream parameters; the sink extracts them for the AirPlay protocol codec-data
   * packet. Output Annex-B (byte-stream) access units. */
  parser = gst_element_factory_make ("h264parse", "ap-h264parse");
  g_object_set (parser, "config-interval", (gint) - 1, NULL);
  success &= gst_bin_add (bin, parser);

  codecfilter = gst_element_factory_make ("capsfilter", "ap-codecfilter");
  /* Require Annex-B access units for the mirror framing. Do not pin the H.264
   * profile: encoders differ (x264/va -> high, openh264 -> constrained-high),
   * and AirPlay protocol receivers accept the common profiles. */
  caps = gst_caps_from_string ("video/x-h264,stream-format=byte-stream,alignment=au");
  g_object_set (codecfilter, "caps", caps, NULL);
  g_clear_pointer (&caps, gst_caps_unref);
  success &= gst_bin_add (bin, codecfilter);

  appsink = gst_element_factory_make ("appsink", "ap-appsink");
  g_object_set (appsink,
                "emit-signals", FALSE,   /* we use the callback API */
                "sync", FALSE,
                "max-buffers", (guint) 3,
                "drop", FALSE,
                NULL);
  {
    GstAppSinkCallbacks cbs = { 0 };
    cbs.new_sample = on_new_sample;
    gst_app_sink_set_callbacks (GST_APP_SINK (appsink), &cbs, self, NULL);
  }
  success &= gst_bin_add (bin, appsink);

  success &= gst_element_link_many (source, scale, sinkfilter, convert,
                                    queue_pre_encoder, encoder, parser,
                                    codecfilter, appsink, NULL);

  GST_DEBUG_BIN_TO_DOT_FILE (bin, GST_DEBUG_GRAPH_SHOW_ALL, "ap-video-encoder-bin");
  if (!success)
    g_error ("ApMediaFactory: failed to build the video encoding bin. "
             "With GST_DEBUG_DUMP_DOT_DIR set the graph is dumped as "
             "\"ap-video-encoder-bin\".");

  return (GstBin *) g_steal_pointer (&bin);
}

/* Realtime-audio bin: the desktop audio source (via create-audio-source) ->
 * 44100 Hz S16LE stereo PCM tapped by an appsink. The session wraps this PCM in
 * the uncompressed-ALAC frame advertised as audioFormat 0x40000 (ALAC 44100/16/2),
 * so no audio encoder is needed. Returns NULL when the sink provides no audio
 * source (video-only). */
static GstBin *
ap_media_factory_create_audio_element (ApMediaFactory *self)
{
  g_autoptr(GstBin) bin = NULL;
  g_autoptr(GstCaps) caps = NULL;
  /* Plain pointer: gst_bin_add() is transfer-full (see the video bin note). */
  GstElement *source = NULL;
  GstElement *convert, *resample, *queue, *capsfilter, *appsink;
  gboolean success = TRUE;

  g_signal_emit (self, signals[SIGNAL_CREATE_AUDIO_SOURCE], 0, &source);
  if (!source)
    return NULL;

  bin = GST_BIN (gst_bin_new ("ap-audio-bin"));
  success &= gst_bin_add (bin, source);

  convert = gst_element_factory_make ("audioconvert", "ap-audioconvert");
  success &= gst_bin_add (bin, convert);

  resample = gst_element_factory_make ("audioresample", "ap-audioresample");
  success &= gst_bin_add (bin, resample);

  queue = gst_element_factory_make ("queue", "ap-audio-queue");
  success &= gst_bin_add (bin, queue);

  capsfilter = gst_element_factory_make ("capsfilter", "ap-audio-capsfilter");
  /* 44100 Hz to match audioFormat 0x40000 (ALAC 44100/16/2), which is what
   * every reference AP2 sender advertises; the transport wraps this PCM in the
   * uncompressed-ALAC frame (no encoder). */
  caps = gst_caps_new_simple ("audio/x-raw",
                              "format", G_TYPE_STRING, "S16LE",
                              "rate", G_TYPE_INT, 44100,
                              "channels", G_TYPE_INT, 2,
                              "layout", G_TYPE_STRING, "interleaved",
                              NULL);
  g_object_set (capsfilter, "caps", caps, NULL);
  g_clear_pointer (&caps, gst_caps_unref);
  success &= gst_bin_add (bin, capsfilter);

  appsink = gst_element_factory_make ("appsink", "ap-audio-appsink");
  g_object_set (appsink,
                "emit-signals", FALSE,
                "sync", FALSE,
                "max-buffers", (guint) 8,
                "drop", FALSE,
                NULL);
  {
    GstAppSinkCallbacks cbs = { 0 };
    cbs.new_sample = on_new_audio_sample;
    gst_app_sink_set_callbacks (GST_APP_SINK (appsink), &cbs, self, NULL);
  }
  success &= gst_bin_add (bin, appsink);

  success &= gst_element_link_many (source, convert, resample, queue,
                                    capsfilter, appsink, NULL);
  if (!success)
    {
      /* Audio is additive: a build failure disables it rather than aborting the
       * mirror. Returning NULL leaves the session video-only. */
      g_warning ("ApMediaFactory: failed to build the audio bin; continuing video-only");
      return NULL;
    }

  return (GstBin *) g_steal_pointer (&bin);
}

gboolean
ap_media_factory_set_resolution (ApMediaFactory *self,
                                 guint           width,
                                 guint           height,
                                 gdouble         framerate)
{
  g_autoptr(GstCaps) caps = NULL;
  g_autoptr(GstElement) sinkfilter = NULL;
  g_autoptr(GstElement) encoder = NULL;
  guint caps_width = width ? width : 1920;
  guint caps_height = height ? height : 1080;
  gint caps_framerate = framerate > 0.0 ? (gint) (framerate + 0.5) : 30;

  self->requested_width = width;
  self->requested_height = height;
  self->requested_framerate = framerate;

  if (!self->pipeline)
    {
      g_debug ("ApMediaFactory: no pipeline yet, resolution %ux%u@%.2f stored",
               width, height, framerate);
      return TRUE;
    }

  sinkfilter = gst_bin_get_by_name (GST_BIN (self->pipeline), "ap-sinkfilter");
  if (!sinkfilter)
    {
      g_warning ("ApMediaFactory: ap-sinkfilter not found when applying resolution");
      return FALSE;
    }

  /* Square pixels, so an aspect mismatch is padded, not stretched. */
  caps = gst_caps_new_simple ("video/x-raw",
                              "framerate", GST_TYPE_FRACTION, caps_framerate, 1,
                              "width", G_TYPE_INT, caps_width,
                              "height", G_TYPE_INT, caps_height,
                              "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1,
                              NULL);
  g_object_set (sinkfilter, "caps", caps, NULL);

  encoder = gst_bin_get_by_name (GST_BIN (self->pipeline), "ap-video-encoder");
  if (encoder)
    {
      ap_media_factory_apply_bitrate (self, encoder);
      gst_element_send_event (encoder, gst_event_new_reconfigure ());
    }

  g_debug ("ApMediaFactory: applied resolution %ux%u@%d",
           caps_width, caps_height, caps_framerate);
  return TRUE;
}

gboolean
ap_media_factory_set_pipeline_state (ApMediaFactory *self, GstState state)
{
  gboolean success;

  if (!self->pipeline)
    {
      g_warning ("ApMediaFactory: pipeline state change requested with no pipeline");
      return FALSE;
    }

  success = gst_element_set_state (self->pipeline, state) != GST_STATE_CHANGE_FAILURE;
  if (!success)
    {
      g_autoptr(GError) error = g_error_new (GST_CORE_ERROR, GST_CORE_ERROR_STATE_CHANGE,
                                             "Unable to set the pipeline to %s state.",
                                             gst_element_state_get_name (state));
      g_warning ("ApMediaFactory: %s", error->message);
      g_signal_emit (self, signals[SIGNAL_END_STREAM], 0, error);
      return FALSE;
    }

  /* Keep the isolated audio pipeline in lockstep, best-effort: its state-change
   * failures must never fail the video path, so the result is logged only. */
  if (self->audio_pipeline &&
      gst_element_set_state (self->audio_pipeline, state) == GST_STATE_CHANGE_FAILURE)
    g_warning ("ApMediaFactory: audio pipeline -> %s failed; continuing video-only",
               gst_element_state_get_name (state));

  return TRUE;
}

static gboolean
ap_media_factory_gst_bus_message_cb (GstBus *bus, GstMessage *msg, ApMediaFactory *self)
{
  switch (GST_MESSAGE_TYPE (msg))
    {
    case GST_MESSAGE_EOS:
      g_debug ("ApMediaFactory: EOS, halting pipeline");
      ap_media_factory_set_pipeline_state (self, GST_STATE_NULL);
      break;

    case GST_MESSAGE_ERROR:
      {
        g_autoptr(GError) error = NULL;
        g_autofree gchar *debug_info = NULL;
        gst_message_parse_error (msg, &error, &debug_info);
        g_warning ("ApMediaFactory: pipeline error: %s (%s)",
                   error ? error->message : "?", debug_info ? debug_info : "");
        {
          g_autoptr(GError) e = g_error_new (GST_CORE_ERROR, GST_CORE_ERROR_FAILED,
                                             "Pipeline fault: %s",
                                             error ? error->message : "none");
          ap_media_factory_set_pipeline_state (self, GST_STATE_NULL);
          g_signal_emit (self, signals[SIGNAL_END_STREAM], 0, e);
        }
        break;
      }

    case GST_MESSAGE_LATENCY:
      gst_bin_recalculate_latency (GST_BIN (self->pipeline));
      break;

    default:
      break;
    }
  return TRUE;
}

/* Audio-pipeline bus: a fault here disables audio only — the video pipeline is a
 * separate GstElement and is left untouched, so the mirror keeps running. */
static gboolean
ap_media_factory_audio_bus_message_cb (GstBus *bus, GstMessage *msg, ApMediaFactory *self)
{
  if (GST_MESSAGE_TYPE (msg) == GST_MESSAGE_ERROR)
    {
      g_autoptr(GError) error = NULL;
      g_autofree gchar *debug_info = NULL;
      gst_message_parse_error (msg, &error, &debug_info);
      g_warning ("ApMediaFactory: audio pipeline error (video continues): %s (%s)",
                 error ? error->message : "?", debug_info ? debug_info : "");
      if (self->audio_pipeline)
        gst_element_set_state (self->audio_pipeline, GST_STATE_NULL);
    }
  return TRUE;
}

gboolean
ap_media_factory_create_pipeline (ApMediaFactory *self)
{
  g_autoptr(GstBin) video_bin = NULL;
  g_autoptr(GstBin) audio_bin = NULL;
  GstBus *bus;

  self->pipeline = gst_pipeline_new ("ap-pipeline");

  video_bin = ap_media_factory_create_video_element (self);
  if (video_bin == NULL)
    {
      g_warning ("ApMediaFactory: no video bin created");
      return FALSE;
    }
  gst_bin_add (GST_BIN (self->pipeline), GST_ELEMENT (g_steal_pointer (&video_bin)));

  bus = gst_element_get_bus (self->pipeline);
  gst_bus_add_signal_watch (bus);
  g_signal_connect (G_OBJECT (bus), "message",
                    G_CALLBACK (ap_media_factory_gst_bus_message_cb), self);
  gst_object_unref (bus);

  /* Optional realtime audio, built only when the sink provides a desktop audio
   * source (create-audio-source). It runs in its OWN pipeline with its own bus
   * so a capture-source fault (missing monitor, caps failure) cannot fail the
   * video pipeline's state changes or tear the mirror down — audio is additive. */
  audio_bin = ap_media_factory_create_audio_element (self);
  if (audio_bin != NULL)
    {
      GstBus *audio_bus;

      self->audio_pipeline = gst_pipeline_new ("ap-audio-pipeline");
      gst_bin_add (GST_BIN (self->audio_pipeline), GST_ELEMENT (g_steal_pointer (&audio_bin)));

      audio_bus = gst_element_get_bus (self->audio_pipeline);
      gst_bus_add_signal_watch (audio_bus);
      g_signal_connect (G_OBJECT (audio_bus), "message",
                        G_CALLBACK (ap_media_factory_audio_bus_message_cb), self);
      gst_object_unref (audio_bus);
    }

  self->bus_watched = TRUE;

  return ap_media_factory_set_pipeline_state (self, GST_STATE_READY);
}

/* Remove the bus signal watches so no bus message can dispatch into this factory
 * on the main context. Idempotent; must be called on the thread that owns the
 * main context before the pipelines are torn down off-thread. */
void
ap_media_factory_detach_bus (ApMediaFactory *self)
{
  g_return_if_fail (AP_IS_MEDIA_FACTORY (self));

  if (!self->bus_watched)
    return;
  self->bus_watched = FALSE;

  if (GST_IS_ELEMENT (self->pipeline))
    {
      GstBus *bus = gst_element_get_bus (self->pipeline);
      gst_bus_remove_signal_watch (bus);
      gst_object_unref (bus);
    }

  if (GST_IS_ELEMENT (self->audio_pipeline))
    {
      GstBus *bus = gst_element_get_bus (self->audio_pipeline);
      gst_bus_remove_signal_watch (bus);
      gst_object_unref (bus);
    }
}

static gboolean
ap_gst_element_present (ApGstElement element)
{
  if (element == AP_ELEMENT_VIDEO_NONE)
    return TRUE;
  return nd_media_element_present (ap_gst_elements[element]);
}

gboolean
ap_media_factory_lookup_encoders (ApMediaFactory *self,
                                  GStrv          *missing_video,
                                  GStrv          *missing_audio)
{
  const ApGstElement order[] = {
    AP_ELEMENT_VAH264, AP_ELEMENT_VAAPIH264,
    AP_ELEMENT_X264, AP_ELEMENT_OPENH264,
  };

  /* Audio is sent as PCM, whose GStreamer elements (audioconvert/resample/
   * appsink) are always present, so nothing is ever missing for audio. */
  if (missing_audio)
    *missing_audio = NULL;

  for (guint i = 0; i < G_N_ELEMENTS (order); i++)
    {
      if (ap_gst_element_present (order[i]))
        {
          self->video_encoder = order[i];
          g_debug ("ApMediaFactory: selected H.264 encoder \"%s\"",
                   ap_gst_elements[order[i]]);
          return TRUE;
        }
    }

  self->video_encoder = AP_ELEMENT_VIDEO_NONE;
  if (missing_video)
    {
      const gchar *missing[] = { ap_gst_elements[AP_ELEMENT_X264], NULL };
      *missing_video = g_strdupv ((GStrv) missing);
    }
  g_warning ("ApMediaFactory: no usable H.264 encoder found");
  return FALSE;
}

/* Ask the encoder for an IDR, at most every 500 ms: every forced one is
 * expensive, and the caller repeats the request until one arrives. */
void
ap_media_factory_force_key_unit (ApMediaFactory *self)
{
  g_autoptr(GstElement) appsink = NULL;
  gint64 now = g_get_monotonic_time ();

  if (self->pipeline == NULL || now - self->last_key_unit_us < 500000)
    return;

  appsink = gst_bin_get_by_name (GST_BIN (self->pipeline), "ap-appsink");
  if (appsink == NULL)
    return;

  self->last_key_unit_us = now;
  gst_element_send_event (appsink,
                          gst_video_event_new_upstream_force_key_unit (GST_CLOCK_TIME_NONE, TRUE,
                                                                       ++self->key_unit_count));
}

static void
ap_media_factory_finalize (GObject *object)
{
  ApMediaFactory *self = AP_MEDIA_FACTORY (object);

  g_debug ("ApMediaFactory: finalizing");

  /* Idempotent: a caller tearing the factory down off the main thread detaches
   * the bus first; this covers the in-place teardown path. */
  ap_media_factory_detach_bus (self);

  if (GST_IS_ELEMENT (self->pipeline))
    {
      gst_element_set_state (self->pipeline, GST_STATE_NULL);
      gst_object_unref (self->pipeline);
      self->pipeline = NULL;
    }

  if (GST_IS_ELEMENT (self->audio_pipeline))
    {
      gst_element_set_state (self->audio_pipeline, GST_STATE_NULL);
      gst_object_unref (self->audio_pipeline);
      self->audio_pipeline = NULL;
    }

  G_OBJECT_CLASS (ap_media_factory_parent_class)->finalize (object);
}

static void
ap_media_factory_init (ApMediaFactory *self)
{
  self->video_encoder = AP_ELEMENT_VIDEO_NONE;
}

static void
ap_media_factory_class_init (ApMediaFactoryClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = ap_media_factory_finalize;

  signals[SIGNAL_CREATE_SOURCE] =
    g_signal_new ("create-source", AP_TYPE_MEDIA_FACTORY, G_SIGNAL_RUN_LAST,
                  0, g_signal_accumulator_first_wins, NULL, NULL,
                  GST_TYPE_ELEMENT, 0);

  signals[SIGNAL_CREATE_AUDIO_SOURCE] =
    g_signal_new ("create-audio-source", AP_TYPE_MEDIA_FACTORY, G_SIGNAL_RUN_LAST,
                  0, g_signal_accumulator_first_wins, NULL, NULL,
                  GST_TYPE_ELEMENT, 0);

  /* Carries a GstSample (encoded H.264 access unit + caps) and the frame's
   * capture instant in the mirror mono-NTP domain (G_TYPE_UINT64). */
  signals[SIGNAL_NEW_FRAME] =
    g_signal_new ("new-frame", AP_TYPE_MEDIA_FACTORY, G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL,
                  G_TYPE_NONE, 2, GST_TYPE_SAMPLE, G_TYPE_UINT64);

  /* Carries a GstSample (a realtime audio frame + caps) and its capture instant
   * in the mirror mono-NTP domain (G_TYPE_UINT64). */
  signals[SIGNAL_NEW_AUDIO_FRAME] =
    g_signal_new ("new-audio-frame", AP_TYPE_MEDIA_FACTORY, G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL,
                  G_TYPE_NONE, 2, GST_TYPE_SAMPLE, G_TYPE_UINT64);

  signals[SIGNAL_END_STREAM] =
    g_signal_new ("end-stream", AP_TYPE_MEDIA_FACTORY, G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL,
                  G_TYPE_NONE, 1, G_TYPE_ERROR);
}

ApMediaFactory *
ap_media_factory_new (void)
{
  return g_object_new (AP_TYPE_MEDIA_FACTORY, NULL);
}
