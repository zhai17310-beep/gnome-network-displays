/* nd-pw-sink.c
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "nd-pw-sink.h"

#include <math.h>
#include <string.h>

#include <gst/app/gstappsrc.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <spa/pod/builder.h>
#include <spa/utils/result.h>

/* node.name prefix; the display shortid is appended so concurrent sessions and
 * the display-store identity work never collide. Kept identical to the old PA
 * sink name so anything keyed on it keeps working. */
#define ND_PW_SINK_NODE "gnome_network_displays"

/* One fixed capture format. F32 is the graph-native float PipeWire mixes in and
 * 48000 is Opus' native rate; the per-protocol audioconvert/audioresample in the
 * AirPlay protocol (44100/S16LE) and Cast (48000/Opus) factories adapt from here. The
 * stream's built-in adapter converts whatever apps play into exactly this, so
 * there is no separate monitor port as there was with the PA null sink. */
#define CAPTURE_FORMAT SPA_AUDIO_FORMAT_F32_LE  /* matches the appsrc "F32LE" caps */
#define CAPTURE_RATE 48000
#define CAPTURE_CHANNELS 2
#define CAPTURE_BPF (CAPTURE_CHANNELS * (guint) sizeof (gfloat))      /* bytes per frame */

/* Silence pump cadence. When no app is routed to us (stream PAUSED) we still
 * push 10 ms silence buffers so the encoder never starves and the receiver keeps
 * a live audio clock — the native equivalent of the PA null sink's monitor
 * always yielding silence when idle. */
#define SILENCE_INTERVAL_NS (10 * SPA_NSEC_PER_MSEC)
#define SILENCE_FRAMES (CAPTURE_RATE / 100)      /* 10 ms worth */

/* If the stream has not reached PAUSED within this long, give up on init rather
 * than hang (and leak) forever waiting on a wedged server. */
#define CONNECT_TIMEOUT_SEC 5

struct _NdPwSink
{
  GObject  parent_instance;

  GTask   *init_task;
  gboolean init_returned;                   /* set once, on the PipeWire thread */

  gchar   *name;
  gchar   *uuid;

  /* PipeWire. The loop runs on its own thread; everything below is touched
   * either from that thread (the stream callbacks + silence timer) or from the
   * GLib thread while holding pw_thread_loop_lock(). */
  struct pw_thread_loop    *loop;
  struct pw_stream         *stream;
  struct spa_hook           stream_listener;
  struct spa_source        *silence_timer;
  struct spa_source        *connect_timer; /* one-shot; fails init if we never connect */
  struct spa_audio_info_raw format;       /* negotiated in param_changed */
  gboolean                  have_format;
  gboolean                  streaming;    /* an app is actively routed (STREAMING) */

  /* The GStreamer appsrc the sink feeds. We hold a ref; it is created in
   * _get_source (GLib thread, under the loop lock) and pushed into from the
   * PipeWire thread (on_process + the silence timer). */
  GstElement *capture_src;
  /* Outgoing timestamp state (PipeWire thread only; also reset under the loop
   * lock when capture_src is swapped). PTS advances sample-contiguously from a
   * running-time anchor — see nd_pw_sink_push_stamped. */
  GstClockTime ts_base_rt;   /* running-time anchor; NONE = not anchored yet */
  GstClockTime ts_base_time; /* pipeline base time the anchor belongs to */
  guint64      ts_samples;   /* frames pushed since the anchor */

  /* Volume. All of it is touched either on the PipeWire thread (props_changed)
   * or on the GLib thread while holding pw_thread_loop_lock().
   *
   * device_volume says who applies the gain. FALSE (the default, and the state
   * for every receiver without volume control — Miracast, or Cast reporting
   * controlType=fixed): we touch no soft* props, so PipeWire's adapter keeps
   * applying channelVolumes to the samples we capture and the GNOME slider
   * simply attenuates what we encode. TRUE: we pin the adapter's gain at unity
   * (softVolumes=1.0, softMute=false) and the receiver applies the volume
   * instead — otherwise the gain would be applied twice. Getting this backwards
   * is the whole hazard: unity gain with no device volume = a dead slider and a
   * receiver stuck at full blast. */
  gboolean device_volume;
  gboolean applying_remote;  /* re-entrancy guard around our own set_param */
  gdouble  last_level;       /* slider fraction 0..1, for echo suppression */
  gboolean last_muted;
  guint32  n_vols;
  gfloat   last_vols[SPA_AUDIO_MAX_CHANNELS];
};

enum {
  SIGNAL_VOLUME_CHANGED,
  N_SIGNALS,
};

static guint signals[N_SIGNALS] = { 0, };

/* PipeWire channelVolumes are LINEAR amplitude; the GNOME/PulseAudio slider is
 * the CUBE ROOT of it (pipewire-pulse: v = cbrt(linear)). Cast's volume.level
 * and AirPlay protocol's dB are both slider-percentage-class quantities, so the whole
 * codebase speaks the slider fraction and the curve is confined to these two. */
static inline gdouble
nd_pw_sink_linear_to_level (gdouble linear)
{
  return CLAMP (cbrt (linear), 0.0, 1.0);
}

static inline gdouble
nd_pw_sink_level_to_linear (gdouble level)
{
  level = CLAMP (level, 0.0, 1.0);
  return level * level * level;
}

