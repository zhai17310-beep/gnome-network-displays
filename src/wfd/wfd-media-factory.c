#include "gnome-network-displays-config.h"
#include "wfd-media-factory.h"
#include "../nd-media-encoders.h"
#include "wfd-media.h"

static const gchar * wfd_gst_elements[ELEMENT_NONE + 1] = {
  [ELEMENT_OPENH264] = "openh264enc",
  [ELEMENT_X264] = "x264enc",
  [ELEMENT_VAH264] = "vah264enc",
  [ELEMENT_VAAPIH264] = "vaapih264enc",
  [ELEMENT_VIDEO_NONE] = NULL,

  [ELEMENT_AAC_FDK] = "fdkaacenc",
  [ELEMENT_AAC_VO] = "voaacenc",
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

/* How long mpegtsmux waits for every pad; it adds to the pipeline latency. */
#define WFD_MUX_LATENCY (200 * GST_MSECOND)

static void
encoding_perf_handoff_cb (GstElement *elem, GstBuffer *buf, gpointer user_data)
{
  g_autoptr(GstClock) clock = NULL;
  QOSData *qos_data = user_data;
  GstClockTimeDiff now;

  clock = gst_element_get_clock (elem);
  if (!clock)
    return;

  now = MAX (0, GST_CLOCK_DIFF (gst_element_get_base_time (elem), gst_clock_get_time (clock)));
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

  if (!(info->type & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM))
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
                /* Preserve aspect ratio (letterbox) rather than stretch when the
                 * source aspect changes, e.g. after a monitor rotation. */
                "add-borders", TRUE,
                NULL);
  success &= gst_bin_add (bin, scale);

  /* Pin square pixels: with the size fixed but the pixel-aspect-ratio left
   * open, videoscale satisfies an aspect mismatch (e.g. a portrait phone
   * panel into a 16:9 stream) by going anamorphic instead of adding the
   * borders requested above — and receivers assume square pixels, so the
   * picture arrives stretched. */
  caps = gst_caps_new_simple ("video/x-raw",
                              "framerate", GST_TYPE_FRACTION, 30, 1,
                              "width", G_TYPE_INT, 1920,
                              "height", G_TYPE_INT, 1080,
                              "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1,
                              NULL);
  sinkfilter = gst_element_factory_make ("capsfilter", "wfd-sinkfilter");
  success &= gst_bin_add (bin, sinkfilter);
  g_object_set (sinkfilter,
                "caps", caps,
                NULL);
  g_clear_pointer (&caps, gst_caps_unref);

  /* The VA encoder only accepts NV12, so convert on the GPU when it is in use.
   * vapostproc is absent if the driver has no VideoProc entrypoint. */
  convert = NULL;
  if (wfd_media_factory_profiles[self->factory_profile].video_encoder == ELEMENT_VAH264)
    convert = gst_element_factory_make ("vapostproc", "wfd-videoconvert");
  if (!convert)
    convert = gst_element_factory_make ("videoconvert", "wfd-videoconvert");
  g_object_set (convert,
                "qos", TRUE,
                NULL);
  success &= gst_bin_add (bin, convert);

  queue_pre_encoder = gst_element_factory_make ("queue", "wfd-pre-encoder-queue");
  g_object_set (queue_pre_encoder,
                "max-size-buffers", (guint) 1,
                "leaky", 0,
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
      /* Bound the encoder's reported latency already at construction time.
       * wfd_configure_media_element () sets these again later, but the
       * pipeline's latency can be negotiated before it runs, and x264enc's
       * defaults (40-frame rc-lookahead plus frame threads) report a minimum
       * latency of over 2 s. That exceeds the mpegtsmux queues' bound and
       * makes the aggregator fail latency negotiation (min > max), producing
       * clock errors during streaming. */
      g_object_set (encoder,
                    "tune", 0x4, /* zero latency */
                    "speed-preset", 1, /* ultrafast */
                    "rc-lookahead", 0,
                    "sync-lookahead", 0,
                    "b-adapt", FALSE,
                    "bframes", (guint) 0,
                    "sliced-threads", FALSE,
                    "threads", 1,
                    NULL);
      break;

    case ELEMENT_VAH264:
      {
        NdMediaRateControl rate_control;

        encoder = gst_element_factory_make ("vah264enc", "wfd-encoder");
        encoder_elem = encoder;
        success &= gst_bin_add (bin, encoder);
        g_object_set (encoder,
                      "qos", TRUE,
                      "key-int-max", 30,
                      "num-slices", 1,
                      "cabac", FALSE,
                      "dct8x8", FALSE,
                      NULL);

        rate_control = nd_media_encoder_apply_rate_control (encoder);
        g_object_set_data (G_OBJECT (encoder),
                           "wfd-rate-control-cqp",
                           GINT_TO_POINTER (!nd_media_rate_control_uses_bitrate (rate_control)));

        break;
      }

    case ELEMENT_VAAPIH264:
      {
        GstElement *vaapi_encoder;
        GstElement *vaapi_convert;
        GstElement *encoder_sink;

        encoder = gst_bin_new ("wfd-encoder-bin");

        vaapi_convert = gst_element_factory_make ("vaapipostproc", "wfd-vaapi-convert");
        if (vaapi_convert)
          success &= gst_bin_add (GST_BIN (encoder), vaapi_convert);

        vaapi_encoder = gst_element_factory_make ("vaapih264enc", "wfd-encoder");
        encoder_elem = vaapi_encoder;
        success &= gst_bin_add (GST_BIN (encoder), vaapi_encoder);

        g_object_set (vaapi_encoder,
                      "qos", TRUE,
                      "keyframe-period", 30,
                      "max-bframes", 0,
                      "refs", 1,
                      "num-slices", 1,
                      "cabac", FALSE,
                      "dct8x8", FALSE,
                      "compliance-mode", 0, /* strict */
                      NULL);

        /* The gstreamer-vaapi rate-control enum is not filtered by driver
         * support, so probing it cannot detect what actually works (see
         * nd_media_encoder_apply_rate_control). Deliberately leave the
         * element on its CQP default — the only mode every driver
         * implements. */
        g_object_set_data (G_OBJECT (vaapi_encoder),
                           "wfd-rate-control-cqp",
                           GINT_TO_POINTER (TRUE));

        if (vaapi_convert)
          {
            success &= gst_element_link (vaapi_convert, vaapi_encoder);
            encoder_sink = vaapi_convert;
          }
        else
          encoder_sink = vaapi_encoder;

        {
          g_autoptr(GstPad) encoder_sink_pad = gst_element_get_static_pad (encoder_sink, "sink");

          gst_element_add_pad (encoder, gst_ghost_pad_new ("sink", encoder_sink_pad));
        }
        {
          g_autoptr(GstPad) encoder_src_pad = gst_element_get_static_pad (vaapi_encoder, "src");

          gst_element_add_pad (encoder, gst_ghost_pad_new ("src", encoder_src_pad));
        }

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
  /* Generous max-size-time: a queue's time bound caps the pipeline's maximum
   * latency, and if a transient encoder latency spike pushes the minimum
   * above it the mpegtsmux aggregator fails latency negotiation (min > max).
   * The queue only fills as needed, so the headroom adds no delay. */
  g_object_set (queue_mpegmux_video,
                "max-size-buffers", (guint) 1000,
                "max-size-time", (guint64) 3000 * GST_MSECOND,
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

  g_autoptr(GstCaps) raw_caps = NULL;
  g_autoptr(GstCaps) encoded_caps = NULL;
  g_autoptr(GstBin) audio_pipeline = NULL;

  GstElement *audioencoder;
  GstElement *audioparse;
  GstElement *audioresample;
  GstElement *audioconvert;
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
      g_object_set (audioencoder,
                    "bitrate", (gint) 128000,
                    NULL);
      break;

    case ELEMENT_AAC_VO:
      audioencoder = gst_element_factory_make ("voaacenc", "wfd-audio-aac-enc");
      g_object_set (audioencoder,
                    "bitrate", (gint) 128000,
                    NULL);
      break;

    case ELEMENT_AAC_FAAC:
      audioencoder = gst_element_factory_make ("faac", "wfd-audio-aac-enc");
      break;

    case ELEMENT_AAC_AVENC:
      audioencoder = gst_element_factory_make ("avenc_aac", "wfd-audio-aac-enc");
      g_object_set (audioencoder,
                    "bitrate", (gint) 128000,
                    NULL);
      break;

    default:
      g_assert_not_reached ();
    }
  success &= gst_bin_add (audio_pipeline, audioencoder);

  /* Some sinks freeze on the first frame if the AAC stream is not cleanly
   * framed; reparse the encoder output rather than passing it through. */
  audioparse = gst_element_factory_make ("aacparse", "wfd-audio-aac-parse");
  g_object_set (audioparse,
                "disable-passthrough", TRUE,
                NULL);
  success &= gst_bin_add (audio_pipeline, audioparse);

  queue_mpegmux_audio = gst_element_factory_make ("queue", "wfd-mpegmux-audio-queue");
  /* max-size-time bounds the maximum latency; see the video mpegmux queue. */
  g_object_set (queue_mpegmux_audio,
                "max-size-buffers", (guint) 100000,
                "max-size-time", (guint64) 3000 * GST_MSECOND,
                "leaky", 0,
                NULL);
  success &= gst_bin_add (audio_pipeline, queue_mpegmux_audio);

  raw_caps = gst_caps_new_simple ("audio/x-raw",
                                  "channels", G_TYPE_INT, 2,
                                  "rate", G_TYPE_INT, 48000,
                                  NULL);

  /* Pin the exact stream layout going into the muxer: bare audio/mpeg caps
   * leave the AAC framing ambiguous, which freezes picky sinks. */
  encoded_caps = gst_caps_new_simple ("audio/mpeg",
                                      "mpegversion", G_TYPE_INT, 4,
                                      "stream-format", G_TYPE_STRING, "raw",
                                      "framed", G_TYPE_BOOLEAN, TRUE,
                                      "channels", G_TYPE_INT, 2,
                                      "rate", G_TYPE_INT, 48000,
                                      NULL);

  success &= gst_element_link_many (audio_source, audioresample, audioconvert, NULL);
  success &= gst_element_link_filtered (audioconvert, audioencoder, raw_caps);
  success &= gst_element_link (audioencoder, audioparse);
  success &= gst_element_link_filtered (audioparse, queue_mpegmux_audio, encoded_caps);

  {
    g_autoptr(GstPad) src_pad = gst_element_get_static_pad (queue_mpegmux_audio, "src");

    gst_element_add_pad (GST_ELEMENT (audio_pipeline), gst_ghost_pad_new ("src", src_pad));
  }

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
                "latency", WFD_MUX_LATENCY, /* Wait for all pads to have caps/data before outputting */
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
  WfdMediaFactory *self = WFD_MEDIA_FACTORY (factory);
  GstClockTime latency;
  GstElement *pipeline;

  pipeline = GST_RTSP_MEDIA_FACTORY_CLASS (wfd_media_factory_parent_class)->create_pipeline (factory, media);

  /* The RTSP server's RTP udpsink runs with sync=TRUE, so the configured
   * latency directly paces the outgoing packets and becomes glass-to-glass
   * delay: keep it as low as the mux wait plus the selected encoder allow.
   * The hardware and x264 (zerolatency, bounded at construction time in
   * wfd_media_factory_create_video_element) encoders take a frame or two.
   * openh264 needs more headroom: after e.g. scene changes its latency
   * spikes for short periods without being reported in its minimum, and a
   * budget below that causes further issues downstream. */
  switch (wfd_media_factory_profiles[self->factory_profile].video_encoder)
    {
    case ELEMENT_OPENH264:
      latency = WFD_MUX_LATENCY + 300 * GST_MSECOND;
      break;

    default:
      latency = WFD_MUX_LATENCY + 50 * GST_MSECOND;
      break;
    }
  gst_pipeline_set_latency (GST_PIPELINE (pipeline), latency);

  return pipeline;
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
  guint bitrate_kbit = wfd_video_codec_get_max_bitrate_kbit (codec);

  /* If the sink provided a maximum bitrate via MS-WFDPE, use that.
   * Otherwise fall back to the shared resolution-based bitrate ladder so we
   * don't saturate the wifi link. */
  if (params->ms_max_bitrate > 0)
    {
      /* Not below 1 Mbit/s: a smaller cap would make the stream unusable. */
      guint32 ms_bitrate_kbit = MAX (params->ms_max_bitrate / 1000, 1000);
      bitrate_kbit = MIN (bitrate_kbit, ms_bitrate_kbit);
      g_debug ("WfdMediaFactory: Using MS-WFDPE max bitrate: %u kbit/s", bitrate_kbit);
    }
  else
    {
      guint ladder_kbit = nd_media_video_bitrate_for_size (resolution->width, resolution->height) / 1000;
      guint fallback_cap_kbit;

      /* Budget the stream from the shared ladder, like the Chromecast and
       * AirPlay protocol paths do (8 Mbit at 1080p-class areas, 12 for 1440p-class
       * incl. tall phone panels, 4 at 720p) — except 4K-class modes, which
       * keep this branch's historical 30 Mbit headroom instead of the
       * ladder's 20 so the picture is not starved. Still bounded by the
       * codec's level-derived maximum above. */
      if (ladder_kbit >= 20 * 1000)
        fallback_cap_kbit = 30 * 1000;
      else
        fallback_cap_kbit = ladder_kbit;

      bitrate_kbit = MIN (bitrate_kbit, fallback_cap_kbit);
    }

  if (resolution->interlaced)
    g_warning ("Resolution should never be set to interlaced as that is not supported with all codecs.");

  encoder = gst_bin_get_by_name (bin, "wfd-encoder");
  encoder_impl = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (encoder), "wfd-encoder-impl"));

  if (encoder_impl == ELEMENT_VAAPIH264)
    quirks = WFD_QUIRK_NO_IDR;

  if (params->secondary_rtp_port_invalid && !params->ms_rtcp_capability)
    {
      g_debug ("WfdMediaFactory: Sink sent a nonsensical secondary RTP port; disabling keep-alive");
      quirks |= WFD_QUIRK_NO_KEEPALIVE;
    }
  else if (params->ms_rtcp_capability)
    g_debug ("WfdMediaFactory: Sink supports MS-WFDPE RTCP capability");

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

  /* Square pixels, so an aspect mismatch is padded, not stretched (see
   * wfd_media_factory_create_video_element). */
  caps = gst_caps_new_simple ("video/x-raw",
                              "framerate", GST_TYPE_FRACTION, resolution->refresh_rate, 1,
                              "width", G_TYPE_INT, resolution->width,
                              "height", G_TYPE_INT, resolution->height,
                              "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1,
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
      if (codec->profile == WFD_H264_PROFILE_HIGH)
        {
          profile = codec->profile;
          gst_preset_load_preset (GST_PRESET (encoder), "Profile High");
        }
      else
        {
          profile = WFD_H264_PROFILE_BASE;
          gst_preset_load_preset (GST_PRESET (encoder), "Profile Baseline");
        }

      /* Note: x264enc's pass=4 is "quant" (constant quantizer), despite the
       * old comment here claiming constant bitrate; it silently disabled the
       * "bitrate" property below. The default pass=0 is the actual CBR mode. */
      g_object_set (encoder,
                    "qos", TRUE,
                    "pass", 0, /* constant bit rate encoding */
                    "tune", 0x4, /* zero latency */
                    "speed-preset", 1, /* ultrafast */
                    "threads", 1,
                    "vbv-buf-capacity", 250, /* sized to the pipeline's low-latency budget */
                    "dct8x8", FALSE,
                    "ref", 1,
                    "cabac", FALSE,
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
      if (codec->profile == WFD_H264_PROFILE_HIGH)
        profile = WFD_H264_PROFILE_HIGH;
      else
        profile = WFD_H264_PROFILE_BASE;

      if (GPOINTER_TO_INT (g_object_get_data (G_OBJECT (encoder), "wfd-rate-control-cqp")))
        {
          g_object_set (encoder,
                        "key-int-max", (guint) gop_size,
                        NULL);
        }
      else
        {
          g_object_set (encoder,
                        "key-int-max", (guint) gop_size,
                        "bitrate", bitrate_kbit,
                        NULL);
        }
      break;

    case ELEMENT_VAAPIH264:
      if (codec->profile == WFD_H264_PROFILE_HIGH)
        profile = WFD_H264_PROFILE_HIGH;
      else
        profile = WFD_H264_PROFILE_BASE;

      if (GPOINTER_TO_INT (g_object_get_data (G_OBJECT (encoder), "wfd-rate-control-cqp")))
        {
          g_object_set (encoder,
                        "keyframe-period", (guint) gop_size,
                        NULL);
        }
      else
        {
          g_object_set (encoder,
                        "keyframe-period", (guint) gop_size,
                        "bitrate", bitrate_kbit,
                        NULL);
        }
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

  g_debug ("An audiocodec has been selected: %s", params->selected_audio_codec ? "yes" : "no");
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
          gst_element_link_pads (audio_pipeline, "src", mpegmux, "sink_4352");
        }
      else
        {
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
  if (element == ELEMENT_VIDEO_NONE || element == ELEMENT_AUDIO_NONE)
    return TRUE; /* is "nothing" found? yes! */

  return nd_media_element_present (wfd_gst_elements[element]);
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
          /* The audio chain also needs aacparse (see create_audio_element);
           * without it, fall through to the AUDIO_NONE rows. */
          (wfd_media_factory_profiles[factory_profile].audio_encoder == ELEMENT_AUDIO_NONE ||
           nd_media_element_present ("aacparse")) &&
          wfd_gst_element_present (wfd_media_factory_profiles[factory_profile].muxer))
        {
          g_debug ("WfdMediaFactory: Found elements for media profile: %d using video=%s audio=%s",
                   media_profile,
                   wfd_gst_elements[wfd_media_factory_profiles[factory_profile].video_encoder] ? : "none",
                   wfd_gst_elements[wfd_media_factory_profiles[factory_profile].audio_encoder] ? : "none");
          return factory_profile;
        }
    }

  return -1;
}

