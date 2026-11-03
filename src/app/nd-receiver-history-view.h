/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 Steve Sharpe
 */

#pragma once

#include <adwaita.h>
#include "nd-receiver-history.h"

G_BEGIN_DECLS

GtkWidget *nd_receiver_history_view_new (NdReceiverHistory *history,
                                         GtkWindow         *parent);

G_END_DECLS
