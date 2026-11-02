/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 Steve Sharpe
 */

#include "gnome-network-displays-config.h"
#include "nd-receiver-history.h"
#include "nd-meta-sink.h"
#include <glib/gi18n.h>
#include <glib/gstdio.h>

struct _NdReceiverHistory
{
  GObject     parent_instance;
  gchar      *filename;
  GKeyFile   *database;
  GHashTable *seen;
  NdSink     *stream;
  gchar      *stream_key;
  gboolean    stream_recorded;
  gboolean    streaming;
  gint64      accounted_at;
  guint       timer;
  gboolean    dirty;
};

G_DEFINE_TYPE (NdReceiverHistory, nd_receiver_history, G_TYPE_OBJECT)

enum { CHANGED, N_SIGNALS };
static guint signals[N_SIGNALS];
static NdReceiverHistoryEntry *read_entry (NdReceiverHistory *self,
                                           const gchar       *key);

static gchar *
canonical_key (NdReceiverHistory *self, const gchar *key)
{
  gchar *canonical = g_key_file_get_string (self->database, key, "alias-of", NULL);

  return canonical ? canonical : g_strdup (key);
}

/* UUIDs and NetworkManager object paths are allocated afresh on discovery.
 * Never persist them, an IP address, or a friendly display name as identity.
 * Cast uses its service instance name; Miracast uses its P2P MAC when available.
 * Service names are scoped by protocol and remain best-effort identifiers.
 */
static gchar *
sink_key (NdSink *sink)
{
  NdSinkProtocol protocol;
  g_autofree gchar *identity = NULL;
  const gchar *prefix;

  if (ND_IS_META_SINK (sink))
    {
      NdSink *child = nd_meta_sink_get_sink (ND_META_SINK (sink));
      return child ? sink_key (child) : NULL;
    }

  g_object_get (sink, "protocol", &protocol, NULL);
  switch (protocol)
    {
    case ND_SINK_PROTOCOL_CC:
      g_object_get (sink, "name", &identity, NULL);
      prefix = "cast:";
      break;

    case ND_SINK_PROTOCOL_WFD_MICE:
      g_object_get (sink, "p2p-mac", &identity, NULL);
      if (identity && *identity)
        {
          gchar *upper = g_ascii_strup (identity, -1);
          g_free (identity);
          identity = upper;
          prefix = "wfd:";
        }
      else
        {
          g_clear_pointer (&identity, g_free);
          g_object_get (sink, "name", &identity, NULL);
          prefix = "mice:";
        }
      break;

    case ND_SINK_PROTOCOL_WFD_P2P:
      {
        g_autoptr(GPtrArray) matches = NULL;
        g_object_get (sink, "matches", &matches, NULL);
        if (matches && matches->len)
          identity = g_ascii_strup (g_ptr_array_index (matches, 0), -1);
        prefix = "wfd:";
        break;
      }

    default:
      return NULL;
    }

  if (!identity || !*identity)
    return NULL;

  g_autofree gchar *key = g_strconcat (prefix, identity, NULL);
  return g_compute_checksum_for_string (G_CHECKSUM_SHA256, key, -1);
}

/* A meta receiver may expose several protocols. Deduplicate shared P2P MACs
 * and sum time from each endpoint exactly once, including non-preferred ones.
 */
static void
collect_keys (NdSink *sink, GHashTable *keys)
{
  if (ND_IS_META_SINK (sink))
    {
      g_autoptr(GPtrArray) children = NULL;
      g_object_get (sink, "sinks", &children, NULL);
      for (guint i = 0; i < children->len; i++)
        collect_keys (g_ptr_array_index (children, i), keys);
    }
  else
    {
      gchar *key = sink_key (sink);
      if (key)
        g_hash_table_add (keys, key);
    }
}

static void
seen_key (NdReceiverHistory *self, const gchar *key, const gchar *name)
{
  gint64 now = g_get_real_time () / G_USEC_PER_SEC;

  if (g_key_file_get_int64 (self->database, key, "first-seen", NULL) <= 0)
    g_key_file_set_int64 (self->database, key, "first-seen", now);
  g_key_file_set_string (self->database, key, "name", name ? name : "");
  g_key_file_set_int64 (self->database, key, "last-seen", now);
  if (g_hash_table_add (self->seen, g_strdup (key)))
    {
      guint64 sessions = g_key_file_get_uint64 (self->database, key, "sessions", NULL);
      g_key_file_set_uint64 (self->database, key, "sessions", sessions + 1);
    }
  self->dirty = TRUE;
}

