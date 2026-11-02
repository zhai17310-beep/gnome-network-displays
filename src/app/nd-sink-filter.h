/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 Steve Sharpe
 */

#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define ND_TYPE_SINK_FILTER (nd_sink_filter_get_type ())
G_DECLARE_FINAL_TYPE (NdSinkFilter, nd_sink_filter, ND, SINK_FILTER, GtkFilter)

NdSinkFilter *nd_sink_filter_new (GListModel * source);
/* Invalid expressions leave the last valid filter in place. */
gboolean nd_sink_filter_set_pattern (NdSinkFilter *self,
                                     const gchar  *pattern,
                                     GError      **error);

G_END_DECLS
