/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 Steve Sharpe
 */

#include <adwaita.h>
#include <gst/gst.h>
#include "nd-sink.h"
#include "nd-provider.h"
#include "nd-meta-sink.h"
#include "nd-sink-list-model.h"
#include "nd-sink-row.h"
#include "nd-signal-strength.h"
#include "nd-sink-filter.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC (NdProvider, g_object_unref)

static gboolean have_display;

typedef struct
{
  GObject parent_instance;
  const char *name;
  gint strength;
  gint priority;
  NdSinkState state;
  gboolean use_freshness;
  NdSignalStrength fresh_strength;
} TestSink;
typedef struct
{
  GObjectClass parent_class;
} TestSinkClass;
static void test_sink_iface_init (NdSinkIface *iface);
G_DEFINE_TYPE_WITH_CODE (TestSink, test_sink, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (ND_TYPE_SINK, test_sink_iface_init))

static void
test_sink_iface_init (NdSinkIface *iface)
{
}

static void
get_property (GObject *obj, guint id, GValue *value, GParamSpec *spec)
{
  TestSink *self = (TestSink *) obj;

  if (g_str_equal (spec->name, "display-name"))
    g_value_set_string (value, self->name);
  else if (g_str_equal (spec->name, "signal-strength"))
    g_value_set_int (value, self->use_freshness ? nd_signal_strength_get (&self->fresh_strength) : self->strength);
  else if (g_str_equal (spec->name, "state"))
    g_value_set_enum (value, self->state);
  else if (g_str_equal (spec->name, "priority"))
    g_value_set_int (value, self->priority);
  else if (g_str_equal (spec->name, "matches"))
    {
      GPtrArray *matches = g_ptr_array_new_with_free_func (g_free);
      g_ptr_array_add (matches, g_strdup (self->name));
      g_value_take_boxed (value, matches);
    }
}

static void
test_sink_finalize (GObject *object)
{
  nd_signal_strength_clear (&((TestSink *) object)->fresh_strength);
  G_OBJECT_CLASS (test_sink_parent_class)->finalize (object);
}

static void
test_sink_class_init (TestSinkClass *klass)
{
  GObjectClass *obj = G_OBJECT_CLASS (klass);
  const char *names[] = { "uuid", "display-name", "matches", "priority", "signal-strength", "state", "protocol",
                          "missing-video-codec", "missing-audio-codec", "missing-firewall-zone" };

  obj->get_property = get_property;
  obj->finalize = test_sink_finalize;
  for (guint i = 0; i < G_N_ELEMENTS (names); i++)
    g_object_class_override_property (obj, i + 1, names[i]);
}

static void
test_sink_init (TestSink *self)
{
  self->strength = -1;
  self->priority = 100;
}

static NdSink *
new_sink (const char *name, gint quality)
{
  TestSink *self = g_object_new (test_sink_get_type (), NULL);

  self->name = name;
  self->strength = quality;
  return ND_SINK (self);
}

static void
set_strength (NdSink *sink, gint quality)
{
  ((TestSink *) sink)->strength = quality;
  g_object_notify (G_OBJECT (sink), "signal-strength");
}

typedef struct
{
  GObject parent_instance;
  GPtrArray *sinks;
} TestProvider;
typedef struct
{
  GObjectClass parent_class;
} TestProviderClass;
static void test_provider_iface_init (NdProviderIface *iface);
G_DEFINE_TYPE_WITH_CODE (TestProvider, test_provider, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (ND_TYPE_PROVIDER, test_provider_iface_init))
static GList *
get_sinks (NdProvider *provider)
{
  TestProvider *self = (TestProvider *) provider;
  GList *list = NULL;

  for (guint i = 0; i < self->sinks->len; i++)
    list = g_list_append (list, g_ptr_array_index (self->sinks, i));
  return list;
}

static void
test_provider_iface_init (NdProviderIface *iface)
{
  iface->get_sinks = get_sinks;
}

static void
provider_get (GObject *o, guint id, GValue *v, GParamSpec *p)
{
  g_value_set_boolean (v, TRUE);
}

static void
provider_set (GObject *o, guint id, const GValue *v, GParamSpec *p)
{
}