/* Learn equivalence only when the provider has grouped endpoints into the same
 * receiver. Never join two records merely because their friendly names match.
 * Keep aliases after one transport disappears so its accumulated time remains
 * available through the receiver's other, previously observed transports.
 */
static void
merge_keys (NdReceiverHistory *self, GHashTable *keys)
{
  g_autoptr(GHashTable) roots = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autofree gchar *root = NULL;
  GHashTableIter iter;
  gpointer key;
  gboolean seen_this_session = FALSE;
  NdReceiverHistoryEntry total = { 0 };

  g_hash_table_iter_init (&iter, keys);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    {
      gchar *canonical = canonical_key (self, key);
      if (g_key_file_has_group (self->database, canonical) &&
          (!root || g_strcmp0 (canonical, root) < 0))
        {
          g_free (root);
          root = g_strdup (canonical);
        }
      g_hash_table_add (roots, canonical);
    }
  if (!g_hash_table_size (roots))
    return;
  if (!root)
    {
      g_hash_table_iter_init (&iter, roots);
      g_hash_table_iter_next (&iter, &key, NULL);
      root = g_strdup (key);
    }
  if (g_hash_table_size (roots) == 1)
    {
      g_hash_table_remove_all (keys);
      g_hash_table_add (keys, g_steal_pointer (&root));
      return;
    }

  g_hash_table_iter_init (&iter, roots);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    {
      g_autoptr(NdReceiverHistoryEntry) entry = read_entry (self, key);
      gboolean seen = g_hash_table_contains (self->seen, key);
      seen_this_session |= seen;
      if (!entry)
        continue;
      if (!total.first_seen || (entry->first_seen && entry->first_seen < total.first_seen))
        total.first_seen = entry->first_seen;
      total.last_seen = MAX (total.last_seen, entry->last_seen);
      total.last_connected = MAX (total.last_connected, entry->last_connected);
      /* Previous session overlap is unknown. Keep its maximum, then count
       * this session once, even if a fresh endpoint was seen before joining
       * an endpoint whose history comes from an earlier application run. */
      total.sessions = MAX (total.sessions, entry->sessions - (seen && entry->sessions > 0));
      total.connections += entry->connections;
      total.connected_usec += entry->connected_usec;
    }
  total.sessions += seen_this_session;

  /* Flatten old aliases before replacing their records. */
  g_auto(GStrv) groups = g_key_file_get_groups (self->database, NULL);
  for (guint i = 0; groups[i]; i++)
    {
      g_autofree gchar *canonical = canonical_key (self, groups[i]);
      if (!g_str_equal (groups[i], root) && g_hash_table_contains (roots, canonical))
        {
          g_key_file_remove_group (self->database, groups[i], NULL);
          g_key_file_set_string (self->database, groups[i], "alias-of", root);
        }
    }
  g_hash_table_iter_init (&iter, roots);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    if (!g_str_equal (key, root))
      g_key_file_set_string (self->database, key, "alias-of", root);

  g_key_file_set_int64 (self->database, root, "first-seen", total.first_seen ? total.first_seen : g_get_real_time () / G_USEC_PER_SEC);
  g_key_file_set_int64 (self->database, root, "last-seen", total.last_seen);
  g_key_file_set_int64 (self->database, root, "last-connected", total.last_connected);
  g_key_file_set_uint64 (self->database, root, "sessions", total.sessions);
  g_key_file_set_uint64 (self->database, root, "connections", total.connections);
  g_key_file_set_uint64 (self->database, root, "connected-usec", total.connected_usec);
  if (seen_this_session)
    g_hash_table_add (self->seen, g_strdup (root));
  g_hash_table_remove_all (keys);
  g_hash_table_add (keys, g_steal_pointer (&root));
  self->dirty = TRUE;
}

void
nd_receiver_history_seen (NdReceiverHistory *self, NdSink *sink)
{
  g_autoptr(GHashTable) keys = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autofree gchar *name = NULL;
  GHashTableIter iter;
  gpointer key;

  g_object_get (sink, "display-name", &name, NULL);
  collect_keys (sink, keys);
  merge_keys (self, keys);
  g_hash_table_iter_init (&iter, keys);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    seen_key (self, key, name);
}

/* Monotonic time excludes wall-clock adjustments and, on Linux, suspend time.
 * Checkpoint every five seconds so abrupt termination loses at most one tick.
 */
static void
account_stream_time (NdReceiverHistory *self)
{
  gint64 now = g_get_monotonic_time ();

  if (self->streaming && self->stream_key)
    {
      g_autofree gchar *key = canonical_key (self, self->stream_key);
      guint64 total = g_key_file_get_uint64 (self->database, key, "connected-usec", NULL);
      g_key_file_set_uint64 (self->database, key, "connected-usec",
                             total + MAX (now - self->accounted_at, 0));
      self->dirty = TRUE;
    }
  self->accounted_at = now;
}