static void      nd_pw_sink_async_initable_iface_init (GAsyncInitableIface *iface);
static void      nd_pw_sink_async_initable_init_async (GAsyncInitable     *initable,
                                                       int                 io_priority,
                                                       GCancellable       *cancellable,
                                                       GAsyncReadyCallback callback,
                                                       gpointer            user_data);
static gboolean  nd_pw_sink_async_initable_init_finish (GAsyncInitable *initable,
                                                        GAsyncResult   *res,
                                                        GError        **error);

enum {
  PROP_NAME = 1,
  PROP_UUID,
  PROP_LAST,
};

G_DEFINE_TYPE_EXTENDED (NdPwSink, nd_pw_sink, G_TYPE_OBJECT, 0,
                        G_IMPLEMENT_INTERFACE (G_TYPE_ASYNC_INITABLE,
                                               nd_pw_sink_async_initable_iface_init);
                       )

static GParamSpec * props[PROP_LAST] = { NULL, };

/* pw_init() is process-global and reference counted; call it exactly once and
 * never deinit, so we never tear PipeWire down under GStreamer's pipewiresrc
 * (used for the video path), which also relies on it. */
static void
ensure_pw_init (void)
{
  static gsize once = 0;

  if (g_once_init_enter (&once))
    {
      pw_init (NULL, NULL);
      g_once_init_leave (&once, 1);
    }
}