static void
provider_finalize (GObject *o)
{
  g_ptr_array_unref (((TestProvider *) o)->sinks);
  G_OBJECT_CLASS (test_provider_parent_class)->finalize (o);
}

static void
test_provider_class_init (TestProviderClass *klass)
{
  GObjectClass *obj = G_OBJECT_CLASS (klass);

  obj->get_property = provider_get;
  obj->set_property = provider_set;
  obj->finalize = provider_finalize;
  g_object_class_override_property (obj, 1, "discover");
}

static void
test_provider_init (TestProvider *self)
{
  self->sinks = g_ptr_array_new_with_free_func (g_object_unref);
}

static void
add (TestProvider *p, NdSink *s)
{
  g_ptr_array_add (p->sinks, g_object_ref (s));
  g_signal_emit_by_name (p, "sink-added", s);
}

static void
assert_item (NdSinkListModel *model, guint pos, NdSink *expected)
{
  g_autoptr(NdSink) item = g_list_model_get_item (G_LIST_MODEL (model), pos);
  g_assert_true (item == expected);
}

static void
test_order_updates (void)
{
  g_autoptr(NdProvider) provider = g_object_new (test_provider_get_type (), NULL);
  TestProvider *p = (TestProvider *) provider;
  g_autoptr(NdSink) a = new_sink ("Display A", 40);
  g_autoptr(NdSink) b = new_sink ("Display B", 80);
  g_autoptr(NdSink) c = new_sink ("Display C", 80);
  g_autoptr(NdSink) u = new_sink ("Display 0", -1);
  add (p, a); /* The model must also include peers discovered before binding. */
  g_autoptr(NdSinkListModel) model = nd_sink_list_model_new (provider);
  add (p, u);
  add (p, c);
  add (p, b);
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 4);
  assert_item (model, 0, b);
  assert_item (model, 1, c);
  assert_item (model, 2, a);
  assert_item (model, 3, u);
  /* Equal strengths use the display name, including live renames. */
  ((TestSink *) c)->name = "Display 0";
  g_object_notify (G_OBJECT (c), "display-name");
  assert_item (model, 0, c);
  ((TestSink *) c)->name = "Display C";
  g_object_notify (G_OBJECT (c), "display-name");
  assert_item (model, 0, b);
  add (p, b); /* A repeated discovery must not add a second row. */
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 4);
  g_ptr_array_remove_index (p->sinks, p->sinks->len - 1);
  set_strength (a, 95);
  assert_item (model, 0, a);
  set_strength (b, 0);
  assert_item (model, 2, b);
  assert_item (model, 3, u);
  g_signal_emit_by_name (p, "sink-removed", c);
  g_ptr_array_remove (p->sinks, c);
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 3);
  set_strength (c, 100);
  assert_item (model, 0, a);                        /* Removed peer cannot reappear. */
  nd_sink_list_model_set_provider (model, NULL);
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 0);
  set_strength (a, 10);
  nd_sink_list_model_set_provider (model, provider);
  assert_item (model, 0, a);
  g_assert_null (g_list_model_get_item (G_LIST_MODEL (model), 99));
}

static void
test_item_ownership (void)
{
  g_autoptr(NdProvider) provider = g_object_new (test_provider_get_type (), NULL);
  NdSink *sink = new_sink ("Display", 55);
  gpointer weak_sink = sink;

  g_object_add_weak_pointer (G_OBJECT (sink), &weak_sink);
  add ((TestProvider *) provider, sink);
  g_autoptr(NdSinkListModel) model = nd_sink_list_model_new (provider);
  g_object_unref (sink);
  for (guint i = 0; i < 100; i++)
    {
      g_autoptr(NdSink) item = g_list_model_get_item (G_LIST_MODEL (model), 0);
      g_assert_true (item == weak_sink);
    }
  g_ptr_array_set_size (((TestProvider *) provider)->sinks, 0);
  g_assert_nonnull (weak_sink); /* The model still owns the item. */
  g_clear_object (&model);
  g_assert_null (weak_sink);
}

static void
count_notification (GObject *object, GParamSpec *pspec, guint *count)
{
  (*count)++;
}

