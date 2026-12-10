/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "nd-signal-relay.h"

/* The relayed signals are declared on an interface of the target,
 * as NdSink declares its source signals. */
#define TEST_TYPE_REQUESTER (test_requester_get_type ())
G_DECLARE_INTERFACE (TestRequester, test_requester, TEST, REQUESTER, GObject)

struct _TestRequesterInterface
{
  GTypeInterface parent_iface;
};

G_DEFINE_INTERFACE (TestRequester, test_requester, G_TYPE_OBJECT)

static void
test_requester_default_init (TestRequesterInterface *iface)
{
  g_signal_new ("request", TEST_TYPE_REQUESTER, G_SIGNAL_RUN_LAST,
                0,
                g_signal_accumulator_first_wins, NULL,
                NULL,
                G_TYPE_STRING, 1, G_TYPE_INT);

  g_signal_new ("report", TEST_TYPE_REQUESTER, G_SIGNAL_RUN_LAST,
                0,
                NULL, NULL,
                NULL,
                G_TYPE_NONE, 1, G_TYPE_STRING);
}

#define TEST_TYPE_TARGET (test_target_get_type ())
G_DECLARE_FINAL_TYPE (TestTarget, test_target, TEST, TARGET, GObject)

struct _TestTarget
{
  GObject parent_instance;
};

G_DEFINE_TYPE_WITH_CODE (TestTarget, test_target, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (TEST_TYPE_REQUESTER, NULL))

static void
test_target_class_init (TestTargetClass *klass)
{
}

static void
test_target_init (TestTarget *self)
{
}

/* Stands in for the RTSP server,
 * whose signals are emitted on client threads. */
#define TEST_TYPE_EMITTER (test_emitter_get_type ())
G_DECLARE_FINAL_TYPE (TestEmitter, test_emitter, TEST, EMITTER, GObject)

struct _TestEmitter
{
  GObject parent_instance;
};

G_DEFINE_TYPE (TestEmitter, test_emitter, G_TYPE_OBJECT)

