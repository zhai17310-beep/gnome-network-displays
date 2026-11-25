/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The client window against a fake Manager on a private session bus: closing
 * with D-Bus traffic in flight, a daemon restart, and the prompts and dialogs
 * that belong to a daemon or to a display. Needs a display; skipped without. */
#include "../src/client/nd-client.c"

#define MANAGER_NAME "org.gnome.NetworkDisplays.Manager"
#define MANAGER_PATH "/org/gnome/NetworkDisplays/Manager"

/* Row data keys of the protocol order editor (nd-ui-helpers.c). */
#define ORDER_ROW_PROTOCOL_KEY "nd-order-row-protocol"
#define ORDER_ROW_SWITCH_KEY "nd-order-row-switch"

static GTestDBus *bus;

/* *INDENT-OFF* */
#define WAIT_FOR(cond, ms) G_STMT_START {                                   \
    gint64 _end = g_get_monotonic_time () + (ms) * G_TIME_SPAN_MILLISECOND; \
    while (!(cond) && g_get_monotonic_time () < _end)                       \
      if (!g_main_context_iteration (NULL, FALSE))                          \
        g_usleep (1000);                                                    \
    g_assert_true (cond);                                                   \
  } G_STMT_END
/* *INDENT-ON* */

static void
pump (guint ms)
{
  gint64 end = g_get_monotonic_time () + ms * G_TIME_SPAN_MILLISECOND;

  while (g_get_monotonic_time () < end)
    if (!g_main_context_iteration (NULL, FALSE))
      g_usleep (1000);
}

/* ------------------------------------------------------------
 * Fake Manager: properties are handled here (not by GDBus), so replies to
 * GetAll, Set and StopStream can be held back while signals keep flowing.
 * ------------------------------------------------------------ */
typedef struct
{
  GDBusConnection *conn;
  guint            registration_id;
  GHashTable      *props;            /* name → GVariant */
  guint            getall_delay_ms;
  guint            call_delay_ms;
  guint            n_pending;        /* delayed replies not yet sent */
  guint            n_getall;
  guint            n_discovery_requests;
  guint            n_stop_stream;
  guint            n_provide_pin;
} FakeManager;

static void
fake_emit_changed (FakeManager *fake, const gchar *name)
{
  const gchar *none[] = { NULL };
  GVariantBuilder changed;

  if (!fake->conn)
    return;

  g_variant_builder_init (&changed, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&changed, "{sv}", name, g_hash_table_lookup (fake->props, name));
  g_dbus_connection_emit_signal (fake->conn, NULL, MANAGER_PATH,
                                 "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                 g_variant_new ("(sa{sv}^as)", MANAGER_NAME, &changed, none),
                                 NULL);
}

static void
fake_set (FakeManager *fake, const gchar *name, GVariant *value)
{
  g_hash_table_insert (fake->props, g_strdup (name), g_variant_ref_sink (value));
}

typedef struct
{
  FakeManager           *fake;
  GDBusMethodInvocation *invocation;
  GVariant              *reply;
  gboolean               then_emit_displays;
} DelayedReply;

static gboolean
delayed_reply_cb (gpointer user_data)
{
  DelayedReply *d = user_data;

  g_dbus_method_invocation_return_value (d->invocation, d->reply);
  g_clear_pointer (&d->reply, g_variant_unref);
  if (d->then_emit_displays)
    fake_emit_changed (d->fake, "Displays");
  d->fake->n_pending--;
  g_free (d);
  return G_SOURCE_REMOVE;
}

static void
fake_reply (FakeManager           *fake,
            GDBusMethodInvocation *invocation,
            GVariant              *reply,
            guint                  delay_ms,
            gboolean               then_emit_displays)
{
  DelayedReply *d = g_new0 (DelayedReply, 1);

  d->fake = fake;
  d->invocation = invocation;
  d->reply = reply ? g_variant_ref_sink (reply) : NULL;
  d->then_emit_displays = then_emit_displays;
  fake->n_pending++;

  if (delay_ms)
    g_timeout_add (delay_ms, delayed_reply_cb, d);
  else
    delayed_reply_cb (d);
}

