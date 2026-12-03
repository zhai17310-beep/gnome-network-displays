/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Actual Cast framing and controller LAUNCH_ERROR dispatch. Only the pollable
 * read is synthetic; no socket, receiver, TLS policy or GUI is touched. */
#include "cc/cc-ctrl.h"
#include <string.h>
void cc_ctrl_handle_received_msg (gpointer                    userdata,
                                  Cast__Channel__CastMessage *message);
static GByteArray *wire;
static gsize offset, visible = G_MAXSIZE;
static gboolean eof, read_error;
static gssize
read_fixture (GPollableInputStream *stream, void *buffer, gsize size, GCancellable *cancel, GError **error)
{
  gsize available = MIN (wire->len, visible) - offset;

  if (available)
    {
      gsize count = MIN (size, MIN (available, 7)); /* Headers/bodies split over reads. */
      memcpy (buffer, wire->data + offset, count);
      offset += count;
      return count;
    }
  if (eof)
    return 0;
  g_set_error_literal (error, G_IO_ERROR,
                       read_error ? G_IO_ERROR_CONNECTION_CLOSED : G_IO_ERROR_WOULD_BLOCK,
                       "fixture drained");
  return -1;
}
#define g_pollable_input_stream_read_nonblocking read_fixture
#include "../src/cc/cc-comm.c"
#undef g_pollable_input_stream_read_nonblocking