static void
test_emitter_class_init (TestEmitterClass *klass)
{
  g_signal_new ("request", TEST_TYPE_EMITTER, G_SIGNAL_RUN_LAST,
                0,
                g_signal_accumulator_first_wins, NULL,
                NULL,
                G_TYPE_STRING, 1, G_TYPE_INT);

  g_signal_new ("report", TEST_TYPE_EMITTER, G_SIGNAL_RUN_LAST,
                0,
                NULL, NULL,
                NULL,
                G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
test_emitter_init (TestEmitter *self)
{
}

/* Targets whose "request" differs from the emitter's
 * in one part of its signature:
 * the return type, the number of arguments or an argument type. */
#define TEST_TYPE_OTHER_RETURN_TARGET (test_other_return_target_get_type ())
G_DECLARE_FINAL_TYPE (TestOtherReturnTarget, test_other_return_target, TEST, OTHER_RETURN_TARGET, GObject)

struct _TestOtherReturnTarget
{
  GObject parent_instance;
};

G_DEFINE_TYPE (TestOtherReturnTarget, test_other_return_target, G_TYPE_OBJECT)

static void
test_other_return_target_class_init (TestOtherReturnTargetClass *klass)
{
  g_signal_new ("request", TEST_TYPE_OTHER_RETURN_TARGET, G_SIGNAL_RUN_LAST,
                0,
                NULL, NULL,
                NULL,
                G_TYPE_NONE, 1, G_TYPE_INT);
}

static void
test_other_return_target_init (TestOtherReturnTarget *self)
{
}

#define TEST_TYPE_OTHER_ARGUMENT_COUNT_TARGET (test_other_argument_count_target_get_type ())
G_DECLARE_FINAL_TYPE (TestOtherArgumentCountTarget, test_other_argument_count_target,
                      TEST, OTHER_ARGUMENT_COUNT_TARGET, GObject)

struct _TestOtherArgumentCountTarget
{
  GObject parent_instance;
};

G_DEFINE_TYPE (TestOtherArgumentCountTarget, test_other_argument_count_target, G_TYPE_OBJECT)

static void
test_other_argument_count_target_class_init (TestOtherArgumentCountTargetClass *klass)
{
  g_signal_new ("request", TEST_TYPE_OTHER_ARGUMENT_COUNT_TARGET, G_SIGNAL_RUN_LAST,
                0,
                g_signal_accumulator_first_wins, NULL,
                NULL,
                G_TYPE_STRING, 2, G_TYPE_INT, G_TYPE_INT);
}

static void
test_other_argument_count_target_init (TestOtherArgumentCountTarget *self)
{
}

#define TEST_TYPE_OTHER_ARGUMENT_TYPE_TARGET (test_other_argument_type_target_get_type ())
G_DECLARE_FINAL_TYPE (TestOtherArgumentTypeTarget, test_other_argument_type_target,
                      TEST, OTHER_ARGUMENT_TYPE_TARGET, GObject)

struct _TestOtherArgumentTypeTarget
{
  GObject parent_instance;
};

G_DEFINE_TYPE (TestOtherArgumentTypeTarget, test_other_argument_type_target, G_TYPE_OBJECT)

static void
test_other_argument_type_target_class_init (TestOtherArgumentTypeTargetClass *klass)
{
  g_signal_new ("request", TEST_TYPE_OTHER_ARGUMENT_TYPE_TARGET, G_SIGNAL_RUN_LAST,
                0,
                g_signal_accumulator_first_wins, NULL,
                NULL,
                G_TYPE_STRING, 1, G_TYPE_STRING);
}

static void
test_other_argument_type_target_init (TestOtherArgumentTypeTarget *self)
{
}

typedef struct
{
  TestEmitter *emitter;
  GThread     *thread;
  gchar       *answer;
} Emission;

static gpointer
emit_request (gpointer data)
{
  Emission *emission = data;

  emission->thread = g_thread_self ();
  g_signal_emit_by_name (emission->emitter, "request", 7, &emission->answer);
  return NULL;
}

/* Emits "request" on a separate thread, as gst-rtsp-server does. */
static void
emit_request_from_worker (Emission *emission)
{
  g_thread_join (g_thread_new ("rtsp-test", emit_request, emission));
}

typedef struct
{
  GThread *thread;
  gint     value;
  gchar   *text;
  guint    calls;
} Answers;

static gchar *
answer_request (TestTarget *target, gint value, Answers *answers)
{
  answers->thread = g_thread_self ();
  answers->value = value;
  answers->calls++;
  return g_strdup_printf ("answer %d", value);
}

static void
record_report (TestTarget *target, const gchar *text, Answers *answers)
{
  answers->text = g_strdup (text);
  answers->calls++;
}

static void
drain_default_context (void)
{
  while (g_main_context_iteration (NULL, FALSE))
    ;
}

static void
returns_target_answer_on_emitting_thread (void)
{
  g_autoptr(TestEmitter) emitter = g_object_new (TEST_TYPE_EMITTER, NULL);
  g_autoptr(TestTarget) target = g_object_new (TEST_TYPE_TARGET, NULL);
  Answers answers = { 0 };
  Emission emission = { emitter };

  g_signal_connect (target, "request", G_CALLBACK (answer_request), &answers);
  g_assert_cmpuint (nd_signal_relay_connect (G_OBJECT (emitter), "request", G_OBJECT (target)), !=, 0);

  emit_request_from_worker (&emission);

  g_assert_cmpstr (emission.answer, ==, "answer 7");
  g_assert_cmpint (answers.value, ==, 7);
  g_assert_true (answers.thread == emission.thread);
  g_free (emission.answer);

  /* Drops the reference the emission handed to this context. */
  drain_default_context ();
}

static void
passes_arguments_of_signal_without_return_value (void)
{
  g_autoptr(TestEmitter) emitter = g_object_new (TEST_TYPE_EMITTER, NULL);
  g_autoptr(TestTarget) target = g_object_new (TEST_TYPE_TARGET, NULL);
  Answers answers = { 0 };

  g_signal_connect (target, "report", G_CALLBACK (record_report), &answers);
  nd_signal_relay_connect (G_OBJECT (emitter), "report", G_OBJECT (target));

  g_signal_emit_by_name (emitter, "report", "format selected");

  g_assert_cmpuint (answers.calls, ==, 1);
  g_assert_cmpstr (answers.text, ==, "format selected");
  g_free (answers.text);

  drain_default_context ();
}

static void
returns_default_once_target_finalized (void)
{
  g_autoptr(TestEmitter) emitter = g_object_new (TEST_TYPE_EMITTER, NULL);
  TestTarget *target = g_object_new (TEST_TYPE_TARGET, NULL);
  gpointer weak_target = target;
  Emission emission = { emitter };

  g_object_add_weak_pointer (G_OBJECT (target), &weak_target);
  nd_signal_relay_connect (G_OBJECT (emitter), "request", G_OBJECT (target));

  /* The relay stays connected,
   * as for an emission that is already running on a client thread
   * when the owner drops the target. */
  g_object_unref (target);
  g_assert_null (weak_target);

  drain_default_context ();
  emit_request_from_worker (&emission);

  g_assert_null (emission.answer);
  g_assert_false (g_main_context_pending (NULL));
}

static void
disconnects_by_target (void)
{
  g_autoptr(TestEmitter) emitter = g_object_new (TEST_TYPE_EMITTER, NULL);
  g_autoptr(TestTarget) target = g_object_new (TEST_TYPE_TARGET, NULL);
  Answers answers = { 0 };
  Emission emission = { emitter };

  g_signal_connect (target, "request", G_CALLBACK (answer_request), &answers);
  nd_signal_relay_connect (G_OBJECT (emitter), "request", G_OBJECT (target));
  g_assert_cmpuint (g_signal_handlers_disconnect_by_data (emitter, target), ==, 1);

  emit_request_from_worker (&emission);

  g_assert_null (emission.answer);
  g_assert_cmpuint (answers.calls, ==, 0);
}

typedef struct
{
  GMutex   lock;
  GCond    changed;
  gboolean has_entered;
  gboolean is_released;
  GThread *finalizing_thread;
} Release;

/* Holds the emission on the client thread
 * until the owner has dropped its reference to the target. */
static gchar *
wait_for_release (TestTarget *target, gint value, Release *release)
{
  g_mutex_lock (&release->lock);
  release->has_entered = TRUE;
  g_cond_broadcast (&release->changed);
  while (!release->is_released)
    g_cond_wait (&release->changed, &release->lock);
  g_mutex_unlock (&release->lock);

  return g_strdup ("released");
}

static void
record_finalizing_thread (gpointer data, GObject *target)
{
  Release *release = data;

  release->finalizing_thread = g_thread_self ();
}

static void
drops_last_reference_on_owner_context (void)
{
  g_autoptr(TestEmitter) emitter = g_object_new (TEST_TYPE_EMITTER, NULL);
  TestTarget *target = g_object_new (TEST_TYPE_TARGET, NULL);
  Emission emission = { emitter };
  Release release = { 0 };
  GThread *worker;

  g_mutex_init (&release.lock);
  g_cond_init (&release.changed);
  g_signal_connect (target, "request", G_CALLBACK (wait_for_release), &release);
  g_object_weak_ref (G_OBJECT (target), record_finalizing_thread, &release);
  nd_signal_relay_connect (G_OBJECT (emitter), "request", G_OBJECT (target));

  worker = g_thread_new ("rtsp-test", emit_request, &emission);

  g_mutex_lock (&release.lock);
  while (!release.has_entered)
    g_cond_wait (&release.changed, &release.lock);
  g_mutex_unlock (&release.lock);

  g_object_unref (target);

  g_mutex_lock (&release.lock);
  release.is_released = TRUE;
  g_cond_broadcast (&release.changed);
  g_mutex_unlock (&release.lock);
  g_thread_join (worker);

  g_assert_cmpstr (emission.answer, ==, "released");
  g_assert_null (release.finalizing_thread);

  drain_default_context ();

  g_assert_true (release.finalizing_thread == g_thread_self ());
  g_free (emission.answer);
  g_mutex_clear (&release.lock);
  g_cond_clear (&release.changed);
}

static void
rejects_target_with_other_signature (gconstpointer data)
{
  g_autoptr(TestEmitter) emitter = g_object_new (TEST_TYPE_EMITTER, NULL);
  g_autoptr(GObject) target = g_object_new (GPOINTER_TO_SIZE (data), NULL);
  gulong handler_id;

  g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_CRITICAL, "*has_same_signature*");
  handler_id = nd_signal_relay_connect (G_OBJECT (emitter), "request", G_OBJECT (target));
  g_test_assert_expected_messages ();

  g_assert_cmpuint (handler_id, ==, 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/signal-relay/returns-target-answer-on-emitting-thread",
                   returns_target_answer_on_emitting_thread);
  g_test_add_func ("/signal-relay/passes-arguments-of-signal-without-return-value",
                   passes_arguments_of_signal_without_return_value);
  g_test_add_func ("/signal-relay/returns-default-once-target-finalized",
                   returns_default_once_target_finalized);
  g_test_add_func ("/signal-relay/disconnects-by-target",
                   disconnects_by_target);
  g_test_add_func ("/signal-relay/drops-last-reference-on-owner-context",
                   drops_last_reference_on_owner_context);
  g_test_add_data_func ("/signal-relay/rejects-target-with-other-signature/return-type",
                        GSIZE_TO_POINTER (TEST_TYPE_OTHER_RETURN_TARGET),
                        rejects_target_with_other_signature);
  g_test_add_data_func ("/signal-relay/rejects-target-with-other-signature/argument-count",
                        GSIZE_TO_POINTER (TEST_TYPE_OTHER_ARGUMENT_COUNT_TARGET),
                        rejects_target_with_other_signature);
  g_test_add_data_func ("/signal-relay/rejects-target-with-other-signature/argument-type",
                        GSIZE_TO_POINTER (TEST_TYPE_OTHER_ARGUMENT_TYPE_TARGET),
                        rejects_target_with_other_signature);
  return g_test_run ();
}