static void
fake_method_call (GDBusConnection       *conn,
                  const gchar           *sender,
                  const gchar           *path,
                  const gchar           *interface,
                  const gchar           *method,
                  GVariant              *params,
                  GDBusMethodInvocation *invocation,
                  gpointer               user_data)
{
  FakeManager *fake = user_data;

  if (g_str_equal (interface, "org.freedesktop.DBus.Properties"))
    {
      if (g_str_equal (method, "GetAll"))
        {
          GVariantBuilder all;
          GHashTableIter iter;
          gpointer name, value;

          g_variant_builder_init (&all, G_VARIANT_TYPE ("a{sv}"));
          g_hash_table_iter_init (&iter, fake->props);
          while (g_hash_table_iter_next (&iter, &name, &value))
            g_variant_builder_add (&all, "{sv}", name, value);
          fake->n_getall++;
          fake_reply (fake, invocation, g_variant_new ("(a{sv})", &all),
                      fake->getall_delay_ms, FALSE);
        }
      else if (g_str_equal (method, "Get"))
        {
          const gchar *name;

          g_variant_get (params, "(&s&s)", NULL, &name);
          fake_reply (fake, invocation,
                      g_variant_new ("(v)", g_hash_table_lookup (fake->props, name)), 0, FALSE);
        }
      else
        {
          const gchar *name;
          g_autoptr(GVariant) value = NULL;

          g_variant_get (params, "(&s&sv)", NULL, &name, &value);
          fake_set (fake, name, value);

          /* Changes go out before the reply, and one more after it: the
           * client's proxy is kept alive by the pending call meanwhile. */
          fake_emit_changed (fake, name);
          fake_emit_changed (fake, "Displays");
          fake_reply (fake, invocation, NULL, fake->call_delay_ms, TRUE);
        }
      return;
    }

  if (g_str_equal (method, "StartStream"))
    fake_reply (fake, invocation, g_variant_new ("(s)", "nd-test-stream.service"), 0, FALSE);
  else if (g_str_equal (method, "ProvidePin"))
    {
      fake->n_provide_pin++;
      fake_reply (fake, invocation, NULL, 0, FALSE);
    }
  else if (g_str_equal (method, "StopStream"))
    {
      /* As for Set: the pending call keeps the client's proxy alive. */
      fake->n_stop_stream++;
      fake_emit_changed (fake, "Displays");
      fake_reply (fake, invocation, NULL, fake->call_delay_ms, TRUE);
    }
  else if (g_str_equal (method, "RequestDiscovery"))
    {
      fake->n_discovery_requests++;
      fake_reply (fake, invocation, NULL, 0, FALSE);
    }
  else
    fake_reply (fake, invocation, g_variant_new ("(b)", TRUE), 0, FALSE);
}

static const GDBusInterfaceVTable fake_vtable = { fake_method_call, NULL, NULL };

static FakeManager *
fake_start (guint getall_delay_ms, guint call_delay_ms, gboolean streaming)
{
  FakeManager *fake = g_new0 (FakeManager, 1);
  GVariantBuilder displays, display;

  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) owned = NULL;
  guint32 result = 0;

  fake->getall_delay_ms = getall_delay_ms;
  fake->call_delay_ms = call_delay_ms;
  fake->props = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                       (GDestroyNotify) g_variant_unref);

  g_variant_builder_init (&displays, G_VARIANT_TYPE ("aa{sv}"));
  g_variant_builder_init (&display, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&display, "{sv}", "uuid", g_variant_new_string ("uuid-1"));
  g_variant_builder_add (&display, "{sv}", "display-name", g_variant_new_string ("TV"));
  g_variant_builder_add (&display, "{sv}", "state",
                         g_variant_new_uint32 (streaming ? ND_SINK_STATE_STREAMING : 0));
  if (streaming)
    g_variant_builder_add (&display, "{sv}", "stream-unit-name",
                           g_variant_new_string ("nd-test-stream.service"));
  g_variant_builder_add (&display, "{sv}", "protocol", g_variant_new_uint32 (ND_SINK_PROTOCOL_CC));
  g_variant_builder_add_value (&displays, g_variant_builder_end (&display));
  fake_set (fake, "Displays", g_variant_builder_end (&displays));
  fake_set (fake, "CcEnabled", g_variant_new_boolean (TRUE));
  fake_set (fake, "ApEnabled", g_variant_new_boolean (TRUE));
  fake_set (fake, "WfdP2pEnabled", g_variant_new_boolean (TRUE));
  fake_set (fake, "WfdMiceEnabled", g_variant_new_boolean (TRUE));
  fake_set (fake, "ProtocolOrder", g_variant_new_fixed_array (G_VARIANT_TYPE_INT32, NULL, 0, sizeof (gint32)));
  fake_set (fake, "HasProviders", g_variant_new_boolean (TRUE));
  fake_set (fake, "Discovering", g_variant_new_boolean (FALSE));

  fake->conn = g_dbus_connection_new_for_address_sync (g_test_dbus_get_bus_address (bus),
                                                       G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                       G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
                                                       NULL, NULL, &error);
  g_assert_no_error (error);

  fake->registration_id =
    g_dbus_connection_register_object (fake->conn, MANAGER_PATH,
                                       nd_dbus_manager_interface_info (),
                                       &fake_vtable, fake, NULL, &error);
  g_assert_no_error (error);

  owned = g_dbus_connection_call_sync (fake->conn, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                       "org.freedesktop.DBus", "RequestName",
                                       g_variant_new ("(su)", MANAGER_NAME, 0),
                                       G_VARIANT_TYPE ("(u)"), G_DBUS_CALL_FLAGS_NONE,
                                       -1, NULL, &error);
  g_assert_no_error (error);
  g_variant_get (owned, "(u)", &result);
  g_assert_cmpuint (result, ==, 1); /* DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER */

  return fake;
}

