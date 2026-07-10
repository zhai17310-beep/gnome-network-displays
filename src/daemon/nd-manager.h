/* nd-manager.h
 *
 * Copyright 2023 Pedro Sader Azevedo <pedro.saderazevedo@proton.me>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <glib-object.h>
#include "nd-provider.h"
#include "nd-meta-provider.h"
#include "nd-nm-device-registry.h"
#include "daemon/nd-config.h"
#include "daemon/nd-live-provider.h"

#ifdef HAVE_AVAHI
#include "nd-cc-provider.h"
#include "nd-wfd-mice-provider.h"
#include "nd-ap-provider.h"
#endif

G_BEGIN_DECLS

#define ND_TYPE_MANAGER (nd_manager_get_type ())
G_DECLARE_FINAL_TYPE (NdManager, nd_manager, ND, MANAGER, GObject)

NdManager * nd_manager_new (NdProvider * provider);

void nd_manager_set_live_provider (NdManager      *manager,
                                   NdLiveProvider *live_provider);

void nd_manager_set_meta_provider (NdManager      *manager,
                                   NdMetaProvider *meta_provider);

void nd_manager_set_nm_device_registry (NdManager          *manager,
                                        NdNMDeviceRegistry *registry);

void nd_manager_set_config (NdManager *manager,
                            NdConfig  *config);

#ifdef HAVE_AVAHI
void nd_manager_set_avahi_providers (NdManager         *manager,
                                     NdCCProvider      *cc_provider,
                                     NdWFDMiceProvider *mice_provider,
                                     NdApProvider      *ap_provider);
#endif

G_END_DECLS
