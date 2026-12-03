#pragma once

#include <gtk/gtk.h>
#include <adwaita.h>
#include "gnome-network-displays-config.h"

G_BEGIN_DECLS

#define ND_TYPE_CLIENT (nd_client_get_type ())
G_DECLARE_FINAL_TYPE (NdClient, nd_client, ND, CLIENT, AdwApplicationWindow)

NdClient *nd_client_new (AdwApplication * app);

G_END_DECLS