/* Wait out the discovery requests that showing or focusing the window set off. */
static void
fake_settle (FakeManager *fake)
{
  guint seen;

  do
    {
      seen = fake->n_discovery_requests;
      pump (200);
    }
  while (fake->n_discovery_requests != seen);
}

/* The daemon exits: its connection, and with it the name, goes away. */
static void
fake_stop (FakeManager *fake)
{
  if (!fake->conn)
    return;

  g_dbus_connection_unregister_object (fake->conn, fake->registration_id);
  g_dbus_connection_close_sync (fake->conn, NULL, NULL);
  g_clear_object (&fake->conn);
}

static void
fake_free (FakeManager *fake)
{
  if (fake->conn)
    fake_settle (fake);
  WAIT_FOR (fake->n_pending == 0, 3000);
  fake_stop (fake);
  g_hash_table_unref (fake->props);
  g_free (fake);
}

/* ------------------------------------------------------------
 * Client helpers
 * ------------------------------------------------------------ */
static void
set_flag_cb (gpointer data, GObject *where_the_object_was)
{
  *(gboolean *) data = TRUE;
}

static NdClient *
client_new (gboolean *finalized)
{
  NdClient *client = g_object_new (ND_TYPE_CLIENT, NULL);

  *finalized = FALSE;
  g_object_weak_ref (G_OBJECT (client), set_flag_cb, finalized);
  gtk_window_present (GTK_WINDOW (client));
  return client;
}

static gboolean
client_owner_is (NdClient *client, GDBusConnection *conn)
{
  g_autofree gchar *owner = NULL;

  if (!client->manager)
    return FALSE;

  owner = g_dbus_proxy_get_name_owner (G_DBUS_PROXY (client->manager));
  return g_strcmp0 (owner, g_dbus_connection_get_unique_name (conn)) == 0;
}

static void
client_destroy (NdClient *client, gboolean *finalized)
{
  gtk_window_destroy (GTK_WINDOW (client));
  WAIT_FOR (*finalized, 3000);
}

static AdwDialog *
visible_dialog (NdClient *client)
{
  return adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (client));
}

static GtkWidget *
editor_row (NdClient *client, gint protocol)
{
  GtkListBoxRow *row;

  for (gint i = 0; (row = gtk_list_box_get_row_at_index (GTK_LIST_BOX (client->protocol_editor), i)); i++)
    if (GPOINTER_TO_INT (g_object_get_data (G_OBJECT (row), ORDER_ROW_PROTOCOL_KEY)) == protocol)
      return GTK_WIDGET (row);

  return NULL;
}

static gboolean
editor_switch_active (NdClient *client, gint protocol)
{
  GtkWidget *row = editor_row (client, protocol);

  g_assert_nonnull (row);
  return gtk_switch_get_active (g_object_get_data (G_OBJECT (row), ORDER_ROW_SWITCH_KEY));
}

static gint
editor_first_protocol (NdClient *client)
{
  GtkListBoxRow *row = gtk_list_box_get_row_at_index (GTK_LIST_BOX (client->protocol_editor), 0);

  return GPOINTER_TO_INT (g_object_get_data (G_OBJECT (row), ORDER_ROW_PROTOCOL_KEY));
}

