/* nd-sink-row.c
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

#include "nd-sink-row.h"
#include <glib/gi18n.h>
#include "gnome-network-displays-config.h"

struct _NdSinkRow
{
  AdwActionRow       parent_instance;

  NdSink            *sink;
  NdReceiverHistory *history;
};

enum {
  PROP_SINK = 1,
  PROP_LAST,
};

G_DEFINE_TYPE (NdSinkRow, nd_sink_row, ADW_TYPE_ACTION_ROW)

static GParamSpec * props[PROP_LAST] = { NULL, };


static void
nd_sink_row_sync (NdSinkRow *self)
{
  gint strength;
  g_autofree gchar *subtitle = NULL;

  g_object_get (self->sink, "signal-strength", &strength, NULL);
  if (strength >= 0)
    subtitle = g_strdup_printf (_("Signal strength: %d%%"), strength);
  else
    subtitle = g_strdup (_("Signal strength unavailable"));

  if (self->history)
    {
      g_autoptr(NdReceiverHistoryEntry) entry = nd_receiver_history_lookup (self->history, self->sink);
      g_autofree gchar *details = nd_receiver_history_format_details (entry);
      g_autofree gchar *history_label = NULL;
      if (entry->connections)
        {
          g_autofree gchar *duration = nd_receiver_history_format_duration (entry->connected_usec);
          history_label = g_strdup_printf (_("%s streaming total"), duration);
        }
      else if (entry->sessions > 1)
        history_label = g_strdup (_("Seen before"));
      else if (entry->sessions == 1)
        history_label = g_strdup (_("First seen this session"));

      if (history_label)
        {
          gchar *combined = g_strdup_printf ("%s · %s", subtitle, history_label);
          g_free (subtitle);
          subtitle = combined;
          gtk_widget_set_tooltip_text (GTK_WIDGET (self), details);
        }
    }
  adw_action_row_set_subtitle (ADW_ACTION_ROW (self), subtitle);
}

static void
nd_sink_row_get_property (GObject    *object,
                          guint       prop_id,
                          GValue     *value,
                          GParamSpec *pspec)
{
  NdSinkRow *sink_row = ND_SINK_ROW (object);

  switch (prop_id)
    {
    case PROP_SINK:
      g_value_set_object (value, sink_row->sink);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
nd_sink_row_set_property (GObject      *object,
                          guint         prop_id,
                          const GValue *value,
                          GParamSpec   *pspec)
{
  NdSinkRow *sink_row = ND_SINK_ROW (object);

  switch (prop_id)
    {
    case PROP_SINK:
      g_assert (sink_row->sink == NULL);
      sink_row->sink = g_value_dup_object (value);

      g_assert (sink_row->sink != NULL);

      g_object_bind_property (sink_row->sink, "display-name", sink_row, "title", G_BINDING_SYNC_CREATE);
      g_signal_connect_object (sink_row->sink,
                               "notify::signal-strength",
                               (GCallback) nd_sink_row_sync,
                               object,
                               G_CONNECT_SWAPPED);
      nd_sink_row_sync (sink_row);

      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
nd_sink_row_finalize (GObject *object)
{
  NdSinkRow *sink_row = ND_SINK_ROW (object);

  g_signal_handlers_disconnect_by_data (sink_row->sink, object);
  if (sink_row->history)
    g_signal_handlers_disconnect_by_data (sink_row->history, object);
  g_clear_object (&sink_row->history);
  g_clear_object (&sink_row->sink);

  G_OBJECT_CLASS (nd_sink_row_parent_class)->finalize (object);
}

static void
nd_sink_row_class_init (NdSinkRowClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = nd_sink_row_get_property;
  object_class->set_property = nd_sink_row_set_property;
  object_class->finalize = nd_sink_row_finalize;

  props[PROP_SINK] =
    g_param_spec_object ("sink", "Sink",
                         "The sink that the row is representing.",
                         ND_TYPE_SINK,
                         G_PARAM_CONSTRUCT_ONLY | G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, PROP_LAST, props);
}

static void
nd_sink_row_init (NdSinkRow *self)
{
  gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (self), TRUE);
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (self), FALSE);
}

/**
 * nd_sink_row_new
 * @sink: a #NdSink
 *
 * Creates a new #NdSinkRow for the given #NdSink.
 *
 * Returns:
 *   a newly created #NdSinkRow
 */
GtkWidget *
nd_sink_row_new (NdSink *sink)
{
  return g_object_new (ND_TYPE_SINK_ROW,
                       "sink", sink,
                       NULL);
}

GtkWidget *
nd_sink_row_new_with_history (NdSink *sink, NdReceiverHistory *history)
{
  NdSinkRow *self = ND_SINK_ROW (nd_sink_row_new (sink));

  if (history)
    {
      self->history = g_object_ref (history);
      g_signal_connect_object (history, "changed", (GCallback) nd_sink_row_sync,
                               self, G_CONNECT_SWAPPED);
      g_signal_connect_object (sink, "notify::matches", (GCallback) nd_sink_row_sync,
                               self, G_CONNECT_SWAPPED);
      nd_sink_row_sync (self);
    }
  return GTK_WIDGET (self);
}

/**
 * nd_sink_row_get_sink
 * @sink_row: a #NdSinkRow
 *
 * Retrieve the #NdSink for this #NdSinkRow.
 *
 * Returns: (transfer none):
 *   the sink for this row
 */
NdSink *
nd_sink_row_get_sink (NdSinkRow *sink_row)
{
  return sink_row->sink;
}
