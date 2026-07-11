/* nd-sink.h
 *
 * Copyright 2018 Benjamin Berg <bberg@redhat.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <gtk/gtk.h>
#include <glib-object.h>
#include "nd-enum-types.h"

G_BEGIN_DECLS

#define ND_TYPE_SINK (nd_sink_get_type ())
#define ND_SINK(obj)            (G_TYPE_CHECK_INSTANCE_CAST ((obj), ND_TYPE_SINK, NdSink))
#define ND_IS_SINK(obj)         (G_TYPE_CHECK_INSTANCE_TYPE ((obj), ND_TYPE_SINK))
#define ND_SINK_GET_IFACE(obj)  (G_TYPE_INSTANCE_GET_INTERFACE ((obj), ND_TYPE_SINK, NdSinkIface))

typedef struct _NdSink      NdSink;      /* dummy typedef */
typedef struct _NdSinkIface NdSinkIface;

/* GObject data keys marking special sinks: manual = injected without mDNS
 * discovery; unproven = not yet carried a successful stream, excluded from
 * stored ability recording. */
#define ND_SINK_MANUAL_KEY "nd-sink-manual"
#define ND_SINK_UNPROVEN_KEY "nd-sink-unproven"

typedef enum {
  ND_SINK_STATE_DISCONNECTED       =      0x0,
  ND_SINK_STATE_ENSURE_FIREWALL    =     0x50,
  ND_SINK_STATE_WAIT_P2P           =    0x100,
  ND_SINK_STATE_WAIT_SOCKET        =    0x110,
  ND_SINK_STATE_WAIT_STREAMING     =    0x120,
  ND_SINK_STATE_STREAMING          =   0x1000,
  ND_SINK_STATE_ERROR              =  0x10000,
} NdSinkState;

typedef enum {
  ND_SCREEN_CAST_SOURCE_TYPE_MONITOR = 1,
  ND_SCREEN_CAST_SOURCE_TYPE_WINDOW = 2,
  ND_SCREEN_CAST_SOURCE_TYPE_VIRTUAL = 4,
} NdScreenCastSourceType;

typedef enum {
  /* internal protocols */
  ND_SINK_PROTOCOL_META,
  ND_SINK_PROTOCOL_DUMMY_WFD_P2P,
  ND_SINK_PROTOCOL_DUMMY_CC,

  /* real protocols */
  ND_SINK_PROTOCOL_WFD_P2P,
  ND_SINK_PROTOCOL_WFD_MICE,
  ND_SINK_PROTOCOL_CC,
  ND_SINK_PROTOCOL_AIRPLAY,
} NdSinkProtocol;

struct _NdSinkIface
{
  /*< private >*/
  GTypeInterface g_iface;

  /*< public >*/
  NdSink * (* start_stream)   (NdSink *sink);
  void     (* stop_stream)    (NdSink *sink);
  gchar  * (* to_uri)         (NdSink *sink);
  gboolean (* set_resolution) (NdSink *sink,
                               guint   width,
                               guint   height,
                               gdouble framerate);
};

GType nd_sink_get_type (void) G_GNUC_CONST;

NdSink *nd_sink_start_stream (NdSink *sink);
void    nd_sink_stop_stream (NdSink *sink);
gchar  *nd_sink_to_uri (NdSink *sink);
gboolean nd_sink_set_resolution (NdSink *sink,
                                 guint   width,
                                 guint   height,
                                 gdouble framerate);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (NdSink, g_object_unref)

G_END_DECLS
