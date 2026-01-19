/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "nd-provider-deferred-removal.h"

struct _NdDeferredRemoval
{
  /* Unowned back-pointer: the provider owns this helper */
  GObject *provider;

  /* Unowned: the provider's sink array, freed in the provider's finalize
   * (all pending entries and their idles are cancelled in
   * nd_deferred_removal_free before that) */
  GPtrArray *sinks;

  /* sink (unowned key) → PendingRemoval (owned value) */
  GHashTable *pending;
};

typedef struct
{
  NdDeferredRemoval *removal;    /* unowned: entries never outlive the helper */
  NdSink            *sink;       /* owned */
  gulong             handler_id; /* notify::state handler, 0 once disconnected */
  guint              idle_id;    /* queued idle removal, 0 until scheduled */
} PendingRemoval;

static void
pending_removal_free (gpointer data)
{
  PendingRemoval *pending = data;

  if (pending->handler_id)
    g_signal_handler_disconnect (pending->sink, pending->handler_id);
  if (pending->idle_id)
    g_source_remove (pending->idle_id);
  g_object_unref (pending->sink);
  g_free (pending);
}

static gboolean
deferred_removal_idle_cb (gpointer user_data)
{
  PendingRemoval *pending = user_data;
  NdDeferredRemoval *self = pending->removal;

  g_autoptr(NdSink) sink = g_object_ref (pending->sink);
  guint idx;

  /* Drop the pending entry first: it must not remove this running source */
  pending->idle_id = 0;
  g_hash_table_remove (self->pending, sink);

  g_debug ("NdDeferredRemoval: idle removal of sink %p from %s",
           (void *) sink, G_OBJECT_TYPE_NAME (self->provider));

  if (g_ptr_array_find (self->sinks, sink, &idx))
    {
      g_ptr_array_remove_index (self->sinks, idx);
      g_signal_emit_by_name (self->provider, "sink-removed", sink);
    }
  else
    g_debug ("NdDeferredRemoval: sink %p already gone from sink list",
             (void *) sink);

  return G_SOURCE_REMOVE;
}

static void
sink_state_changed_cb (GObject    *object,
                       GParamSpec *pspec,
                       gpointer    user_data)
{
  PendingRemoval *pending = user_data;
  NdSink *sink = ND_SINK (object);
  NdSinkState state = ND_SINK_STATE_DISCONNECTED;

  g_object_get (sink, "state", &state, NULL);

  g_debug ("NdDeferredRemoval: pending sink %p state changed to %d (0x%x)",
           (void *) sink, state, state);

  /* Only proceed once the sink is no longer in a streaming state */
  if (state == ND_SINK_STATE_WAIT_STREAMING || state == ND_SINK_STATE_STREAMING)
    return;

  g_signal_handler_disconnect (sink, pending->handler_id);
  pending->handler_id = 0;

  g_debug ("NdDeferredRemoval: scheduling idle removal of sink %p", (void *) sink);

  /* Remove in an idle callback to avoid re-entrancy issues.
   * Use G_PRIORITY_LOW to ensure GTK has finished its frame processing.
   * The entry stays in the pending table so nd_deferred_removal_cancel can
   * still drop the queued idle if the service reappears before it runs. */
  pending->idle_id = g_idle_add_full (G_PRIORITY_LOW, deferred_removal_idle_cb,
                                      pending, NULL);
}

NdDeferredRemoval *
nd_deferred_removal_new (GObject   *provider,
                         GPtrArray *sinks)
{
  NdDeferredRemoval *self;

  g_return_val_if_fail (G_IS_OBJECT (provider), NULL);
  g_return_val_if_fail (sinks != NULL, NULL);

  self = g_new0 (NdDeferredRemoval, 1);
  self->provider = provider;
  self->sinks = sinks;
  self->pending = g_hash_table_new_full (g_direct_hash,
                                         g_direct_equal,
                                         NULL,
                                         pending_removal_free);

  return self;
}

gboolean
nd_deferred_removal_schedule (NdDeferredRemoval *self,
                              NdSink            *sink)
{
  NdSinkState state = ND_SINK_STATE_DISCONNECTED;

  g_return_val_if_fail (self != NULL, FALSE);
  g_return_val_if_fail (ND_IS_SINK (sink), FALSE);

  g_object_get (sink, "state", &state, NULL);

  /* Idle sinks are removed immediately by the caller */
  if (state != ND_SINK_STATE_WAIT_STREAMING && state != ND_SINK_STATE_STREAMING)
    return FALSE;

  if (g_hash_table_contains (self->pending, sink))
    {
      g_debug ("NdDeferredRemoval: sink %p already pending removal", (void *) sink);
      return TRUE;
    }

  g_debug ("NdDeferredRemoval: sink %p is streaming (state=%d); deferring removal",
           (void *) sink, state);

  PendingRemoval *pending = g_new0 (PendingRemoval, 1);
  pending->removal = self;
  pending->sink = g_object_ref (sink);
  pending->handler_id = g_signal_connect (sink,
                                          "notify::state",
                                          G_CALLBACK (sink_state_changed_cb),
                                          pending);
  g_hash_table_insert (self->pending, sink, pending);

  return TRUE;
}

gboolean
nd_deferred_removal_cancel (NdDeferredRemoval *self,
                            NdSink            *sink)
{
  g_return_val_if_fail (ND_IS_SINK (sink), FALSE);

  if (!self)
    return FALSE;

  /* Destroys the entry, disconnecting its handler / removing its idle */
  return g_hash_table_remove (self->pending, sink);
}

void
nd_deferred_removal_cancel_all (NdDeferredRemoval *self)
{
  if (!self)
    return;

  g_hash_table_remove_all (self->pending);
}

void
nd_deferred_removal_free (NdDeferredRemoval *self)
{
  if (!self)
    return;

  nd_deferred_removal_cancel_all (self);
  g_hash_table_destroy (self->pending);
  g_free (self);
}
