/* ap-pairing.h — AirPlay 2 / HomeKit pair-setup + pair-verify
 *
 * Drives the pairing handshake over an ApRtspClient using the SRP,
 * TLV8 and crypto primitives: a persistent HomeKit pair-setup with the code the
 * receiver shows, and pair-verify with the identity that pair-setup produced.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <glib.h>
#include "ap-rtsp-client.h"

G_BEGIN_DECLS

typedef struct _ApPairing ApPairing;

/* Called once when pairing completes. On success, @shared_secret (length
 * @ss_len) is the SRP/ECDH session key from which the control cipher is
 * derived; it is owned by the pairing object and only valid for the call. */
typedef void (*ApPairDoneFunc) (gpointer      user_data,
                                gboolean      ok,
                                const guint8 *shared_secret,
                                gsize         ss_len,
                                const gchar  *error);

ApPairing *ap_pairing_new (ApRtspClient *rtsp);
void ap_pairing_free (ApPairing *self);

/* Begin pair-setup: runs /pair-pin-start (so the receiver shows its code),
 * holds after M2 on the same connection, and resumes when
 * ap_pairing_provide_pin() supplies the code that was read off the screen. */
void ap_pairing_start (ApPairing     *self,
                       ApPairDoneFunc done,
                       gpointer       user_data);

/* Supply the on-screen PIN to a pair-setup, before or after M2. Resumes on the
 * same RTSP connection so the receiver's session-bound code is still valid. */
void ap_pairing_provide_pin (ApPairing   *self,
                             const gchar *pin);

/* TRUE when @error (as delivered to an ApPairDoneFunc / the session error
 * callback) is the failure a receiver returns when it no longer recognizes our
 * controller identity, i.e. a pair-verify/-setup Authentication rejection. Lets
 * a caller tell an identity rejection (retry with a fresh pair-setup) apart from
 * a transport/protocol failure without matching on the message text itself. */
gboolean ap_pairing_error_is_auth (const gchar *error);

/* Persistent controller identity established by a successful HomeKit pair-setup.
 * Store it after the first pairing ("First Time Only" receivers keep the matching
 * accessory record); on later connections skip pair-setup entirely and
 * re-authenticate with ap_pairing_start_verify() — no on-screen code. */
typedef struct
{
  gchar    device_id[64];        /* our controller pairing id */
  guint8   ltsk[64];             /* our long-term Ed25519 private (seed||pub) */
  guint8   ltpk[32];             /* our long-term Ed25519 public */
  guint8   acc_ltpk[32];         /* accessory long-term public, learned in M6 */
  gboolean valid;
} ApPairIdentity;

/* Copy the identity out of a pairing that completed a full HomeKit pair-setup. */
void ap_pairing_export_identity (ApPairing      *self,
                                 ApPairIdentity *out);

/* Re-authenticate a previously paired receiver using a stored identity: runs only
 * pair-verify (X25519 ECDH + Ed25519), no pair-setup and no code. On success the
 * done callback receives the pair-verify ECDH secret, exactly as after a full
 * persistent pairing. */
void ap_pairing_start_verify (ApPairing            *self,
                              const ApPairIdentity *id,
                              ApPairDoneFunc        done,
                              gpointer              user_data);

G_END_DECLS
