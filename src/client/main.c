#include <glib/gi18n.h>
#include "gnome-network-displays-config.h"
#include "nd-client.h"

static void
on_activate (GApplication *app, gpointer user_data)
{
  GtkWindow *window;

  g_assert (GTK_IS_APPLICATION (app));

  /* Not cached: gtk_window_destroy() removes the window from the application. */
  window = gtk_application_get_active_window (GTK_APPLICATION (app));
  if (!window)
    window = GTK_WINDOW (nd_client_new (ADW_APPLICATION (app)));

  /* Ask the window manager/compositor to present the window. */
  gtk_window_present (window);
}

int
main (int argc, char **argv)
{
  AdwApplication *app;

  /* Set up gettext translations */
  bindtextdomain (GETTEXT_PACKAGE, LOCALEDIR);
  bind_textdomain_codeset (GETTEXT_PACKAGE, "UTF-8");
  textdomain (GETTEXT_PACKAGE);

  /*
   * Create a new GtkApplication. The application manages our main loop,
   * application windows, integration with the window manager/compositor, and
   * desktop features such as file opening and single-instance applications.
   */
  /* Must match org.gnome.NetworkDisplays.Client.desktop and not collide with
   * the monolith app when both run at once. */
#if GLIB_CHECK_VERSION (2, 74, 0)
  app = adw_application_new ("org.gnome.NetworkDisplays.Client", G_APPLICATION_DEFAULT_FLAGS);
#else
  app = adw_application_new ("org.gnome.NetworkDisplays.Client", G_APPLICATION_FLAGS_NONE);
#endif

  g_set_application_name (_("Network Displays"));

  /* Standard shortcuts, per the HIG's reference table. */
  {
    static const struct { const gchar *action;
                          const gchar *accels[2];
    } accels[] = {
      { "win.preferences", { "<Ctrl>comma", NULL } },
      { "window.close",    { "<Ctrl>w",     NULL } },
    };

    for (gsize i = 0; i < G_N_ELEMENTS (accels); i++)
      gtk_application_set_accels_for_action (GTK_APPLICATION (app),
                                             accels[i].action,
                                             accels[i].accels);
  }

  /*
   * We connect to the activate signal to create a window when the application
   * has been launched. Additionally, this signal notifies us when the user
   * tries to launch a "second instance" of the application. When they try
   * to do that, we'll just present any existing window.
   *
   * Because we can't pass a pointer to any function type, we have to cast
   * our "on_activate" function to a GCallback.
   */
  g_signal_connect (app, "activate", G_CALLBACK (on_activate), NULL);

  /*
   * Run the application. This function will block until the application
   * exits. Upon return, we have our exit code to return to the shell. (This
   * is the code you see when you do `echo $?` after running a command in a
   * terminal.
   *
   * Since GtkApplication inherits from GApplication, we use the parent class
   * method "run". But we need to cast, which is what the "G_APPLICATION()"
   * macro does.
   */
  // Run application
  int status = g_application_run (G_APPLICATION (app), argc, argv);
  return status;
}
