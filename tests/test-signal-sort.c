/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 Steve Sharpe
 */

#include <adwaita.h>
#include <gst/gst.h>
#include <glib/gstdio.h>
#include "nd-sink.h"
#include "nd-provider.h"
#include "nd-meta-sink.h"
#include "nd-sink-list-model.h"
#include "nd-sink-row.h"
#include "nd-receiver-history-view.h"
#include "nd-signal-strength.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC (NdProvider, g_object_unref)

static gboolean have_display;

typedef struct
{
  GObject        parent_instance;
  const char    *name;
  gint           strength;
  gint           priority;
  const gchar   *identity;
  NdSinkProtocol protocol;
  NdSinkState    state;
  gboolean       use_freshness;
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
  else if (g_str_equal (spec->name, "name") || g_str_equal (spec->name, "p2p-mac"))
    g_value_set_string (value, self->identity);
  else if (g_str_equal (spec->name, "protocol"))
    g_value_set_enum (value, self->protocol);
  else if (g_str_equal (spec->name, "state"))
    g_value_set_enum (value, self->state);
  else if (g_str_equal (spec->name, "signal-strength"))
    g_value_set_int (value, self->use_freshness ? nd_signal_strength_get (&self->fresh_strength) : self->strength);
  else if (g_str_equal (spec->name, "priority"))
    g_value_set_int (value, self->priority);
  else if (g_str_equal (spec->name, "matches"))
    {
      GPtrArray *matches = g_ptr_array_new_with_free_func (g_free);
      g_ptr_array_add (matches, g_strdup (self->identity ? self->identity : self->name));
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
  g_object_class_install_property (obj, G_N_ELEMENTS (names) + 1,
                                   g_param_spec_string ("name", "Name", "Service instance name", NULL, G_PARAM_READABLE));
  g_object_class_install_property (obj, G_N_ELEMENTS (names) + 2,
                                   g_param_spec_string ("p2p-mac", "P2P MAC", "P2P MAC", NULL, G_PARAM_READABLE));
}

static void
test_sink_init (TestSink *self)
{
  self->strength = -1;
  self->priority = 100;
  self->protocol = ND_SINK_PROTOCOL_DUMMY_CC;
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
  GObject    parent_instance;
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
get_sinks (NdProvider * provider)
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

static NdSink *
history_sink (const gchar *name, const gchar *identity, NdSinkProtocol protocol)
{
  NdSink *sink = new_sink (name, -1);

  ((TestSink *) sink)->identity = identity;
  ((TestSink *) sink)->protocol = protocol;
  return sink;
}

static void
set_state (NdSink *sink, NdSinkState state)
{
  ((TestSink *) sink)->state = state;
  g_object_notify (G_OBJECT (sink), "state");
}

static void
test_history_persistence_and_duration (void)
{
  g_autoptr(GError) error = NULL;
  g_autofree gchar *directory = g_dir_make_tmp ("gnd-history-XXXXXX", &error);
  g_assert_no_error (error);
  g_autofree gchar *path = g_build_filename (directory, "history.ini", NULL);
  g_autoptr(NdReceiverHistory) history = nd_receiver_history_new (path, &error);
  g_assert_no_error (error);
  g_autoptr(NdSink) sink = history_sink ("Friendly name", "stable-service", ND_SINK_PROTOCOL_CC);
  nd_receiver_history_seen (history, sink);
  nd_receiver_history_seen (history, sink);
  g_autoptr(NdReceiverHistoryEntry) seen = nd_receiver_history_lookup (history, sink);
  g_assert_cmpuint (seen->sessions, ==, 1);
  g_assert_cmpuint (seen->connections, ==, 0);
  g_assert_cmpuint (seen->connected_usec, ==, 0);

  nd_receiver_history_track_stream (history, sink);
  set_state (sink, ND_SINK_STATE_WAIT_SOCKET);
  set_state (sink, ND_SINK_STATE_ERROR);
  g_autoptr(NdReceiverHistoryEntry) failed = nd_receiver_history_lookup (history, sink);
  g_assert_cmpuint (failed->connections, ==, 0);
  g_assert_cmpuint (failed->connected_usec, ==, 0);

  nd_receiver_history_track_stream (history, sink);
  set_state (sink, ND_SINK_STATE_STREAMING);
  g_usleep (20000);
  /* A redundant STREAMING notification must not count a second connection. */
  set_state (sink, ND_SINK_STATE_STREAMING);
  g_usleep (20000);
  set_state (sink, ND_SINK_STATE_DISCONNECTED);
  g_autoptr(NdReceiverHistoryEntry) connected = nd_receiver_history_lookup (history, sink);
  g_assert_cmpuint (connected->connections, ==, 1);
  g_assert_cmpuint (connected->connected_usec, >=, 40000);
  g_assert_cmpint (connected->last_connected, >, 0);
  g_usleep (20000);
  g_assert_true (nd_receiver_history_flush (history, &error));
  g_assert_no_error (error);
  g_autoptr(NdReceiverHistoryEntry) stopped = nd_receiver_history_lookup (history, sink);
  g_assert_cmpuint (stopped->connected_usec, ==, connected->connected_usec);

  GStatBuf statbuf;
  g_assert_cmpint (g_stat (path, &statbuf), ==, 0);
  g_assert_cmpint (statbuf.st_mode & 0777, ==, 0600);
  g_clear_object (&history);
  history = nd_receiver_history_new (path, &error);
  g_assert_no_error (error);
  /* New object/UUID, changed friendly name, same service identity. */
  g_autoptr(NdSink) renamed = history_sink ("Renamed display", "stable-service", ND_SINK_PROTOCOL_CC);
  nd_receiver_history_seen (history, renamed);
  g_autoptr(NdReceiverHistoryEntry) reloaded = nd_receiver_history_lookup (history, renamed);
  g_assert_cmpuint (reloaded->sessions, ==, 2);
  g_assert_cmpuint (reloaded->connections, ==, 1);
  g_assert_cmpuint (reloaded->connected_usec, ==, connected->connected_usec);
  /* A reused friendly name must not inherit another receiver's history. */
  g_autoptr(NdSink) other = history_sink ("Renamed display", "different-service", ND_SINK_PROTOCOL_CC);
  g_autoptr(NdReceiverHistoryEntry) unrelated = nd_receiver_history_lookup (history, other);
  g_assert_cmpuint (unrelated->connections, ==, 0);
  nd_receiver_history_track_stream (history, renamed);
  set_state (renamed, ND_SINK_STATE_STREAMING);
  g_usleep (10000);
  /* Closing with an active stream must checkpoint its duration too. */
  g_clear_object (&history);
  history = nd_receiver_history_new (path, &error);
  g_assert_no_error (error);
  g_autoptr(NdReceiverHistoryEntry) closed = nd_receiver_history_lookup (history, renamed);
  g_assert_cmpuint (closed->connections, ==, 2);
  g_assert_cmpuint (closed->connected_usec, >=, connected->connected_usec + 10000);
  g_clear_object (&history);
  g_unlink (path);
  g_rmdir (directory);
}

static void
seed_history (GKeyFile *database, const gchar *identity, guint64 seconds, gint64 last_connected)
{
  g_autofree gchar *id = g_strconcat ("cast:", identity, NULL);
  g_autofree gchar *key = g_compute_checksum_for_string (G_CHECKSUM_SHA256, id, -1);

  g_key_file_set_uint64 (database, key, "connected-usec", seconds * G_USEC_PER_SEC);
  g_key_file_set_uint64 (database, key, "connections", 1);
  g_key_file_set_int64 (database, key, "last-connected", last_connected);
}

static void
test_history_order_and_aliases (void)
{
  g_autoptr(GError) error = NULL;
  g_autofree gchar *directory = g_dir_make_tmp ("gnd-history-sort-XXXXXX", &error);
  g_assert_no_error (error);
  g_autofree gchar *path = g_build_filename (directory, "history.ini", NULL);
  g_autoptr(GKeyFile) database = g_key_file_new ();
  seed_history (database, "long-use", 33 * 3600, 100);
  seed_history (database, "brief-recent", 3 * 60, 10000);
  g_assert_true (g_key_file_save_to_file (database, path, &error));
  g_assert_no_error (error);
  g_autoptr(NdReceiverHistory) history = nd_receiver_history_new (path, &error);
  g_assert_no_error (error);
  g_autoptr(NdProvider) provider = g_object_new (test_provider_get_type (), NULL);
  g_autoptr(NdSinkListModel) model = nd_sink_list_model_new_with_history (provider, history);
  g_autoptr(NdSink) long_use = history_sink ("Z older", "long-use", ND_SINK_PROTOCOL_CC);
  g_autoptr(NdSink) brief = history_sink ("A recent", "brief-recent", ND_SINK_PROTOCOL_CC);
  g_autoptr(NdSink) unseen = history_sink ("Z unseen", "new-service", ND_SINK_PROTOCOL_CC);
  g_autoptr(NdSink) measured = new_sink ("Measured zero", 0);
  add ((TestProvider *) provider, brief);
  add ((TestProvider *) provider, unseen);
  add ((TestProvider *) provider, measured);
  add ((TestProvider *) provider, long_use);
  assert_item (model, 0, measured);
  assert_item (model, 1, long_use);
  assert_item (model, 2, brief);
  assert_item (model, 3, unseen);

  if (have_display)
    {
      g_autoptr(GtkWidget) row = g_object_ref_sink (nd_sink_row_new_with_history (long_use, history));
      g_assert_nonnull (strstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (row)), "33 h 0 min"));
      g_assert_nonnull (strstr (gtk_widget_get_tooltip_text (row), "Successful connections: 1"));
      GtkWidget *view = nd_receiver_history_view_new (history, NULL);
      GtkWidget *toolbar = adw_window_get_content (ADW_WINDOW (view));
      GtkWidget *scroll = adw_toolbar_view_get_content (ADW_TOOLBAR_VIEW (toolbar));
      GtkWidget *content = gtk_scrolled_window_get_child (GTK_SCROLLED_WINDOW (scroll));
      if (GTK_IS_VIEWPORT (content))
        content = gtk_viewport_get_child (GTK_VIEWPORT (content));
      GtkListBox *list = GTK_LIST_BOX (content);
      GtkListBoxRow *first = gtk_list_box_get_row_at_index (list, 0);
      g_assert_cmpstr (adw_preferences_row_get_title (ADW_PREFERENCES_ROW (first)), ==, "Z older");
      /* Removing a receiver from live discovery must not remove its history. */
      g_assert_nonnull (gtk_list_box_get_row_at_index (list, 2));
      g_assert_null (gtk_list_box_get_row_at_index (list, 3));
      const gchar *image_path = g_getenv ("GND_HISTORY_TEST_IMAGE");
      if (image_path)
        {
          gtk_window_present (GTK_WINDOW (view));
          gint64 deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
          while (g_get_monotonic_time () < deadline)
            {
              while (g_main_context_iteration (NULL, FALSE))
                ;
              g_usleep (1000);
            }
          g_autoptr(GdkPaintable) paintable = gtk_widget_paintable_new (view);
          GtkSnapshot *snapshot = gtk_snapshot_new ();
          gint width = gtk_widget_get_width (view);
          gint height = gtk_widget_get_height (view);
          gdk_paintable_snapshot (paintable, GDK_SNAPSHOT (snapshot), width, height);
          g_autoptr(GskRenderNode) node = gtk_snapshot_free_to_node (snapshot);
          g_assert_nonnull (node);
          GskRenderer *renderer = gtk_native_get_renderer (GTK_NATIVE (view));
          graphene_rect_t bounds = GRAPHENE_RECT_INIT (0, 0, width, height);
          g_autoptr(GdkTexture) texture = gsk_renderer_render_texture (renderer, node, &bounds);
          g_assert_true (gdk_texture_save_to_png (texture, image_path));
        }
      gtk_window_destroy (GTK_WINDOW (view));
    }

  /* A P2P and MICE child sharing a MAC must not double-count history. */
  g_autoptr(NdSink) p2p = history_sink ("P2P", "AA:BB:CC:DD:EE:FF", ND_SINK_PROTOCOL_WFD_P2P);
  g_autoptr(NdSink) mice = history_sink ("MICE", "aa:bb:cc:dd:ee:ff", ND_SINK_PROTOCOL_WFD_MICE);
  g_autoptr(NdMetaSink) meta = nd_meta_sink_new (p2p);
  nd_meta_sink_add_sink (meta, mice);
  nd_receiver_history_seen (history, ND_SINK (meta));
  nd_receiver_history_track_stream (history, p2p);
  set_state (p2p, ND_SINK_STATE_STREAMING);
  g_usleep (10000);
  set_state (p2p, ND_SINK_STATE_DISCONNECTED);
  g_autoptr(NdReceiverHistoryEntry) p2p_entry = nd_receiver_history_lookup (history, p2p);
  g_autoptr(NdReceiverHistoryEntry) meta_entry = nd_receiver_history_lookup (history, ND_SINK (meta));
  g_assert_cmpuint (meta_entry->sessions, ==, 1);
  g_assert_cmpuint (meta_entry->connections, ==, 1);
  g_assert_cmpuint (meta_entry->connected_usec, ==, p2p_entry->connected_usec);
  /* Learn the Cast endpoint only when live discovery groups it with this
   * receiver. Its history must survive loss of the direct radio discovery. */
  g_autoptr(NdSink) cast = history_sink ("Cast name", "same-receiver-cast", ND_SINK_PROTOCOL_CC);
  nd_meta_sink_add_sink (meta, cast);
  nd_receiver_history_seen (history, ND_SINK (meta));
  nd_meta_sink_remove_sink (meta, p2p);
  nd_meta_sink_remove_sink (meta, mice);
  g_autoptr(NdReceiverHistoryEntry) cast_entry = nd_receiver_history_lookup (history, cast);
  g_assert_cmpuint (cast_entry->connections, ==, 1);
  g_assert_cmpuint (cast_entry->connected_usec, ==, p2p_entry->connected_usec);
  g_assert_true (nd_receiver_history_flush (history, &error));
  g_assert_no_error (error);
  g_autoptr(NdReceiverHistory) reloaded = nd_receiver_history_new (path, &error);
  g_assert_no_error (error);
  g_autoptr(NdReceiverHistoryEntry) alias_entry = nd_receiver_history_lookup (reloaded, cast);
  g_assert_cmpuint (alias_entry->connected_usec, ==, p2p_entry->connected_usec);
  g_autoptr(GPtrArray) entries = nd_receiver_history_dup_entries (reloaded);
  /* Long-use, brief, unseen, and one merged physical receiver. */
  g_assert_cmpuint (entries->len, ==, 4);
  /* A live transition into measured discovery moves a receiver into the radio group. */
  set_strength (brief, 85);
  assert_item (model, 0, brief);
  assert_item (model, 1, measured);
  assert_item (model, 2, long_use);
  g_autoptr(NdSink) unused = history_sink ("A unused", "unused-service", ND_SINK_PROTOCOL_CC);
  add ((TestProvider *) provider, unused);
  assert_item (model, 3, unused);
  assert_item (model, 4, unseen);
  g_autoptr(GtkWidget) live_row = have_display ?
                                  g_object_ref_sink (nd_sink_row_new_with_history (unseen, history)) : NULL;
  nd_receiver_history_track_stream (history, unseen);
  set_state (unseen, ND_SINK_STATE_STREAMING);
  g_usleep (10000);
  set_state (unseen, ND_SINK_STATE_DISCONNECTED);
  assert_item (model, 3, unseen);
  assert_item (model, 4, unused);
  if (live_row)
    {
      g_assert_nonnull (strstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (live_row)), "streaming total"));
      g_assert_nonnull (strstr (gtk_widget_get_tooltip_text (live_row), "Successful connections: 1"));
    }
  g_clear_object (&model);
  g_clear_object (&reloaded);
  g_clear_object (&history);
  g_unlink (path);
  g_rmdir (directory);
}