typedef struct { CcCtrl    ctrl;
                 guint     received, ended, transport_errors;
                 gboolean  replace;
                 GSource  *replacement_source;
                 GObject  *drop_owner;
                 gpointer *weak_owner;
} Fixture;
static gboolean owner_alive_in_callback;
typedef struct { GObject parent;
                 Fixture fixture;
} FixtureOwner;
typedef GObjectClass FixtureOwnerClass;
G_DEFINE_TYPE (FixtureOwner, fixture_owner, G_TYPE_OBJECT)
static void
fixture_owner_class_init (FixtureOwnerClass *klass)
{
}
static void
fixture_owner_init (FixtureOwner *owner)
{
}
static void
received (gpointer data, Cast__Channel__CastMessage *message)
{
  Fixture *fixture = data;

  fixture->received++;
  cc_ctrl_handle_received_msg (&fixture->ctrl, message);
}
static void
transport_error (gpointer data, GError *error)
{
  Fixture *fixture = data;

  fixture->transport_errors++;
  g_error_free (error);
}
static void
set_closure (Fixture *fixture)
{
  fixture->ctrl.comm.closure = g_new0 (CcCommClosure, 1);
  fixture->ctrl.comm.closure->userdata = fixture;
  fixture->ctrl.comm.closure->message_received_cb = received;
  fixture->ctrl.comm.closure->error_close_connection_cb = transport_error;
}
static void
append_frame (GByteArray *bytes, gboolean failure)
{
  Cast__Channel__CastMessage message = CAST__CHANNEL__CAST_MESSAGE__INIT;

  message.source_id = "receiver-0";
  message.destination_id = "sender-fixture";
  message.namespace_ = failure ? "urn:x-cast:com.google.cast.receiver" : "urn:x-cast:com.google.cast.tp.heartbeat";
  message.payload_utf8 = failure ? "{\"type\":\"LAUNCH_ERROR\",\"reason\":\"NOT_FOUND\",\"requestId\":1}" : "{\"type\":\"PONG\"}";
  guint32 length = cast__channel__cast_message__get_packed_size (&message);
  guint32 prefix = GUINT32_TO_BE (length);
  g_byte_array_append (bytes, (guint8 *) &prefix, 4);
  g_autofree guint8 *body = g_malloc (length);
  cast__channel__cast_message__pack (&message, body);
  g_byte_array_append (bytes, body, length);
}
static void
ended (gpointer data, GError *error)
{
  Fixture *fixture = data;

  fixture->ended++;
  g_assert_error (error, CC_ERROR, CC_ERROR_LAUNCH_ERROR_MSG_RECEIVED);
  /* Same synchronous destruction as NdCCSink's error callback, followed by
   * the window's reentrant Stop. Both must complete before returning to read. */
  cc_ctrl_finish (&fixture->ctrl);
  cc_ctrl_finish (&fixture->ctrl);
  if (fixture->replace)
    {
      fixture->ctrl.comm.read_buf = g_byte_array_new ();
      append_frame (fixture->ctrl.comm.read_buf, FALSE);
      set_closure (fixture);
    }
  if (fixture->replacement_source)
    {
      /* A new connection attaches its own read watch. */
      fixture->ctrl.comm.input_source = g_source_ref (fixture->replacement_source);
      g_source_attach (fixture->replacement_source, g_main_context_get_thread_default ());
    }
  if (fixture->drop_owner)
    {
      gpointer *weak = fixture->weak_owner;
      GObject *owner = g_steal_pointer (&fixture->drop_owner);
      g_object_unref (owner);
      owner_alive_in_callback = *weak != NULL;
    }
  g_error_free (error);
}
static void
cleanup_read (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  Fixture fixture = {0};
  CcCtrlClosure closure = {0};

  closure.userdata = &fixture;
  closure.end_stream = ended;
  fixture.ctrl.closure = &closure;
  fixture.ctrl.state = CC_CTRL_STATE_LAUNCH_SENT;
  fixture.ctrl.cancellable = g_cancellable_new ();
  fixture.ctrl.comm.cancellable = fixture.ctrl.cancellable;
  fixture.replace = mode == 2 || mode == 4 || mode == 5;
  set_closure (&fixture);
  wire = g_byte_array_new ();
  offset = 0;
  eof = mode == 1 || mode == 4;
  read_error = mode == 3 || mode == 5;
  append_frame (wire, TRUE);
  append_frame (wire, FALSE); /* Never dispatch a buffered old-session tail. */
  gboolean keep_watch = on_read_bytes (NULL, &fixture.ctrl.comm);
  g_assert_cmpuint (fixture.transport_errors, ==, 0);
  g_assert_cmpuint (fixture.received, ==, 1);
  g_assert_false (keep_watch);
  g_assert_cmpuint (fixture.ended, ==, 1);
  g_assert_cmpint (fixture.ctrl.state, ==, CC_CTRL_STATE_DISCONNECTED);
  if (fixture.replace)
    g_assert_cmpuint (fixture.ctrl.comm.read_buf->len, >, 4);
  else
    g_assert_null (fixture.ctrl.comm.read_buf);
  cc_comm_finish (&fixture.ctrl.comm);
  g_clear_pointer (&fixture.ctrl.comm.closure, g_free);
  g_byte_array_unref (wire);
}
static void
coalesced_messages (void)
{
  Fixture fixture = {0};

  set_closure (&fixture);
  wire = g_byte_array_new ();
  offset = 0;
  eof = FALSE;
  read_error = FALSE;
  append_frame (wire, FALSE);
  append_frame (wire, FALSE);
  g_assert_true (on_read_bytes (NULL, &fixture.ctrl.comm));
  g_assert_cmpuint (fixture.received, ==, 2);
  g_assert_cmpuint (fixture.ended, ==, 0);
  cc_comm_finish (&fixture.ctrl.comm);
  g_clear_pointer (&fixture.ctrl.comm.closure, g_free);
  g_byte_array_unref (wire);
}
static void
split_wakeups (void)
{
  Fixture fixture = {0};

  set_closure (&fixture);
  wire = g_byte_array_new ();
  offset = 0;
  eof = FALSE;
  read_error = FALSE;
  append_frame (wire, FALSE);
  gsize first_frame_size = wire->len;
  append_frame (wire, FALSE);
  visible = 2; /* Leave an incomplete header for the next callback. */
  g_assert_true (on_read_bytes (NULL, &fixture.ctrl.comm));
  g_assert_cmpuint (fixture.received, ==, 0);
  g_assert_cmpuint (fixture.ctrl.comm.read_buf->len, ==, 2);
  visible = first_frame_size + 3; /* Complete one body; retain the next header. */
  g_assert_true (on_read_bytes (NULL, &fixture.ctrl.comm));
  g_assert_cmpuint (fixture.received, ==, 1);
  g_assert_cmpuint (fixture.ctrl.comm.read_buf->len, ==, 3);
  visible = G_MAXSIZE;
  g_assert_true (on_read_bytes (NULL, &fixture.ctrl.comm));
  g_assert_cmpuint (fixture.received, ==, 2);
  g_assert_cmpuint (fixture.ctrl.comm.read_buf->len, ==, 0);
  cc_comm_finish (&fixture.ctrl.comm);
  g_clear_pointer (&fixture.ctrl.comm.closure, g_free);
  g_byte_array_unref (wire);
}
static void
owner_released_during_dispatch (void)
{
  FixtureOwner *owner = g_object_new (fixture_owner_get_type (), NULL);
  Fixture *fixture = &owner->fixture;
  CcCtrlClosure closure = {0};

  closure.userdata = fixture;
  closure.end_stream = ended;
  fixture->ctrl.closure = &closure;
  fixture->ctrl.state = CC_CTRL_STATE_LAUNCH_SENT;
  fixture->ctrl.cancellable = g_cancellable_new ();
  fixture->ctrl.comm.cancellable = fixture->ctrl.cancellable;
  fixture->ctrl.comm.owner = G_OBJECT (owner);
  gpointer alive = owner;
  g_object_add_weak_pointer (G_OBJECT (owner), &alive);
  fixture->drop_owner = G_OBJECT (owner); /* Last external owner, released by callback. */
  fixture->weak_owner = &alive;
  owner_alive_in_callback = FALSE;
  set_closure (fixture);
  wire = g_byte_array_new ();
  offset = 0;
  eof = FALSE;
  read_error = FALSE;
  append_frame (wire, TRUE);
  append_frame (wire, FALSE);
  g_assert_false (on_read_bytes (NULL, &fixture->ctrl.comm));
  g_assert_true (owner_alive_in_callback);
  g_assert_null (alive); /* The scoped dispatch reference is released on return. */
  g_byte_array_unref (wire);
}

