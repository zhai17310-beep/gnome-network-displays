/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 Steve Sharpe
 */

#pragma once

#include "nd-sink.h"

G_BEGIN_DECLS

#define ND_TYPE_RECEIVER_HISTORY (nd_receiver_history_get_type ())
G_DECLARE_FINAL_TYPE (NdReceiverHistory, nd_receiver_history, ND, RECEIVER_HISTORY, GObject)

typedef struct
{
  gchar  *name;
  gint64  first_seen;
  gint64  last_seen;
  gint64  last_connected;
  guint64 sessions;
  guint64 connections;
  guint64 connected_usec;
} NdReceiverHistoryEntry;

void nd_receiver_history_entry_free (NdReceiverHistoryEntry *entry);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (NdReceiverHistoryEntry, nd_receiver_history_entry_free)

NdReceiverHistory *nd_receiver_history_new (const gchar * filename, GError * *error);
void nd_receiver_history_seen (NdReceiverHistory *self,
                               NdSink            *sink);
void nd_receiver_history_track_stream (NdReceiverHistory *self,
                                       NdSink            *sink);
NdReceiverHistoryEntry *nd_receiver_history_lookup (NdReceiverHistory *self,
                                                    NdSink            *sink);
GPtrArray *nd_receiver_history_dup_entries (NdReceiverHistory *self);
gboolean nd_receiver_history_flush (NdReceiverHistory *self,
                                    GError           **error);
gchar *nd_receiver_history_format_duration (guint64 usec);
gchar *nd_receiver_history_format_details (const NdReceiverHistoryEntry *entry);

G_END_DECLS
