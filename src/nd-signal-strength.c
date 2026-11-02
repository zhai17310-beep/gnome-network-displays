/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "nd-signal-strength.h"
#include <time.h>

gint64
nd_signal_strength_boottime (void)
{
  struct timespec now;

  if (clock_gettime (CLOCK_BOOTTIME, &now) != 0)
    return -1;
  return now.tv_sec;
}

gint
nd_signal_strength_at (gint strength, gint64 last_seen, gint64 now)
{
  /* libNM's LastSeen is in CLOCK_BOOTTIME seconds, including suspend time.
   * Allow three normal 20-second discovery intervals before expiring it. */
  if (last_seen < 0 || now < last_seen || now - last_seen > 60)
    return -1;
  return strength;
}

gint
nd_signal_strength_get (NdSignalStrength *self)
{
  return nd_signal_strength_at (self->strength, self->last_seen,
                                nd_signal_strength_boottime ());
}

static gboolean
refresh (gpointer data)
{
  NdSignalStrength *self = data;
  gint strength = nd_signal_strength_get (self);

  if (strength != self->notified_strength)
    {
      self->notified_strength = strength;
      g_object_notify (self->owner, "signal-strength");
    }
  return G_SOURCE_CONTINUE;
}

void
nd_signal_strength_init (NdSignalStrength *self, GObject *owner)
{
  self->owner = owner;
  self->strength = -1;
  self->last_seen = -1;
  self->notified_strength = -1;
  /* Discovery can pause while casting. Expire even without a libNM notify. */
  self->timer = g_timeout_add_seconds (1, refresh, self);
}

void
nd_signal_strength_clear (NdSignalStrength *self)
{
  if (self->timer)
    {
      g_source_remove (self->timer);
      self->timer = 0;
    }
}

void
nd_signal_strength_update (NdSignalStrength *self, gint strength, gint64 last_seen)
{
  self->strength = strength;
  self->last_seen = last_seen;
  refresh (self);
}