/* A peer that keeps sending must not keep one wakeup reading forever. */
static void
read_budget (void)
{
  Fixture fixture = {0};
  guint frames = 0;

  set_closure (&fixture);
  wire = g_byte_array_new ();
  offset = 0;
  visible = G_MAXSIZE;
  eof = FALSE;
  read_error = FALSE;
  while (wire->len <= 2 * (4 + CC_MAX_MSG_SIZE))
    {
      append_frame (wire, FALSE);
      frames++;
    }

  g_assert_true (on_read_bytes (NULL, &fixture.ctrl.comm));
  g_assert_cmpuint (offset, <, wire->len);
  g_assert_cmpuint (offset, <, 4 + CC_MAX_MSG_SIZE + 4096);
  while (offset < wire->len)
    g_assert_true (on_read_bytes (NULL, &fixture.ctrl.comm));
  g_assert_cmpuint (fixture.received, ==, frames);
  cc_comm_finish (&fixture.ctrl.comm);
  g_clear_pointer (&fixture.ctrl.comm.closure, g_free);
  g_byte_array_unref (wire);
}

static gboolean
replacement_dispatch (gpointer data)
{
  return G_SOURCE_CONTINUE;
}

/* Through a real read watch: when dispatch replaces the connection, returning
 * FALSE removes only the old watch, never the replacement's. */
