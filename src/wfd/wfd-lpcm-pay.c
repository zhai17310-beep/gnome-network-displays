/* wfd-lpcm-pay.c
 *
 * LPCM audio for Wi-Fi Display (Miracast).
 *
 * The Wi-Fi Display specification carries LPCM audio in the MPEG-TS as
 * stream_type 0x83 in private_stream_1 (PES stream_id 0xBD). Every PES
 * payload starts with a 4 byte header followed by 16 bit big-endian
 * samples. GStreamer's mpegtsmux has no mode for this: "audio/x-lpcm"
 * is muxed the DVD/Blu-ray way (stream_type 0x8B, extended stream_id).
 *
 * So this is done in two steps:
 *
 *  1. WfdLpcmPay cuts S16BE 48 kHz stereo audio into 10 ms chunks (6
 *     access units of 80 frames, as Android's Miracast source does),
 *     prepends the WFD LPCM header and outputs them with caps that
 *     mpegtsmux passes through untouched as a private_stream_1 PES
 *     (audio/x-smpte-302m).
 *  2. wfd_lpcm_pay_install_pmt_fixup() rewrites the PMT on mpegtsmux's
 *     output so that the audio PID is announced as stream_type 0x83 with
 *     an LPCM audio stream descriptor instead of 0x06 + "BSSD".
 *
 * Once mpegtsmux learns the WFD LPCM format this can be dropped.
 */

#include "wfd-lpcm-pay.h"
#include <gst/base/gstadapter.h>
#include <string.h>

#define LPCM_RATE              48000
#define LPCM_BYTES_PER_FRAME   4   /* 16 bit, stereo */
#define LPCM_FRAMES_PER_AU     80
#define LPCM_AUS_PER_PES       6
#define LPCM_FRAMES_PER_PES    (LPCM_FRAMES_PER_AU * LPCM_AUS_PER_PES)
#define LPCM_PAYLOAD_SIZE      (LPCM_FRAMES_PER_PES * LPCM_BYTES_PER_FRAME)
#define LPCM_HEADER_SIZE       4

#define TS_PACKET_SIZE         188
#define TS_STREAM_TYPE_PRIVATE 0x06
#define TS_STREAM_TYPE_LPCM    0x83

struct _WfdLpcmPay
{
  GstElement   parent_instance;

  GstPad      *sinkpad;
  GstPad      *srcpad;

  GstAdapter  *adapter;
  GstClockTime next_pts;
  gboolean     discont;
};

G_DEFINE_TYPE (WfdLpcmPay, wfd_lpcm_pay, GST_TYPE_ELEMENT)

static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE ("sink",
                                                                     GST_PAD_SINK,
                                                                     GST_PAD_ALWAYS,
                                                                     GST_STATIC_CAPS ("audio/x-raw, "
                                                                                      "format = (string) S16BE, "
                                                                                      "rate = (int) 48000, "
                                                                                      "channels = (int) 2, "
                                                                                      "layout = (string) interleaved"));

/* Not SMPTE 302M; see the comment at the top. */
static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE ("src",
                                                                    GST_PAD_SRC,
                                                                    GST_PAD_ALWAYS,
                                                                    GST_STATIC_CAPS ("audio/x-smpte-302m"));

