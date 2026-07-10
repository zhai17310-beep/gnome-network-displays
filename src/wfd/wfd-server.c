#include "wfd-server.h"
#include "wfd-client.h"
#include "wfd-media-factory.h"
#include "wfd-session-pool.h"
#include "wfd-media.h"

struct _WfdServer
{
  GstRTSPServer    parent_instance;

  WfdMediaFactory *factory;
  guint            clean_pool_source_id;

  /* The current WFD media object for the active session. Set and cleared on
   * the RTSP threads, read on the main thread. */
  GMutex    media_lock;
  WfdMedia *current_media;

  /* Resolution requested before/while streaming (0 = automatic).
   * Handed to new clients for codec/resolution selection. */
  guint   requested_width;
  guint   requested_height;
  gdouble requested_refresh_rate;
};

G_DEFINE_TYPE (WfdServer, wfd_server, GST_TYPE_RTSP_SERVER)

enum {
  SIGNAL_CREATE_SOURCE,
  SIGNAL_CREATE_AUDIO_SOURCE,
  NR_SIGNALS
};

static guint signals[NR_SIGNALS];

/* ------------------------------------------------------------------ */
/* Constructors / lifecycle                                           */
/* ------------------------------------------------------------------ */

WfdServer *
wfd_server_new (void)
{
  /* We use our own session pool. The only reason to do so is
   * to shorten the session ID to 15 characters!
   */
  return g_object_new (WFD_TYPE_SERVER,
                       "session-pool", wfd_session_pool_new (),
                       NULL);
}

static void
wfd_server_finalize (GObject *object)
{
  WfdServer *self = (WfdServer *) object;

  g_debug ("WfdServer: Finalize");

  if (self->clean_pool_source_id)
    {
      g_source_remove (self->clean_pool_source_id);
      self->clean_pool_source_id = 0;
    }

  g_clear_object (&self->current_media);
  g_mutex_clear (&self->media_lock);

  G_OBJECT_CLASS (wfd_server_parent_class)->finalize (object);
}

/* ------------------------------------------------------------------ */
/* RTSP client handling                                               */
/* ------------------------------------------------------------------ */

static GstRTSPClient *
wfd_server_create_client (GstRTSPServer *server)
{
  WfdServer *self = WFD_SERVER (server);

  g_autoptr(WfdClient) client = NULL;
  GstRTSPClient *rtsp_client;

  g_autoptr(GstRTSPSessionPool) session_pool = NULL;
  g_autoptr(GstRTSPMountPoints) mount_points = NULL;
  g_autoptr(GstRTSPAuth) auth = NULL;
  g_autoptr(GstRTSPThreadPool) thread_pool = NULL;

  client = wfd_client_new ();
  rtsp_client = GST_RTSP_CLIENT (client);

  /* Let the client honor a requested output resolution during
   * codec/resolution selection */
  wfd_client_set_requested_resolution (client,
                                       self->requested_width,
                                       self->requested_height,
                                       self->requested_refresh_rate);

  session_pool = gst_rtsp_server_get_session_pool (server);
  gst_rtsp_client_set_session_pool (rtsp_client, session_pool);
  mount_points = gst_rtsp_server_get_mount_points (server);
  gst_rtsp_client_set_mount_points (rtsp_client, mount_points);
  auth = gst_rtsp_server_get_auth (server);
  gst_rtsp_client_set_auth (rtsp_client, auth);
  thread_pool = gst_rtsp_server_get_thread_pool (server);
  gst_rtsp_client_set_thread_pool (rtsp_client, thread_pool);

  return GST_RTSP_CLIENT (g_steal_pointer (&client));
}

static gboolean
timeout_query_wfd_support (gpointer user_data)
{
  WfdClient *client = WFD_CLIENT (user_data);

  g_object_set_data (G_OBJECT (client),
                     "wfd-query-support-timeout",
                     NULL);

  wfd_client_query_support (client);

  return G_SOURCE_REMOVE;
}

static void
wfd_server_client_closed (GstRTSPServer *server, GstRTSPClient *client)
{
  guint query_support_id;

  query_support_id = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (client),
                                                          "wfd-query-support-timeout"));

  if (query_support_id)
    g_source_remove (query_support_id);
}

