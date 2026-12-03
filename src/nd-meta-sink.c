/* nd-meta-sink.c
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

#include <string.h>
#include "gnome-network-displays-config.h"
#include "nd-meta-sink.h"
#include "nd-sink.h"

struct _NdMetaSink
{
  GObject    parent_instance;

  gchar     *uuid;
  NdSink    *current_sink;
  GPtrArray *sinks;
  gint       preferred_protocol;   /* NdSinkProtocol, or -1 for automatic */

  /* A per-display ranking of protocols, most preferred first (NULL = fall back to
   * each sink's built-in priority). The built-in priority is a hardcoded constant
   * per sink type, so a user's override cannot be expressed by changing it. */
  gint *protocol_order;
  gsize n_protocol_order;
};

enum {
  PROP_SINK = 1,
  PROP_SINKS,

  PROP_UUID,
  PROP_DISPLAY_NAME,
  PROP_MATCHES,
  PROP_PRIORITY,
  PROP_STATE,
  PROP_PROTOCOL,
  PROP_MISSING_VIDEO_CODEC,
  PROP_MISSING_AUDIO_CODEC,
  PROP_MISSING_MUXER_CODEC,
  PROP_MISSING_FIREWALL_ZONE,

  PROP_LAST = PROP_UUID,
};

static void nd_meta_sink_sink_iface_init (NdSinkIface *iface);
static NdSink * nd_meta_sink_sink_start_stream (NdSink *sink);
static void nd_meta_sink_sink_stop_stream (NdSink *sink);
static gchar * nd_meta_sink_sink_to_uri (NdSink *sink);
static void nd_meta_sink_update (NdMetaSink *meta_sink);
static gboolean sink_is_engaged (NdSink *sink);
static void nd_meta_sink_child_notify_state_cb (NdMetaSink *meta_sink,
                                                GParamSpec *pspec,
                                                NdSink     *sink);

G_DEFINE_TYPE_EXTENDED (NdMetaSink, nd_meta_sink, G_TYPE_OBJECT, 0,
                        G_IMPLEMENT_INTERFACE (ND_TYPE_SINK,
                                               nd_meta_sink_sink_iface_init);
                       )

static GParamSpec * props[PROP_LAST] = { NULL, };

static void
nd_meta_sink_notify_sink_cb (NdMetaSink *meta_sink, GParamSpec *pspec, NdSink *sink)
{
  /* Propage the cb if this MetaSink also has a property of the same name */
  if (g_object_class_find_property (G_OBJECT_GET_CLASS (meta_sink), pspec->name))
    {
      g_debug ("MetaSink: propagating notify::%s from current_sink to meta_sink", pspec->name);
      g_object_notify (G_OBJECT (meta_sink), pspec->name);
    }

  /* The live-sink pin held selection while this sink was engaged. When it goes
   * idle in place, re-run selection so a change deferred during the stream — a
   * newly discovered higher-priority peer, or a preference change — takes
   * effect now instead of waiting for an unrelated sink add/remove. (An ERROR
   * keeps the pin: the failure must be what the display reports until the
   * failed sink is removed.) */
  if (g_strcmp0 (pspec->name, "state") == 0 &&
      sink == meta_sink->current_sink &&
      !sink_is_engaged (sink))
    nd_meta_sink_update (meta_sink);
}

/* Watches the state of EVERY child (not just current_sink). A child that
 * becomes engaged — typically a freshly-added live sink that has just started
 * connecting/streaming — must be promoted to current_sink so this display
 * reports the running session, even if an idle sibling ranks higher under the
 * protocol order. nd_meta_sink_update() does the promotion and no-ops when
 * nothing actually moves. */
static void
nd_meta_sink_child_notify_state_cb (NdMetaSink *meta_sink, GParamSpec *pspec, NdSink *sink)
{
  nd_meta_sink_update (meta_sink);
}

/* How strongly @sink is preferred. Without a per-display order this is simply the
 * sink's built-in priority. With one, a ranked protocol outranks EVERY unranked
 * one (earlier in the list = stronger), and the unranked fall back to the built-in
 * priority among themselves — so a partial order still behaves sensibly. */