static void
test_meta_transport_strength (void)
{
  g_autoptr(NdSink) network = new_sink ("Network transport", -1);
  g_autoptr(NdSink) radio = new_sink ("Radio transport", 50);
  g_autoptr(NdSink) other_radio = new_sink ("Second radio", 40);
  gint quality;
  guint notifications = 0;

  ((TestSink *) network)->priority = 200;
  ((TestSink *) other_radio)->priority = 300;
  g_autoptr(NdMetaSink) meta = nd_meta_sink_new (network);
  nd_meta_sink_add_sink (meta, radio);
  g_assert_true (nd_meta_sink_get_sink (meta) == network);
  g_object_get (meta, "signal-strength", &quality, NULL);
  g_assert_cmpint (quality, ==, 50);
  g_signal_connect (meta, "notify::signal-strength", G_CALLBACK (count_notification), &notifications);
  set_strength (radio, 85);
  g_assert_cmpuint (notifications, ==, 1);
  g_object_get (meta, "signal-strength", &quality, NULL);
  g_assert_cmpint (quality, ==, 85);
  nd_meta_sink_add_sink (meta, other_radio);
  g_assert_true (nd_meta_sink_get_sink (meta) == other_radio);
  set_strength (radio, 90); /* A transport switch must retain other radio subscriptions. */
  g_object_get (meta, "signal-strength", &quality, NULL);
  g_assert_cmpint (quality, ==, 90);
  g_assert_false (nd_meta_sink_remove_sink (meta, radio));
  g_object_get (meta, "signal-strength", &quality, NULL);
  g_assert_cmpint (quality, ==, 40);
  guint previous_notifications = notifications;
  set_strength (radio, 100);
  g_assert_cmpuint (notifications, ==, previous_notifications);
  g_assert_false (nd_meta_sink_remove_sink (meta, other_radio));
  g_object_get (meta, "signal-strength", &quality, NULL);
  g_assert_cmpint (quality, ==, -1);
}

static void
test_bound_rows (void)
{
  if (!have_display)
    {
      g_test_skip ("GTK display unavailable; run under Xvfb to exercise rows");
      return;
    }

  g_autoptr(NdProvider) provider = g_object_new (test_provider_get_type (), NULL);
  g_autoptr(NdSinkListModel) model = nd_sink_list_model_new (provider);
  g_autoptr(NdSink) weak = new_sink ("Display A", 25);
  g_autoptr(NdSink) strong = new_sink ("Display B", 90);
  g_autoptr(NdSink) unknown = new_sink ("Network display", -1);
  g_autoptr(GtkWidget) list = g_object_ref_sink (gtk_list_box_new ());
  GtkListBoxRow *row;

  gtk_list_box_bind_model (GTK_LIST_BOX (list), G_LIST_MODEL (model),
                           (GtkListBoxCreateWidgetFunc) nd_sink_row_new, NULL, NULL);
  add ((TestProvider *) provider, weak);
  add ((TestProvider *) provider, unknown);
  add ((TestProvider *) provider, strong);
  row = gtk_list_box_get_row_at_index (GTK_LIST_BOX (list), 0);
  g_assert_true (nd_sink_row_get_sink (ND_SINK_ROW (row)) == strong);
  set_strength (weak, 95);
  row = gtk_list_box_get_row_at_index (GTK_LIST_BOX (list), 0);
  g_assert_true (nd_sink_row_get_sink (ND_SINK_ROW (row)) == weak);
  g_assert_cmpstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (row)), ==, "Signal strength: 95%");
  set_strength (weak, 96); /* Updating the label must retain the existing row. */
  g_assert_true (gtk_list_box_get_row_at_index (GTK_LIST_BOX (list), 0) == row);
  g_assert_cmpstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (row)), ==, "Signal strength: 96%");
  row = gtk_list_box_get_row_at_index (GTK_LIST_BOX (list), 2);
  g_assert_true (nd_sink_row_get_sink (ND_SINK_ROW (row)) == unknown);
}