/* ------------------------------------------------------------
 * Tests
 * ------------------------------------------------------------ */

/* Change notifications that arrive while a call of the window's is still
 * pending (and holds the proxy) must not reach the closed window, and closing
 * a hidden window sends no further discovery request. */
static void
test_close_with_call_pending (void)
{
  FakeManager *fake = fake_start (0, 300, TRUE);
  gboolean finalized;
  NdClient *client = client_new (&finalized);
  NdDisplayEntry *entry;
  guint requests;

  WAIT_FOR (client->manager && g_hash_table_size (client->displays) == 1, 3000);
  entry = g_hash_table_lookup (client->displays, "uuid-1");
  WAIT_FOR (entry->stream_unit_name != NULL, 3000);

  /* Hiding withdraws the discovery request (focus changes may follow, each
   * with a request of its own). */
  requests = fake->n_discovery_requests;
  gtk_widget_set_visible (GTK_WIDGET (client), FALSE);
  WAIT_FOR (fake->n_discovery_requests > requests, 3000);
  fake_settle (fake);
  requests = fake->n_discovery_requests;

  /* StopStream's reply is held back. */
  nd_client_toggle_stream (client, entry);
  WAIT_FOR (fake->n_stop_stream == 1, 3000);

  client_destroy (client, &finalized);
  pump (500);
  g_assert_cmpuint (fake->n_discovery_requests, ==, requests);

  fake_free (fake);
}

/* The proxy finishes building after the window has gone. */
static void
test_close_during_construction (void)
{
  FakeManager *fake = fake_start (300, 0, FALSE);
  gboolean finalized;
  NdClient *client = client_new (&finalized);

  WAIT_FOR (fake->n_getall == 1, 3000);
  client_destroy (client, &finalized);
  pump (500);
  g_assert_cmpuint (fake->n_discovery_requests, ==, 0);

  fake_free (fake);
}

/* A restarted daemon replaces the old proxy, and the displays come back. */
static void
test_daemon_restart (void)
{
  FakeManager *first = fake_start (0, 0, FALSE);
  FakeManager *second;
  gboolean finalized;
  NdClient *client = client_new (&finalized);

  WAIT_FOR (client_owner_is (client, first->conn), 3000);
  WAIT_FOR (g_hash_table_size (client->displays) == 1, 3000);

  fake_settle (first);
  fake_stop (first);
  WAIT_FOR (client->manager == NULL, 3000);
  g_assert_cmpuint (g_hash_table_size (client->displays), ==, 0);

  second = fake_start (0, 0, FALSE);
  WAIT_FOR (client_owner_is (client, second->conn), 3000);
  WAIT_FOR (g_hash_table_size (client->displays) == 1, 3000);

  client_destroy (client, &finalized);
  fake_free (second);
  fake_free (first);
}

static void
fake_request_pin (FakeManager *fake)
{
  g_dbus_connection_emit_signal (fake->conn, NULL, MANAGER_PATH, MANAGER_NAME, "PinRequired",
                                 g_variant_new ("(s)", "nd-test-stream.service"), NULL);
}

/* An open pairing-code prompt does not keep the closed window alive. */
static void
test_close_with_pin_prompt (void)
{
  FakeManager *fake = fake_start (0, 0, FALSE);
  gboolean finalized;
  NdClient *client = client_new (&finalized);

  WAIT_FOR (client->manager != NULL, 3000);
  fake_request_pin (fake);
  WAIT_FOR (g_hash_table_size (client->pin_prompts) == 1, 3000);
  g_assert_nonnull (visible_dialog (client));

  client_destroy (client, &finalized);
  fake_free (fake);
}

/* A prompt closes with the daemon that asked for it. */
static void
test_pin_prompt_daemon_gone (void)
{
  FakeManager *fake = fake_start (0, 0, FALSE);
  gboolean finalized;
  NdClient *client = client_new (&finalized);

  WAIT_FOR (client->manager != NULL, 3000);
  fake_request_pin (fake);
  WAIT_FOR (g_hash_table_size (client->pin_prompts) == 1, 3000);

  fake_settle (fake);
  fake_stop (fake);
  WAIT_FOR (client->manager == NULL, 3000);
  g_assert_cmpuint (g_hash_table_size (client->pin_prompts), ==, 0);
  WAIT_FOR (visible_dialog (client) == NULL, 3000);
  g_assert_cmpuint (fake->n_provide_pin, ==, 0);

  client_destroy (client, &finalized);
  fake_free (fake);
}