static void
wfd_server_client_connected (GstRTSPServer *server, GstRTSPClient *client)
{
  guint query_support_id;

  query_support_id = g_timeout_add (500, timeout_query_wfd_support, client);

  g_object_set_data (G_OBJECT (client),
                     "wfd-query-support-timeout",
                     GUINT_TO_POINTER (query_support_id));

  g_signal_connect_object (client,
                           "closed",
                           (GCallback) wfd_server_client_closed,
                           server,
                           G_CONNECT_SWAPPED);
}

/* ------------------------------------------------------------------ */
/* Media / encoder helpers                                            */
/* ------------------------------------------------------------------ */

gboolean
wfd_server_lookup_encoders (WfdServer *self,
                            GStrv     *missing_video,
                            GStrv     *missing_audio,
                            GStrv     *missing_muxer)
{
  return wfd_media_factory_lookup_encoders (self->factory,
                                            PROFILE_LAST,
                                            missing_video,
                                            missing_audio,
                                            missing_muxer);
}

/* Called when the factory constructs a new WfdMedia */
static void
wfd_server_set_current_media (WfdServer *self, WfdMedia *media)
{
  g_return_if_fail (WFD_IS_SERVER (self));
  g_return_if_fail (WFD_IS_MEDIA (media));

  g_mutex_lock (&self->media_lock);
  g_set_object (&self->current_media, media);
  g_mutex_unlock (&self->media_lock);

  g_debug ("WfdServer: current_media set to %p", media);
}

/* The running pipeline's bin (a new reference), or NULL. */
static GstBin *
wfd_server_dup_media_bin (WfdServer *self)
{
  GstBin *bin = NULL;

  g_return_val_if_fail (WFD_IS_SERVER (self), NULL);

  g_mutex_lock (&self->media_lock);
  if (self->current_media)
    bin = wfd_media_get_pipeline_bin (self->current_media);
  if (bin)
    gst_object_ref (bin);
  g_mutex_unlock (&self->media_lock);

  return bin;
}

static void
media_unprepared_cb (GstRTSPMedia *media, WfdServer *self)
{
  /* Drop the reference when the media tears down so a stale pipeline
   * bin is never used for later resolution changes. */
  g_autoptr(WfdMedia) old = NULL;

  g_mutex_lock (&self->media_lock);
  if (self->current_media == WFD_MEDIA (media))
    old = g_steal_pointer (&self->current_media);
  g_mutex_unlock (&self->media_lock);

  if (old)
    g_debug ("WfdServer: current_media %p unprepared, clearing", media);
}

static void
factory_media_constructed_cb (GstRTSPMediaFactory *factory,
                              GstRTSPMedia        *media,
                              WfdServer           *self)
{
  g_autoptr(GstElement) element = NULL;

  if (!WFD_IS_MEDIA (media))
    return;

  /* Remember the pipeline bin so nd_sink_set_resolution can reach the
   * running pipeline through wfd_server_set_resolution(). */
  element = gst_rtsp_media_get_element (media);
  if (element && GST_IS_BIN (element))
    wfd_media_set_pipeline_bin (WFD_MEDIA (media), GST_BIN (element));

  wfd_server_set_current_media (self, WFD_MEDIA (media));

  g_signal_connect_object (media,
                           "unprepared",
                           (GCallback) media_unprepared_cb,
                           self,
                           0);
}

/* ------------------------------------------------------------------ */
/* Session pool cleanup                                               */
/* ------------------------------------------------------------------ */

