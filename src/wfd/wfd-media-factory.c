#include "gnome-network-displays-config.h"
#include <stdio.h>
#include <string.h>
#include "wfd-media-factory.h"
#include "wfd-media.h"

static const gchar * wfd_gst_elements[ELEMENT_NONE + 1] = {
  [ELEMENT_OPENH264] = "openh264enc",
  [ELEMENT_X264] = "x264enc",
  [ELEMENT_VAH264] = "vah264enc",
  [ELEMENT_VAAPIH264] = "vaapih264enc",
  [ELEMENT_VIDEO_NONE] = NULL,

  [ELEMENT_AAC_FDK] = "fdkaacenc",
  [ELEMENT_AAC_AVENC] = "avenc_aac",
  [ELEMENT_AAC_FAAC] = "faac",
  [ELEMENT_AUDIO_NONE] = NULL,

  [ELEMENT_MPEGTS] = "mpegtsmux",

  [ELEMENT_NONE] = NULL,
};

struct _WfdMediaFactory
{
  GstRTSPMediaFactory parent_instance;

  gint                factory_profile;
};

G_DEFINE_TYPE (WfdMediaFactory, wfd_media_factory, GST_TYPE_RTSP_MEDIA_FACTORY)

typedef struct
{
  GstSegment *segment;
} QOSData;

enum {
  SIGNAL_CREATE_SOURCE,
  SIGNAL_CREATE_AUDIO_SOURCE,
  NR_SIGNALS
};

static guint signals[NR_SIGNALS];

static void
encoding_perf_handoff_cb (GstElement *elem, GstBuffer *buf, gpointer user_data)
{
  g_autoptr(GstClock) clock = NULL;
  QOSData *qos_data = user_data;
  GstClockTime now;

  clock = gst_element_get_clock (elem);
  if (!clock)
    return;

  now = MAX (0, gst_clock_get_time (clock) - gst_element_get_base_time (elem));
  if (buf->pts != GST_CLOCK_TIME_NONE)
    {
      GstEvent *qos_event;
      gdouble proportion;
      GstClockTimeDiff pts;
      GstClockTimeDiff late;

      if (qos_data->segment)
        pts = gst_segment_to_running_time (qos_data->segment, GST_FORMAT_TIME, buf->pts);
      else
        pts = buf->pts;

      late = MAX (0, now - pts);

      /* Ignore the first few frames. */
      if (pts > 100 * GST_MSECOND && (late - 50 * GST_MSECOND >= 0 || -(late - 50 * GST_MSECOND) <= pts))
        {
          /* We stop accepting things at more than 50ms delay;
           * Just use late / 50ms for the long term proportion. */
          proportion = late / (gdouble) (50 * GST_MSECOND);

          /* g_debug ("Sending QOS event with proportion %.2f", proportion); */
          qos_event = gst_event_new_qos (GST_QOS_TYPE_UNDERFLOW,
                                         proportion,
                                         late - 50 * GST_MSECOND,
                                         pts);

          gst_element_send_event (elem, qos_event);
        }
    }
}

GstPadProbeReturn
encoding_perf_probe_cb (GstPad          *pad,
                        GstPadProbeInfo *info,
                        gpointer         user_data)
{
  const GstSegment *segment;
  QOSData *qos_data = user_data;
  GstEvent *event;

  if (info->type != GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM)
    return GST_PAD_PROBE_OK;

  event = gst_pad_probe_info_get_event (info);

  if (GST_EVENT_TYPE (event) != GST_EVENT_SEGMENT)
    return GST_PAD_PROBE_OK;

  gst_event_parse_segment (event, &segment);

  g_clear_pointer (&qos_data->segment, gst_segment_free);
  qos_data->segment = gst_segment_copy (segment);

  return GST_PAD_PROBE_OK;
}

static void
free_qos_data (QOSData *qos_data)
{
  g_clear_pointer (&qos_data->segment, gst_segment_free);
  g_free (qos_data);
}

typedef struct {
  GWeakRef pipeline_ref;
  GWeakRef queue_video_ref;
  GWeakRef queue_audio_ref;

  GstSegment video_seg;
  gboolean has_video_seg;
  GstSegment audio_seg;
  gboolean has_audio_seg;

  GstClockTime last_video_pts;
  GstClockTime last_audio_pts;

  guint video_frames_sec;
  guint64 video_bytes_sec;
  guint audio_bufs_sec;
  guint64 audio_bytes_sec;

  guint64 last_udp_sndbuf_errors;
  guint64 last_wifi_drops;
  guint audio_dropped_bufs;
  guint last_audio_dropped_bufs;
  guint video_dropped_frames;
  guint last_video_dropped_frames;

  guint timer_id;
} WfdTelemetry;

static guint64
get_udp_sndbuf_errors (void)
{
  FILE *f = fopen ("/proc/net/snmp", "r");
  char line[512];
  guint64 errors = 0;
  if (!f)
    return 0;
  while (fgets (line, sizeof (line), f))
    {
      if (strncmp (line, "Udp: ", 5) == 0)
        {
          guint64 in_d, no_p, in_err, out_d, rcv_err, snd_err;
          if (sscanf (line + 5, "%" G_GUINT64_FORMAT " %" G_GUINT64_FORMAT " %" G_GUINT64_FORMAT " %" G_GUINT64_FORMAT " %" G_GUINT64_FORMAT " %" G_GUINT64_FORMAT,
                      &in_d, &no_p, &in_err, &out_d, &rcv_err, &snd_err) == 6)
            {
              errors = snd_err;
            }
        }
    }
  fclose (f);
  return errors;
}

static guint64
get_wifi_drops (void)
{
  FILE *f = fopen ("/proc/net/wireless", "r");
  char line[512];
  guint64 drops = 0;
  if (!f)
    return 0;
  /* Skip the two header lines */
  if (fgets (line, sizeof (line), f) && fgets (line, sizeof (line), f))
    {
      while (fgets (line, sizeof (line), f))
        {
          char ifname[32];
          int status, qual, lvl, noise, nwid, crypt, frag, retry, misc;
          if (sscanf (line, " %31[^:]: %d %d. %d. %d %d %d %d %d %d",
                      ifname, &status, &qual, &lvl, &noise, &nwid, &crypt, &frag, &retry, &misc) >= 10)
            {
              drops += (guint64) misc;
            }
        }
    }
  fclose (f);
  return drops;
}