static void
replaced_watch (void)
{
  g_autoptr(GMainContext) context = g_main_context_new ();
  g_autoptr(GInputStream) old_stream = g_memory_input_stream_new_from_data ("x", 1, NULL);
  g_autoptr(GInputStream) new_stream = g_memory_input_stream_new_from_data ("y", 1, NULL);
  g_autoptr(GSource) old_watch = NULL;
  Fixture fixture = {0};
  CcCtrlClosure closure = {0};

  g_main_context_push_thread_default (context);
  closure.userdata = &fixture;
  closure.end_stream = ended;
  fixture.ctrl.closure = &closure;
  fixture.ctrl.state = CC_CTRL_STATE_LAUNCH_SENT;
  fixture.ctrl.cancellable = g_cancellable_new ();
  fixture.ctrl.comm.cancellable = fixture.ctrl.cancellable;
  fixture.replace = TRUE;
  fixture.replacement_source = g_pollable_input_stream_create_source (G_POLLABLE_INPUT_STREAM (new_stream), NULL);
  g_source_set_callback (fixture.replacement_source, replacement_dispatch, NULL, NULL);
  set_closure (&fixture);
  wire = g_byte_array_new ();
  offset = 0;
  visible = G_MAXSIZE;
  eof = FALSE;
  read_error = FALSE;
  append_frame (wire, TRUE);

  old_watch = g_pollable_input_stream_create_source (G_POLLABLE_INPUT_STREAM (old_stream), NULL);
  g_source_set_callback (old_watch, (GSourceFunc) on_read_bytes, &fixture.ctrl.comm, NULL);
  fixture.ctrl.comm.input_source = g_source_ref (old_watch);
  g_source_attach (old_watch, context);

  while (!fixture.ended)
    g_main_context_iteration (context, TRUE);
  g_assert_true (g_source_is_destroyed (old_watch));
  g_assert_false (g_source_is_destroyed (fixture.replacement_source));
  g_assert_true (fixture.ctrl.comm.input_source == fixture.replacement_source);

  cc_comm_finish (&fixture.ctrl.comm);
  g_assert_true (g_source_is_destroyed (fixture.replacement_source));
  g_clear_pointer (&fixture.replacement_source, g_source_unref);
  g_clear_pointer (&fixture.ctrl.comm.closure, g_free);
  g_byte_array_unref (wire);
  g_main_context_pop_thread_default (context);
}

/* Stop while the TLS handshake still runs: the controller is still
 * DISCONNECTED, but the handshake must be cancelled and the transport dropped. */
static void
finish_during_handshake (void)
{
  g_autoptr(GInputStream) input = g_memory_input_stream_new ();
  g_autoptr(GOutputStream) output = g_memory_output_stream_new_resizable ();
  g_autoptr(GCancellable) cancellable = g_cancellable_new ();
  CcCtrl ctrl = {0};

  ctrl.state = CC_CTRL_STATE_DISCONNECTED;
  ctrl.cancellable = g_object_ref (cancellable);
  ctrl.comm.cancellable = ctrl.cancellable;
  ctrl.comm.con = g_simple_io_stream_new (input, output);
  ctrl.comm.closure = g_new0 (CcCommClosure, 1);

  cc_ctrl_finish (&ctrl);
  g_assert_true (g_cancellable_is_cancelled (cancellable));
  g_assert_null (ctrl.cancellable);
  g_assert_null (ctrl.comm.cancellable);
  g_assert_null (ctrl.comm.con);
  g_assert_null (ctrl.comm.closure);
}

static guint loss_ended, loss_errors;
static void
loss_ended_cb (gpointer data, GError *error)
{
  loss_ended++;
  if (error)
    loss_errors++;
  g_clear_error (&error);
  cc_ctrl_finish (data); /* the sink stops on end_stream */
}
/* The cast channel dies mid-mirror and the mirror carries on; the user's Stop
 * then sends nothing over the dead channel and is not reported as a failure. */
static void
stop_after_channel_loss (void)
{
  CcCtrl ctrl = {0};
  CcCtrlClosure closure = {0};

  closure.userdata = &ctrl;
  closure.end_stream = loss_ended_cb;
  ctrl.closure = &closure;
  ctrl.state = CC_CTRL_STATE_MIRRORING;
  ctrl.session_id = g_strdup ("session");
  ctrl.cancellable = g_cancellable_new ();
  ctrl.comm.cancellable = ctrl.cancellable;
  ctrl.comm.closure = g_new0 (CcCommClosure, 1);
  ctrl.comm.closure->userdata = &ctrl;
  ctrl.comm.closure->error_close_connection_cb = cc_ctrl_error_close_connection_cb;
  loss_ended = loss_errors = 0;

  cc_ctrl_error_close_connection_cb (&ctrl, g_error_new_literal (G_IO_ERROR,
                                                                 G_IO_ERROR_CONNECTION_CLOSED,
                                                                 "reset by the receiver"));
  g_assert_cmpint (ctrl.state, ==, CC_CTRL_STATE_MIRRORING);
  g_assert_true (ctrl.channel_lost);
  g_assert_cmpuint (loss_ended, ==, 0);

  cc_ctrl_finish (&ctrl);
  g_assert_cmpuint (loss_errors, ==, 0);
  g_assert_cmpuint (loss_ended, ==, 0);
  g_assert_cmpint (ctrl.state, ==, CC_CTRL_STATE_DISCONNECTED);
  g_assert_false (ctrl.channel_lost);
  g_assert_null (ctrl.comm.closure);
}

