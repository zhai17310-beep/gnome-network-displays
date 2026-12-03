#include <gio/gio.h>
#include <glib-object.h>
#include <string.h>
#include "gnome-network-displays-config.h"

static gchar *
nd_utf8_dup (const gchar *str)
{
  if (!str)
    str = "";

  if (g_utf8_validate (str, -1, NULL))
    return g_strdup (str);

  return g_utf8_make_valid (str, -1);
}

static GVariant *
build_execstart (const gchar *uuid,
                 const gchar *uri)
{
  /* ND_STREAM_BINARY runs a stream binary from a build tree. */
  const gchar *path = g_getenv ("ND_STREAM_BINARY");
  GVariantBuilder execstart_builder;
  GVariantBuilder command_builder;

  GVariant *execstart;

  if (!path || !*path)
    path = STREAM_BINARY_PATH;

  g_variant_builder_init (&execstart_builder, G_VARIANT_TYPE ("a(sasb)"));

  g_variant_builder_init (&command_builder, G_VARIANT_TYPE ("as"));
  g_variant_builder_add (&command_builder, "s", path);
  g_variant_builder_add (&command_builder, "s", uri);

  g_variant_builder_add (&execstart_builder, "(sasb)",
                         path,
                         &command_builder,
                         FALSE);

  execstart = g_variant_builder_end (&execstart_builder);

  return g_steal_pointer (&execstart);
}

static GVariant *
build_description (const gchar *name)
{
  g_autofree gchar *desc = g_strdup_printf ("GNOME Network Displays stream for %s", name);

  GVariant *description;

  description = g_variant_new_string (desc);

  return g_steal_pointer (&description);
}

static void
make_shortid (const gchar *uuid, gchar out[9])
{
  if (!uuid || strlen (uuid) < 8)
    memcpy (out, "deadbeef", 8);
  else
    memcpy (out, uuid, 8);
  out[8] = '\0';
}

/**
 * nd_stream_instance_from_unit_name:
 * @unit_name: a stream transient unit name
 *
 * Derives the per-stream D-Bus identity element from the unit name, so
 * that concurrent/overlapping streams for the same sink get distinct
 * bus names and object paths:
 *
 *   "network-displays-stream-<shortid>-<suffix>.service" → "<shortid>_<suffix>"
 *   "network-displays-stream-<shortid>.service"          → "<shortid>" (legacy)
 *
 * Returns: (transfer full) (nullable): the instance string, or %NULL if
 * @unit_name does not look like a stream unit.
 */
gchar *
nd_stream_instance_from_unit_name (const gchar *unit_name)
{
  const gchar *prefix = "network-displays-stream-";
  const gchar *p;
  const gchar *dot;
  gchar *instance;

  if (!unit_name || !g_str_has_prefix (unit_name, prefix))
    return NULL;

  p = unit_name + strlen (prefix);
  dot = strrchr (p, '.');
  if (!dot || dot <= p)
    return NULL;

  instance = g_strndup (p, dot - p);

  /* Bus name elements only allow [A-Za-z0-9_] */
  g_strdelimit (instance, "-", '_');

  return instance;
}