static GstPadProbeReturn
telemetry_video_sink_probe (GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
  WfdTelemetry *telem = user_data;
  if (info->type & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM)
    {
      GstEvent *event = gst_pad_probe_info_get_event (info);
      if (GST_EVENT_TYPE (event) == GST_EVENT_SEGMENT)
        {
          const GstSegment *segment;
          gst_event_parse_segment (event, &segment);
          telem->video_seg = *segment;
          telem->has_video_seg = TRUE;
        }
    }
  else if (info->type & GST_PAD_PROBE_TYPE_BUFFER)
    {
      GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER (info);
      GstClockTime pts = GST_BUFFER_PTS (buf);
      if (pts != GST_CLOCK_TIME_NONE)
        {
          if (telem->last_video_pts != GST_CLOCK_TIME_NONE && pts > telem->last_video_pts)
            {
              GstClockTime delta = pts - telem->last_video_pts;
              if (delta > 70 * GST_MSECOND)
                g_warning ("[MEASURE] Video frame delay: %.1f ms between frames (pts: %" G_GUINT64_FORMAT " -> %" G_GUINT64_FORMAT ")",
                           delta / 1e6, telem->last_video_pts, pts);
            }
          telem->last_video_pts = pts;
        }
      telem->video_frames_sec++;
      telem->video_bytes_sec += gst_buffer_get_size (buf);
    }
  return GST_PAD_PROBE_OK;
}

static GstPadProbeReturn
telemetry_audio_sink_probe (GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
  WfdTelemetry *telem = user_data;
  if (info->type & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM)
    {
      GstEvent *event = gst_pad_probe_info_get_event (info);
      if (GST_EVENT_TYPE (event) == GST_EVENT_SEGMENT)
        {
          const GstSegment *segment;
          gst_event_parse_segment (event, &segment);
          telem->audio_seg = *segment;
          telem->has_audio_seg = TRUE;
        }
    }
  else if (info->type & GST_PAD_PROBE_TYPE_BUFFER)
    {
      GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER (info);
      GstClockTime pts = GST_BUFFER_PTS (buf);
      if (pts != GST_CLOCK_TIME_NONE)
        {
          if (telem->last_audio_pts != GST_CLOCK_TIME_NONE && pts > telem->last_audio_pts)
            {
              GstClockTime delta = pts - telem->last_audio_pts;
              if (delta > 30 * GST_MSECOND)
                g_warning ("[MEASURE] Audio packet gap: %.1f ms without audio (pts: %" G_GUINT64_FORMAT " -> %" G_GUINT64_FORMAT ")",
                           delta / 1e6, telem->last_audio_pts, pts);
            }
          telem->last_audio_pts = pts;
        }
      telem->audio_bufs_sec++;
      telem->audio_bytes_sec += gst_buffer_get_size (buf);
    }
  return GST_PAD_PROBE_OK;
}

static void
on_queue_audio_overrun (GstElement *queue, gpointer user_data)
{
  WfdTelemetry *telem = user_data;
  g_atomic_int_inc ((gint *) &telem->audio_dropped_bufs);
}

static void
on_queue_video_overrun (GstElement *queue, gpointer user_data)
{
  WfdTelemetry *telem = user_data;
  g_atomic_int_inc ((gint *) &telem->video_dropped_frames);
}

static gboolean
telemetry_timer_cb (gpointer user_data)
{
  WfdTelemetry *telem = user_data;
  g_autoptr(GstElement) pipeline = g_weak_ref_get (&telem->pipeline_ref);
  if (!pipeline)
    return G_SOURCE_REMOVE;

  g_autoptr(GstElement) q_video = g_weak_ref_get (&telem->queue_video_ref);
  g_autoptr(GstElement) q_audio = g_weak_ref_get (&telem->queue_audio_ref);

  guint64 v_q_time = 0, a_q_time = 0;
  guint v_q_bufs = 0, a_q_bufs = 0;

  if (q_video)
    g_object_get (q_video, "current-level-time", &v_q_time, "current-level-buffers", &v_q_bufs, NULL);
  if (q_audio)
    g_object_get (q_audio, "current-level-time", &a_q_time, "current-level-buffers", &a_q_bufs, NULL);

  guint64 udp_errors = get_udp_sndbuf_errors ();
  guint64 udp_delta = (udp_errors >= telem->last_udp_sndbuf_errors) ? (udp_errors - telem->last_udp_sndbuf_errors) : 0;
  telem->last_udp_sndbuf_errors = udp_errors;

  guint64 wifi_drops = get_wifi_drops ();
  guint64 wifi_delta = (wifi_drops >= telem->last_wifi_drops) ? (wifi_drops - telem->last_wifi_drops) : 0;
  telem->last_wifi_drops = wifi_drops;

  guint audio_drops = g_atomic_int_get ((gint *) &telem->audio_dropped_bufs);
  guint audio_drop_delta = (audio_drops >= telem->last_audio_dropped_bufs) ? (audio_drops - telem->last_audio_dropped_bufs) : 0;
  telem->last_audio_dropped_bufs = audio_drops;

  guint video_drops = g_atomic_int_get ((gint *) &telem->video_dropped_frames);
  guint video_drop_delta = (video_drops >= telem->last_video_dropped_frames) ? (video_drops - telem->last_video_dropped_frames) : 0;
  telem->last_video_dropped_frames = video_drops;

  gdouble skew_ms = 0.0;
  if (telem->last_video_pts != GST_CLOCK_TIME_NONE && telem->last_audio_pts != GST_CLOCK_TIME_NONE)
    {
      GstClockTime v_run = telem->last_video_pts;
      GstClockTime a_run = telem->last_audio_pts;
      if (telem->has_video_seg)
        v_run = gst_segment_to_running_time (&telem->video_seg, GST_FORMAT_TIME, telem->last_video_pts);
      if (telem->has_audio_seg)
        a_run = gst_segment_to_running_time (&telem->audio_seg, GST_FORMAT_TIME, telem->last_audio_pts);
      skew_ms = ((gint64) v_run - (gint64) a_run) / 1000000.0;
    }

  gdouble v_kbps = (telem->video_bytes_sec * 8.0) / 1000.0;
  gdouble a_kbps = (telem->audio_bytes_sec * 8.0) / 1000.0;

  if (g_getenv ("GND_TELEMETRY"))
    {
      g_message ("[MEASURE] Video: %2u fps (%5.0f kbps, q:%4.1f ms / %u bufs, drop=+%u) | "
                 "Audio: %2u pkts/s (%4.0f kbps, q:%4.1f ms / %u bufs, drop=+%u) | "
                 "Skew(V-A): %+6.1f ms | "
                 "Drops: UDP_sndbuf=+%" G_GUINT64_FORMAT " (tot %" G_GUINT64_FORMAT "), "
                 "WiFi_misc=+%" G_GUINT64_FORMAT,
                 telem->video_frames_sec, v_kbps, v_q_time / 1e6, v_q_bufs, video_drop_delta,
                 telem->audio_bufs_sec, a_kbps, a_q_time / 1e6, a_q_bufs, audio_drop_delta,
                 skew_ms,
                 udp_delta, udp_errors,
                 wifi_delta);
    }
  else
    {
      g_debug ("[MEASURE] Video: %2u fps (%5.0f kbps, q:%4.1f ms / %u bufs, drop=+%u) | "
               "Audio: %2u pkts/s (%4.0f kbps, q:%4.1f ms / %u bufs, drop=+%u) | "
               "Skew(V-A): %+6.1f ms | "
               "Drops: UDP_sndbuf=+%" G_GUINT64_FORMAT " (tot %" G_GUINT64_FORMAT "), "
               "WiFi_misc=+%" G_GUINT64_FORMAT,
               telem->video_frames_sec, v_kbps, v_q_time / 1e6, v_q_bufs, video_drop_delta,
               telem->audio_bufs_sec, a_kbps, a_q_time / 1e6, a_q_bufs, audio_drop_delta,
               skew_ms,
               udp_delta, udp_errors,
               wifi_delta);
    }

  telem->video_frames_sec = 0;
  telem->video_bytes_sec = 0;
  telem->audio_bufs_sec = 0;
  telem->audio_bytes_sec = 0;

  return G_SOURCE_CONTINUE;
}