static guint volume_changes;
static void
volume_changed_cb (gpointer data, gdouble level, gboolean muted)
{
  volume_changes++;
}
static void
feed_volume (CcCtrl *ctrl, const gchar *volume)
{
  Cast__Channel__CastMessage message = CAST__CHANNEL__CAST_MESSAGE__INIT;
  g_autofree gchar *payload = g_strdup_printf ("{\"type\":\"RECEIVER_STATUS\",\"requestId\":0,"
                                               "\"status\":{\"volume\":%s}}", volume);

  message.source_id = "receiver-0";
  message.destination_id = "sender-0";
  message.namespace_ = "urn:x-cast:com.google.cast.receiver";
  message.payload_type = CAST__CHANNEL__CAST_MESSAGE__PAYLOAD_TYPE__STRING;
  message.payload_utf8 = payload;
  cc_ctrl_handle_received_msg (ctrl, &message);
}
/* Mid-drag, the receiver echoes a level we sent before the latest one: not a
 * remote change. A fixed volume is never reported. */
static void
volume_echo (void)
{
  CcCtrl ctrl = {0};
  CcCtrlClosure closure = {0};

  closure.userdata = &ctrl;
  closure.volume_changed = volume_changed_cb;
  ctrl.closure = &closure;
  ctrl.state = CC_CTRL_STATE_AVAILABILITY_SENT; /* status handling stops after the volume */
  volume_changes = 0;

  feed_volume (&ctrl, "{\"level\":0.5,\"muted\":false,\"stepInterval\":0.01}");
  g_assert_cmpuint (volume_changes, ==, 1);

  g_assert_true (cc_ctrl_set_volume (&ctrl, 0.3, FALSE)); /* sent */
  g_assert_true (cc_ctrl_set_volume (&ctrl, 0.4, FALSE)); /* coalesced */
  feed_volume (&ctrl, "{\"level\":0.3,\"muted\":false,\"stepInterval\":0.01}");
  g_assert_cmpuint (volume_changes, ==, 1);

  feed_volume (&ctrl, "{\"level\":0.7,\"muted\":false,\"stepInterval\":0.01}");
  g_assert_cmpuint (volume_changes, ==, 2);

  feed_volume (&ctrl, "{\"level\":0.2,\"muted\":false,\"controlType\":\"fixed\"}");
  g_assert_cmpuint (volume_changes, ==, 2);

  g_clear_handle_id (&ctrl.volume_send_handle, g_source_remove);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_log_set_always_fatal (G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL);
  g_test_add_data_func ("/cc-comm/launch-error-reentrant-finish", GUINT_TO_POINTER (0), cleanup_read);
  g_test_add_data_func ("/cc-comm/launch-error-at-eof", GUINT_TO_POINTER (1), cleanup_read);
  g_test_add_data_func ("/cc-comm/replaced-session-buffer", GUINT_TO_POINTER (2), cleanup_read);
  g_test_add_data_func ("/cc-comm/launch-error-and-read-error", GUINT_TO_POINTER (3), cleanup_read);
  g_test_add_data_func ("/cc-comm/replaced-session-at-eof", GUINT_TO_POINTER (4), cleanup_read);
  g_test_add_data_func ("/cc-comm/replaced-session-and-read-error", GUINT_TO_POINTER (5), cleanup_read);
  g_test_add_func ("/cc-comm/split-wakeups", split_wakeups);
  g_test_add_func ("/cc-comm/owner-release-during-dispatch", owner_released_during_dispatch);
  g_test_add_func ("/cc-comm/coalesced-split-messages", coalesced_messages);
  g_test_add_func ("/cc-comm/read-budget", read_budget);
  g_test_add_func ("/cc-comm/replaced-watch", replaced_watch);
  g_test_add_func ("/cc-comm/finish-during-handshake", finish_during_handshake);
  g_test_add_func ("/cc-comm/stop-after-channel-loss", stop_after_channel_loss);
  g_test_add_func ("/cc-ctrl/volume-echo", volume_echo);
  return g_test_run ();
}
