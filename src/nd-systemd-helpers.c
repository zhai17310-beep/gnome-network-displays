#include <gio/gio.h>
#include <glib-object.h>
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
  const gchar *path = STREAM_BINARY_PATH;
  GVariantBuilder execstart_builder;
  GVariantBuilder command_builder;

  GVariant *execstart;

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

GVariant *
build_properties (const gchar *uuid,
                  const gchar *uri,
                  const gchar *display_name,
                  const gchar *ip_address,
                  const gchar *p2p_mac,
                  guint32      protocol,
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

  if (g_log_get_debug_enabled ())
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

  g_ptr_array_add (env_array,
                   g_strdup_printf ("ND_STREAM_ID=%s", shortid));
  g_ptr_array_add (env_array,
                   g_strdup_printf ("ND_DISPLAY_NAME=%s", safe_name));
  g_ptr_array_add (env_array,
                   g_strdup_printf ("ND_IP=%s", safe_ip));
  g_ptr_array_add (env_array,
                   g_strdup_printf ("ND_P2PMAC=%s", safe_mac));
  g_ptr_array_add (env_array,
                   g_strdup_printf ("ND_PROTOCOL=%u", protocol));

  /* Resolution: 0 means auto (let sink decide) */
  g_ptr_array_add (env_array,
                   g_strdup_printf ("ND_WIDTH=%u", width));
  g_ptr_array_add (env_array,
                   g_strdup_printf ("ND_HEIGHT=%u", height));
  g_ptr_array_add (env_array,
                   g_strdup_printf ("ND_FREQUENCY=%.2f", frequency));

  g_ptr_array_add (env_array, NULL);

  environment = g_variant_new_strv ((const gchar * const *) env_array->pdata,
                                    env_array->len - 1);

  g_ptr_array_free (env_array, TRUE);

  g_variant_builder_add (&properties_builder,
                         "(sv)",
                         "Environment",
                         environment);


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
  if (!envp || !key || !*key)
    return NULL;

  gsize key_len = strlen (key);

  for (gchar **p = envp; *p; p++)
    {
      const gchar *entry = *p;
      if (g_str_has_prefix (entry, key) && entry[key_len] == '=')
        {
          const gchar *val = entry + key_len + 1;
          return nd_utf8_dup (val);
        }
    }

  return NULL;
}
