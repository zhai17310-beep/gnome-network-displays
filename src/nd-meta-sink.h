/* nd-meta-sink.h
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

#include "nd-sink.h"

G_BEGIN_DECLS

#define ND_TYPE_META_SINK (nd_meta_sink_get_type ())
G_DECLARE_FINAL_TYPE (NdMetaSink, nd_meta_sink, ND, META_SINK, GObject)

NdMetaSink *  nd_meta_sink_new (NdSink * sink);

NdSink *      nd_meta_sink_get_sink (NdMetaSink * meta_sink);
void                  nd_meta_sink_add_sink (NdMetaSink *meta_sink,
                                             NdSink     *sink);
gboolean              nd_meta_sink_remove_sink (NdMetaSink *meta_sink,
                                                NdSink     *sink);
gboolean              nd_meta_sink_has_sink (NdMetaSink *meta_sink,
                                             NdSink     *sink);
NdSink *              nd_meta_sink_get_best_sink_excluding (NdMetaSink *meta_sink,
                                                            GType       exclude);
gboolean              nd_meta_sink_matches_sink (NdMetaSink *meta_sink,
                                                 NdSink     *sink);

/* Prefer a specific protocol (an NdSinkProtocol value) over the priority-based
 * default when the display is reachable by several. -1 restores automatic. */
void                  nd_meta_sink_set_preferred_protocol (NdMetaSink *meta_sink,
                                                           gint        protocol);
gint                  nd_meta_sink_get_preferred_protocol (NdMetaSink *meta_sink);

/* Rank the protocols for THIS display, most preferred first — the per-display
 * override of the built-in priority (which is a hardcoded constant per sink type
 * and so cannot express a user's choice). Pass NULL/0 to fall back to it. A
 * protocol the user ranked outranks every unranked one; the unranked keep their
 * built-in order among themselves. */
void                  nd_meta_sink_set_protocol_order (NdMetaSink *meta_sink,
                                                       const gint *order,
                                                       gsize       n_order);
const gint          * nd_meta_sink_get_protocol_order (NdMetaSink *meta_sink,
                                                       gsize      *n_order);

G_END_DECLS