static void
free_telemetry (gpointer data)
{
  WfdTelemetry *telem = data;
  if (telem->timer_id)
    g_source_remove (telem->timer_id);
  g_weak_ref_clear (&telem->pipeline_ref);
  g_weak_ref_clear (&telem->queue_video_ref);
  g_weak_ref_clear (&telem->queue_audio_ref);
  g_free (telem);
}

static void
wfd_telemetry_setup (GstElement *pipeline)
{
  GstElement *q_video = gst_bin_get_by_name (GST_BIN (pipeline), "wfd-mpegmux-video-queue");
  GstElement *q_audio = gst_bin_get_by_name (GST_BIN (pipeline), "wfd-mpegmux-audio-queue");
  GstElement *q_pre_encoder = gst_bin_get_by_name (GST_BIN (pipeline), "wfd-pre-encoder-queue");

  WfdTelemetry *telem = g_new0 (WfdTelemetry, 1);
  g_weak_ref_init (&telem->pipeline_ref, pipeline);
  g_weak_ref_init (&telem->queue_video_ref, q_video);
  g_weak_ref_init (&telem->queue_audio_ref, q_audio);

  telem->last_video_pts = GST_CLOCK_TIME_NONE;
  telem->last_audio_pts = GST_CLOCK_TIME_NONE;
  telem->last_udp_sndbuf_errors = get_udp_sndbuf_errors ();
  telem->last_wifi_drops = get_wifi_drops ();

  if (q_video)
    {
      g_autoptr(GstPad) pad = gst_element_get_static_pad (q_video, "sink");
      if (pad)
        gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, telemetry_video_sink_probe, telem, NULL);
      g_clear_object (&q_video);
    }

  if (q_audio)
    {
      g_autoptr(GstPad) pad = gst_element_get_static_pad (q_audio, "sink");
      if (pad)
        gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, telemetry_audio_sink_probe, telem, NULL);
      g_signal_connect (q_audio, "overrun", G_CALLBACK (on_queue_audio_overrun), telem);
      g_clear_object (&q_audio);
    }

  if (q_pre_encoder)
    {
      g_signal_connect (q_pre_encoder, "overrun", G_CALLBACK (on_queue_video_overrun), telem);
      g_clear_object (&q_pre_encoder);
    }

  telem->timer_id = g_timeout_add_seconds (1, telemetry_timer_cb, telem);

  g_object_set_data_full (G_OBJECT (pipeline), "wfd-telemetry", telem, free_telemetry);
}