static void
test_meta_and_row (void)
{
  if (!have_display)
    {
      g_test_skip ("GTK display unavailable; run under Xvfb to exercise rows");
      return;
    }
  g_autoptr(NdSink) child = new_sink ("Display", 66);
  g_autoptr(NdMetaSink) meta = nd_meta_sink_new (child);
  g_autoptr(GtkWidget) row = g_object_ref_sink (nd_sink_row_new (ND_SINK (meta)));
  gint quality;
  g_object_get (meta, "signal-strength", &quality, NULL);
  g_assert_cmpint (quality, ==, 66);
  g_assert_cmpstr (adw_preferences_row_get_title (ADW_PREFERENCES_ROW (row)), ==, "Display");
  g_assert_cmpstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (row)), ==, "Signal strength: 66%");
  set_strength (child, 89);
  g_assert_cmpstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (row)), ==, "Signal strength: 89%");
  g_assert_true (nd_meta_sink_remove_sink (meta, child));
  g_object_get (meta, "signal-strength", &quality, NULL);
  g_assert_cmpint (quality, ==, -1);
  g_assert_cmpstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (row)), ==, "Signal strength unavailable");
}

static void
test_strength_freshness_boundaries (void)
{
  g_assert_cmpint (nd_signal_strength_at (75, -1, 100), ==, -1);
  g_assert_cmpint (nd_signal_strength_at (75, 101, 100), ==, -1);
  g_assert_cmpint (nd_signal_strength_at (75, 100, -1), ==, -1);
  g_assert_cmpint (nd_signal_strength_at (75, 100, 100), ==, 75);
  g_assert_cmpint (nd_signal_strength_at (75, 100, 160), ==, 75);
  g_assert_cmpint (nd_signal_strength_at (75, 100, 161), ==, -1);
  g_assert_cmpint (nd_signal_strength_at (0, 100, 160), ==, 0);
  g_assert_cmpint (nd_signal_strength_at (0, 100, 161), ==, -1);
  /* A sleep interval ages a reading, even if CLOCK_MONOTONIC barely moves. */
  g_assert_cmpint (nd_signal_strength_at (75, 100, 3700), ==, -1);
}

static void
count_strength_notify (GObject *object, GParamSpec *pspec, gpointer data)
{
  (*(guint *) data)++;
}

static void
test_strength_live_expiry (void)
{
  g_autoptr(NdProvider) provider = g_object_new (test_provider_get_type (), NULL);
  g_autoptr(NdSinkListModel) model = nd_sink_list_model_new (provider);
  g_autoptr(NdSink) measured = new_sink ("Measured", 50);
  g_autoptr(NdSink) idle = new_sink ("Idle", -1);
  g_autoptr(NdSink) casting = new_sink ("Casting", -1);
  TestSink *idle_sink = (TestSink *) idle;
  TestSink *casting_sink = (TestSink *) casting;
  gint64 now = nd_signal_strength_boottime ();
  guint idle_notifies = 0, casting_notifies = 0;
  gint strength;

  g_assert_cmpint (now, >=, 0);
  idle_sink->use_freshness = casting_sink->use_freshness = TRUE;
  casting_sink->state = ND_SINK_STATE_STREAMING;
  nd_signal_strength_init (&idle_sink->fresh_strength, G_OBJECT (idle));
  nd_signal_strength_init (&casting_sink->fresh_strength, G_OBJECT (casting));
  nd_signal_strength_update (&idle_sink->fresh_strength, 80, now);
  nd_signal_strength_update (&casting_sink->fresh_strength, 90, now);
  g_signal_connect (idle, "notify::signal-strength", G_CALLBACK (count_strength_notify), &idle_notifies);
  g_signal_connect (casting, "notify::signal-strength", G_CALLBACK (count_strength_notify), &casting_notifies);

  /* The LAN transport remains preferred while the radio supplies strength. */
  g_autoptr(NdSink) lan = new_sink ("LAN", -1);
  ((TestSink *) lan)->priority = 200;
  g_autoptr(NdMetaSink) meta = nd_meta_sink_new (idle);
  nd_meta_sink_add_sink (meta, lan);
  g_autoptr(GtkWidget) row = have_display ? g_object_ref_sink (nd_sink_row_new (ND_SINK (meta))) : NULL;
  add ((TestProvider *) provider, measured);
  add ((TestProvider *) provider, ND_SINK (meta));
  add ((TestProvider *) provider, casting);
  assert_item (model, 0, casting);
  assert_item (model, 1, ND_SINK (meta));

  /* Inject an aged sample without a property update (as after suspend). The
   * owned timers must still notify, refresh the row and reorder the model. */
  idle_sink->fresh_strength.last_seen = now - 61;
  casting_sink->fresh_strength.last_seen = now - 61;
  gint64 deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
  while ((!idle_notifies || !casting_notifies) && g_get_monotonic_time () < deadline)
    {
      while (g_main_context_iteration (NULL, FALSE))
        ;
      g_usleep (1000);
    }
  g_assert_cmpuint (idle_notifies, ==, 1);
  g_assert_cmpuint (casting_notifies, ==, 1);
  g_object_get (meta, "signal-strength", &strength, NULL);
  g_assert_cmpint (strength, ==, -1);
  g_object_get (casting, "signal-strength", &strength, NULL);
  g_assert_cmpint (strength, ==, -1);
  assert_item (model, 0, measured);
  if (row)
    g_assert_cmpstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (row)), ==, "Signal strength unavailable");

  /* LastSeen recovery at unchanged strength must restore the measured tier. */
  nd_signal_strength_update (&idle_sink->fresh_strength, 80, nd_signal_strength_boottime ());
  g_assert_cmpuint (idle_notifies, ==, 2);
  assert_item (model, 0, ND_SINK (meta));
  if (row)
    g_assert_cmpstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (row)), ==, "Signal strength: 80%");

  nd_signal_strength_update (&casting_sink->fresh_strength, 0, nd_signal_strength_boottime ());
  g_object_get (casting, "signal-strength", &strength, NULL);
  g_assert_cmpint (strength, ==, 0);
  assert_item (model, 1, measured);
  assert_item (model, 2, casting);

  g_autoptr(NdSink) disposable = new_sink ("Disposable", -1);
  TestSink *disposable_sink = (TestSink *) disposable;
  nd_signal_strength_init (&disposable_sink->fresh_strength, G_OBJECT (disposable));
  guint source = disposable_sink->fresh_strength.timer;
  g_clear_object (&disposable);
  g_assert_null (g_main_context_find_source_by_id (NULL, source));
}