static GstFlowReturn
wfd_lpcm_pay_chain (GstPad *pad, GstObject *parent, GstBuffer *buffer)
{
  WfdLpcmPay *self = WFD_LPCM_PAY (parent);
  GstFlowReturn ret = GST_FLOW_OK;

  if (GST_BUFFER_IS_DISCONT (buffer))
    {
      gst_adapter_clear (self->adapter);
      self->next_pts = GST_CLOCK_TIME_NONE;
      self->discont = TRUE;
    }

  gst_adapter_push (self->adapter, buffer);

  while (gst_adapter_available (self->adapter) >= LPCM_PAYLOAD_SIZE)
    {
      GstBuffer *out;
      GstMapInfo map;
      GstClockTime pts;
      guint64 distance;

      pts = gst_adapter_prev_pts (self->adapter, &distance);
      if (GST_CLOCK_TIME_IS_VALID (pts))
        pts += gst_util_uint64_scale_int (distance / LPCM_BYTES_PER_FRAME, GST_SECOND, LPCM_RATE);
      else
        pts = self->next_pts;

      out = gst_buffer_new_allocate (NULL, LPCM_HEADER_SIZE + LPCM_PAYLOAD_SIZE, NULL);
      gst_buffer_map (out, &map, GST_MAP_WRITE);

      map.data[0] = 0xa0;             /* sub_stream_id */
      map.data[1] = LPCM_AUS_PER_PES; /* number_of_frame_headers */
      map.data[2] = 0x00;             /* reserved, audio_emphasis_flag = 0 */
      map.data[3] = (0 << 6)          /* quantization_word_length: 16 bit */
                    | (2 << 3)        /* audio_sampling_frequency: 48 kHz */
                    | 1;              /* number_of_audio_channels: stereo */

      gst_adapter_copy (self->adapter, map.data + LPCM_HEADER_SIZE, 0, LPCM_PAYLOAD_SIZE);
      gst_adapter_flush (self->adapter, LPCM_PAYLOAD_SIZE);
      gst_buffer_unmap (out, &map);

      GST_BUFFER_PTS (out) = pts;
      GST_BUFFER_DTS (out) = pts;
      GST_BUFFER_DURATION (out) = gst_util_uint64_scale_int (LPCM_FRAMES_PER_PES, GST_SECOND, LPCM_RATE);

      if (self->discont)
        {
          GST_BUFFER_FLAG_SET (out, GST_BUFFER_FLAG_DISCONT);
          self->discont = FALSE;
        }

      if (GST_CLOCK_TIME_IS_VALID (pts))
        self->next_pts = pts + GST_BUFFER_DURATION (out);

      ret = gst_pad_push (self->srcpad, out);
      if (ret != GST_FLOW_OK)
        break;
    }

  return ret;
}

static gboolean
wfd_lpcm_pay_sink_event (GstPad *pad, GstObject *parent, GstEvent *event)
{
  WfdLpcmPay *self = WFD_LPCM_PAY (parent);

  switch (GST_EVENT_TYPE (event))
    {
    case GST_EVENT_CAPS:
      {
        g_autoptr(GstCaps) caps = gst_static_pad_template_get_caps (&src_template);

        gst_event_unref (event);
        return gst_pad_push_event (self->srcpad, gst_event_new_caps (caps));
      }

    case GST_EVENT_FLUSH_STOP:
    case GST_EVENT_EOS:
      /* A partial chunk at EOS is dropped; it is less than 10 ms. */
      gst_adapter_clear (self->adapter);
      self->next_pts = GST_CLOCK_TIME_NONE;
      self->discont = TRUE;
      break;

    default:
      break;
    }

  return gst_pad_event_default (pad, parent, event);
}

static GstStateChangeReturn
wfd_lpcm_pay_change_state (GstElement *element, GstStateChange transition)
{
  WfdLpcmPay *self = WFD_LPCM_PAY (element);
  GstStateChangeReturn ret;

  ret = GST_ELEMENT_CLASS (wfd_lpcm_pay_parent_class)->change_state (element, transition);

  if (transition == GST_STATE_CHANGE_PAUSED_TO_READY)
    {
      gst_adapter_clear (self->adapter);
      self->next_pts = GST_CLOCK_TIME_NONE;
      self->discont = TRUE;
    }

  return ret;
}

static void
wfd_lpcm_pay_finalize (GObject *object)
{
  WfdLpcmPay *self = WFD_LPCM_PAY (object);

  g_clear_object (&self->adapter);

  G_OBJECT_CLASS (wfd_lpcm_pay_parent_class)->finalize (object);
}

static void
wfd_lpcm_pay_class_init (WfdLpcmPayClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GstElementClass *element_class = GST_ELEMENT_CLASS (klass);

  object_class->finalize = wfd_lpcm_pay_finalize;
  element_class->change_state = wfd_lpcm_pay_change_state;

  gst_element_class_add_static_pad_template (element_class, &sink_template);
  gst_element_class_add_static_pad_template (element_class, &src_template);
  gst_element_class_set_static_metadata (element_class,
                                         "Wi-Fi Display LPCM payloader",
                                         "Codec/Payloader/Audio",
                                         "Frames LPCM audio for Wi-Fi Display MPEG-TS",
                                         "GNOME Network Displays");
}

