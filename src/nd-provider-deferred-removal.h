/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <gio/gio.h>
#include "nd-sink.h"

G_BEGIN_DECLS

/*
 * NdDeferredRemoval:
 *
 * Shared helper for discovery providers: when a discovered sink vanishes
 * from mDNS while it is streaming (or about to stream), its removal is
 * deferred until the sink leaves the streaming states, and then performed
 * from a low-priority idle to avoid re-entrancy issues.
 */
typedef struct _NdDeferredRemoval NdDeferredRemoval;

NdDeferredRemoval * nd_deferred_removal_new (GObject   *provider,
                                             GPtrArray *sinks);

/* Returns TRUE when removal was deferred (the sink is streaming) and the
 * provider must NOT remove the sink itself; FALSE when the sink is idle
 * and the caller should remove it immediately. */
gboolean nd_deferred_removal_schedule (NdDeferredRemoval *self,
                                       NdSink            *sink);

/* Drop the sink's pending deferred removal, if any (e.g. when the service
 * is re-announced while the sink still streams). Returns TRUE when a
 * pending removal was cancelled. */
gboolean nd_deferred_removal_cancel (NdDeferredRemoval *self,
                                     NdSink            *sink);

/* Drop all pending deferred removals (e.g. when browsing stops and the
 * provider clears its sink list anyway). */
void nd_deferred_removal_cancel_all (NdDeferredRemoval *self);

void nd_deferred_removal_free (NdDeferredRemoval *self);

G_END_DECLS