static void
test_search_discovery_model (void)
{
  g_autoptr(NdProvider) provider = g_object_new (test_provider_get_type (), NULL);
  g_autoptr(NdSink) a = new_sink ("B520", 50);
  g_autoptr(NdSink) b = new_sink ("C316", 80);
  add ((TestProvider *) provider, a);
  g_autoptr(NdSinkListModel) source = nd_sink_list_model_new (provider);
  g_autoptr(NdSinkFilter) filter = nd_sink_filter_new (G_LIST_MODEL (source));
  g_autoptr(GtkFilterListModel) model = gtk_filter_list_model_new (g_object_ref (G_LIST_MODEL (source)), g_object_ref (GTK_FILTER (filter)));
  g_assert_true (nd_sink_filter_set_pattern (filter, "B", NULL));
  add ((TestProvider *) provider, b);
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 1);
  ((TestSink *) b)->name = "B430";
  g_object_notify (G_OBJECT (b), "display-name");
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 2);
  g_autoptr(NdSink) first = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_assert_true (first == b);
  set_strength (b, 20);
  g_clear_object (&first);
  first = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_assert_true (first == a);
  g_clear_object (&model);
  g_clear_object (&filter);
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (source)), ==, 2);
  assert_item (source, 0, a);
  assert_item (source, 1, b);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  gst_init (&argc, &argv);
  /* Some GTK versions cache initialization even when no display was opened. */
  have_display = gtk_init_check () && gdk_display_get_default () != NULL;
  if (have_display)
    adw_init ();
  g_test_add_func ("/signal-sort/discovery-updates-removal-ownership", test_order_updates);
  g_test_add_func ("/signal-sort/item-ownership", test_item_ownership);
  g_test_add_func ("/signal-sort/meta-transport-strength", test_meta_transport_strength);
  g_test_add_func ("/signal-sort/bound-row-order", test_bound_rows);
  g_test_add_func ("/signal-sort/meta-row-live-update", test_meta_and_row);
  g_test_add_func ("/signal-sort/freshness-boundaries", test_strength_freshness_boundaries);
  g_test_add_func ("/signal-sort/live-expiry-and-recovery", test_strength_live_expiry);
  g_test_add_func ("/signal-sort/search-discovery-model", test_search_discovery_model);
  return g_test_run ();
}