static gboolean
clean_pool (gpointer user_data)
{
  GstRTSPServer *server = GST_RTSP_SERVER (user_data);

  g_autoptr(GstRTSPSessionPool) pool = NULL;

  pool = gst_rtsp_server_get_session_pool (server);
  gst_rtsp_session_pool_cleanup (pool);

  return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ */
/* Source creation signals                                             */
/* ------------------------------------------------------------------ */

static GstElement *
factory_source_create_cb (WfdMediaFactory *factory, WfdServer *self)
{
  GstElement *res;

  g_signal_emit (self, signals[SIGNAL_CREATE_SOURCE], 0, &res);

  return res;
}

static GstElement *
factory_audio_source_create_cb (WfdMediaFactory *factory, WfdServer *self)
{
  GstElement *res;

  g_signal_emit (self, signals[SIGNAL_CREATE_AUDIO_SOURCE], 0, &res);

  return res;
}

/* ------------------------------------------------------------------ */
/* GObject / init                                                      */
/* ------------------------------------------------------------------ */

static void
wfd_server_class_init (WfdServerClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GstRTSPServerClass *server_class = GST_RTSP_SERVER_CLASS (klass);

  object_class->finalize = wfd_server_finalize;

  server_class->create_client = wfd_server_create_client;
  server_class->client_connected = wfd_server_client_connected;

  signals[SIGNAL_CREATE_SOURCE] =
    g_signal_new ("create-source", WFD_TYPE_SERVER, G_SIGNAL_RUN_LAST,
                  0,
                  g_signal_accumulator_first_wins, NULL,
                  NULL,
                  GST_TYPE_ELEMENT, 0);

  signals[SIGNAL_CREATE_AUDIO_SOURCE] =
    g_signal_new ("create-audio-source", WFD_TYPE_SERVER, G_SIGNAL_RUN_LAST,
                  0,
                  g_signal_accumulator_first_wins, NULL,
                  NULL,
                  GST_TYPE_ELEMENT, 0);
}

static void
wfd_server_init (WfdServer *self)
{
  g_autoptr(GstRTSPMountPoints) mount_points = NULL;

  self->current_media = NULL;
  g_mutex_init (&self->media_lock);

  /* We need to clean up the pool regularly as it does not happen
   * automatically.
   */
  self->clean_pool_source_id = g_timeout_add_seconds (2, clean_pool, self);

  self->factory = wfd_media_factory_new ();

  g_signal_connect_object (self->factory,
                           "create-source",
                           (GCallback) factory_source_create_cb,
                           self,
                           0);

  g_signal_connect_object (self->factory,
                           "create-audio-source",
                           (GCallback) factory_audio_source_create_cb,
                           self,
                           0);

  g_signal_connect_object (self->factory,
                           "media-constructed",
                           (GCallback) factory_media_constructed_cb,
                           self,
                           0);

  mount_points = gst_rtsp_server_get_mount_points (GST_RTSP_SERVER (self));
  gst_rtsp_mount_points_add_factory (mount_points, "/wfd1.0",
                                     GST_RTSP_MEDIA_FACTORY (self->factory));

  gst_rtsp_server_set_address (GST_RTSP_SERVER (self), "0.0.0.0");
  gst_rtsp_server_set_service (GST_RTSP_SERVER (self), "7236");
}

/* ------------------------------------------------------------------ */
/* Purge helpers                                                       */
/* ------------------------------------------------------------------ */

static GstRTSPFilterResult
pool_filter_remove_cb (GstRTSPSessionPool *pool,
                       GstRTSPSession     *session,
                       gpointer            user_data)
{
  return GST_RTSP_FILTER_REMOVE;
}

static GstRTSPFilterResult
client_filter_remove_cb (GstRTSPServer *server,
                         GstRTSPClient *client,
                         gpointer       user_data)
{
  return GST_RTSP_FILTER_REMOVE;
}

void
wfd_server_purge (WfdServer *self)
{
  GstRTSPServer *server = GST_RTSP_SERVER (self);

  g_autoptr(GstRTSPSessionPool) session_pool = NULL;
  g_autoptr(GstRTSPThreadPool) thread_pool = NULL;

  session_pool = gst_rtsp_server_get_session_pool (server);
  gst_rtsp_session_pool_filter (session_pool, pool_filter_remove_cb, NULL);

  gst_rtsp_server_client_filter (server, client_filter_remove_cb, NULL);

  thread_pool = gst_rtsp_server_get_thread_pool (server);
  gst_rtsp_session_pool_filter (session_pool, pool_filter_remove_cb, NULL);
}

gboolean
wfd_server_set_resolution (WfdServer *self,
                           guint      width,
                           guint      height,
                           gdouble    refresh_rate)
{
  g_autoptr(GstCaps) caps = NULL;
  g_autoptr(GstCaps) current = NULL;
  g_autoptr(GstElement) sinkfilter = NULL;
  g_autoptr(GstElement) encoder = NULL;
  g_autoptr(GstBin) bin = NULL;
  WfdGstElement encoder_impl;
  guint framerate = (refresh_rate > 0.0) ? (guint) (refresh_rate + 0.5) : 0;
  guint gop_size;

  g_return_val_if_fail (WFD_IS_SERVER (self), FALSE);

  /* Remember the request for (re)negotiation with new clients */
  self->requested_width = width;
  self->requested_height = height;
  self->requested_refresh_rate = refresh_rate;

  bin = wfd_server_dup_media_bin (self);
  if (!bin)
    {
      /* No active media yet: the resolution is applied when the sink
       * connects and codec/resolution selection runs. */
      g_debug ("WfdServer: No active media, resolution %ux%u@%.2f stored for negotiation",
               width, height, refresh_rate);
      return TRUE;
    }

  sinkfilter = gst_bin_get_by_name (bin, "wfd-sinkfilter");
  if (!sinkfilter)
    {
      g_warning ("WfdServer: wfd-sinkfilter not found when applying resolution");
      return FALSE;
    }

  /* An axis left at 0 (automatic) keeps what the session streams now. */
  g_object_get (sinkfilter, "caps", &current, NULL);
  if (current && gst_caps_get_size (current) > 0)
    {
      GstStructure *st = gst_caps_get_structure (current, 0);
      gint cw, ch, fn, fd;

      if ((width == 0 || height == 0) &&
          gst_structure_get_int (st, "width", &cw) &&
          gst_structure_get_int (st, "height", &ch))
        {
          width = cw;
          height = ch;
        }
      if (framerate == 0 &&
          gst_structure_get_fraction (st, "framerate", &fn, &fd) && fd > 0)
        framerate = (fn + fd / 2) / fd;
    }
  if (width == 0 || height == 0)
    {
      g_warning ("WfdServer: no size to apply");
      return FALSE;
    }
  if (framerate == 0)
    framerate = 30;
  gop_size = framerate;

  /* Square pixels, as the initial caps: pad an aspect change, not stretch. */
  caps = gst_caps_new_simple ("video/x-raw",
                              "framerate",          GST_TYPE_FRACTION, framerate, 1,
                              "width",              G_TYPE_INT,        width,
                              "height",             G_TYPE_INT,        height,
                              "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1,
                              NULL);
  g_object_set (sinkfilter, "caps", caps, NULL);

  /* Nudge encoder GOP size if possible, but do not change profile/bitrate,
   * then trigger renegotiation so the new caps take effect. */
  encoder = gst_bin_get_by_name (bin, "wfd-encoder");
  if (!encoder)
    {
      g_debug ("WfdServer: wfd-encoder not found when applying resolution");
      return TRUE;
    }

  encoder_impl = (WfdGstElement) GPOINTER_TO_INT (g_object_get_data (G_OBJECT (encoder),
                                                                     "wfd-encoder-impl"));

  switch (encoder_impl)
    {
    case ELEMENT_OPENH264:
      g_object_set (encoder,
                    "gop-size", gop_size,
                    NULL);
      break;

    case ELEMENT_X264:
      g_object_set (encoder,
                    "key-int-max", (guint) gop_size,
                    NULL);
      break;

    case ELEMENT_VAH264:
      g_object_set (encoder,
                    "key-int-max", (guint) gop_size,
                    NULL);
      break;

    case ELEMENT_VAAPIH264:
      g_object_set (encoder,
                    "keyframe-period", (guint) gop_size,
                    NULL);
      break;

    default:
      /* Unknown encoder: do nothing */
      break;
    }

  gst_element_send_event (encoder, gst_event_new_reconfigure ());

  g_debug ("WfdServer: applied resolution %ux%u@%u",
           width, height, framerate);

  return TRUE;
}