GstElement *
wfd_media_factory_create_video_element (WfdMediaFactory *self, GstBin *bin)
{
  g_autoptr(GstCaps) caps = NULL;
  g_autoptr(GstPad) encoding_perf_sink = NULL;
  g_autoptr(GstElement) source = NULL;

  QOSData *qos_data;

  GstElement *scale;
  GstElement *sinkfilter;
  GstElement *convert;
  GstElement *queue_pre_encoder;
  GstElement *encoder;
  GstElement *encoder_elem;
  GstElement *encoding_perf;
  GstElement *parse;
  GstElement *codecfilter;
  GstElement *queue_mpegmux_video;

  gboolean success = TRUE;

  /* Test input, will be replaced by real source */
  g_signal_emit (self, signals[SIGNAL_CREATE_SOURCE], 0, &source);
  g_assert (source);
  success &= gst_bin_add (bin, source);

  scale = gst_element_factory_make ("videoscale", "wfd-scale");
  g_object_set (scale,
                "qos", TRUE,
                NULL);
  success &= gst_bin_add (bin, scale);

  caps = gst_caps_new_simple ("video/x-raw",
                              "framerate", GST_TYPE_FRACTION, 30, 1,
                              "width", G_TYPE_INT, 1920,
                              "height", G_TYPE_INT, 1080,
                              NULL);
  sinkfilter = gst_element_factory_make ("capsfilter", "wfd-sinkfilter");
  success &= gst_bin_add (bin, sinkfilter);
  g_object_set (sinkfilter,
                "caps", caps,
                NULL);
  g_clear_pointer (&caps, gst_caps_unref);

  convert = gst_element_factory_make ("videoconvert", "wfd-videoconvert");
  g_object_set (convert,
                "qos", TRUE,
                NULL);
  success &= gst_bin_add (bin, convert);

  queue_pre_encoder = gst_element_factory_make ("queue", "wfd-pre-encoder-queue");
  g_object_set (queue_pre_encoder,
                "max-size-buffers", (guint) 1,
                "leaky", 2, /* GST_QUEUE_LEAK_DOWNSTREAM: drop stale unencoded raw frames under load */
                NULL);
  success &= gst_bin_add (bin, queue_pre_encoder);

  switch (wfd_media_factory_profiles[self->factory_profile].video_encoder)
    {
    case ELEMENT_OPENH264:
      encoder = gst_element_factory_make ("openh264enc", "wfd-encoder");
      encoder_elem = encoder;
      success &= gst_bin_add (bin, encoder);
      g_object_set (encoder,
                    "qos", TRUE,
                    "multi-thread", 1,
                    "usage-type", 1, /* screen */
                    "slice-mode", 1, /* n-slices */
                    "num-slices", 1,
                    "rate-control", 1, /* bitrate */
                    "gop-size", 30,
                    /* If frame skipping is too aggressive, then audio will
                     * drop out. So don't enable it. */
                    "enable-frame-skip", FALSE,
                    "scene-change-detection", TRUE,
                    "background-detection", TRUE,
                    /*"adaptive-quantization", FALSE,*/
                    /*"max-slice-size", 5000,*/
                    "complexity", 0,
                    /*"deblocking", 2,*/
                    NULL);

      /* Maybe try:
       *  - rate-control: 2, buffer*/
      break;

    case ELEMENT_X264:
      encoder = gst_element_factory_make ("x264enc", "wfd-encoder");
      encoder_elem = encoder;
      success &= gst_bin_add (bin, encoder);

      gst_preset_load_preset (GST_PRESET (encoder), "Profile Baseline");
      break;

    case ELEMENT_VAH264:
      encoder = gst_element_factory_make ("vah264enc", "wfd-encoder");
      encoder_elem = encoder;
      success &= gst_bin_add (bin, encoder);
      g_object_set (encoder,
                    "qos", TRUE,
                    "key-int-max", 30,
                    "num-slices", 1,
                    "cabac", FALSE,
                    "dct8x8", FALSE,
                    "b-frames", (guint) 0,
                    "ref-frames", (guint) 1,
                    "target-usage", (guint) 7, /* 7 = fastest encoding / lowest latency */
                    NULL);

      break;

    case ELEMENT_VAAPIH264:
      {
        GstElement *vaapi_encoder;
        GstElement *vaapi_convert;

        encoder = gst_bin_new ("wfd-encoder-bin");

        vaapi_convert = gst_element_factory_make ("vaapipostproc", "wfd-vaapi-convert");
        success &= gst_bin_add (GST_BIN (encoder), vaapi_convert);

        vaapi_encoder = gst_element_factory_make ("vaapih264enc", "wfd-encoder");
        encoder_elem = vaapi_encoder;
        success &= gst_bin_add (GST_BIN (encoder), vaapi_encoder);

        g_object_set (vaapi_encoder,
                      "qos", TRUE,
                      "rate-control", 2, /* constant bitrate */
                      "keyframe-period", 30,
                      "max-bframes", 0,
                      "refs", 1,
                      "num-slices", 1,
                      "cabac", FALSE,
                      "dct8x8", FALSE,
                      "compliance-mode", 0, /* strict */
                      NULL);

        gst_element_link (vaapi_convert, vaapi_encoder);


        gst_element_add_pad (encoder,
                             gst_ghost_pad_new ("sink",
                                                gst_element_get_static_pad (vaapi_convert,
                                                                            "sink")));
        gst_element_add_pad (encoder,
                             gst_ghost_pad_new ("src",
                                                gst_element_get_static_pad (vaapi_encoder,
                                                                            "src")));

        success &= gst_bin_add (bin, encoder);
        break;
      }

    default:
      g_assert_not_reached ();
    }
  g_object_set_data (G_OBJECT (encoder_elem), "wfd-encoder-impl", GINT_TO_POINTER (wfd_media_factory_profiles[self->factory_profile].video_encoder));

  encoding_perf = gst_element_factory_make ("identity", "wfd-measure-encoder-realtime");
  success &= gst_bin_add (bin, encoding_perf);
  qos_data = g_new0 (QOSData, 1);
  g_object_set_data_full (G_OBJECT (encoding_perf), "wfd-qos-data", qos_data, (GDestroyNotify) free_qos_data);
  g_signal_connect (encoding_perf, "handoff", G_CALLBACK (encoding_perf_handoff_cb), qos_data);
  encoding_perf_sink = gst_element_get_static_pad (encoding_perf, "sink");
  gst_pad_add_probe (encoding_perf_sink,
                     GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
                     encoding_perf_probe_cb,
                     qos_data,
                     NULL);

  /* Repack the H264 stream */
  parse = gst_element_factory_make ("h264parse", "wfd-h264parse");
  success &= gst_bin_add (bin, parse);
  g_object_set (parse,
                "config-interval", (gint) - 1,
                NULL);

  /* Permit both constrained-baseline and baseline. Would constrained-baseline be sufficient? */
  caps = gst_caps_from_string ("video/x-h264,stream-format=byte-stream,profile=constrained-baseline");
  gst_caps_append (caps,
                   gst_caps_from_string ("video/x-h264,stream-format=byte-stream,profile=baseline"));
  codecfilter = gst_element_factory_make ("capsfilter", "wfd-codecfilter");
  g_object_set (codecfilter,
                "caps", caps,
                NULL);
  g_clear_pointer (&caps, gst_caps_unref);
  success &= gst_bin_add (bin, codecfilter);

  queue_mpegmux_video = gst_element_factory_make ("queue", "wfd-mpegmux-video-queue");
  success &= gst_bin_add (bin, queue_mpegmux_video);
  g_object_set (queue_mpegmux_video,
                "max-size-buffers", (guint) 1000,
                "max-size-time", 500 * GST_MSECOND,
                "leaky", 0,
                NULL);

  success &= gst_element_link_many (source,
                                    scale,
                                    sinkfilter,
                                    convert,
                                    queue_pre_encoder,
                                    encoder,
                                    encoding_perf,
                                    parse,
                                    codecfilter,
                                    queue_mpegmux_video,
                                    NULL);

  if (!success)
    {
      GST_DEBUG_BIN_TO_DOT_FILE (bin,
                                 GST_DEBUG_GRAPH_SHOW_MEDIA_TYPE,
                                 "wfd-video-encoder-bin");
      g_error ("WfdMediaFactory: Error creating video encoding pipeline. If gstreamer is compiled with debugging and GST_DEBUG_DUMP_DOT_DIR is set, then the pipeline will have been dumped.");
    }

  return (GstElement *) g_steal_pointer (&queue_mpegmux_video);
}

