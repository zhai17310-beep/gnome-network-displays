/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 Steve Sharpe
 */

#include <gtk/gtk.h>
#include <gst/gst.h>
#include "nd-sink.h"
#include "nd-sink-filter.h"

typedef struct
{
  GObject parent_instance;
  gchar  *name;
} TestSink;
typedef struct { GObjectClass parent_class;
} TestSinkClass;
static gboolean have_display;
static void
sink_iface_init (NdSinkIface *iface)
{
}
G_DEFINE_TYPE_WITH_CODE (TestSink, test_sink, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (ND_TYPE_SINK, sink_iface_init))

static void
sink_get (GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  if (g_str_equal (pspec->name, "display-name"))
    g_value_set_string (value, ((TestSink *) object)->name);
}

static void
sink_finalize (GObject *object)
{
  g_free (((TestSink *) object)->name);
  G_OBJECT_CLASS (test_sink_parent_class)->finalize (object);
}

static void
test_sink_class_init (TestSinkClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  gpointer iface = g_type_default_interface_ref (ND_TYPE_SINK);
  guint n;
  g_autofree GParamSpec **properties = g_object_interface_list_properties (iface, &n);

  object_class->get_property = sink_get;
  object_class->finalize = sink_finalize;
  for (guint i = 0; i < n; i++)
    g_object_class_override_property (object_class, i + 1, properties[i]->name);
  g_type_default_interface_unref (iface);
}

static void
test_sink_init (TestSink *self)
{
}

static NdSink *
new_sink (const gchar *name)
{
  TestSink *self = g_object_new (test_sink_get_type (), NULL);

  self->name = g_strdup (name);
  return ND_SINK (self);
}

static void
rename_sink (NdSink *sink, const gchar *name)
{
  TestSink *self = (TestSink *) sink;

  g_free (self->name);
  self->name = g_strdup (name);
  g_object_notify (G_OBJECT (sink), "display-name");
}

static void
assert_item (GListModel *model, guint position, NdSink *expected)
{
  g_autoptr(NdSink) actual = g_list_model_get_item (model, position);
  g_assert_true (actual == expected);
}

static void
test_patterns (void)
{
  g_autoptr(GListStore) source = g_list_store_new (ND_TYPE_SINK);
  g_autoptr(NdSink) b = new_sink ("B520 - ScreenCast");
  g_autoptr(NdSink) c = new_sink ("C316");
  g_autoptr(NdSink) middle = new_sink ("Room B520");
  g_list_store_append (source, c);
  g_list_store_append (source, b);
  g_list_store_append (source, middle);
  g_autoptr(NdSinkFilter) filter = nd_sink_filter_new (G_LIST_MODEL (source));
  g_autoptr(GtkFilterListModel) model = gtk_filter_list_model_new (g_object_ref (G_LIST_MODEL (source)), g_object_ref (GTK_FILTER (filter)));

  g_assert_true (nd_sink_filter_set_pattern (filter, "b", NULL));
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 1);
  assert_item (G_LIST_MODEL (model), 0, b);
  g_assert_true (nd_sink_filter_set_pattern (filter, "B5", NULL));
  assert_item (G_LIST_MODEL (model), 0, b);
  g_assert_true (nd_sink_filter_set_pattern (filter, "B[35]2[0-9]", NULL));
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 1);
  g_assert_true (nd_sink_filter_set_pattern (filter, "B|C", NULL));
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 2);
  assert_item (G_LIST_MODEL (model), 0, c); /* Preserve source order. */
  assert_item (G_LIST_MODEL (model), 1, b);
  g_autoptr(GError) error = NULL;
  g_assert_false (nd_sink_filter_set_pattern (filter, "B[", &error));
  g_assert_nonnull (error);
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 2);
  g_assert_true (nd_sink_filter_set_pattern (filter, "^C", NULL));
  assert_item (G_LIST_MODEL (model), 0, c);
  g_assert_true (nd_sink_filter_set_pattern (filter, "Z", NULL));
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 0);
  g_assert_true (nd_sink_filter_set_pattern (filter, "", NULL));
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 3);
  g_assert_true (nd_sink_filter_set_pattern (filter, NULL, NULL));
  g_assert_cmpint (gtk_filter_get_strictness (GTK_FILTER (filter)), ==, GTK_FILTER_MATCH_ALL);
  /* Filtering does not remove hidden receivers from discovery/history. */
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (source)), ==, 3);
}

