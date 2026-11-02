/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <glib-object.h>

/* Internal helper: the owner exposes a signal-strength property and must clear
 * this tracker before it is finalized. No reference to the owner is retained. */
typedef struct
{
  GObject *owner;
  gint     strength;
  gint64   last_seen;
  gint     notified_strength;
  guint    timer;
} NdSignalStrength;

gint nd_signal_strength_at (gint strength, gint64 last_seen, gint64 now);
gint64 nd_signal_strength_boottime (void);
void nd_signal_strength_init (NdSignalStrength *self, GObject *owner);
void nd_signal_strength_clear (NdSignalStrength *self);
void nd_signal_strength_update (NdSignalStrength *self, gint strength, gint64 last_seen);
gint nd_signal_strength_get (NdSignalStrength *self);