static gint
nd_meta_sink_rank (NdMetaSink *meta_sink, NdSink *sink)
{
  NdSinkProtocol protocol;
  gint priority;

  g_object_get (sink, "protocol", &protocol, "priority", &priority, NULL);

  for (gsize i = 0; i < meta_sink->n_protocol_order; i++)
    if (meta_sink->protocol_order[i] == (gint) protocol)
      return G_MAXINT - (gint) i;   /* always above any built-in priority */

  return priority;
}

/* TRUE while @sink is engaged in a stream (connecting through streaming, or
 * errored), i.e. anything but idle. The engaged sink is pinned by the selector. */
static gboolean
sink_is_engaged (NdSink *sink)
{
  NdSinkState state;

  if (sink == NULL)
    return FALSE;

  g_object_get (sink, "state", &state, NULL);

  /* ERROR counts as engaged: a failed live sink stays in place for a moment so
   * the error is what this display reports (and the client can show it).
   * Dropping the pin on ERROR would hand selection to an idle discovery
   * sibling, whose DISCONNECTED state would mask the failure entirely under a
   * per-display protocol order. Selection re-runs when the sink is removed. */
  return state != ND_SINK_STATE_DISCONNECTED;
}

/* The child the user's preference or the ranking selects, ignoring children of
 * type @exclude (G_TYPE_INVALID: none); NULL when there is none. Without a
 * preference, a discovered child beats every manual one: a manual sink is a
 * guess (forced, or remembered from an earlier session) that may be stale. */
static NdSink *
nd_meta_sink_pick (NdMetaSink *meta_sink, GType exclude, gint *best_priority_out)
{
  gint best_priority = G_MININT;
  gboolean best_manual = TRUE;
  NdSink *best_sink = NULL;
  NdSink *preferred_sink = NULL;

  for (guint i = 0; i < meta_sink->sinks->len; i++)
    {
      NdSink *sink;
      gint priority;
      gboolean manual;
      sink = g_ptr_array_index (meta_sink->sinks, i);

      if (exclude != G_TYPE_INVALID && G_TYPE_CHECK_INSTANCE_TYPE (sink, exclude))
        continue;

      priority = nd_meta_sink_rank (meta_sink, sink);
      manual = g_object_get_data (G_OBJECT (sink), ND_SINK_MANUAL_KEY) != NULL;
      if (best_sink && manual == best_manual && priority == best_priority)
        g_debug ("MetaSink: Found two sinks with identical priority! Preferred order is undefined. Priority: %i", priority);

      if (best_sink == NULL ||
          (manual == best_manual ? priority > best_priority : !manual))
        {
          best_sink = sink;
          best_priority = priority;
          best_manual = manual;
        }

      if (meta_sink->preferred_protocol >= 0)
        {
          NdSinkProtocol protocol;
          g_object_get (sink, "protocol", &protocol, NULL);
          if ((gint) protocol == meta_sink->preferred_protocol)
            preferred_sink = sink;
        }
    }

  /* A user-chosen protocol wins over the priority default when available. */
  if (preferred_sink)
    best_sink = preferred_sink;

  if (best_priority_out)
    *best_priority_out = best_priority;
  return best_sink;
}