GstBin *
wfd_media_factory_create_audio_element (WfdMediaFactory *self)
{
  g_autoptr(GstElement) audio_source = NULL;
  gboolean success = TRUE;

  if (wfd_media_factory_profiles[self->factory_profile].audio_encoder == ELEMENT_AUDIO_NONE)
    return NULL;

  g_signal_emit (self, signals[SIGNAL_CREATE_AUDIO_SOURCE], 0, &audio_source);

  if (!audio_source)
    return NULL;

  g_autoptr(GstCaps) caps = NULL;
  g_autoptr(GstBin) audio_pipeline = NULL;

  GstElement *audioencoder;
  GstElement *audioresample;
  GstElement *audioconvert;
  GstElement *aacparse;
  GstElement *queue_mpegmux_audio;

  audio_pipeline = GST_BIN (gst_bin_new ("wfd-audio"));
  /* The audio pipeline is disabled by default, we hook it up and
   * enable it during configuration. */
  gst_element_set_locked_state (GST_ELEMENT (audio_pipeline), TRUE);

  success &= gst_bin_add (audio_pipeline, audio_source);

  audioresample = gst_element_factory_make ("audioresample", "wfd-audio-resample");
  success &= gst_bin_add (audio_pipeline, audioresample);

  audioconvert = gst_element_factory_make ("audioconvert", "wfd-audio-convert");
  success &= gst_bin_add (audio_pipeline, audioconvert);

  switch (wfd_media_factory_profiles[self->factory_profile].audio_encoder)
    {
    case ELEMENT_AAC_FDK:
      audioencoder = gst_element_factory_make ("fdkaacenc", "wfd-audio-aac-enc");
      break;

    case ELEMENT_AAC_FAAC:
      audioencoder = gst_element_factory_make ("faac", "wfd-audio-aac-enc");
      break;

    case ELEMENT_AAC_AVENC:
      audioencoder = gst_element_factory_make ("avenc_aac", "wfd-audio-aac-enc");
      g_object_set (audioencoder,
                    "bitrate", 192000,
                    "threads", 1,
                    NULL);
      break;

    default:
      g_assert_not_reached ();
    }
  success &= gst_bin_add (audio_pipeline, audioencoder);

  aacparse = gst_element_factory_make ("aacparse", "wfd-audio-aac-parse");
  success &= gst_bin_add (audio_pipeline, aacparse);

  queue_mpegmux_audio = gst_element_factory_make ("queue", "wfd-mpegmux-audio-queue");
  g_object_set (queue_mpegmux_audio,
                "max-size-buffers", (guint) 100000,
                "max-size-time", 500 * GST_MSECOND,
                "leaky", 0,
                NULL);
  success &= gst_bin_add (audio_pipeline, queue_mpegmux_audio);

  caps = gst_caps_new_simple ("audio/mpeg",
                              "channels", G_TYPE_INT, 2,
                              "rate", G_TYPE_INT, 48000,
                              NULL);

  success &= gst_element_link_many (audio_source, audioresample, audioconvert, audioencoder, aacparse, NULL);
  success &= gst_element_link_filtered (aacparse, queue_mpegmux_audio, caps);
  g_clear_pointer (&caps, gst_caps_unref);

  gst_element_add_pad (GST_ELEMENT (audio_pipeline),
                       gst_ghost_pad_new ("src",
                                          gst_element_get_static_pad (queue_mpegmux_audio,
                                                                      "src")));

  if (!success)
    {
      GST_DEBUG_BIN_TO_DOT_FILE (audio_pipeline,
                                 GST_DEBUG_GRAPH_SHOW_MEDIA_TYPE,
                                 "wfd-audio-encoder-bin");
      g_error ("WfdMediaFactory: Error creating audio encoding pipeline. If gstreamer is compiled with debugging and GST_DEBUG_DUMP_DOT_DIR is set, then the pipeline will have been dumped.");
    }

  return (GstBin *) g_steal_pointer (&audio_pipeline);
}

GstElement *
wfd_media_factory_create_element (GstRTSPMediaFactory *factory, const GstRTSPUrl *url)
{
  g_autoptr(GstBin) bin = NULL;
  g_autoptr(GstBin) audio_pipeline = NULL;
  WfdMediaFactory *self = WFD_MEDIA_FACTORY (factory);

  GstElement *queue_mpegmux_video;
  GstElement *mpegmux;
  GstElement *queue_pre_payloader;
  GstElement *payloader;
  gboolean success = TRUE;

  bin = GST_BIN (gst_bin_new ("nd-wfd-pipeline"));

  queue_mpegmux_video = wfd_media_factory_create_video_element (self, bin);

  /* TODO: With gstreamer 1.17 we should be able to set things up so
   *       that audio frames are still send even if there are no new
   *       video frames. At that point, some semantics should be
   *       changed like doing proper variable framerate and such.
   *       This is possible as mpegtsmux was being ported to GstAggregator.
   */
  mpegmux = gst_element_factory_make ("mpegtsmux", "wfd-mpegtsmux");
  success &= gst_bin_add (bin, mpegmux);
  g_object_set (mpegmux,
                "alignment", (gint) 7, /* Force the correct alignment for UDP */
                NULL);


  queue_pre_payloader = gst_element_factory_make ("queue", "wfd-pre-payloader-queue");
  success &= gst_bin_add (bin, queue_pre_payloader);
  g_object_set (queue_pre_payloader,
                "max-size-buffers", (guint) 1,
                "leaky", 0,
                NULL);

  payloader = gst_element_factory_make ("rtpmp2tpay", "pay0");
  success &= gst_bin_add (bin, payloader);
  g_object_set (payloader,
                "ssrc", 1,
                /* Perfect is in relation to the input buffers, but we want the
                 * proper clock from when the packet was sent. */
                "perfect-rtptime", FALSE,
                "timestamp-offset", (guint) 0,
                "seqnum-offset", (gint) 0,
                NULL);

  /* The WFD specification says we should use stream ID 0x1011. */
  success &= gst_element_link_pads (queue_mpegmux_video, "src", mpegmux, "sink_4113");
  success &= gst_element_link_many (mpegmux,
                                    queue_pre_payloader,
                                    payloader,
                                    NULL);


  /* Add audio elements */
  audio_pipeline = wfd_media_factory_create_audio_element (self);
  if (audio_pipeline != NULL)
    success &= gst_bin_add (bin, GST_ELEMENT (g_object_ref (audio_pipeline)));

  GST_DEBUG_BIN_TO_DOT_FILE (bin,
                             GST_DEBUG_GRAPH_SHOW_MEDIA_TYPE,
                             "nd-wfd-pipeline");
  if (!success)
    {
      g_error ("WfdMediaFactory: Error creating encoding pipeline. If gstreamer is compiled with debugging and GST_DEBUG_DUMP_DOT_DIR is set, then the pipeline will have been dumped.");
      g_clear_object (&bin);
    }

  return (GstElement *) g_steal_pointer (&bin);
}