GVariant *
build_properties (const gchar *uuid,
                  const gchar *uri,
                  const gchar *display_name,
                  const gchar *ip_address,
                  const gchar *p2p_mac,
                  GPtrArray   *matches,
                  guint32      protocol,
                  const gchar *unit_name,
                  guint        width,
                  guint        height,
                  gdouble      frequency)
{
  GVariantBuilder properties_builder;
  GVariant *properties;
  GVariant *execstart;
  GVariant *description;
  GVariant *environment;
  gchar shortid[9];
  GPtrArray *env_array = g_ptr_array_new_with_free_func (g_free);

  g_variant_builder_init (&properties_builder, G_VARIANT_TYPE ("a(sv)"));

  execstart = build_execstart (uuid, uri);
  g_variant_builder_add (&properties_builder,
                         "(sv)",
                         "ExecStart",
                         execstart);

  description = build_description (display_name);
  g_variant_builder_add (&properties_builder,
                         "(sv)",
                         "Description",
                         description);

  g_autofree gchar *safe_name = nd_utf8_dup (display_name);
  g_autofree gchar *safe_ip   = nd_utf8_dup (ip_address);
  g_autofree gchar *safe_mac  = nd_utf8_dup (p2p_mac);

  make_shortid (uuid, shortid);

  /* Propagate debug logging to the stream process if enabled in daemon.
   * g_log_writer_default_would_drop() returns FALSE when debug messages
   * would be printed (i.e., G_MESSAGES_DEBUG includes our domain).
   * We check for G_LOG_LEVEL_DEBUG in "Gnd" domain since that's what the
   * daemon uses. */
  if (!g_log_writer_default_would_drop (G_LOG_LEVEL_DEBUG, "Gnd"))
    {
      /* A private directory: the dumps have fixed names. */
      g_autofree gchar *dot_dir = g_build_filename (g_get_user_runtime_dir (),
                                                    "gnome-network-displays", NULL);

      g_mkdir_with_parents (dot_dir, 0700);
      g_ptr_array_add (env_array,
                       g_strdup_printf ("GST_DEBUG_DUMP_DOT_DIR=%s", dot_dir));
      g_ptr_array_add (env_array,
                       g_strdup ("GST_DEBUG=*:3,nd*:5,wfd*:5,rtspclient:5,cc*:5,pw*:5"));
      g_ptr_array_add (env_array,
                       g_strdup ("G_MESSAGES_DEBUG=all"));
    }

  /* Forward the GND_* tunables (e.g. the A/V latency and skew knobs) into the
  * stream unit: its environment is built from scratch here, so anything set on
  * the daemon would otherwise silently not reach the process that streams. */
  {
    g_auto(GStrv) daemon_env = g_get_environ ();

    for (guint i = 0; daemon_env && daemon_env[i]; i++)
      if (g_str_has_prefix (daemon_env[i], "GND_"))
        g_ptr_array_add (env_array, g_strdup (daemon_env[i]));
  }

  g_ptr_array_add (env_array,
                   g_strdup_printf ("ND_STREAM_ID=%s", shortid));

  /* Per-instance D-Bus identity so re-streams to the same sink don't
   * collide on the stream process's bus name while the previous unit
   * is still deactivating. */
  g_autofree gchar *instance = nd_stream_instance_from_unit_name (unit_name);
  if (instance)
    g_ptr_array_add (env_array,
                     g_strdup_printf ("ND_STREAM_INSTANCE=%s", instance));

  g_ptr_array_add (env_array,
                   g_strdup_printf ("ND_DISPLAY_NAME=%s", safe_name));
  g_ptr_array_add (env_array,
                   g_strdup_printf ("ND_IP=%s", safe_ip));
  g_ptr_array_add (env_array,
                   g_strdup_printf ("ND_P2PMAC=%s", safe_mac));
  g_ptr_array_add (env_array,
                   g_strdup_printf ("ND_PROTOCOL=%u", protocol));

  /* The display's matches (tab-separated), so a daemon that finds this unit
   * again after a restart groups it with the same display. */
  if (matches && matches->len > 0)
    {
      g_autoptr(GStrvBuilder) tokens = g_strv_builder_new ();
      g_auto(GStrv) strv = NULL;
      g_autofree gchar *joined = NULL;

      for (guint i = 0; i < matches->len; i++)
        {
          g_autofree gchar *token = nd_utf8_dup (g_ptr_array_index (matches, i));

          if (token && *token && !strchr (token, '\t'))
            g_strv_builder_add (tokens, token);
        }
      strv = g_strv_builder_end (tokens);
      joined = g_strjoinv ("\t", strv);
      g_ptr_array_add (env_array, g_strdup_printf ("ND_MATCHES=%s", joined));
    }

  /* Resolution: 0 means auto (let sink decide) */
  g_ptr_array_add (env_array,
                   g_strdup_printf ("ND_WIDTH=%u", width));
  g_ptr_array_add (env_array,
                   g_strdup_printf ("ND_HEIGHT=%u", height));
  {
    gchar num[G_ASCII_DTOSTR_BUF_SIZE];

    /* Parsed with g_ascii_strtod, whatever the daemon's locale. */
    g_ptr_array_add (env_array,
                     g_strdup_printf ("ND_FREQUENCY=%s",
                                      g_ascii_formatd (num, sizeof num, "%.2f", frequency)));
  }

  g_ptr_array_add (env_array, NULL);

  environment = g_variant_new_strv ((const gchar * const *) env_array->pdata,
                                    env_array->len - 1);

  g_ptr_array_free (env_array, TRUE);

  g_variant_builder_add (&properties_builder,
                         "(sv)",
                         "Environment",
                         environment);

  /* A stream that failed exits non-zero; do not keep its unit around. */
  g_variant_builder_add (&properties_builder,
                         "(sv)",
                         "CollectMode",
                         g_variant_new_string ("inactive-or-failed"));


  properties = g_variant_builder_end (&properties_builder);

  return g_steal_pointer (&properties);
}

GVariant *
build_aux ()
{
  GVariantBuilder aux_builder;
  GVariant *aux;

  g_variant_builder_init (&aux_builder, G_VARIANT_TYPE ("a(sa(sv))"));
  aux = g_variant_builder_end (&aux_builder);

  return g_steal_pointer (&aux);
}

gchar *
nd_env_get_value (GStrv envp, const gchar *key)
{
  const gchar *val;

  if (!envp || !key || !*key)
    return NULL;

  val = g_environ_getenv (envp, key);

  return val ? nd_utf8_dup (val) : NULL;
}
