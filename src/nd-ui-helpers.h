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

G_END_DECLS
