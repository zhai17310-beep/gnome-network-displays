/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "nd-signal-relay.h"

typedef struct
{
  GClosure      closure;
  GWeakRef      target;
  GMainContext *context;
  guint         signal_id;
} SignalRelay;

static gboolean
release_target (gpointer target)
{
  g_object_unref (target);
  return G_SOURCE_REMOVE;
}

/* The owner may drop its reference during an emission,
 * leaving the emission's reference as the last one. */
static void
release_on_context (SignalRelay *self, GObject *target)
{
  g_autoptr(GSource) source = NULL;

  if (g_main_context_is_owner (self->context))
    {
      g_object_unref (target);
      return;
    }

  source = g_idle_source_new ();
  g_source_set_callback (source, release_target, target, NULL);
  g_source_attach (source, self->context);
}

static void
signal_relay_marshal (GClosure     *closure,
                      GValue       *return_value,
                      guint         n_param_values,
                      const GValue *param_values,
                      gpointer      invocation_hint,
                      gpointer      marshal_data)
{
  SignalRelay *self = (SignalRelay *) closure;
  g_autofree GValue *values = NULL;
  GObject *target;
  guint i;

  target = g_weak_ref_get (&self->target);
  if (target == NULL)
    return;

  values = g_new0 (GValue, n_param_values);
  g_value_init (&values[0], G_OBJECT_TYPE (target));
  g_value_set_object (&values[0], target);
  for (i = 1; i < n_param_values; i++)
    {
      g_value_init (&values[i], G_VALUE_TYPE (&param_values[i]));
      g_value_copy (&param_values[i], &values[i]);
    }

  g_signal_emitv (values, self->signal_id, 0, return_value);

  for (i = 0; i < n_param_values; i++)
    g_value_unset (&values[i]);

  release_on_context (self, target);
}

static void
signal_relay_finalize (gpointer data, GClosure *closure)
{
  SignalRelay *self = (SignalRelay *) closure;

  g_weak_ref_clear (&self->target);
  g_main_context_unref (self->context);
}

static gboolean
has_same_signature (guint emitter_signal_id, guint target_signal_id)
{
  GSignalQuery emitter_query;
  GSignalQuery target_query;
  guint i;

  g_signal_query (emitter_signal_id, &emitter_query);
  g_signal_query (target_signal_id, &target_query);

  if ((emitter_query.return_type & ~G_SIGNAL_TYPE_STATIC_SCOPE) !=
      (target_query.return_type & ~G_SIGNAL_TYPE_STATIC_SCOPE))
    return FALSE;

  if (emitter_query.n_params != target_query.n_params)
    return FALSE;

  for (i = 0; i < emitter_query.n_params; i++)
    {
      if ((emitter_query.param_types[i] & ~G_SIGNAL_TYPE_STATIC_SCOPE) !=
          (target_query.param_types[i] & ~G_SIGNAL_TYPE_STATIC_SCOPE))
        return FALSE;
    }

  return TRUE;
}

gulong
nd_signal_relay_connect (GObject     *emitter,
                         const gchar *signal_name,
                         GObject     *target)
{
  GClosure *closure;
  SignalRelay *self;
  guint emitter_signal_id;
  guint target_signal_id;

  g_return_val_if_fail (G_IS_OBJECT (emitter), 0);
  g_return_val_if_fail (signal_name != NULL, 0);
  g_return_val_if_fail (G_IS_OBJECT (target), 0);

  emitter_signal_id = g_signal_lookup (signal_name, G_OBJECT_TYPE (emitter));
  target_signal_id = g_signal_lookup (signal_name, G_OBJECT_TYPE (target));
  g_return_val_if_fail (emitter_signal_id != 0, 0);
  g_return_val_if_fail (target_signal_id != 0, 0);
  g_return_val_if_fail (has_same_signature (emitter_signal_id, target_signal_id), 0);

  /* The closure data only identifies the handler; it is never dereferenced. */
  closure = g_closure_new_simple (sizeof (SignalRelay), target);
  self = (SignalRelay *) closure;
  g_weak_ref_init (&self->target, target);
  self->context = g_main_context_ref_thread_default ();
  self->signal_id = target_signal_id;
  g_closure_set_marshal (closure, signal_relay_marshal);
  g_closure_add_finalize_notifier (closure, NULL, signal_relay_finalize);

  return g_signal_connect_closure_by_id (emitter, emitter_signal_id, 0, closure, FALSE);
}