static void
nd_meta_sink_update (NdMetaSink *meta_sink)
{
  gint i;
  gint best_priority = G_MININT;
  NdSink *best_sink = NULL;

  /* The live sink always wins: once a stream is under way, never re-select while
   * that sink is still present. Switching current_sink mid-stream (a newly
   * discovered higher-priority peer, a preference change) would re-point this
   * meta sink's state/property propagation at an idle sink and disrupt the
   * running session. It is released to normal selection once it goes idle. */
  if (sink_is_engaged (meta_sink->current_sink) &&
      nd_meta_sink_has_sink (meta_sink, meta_sink->current_sink))
    return;

  best_sink = nd_meta_sink_pick (meta_sink, G_TYPE_INVALID, &best_priority);

  /* An engaged child (a live sink that has started connecting/streaming) is the
   * active session and must win: this display has to report the running stream,
   * not an idle, higher-ranked discovery sibling that a protocol order would
   * otherwise select. The pin at the top then keeps it stable for the session. */
  for (i = 0; i < meta_sink->sinks->len; i++)
    {
      NdSink *sink = g_ptr_array_index (meta_sink->sinks, i);
      if (sink_is_engaged (sink))
        {
          best_sink = sink;
          break;
        }
    }

  /* Nothing has changed */
  if (best_sink == meta_sink->current_sink)
    return;

  if (meta_sink->current_sink)
    {
      /* Only the property pass-through handler; leave the per-child state watch
       * (also keyed on meta_sink) connected — current_sink is still a child. */
      g_signal_handlers_disconnect_by_func (meta_sink->current_sink,
                                            nd_meta_sink_notify_sink_cb, meta_sink);
      g_clear_object (&meta_sink->current_sink);
    }

  if (best_sink)
    {
      gchar *sink_name = NULL;
      g_object_get (best_sink, "display-name", &sink_name, NULL);
      meta_sink->current_sink = g_object_ref (best_sink);
      g_signal_connect_object (meta_sink->current_sink,
                               "notify", (GCallback) nd_meta_sink_notify_sink_cb,
                               meta_sink, G_CONNECT_SWAPPED);
      g_debug ("MetaSink: Priority sink updated. Priority: %i, sink: %s (%s)",
               best_priority, sink_name ? sink_name : "(null)",
               G_OBJECT_TYPE_NAME (best_sink));
      g_free (sink_name);
    }
  else
    g_debug ("MetaSink: No usable sink is left, object has become invalid.");

  /* Notify the pass-through properties */
  g_object_notify (G_OBJECT (meta_sink), "display-name");
  g_object_notify (G_OBJECT (meta_sink), "priority");
  g_object_notify (G_OBJECT (meta_sink), "state");
  g_object_notify (G_OBJECT (meta_sink), "protocol");
  g_object_notify (G_OBJECT (meta_sink), "missing-video-codec");
  g_object_notify (G_OBJECT (meta_sink), "missing-audio-codec");
  g_object_notify (G_OBJECT (meta_sink), "missing-muxer-codec");
  g_object_notify (G_OBJECT (meta_sink), "missing-firewall-zone");
}