static GstElement *
wfd_media_factory_create_pipeline (GstRTSPMediaFactory *factory, GstRTSPMedia *media)
{
  GstElement *pipeline;

  pipeline = GST_RTSP_MEDIA_FACTORY_CLASS (wfd_media_factory_parent_class)->create_pipeline (factory, media);

  /* 30ms pipeline latency allows the lowest possible glass-to-glass delay
   * for interactive mouse and screen responsiveness. */
  gst_pipeline_set_latency (GST_PIPELINE (pipeline), 30 * GST_MSECOND);

  wfd_telemetry_setup (pipeline);

  return pipeline;
}

guint
wfd_calculate_bitrate_kbit (WfdParams *params)
{
  WfdVideoCodec *codec = params->selected_codec;
  WfdResolution *resolution = params->selected_resolution;
  guint bitrate_kbit = wfd_video_codec_get_max_bitrate_kbit (codec);
  gboolean safe_mode = wfd_get_safe_mode ();

  if (safe_mode)
    {
      /* Shipped behavior: limit initial video bitrate to 512kByte/s (4096 kbit/s) */
      bitrate_kbit = MIN (bitrate_kbit, 512 * 8);
    }
  else
    {
      guint pixels = resolution ? (resolution->width * resolution->height) : (1920 * 1080);
      if (pixels > 1920 * 1080)
        {
          /* Scale bitrate with resolution for 1440p / 4K UHD up to 35 Mbps or codec limit */
          guint scaled_kbit = (guint) (((guint64) 9216 * pixels) / (1920 * 1080));
          scaled_kbit = MIN (scaled_kbit, 35000);
          bitrate_kbit = MIN (bitrate_kbit, scaled_kbit);
        }
      else
        {
          /* 9 Mbps (9216 kbit/s): visually crisp on 1080p desktop text */
          bitrate_kbit = MIN (bitrate_kbit, 1152 * 8);
        }
    }

  return bitrate_kbit;
}

guint
wfd_calculate_socket_buffer_size (guint bitrate_kbit)
{
  if (bitrate_kbit <= 9216)
    return 327680; /* 320 KB baseline: eliminates the 2 drops/sec keyframe truncation */

  /* For higher bitrates (e.g. 4K at 25-35 Mbps), scale proportionately */
  guint64 buf_bytes = (((guint64) bitrate_kbit * 327680) / 9216);
  buf_bytes = MIN (buf_bytes, 2097152); /* Cap at 2 MB max */
  /* Round up to nearest 64 KB block boundary */
  return (guint) (((buf_bytes + 65535) / 65536) * 65536);
}