static void
nd_pw_sink_get_property (GObject    *object,
                         guint       prop_id,
                         GValue     *value,
                         GParamSpec *pspec)
{
  NdPwSink *self = ND_PW_SINK (object);

  switch (prop_id)
    {
    case PROP_NAME:
      g_value_set_string (value, self->name);
      break;

    case PROP_UUID:
      g_value_set_string (value, self->uuid);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
nd_pw_sink_set_property (GObject      *object,
                         guint         prop_id,
                         const GValue *value,
                         GParamSpec   *pspec)
{
  NdPwSink *self = ND_PW_SINK (object);

  switch (prop_id)
    {
    case PROP_NAME:
      self->name = g_value_dup_string (value);
      break;

    case PROP_UUID:
      self->uuid = g_value_dup_string (value);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
nd_pw_sink_async_initable_iface_init (GAsyncInitableIface *iface)
{
  iface->init_async = nd_pw_sink_async_initable_init_async;
  iface->init_finish = nd_pw_sink_async_initable_init_finish;
}

/* ---- async-init completion, marshaled from the PipeWire thread to the GLib
 * main context so init_finish runs on the main thread (as with NdPulseaudio). */

static gboolean
return_idle_cb (gpointer user_data)
{
  GTask *task = user_data;
  GError *error = g_object_steal_data (G_OBJECT (task), "result");

  if (error)
    g_task_return_error (task, error);
  else
    g_task_return_boolean (task, TRUE);

  g_object_unref (task);

  return G_SOURCE_REMOVE;
}

/* Complete async init exactly once. Called on the PipeWire thread from
 * state_changed and the connect timeout (both under the loop lock, so
 * init_returned serialises them); also from fail_init on the GLib thread before
 * any callback can run. Takes ownership of @error. */
static void
nd_pw_sink_finish_init (NdPwSink *self, GError *error)
{
  if (self->init_returned || self->init_task == NULL)
    {
      g_clear_error (&error);
      return;
    }

  self->init_returned = TRUE;
  if (error)
    g_object_set_data_full (G_OBJECT (self->init_task), "result", error,
                            (GDestroyNotify) g_error_free);

  /* Hand the task to the GLib main context; return_idle_cb unrefs it. */
  g_idle_add (return_idle_cb, g_steal_pointer (&self->init_task));
}

/* One-shot: if the stream never reaches PAUSED (e.g. a wedged PipeWire daemon
 * accepts the connection but never activates the node), fail init instead of
 * hanging forever — which would also leak the object, since the outstanding
 * GTask holds a ref on it. Runs on the loop thread; a no-op if init already
 * completed. */
static void
on_connect_timeout (void *data, uint64_t expirations)
{
  NdPwSink *self = data;

  nd_pw_sink_finish_init (self,
                          g_error_new (G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                                       "Timed out connecting the PipeWire sink"));
}

/* ---- PipeWire stream callbacks (all on the thread-loop thread) ---- */

/* How far the sample-contiguous timeline may drift from the pipeline clock
 * before it is re-anchored (forward only). Large enough that scheduling
 * jitter never triggers it, small enough that the capture-time derivation in
 * the Cast/AirPlay protocol factories (buffer age = clock now - buffer running time)
 * stays accurate. */
#define TS_REANCHOR_THRESHOLD_NS (50 * GST_MSECOND)

/* Stamp @gstbuf and push it into the appsrc. PTS is sample-contiguous — it
 * advances by exactly the frames pushed, from an anchor on the pipeline
 * clock's running time — because mpegtsmux drops audio whose timestamps
 * jitter or leave gaps, which is precisely what appsrc do-timestamp produced
 * (it stamps at DEQUEUE with the wall clock: scheduling jitter plus bunching
 * for anything queued; seen live as a Roku receiving no audio at all). The
 * clock anchor, re-checked on every push and moved forward when the sample
 * timeline falls behind (a coalesced silence tick, a capture stall), keeps
 * the PTS meaningful as a capture time for the A/V-sync models that derive
 * it from running time. Never re-anchored backwards within one run of the
 * pipeline: monotonicity is the whole point. The anchor is dropped while the
 * source is not PLAYING or refuses data, and whenever the pipeline's base time
 * changes (a restart or a resume), so the next push starts a new timeline at
 * the current running time. PipeWire thread only. */
static void
nd_pw_sink_drop_anchor (NdPwSink *self)
{
  self->ts_base_rt = GST_CLOCK_TIME_NONE;
  self->ts_samples = 0;
}

/* Capture starts before the source joins a running pipeline. Do not queue
 * samples on a provisional timeline, or anchor against a clock distributed
 * before the pipeline has installed its base time. A live source does not
 * need preroll; start with current samples once PLAYING is complete. Callers
 * check this before allocating a buffer. GST_STATE, not
 * gst_element_get_state(): that logs on every call. PipeWire thread only. */
static gboolean
nd_pw_sink_source_playing (NdPwSink *self)
{
  GstState state;

  GST_OBJECT_LOCK (self->capture_src);
  state = GST_STATE (self->capture_src);
  GST_OBJECT_UNLOCK (self->capture_src);
  if (state == GST_STATE_PLAYING)
    return TRUE;

  nd_pw_sink_drop_anchor (self);
  return FALSE;
}

static void
nd_pw_sink_push_stamped (NdPwSink *self, GstBuffer *gstbuf, guint64 n_frames)
{
  g_autoptr(GstClock) clock = NULL;
  GstClockTime base, now, now_rt, sample_pts, pts;
  GstFlowReturn ret;

  if (!nd_pw_sink_source_playing (self))
    goto not_running;

  clock = gst_element_get_clock (self->capture_src);
  if (!clock)
    goto not_running;

  base = gst_element_get_base_time (self->capture_src);
  now = gst_clock_get_time (clock);
  if (!GST_CLOCK_TIME_IS_VALID (base) ||
      !GST_CLOCK_TIME_IS_VALID (now) || now < base)
    goto not_running;

  now_rt = now - base;
  if (base != self->ts_base_time)
    nd_pw_sink_drop_anchor (self);
  sample_pts = GST_CLOCK_TIME_IS_VALID (self->ts_base_rt) ?
               self->ts_base_rt +
               gst_util_uint64_scale (self->ts_samples, GST_SECOND, CAPTURE_RATE) :
               GST_CLOCK_TIME_NONE;

  if (!GST_CLOCK_TIME_IS_VALID (sample_pts) ||
      (now_rt > sample_pts && now_rt - sample_pts > TS_REANCHOR_THRESHOLD_NS))
    {
      self->ts_base_rt = now_rt;
      self->ts_base_time = base;
      self->ts_samples = 0;
    }

  pts = self->ts_base_rt +
        gst_util_uint64_scale (self->ts_samples, GST_SECOND, CAPTURE_RATE);
  GST_BUFFER_PTS (gstbuf) = pts;
  GST_BUFFER_DURATION (gstbuf) = gst_util_uint64_scale (n_frames, GST_SECOND, CAPTURE_RATE);
  self->ts_samples += n_frames;

  /* push_buffer takes ownership; is-live + block=false means it never blocks
   * this (near-realtime) thread. A source still completing a state change
   * refuses data (FLUSHING): re-anchor on the next push rather than counting
   * a buffer that never left. */
  ret = gst_app_src_push_buffer (GST_APP_SRC (self->capture_src), gstbuf);
  if (ret != GST_FLOW_OK)
    {
      g_debug ("NdPwSink: capture buffer refused: %s", gst_flow_get_name (ret));
      nd_pw_sink_drop_anchor (self);
    }
  return;

not_running:
  gst_buffer_unref (gstbuf);
}

/* An app routed audio to us: copy the already-mixed, already-converted chunk
 * into a GstBuffer and push it into the appsrc on the sample-contiguous
 * timeline (see nd_pw_sink_push_stamped). */
static void
on_process (void *data)
{
  NdPwSink *self = data;
  struct pw_buffer *b;
  struct spa_buffer *buf;
  guint32 offset, size;
  guint8 *src;

  if (self->stream == NULL)
    return;

  if ((b = pw_stream_dequeue_buffer (self->stream)) == NULL)
    {
      g_debug ("NdPwSink: out of buffers");
      return;
    }

  buf = b->buffer;
  if (buf->datas[0].data == NULL)
    goto queue;

  offset = SPA_MIN (buf->datas[0].chunk->offset, buf->datas[0].maxsize);
  size = SPA_MIN (buf->datas[0].chunk->size, buf->datas[0].maxsize - offset);
  src = SPA_PTROFF (buf->datas[0].data, offset, guint8);

  if (self->capture_src != NULL && size > 0 && nd_pw_sink_source_playing (self))
    {
      GstBuffer *gstbuf = gst_buffer_new_and_alloc (size);
      gst_buffer_fill (gstbuf, 0, src, size);
      nd_pw_sink_push_stamped (self, gstbuf, size / CAPTURE_BPF);
    }

queue:
  pw_stream_queue_buffer (self->stream, b);
}

/* Periodic tick that keeps silence flowing whenever nothing is actively routed
 * (stream PAUSED). When an app is routed (STREAMING) on_process supplies the
 * real audio and this stands down, so the two never double-push. Runs on the
 * same thread as on_process, so no locking is needed between them. */
static void
on_silence_tick (void *data, uint64_t expirations)
{
  NdPwSink *self = data;
  GstBuffer *gstbuf;
  gsize bytes;

  if (self->streaming || self->capture_src == NULL ||
      !nd_pw_sink_source_playing (self))
    return;

  bytes = SILENCE_FRAMES * CAPTURE_BPF;
  gstbuf = gst_buffer_new_and_alloc (bytes);
  gst_buffer_memset (gstbuf, 0, 0, bytes);
  nd_pw_sink_push_stamped (self, gstbuf, SILENCE_FRAMES);
}

/* ---- volume ---- */

typedef struct
{
  NdPwSink *self;
  gdouble   level;
  gboolean  muted;
} NdPwSinkVolumeEmit;

static gboolean
emit_volume_idle_cb (gpointer user_data)
{
  NdPwSinkVolumeEmit *emit = user_data;

  g_signal_emit (emit->self, signals[SIGNAL_VOLUME_CHANGED], 0,
                 emit->level, emit->muted);

  g_object_unref (emit->self);
  g_free (emit);

  return G_SOURCE_REMOVE;
}

/* props_changed runs on the PipeWire thread, but the protocol sinks it feeds do
 * synchronous network I/O on the GLib main thread — so hop, as init does. */
static void
nd_pw_sink_emit_volume (NdPwSink *self, gdouble level, gboolean muted)
{
  NdPwSinkVolumeEmit *emit = g_new0 (NdPwSinkVolumeEmit, 1);

  emit->self = g_object_ref (self);
  emit->level = level;
  emit->muted = muted;

  g_idle_add (emit_volume_idle_cb, emit);
}

/* GNOME moved the slider (or WirePlumber restored a saved volume): PipeWire
 * hands us the node's Props. Read the level out, tell whoever is listening, and
 * — only when the receiver applies the volume itself — pin the adapter's own
 * gain at unity so it is not applied twice.
 *
 * CAREFUL: the moment we call pw_stream_set_param() from in here, audioadapter
 * stops forwarding the ORIGINAL pod to audioconvert (its in_set_param
 * generation counter), so OUR reply becomes the only Props audioconvert ever
 * sees. Every prop we do not consume must be echoed back verbatim or it is
 * silently lost. Runs on the PipeWire thread. */
static void
nd_pw_sink_props_changed (NdPwSink *self, uint32_t id, const struct spa_pod *param)
{
  guint8 buffer[4096];
  struct spa_pod_builder b = SPA_POD_BUILDER_INIT (buffer, sizeof (buffer));
  struct spa_pod_frame f[1];
  struct spa_pod_object *obj = (struct spa_pod_object *) param;
  struct spa_pod_prop *prop;
  gboolean have_volume = FALSE;
  gdouble level = self->last_level;
  gboolean muted = self->last_muted;

  spa_pod_builder_push_object (&b, &f[0], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);

  SPA_POD_OBJECT_FOREACH (obj, prop)
  {
    switch (prop->key)
      {
      case SPA_PROP_mute:
        {
          bool mute;

          if (spa_pod_get_bool (&prop->value, &mute) == 0)
            {
              muted = mute;
              have_volume = TRUE;
            }

          /* softMute stays FALSE even when muted: a receiver that mutes itself
           * must not ALSO be sent digital silence, or it displays "unmuted"
           * while playing nothing. */
          if (self->device_volume)
            {
              spa_pod_builder_prop (&b, SPA_PROP_softMute, 0);
              spa_pod_builder_bool (&b, false);
            }
          spa_pod_builder_raw_padded (&b, prop, SPA_POD_PROP_SIZE (prop));
          break;
        }

      case SPA_PROP_channelVolumes:
        {
          gfloat vols[SPA_AUDIO_MAX_CHANNELS];
          gfloat soft[SPA_AUDIO_MAX_CHANNELS];
          guint32 n, i;

          n = spa_pod_copy_array (&prop->value, SPA_TYPE_Float,
                                  vols, SPA_N_ELEMENTS (vols));
          if (n > 0)
            {
              gdouble mean = 0.0;

              for (i = 0; i < n; i++)
                {
                  mean += vols[i];
                  soft[i] = 1.0f;
                }
              mean /= n;

              /* channelVolumes are LINEAR; the slider is the cube root. */
              level = nd_pw_sink_linear_to_level (mean);
              have_volume = TRUE;

              self->n_vols = n;
              memcpy (self->last_vols, vols, n * sizeof (gfloat));

              if (self->device_volume)
                {
                  spa_pod_builder_prop (&b, SPA_PROP_softVolumes, 0);
                  spa_pod_builder_array (&b, sizeof (gfloat), SPA_TYPE_Float, n, soft);
                }
            }
          spa_pod_builder_raw_padded (&b, prop, SPA_POD_PROP_SIZE (prop));
          break;
        }

      case SPA_PROP_softVolumes:
      case SPA_PROP_softMute:
        /* Ours to decide; drop whatever was handed in. */
        break;

      default:
        /* MUST be echoed — see the warning above. */
        spa_pod_builder_raw_padded (&b, prop, SPA_POD_PROP_SIZE (prop));
        break;
      }
  }

  param = spa_pod_builder_pop (&b, &f[0]);

  if (self->device_volume)
    pw_stream_set_param (self->stream, id, param);

  if (!have_volume)
    return;

  /* Echo suppression. The adapter re-sends Props liberally, and a volume we
   * ourselves just pushed in FROM the receiver would otherwise bounce straight
   * back out TO it. The cache is updated before either side is poked. */
  if (ABS (level - self->last_level) < 1e-3 && muted == self->last_muted)
    return;

  self->last_level = level;
  self->last_muted = muted;

  if (self->applying_remote)
    return;

  g_debug ("NdPwSink: local volume: level=%.3f muted=%d", level, muted);
  nd_pw_sink_emit_volume (self, level, muted);
}

static void
on_param_changed (void *data, uint32_t id, const struct spa_pod *param)
{
  NdPwSink *self = data;
  struct spa_audio_info_raw info = { 0, };

  if (param == NULL)
    return;

  if (id == SPA_PARAM_Props)
    {
      nd_pw_sink_props_changed (self, id, param);
      return;
    }

  if (id != SPA_PARAM_Format)
    return;

  if (spa_format_audio_raw_parse (param, &info) < 0)
    return;

  self->format = info;
  self->have_format = TRUE;
  g_debug ("NdPwSink: negotiated format rate=%u channels=%u", info.rate, info.channels);
}

static void
on_state_changed (void                *data,
                  enum pw_stream_state old,
                  enum pw_stream_state state,
                  const char          *error)
{
  NdPwSink *self = data;

  g_debug ("NdPwSink: stream state %s -> %s",
           pw_stream_state_as_string (old),
           pw_stream_state_as_string (state));

  /* STREAMING means the graph is actively driving us: an app is routed. Any
   * other state means nothing is playing to the sink, so the silence pump keeps
   * the receiver quiet — this is what makes "switch the GNOME output away" stop
   * the TV, with no PulseAudio default-sink watching. */
  self->streaming = (state == PW_STREAM_STATE_STREAMING);

  switch (state)
    {
    case PW_STREAM_STATE_PAUSED:
    case PW_STREAM_STATE_STREAMING:
      /* The node is registered and connected: init has succeeded. */
      nd_pw_sink_finish_init (self, NULL);
      break;

    case PW_STREAM_STATE_ERROR:
      nd_pw_sink_finish_init (self,
                              g_error_new (G_IO_ERROR, G_IO_ERROR_FAILED,
                                           "PipeWire sink stream error: %s",
                                           error ? error : "unknown"));
      break;

    default:
      break;
    }
}

static const struct pw_stream_events stream_events = {
  PW_VERSION_STREAM_EVENTS,
  .state_changed = on_state_changed,
  .param_changed = on_param_changed,
  .process = on_process,
};

/* ---- GAsyncInitable ---- */

/* Fail init synchronously from the GLib thread (setup error before the stream
 * could ever connect), mirroring NdPulseaudio's synchronous connect-error path.
 * Callers that have already started the loop hold pw_thread_loop_lock() across
 * this, so it never races on_state_changed / the connect timeout. */
static void
nd_pw_sink_fail_init (NdPwSink *self, const gchar *msg)
{
  g_debug ("NdPwSink: init failed: %s", msg);
  self->init_returned = TRUE;
  if (self->init_task)
    g_task_return_new_error (self->init_task, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", msg);
  g_clear_object (&self->init_task);
}

static void
nd_pw_sink_async_initable_init_async (GAsyncInitable     *initable,
                                      int                 io_priority,
                                      GCancellable       *cancellable,
                                      GAsyncReadyCallback callback,
                                      gpointer            user_data)
{
  NdPwSink *self = ND_PW_SINK (initable);
  struct pw_properties *props_pw;
  const struct spa_pod *params[1];
  uint8_t pod_buffer[512];
  struct spa_pod_builder pod = SPA_POD_BUILDER_INIT (pod_buffer, sizeof (pod_buffer));
  struct pw_loop *pwloop;
  g_autofree gchar *node_name = NULL;
  struct timespec interval, timeout;
  int res;

  self->init_task = g_task_new (initable, cancellable, callback, user_data);

  ensure_pw_init ();

  self->loop = pw_thread_loop_new ("nd-pw-sink", NULL);
  if (self->loop == NULL)
    {
      nd_pw_sink_fail_init (self, "Failed to create PipeWire thread loop");
      return;
    }

  node_name = g_strdup_printf (ND_PW_SINK_NODE "_%.8s", self->uuid);

  /* A virtual Audio/Sink node: it shows up in GNOME's output list under @name,
   * apps route to it, and the built-in adapter mixes+converts to our one format.
   * node.virtual keeps it out of automatic device routing heuristics. */
  /* state.restore-props=false: every session starts at unity gain instead of
   * whatever WirePlumber remembered for this node name. The remembered value
   * is a trap because the slider means different things in different sessions:
   * with a device-volume receiver it mirrors the TV's master volume (9% there
   * is a normal listening level), but in a software-gain session that same 9%
   * is CUBED into the samples (-63 dB) — inherited across sessions it plays
   * inaudible "silence" while everything looks healthy. Receivers with
   * device volume re-sync the slider from their own level right after the
   * caps handover, so nothing is lost there either. */
  props_pw = pw_properties_new (PW_KEY_MEDIA_CLASS, "Audio/Sink",
                                PW_KEY_NODE_NAME, node_name,
                                PW_KEY_NODE_DESCRIPTION, self->name ? self->name : "Network Display",
                                PW_KEY_NODE_VIRTUAL, "true",
                                PW_KEY_MEDIA_NAME, "GNOME Network Displays audio",
                                PW_KEY_APP_NAME, "GNOME Network Displays",
                                "state.restore-props", "false",
                                NULL);

  pw_thread_loop_lock (self->loop);

  if (pw_thread_loop_start (self->loop) < 0)
    {
      pw_properties_free (props_pw);
      nd_pw_sink_fail_init (self, "Failed to start PipeWire thread loop");
      pw_thread_loop_unlock (self->loop);
      return;
    }

  pwloop = pw_thread_loop_get_loop (self->loop);

  /* pw_stream_new_simple takes ownership of props_pw (and frees it on failure). */
  self->stream = pw_stream_new_simple (pwloop, node_name, props_pw, &stream_events, self);
  if (self->stream == NULL)
    {
      nd_pw_sink_fail_init (self, "Failed to create PipeWire stream");
      pw_thread_loop_unlock (self->loop);
      return;
    }

  params[0] = spa_format_audio_raw_build (&pod, SPA_PARAM_EnumFormat,
                                          &SPA_AUDIO_INFO_RAW_INIT (
                                            .format = CAPTURE_FORMAT,
                                            .rate = CAPTURE_RATE,
                                            .channels = CAPTURE_CHANNELS,
                                            .position = { SPA_AUDIO_CHANNEL_FL,
                                                          SPA_AUDIO_CHANNEL_FR }));

  /* INPUT because a sink consumes audio. No AUTOCONNECT: we are the endpoint, we
   * do not chase a target. No RT_PROCESS: on_process then runs in the thread-loop
   * context where allocating a GstBuffer and pushing to appsrc is safe. */
  res = pw_stream_connect (self->stream,
                           PW_DIRECTION_INPUT,
                           PW_ID_ANY,
                           PW_STREAM_FLAG_MAP_BUFFERS,
                           params, 1);
  if (res < 0)
    {
      nd_pw_sink_fail_init (self, "Failed to connect PipeWire sink stream");
      pw_thread_loop_unlock (self->loop);
      return;
    }

  /* Arm the silence pump (periodic, first fire after one interval). */
  self->silence_timer = pw_loop_add_timer (pwloop, on_silence_tick, self);
  interval.tv_sec = 0;
  interval.tv_nsec = SILENCE_INTERVAL_NS;
  pw_loop_update_timer (pwloop, self->silence_timer, &interval, &interval, false);

  /* Arm the one-shot connect watchdog (interval 0 = fire once). */
  self->connect_timer = pw_loop_add_timer (pwloop, on_connect_timeout, self);
  timeout.tv_sec = CONNECT_TIMEOUT_SEC;
  timeout.tv_nsec = 0;
  interval.tv_sec = 0;
  interval.tv_nsec = 0;
  pw_loop_update_timer (pwloop, self->connect_timer, &timeout, &interval, false);

  pw_thread_loop_unlock (self->loop);
  /* init completes from on_state_changed when the stream reaches PAUSED, or from
   * the connect watchdog if it never does. */
}

static gboolean
nd_pw_sink_async_initable_init_finish (GAsyncInitable *initable,
                                       GAsyncResult   *res,
                                       GError        **error)
{
  return g_task_propagate_boolean (G_TASK (res), error);
}

/* ---- public API ---- */

NdPwSink *
nd_pw_sink_new (gchar *name, gchar *uuid)
{
  return g_object_new (ND_TYPE_PW_SINK,
                       "name", name,
                       "uuid", uuid,
                       NULL);
}

GstElement *
nd_pw_sink_get_source (NdPwSink *self)
{
  g_autoptr(GstElement) src = NULL;
  g_autoptr(GstCaps) caps = NULL;
  g_autofree gchar *element_name = NULL;

  g_debug ("NdPwSink: Get source");

  g_assert (self->init_returned);
  g_assert (self->stream != NULL);

  element_name = g_strdup_printf ("pipewire-audio-source-%s", self->uuid);
  src = gst_element_factory_make ("appsrc", element_name);

  caps = gst_caps_new_simple ("audio/x-raw",
                              "format", G_TYPE_STRING, "F32LE",
                              "rate", G_TYPE_INT, CAPTURE_RATE,
                              "channels", G_TYPE_INT, CAPTURE_CHANNELS,
                              "layout", G_TYPE_STRING, "interleaved",
                              NULL);
  gst_app_src_set_caps (GST_APP_SRC (src), caps);
  gst_app_src_set_stream_type (GST_APP_SRC (src), GST_APP_STREAM_TYPE_STREAM);

  /* A live source that never blocks the PipeWire thread. Timestamps are OUR
   * job (nd_pw_sink_push_stamped): do-timestamp would stamp at dequeue with
   * the wall clock, whose jitter and bunching make mpegtsmux drop the audio. */
  g_object_set (src,
                "is-live", TRUE,
                "format", GST_FORMAT_TIME,
                "do-timestamp", FALSE,
                "block", FALSE,
                "max-bytes", (guint64) (CAPTURE_RATE * CAPTURE_BPF / 2), /* ~0.5 s */
                NULL);

  /* Cap the queue for real: with block=FALSE, max-bytes only gates the
   * enough-data signal, so a stalled downstream would otherwise grow it without
   * bound. Drop the oldest audio instead — correct for a live mirror that must
   * stay current and must never back-pressure the PipeWire thread. (Accessor is
   * GStreamer 1.20+; on older builds the downstream `queue` still bounds it.) */
#if GST_CHECK_VERSION (1, 20, 0)
  gst_app_src_set_leaky_type (GST_APP_SRC (src), GST_APP_LEAKY_TYPE_DOWNSTREAM);
#endif

  /* Stash a ref for the PipeWire callbacks to push into. Assign under the loop
   * lock so on_process / the silence tick never observe a half-set pointer. */
  pw_thread_loop_lock (self->loop);
  g_clear_object (&self->capture_src);
  self->capture_src = gst_object_ref (src);
  /* Fresh source, fresh timeline: the first push re-anchors on its clock. */
  self->ts_base_rt = GST_CLOCK_TIME_NONE;
  self->ts_samples = 0;
  pw_thread_loop_unlock (self->loop);

  return g_steal_pointer (&src);
}

/* The most recent desktop volume, from the node's cached gain state. GLib
 * thread; safe before the node reports (defaults to 1.0/unmuted). The loop
 * lock guards against a concurrent props_changed on the PipeWire thread. */
void
nd_pw_sink_get_volume (NdPwSink *self, gdouble *level, gboolean *muted)
{
  g_return_if_fail (ND_IS_PW_SINK (self));

  if (self->loop)
    pw_thread_loop_lock (self->loop);

  if (level)
    *level = self->last_level;
  if (muted)
    *muted = self->last_muted;

  if (self->loop)
    pw_thread_loop_unlock (self->loop);
}

/* Push a volume that originated AT THE RECEIVER (its remote) into the node, so
 * GNOME's slider moves to match. GLib thread. */
void
nd_pw_sink_set_volume (NdPwSink *self, gdouble level, gboolean muted)
{
  guint8 buffer[4096];
  struct spa_pod_builder b = SPA_POD_BUILDER_INIT (buffer, sizeof (buffer));
  struct spa_pod_frame f[1];
  const struct spa_pod *param;
  gfloat vols[SPA_AUDIO_MAX_CHANNELS];
  gfloat soft[SPA_AUDIO_MAX_CHANNELS];
  gdouble linear;
  guint32 n, i;

  g_return_if_fail (ND_IS_PW_SINK (self));

  if (self->loop == NULL || self->stream == NULL)
    return;

  level = CLAMP (level, 0.0, 1.0);
  linear = nd_pw_sink_level_to_linear (level);

  pw_thread_loop_lock (self->loop);

  n = CLAMP (self->n_vols, 1, SPA_AUDIO_MAX_CHANNELS);
  for (i = 0; i < n; i++)
    {
      vols[i] = (gfloat) linear;
      soft[i] = 1.0f;
    }

  /* Update the cache BEFORE poking the graph: setting Props comes back through
   * props_changed, and the compare there is what stops this bouncing back out to
   * the receiver as if the user had moved the slider. */
  self->last_level = level;
  self->last_muted = muted;
  memcpy (self->last_vols, vols, n * sizeof (gfloat));
  self->applying_remote = TRUE;

  spa_pod_builder_push_object (&b, &f[0], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
  spa_pod_builder_prop (&b, SPA_PROP_mute, 0);
  spa_pod_builder_bool (&b, muted);
  spa_pod_builder_prop (&b, SPA_PROP_channelVolumes, 0);
  spa_pod_builder_array (&b, sizeof (gfloat), SPA_TYPE_Float, n, vols);
  if (self->device_volume)
    {
      spa_pod_builder_prop (&b, SPA_PROP_softMute, 0);
      spa_pod_builder_bool (&b, false);
      spa_pod_builder_prop (&b, SPA_PROP_softVolumes, 0);
      spa_pod_builder_array (&b, sizeof (gfloat), SPA_TYPE_Float, n, soft);
    }
  param = spa_pod_builder_pop (&b, &f[0]);

  pw_stream_set_param (self->stream, SPA_PARAM_Props, param);

  self->applying_remote = FALSE;

  pw_thread_loop_unlock (self->loop);

  g_debug ("NdPwSink: receiver volume applied: level=%.3f muted=%d", level, muted);
}

/* Decide who applies the gain. Call with TRUE only while a receiver that can
 * actually set its own volume is bound; FALSE (the default) leaves it to
 * PipeWire, which attenuates the samples we encode — a working slider for every
 * receiver with no volume control at all. GLib thread. */
void
nd_pw_sink_set_device_volume_control (NdPwSink *self, gboolean device_volume)
{
  guint8 buffer[4096];
  struct spa_pod_builder b = SPA_POD_BUILDER_INIT (buffer, sizeof (buffer));
  struct spa_pod_frame f[1];
  const struct spa_pod *param;
  gfloat soft[SPA_AUDIO_MAX_CHANNELS];
  guint32 n, i;

  g_return_if_fail (ND_IS_PW_SINK (self));

  if (self->loop == NULL || self->stream == NULL)
    return;

  pw_thread_loop_lock (self->loop);

  if (self->device_volume == device_volume)
    {
      pw_thread_loop_unlock (self->loop);
      return;
    }

  self->device_volume = device_volume;

  n = CLAMP (self->n_vols, 1, SPA_AUDIO_MAX_CHANNELS);
  for (i = 0; i < n; i++)
    soft[i] = 1.0f;

  /* Re-state Props so the adapter picks up the new arrangement. Handing the gain
   * BACK means omitting the soft* props entirely — that is what makes
   * audioconvert forget it had a soft volume and resume applying channelVolumes
   * to the samples. Skipping this leaves the node permanently gain-less, and on
   * the app path (where one node outlives every stream) the slider would look
   * dead for every later session. */
  spa_pod_builder_push_object (&b, &f[0], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
  spa_pod_builder_prop (&b, SPA_PROP_mute, 0);
  spa_pod_builder_bool (&b, self->last_muted);
  spa_pod_builder_prop (&b, SPA_PROP_channelVolumes, 0);
  spa_pod_builder_array (&b, sizeof (gfloat), SPA_TYPE_Float, n, self->last_vols);
  if (device_volume)
    {
      spa_pod_builder_prop (&b, SPA_PROP_softMute, 0);
      spa_pod_builder_bool (&b, false);
      spa_pod_builder_prop (&b, SPA_PROP_softVolumes, 0);
      spa_pod_builder_array (&b, sizeof (gfloat), SPA_TYPE_Float, n, soft);
    }
  param = spa_pod_builder_pop (&b, &f[0]);

  pw_stream_set_param (self->stream, SPA_PARAM_Props, param);

  pw_thread_loop_unlock (self->loop);

  g_debug ("NdPwSink: gain applied by %s",
           device_volume ? "the receiver (adapter pinned at unity)" :
           "PipeWire (software gain)");
}

void
nd_pw_sink_unload (NdPwSink *self)
{
  g_debug ("NdPwSink: Unloading sink");

  if (self->loop == NULL)
    return;

  /* Serialise against on_process / the silence tick: hold the loop lock while we
   * disconnect the stream and drop our appsrc ref, so no callback can push into
   * a freed element or a torn-down stream. */
  pw_thread_loop_lock (self->loop);

  if (self->silence_timer)
    {
      pw_loop_destroy_source (pw_thread_loop_get_loop (self->loop), self->silence_timer);
      self->silence_timer = NULL;
    }
  if (self->connect_timer)
    {
      pw_loop_destroy_source (pw_thread_loop_get_loop (self->loop), self->connect_timer);
      self->connect_timer = NULL;
    }

  if (self->stream)
    pw_stream_disconnect (self->stream);

  g_clear_object (&self->capture_src);

  pw_thread_loop_unlock (self->loop);
}

static void
nd_pw_sink_finalize (GObject *object)
{
  NdPwSink *self = (NdPwSink *) object;

  /* Defensive: the connect watchdog guarantees init always completes, and an
   * outstanding GTask holds a ref on us, so finalize should never see init_task
   * set. Handle it anyway rather than drop the task on the floor. */
  if (self->init_task)
    {
      self->init_returned = TRUE;
      g_task_return_new_error (self->init_task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                               "Object finalized, async init was cancelled.");
      g_clear_object (&self->init_task);
    }

  if (self->loop)
    {
      /* Tear the stream down under the lock (in case _unload was not called),
       * then stop the loop before destroying anything it owns. */
      pw_thread_loop_lock (self->loop);
      if (self->silence_timer)
        {
          pw_loop_destroy_source (pw_thread_loop_get_loop (self->loop), self->silence_timer);
          self->silence_timer = NULL;
        }
      if (self->connect_timer)
        {
          pw_loop_destroy_source (pw_thread_loop_get_loop (self->loop), self->connect_timer);
          self->connect_timer = NULL;
        }
      /* Destroy then NULL (not g_clear_pointer): pw_stream_destroy can re-enter
       * our callbacks, so keep self->stream valid until it returns (the gst
       * pipewire plugin documents the same hazard). */
      if (self->stream)
        {
          pw_stream_destroy (self->stream);
          self->stream = NULL;
        }
      g_clear_object (&self->capture_src);
      pw_thread_loop_unlock (self->loop);

      pw_thread_loop_stop (self->loop);
      g_clear_pointer (&self->loop, pw_thread_loop_destroy);
    }

  g_clear_pointer (&self->name, g_free);
  g_clear_pointer (&self->uuid, g_free);

  G_OBJECT_CLASS (nd_pw_sink_parent_class)->finalize (object);
}

static void
nd_pw_sink_class_init (NdPwSinkClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = nd_pw_sink_finalize;
  object_class->set_property = nd_pw_sink_set_property;
  object_class->get_property = nd_pw_sink_get_property;

  props[PROP_NAME] =
    g_param_spec_string ("name", "Sink Name",
                         "The sink name.",
                         NULL,
                         G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

  props[PROP_UUID] =
    g_param_spec_string ("uuid", "Sink UUID",
                         "The sink UUID.",
                         NULL,
                         G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, PROP_LAST, props);

  /* The desktop volume changed (GNOME's slider). @level is the slider fraction
   * 0..1. Always emitted on the GLib main thread. */
  signals[SIGNAL_VOLUME_CHANGED] =
    g_signal_new ("volume-changed", ND_TYPE_PW_SINK, G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL,
                  G_TYPE_NONE, 2, G_TYPE_DOUBLE, G_TYPE_BOOLEAN);
}

static void
nd_pw_sink_init (NdPwSink *self)
{
  guint32 i;

  /* A fresh node sits at unity. Seeding the cache with that (rather than 0)
   * matters: it is what a first Props change is compared against. */
  self->last_level = 1.0;
  self->last_muted = FALSE;
  self->n_vols = CAPTURE_CHANNELS;
  self->ts_base_rt = GST_CLOCK_TIME_NONE;
  for (i = 0; i < SPA_AUDIO_MAX_CHANNELS; i++)
    self->last_vols[i] = 1.0f;
}