static void
stream_state_changed (NdReceiverHistory *self)
{
  NdSinkState state;

  account_stream_time (self);
  g_object_get (self->stream, "state", &state, NULL);
  self->streaming = state == ND_SINK_STATE_STREAMING;
  if (self->streaming && self->stream_key && !self->stream_recorded)
    {
      g_autofree gchar *name = NULL;
      g_autofree gchar *key = canonical_key (self, self->stream_key);
      guint64 count;
      g_object_get (self->stream, "display-name", &name, NULL);
      seen_key (self, key, name);
      count = g_key_file_get_uint64 (self->database, key, "connections", NULL);
      g_key_file_set_uint64 (self->database, key, "connections", count + 1);
      g_key_file_set_int64 (self->database, key, "last-connected", g_get_real_time () / G_USEC_PER_SEC);
      self->stream_recorded = TRUE;
    }
  g_signal_emit (self, signals[CHANGED], 0);
}

void
nd_receiver_history_track_stream (NdReceiverHistory *self, NdSink *sink)
{
  account_stream_time (self);
  if (self->stream)
    g_signal_handlers_disconnect_by_data (self->stream, self);
  g_set_object (&self->stream, sink);
  g_clear_pointer (&self->stream_key, g_free);
  self->stream_recorded = FALSE;
  self->streaming = FALSE;
  if (sink)
    {
      self->stream_key = sink_key (sink);
      g_signal_connect_object (sink, "notify::state", (GCallback) stream_state_changed,
                               self, G_CONNECT_SWAPPED);
      stream_state_changed (self);
    }
}

static NdReceiverHistoryEntry *
read_entry (NdReceiverHistory *self, const gchar *key)
{
  if (!g_key_file_has_group (self->database, key))
    return NULL;
  NdReceiverHistoryEntry *entry = g_new0 (NdReceiverHistoryEntry, 1);
  entry->name = g_key_file_get_string (self->database, key, "name", NULL);
  entry->first_seen = g_key_file_get_int64 (self->database, key, "first-seen", NULL);
  entry->last_seen = g_key_file_get_int64 (self->database, key, "last-seen", NULL);
  entry->last_connected = g_key_file_get_int64 (self->database, key, "last-connected", NULL);
  entry->sessions = g_key_file_get_uint64 (self->database, key, "sessions", NULL);
  entry->connections = g_key_file_get_uint64 (self->database, key, "connections", NULL);
  entry->connected_usec = g_key_file_get_uint64 (self->database, key, "connected-usec", NULL);
  return entry;
}

void
nd_receiver_history_entry_free (NdReceiverHistoryEntry *entry)
{
  if (!entry)
    return;
  g_free (entry->name);
  g_free (entry);
}

NdReceiverHistoryEntry *
nd_receiver_history_lookup (NdReceiverHistory *self, NdSink *sink)
{
  g_autoptr(GHashTable) keys = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr(GHashTable) roots = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  GHashTableIter iter;
  gpointer key;
  NdReceiverHistoryEntry *result = g_new0 (NdReceiverHistoryEntry, 1);

  collect_keys (sink, keys);
  g_hash_table_iter_init (&iter, keys);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    g_hash_table_add (roots, canonical_key (self, key));
  g_hash_table_iter_init (&iter, roots);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    {
      g_autoptr(NdReceiverHistoryEntry) entry = read_entry (self, key);
      if (!entry)
        continue;
      if (!result->first_seen || entry->first_seen < result->first_seen)
        result->first_seen = entry->first_seen;
      result->last_seen = MAX (result->last_seen, entry->last_seen);
      result->last_connected = MAX (result->last_connected, entry->last_connected);
      result->sessions = MAX (result->sessions, entry->sessions);
      result->connections += entry->connections;
      result->connected_usec += entry->connected_usec;
    }
  return result;
}

GPtrArray *
nd_receiver_history_dup_entries (NdReceiverHistory *self)
{
  g_auto(GStrv) groups = g_key_file_get_groups (self->database, NULL);
  GPtrArray *entries = g_ptr_array_new_with_free_func ((GDestroyNotify) nd_receiver_history_entry_free);
  for (guint i = 0; groups[i]; i++)
    if (!g_key_file_has_key (self->database, groups[i], "alias-of", NULL))
      g_ptr_array_add (entries, read_entry (self, groups[i]));
  return entries;
}