WfdMediaQuirks
wfd_configure_media_element (GstBin *bin, WfdParams *params)
{
  g_autoptr(GstCaps) caps = NULL;
  g_autoptr(GstElement) srcfilter = NULL;
  g_autoptr(GstElement) sinkfilter = NULL;
  g_autoptr(GstElement) codecfilter = NULL;
  g_autoptr(GstElement) encoder = NULL;
  g_autoptr(GstElement) audio_pipeline = NULL;
  g_autoptr(GstElement) mpegmux = NULL;
  WfdMediaQuirks quirks = 0;
  WfdVideoCodec *codec = params->selected_codec;
  WfdResolution *resolution = params->selected_resolution;
  WfdGstElement encoder_impl;
  WfdH264ProfileFlags profile;
  guint gop_size = resolution->refresh_rate;
  guint bitrate_kbit = wfd_calculate_bitrate_kbit (params);

  gboolean safe_mode = wfd_get_safe_mode ();
  gboolean use_high_profile = (!safe_mode && (codec->profile & WFD_H264_PROFILE_HIGH));

  encoder = gst_bin_get_by_name (bin, "wfd-encoder");
  encoder_impl = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (encoder), "wfd-encoder-impl"));

  g_message ("WfdMediaFactory: Configuring encoder impl=%d resolution=%dx%d@%d bitrate=%u kbit/s high_profile=%d safe_mode=%d",
             encoder_impl, resolution->width, resolution->height, resolution->refresh_rate,
             bitrate_kbit, use_high_profile, safe_mode);

  if (resolution->interlaced)
    g_warning ("Resolution should never be set to interlaced as that is not supported with all codecs.");

  if (encoder_impl == ELEMENT_VAAPIH264)
    quirks = WFD_QUIRK_NO_IDR;

  if (params->rtcp_port_invalid)
    {
      g_debug ("WfdMediaFactory: Detected potential RTCP port issue, disabling keep-alive");
      quirks |= WFD_QUIRK_NO_KEEPALIVE;
    }

  /* Decrease the number of keyframes if the device is able to request
   * IDRs by itself.
   * Note that VAAPI H264 appears to run into an assertion error in version 1.14.4 */
  if (params->idr_request_capability && !(quirks & WFD_QUIRK_NO_IDR))
    gop_size = 10 * resolution->refresh_rate;

  srcfilter = gst_bin_get_by_name (bin, "srcfilter");
  if (srcfilter != NULL)
    {
      caps = gst_caps_new_simple ("video/x-raw",
                                  "max-framerate", GST_TYPE_FRACTION, resolution->refresh_rate, 1,
                                  "width", G_TYPE_INT, resolution->width,
                                  "height", G_TYPE_INT, resolution->height,
                                  NULL);

      g_object_set (srcfilter,
                    "caps", caps,
                    NULL);
      g_clear_pointer (&caps, gst_caps_unref);
    }

  caps = gst_caps_new_simple ("video/x-raw",
                              "framerate", GST_TYPE_FRACTION, resolution->refresh_rate, 1,
                              "width", G_TYPE_INT, resolution->width,
                              "height", G_TYPE_INT, resolution->height,
                              NULL);

  sinkfilter = gst_bin_get_by_name (bin, "wfd-sinkfilter");
  g_object_set (sinkfilter,
                "caps", caps,
                NULL);
  g_clear_pointer (&caps, gst_caps_unref);

  switch (encoder_impl)
    {
    case ELEMENT_OPENH264:
      /* We could set multi-thread/num-slices to codec->max_slice_num; but not sure
       * if that works realiably, and simply using one slice is on the safe side
       */
      profile = WFD_H264_PROFILE_BASE;
      g_object_set (encoder,
                    "max-bitrate", (guint) bitrate_kbit * 1024,
                    "bitrate", (guint) bitrate_kbit * 1024,
                    "gop-size", gop_size,
                    NULL);
      break;

    case ELEMENT_X264:
      if (use_high_profile)
        {
          profile = WFD_H264_PROFILE_HIGH;
          gst_preset_load_preset (GST_PRESET (encoder), "Profile High");
        }
      else
        {
          profile = WFD_H264_PROFILE_BASE;
          gst_preset_load_preset (GST_PRESET (encoder), "Profile Baseline");
        }

      g_object_set (encoder,
                    "qos", TRUE,
                    "pass", 4, /* constant bit rate encoding */
                    "tune", 0x4, /* zero latency */
                    "speed-preset", 1, /* ultrafast */
                    "rc-lookahead", 1,
                    "threads", 1,
                    "vbv-buf-capacity", 50,
                    "dct8x8", use_high_profile,
                    "ref", 1,
                    "cabac", use_high_profile,
                    "sync-lookahead", 0,
                    "b-adapt", FALSE,
                    "bframes", (guint) 0,
                    "rc-lookahead", 0,
                    "key-int-max", (guint) gop_size,
                    "interlaced", resolution->interlaced,
                    "bitrate",  bitrate_kbit,
                    "insert-vui", TRUE,
                    "sliced-threads", FALSE,
                    NULL);
      break;

    case ELEMENT_VAH264:
      if (use_high_profile)
        profile = WFD_H264_PROFILE_HIGH;
      else
        profile = WFD_H264_PROFILE_BASE;

      g_object_set (encoder,
                    "key-int-max", (guint) gop_size,
                    "bitrate",  bitrate_kbit,
                    "cabac", use_high_profile,
                    "dct8x8", use_high_profile,
                    "b-frames", (guint) 0,
                    "ref-frames", (guint) 1,
                    "target-usage", (guint) 7, /* 7 = fastest encoding / lowest latency */
                    "cpb-size", (guint) (bitrate_kbit / 4), /* 250ms CPB buffer cap */
                    NULL);
      break;

    case ELEMENT_VAAPIH264:
      if (use_high_profile)
        profile = WFD_H264_PROFILE_HIGH;
      else
        profile = WFD_H264_PROFILE_BASE;

      g_object_set (encoder,
                    "keyframe-period", (guint) gop_size,
                    "bitrate",  bitrate_kbit,
                    "cabac", use_high_profile,
                    "dct8x8", use_high_profile,
                    NULL);
      break;

    default:
      g_assert_not_reached ();
    }

  if (profile == WFD_H264_PROFILE_HIGH)
    caps = gst_caps_from_string ("video/x-h264,stream-format=byte-stream,profile=high");
  else
    {
      /* Permit both constrained-baseline and baseline. Would constrained-baseline be sufficient? */
      caps = gst_caps_from_string ("video/x-h264,stream-format=byte-stream,profile=constrained-baseline");
      gst_caps_append (caps,
                       gst_caps_from_string ("video/x-h264,stream-format=byte-stream,profile=baseline"));
    }

  codecfilter = gst_bin_get_by_name (bin, "wfd-codecfilter");
  g_object_set (codecfilter,
                "caps", caps,
                NULL);
  g_clear_pointer (&caps, gst_caps_unref);

  g_message ("WfdMediaFactory: Configuring audio: audio_pipeline=%p, selected_audio_codec=%p",
             audio_pipeline, params->selected_audio_codec);
  audio_pipeline = gst_bin_get_by_name (bin, "wfd-audio");
  mpegmux = gst_bin_get_by_name (bin, "wfd-mpegtsmux");
  if (audio_pipeline)
    {
      gst_element_unlink (audio_pipeline, mpegmux);

      if (params->selected_audio_codec)
        {
          /* We currently only handle AAC with 2 channels and 48kHz */
          g_assert (params->selected_audio_codec->type == WFD_AUDIO_AAC);
          g_assert (params->selected_audio_codec->modes == 0x1);

          gst_element_set_locked_state (GST_ELEMENT (audio_pipeline), FALSE);

          /* Hook up the audio channel */
          if (gst_element_link_pads (audio_pipeline, "src", mpegmux, "sink_4352"))
            g_message ("WfdMediaFactory: Successfully linked audio pipeline to mpegtsmux sink_4352");
          else
            g_warning ("WfdMediaFactory: Failed to link audio pipeline to mpegtsmux sink_4352!");
        }
      else
        {
          g_message ("WfdMediaFactory: No audio codec selected, keeping audio pipeline disabled.");
          gst_element_set_locked_state (GST_ELEMENT (audio_pipeline), TRUE);
          gst_element_set_state (GST_ELEMENT (audio_pipeline), GST_STATE_NULL);
        }
    }

  GST_DEBUG_BIN_TO_DOT_FILE (bin,
                             GST_DEBUG_GRAPH_SHOW_ALL,
                             "nd-wfd-pipeline-configured");

  return quirks;
}

GstRTSPMedia *
wfd_media_factory_construct (GstRTSPMediaFactory *factory, const GstRTSPUrl *url)
{
  GstRTSPMedia *res;
  GstRTSPStream *stream;

  res = GST_RTSP_MEDIA_FACTORY_CLASS (wfd_media_factory_parent_class)->construct (factory, url);

  stream = gst_rtsp_media_get_stream (res, 0);
  gst_rtsp_stream_set_control (stream, "streamid=0");
  g_debug ("WfdMedia init: Got %d streams", gst_rtsp_media_n_streams (res));

  return res;
}

WfdMediaFactory *
wfd_media_factory_new (void)
{
  return g_object_new (WFD_TYPE_MEDIA_FACTORY, NULL);
}

void
wfd_media_factory_finalize (GObject *object)
{
  g_debug ("WfdMediaFactory: Finalize");

  G_OBJECT_CLASS (wfd_media_factory_parent_class)->finalize (object);
}

static void
wfd_media_factory_class_init (WfdMediaFactoryClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GstRTSPMediaFactoryClass *media_factory_class = GST_RTSP_MEDIA_FACTORY_CLASS (klass);

  object_class->finalize = wfd_media_factory_finalize;

  media_factory_class->create_element = wfd_media_factory_create_element;
  media_factory_class->create_pipeline = wfd_media_factory_create_pipeline;
  media_factory_class->construct = wfd_media_factory_construct;

  signals[SIGNAL_CREATE_SOURCE] =
    g_signal_new ("create-source", WFD_TYPE_MEDIA_FACTORY, G_SIGNAL_RUN_LAST,
                  0,
                  g_signal_accumulator_first_wins, NULL,
                  NULL,
                  GST_TYPE_ELEMENT, 0);

  signals[SIGNAL_CREATE_AUDIO_SOURCE] =
    g_signal_new ("create-audio-source", WFD_TYPE_MEDIA_FACTORY, G_SIGNAL_RUN_LAST,
                  0,
                  g_signal_accumulator_first_wins, NULL,
                  NULL,
                  GST_TYPE_ELEMENT, 0);
}