static void
nd_meta_sink_get_property (GObject    *object,
                           guint       prop_id,
                           GValue     *value,
                           GParamSpec *pspec)
{
  NdMetaSink *meta_sink = ND_META_SINK (object);

  switch (prop_id)
    {
    case PROP_SINK:
      g_value_set_object (value, meta_sink->current_sink);
      break;

    case PROP_SINKS:
      g_value_set_boxed (value, meta_sink->sinks);
      break;

    case PROP_UUID:
      g_value_set_string (value, meta_sink->uuid);
      break;

    case PROP_DISPLAY_NAME:
      if (meta_sink->current_sink)
        g_object_get_property (G_OBJECT (meta_sink->current_sink), pspec->name, value);
      else
        g_value_set_static_string (value, NULL);
      break;

    case PROP_MATCHES:
      {
        g_autoptr(GPtrArray) res = NULL;
        res = g_ptr_array_new_with_free_func (g_free);

        for (gint i = 0; i < meta_sink->sinks->len; i++)
          {
            g_autoptr(GPtrArray) sub_matches = NULL;

            g_object_get (g_ptr_array_index (meta_sink->sinks, i),
                          "matches", &sub_matches,
                          NULL);

            for (gint j = 0; j < sub_matches->len; j++)
              if (!g_ptr_array_find_with_equal_func (res, g_ptr_array_index (sub_matches, j), g_str_equal, NULL))
                g_ptr_array_add (res, g_strdup (g_ptr_array_index (sub_matches, j)));
          }

        g_value_take_boxed (value, g_steal_pointer (&res));
        break;
      }

    case PROP_PRIORITY:
      if (meta_sink->current_sink)
        g_object_get_property (G_OBJECT (meta_sink->current_sink), pspec->name, value);
      else
        g_value_set_int (value, 0);
      break;

    case PROP_STATE:
      if (meta_sink->current_sink)
        g_object_get_property (G_OBJECT (meta_sink->current_sink), pspec->name, value);
      else
        g_value_set_enum (value, ND_SINK_STATE_DISCONNECTED);
      break;

    case PROP_PROTOCOL:
      if (meta_sink->current_sink)
        g_object_get_property (G_OBJECT (meta_sink->current_sink), pspec->name, value);
      else
        g_value_set_enum (value, ND_SINK_PROTOCOL_META);
      break;

    case PROP_MISSING_VIDEO_CODEC:
    case PROP_MISSING_AUDIO_CODEC:
    case PROP_MISSING_MUXER_CODEC:
      if (meta_sink->current_sink)
        g_object_get_property (G_OBJECT (meta_sink->current_sink), pspec->name, value);
      else
        g_value_set_object (value, NULL);
      break;

    case PROP_MISSING_FIREWALL_ZONE:
      if (meta_sink->current_sink)
        g_object_get_property (G_OBJECT (meta_sink->current_sink), pspec->name, value);
      else
        g_value_set_static_string (value, NULL);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
nd_meta_sink_set_property (GObject      *object,
                           guint         prop_id,
                           const GValue *value,
                           GParamSpec   *pspec)
{
  NdMetaSink *meta_sink = ND_META_SINK (object);

  switch (prop_id)
    {
    case PROP_SINK:
      nd_meta_sink_add_sink (meta_sink, g_value_get_object (value));
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
nd_meta_sink_finalize (GObject *object)
{
  NdMetaSink *meta_sink = ND_META_SINK (object);

  g_ptr_array_free (meta_sink->sinks, TRUE);
  meta_sink->sinks = NULL;

  if (meta_sink->current_sink)
    g_signal_handlers_disconnect_by_data (meta_sink->current_sink, meta_sink);
  g_clear_object (&meta_sink->current_sink);

  g_clear_pointer (&meta_sink->uuid, g_free);
  g_clear_pointer (&meta_sink->protocol_order, g_free);
  G_OBJECT_CLASS (nd_meta_sink_parent_class)->finalize (object);
}

static void
nd_meta_sink_class_init (NdMetaSinkClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = nd_meta_sink_get_property;
  object_class->set_property = nd_meta_sink_set_property;
  object_class->finalize = nd_meta_sink_finalize;

  props[PROP_SINK] =
    g_param_spec_object ("sink", "sink",
                         "The currently selected sink. Writing the property results in the sink to be added (but not necessarily selected).",
                         ND_TYPE_SINK,
                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

  props[PROP_SINKS] =
    g_param_spec_boxed ("sinks", "sinks",
                        "All sinks that are grouped into the meta sink.",
                        G_TYPE_PTR_ARRAY,
                        G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, PROP_LAST, props);

  g_object_class_override_property (object_class, PROP_UUID, "uuid");
  g_object_class_override_property (object_class, PROP_DISPLAY_NAME, "display-name");
  g_object_class_override_property (object_class, PROP_MATCHES, "matches");
  g_object_class_override_property (object_class, PROP_PRIORITY, "priority");
  g_object_class_override_property (object_class, PROP_STATE, "state");
  g_object_class_override_property (object_class, PROP_PROTOCOL, "protocol");
  g_object_class_override_property (object_class, PROP_MISSING_VIDEO_CODEC, "missing-video-codec");
  g_object_class_override_property (object_class, PROP_MISSING_AUDIO_CODEC, "missing-audio-codec");
  g_object_class_override_property (object_class, PROP_MISSING_MUXER_CODEC, "missing-muxer-codec");
  g_object_class_override_property (object_class, PROP_MISSING_FIREWALL_ZONE, "missing-firewall-zone");
}

static void
nd_meta_sink_init (NdMetaSink *meta_sink)
{
  meta_sink->uuid = g_uuid_string_random ();
  meta_sink->sinks = g_ptr_array_new_with_free_func (g_object_unref);
  meta_sink->preferred_protocol = -1;
}

void
nd_meta_sink_set_preferred_protocol (NdMetaSink *meta_sink, gint protocol)
{
  g_return_if_fail (ND_IS_META_SINK (meta_sink));

  if (meta_sink->preferred_protocol == protocol)
    return;

  meta_sink->preferred_protocol = protocol;
  nd_meta_sink_update (meta_sink);
}

/* Rank the protocols for THIS display, most preferred first. @order may be NULL
 * (or empty) to fall back to the built-in priority. An explicitly pinned
 * preferred protocol still wins over the ranking when that protocol is present. */
void
nd_meta_sink_set_protocol_order (NdMetaSink *meta_sink, const gint *order, gsize n_order)
{
  g_return_if_fail (ND_IS_META_SINK (meta_sink));

  if (meta_sink->n_protocol_order == n_order &&
      (n_order == 0 ||
       memcmp (meta_sink->protocol_order, order, n_order * sizeof (gint)) == 0))
    return;

  g_clear_pointer (&meta_sink->protocol_order, g_free);
  meta_sink->n_protocol_order = 0;

  if (order && n_order > 0)
    {
      meta_sink->protocol_order = g_memdup2 (order, n_order * sizeof (gint));
      meta_sink->n_protocol_order = n_order;
    }

  nd_meta_sink_update (meta_sink);
}

const gint *
nd_meta_sink_get_protocol_order (NdMetaSink *meta_sink, gsize *n_order)
{
  g_return_val_if_fail (ND_IS_META_SINK (meta_sink), NULL);

  if (n_order)
    *n_order = meta_sink->n_protocol_order;
  return meta_sink->protocol_order;
}

gint
nd_meta_sink_get_preferred_protocol (NdMetaSink *meta_sink)
{
  g_return_val_if_fail (ND_IS_META_SINK (meta_sink), -1);

  return meta_sink->preferred_protocol;
}

static gchar *
nd_meta_sink_sink_to_uri (NdSink *sink)
{
  NdMetaSink *meta_sink = ND_META_SINK (sink);

  g_assert (meta_sink->current_sink);

  return nd_sink_to_uri (meta_sink->current_sink);
}

/******************************************************************
* NdSink interface implementation
******************************************************************/

static void
nd_meta_sink_sink_iface_init (NdSinkIface *iface)
{
  iface->start_stream = nd_meta_sink_sink_start_stream;
  iface->stop_stream = nd_meta_sink_sink_stop_stream;
  iface->to_uri = nd_meta_sink_sink_to_uri;
}

static NdSink *
nd_meta_sink_sink_start_stream (NdSink *sink)
{
  NdMetaSink *meta_sink = ND_META_SINK (sink);

  g_assert (meta_sink->current_sink);

  return nd_sink_start_stream (meta_sink->current_sink);
}

static void
nd_meta_sink_sink_stop_stream (NdSink *sink)
{
  /* This must not happen. */
  g_assert_not_reached ();
}

/******************************************************************
* NdMetaSink public functions
******************************************************************/

/**
 * nd_meta_sink_get_sink
 * @meta_sink: a #NdMetaSink
 *
 * Retrieve the currently selected sink for this meta sink.
 *
 * Returns: (transfer none): The selected sink
 */
NdSink *
nd_meta_sink_get_sink (NdMetaSink *meta_sink)
{
  return meta_sink->current_sink;
}

/**
 * nd_meta_sink_add_sink
 * @meta_sink: a #NdMetaSink
 * @sink: a #NdSink
 *
 * Adds the sink to the list of known sinks.
 */
void
nd_meta_sink_add_sink (NdMetaSink *meta_sink,
                       NdSink     *sink)
{
  g_assert (!nd_meta_sink_has_sink (meta_sink, sink));

  g_ptr_array_add (meta_sink->sinks, g_object_ref (sink));

  /* Watch this child's state so a sink that later becomes engaged (a live sink
   * that started streaming) is promoted to current_sink by nd_meta_sink_update. */
  g_signal_connect_object (sink, "notify::state",
                           (GCallback) nd_meta_sink_child_notify_state_cb,
                           meta_sink, G_CONNECT_SWAPPED);

  nd_meta_sink_update (meta_sink);

  g_object_notify_by_pspec (G_OBJECT (meta_sink), props[PROP_SINKS]);
  g_object_notify (G_OBJECT (meta_sink), "matches");
}

/**
 * nd_meta_sink_remove_sink
 * @meta_sink: a #NdMetaSink
 * @sink: a #NdSink
 *
 * Remove the given sink from the meta sink. If the last child
 * sink has been removed, then the metasink becomes invalid.
 *
 * Returns:
 *   #TRUE if no sinks are left and the #NdMetaSink has become invalid.
 */
gboolean
nd_meta_sink_remove_sink (NdMetaSink *meta_sink,
                          NdSink     *sink)
{
  g_signal_handlers_disconnect_by_func (sink,
                                        nd_meta_sink_child_notify_state_cb, meta_sink);

  g_assert (g_ptr_array_remove (meta_sink->sinks, sink));

  nd_meta_sink_update (meta_sink);

  g_object_notify_by_pspec (G_OBJECT (meta_sink), props[PROP_SINKS]);
  g_object_notify (G_OBJECT (meta_sink), "matches");

  return meta_sink->sinks->len <= 0;
}

/**
 * nd_meta_sink_has_sink
 * @meta_sink: a #NdMetaSink
 * @sink: a #NdSink
 *
 * Checks whether meta sink contains the given sink as a child sink.
 *
 * Returns:
 *   Whether @sink is contained in @meta_sink.
 */
/**
 * nd_meta_sink_get_best_sink_excluding:
 * @meta_sink: a #NdMetaSink
 * @exclude: a type of child to leave out
 *
 * Returns: (transfer none) (nullable): the child that selection would pick if
 * no child of type @exclude were present.
 */
NdSink *
nd_meta_sink_get_best_sink_excluding (NdMetaSink *meta_sink,
                                      GType       exclude)
{
  return nd_meta_sink_pick (meta_sink, exclude, NULL);
}

gboolean
nd_meta_sink_has_sink (NdMetaSink *meta_sink,
                       NdSink     *sink)
{
  if (!meta_sink->sinks)
    return FALSE;

  return g_ptr_array_find (meta_sink->sinks, sink, NULL);
}

/**
 * nd_meta_sink_matches_sink:
 * @meta_sink: a #NdMetaSink
 * @sink: a #NdSink
 *
 * Checks whether meta sink can be considered equal to the given sink.
 *
 * Returns:
 *   Whether @sink should be contained in @meta_sink.
 */
gboolean
nd_meta_sink_matches_sink (NdMetaSink *meta_sink,
                           NdSink     *sink)
{
  g_autoptr(GPtrArray) needles = NULL;

  g_object_get (sink, "matches", &needles, NULL);

  g_return_val_if_fail (needles, FALSE);

  g_debug ("MetaSink: checking match for sink with %u needles", needles->len);
  for (guint k = 0; k < needles->len; k++)
    g_debug ("MetaSink:   needle[%u] = '%s'", k, (const char *) g_ptr_array_index (needles, k));

  for (gint i = 0; i < meta_sink->sinks->len; i++)
    {
      g_autoptr(GPtrArray) sub_matches = NULL;

      g_object_get (g_ptr_array_index (meta_sink->sinks, i),
                    "matches", &sub_matches,
                    NULL);

      g_debug ("MetaSink: meta_sink[%d] has %u sub_matches", i, sub_matches ? sub_matches->len : 0);
      if (sub_matches)
        for (guint m = 0; m < sub_matches->len; m++)
          g_debug ("MetaSink:   sub_match[%u] = '%s'", m, (const char *) g_ptr_array_index (sub_matches, m));

      for (gint j = 0; j < needles->len; j++)
        if (g_ptr_array_find_with_equal_func (sub_matches,
                                              g_ptr_array_index (needles, j),
                                              g_str_equal, NULL))
          {
            g_debug ("MetaSink: MATCH found for '%s'", (const char *) g_ptr_array_index (needles, j));
            return TRUE;
          }
    }

  g_debug ("MetaSink: no match found");
  return FALSE;
}

NdMetaSink *
nd_meta_sink_new (NdSink *sink)
{
  return g_object_new (ND_TYPE_META_SINK,
                       "sink", sink,
                       NULL);
}