gboolean
wfd_media_factory_lookup_encoders (WfdMediaFactory *self,
                                   WfdMediaProfile  media_profile,
                                   GStrv           *missing_video,
                                   GStrv           *missing_audio,
                                   GStrv           *missing_muxer)
{
  gint factory_profile;

  *missing_video = NULL;
  *missing_audio = NULL;
  *missing_muxer = NULL;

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
      else if (!wfd_gst_element_present (ELEMENT_MPEGTS))
        {
          gchar *missing[2] = { (gchar *) wfd_gst_elements[ELEMENT_MPEGTS], NULL };
          *missing_muxer = (GStrv) g_strdupv (missing);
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
      else if (!wfd_gst_element_present (ELEMENT_MPEGTS))
        {
          gchar *missing[2] = { (gchar *) wfd_gst_elements[ELEMENT_MPEGTS], NULL };
          *missing_muxer = (GStrv) g_strdupv (missing);
        }

      break;

    default:
      break;
    }

  if (!wfd_gst_element_present (ELEMENT_AAC_FDK) &&
      !wfd_gst_element_present (ELEMENT_AAC_VO) &&
      !wfd_gst_element_present (ELEMENT_AAC_AVENC) &&
      !wfd_gst_element_present (ELEMENT_AAC_FAAC))
    {
      gchar *missing[5] = { (gchar *) wfd_gst_elements[ELEMENT_AAC_FDK],
                            (gchar *) wfd_gst_elements[ELEMENT_AAC_VO],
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
  gst_rtsp_media_factory_set_buffer_size (media_factory, 65536);
}