static gboolean
wfd_gst_element_present (WfdGstElement element)
{
  g_autoptr(GstElementFactory) encoder_factory = NULL;

  /* -1 = not found
   *  0 = not checked
   *  1 = found
   */
  static gint8 found_elements[ELEMENT_NONE] = {0};

  if (element == ELEMENT_VIDEO_NONE || element == ELEMENT_AUDIO_NONE)
    return TRUE; /* is "nothing" found? yes! */

  if (found_elements[element] != 0)
    return found_elements[element] == 1;

  encoder_factory = gst_element_factory_find (wfd_gst_elements[element]);

  if (encoder_factory != NULL)
    {
      g_debug ("WfdMediaFactory: Found %s gst element.", wfd_gst_elements[element]);
      found_elements[element] = 1;
      return TRUE;
    }

  found_elements[element] = -1;
  return FALSE;
}

static gint
wfd_gst_media_profile_present (WfdMediaProfile media_profile)
{
  gint factory_profile;

  g_debug ("WfdMediaFactory: Checking profile: %d", media_profile);

  if (media_profile < 0 || media_profile >= PROFILE_LAST)
    return -1;

  for (factory_profile = 0; factory_profile < (sizeof (wfd_media_factory_profiles) / sizeof (wfd_media_factory_profiles[0])); ++factory_profile)
    {
      if (wfd_media_factory_profiles[factory_profile].media_profile == media_profile &&
          wfd_gst_element_present (wfd_media_factory_profiles[factory_profile].video_encoder) &&
          wfd_gst_element_present (wfd_media_factory_profiles[factory_profile].audio_encoder) &&
          wfd_gst_element_present (wfd_media_factory_profiles[factory_profile].muxer))
        {
          g_debug ("WfdMediaFactory: Found elements for media profile: %d", media_profile);
          return factory_profile;
        }
    }

  return -1;
}

gboolean
wfd_media_factory_lookup_encoders (WfdMediaFactory *self,
                                   WfdMediaProfile  media_profile,
                                   GStrv           *missing_video,
                                   GStrv           *missing_audio)
{
  gint factory_profile;

  *missing_video = NULL;
  *missing_audio = NULL;

  /* check for particular profile */
  if (media_profile != PROFILE_LAST)
    {
      factory_profile = wfd_gst_media_profile_present (media_profile);
      if (factory_profile == -1)
        goto missing_elements;

      self->factory_profile = factory_profile;
      return TRUE;
    }

  /* PROFILE_HIGH_H264 */
  if ((factory_profile = wfd_gst_media_profile_present (PROFILE_HIGH_H264)) != -1)
    {
      self->factory_profile = factory_profile;
      return TRUE;
    }

  /* PROFILE_BASE_H264 */
  if ((factory_profile = wfd_gst_media_profile_present (PROFILE_BASE_H264)) != -1)
    {
      self->factory_profile = factory_profile;
      return TRUE;
    }

missing_elements:
  switch (media_profile)
    {
    case PROFILE_LAST:
    case PROFILE_BASE_H264:
      if  (!wfd_gst_element_present (ELEMENT_OPENH264) &&
           !wfd_gst_element_present (ELEMENT_X264) &&
           !wfd_gst_element_present (ELEMENT_VAH264) &&
           !wfd_gst_element_present (ELEMENT_VAAPIH264))
        {
          gchar *missing[5] = { (gchar *) wfd_gst_elements[ELEMENT_OPENH264],
                                (gchar *) wfd_gst_elements[ELEMENT_X264],
                                (gchar *) wfd_gst_elements[ELEMENT_VAH264],
                                (gchar *) wfd_gst_elements[ELEMENT_VAAPIH264],
                                NULL };
          *missing_video = (GStrv) g_strdupv (missing);
        }
      /* use missing_video for muxer as well (legacy reasons) */
      else if (!wfd_gst_element_present (ELEMENT_MPEGTS))
        {
          gchar *missing[2] = { (gchar *) wfd_gst_elements[ELEMENT_MPEGTS], NULL };
          *missing_video = (GStrv) g_strdupv (missing);
        }

      break;

    case PROFILE_HIGH_H264:
      if (!wfd_gst_element_present (ELEMENT_X264) &&
          !wfd_gst_element_present (ELEMENT_VAH264) &&
          !wfd_gst_element_present (ELEMENT_VAAPIH264))
        {
          gchar *missing[4] = { (gchar *) wfd_gst_elements[ELEMENT_X264],
                                (gchar *) wfd_gst_elements[ELEMENT_VAH264],
                                (gchar *) wfd_gst_elements[ELEMENT_VAAPIH264],
                                NULL };
          *missing_video = (GStrv) g_strdupv (missing);
        }
      /* use missing_video for muxer as well (legacy reasons) */
      else if (!wfd_gst_element_present (ELEMENT_MPEGTS))
        {
          gchar *missing[2] = { (gchar *) wfd_gst_elements[ELEMENT_MPEGTS], NULL };
          *missing_video = (GStrv) g_strdupv (missing);
        }

      break;

    default:
      break;
    }

  if (!wfd_gst_element_present (ELEMENT_AAC_FDK) &&
      !wfd_gst_element_present (ELEMENT_AAC_AVENC) &&
      !wfd_gst_element_present (ELEMENT_AAC_FAAC))
    {
      gchar *missing[4] = { (gchar *) wfd_gst_elements[ELEMENT_AAC_FDK],
                            (gchar *) wfd_gst_elements[ELEMENT_AAC_AVENC],
                            (gchar *) wfd_gst_elements[ELEMENT_AAC_FAAC],
                            NULL };
      *missing_audio = (GStrv) g_strdupv (missing);
    }

  return FALSE;
}

static void
wfd_media_factory_init (WfdMediaFactory *self)
{
  GstRTSPMediaFactory *media_factory = GST_RTSP_MEDIA_FACTORY (self);

  gst_rtsp_media_factory_set_media_gtype (media_factory, WFD_TYPE_MEDIA);
  gst_rtsp_media_factory_set_suspend_mode (media_factory, GST_RTSP_SUSPEND_MODE_RESET);
  gst_rtsp_media_factory_set_buffer_size (media_factory, 327680);
}
