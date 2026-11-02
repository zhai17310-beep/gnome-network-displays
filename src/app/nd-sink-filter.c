/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 Steve Sharpe
 */

#include "nd-sink-filter.h"
#include "nd-sink.h"

struct _NdSinkFilter
{
  GtkFilter   parent_instance;
  GListModel *source;
  GPtrArray  *watched;
  GRegex     *regex;
};

G_DEFINE_TYPE (NdSinkFilter, nd_sink_filter, GTK_TYPE_FILTER)

static gboolean
nd_sink_filter_match (GtkFilter *filter, gpointer item)
{
  NdSinkFilter *self = ND_SINK_FILTER (filter);
  g_autofree gchar *name = NULL;

  if (!self->regex)
    return TRUE;
  g_object_get (item, "display-name", &name, NULL);
  return name && g_regex_match (self->regex, name, 0, NULL);
}

static GtkFilterMatch
nd_sink_filter_get_strictness (GtkFilter *filter)
{
  return ND_SINK_FILTER (filter)->regex ? GTK_FILTER_MATCH_SOME : GTK_FILTER_MATCH_ALL;
}

static void
name_changed_cb (NdSinkFilter *self)
{
  gtk_filter_changed (GTK_FILTER (self), GTK_FILTER_CHANGE_DIFFERENT);
}

static void
items_changed_cb (NdSinkFilter *self, guint position, guint removed, guint added, GListModel *source)
{
  for (guint i = 0; i < removed; i++)
    {
      GObject *sink = g_ptr_array_index (self->watched, position);
      g_object_ref (sink);
      g_ptr_array_remove_index (self->watched, position);
      if (!g_ptr_array_find (self->watched, sink, NULL))
        g_signal_handlers_disconnect_by_data (sink, self);
      g_object_unref (sink);
    }
  for (guint i = 0; i < added; i++)
    {
      GObject *sink = g_list_model_get_item (source, position + i);
      if (!g_ptr_array_find (self->watched, sink, NULL))
        g_signal_connect_object (sink, "notify::display-name", (GCallback) name_changed_cb,
                                 self, G_CONNECT_SWAPPED);
      g_ptr_array_insert (self->watched, position + i, sink);
    }
}

static void
nd_sink_filter_dispose (GObject *object)
{
  NdSinkFilter *self = ND_SINK_FILTER (object);

  if (self->source)
    g_signal_handlers_disconnect_by_data (self->source, self);
  for (guint i = 0; i < self->watched->len; i++)
    g_signal_handlers_disconnect_by_data (g_ptr_array_index (self->watched, i), self);
  g_ptr_array_set_size (self->watched, 0);
  g_clear_object (&self->source);

  G_OBJECT_CLASS (nd_sink_filter_parent_class)->dispose (object);
}

static void
nd_sink_filter_finalize (GObject *object)
{
  NdSinkFilter *self = ND_SINK_FILTER (object);

  g_ptr_array_unref (self->watched);
  g_clear_pointer (&self->regex, g_regex_unref);
  G_OBJECT_CLASS (nd_sink_filter_parent_class)->finalize (object);
}

static void
nd_sink_filter_class_init (NdSinkFilterClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkFilterClass *filter_class = GTK_FILTER_CLASS (klass);

  object_class->dispose = nd_sink_filter_dispose;
  object_class->finalize = nd_sink_filter_finalize;
  filter_class->match = nd_sink_filter_match;
  filter_class->get_strictness = nd_sink_filter_get_strictness;
}

static void
nd_sink_filter_init (NdSinkFilter *self)
{
  self->watched = g_ptr_array_new_with_free_func (g_object_unref);
}

NdSinkFilter *
nd_sink_filter_new (GListModel *source)
{
  NdSinkFilter *self = g_object_new (ND_TYPE_SINK_FILTER, NULL);

  self->source = g_object_ref (source);
  items_changed_cb (self, 0, 0, g_list_model_get_n_items (source), source);
  g_signal_connect_object (source, "items-changed", (GCallback) items_changed_cb,
                           self, G_CONNECT_SWAPPED);
  return self;
}

gboolean
nd_sink_filter_set_pattern (NdSinkFilter *self, const gchar *pattern, GError **error)
{
  GRegex *regex = NULL;

  if (pattern && *pattern)
    {
      regex = g_regex_new (pattern, G_REGEX_CASELESS | G_REGEX_ANCHORED | G_REGEX_OPTIMIZE,
                           0, error);
      if (!regex)
        return FALSE;
    }
  g_clear_pointer (&self->regex, g_regex_unref);
  self->regex = regex;
  gtk_filter_changed (GTK_FILTER (self), GTK_FILTER_CHANGE_DIFFERENT);
  return TRUE;
}