static void
test_live_changes (void)
{
  g_autoptr(GListStore) source = g_list_store_new (ND_TYPE_SINK);
  g_autoptr(NdSink) b = new_sink ("B520");
  g_autoptr(NdSink) c = new_sink ("C316");
  g_list_store_append (source, b);
  g_list_store_append (source, c);
  g_autoptr(NdSinkFilter) filter = nd_sink_filter_new (G_LIST_MODEL (source));
  g_autoptr(GtkFilterListModel) model = gtk_filter_list_model_new (g_object_ref (G_LIST_MODEL (source)), g_object_ref (GTK_FILTER (filter)));
  g_assert_true (nd_sink_filter_set_pattern (filter, "B5", NULL));
  rename_sink (c, "B512");
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 2);
  rename_sink (b, "C520");
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 1);
  assert_item (G_LIST_MODEL (model), 0, c);
  g_autoptr(NdSink) added = new_sink ("B526");
  g_list_store_insert (source, 0, added);
  assert_item (G_LIST_MODEL (model), 0, added);
  g_list_store_remove (source, 0);
  assert_item (G_LIST_MODEL (model), 0, c);
  gpointer moved[] = { c, b };
  g_list_store_splice (source, 0, 2, moved, 2);
  rename_sink (b, "B511");
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 2);
  assert_item (G_LIST_MODEL (model), 0, c);
  assert_item (G_LIST_MODEL (model), 1, b);
  /* Removing one occurrence must keep a shared item's rename observer. */
  g_list_store_append (source, b);
  g_list_store_remove (source, 1);
  rename_sink (b, "C511");
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 1);
}

static void
test_lifetime (void)
{
  g_autoptr(GListStore) source = g_list_store_new (ND_TYPE_SINK);
  NdSink *sink = new_sink ("B520");
  gpointer weak_sink = sink;
  g_object_add_weak_pointer (G_OBJECT (sink), &weak_sink);
  g_list_store_append (source, sink);
  g_autoptr(NdSinkFilter) filter = nd_sink_filter_new (G_LIST_MODEL (source));
  g_object_unref (sink);
  g_list_store_remove_all (source);
  g_assert_null (weak_sink);
  g_autoptr(NdSink) remaining = new_sink ("B526");
  g_list_store_append (source, remaining);
  gpointer weak_filter = filter;
  g_object_add_weak_pointer (G_OBJECT (filter), &weak_filter);
  g_clear_object (&filter);
  g_assert_null (weak_filter);
  rename_sink (remaining, "C316"); /* No callback into a destroyed filter. */
}

static GtkWidget *
make_row (gpointer item, gpointer data)
{
  GtkWidget *label = gtk_label_new (NULL);

  g_object_bind_property (item, "display-name", label, "label", G_BINDING_SYNC_CREATE);
  return label;
}

static void
test_bound_rows (void)
{
  if (!have_display)
    {
      g_test_skip ("GTK display unavailable");
      return;
    }
  g_autoptr(GListStore) source = g_list_store_new (ND_TYPE_SINK);
  g_autoptr(NdSink) b = new_sink ("B520");
  g_autoptr(NdSink) c = new_sink ("C316");
  g_list_store_append (source, c);
  g_list_store_append (source, b);
  g_autoptr(NdSinkFilter) filter = nd_sink_filter_new (G_LIST_MODEL (source));
  g_autoptr(GtkFilterListModel) model = gtk_filter_list_model_new (g_object_ref (G_LIST_MODEL (source)), g_object_ref (GTK_FILTER (filter)));
  g_autoptr(GtkWidget) list = g_object_ref_sink (gtk_list_box_new ());
  gtk_list_box_bind_model (GTK_LIST_BOX (list), G_LIST_MODEL (model), make_row, NULL, NULL);
  g_assert_true (nd_sink_filter_set_pattern (filter, "B", NULL));
  GtkListBoxRow *row = gtk_list_box_get_row_at_index (GTK_LIST_BOX (list), 0);
  GtkWidget *label = gtk_list_box_row_get_child (row);
  g_assert_cmpstr (gtk_label_get_text (GTK_LABEL (label)), ==, "B520");
  g_assert_null (gtk_list_box_get_row_at_index (GTK_LIST_BOX (list), 1));
  rename_sink (c, "B512");
  row = gtk_list_box_get_row_at_index (GTK_LIST_BOX (list), 0);
  g_assert_cmpstr (gtk_label_get_text (GTK_LABEL (gtk_list_box_row_get_child (row))), ==, "B512");
  g_assert_nonnull (gtk_list_box_get_row_at_index (GTK_LIST_BOX (list), 1));
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  gst_init (&argc, &argv);
  have_display = gtk_init_check () && gdk_display_get_default () != NULL;
  g_test_add_func ("/sink-filter/patterns", test_patterns);
  g_test_add_func ("/sink-filter/live-discovery-rename-order", test_live_changes);
  g_test_add_func ("/sink-filter/ownership-and-disconnect", test_lifetime);
  g_test_add_func ("/sink-filter/bound-rows", test_bound_rows);
  return g_test_run ();
}
