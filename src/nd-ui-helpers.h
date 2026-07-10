/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <glib.h>
#include "nd-sink.h"

G_BEGIN_DECLS

/*
 * Shared user-visible labels and resolution choices for the app and the
 * client UIs, so the two frontends cannot drift apart.
 */

typedef struct
{
  guint       width;      /* 0 = automatic */
  guint       height;
  gdouble     frequency;
  const char *label;
} NdResolutionOption;

const gchar * nd_pretty_state_name (NdSinkState state);
const gchar * nd_pretty_protocol_name (NdSinkProtocol protocol);
const NdResolutionOption * nd_resolution_options_get (gsize *n_options);

/* Human-readable comma-separated list of the protocols a display is reachable by
 * (e.g. "Chromecast, AirPlay protocol"), or NULL when empty. Newly allocated. */
gchar * nd_format_protocol_abilities (const gint *protocols,
                                      gsize       n_protocols);

/* Whether two protocol-value lists hold the same set (order-independent). */
gboolean nd_protocol_lists_equal (const gint *a,
                                  gsize       na,
                                  const gint *b,
                                  gsize       nb);

G_END_DECLS