static void
wfd_lpcm_pay_init (WfdLpcmPay *self)
{
  self->sinkpad = gst_pad_new_from_static_template (&sink_template, "sink");
  gst_pad_set_chain_function (self->sinkpad, wfd_lpcm_pay_chain);
  gst_pad_set_event_function (self->sinkpad, wfd_lpcm_pay_sink_event);
  GST_PAD_SET_PROXY_ALLOCATION (self->sinkpad);
  gst_element_add_pad (GST_ELEMENT (self), self->sinkpad);

  self->srcpad = gst_pad_new_from_static_template (&src_template, "src");
  gst_pad_use_fixed_caps (self->srcpad);
  gst_element_add_pad (GST_ELEMENT (self), self->srcpad);

  self->adapter = gst_adapter_new ();
  self->next_pts = GST_CLOCK_TIME_NONE;
  self->discont = TRUE;
}

GstElement *
wfd_lpcm_pay_new (const gchar *name)
{
  return g_object_new (WFD_TYPE_LPCM_PAY, "name", name, NULL);
}

/* PMT rewriting */

static guint32
crc32_mpeg2 (const guint8 *data, gsize len)
{
  guint32 crc = 0xffffffff;
  gsize i;
  gint bit;

  for (i = 0; i < len; i++)
    {
      crc ^= ((guint32) data[i]) << 24;
      for (bit = 0; bit < 8; bit++)
        crc = (crc & 0x80000000) ? (crc << 1) ^ 0x04c11db7 : (crc << 1);
    }

  return crc;
}

/* Returns the offset of a complete PMT section in @packet, or 0. */
static gsize
find_pmt_section (const guint8 *packet, gsize *section_size)
{
  gsize offset = 4;
  guint adaptation;
  guint section_length;

  if (packet[0] != 0x47 || !(packet[1] & 0x40))
    return 0;

  adaptation = (packet[3] >> 4) & 0x3;
  if (!(adaptation & 0x1))
    return 0;
  if (adaptation & 0x2)
    offset += 1 + packet[4];

  /* pointer_field; PES packets start with 00 00 01 and never match */
  if (offset >= TS_PACKET_SIZE)
    return 0;
  offset += 1 + packet[offset];
  if (offset + 3 > TS_PACKET_SIZE)
    return 0;

  if (packet[offset] != 0x02 || !(packet[offset + 1] & 0x80))
    return 0;

  section_length = ((packet[offset + 1] & 0x0f) << 8) | packet[offset + 2];
  if (section_length < 13 || offset + 3 + section_length > TS_PACKET_SIZE)
    return 0;

  if (crc32_mpeg2 (packet + offset, 3 + section_length) != 0)
    return 0;

  *section_size = 3 + section_length;
  return offset;
}

static gboolean
pmt_needs_fixup (const guint8 *section, gsize size)
{
  gsize pos = 12 + (((section[10] & 0x0f) << 8) | section[11]);

  while (pos + 5 <= size - 4)
    {
      guint pid = ((section[pos + 1] & 0x1f) << 8) | section[pos + 2];
      guint es_info_length = ((section[pos + 3] & 0x0f) << 8) | section[pos + 4];

      if (pid == WFD_AUDIO_PID && section[pos] == TS_STREAM_TYPE_PRIVATE)
        return TRUE;

      pos += 5 + es_info_length;
    }

  return FALSE;
}

/* Rewrites the section in place; the new section is never larger. */
static void
pmt_fixup (guint8 *packet, gsize offset, gsize size)
{
  guint8 out[TS_PACKET_SIZE];
  const guint8 *in = packet + offset;
  gsize header = 12 + (((in[10] & 0x0f) << 8) | in[11]);
  gsize pos = header;
  gsize len = header;
  guint32 crc;

  memcpy (out, in, header);

  while (pos + 5 <= size - 4)
    {
      guint pid = ((in[pos + 1] & 0x1f) << 8) | in[pos + 2];
      guint es_info_length = ((in[pos + 3] & 0x0f) << 8) | in[pos + 4];

      if (pid == WFD_AUDIO_PID && in[pos] == TS_STREAM_TYPE_PRIVATE)
        {
          out[len++] = TS_STREAM_TYPE_LPCM;
          out[len++] = in[pos + 1];
          out[len++] = in[pos + 2];
          out[len++] = 0xf0;
          out[len++] = 4;
          /* LPCM audio stream descriptor */
          out[len++] = 0x83;              /* descriptor_tag */
          out[len++] = 2;                 /* descriptor_length */
          out[len++] = (2 << 5)           /* sampling_frequency: 48 kHz */
                       | (3 << 1)         /* reserved */
                       | 0;               /* emphasis_flag */
          out[len++] = (1 << 5)           /* number_of_channels: stereo */
                       | 0x0f;            /* reserved (as Android sends it) */
        }
      else
        {
          memcpy (out + len, in + pos, 5 + es_info_length);
          len += 5 + es_info_length;
        }

      pos += 5 + es_info_length;
    }

  /* section_length counts everything after it, including the CRC */
  out[1] = (out[1] & 0xf0) | (((len + 4 - 3) >> 8) & 0x0f);
  out[2] = (len + 4 - 3) & 0xff;

  crc = crc32_mpeg2 (out, len);
  out[len++] = crc >> 24;
  out[len++] = crc >> 16;
  out[len++] = crc >> 8;
  out[len++] = crc;

  g_assert (len <= size);
  memcpy (packet + offset, out, len);
  memset (packet + offset + len, 0xff, TS_PACKET_SIZE - offset - len);
}