/* The streaming display reports (or stops reporting) that it waits for a code. */
static void
fake_set_awaiting_pin (FakeManager *fake, gboolean awaiting)
{
  GVariantBuilder displays, display;

  g_variant_builder_init (&displays, G_VARIANT_TYPE ("aa{sv}"));
  g_variant_builder_init (&display, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&display, "{sv}", "uuid", g_variant_new_string ("uuid-1"));
  g_variant_builder_add (&display, "{sv}", "display-name", g_variant_new_string ("TV"));
  g_variant_builder_add (&display, "{sv}", "state", g_variant_new_uint32 (ND_SINK_STATE_WAIT_STREAMING));
  g_variant_builder_add (&display, "{sv}", "stream-unit-name",
                         g_variant_new_string ("nd-test-stream.service"));
  g_variant_builder_add (&display, "{sv}", "protocol", g_variant_new_uint32 (ND_SINK_PROTOCOL_AIRPLAY));
  g_variant_builder_add (&display, "{sv}", "awaiting-pin", g_variant_new_boolean (awaiting));
  g_variant_builder_add_value (&displays, g_variant_builder_end (&display));
  fake_set (fake, "Displays", g_variant_builder_end (&displays));
  fake_emit_changed (fake, "Displays");
}

/* A dismissed prompt stays closed while its stream keeps waiting; the daemon
 * asking again, or a later wait, prompts anew. */
static void
test_pin_prompt_dismissed (void)
{
  FakeManager *fake = fake_start (0, 0, TRUE);
  gboolean finalized;
  NdClient *client = client_new (&finalized);

  WAIT_FOR (client->manager != NULL, 3000);
  fake_set_awaiting_pin (fake, TRUE);
  WAIT_FOR (g_hash_table_size (client->pin_prompts) == 1, 3000);

  adw_dialog_force_close (visible_dialog (client));
  WAIT_FOR (g_hash_table_size (client->pin_prompts) == 0, 3000);

  fake_set_awaiting_pin (fake, TRUE);
  pump (300);
  g_assert_cmpuint (g_hash_table_size (client->pin_prompts), ==, 0);
  g_assert_null (visible_dialog (client));

  fake_request_pin (fake);
  WAIT_FOR (g_hash_table_size (client->pin_prompts) == 1, 3000);
  adw_dialog_force_close (visible_dialog (client));
  WAIT_FOR (g_hash_table_size (client->pin_prompts) == 0, 3000);

  fake_set_awaiting_pin (fake, FALSE);
  pump (300);
  fake_set_awaiting_pin (fake, TRUE);
  WAIT_FOR (g_hash_table_size (client->pin_prompts) == 1, 3000);
  g_assert_cmpuint (fake->n_provide_pin, ==, 0);

  client_destroy (client, &finalized);
  fake_free (fake);
}

/* A display's settings dialog closes when the display leaves the table, even
 * while a pending reply keeps its entry alive. */
static void
test_settings_dialog_display_gone (void)
{
  FakeManager *fake = fake_start (0, 0, FALSE);
  gboolean finalized;
  NdClient *client = client_new (&finalized);
  NdDisplayEntry *entry;

  WAIT_FOR (g_hash_table_size (client->displays) == 1, 3000);
  entry = nd_display_entry_ref (g_hash_table_lookup (client->displays, "uuid-1"));
  g_assert_nonnull (entry);

  on_settings_button_clicked (entry->settings_button, client);
  g_assert_nonnull (entry->settings_dialog);

  fake_settle (fake);
  fake_stop (fake);
  WAIT_FOR (client->manager == NULL, 3000);
  g_assert_true (entry->removed);
  g_assert_null (entry->settings_dialog);
  WAIT_FOR (visible_dialog (client) == NULL, 3000);

  nd_display_entry_unref (entry);
  client_destroy (client, &finalized);
  fake_free (fake);
}

