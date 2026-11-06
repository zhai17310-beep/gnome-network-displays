/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <gio/gio.h>
#include "nd-sink.h"
#include "nd-dbus-systemd.h"

G_BEGIN_DECLS

#define ND_TYPE_LIVE_SINK (nd_live_sink_get_type ())

G_DECLARE_FINAL_TYPE (NdLiveSink, nd_live_sink, ND, LIVE_SINK, GObject)

/* Create from discovered running unit (used by NdLiveProvider).
 * @stream_instance is the unit's ND_STREAM_INSTANCE environment value
 * (may be NULL for streams started by older daemons). */
NdLiveSink * nd_live_sink_new (const gchar * uuid,
                               const gchar * display_name,
                               const gchar * ip_address,
                               const gchar * p2p_mac,
                               guint32 protocol,
                               const gchar * unit_name,
                               const gchar * stream_instance,
                               const gchar * const *matches,
                               NdDBusOrgFreedesktopSystemd1Manager * systemd_proxy);

/* Create from another sink for starting a new stream */
NdLiveSink * nd_live_sink_new_for_sink (NdSink                              *sink,
                                        NdDBusOrgFreedesktopSystemd1Manager *systemd_proxy,
                                        guint                                width,
                                        guint                                height,
                                        gdouble                              frequency);

const gchar * nd_live_sink_get_unit_name (NdLiveSink *self);
const gchar * nd_live_sink_get_stream_path (NdLiveSink *self);

/* Forward a first-time pairing code (from the client, via Manager.ProvidePin)
 * down to the stream subprocess. Emits NdLiveSink::pin-required when the stream
 * asks for one. */
void nd_live_sink_provide_pin (NdLiveSink  *self,
                               const gchar *pin);

/* Emit 'closed' NOW, cancelling any deferred emission (the grace period that
 * keeps an errored sink visible). Used when something needs the sink gone
 * immediately — e.g. a StartStream retry for the same display during the
 * grace period. Safe to call at most once; the sink is removed by the
 * provider's 'closed' handler. */
void nd_live_sink_force_close (NdLiveSink *self);

/* Unit liveness, independent of child/row state and a requested stop. */
gboolean nd_live_sink_is_unit_terminal (NdLiveSink *self);
gboolean nd_live_sink_has_pending_start (NdLiveSink *self);
void nd_live_sink_unit_removed (NdLiveSink *self);

/* Check with systemd whether the unit still exists (after UnitRemoved, which
 * systemd also sends for every unit on a daemon-reload); closes the sink if not. */
void nd_live_sink_confirm_unit (NdLiveSink *self);

G_END_DECLS