static void
test_history_late_alias_session (void)
{
  g_autoptr(GError) error = NULL;
  g_autofree gchar *directory = g_dir_make_tmp ("gnd-history-late-alias-XXXXXX", &error);
  g_assert_no_error (error);
  g_autofree gchar *path = g_build_filename (directory, "history.ini", NULL);
  g_autoptr(NdSink) cast = history_sink ("Known display", "known-cast", ND_SINK_PROTOCOL_CC);
  g_autoptr(NdSink) mice = history_sink ("New transport", "AA:BB:CC:DD:EE:FF", ND_SINK_PROTOCOL_WFD_MICE);
  g_autoptr(NdReceiverHistory) history = nd_receiver_history_new (path, &error);
  g_assert_no_error (error);
  nd_receiver_history_seen (history, cast);
  g_clear_object (&history);

  history = nd_receiver_history_new (path, &error);
  g_assert_no_error (error);
  /* The fresh transport arrives before discovery can associate it with the
   * endpoint saved by the previous application run. */
  nd_receiver_history_seen (history, mice);
  g_autoptr(NdMetaSink) meta = nd_meta_sink_new (mice);
  nd_meta_sink_add_sink (meta, cast);
  nd_receiver_history_seen (history, ND_SINK (meta));
  nd_receiver_history_seen (history, ND_SINK (meta));
  g_autoptr(NdReceiverHistoryEntry) merged = nd_receiver_history_lookup (history, cast);
  g_assert_cmpuint (merged->sessions, ==, 2);
  if (have_display)
    {
      g_autoptr(GtkWidget) row = g_object_ref_sink (nd_sink_row_new_with_history (ND_SINK (meta), history));
      g_assert_nonnull (strstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (row)), "Seen before"));
    }

  /* Adding another independently seen endpoint in this run must not count
   * this session again. */
  g_autoptr(NdSink) p2p = history_sink ("Another transport", "11:22:33:44:55:66", ND_SINK_PROTOCOL_WFD_P2P);
  nd_receiver_history_seen (history, p2p);
  nd_meta_sink_add_sink (meta, p2p);
  nd_receiver_history_seen (history, ND_SINK (meta));
  g_autoptr(NdReceiverHistoryEntry) extended = nd_receiver_history_lookup (history, mice);
  g_assert_cmpuint (extended->sessions, ==, 2);
  g_clear_object (&history);

  history = nd_receiver_history_new (path, &error);
  g_assert_no_error (error);
  nd_receiver_history_seen (history, p2p);
  g_autoptr(NdReceiverHistoryEntry) reloaded = nd_receiver_history_lookup (history, cast);
  g_assert_cmpuint (reloaded->sessions, ==, 3);
  g_clear_object (&history);
  g_unlink (path);
  g_rmdir (directory);
}