/* Preferences follows changes made elsewhere and locks without a daemon. */
static void
test_preferences_follow_daemon (void)
{
  const gint32 order[] = { ND_SINK_PROTOCOL_CC, ND_SINK_PROTOCOL_AIRPLAY,
                           ND_SINK_PROTOCOL_WFD_MICE, ND_SINK_PROTOCOL_WFD_P2P };
  FakeManager *fake = fake_start (0, 0, FALSE);
  FakeManager *second;
  gboolean finalized;
  NdClient *client = client_new (&finalized);

  WAIT_FOR (client->manager != NULL, 3000);
  g_action_group_activate_action (G_ACTION_GROUP (client), "preferences", NULL);
  g_assert_nonnull (client->protocol_editor);
  g_assert_true (gtk_widget_get_sensitive (client->protocol_editor));
  g_assert_true (editor_switch_active (client, ND_SINK_PROTOCOL_CC));

  fake_set (fake, "CcEnabled", g_variant_new_boolean (FALSE));
  fake_emit_changed (fake, "CcEnabled");
  WAIT_FOR (!editor_switch_active (client, ND_SINK_PROTOCOL_CC), 3000);

  fake_set (fake, "ProtocolOrder",
            g_variant_new_fixed_array (G_VARIANT_TYPE_INT32, order, G_N_ELEMENTS (order), sizeof (gint32)));
  fake_emit_changed (fake, "ProtocolOrder");
  WAIT_FOR (editor_first_protocol (client) == ND_SINK_PROTOCOL_CC, 3000);

  fake_settle (fake);
  fake_stop (fake);
  WAIT_FOR (client->manager == NULL, 3000);
  g_assert_false (gtk_widget_get_sensitive (client->protocol_editor));

  second = fake_start (0, 0, FALSE);
  WAIT_FOR (client->manager != NULL, 3000);
  g_assert_true (gtk_widget_get_sensitive (client->protocol_editor));
  g_assert_true (editor_switch_active (client, ND_SINK_PROTOCOL_CC));

  client_destroy (client, &finalized);
  fake_free (second);
  fake_free (fake);
}

int
main (int argc, char **argv)
{
  g_autofree gchar *dbus_daemon = g_find_program_in_path ("dbus-daemon");
  g_autofree gchar *display = g_strdup (g_getenv ("DISPLAY"));

  g_autoptr(GStrvBuilder) schema_dirs = g_strv_builder_new ();
  g_auto(GStrv) schema_path = NULL;
  int ret;

  /* libadwaita looks up the desktop's GSettings schemas, which isolating the
   * data dirs would hide. */
  for (const gchar * const *dir = g_get_system_data_dirs (); *dir; dir++)
    g_strv_builder_take (schema_dirs, g_build_filename (*dir, "glib-2.0", "schemas", NULL));
  schema_path = g_strv_builder_end (schema_dirs);
  {
    g_autofree gchar *joined = g_strjoinv (G_SEARCHPATH_SEPARATOR_S, schema_path);

    g_setenv ("GSETTINGS_SCHEMA_DIR", joined, TRUE);
  }

  g_test_init (&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);

  if (!dbus_daemon)
    {
      g_printerr ("SKIP: dbus-daemon not found\n");
      return 77;
    }

  g_setenv ("GSETTINGS_BACKEND", "memory", TRUE);
  g_setenv ("GTK_A11Y", "none", TRUE);

  /* Before anything connects to the session bus. It unsets DISPLAY. */
  bus = g_test_dbus_new (G_TEST_DBUS_NONE);
  g_test_dbus_up (bus);
  if (display)
    g_setenv ("DISPLAY", display, TRUE);

  if (!gtk_init_check ())
    {
      g_printerr ("SKIP: no display\n");
      g_test_dbus_down (bus);
      g_clear_object (&bus);
      return 77;
    }
  adw_init ();
  g_object_set (gtk_settings_get_default (), "gtk-enable-animations", FALSE, NULL);

  g_test_add_func ("/client/close-with-call-pending", test_close_with_call_pending);
  g_test_add_func ("/client/close-during-construction", test_close_during_construction);
  g_test_add_func ("/client/daemon-restart", test_daemon_restart);
  g_test_add_func ("/client/close-with-pin-prompt", test_close_with_pin_prompt);
  g_test_add_func ("/client/pin-prompt-daemon-gone", test_pin_prompt_daemon_gone);
  g_test_add_func ("/client/pin-prompt-dismissed", test_pin_prompt_dismissed);
  g_test_add_func ("/client/settings-dialog-display-gone", test_settings_dialog_display_gone);
  g_test_add_func ("/client/preferences-follow-daemon", test_preferences_follow_daemon);

  ret = g_test_run ();

  /* GTK and libadwaita keep the session bus connection, and _down() waits for
   * it, as does disposing the object: only stop the daemon. */
  g_test_dbus_stop (bus);
  return ret;
}
