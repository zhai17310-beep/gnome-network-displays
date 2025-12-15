#include <gio/gio.h>
#include <glib-object.h>

GVariant *build_properties (const gchar *uuid,
                            const gchar *uri,
                            const gchar *display_name,
                            const gchar *ip_address,
                            const gchar *p2p_mac,
                            guint32      protocol,
                            guint        width,
                            guint        height,
                            gdouble      frequency);
GVariant * build_aux ();

gchar * nd_env_get_value (GStrv        envp,
                          const gchar *key);
