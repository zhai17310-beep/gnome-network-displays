/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 Steve Sharpe
 */

#include "gnome-network-displays-config.h"
#include "nd-receiver-history-view.h"
#include <glib/gi18n.h>

static gint
compare_history_entries (gconstpointer a, gconstpointer b)
{
  const NdReceiverHistoryEntry *left = *(NdReceiverHistoryEntry * const *) a;
  const NdReceiverHistoryEntry *right = *(NdReceiverHistoryEntry * const *) b;

  if (left->connected_usec != right->connected_usec)
    return left->connected_usec > right->connected_usec ? -1 : 1;
  if (left->last_seen != right->last_seen)
    return left->last_seen > right->last_seen ? -1 : 1;
  return g_utf8_collate (left->name ? left->name : "", right->name ? right->name : "");
}

static void
refresh_history_list (GtkListBox *list, NdReceiverHistory *history)
{
  g_autoptr(GPtrArray) entries = nd_receiver_history_dup_entries (history);
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (GTK_WIDGET (list))))
    gtk_list_box_remove (list, child);
  g_ptr_array_sort (entries, compare_history_entries);
  for (guint i = 0; i < entries->len; i++)
    {
      NdReceiverHistoryEntry *entry = g_ptr_array_index (entries, i);
      GtkWidget *row = adw_action_row_new ();
      g_autofree gchar *details = nd_receiver_history_format_details (entry);
      adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), entry->name ? entry->name : _("Unknown display"));
      adw_action_row_set_subtitle (ADW_ACTION_ROW (row), details);
      gtk_list_box_append (GTK_LIST_BOX (list), row);
    }
}

GtkWidget *
nd_receiver_history_view_new (NdReceiverHistory *history, GtkWindow *parent)
{
  GtkWidget *window = adw_window_new ();
  GtkWidget *toolbar = adw_toolbar_view_new ();
  GtkWidget *header = adw_header_bar_new ();
  GtkWidget *scroll = gtk_scrolled_window_new ();
  GtkWidget *list = gtk_list_box_new ();

  gtk_window_set_title (GTK_WINDOW (window), _("Display History"));
  gtk_window_set_default_size (GTK_WINDOW (window), 540, 480);
  gtk_window_set_transient_for (GTK_WINDOW (window), parent);
  gtk_window_set_destroy_with_parent (GTK_WINDOW (window), TRUE);
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (list), GTK_SELECTION_NONE);
  gtk_widget_add_css_class (list, "boxed-list");
  gtk_widget_set_margin_start (list, 12);
  gtk_widget_set_margin_end (list, 12);
  gtk_widget_set_margin_top (list, 12);
  gtk_widget_set_margin_bottom (list, 12);
  refresh_history_list (GTK_LIST_BOX (list), history);
  g_signal_connect_object (history, "changed", (GCallback) refresh_history_list,
                           list, G_CONNECT_SWAPPED);
  g_object_set_data_full (G_OBJECT (window), "receiver-history", g_object_ref (history), g_object_unref);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), list);
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), header);
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), scroll);
  adw_window_set_content (ADW_WINDOW (window), toolbar);
  return window;
}