static gboolean
buffer_has_pmt_to_fix (GstBuffer *buffer)
{
  GstMapInfo map;
  gboolean found = FALSE;
  gsize i;

  if (!gst_buffer_map (buffer, &map, GST_MAP_READ))
    return FALSE;

  for (i = 0; i + TS_PACKET_SIZE <= map.size && !found; i += TS_PACKET_SIZE)
    {
      gsize size;
      gsize offset = find_pmt_section (map.data + i, &size);

      if (offset && pmt_needs_fixup (map.data + i + offset, size))
        found = TRUE;
    }

  gst_buffer_unmap (buffer, &map);
  return found;
}

static void
buffer_fix_pmt (GstBuffer *buffer)
{
  GstMapInfo map;
  gsize i;

  if (!gst_buffer_map (buffer, &map, GST_MAP_READWRITE))
    return;

  for (i = 0; i + TS_PACKET_SIZE <= map.size; i += TS_PACKET_SIZE)
    {
      gsize size;
      gsize offset = find_pmt_section (map.data + i, &size);

      if (offset && pmt_needs_fixup (map.data + i + offset, size))
        pmt_fixup (map.data + i, offset, size);
    }

  gst_buffer_unmap (buffer, &map);
}

static gboolean
fix_list_item (GstBuffer **buffer, guint idx, gpointer user_data)
{
  if (buffer_has_pmt_to_fix (*buffer))
    {
      *buffer = gst_buffer_make_writable (*buffer);
      buffer_fix_pmt (*buffer);
    }

  return TRUE;
}

static gboolean
check_list_item (GstBuffer **buffer, guint idx, gpointer user_data)
{
  gboolean *found = user_data;

  *found = buffer_has_pmt_to_fix (*buffer);
  return !*found;
}

static GstPadProbeReturn
pmt_fixup_probe (GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
  if (info->type & GST_PAD_PROBE_TYPE_BUFFER)
    {
      GstBuffer *buffer = gst_pad_probe_info_get_buffer (info);

      if (buffer_has_pmt_to_fix (buffer))
        {
          buffer = gst_buffer_make_writable (buffer);
          buffer_fix_pmt (buffer);
          GST_PAD_PROBE_INFO_DATA (info) = buffer;
        }
    }
  else if (info->type & GST_PAD_PROBE_TYPE_BUFFER_LIST)
    {
      GstBufferList *list = gst_pad_probe_info_get_buffer_list (info);
      gboolean found = FALSE;

      gst_buffer_list_foreach (list, check_list_item, &found);
      if (found)
        {
          list = gst_buffer_list_make_writable (list);
          gst_buffer_list_foreach (list, fix_list_item, NULL);
          GST_PAD_PROBE_INFO_DATA (info) = list;
        }
    }

  return GST_PAD_PROBE_OK;
}

void
wfd_lpcm_pay_install_pmt_fixup (GstElement *mpegtsmux)
{
  g_autoptr(GstPad) pad = NULL;

  if (g_object_get_data (G_OBJECT (mpegtsmux), "wfd-lpcm-pmt-fixup"))
    return;

  pad = gst_element_get_static_pad (mpegtsmux, "src");
  gst_pad_add_probe (pad,
                     GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST,
                     pmt_fixup_probe, NULL, NULL);
  g_object_set_data (G_OBJECT (mpegtsmux), "wfd-lpcm-pmt-fixup", GINT_TO_POINTER (1));
}