static void
test_history_invalid_file (void)
{
  g_autoptr(GError) error = NULL;
  g_autofree gchar *directory = g_dir_make_tmp ("gnd-history-invalid-XXXXXX", &error);
  g_assert_no_error (error);
  g_autofree gchar *path = g_build_filename (directory, "history.ini", NULL);
  const gchar *invalid = "this is not a key file";
  g_assert_true (g_file_set_contents (path, invalid, -1, &error));
  g_assert_no_error (error);
  g_autoptr(NdReceiverHistory) history = nd_receiver_history_new (path, &error);
  g_assert_null (history);
  g_assert_nonnull (error);
  g_autofree gchar *contents = NULL;
  g_assert_true (g_file_get_contents (path, &contents, NULL, NULL));
  g_assert_cmpstr (contents, ==, invalid);
  g_unlink (path);
  g_rmdir (directory);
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
  g_test_add_func ("/receiver-history/persistence-and-duration", test_history_persistence_and_duration);
  g_test_add_func ("/receiver-history/cumulative-order-and-aliases", test_history_order_and_aliases);
  g_test_add_func ("/receiver-history/late-alias-session", test_history_late_alias_session);
  g_test_add_func ("/receiver-history/invalid-file-preserved", test_history_invalid_file);
  g_test_add_func ("/signal-sort/freshness-boundaries", test_strength_freshness_boundaries);
  g_test_add_func ("/signal-sort/live-expiry-and-recovery", test_strength_live_expiry);
  return g_test_run ();
}