gboolean
nd_receiver_history_flush (NdReceiverHistory *self, GError **error)
{
  account_stream_time (self);
  if (!self->dirty)
    return TRUE;
  g_autofree gchar *directory = g_path_get_dirname (self->filename);
  g_autofree gchar *data = NULL;
  g_autoptr(GFile) file = g_file_new_for_path (self->filename);
  gsize length;

  if (g_mkdir_with_parents (directory, 0700) != 0)
    {
      g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (errno),
                   "Cannot create receiver history directory: %s", g_strerror (errno));
      return FALSE;
    }
  data = g_key_file_to_data (self->database, &length, error);
  if (!data || !g_file_replace_contents (file, data, length, NULL, FALSE,
                                         G_FILE_CREATE_PRIVATE | G_FILE_CREATE_REPLACE_DESTINATION,
                                         NULL, NULL, error))
    return FALSE;
  self->dirty = FALSE;
  return TRUE;
}

static gboolean
checkpoint (gpointer data)
{
  NdReceiverHistory *self = data;

  g_autoptr(GError) error = NULL;
  gboolean changed = self->dirty || self->streaming;
  if (!nd_receiver_history_flush (self, &error))
    g_warning ("Could not save receiver history: %s", error->message);
  if (changed)
    g_signal_emit (self, signals[CHANGED], 0);
  return G_SOURCE_CONTINUE;
}

static void
nd_receiver_history_finalize (GObject *object)
{
  NdReceiverHistory *self = ND_RECEIVER_HISTORY (object);

  g_autoptr(GError) error = NULL;
  if (self->timer)
    g_source_remove (self->timer);
  if (!nd_receiver_history_flush (self, &error))
    g_warning ("Could not save receiver history: %s", error->message);
  if (self->stream)
    g_signal_handlers_disconnect_by_data (self->stream, self);
  g_clear_object (&self->stream);
  g_free (self->stream_key);
  g_free (self->filename);
  g_key_file_unref (self->database);
  g_hash_table_unref (self->seen);
  G_OBJECT_CLASS (nd_receiver_history_parent_class)->finalize (object);
}

static void
nd_receiver_history_class_init (NdReceiverHistoryClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = nd_receiver_history_finalize;
  signals[CHANGED] = g_signal_new ("changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                                   0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
nd_receiver_history_init (NdReceiverHistory *self)
{
  self->database = g_key_file_new ();
  self->seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
}

NdReceiverHistory *
nd_receiver_history_new (const gchar *filename, GError **error)
{
  g_autoptr(NdReceiverHistory) self = g_object_new (ND_TYPE_RECEIVER_HISTORY, NULL);
  g_autoptr(GError) load_error = NULL;
  self->filename = filename ? g_strdup (filename) :
                   g_build_filename (g_get_user_data_dir (), "gnome-network-displays", "receiver-history.ini", NULL);
  if (!g_key_file_load_from_file (self->database, self->filename, G_KEY_FILE_NONE, &load_error) &&
      !g_error_matches (load_error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
    {
      g_propagate_error (error, g_steal_pointer (&load_error));
      return NULL;
    }
  self->timer = g_timeout_add_seconds (5, checkpoint, self);
  return g_steal_pointer (&self);
}

gchar *
nd_receiver_history_format_duration (guint64 usec)
{
  guint64 seconds = usec / G_USEC_PER_SEC;

  if (seconds >= 3600)
    return g_strdup_printf (_("%llu h %llu min"), (unsigned long long) (seconds / 3600),
                            (unsigned long long) (seconds / 60 % 60));
  return g_strdup_printf (_("%llu min %llu sec"), (unsigned long long) (seconds / 60),
                          (unsigned long long) (seconds % 60));
}

static gchar *
format_time (gint64 seconds)
{
  g_autoptr(GDateTime) time = g_date_time_new_from_unix_local (seconds);
  return time ? g_date_time_format (time, "%c") : g_strdup (_("Unknown"));
}

gchar *
nd_receiver_history_format_details (const NdReceiverHistoryEntry *entry)
{
  g_autofree gchar *first = format_time (entry->first_seen);
  g_autofree gchar *last = format_time (entry->last_seen);
  g_autofree gchar *connected = entry->last_connected ? format_time (entry->last_connected) : g_strdup (_("Never"));
  g_autofree gchar *duration = nd_receiver_history_format_duration (entry->connected_usec);

  return g_strdup_printf (_("First seen: %s\nLast seen: %s\nLast connected: %s\nTotal streaming time: %s\nSuccessful connections: %llu"),
                          first, last, connected, duration, (unsigned long long) entry->connections);
}
