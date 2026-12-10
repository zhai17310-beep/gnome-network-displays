/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <glib-object.h>

G_BEGIN_DECLS

/* Re-emits every @signal_name emission on @emitter
 * as the signal of the same name and signature on @target,
 * synchronously on the emitting thread, and passes its return value back.
 * @target is held weakly: an emission holds it only while it runs,
 * and returns the signal's default value once @target is gone.
 * That reference is dropped on the thread-default main context
 * of the thread that connects,
 * so an emission never finalizes @target on another thread.
 * @target is the handler data:
 * disconnect with g_signal_handlers_disconnect_by_data (emitter, target). */
gulong nd_signal_relay_connect (GObject     *emitter,
                                const gchar *signal_name,
                                GObject     *target);

G_END_DECLS
