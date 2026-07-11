/* ap-pairing.c — AirPlay 2 / HomeKit pair-setup and pair-verify
 *
 * Implements the HomeKit persistent pair-setup (SRP-6a M1..M4 with the code
 * the receiver shows, then the long-term key exchange M5/M6) and pair-verify
 * state machines on the GND crypto/TLV/RTSP stack.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <string.h>
#include <unistd.h>
#include "ap-pairing.h"
#include "ap-srp.h"
#include "ap-tlv.h"
#include "ap-crypto.h"

#define AP_PAIR_BUFSIZE 1024

/* The exact error a receiver's Authentication TLV maps to. Kept as a single
 * definition so ap_pairing_error_is_auth() can recognize it without the
 * caller having to match on the wording. */
#define AP_PAIR_ERR_AUTHENTICATION "device rejected the setup code (authentication)"

struct _ApPairing
{
  ApRtspClient   *rtsp;       /* borrowed */
  gboolean        in_setup;   /* pair-setup, as opposed to pair-verify */
  gchar          *pin;        /* NULL until the code is supplied */

  struct SRPUser *srp;
  guint8          pkB[512];
  gsize           pkB_len;
  guint8          salt[64];
  gsize           salt_len;
  guint8          shared_secret[64]; /* SRP session key K (encrypts M5/M6) */
  gsize           shared_secret_len;

  /* persistent (HomeKit) pairing + pair-verify state */
  gchar         *device_id;                                  /* our controller pairing id (UUID) */
  guint8         ltsk[AP_ED25519_PRIVATE_KEY_LENGTH];        /* our long-term Ed25519 (seed||pub) */
  guint8         ltpk[AP_ED25519_PUBLIC_KEY_LENGTH];
  guint8         acc_ltpk[AP_ED25519_PUBLIC_KEY_LENGTH];     /* accessory LTPK, learned in M6 */
  guint8         eph_priv[AP_X25519_KEY_LENGTH];             /* pair-verify ephemeral X25519 */
  guint8         eph_pub[AP_X25519_KEY_LENGTH];
  guint8         acc_eph_pub[AP_X25519_KEY_LENGTH];
  guint8         ecdh[AP_X25519_KEY_LENGTH];                 /* pair-verify shared secret (video key source) */

  GHashTable    *headers;
  ApPairDoneFunc done;
  gpointer       user_data;
  gboolean       finished;
  gboolean       awaiting_pin;      /* holding after M2 until the on-screen PIN is supplied */
};

static void send_setup1 (ApPairing *self);        /* pair-setup M1 */
static void send_setup2 (ApPairing *self);        /* pair-setup M3 (SRP, needs PIN) */
static void send_setup3 (ApPairing *self);        /* pair-setup M5 (persistent) */
static void setup3_reply (gpointer      u,
                          int           status,
                          GHashTable   *h,
                          const guint8 *body,
                          gsize         len);
static void send_verify1 (ApPairing *self);       /* pair-verify M1 */
static void verify1_reply (gpointer      u,
                           int           status,
                           GHashTable   *h,
                           const guint8 *body,
                           gsize         len);
static void verify2_reply (gpointer      u,
                           int           status,
                           GHashTable   *h,
                           const guint8 *body,
                           gsize         len);

static void setup1_reply (gpointer      u,
                          int           status,
                          GHashTable   *h,
                          const guint8 *body,
                          gsize         len);
static void setup2_reply (gpointer      u,
                          int           status,
                          GHashTable   *h,
                          const guint8 *body,
                          gsize         len);

ApPairing *
ap_pairing_new (ApRtspClient *rtsp)
{
  ApPairing *self = g_new0 (ApPairing, 1);

  self->rtsp = rtsp;
  self->headers = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  g_hash_table_insert (self->headers, g_strdup ("User-Agent"), g_strdup ("AirPlay/381.13"));
  g_hash_table_insert (self->headers, g_strdup ("Connection"), g_strdup ("keep-alive"));
  return self;
}

void
ap_pairing_free (ApPairing *self)
{
  if (!self)
    return;
  if (self->srp)
    srp_user_free (self->srp);
  if (self->headers)
    g_hash_table_unref (self->headers);
  explicit_bzero (self->shared_secret, sizeof (self->shared_secret));
  explicit_bzero (self->ecdh, sizeof (self->ecdh));
  explicit_bzero (self->ltsk, sizeof (self->ltsk));
  explicit_bzero (self->eph_priv, sizeof (self->eph_priv));
  g_free (self->device_id);
  g_free (self->pin);
  g_free (self);
}

static void
finish (ApPairing *self, gboolean ok, const gchar *err)
{
  if (self->finished)
    return;
  self->finished = TRUE;
  /* Pairing completes after pair-verify with the per-session X25519 ECDH
   * secret (the mirror video key derives from it). */
  if (self->done)
    self->done (self->user_data, ok, ok ? self->ecdh : NULL, ok ? sizeof (self->ecdh) : 0, err);
}

/* Parse a TLV8 response body, failing on a device Error item. */
static tlv_values_t *
parse_response (const guint8 *body, gsize len, const gchar **err)
{
  tlv_values_t *r = tlv_new ();
  tlv_t *e;

  if (!r)
    {
      *err = "out of memory";
      return NULL;
    }
  if (!body || tlv_parse (body, len, r) < 0)
    {
      tlv_free (r);
      *err = "malformed TLV response";
      return NULL;
    }
  if ((e = tlv_get_value (r, AP2_TLVType_Error)) != NULL)
    {
      guint8 code = (e->size >= 1) ? e->value[0] : 0;
      tlv_free (r);
      *err = (code == AP2_TLVError_Authentication) ?
             AP_PAIR_ERR_AUTHENTICATION :
             "device returned a pairing error";
      return NULL;
    }
  return r;
}

/* /pair-pin-start: ask the receiver to DISPLAY its PIN on screen before we begin
 * the SRP handshake. This is the trigger an iOS device sends for persistent PIN
 * pairing; without it a "first time only" receiver (e.g. the receiver) computes the
 * SRP verifier and answers M2 but never shows the code. Empty body. */
static void
pin_start_reply (gpointer u, int status, GHashTable *h, const guint8 *body, gsize len)
{
  ApPairing *self = u;

  (void) h;
  (void) body;
  (void) len;
  /* Some receivers answer 200, others 470 (no display) — proceed either way;
   * the code display is a side effect and pair-setup is what actually matters. */
  if (status != 200)
    g_debug ("ApPairing: pair-pin-start returned %d (continuing to pair-setup anyway)", status);
  send_setup1 (self);
}

static void
send_pin_start (ApPairing *self)
{
  ap_rtsp_client_request (self->rtsp, "POST", "/pair-pin-start", self->headers,
                          "application/octet-stream", NULL, 0, pin_start_reply, self);
}

/* M1: request salt + server SRP public key. */
static void
send_setup1 (ApPairing *self)
{
  tlv_values_t *req = tlv_new ();
  guint8 state = 0x01, method = 0x00;
  guint8 buf[AP_PAIR_BUFSIZE];
  gsize buflen = sizeof (buf);

  tlv_add_value (req, AP2_TLVType_State, &state, 1);
  tlv_add_value (req, AP2_TLVType_Method, &method, 1);

  if (tlv_format (req, buf, &buflen) < 0)
    {
      tlv_free (req);
      finish (self, FALSE, "tlv_format M1");
      return;
    }
  tlv_free (req);

  ap_rtsp_client_request (self->rtsp, "POST", "/pair-setup", self->headers,
                          "application/octet-stream", buf, buflen, setup1_reply, self);
}

/* M2 -> M3: compute the SRP client public key A and proof M1, send them. */
static void
setup1_reply (gpointer u, int status, GHashTable *h, const guint8 *body, gsize len)
{
  ApPairing *self = u;
  const gchar *err = NULL;
  tlv_values_t *r;
  tlv_t *pk, *salt;

  if (status != 200)
    {
      finish (self, FALSE, "pair-setup M2: HTTP status != 200");
      return;
    }
  if ((r = parse_response (body, len, &err)) == NULL)
    {
      finish (self, FALSE, err);
      return;
    }

  pk = tlv_get_value (r, AP2_TLVType_PublicKey);
  salt = tlv_get_value (r, AP2_TLVType_Salt);
  if (!pk || !salt || pk->size == 0 || pk->size > sizeof (self->pkB) ||
      salt->size == 0 || salt->size > sizeof (self->salt))
    {
      tlv_free (r);
      finish (self, FALSE, "pair-setup M2: missing/invalid salt or public key");
      return;
    }
  memcpy (self->pkB, pk->value, pk->size);
  self->pkB_len = pk->size;
  memcpy (self->salt, salt->value, salt->size);
  self->salt_len = salt->size;
  tlv_free (r);

  /* Without the code yet, hold after M2: keep this same RTSP connection open
   * so the receiver's on-screen PIN stays valid — the code is bound to this
   * pairing session, so it must be consumed on the very connection that
   * produced it. ap_pairing_provide_pin() resumes with send_setup2() below. */
  if (self->pin == NULL)
    {
      g_debug ("ApPairing: pair-setup M2 received; holding for the PIN shown on the receiver");
      self->awaiting_pin = TRUE;
      return;
    }

  send_setup2 (self);
}

/* M3: with the PIN now known, run SRP to produce the client public key A and the
 * client proof, and send them. Split out from setup1_reply so a deferred PIN
 * (read off the receiver's screen) can resume the same pairing session. */
static void
send_setup2 (ApPairing *self)
{
  const gchar *uname;
  const guint8 *pkA, *M1;
  int pkA_len, M1_len;
  tlv_values_t *req;
  guint8 state = 0x03, buf[AP_PAIR_BUFSIZE];
  gsize buflen = sizeof (buf);

  self->awaiting_pin = FALSE;
  self->srp = srp_user_new (SRP_SHA512, SRP_NG_3072, AP_SRP_USER_NAME,
                            (const guint8 *) self->pin, strlen (self->pin), 0, 0);
  if (!self->srp)
    {
      finish (self, FALSE, "SRP init failed");
      return;
    }

  srp_user_start_authentication (self->srp, &uname, &pkA, &pkA_len);
  srp_user_process_challenge (self->srp, self->salt, self->salt_len,
                              self->pkB, self->pkB_len, &M1, &M1_len);
  if (!M1 || M1_len == 0)
    {
      /* Degenerate server key (B mod N == 0) or SRP failure. */
      finish (self, FALSE, "SRP produced no proof (degenerate server key?)");
      return;
    }

  req = tlv_new ();
  tlv_add_value (req, AP2_TLVType_State, &state, 1);
  tlv_add_value (req, AP2_TLVType_PublicKey, pkA, pkA_len);
  tlv_add_value (req, AP2_TLVType_Proof, M1, M1_len);
  if (tlv_format (req, buf, &buflen) < 0)
    {
      tlv_free (req);
      finish (self, FALSE, "tlv_format M3");
      return;
    }
  tlv_free (req);

  g_debug ("ApPairing: pair-setup M3 sent (%zu bytes), awaiting M4", buflen);
  ap_rtsp_client_request (self->rtsp, "POST", "/pair-setup", self->headers,
                          "application/octet-stream", buf, buflen, setup2_reply, self);
}

/* Supply the PIN read off the receiver's screen: resume a pairing holding
 * after M2, or, typed before M2 arrived, let setup1_reply go straight on with
 * it. No-op unless the pairing waits for a PIN. */
void
ap_pairing_provide_pin (ApPairing *self, const gchar *pin)
{
  g_return_if_fail (self != NULL);
  if (!self->in_setup || self->pin != NULL)
    {
      g_debug ("ApPairing: provide_pin ignored — not awaiting a PIN");
      return;
    }
  self->pin = g_strdup (pin && *pin ? pin : "0000");
  if (!self->awaiting_pin)
    return;
  g_debug ("ApPairing: resuming pair-setup with the PIN");
  send_setup2 (self);
}

gboolean
ap_pairing_error_is_auth (const gchar *error)
{
  return g_strcmp0 (error, AP_PAIR_ERR_AUTHENTICATION) == 0;
}

/* M4: verify the server proof; on success the SRP session key is the shared
 * secret. Its verification proves both peers derived the same key (i.e. the
 * receiver knew the PIN) - the whole point of SRP mutual auth. */
static void
setup2_reply (gpointer u, int status, GHashTable *h, const guint8 *body, gsize len)
{
  ApPairing *self = u;
  const gchar *err = NULL;
  tlv_values_t *r;
  tlv_t *proof;
  const guint8 *sk;
  int klen;

  g_debug ("ApPairing: pair-setup M4 reply received (status=%d, %zu bytes)", status, len);
  if (status != 200)
    {
      finish (self, FALSE, "pair-setup M4: HTTP status != 200");
      return;
    }
  if ((r = parse_response (body, len, &err)) == NULL)
    {
      finish (self, FALSE, err);
      return;
    }

  proof = tlv_get_value (r, AP2_TLVType_Proof);
  if (!proof || proof->size != 64)
    {
      tlv_free (r);
      finish (self, FALSE, "pair-setup M4: missing/invalid server proof");
      return;
    }
  srp_user_verify_session (self->srp, proof->value);
  tlv_free (r);

  if (!srp_user_is_authenticated (self->srp))
    {
      finish (self, FALSE, "pair-setup M4: server proof did not verify");
      return;
    }

  sk = srp_user_get_session_key (self->srp, &klen);
  if (!sk || klen <= 0 || klen > (int) sizeof (self->shared_secret))
    {
      finish (self, FALSE, "invalid SRP session key");
      return;
    }
  memcpy (self->shared_secret, sk, klen);
  self->shared_secret_len = klen;

  send_setup3 (self);                             /* exchange long-term keys (M5/M6) */
}

/* ---- persistent (HomeKit) pair-setup M5/M6 + pair-verify M1..M4 ----
 * All nonces are 12 bytes: 4 zero bytes || the 8-char ASCII label. */

static void send_verify1 (ApPairing *self);

/* Pair-setup M5: send our long-term Ed25519 identity, encrypted under the SRP key. */
static void
send_setup3 (ApPairing *self)
{
  guint8 session_key[32], sign_key[32], device_info[256], signature[64];
  guint8 nonce[AP_NONCE_LENGTH] = { 0 }, tag[AP_AUTHTAG_LENGTH];
  guint8 inner[512], enc[600], req[AP_PAIR_BUFSIZE];
  gsize inner_len = sizeof (inner), req_len = sizeof (req), di, id_len = strlen (self->device_id);
  guint8 state = 0x05;
  tlv_values_t *itlv, *rtlv;

  if (ap_hkdf_extract_expand (session_key, sizeof session_key, self->shared_secret,
                              self->shared_secret_len, AP_PAIR_SETUP_ENC_SALT, AP_PAIR_SETUP_ENC_INFO) < 0 ||
      ap_hkdf_extract_expand (sign_key, sizeof sign_key, self->shared_secret,
                              self->shared_secret_len, AP_PAIR_SETUP_CONTROLLER_SIGN_SALT,
                              AP_PAIR_SETUP_CONTROLLER_SIGN_INFO) < 0)
    {
      finish (self, FALSE, "pair-setup M5: hkdf failed");
      return;
    }
  memcpy (device_info, sign_key, 32);
  di = 32;
  memcpy (device_info + di, self->device_id, id_len);
  di += id_len;
  memcpy (device_info + di, self->ltpk, 32);
  di += 32;
  if (ap_ed25519_sign (signature, device_info, di, self->ltsk) < 0)
    {
      finish (self, FALSE, "pair-setup M5: sign failed");
      return;
    }
  itlv = tlv_new ();
  tlv_add_value (itlv, AP2_TLVType_Identifier, (const guint8 *) self->device_id, id_len);
  tlv_add_value (itlv, AP2_TLVType_PublicKey, self->ltpk, 32);
  tlv_add_value (itlv, AP2_TLVType_Signature, signature, 64);
  if (tlv_format (itlv, inner, &inner_len) < 0)
    {
      tlv_free (itlv);
      finish (self, FALSE, "M5 inner tlv");
      return;
    }
  tlv_free (itlv);

  memcpy (nonce + 4, "PS-Msg05", 8);
  if (ap_chacha20_poly1305_encrypt (enc, inner, inner_len, session_key, 32, NULL, 0, tag, sizeof tag, nonce) < 0)
    {
      finish (self, FALSE, "M5 encrypt failed");
      return;
    }
  memcpy (enc + inner_len, tag, sizeof tag);

  rtlv = tlv_new ();
  tlv_add_value (rtlv, AP2_TLVType_State, &state, 1);
  tlv_add_value (rtlv, AP2_TLVType_EncryptedData, enc, inner_len + sizeof tag);
  if (tlv_format (rtlv, req, &req_len) < 0)
    {
      tlv_free (rtlv);
      finish (self, FALSE, "M5 tlv");
      return;
    }
  tlv_free (rtlv);

  g_hash_table_insert (self->headers, g_strdup ("X-Apple-HKP"), g_strdup ("3"));
  g_debug ("ApPairing: pair-setup M5 sent (%zu bytes), awaiting M6", req_len);
  ap_rtsp_client_request (self->rtsp, "POST", "/pair-setup", self->headers,
                          "application/octet-stream", req, req_len, setup3_reply, self);
}

/* Pair-setup M6: verify + store the accessory's long-term key, then pair-verify. */
static void
setup3_reply (gpointer u, int status, GHashTable *h, const guint8 *body, gsize len)
{
  ApPairing *self = u;
  const gchar *err = NULL;
  tlv_values_t *r, *inner;
  tlv_t *enc, *acc_id, *acc_pk, *acc_sig;
  guint8 session_key[32], sign_key[32], dec[512], accessory_info[256];
  guint8 nonce[AP_NONCE_LENGTH] = { 0 };
  gsize dec_len, ai;

  g_debug ("ApPairing: pair-setup M6 reply received (status=%d, %zu bytes)", status, len);
  if (status != 200)
    {
      finish (self, FALSE, "pair-setup M6: HTTP status != 200");
      return;
    }
  if ((r = parse_response (body, len, &err)) == NULL)
    {
      finish (self, FALSE, err);
      return;
    }

  enc = tlv_get_value (r, AP2_TLVType_EncryptedData);
  if (!enc || enc->size <= AP_AUTHTAG_LENGTH)
    {
      tlv_free (r);
      finish (self, FALSE, "M6: no encrypted data");
      return;
    }
  if (ap_hkdf_extract_expand (session_key, sizeof session_key, self->shared_secret,
                              self->shared_secret_len, AP_PAIR_SETUP_ENC_SALT, AP_PAIR_SETUP_ENC_INFO) < 0)
    {
      tlv_free (r);
      finish (self, FALSE, "M6 hkdf");
      return;
    }
  dec_len = enc->size - AP_AUTHTAG_LENGTH;
  if (dec_len > sizeof dec)
    {
      tlv_free (r);
      finish (self, FALSE, "M6 too big");
      return;
    }
  memcpy (nonce + 4, "PS-Msg06", 8);
  if (ap_chacha20_poly1305_decrypt (dec, enc->value, dec_len, session_key, 32, NULL, 0,
                                    enc->value + dec_len, AP_AUTHTAG_LENGTH, nonce) < 0)
    {
      tlv_free (r);
      finish (self, FALSE, "M6 decrypt failed");
      return;
    }
  tlv_free (r);

  inner = tlv_new ();
  if (tlv_parse (dec, dec_len, inner) < 0)
    {
      tlv_free (inner);
      finish (self, FALSE, "M6 inner tlv");
      return;
    }
  acc_id = tlv_get_value (inner, AP2_TLVType_Identifier);
  acc_pk = tlv_get_value (inner, AP2_TLVType_PublicKey);
  acc_sig = tlv_get_value (inner, AP2_TLVType_Signature);
  if (!acc_id || !acc_pk || !acc_sig || acc_pk->size != 32 || acc_sig->size != 64 || acc_id->size > sizeof accessory_info - 64)
    {
      tlv_free (inner);
      finish (self, FALSE, "M6 missing accessory fields");
      return;
    }

  if (ap_hkdf_extract_expand (sign_key, sizeof sign_key, self->shared_secret,
                              self->shared_secret_len, AP_PAIR_SETUP_ACCESSORY_SIGN_SALT,
                              AP_PAIR_SETUP_ACCESSORY_SIGN_INFO) < 0)
    {
      tlv_free (inner);
      finish (self, FALSE, "M6 hkdf sign");
      return;
    }
  memcpy (accessory_info, sign_key, 32);
  ai = 32;
  memcpy (accessory_info + ai, acc_id->value, acc_id->size);
  ai += acc_id->size;
  memcpy (accessory_info + ai, acc_pk->value, 32);
  ai += 32;
  if (ap_ed25519_verify (acc_sig->value, accessory_info, ai, acc_pk->value) < 0)
    {
      tlv_free (inner);
      finish (self, FALSE, "M6 accessory signature invalid");
      return;
    }
  memcpy (self->acc_ltpk, acc_pk->value, 32);
  tlv_free (inner);

  send_verify1 (self);
}

/* Pair-verify M1: send our ephemeral X25519 public key. */
static void
send_verify1 (ApPairing *self)
{
  guint8 req[AP_PAIR_BUFSIZE];
  gsize req_len = sizeof (req);
  guint8 state = 0x01;
  tlv_values_t *rtlv;

  if (ap_x25519_keypair (self->eph_pub, self->eph_priv) < 0)
    {
      finish (self, FALSE, "verify1 x25519 keygen");
      return;
    }
  rtlv = tlv_new ();
  tlv_add_value (rtlv, AP2_TLVType_State, &state, 1);
  tlv_add_value (rtlv, AP2_TLVType_PublicKey, self->eph_pub, AP_X25519_KEY_LENGTH);
  if (tlv_format (rtlv, req, &req_len) < 0)
    {
      tlv_free (rtlv);
      finish (self, FALSE, "verify1 tlv");
      return;
    }
  tlv_free (rtlv);
  g_debug ("ApPairing: pair-verify M1 sent (%zu bytes), awaiting M2", req_len);
  ap_rtsp_client_request (self->rtsp, "POST", "/pair-verify", self->headers,
                          "application/octet-stream", req, req_len, verify1_reply, self);
}

/* Pair-verify M2 -> M3: ECDH, verify accessory sig, send our signed proof. */
static void
verify1_reply (gpointer u, int status, GHashTable *h, const guint8 *body, gsize len)
{
  ApPairing *self = u;
  const gchar *err = NULL;
  tlv_values_t *r, *inner, *itlv, *rtlv;
  tlv_t *pk, *enc, *dev_id, *sig;
  guint8 derived[32], dec[512], device_info[256], sig2[64];
  guint8 inner_buf[256], enc_out[300], req[AP_PAIR_BUFSIZE];
  guint8 nonce[AP_NONCE_LENGTH] = { 0 }, tag[AP_AUTHTAG_LENGTH];
  gsize dec_len, di, inner_len = sizeof (inner_buf), req_len = sizeof (req), id_len = strlen (self->device_id);

  g_debug ("ApPairing: pair-verify M2 reply received (status=%d, %zu bytes)", status, len);
  guint8 state3 = 0x03;

  if (status != 200)
    {
      finish (self, FALSE, "pair-verify M2: HTTP status != 200");
      return;
    }
  if ((r = parse_response (body, len, &err)) == NULL)
    {
      finish (self, FALSE, err);
      return;
    }

  pk = tlv_get_value (r, AP2_TLVType_PublicKey);
  enc = tlv_get_value (r, AP2_TLVType_EncryptedData);
  if (!pk || pk->size != AP_X25519_KEY_LENGTH || !enc || enc->size <= AP_AUTHTAG_LENGTH)
    {
      tlv_free (r);
      finish (self, FALSE, "M2 missing pubkey/encrypted");
      return;
    }
  memcpy (self->acc_eph_pub, pk->value, AP_X25519_KEY_LENGTH);

  if (ap_x25519_shared_secret (self->ecdh, self->eph_priv, self->acc_eph_pub) < 0)
    {
      tlv_free (r);
      finish (self, FALSE, "M2 x25519 shared secret");
      return;
    }
  if (ap_hkdf_extract_expand (derived, sizeof derived, self->ecdh, AP_X25519_KEY_LENGTH,
                              AP_PAIR_VERIFY_ENC_SALT, AP_PAIR_VERIFY_ENC_INFO) < 0)
    {
      tlv_free (r);
      finish (self, FALSE, "M2 hkdf");
      return;
    }

  dec_len = enc->size - AP_AUTHTAG_LENGTH;
  if (dec_len > sizeof dec)
    {
      tlv_free (r);
      finish (self, FALSE, "M2 too big");
      return;
    }
  memcpy (nonce + 4, "PV-Msg02", 8);
  if (ap_chacha20_poly1305_decrypt (dec, enc->value, dec_len, derived, 32, NULL, 0,
                                    enc->value + dec_len, AP_AUTHTAG_LENGTH, nonce) < 0)
    {
      tlv_free (r);
      finish (self, FALSE, "M2 decrypt failed");
      return;
    }
  tlv_free (r);

  inner = tlv_new ();
  if (tlv_parse (dec, dec_len, inner) < 0)
    {
      tlv_free (inner);
      finish (self, FALSE, "M2 inner tlv");
      return;
    }
  dev_id = tlv_get_value (inner, AP2_TLVType_Identifier);
  sig = tlv_get_value (inner, AP2_TLVType_Signature);
  if (!dev_id || !sig || sig->size != 64 || dev_id->size > sizeof device_info - 64)
    {
      tlv_free (inner);
      finish (self, FALSE, "M2 missing id/sig");
      return;
    }
  /* accessory signed: acc_eph || id || our_eph, verified with acc_ltpk */
  memcpy (device_info, self->acc_eph_pub, 32);
  di = 32;
  memcpy (device_info + di, dev_id->value, dev_id->size);
  di += dev_id->size;
  memcpy (device_info + di, self->eph_pub, 32);
  di += 32;
  if (ap_ed25519_verify (sig->value, device_info, di, self->acc_ltpk) < 0)
    {
      tlv_free (inner);
      finish (self, FALSE, "M2 accessory signature invalid");
      return;
    }
  tlv_free (inner);

  /* M3: sign our_eph || our_id || acc_eph, encrypt (PV-Msg03). */
  memcpy (device_info, self->eph_pub, 32);
  di = 32;
  memcpy (device_info + di, self->device_id, id_len);
  di += id_len;
  memcpy (device_info + di, self->acc_eph_pub, 32);
  di += 32;
  if (ap_ed25519_sign (sig2, device_info, di, self->ltsk) < 0)
    {
      finish (self, FALSE, "M3 sign");
      return;
    }
  itlv = tlv_new ();
  tlv_add_value (itlv, AP2_TLVType_Identifier, (const guint8 *) self->device_id, id_len);
  tlv_add_value (itlv, AP2_TLVType_Signature, sig2, 64);
  if (tlv_format (itlv, inner_buf, &inner_len) < 0)
    {
      tlv_free (itlv);
      finish (self, FALSE, "M3 inner tlv");
      return;
    }
  tlv_free (itlv);
  memcpy (nonce + 4, "PV-Msg03", 8);
  if (ap_chacha20_poly1305_encrypt (enc_out, inner_buf, inner_len, derived, 32, NULL, 0, tag, sizeof tag, nonce) < 0)
    {
      finish (self, FALSE, "M3 encrypt");
      return;
    }
  memcpy (enc_out + inner_len, tag, sizeof tag);
  rtlv = tlv_new ();
  tlv_add_value (rtlv, AP2_TLVType_State, &state3, 1);
  tlv_add_value (rtlv, AP2_TLVType_EncryptedData, enc_out, inner_len + sizeof tag);
  if (tlv_format (rtlv, req, &req_len) < 0)
    {
      tlv_free (rtlv);
      finish (self, FALSE, "M3 tlv");
      return;
    }
  tlv_free (rtlv);
  g_debug ("ApPairing: pair-verify M3 sent (%zu bytes), awaiting M4", req_len);
  ap_rtsp_client_request (self->rtsp, "POST", "/pair-verify", self->headers,
                          "application/octet-stream", req, req_len, verify2_reply, self);
}

/* Pair-verify M4: success -> the ECDH secret is the session secret. */
static void
verify2_reply (gpointer u, int status, GHashTable *h, const guint8 *body, gsize len)
{
  ApPairing *self = u;
  const gchar *err = NULL;
  tlv_values_t *r;

  g_debug ("ApPairing: pair-verify M4 reply received (status=%d, %zu bytes)", status, len);
  if (status != 200)
    {
      finish (self, FALSE, "pair-verify M4: HTTP status != 200");
      return;
    }
  if ((r = parse_response (body, len, &err)) == NULL)
    {
      finish (self, FALSE, err);
      return;
    }
  tlv_free (r);
  finish (self, TRUE, NULL);        /* returns self->ecdh as the shared secret */
}

/* Our controller pairing id, stable per user and machine: re-pairing a receiver
 * replaces our record on it rather than adding one, and other users or machines
 * don't overwrite it. Keyed off machine-id so that is not disclosed. */
static gchar *
controller_id (void)
{
  g_autofree gchar *machine_id = NULL;
  g_autofree gchar *msg = NULL;

  g_autoptr(GHmac) hmac = NULL;
  guint8 d[32];
  gsize len = sizeof (d);

  if (!g_file_get_contents ("/etc/machine-id", &machine_id, NULL, NULL) ||
      !*g_strstrip (machine_id))
    return g_uuid_string_random ();

  hmac = g_hmac_new (G_CHECKSUM_SHA256, (const guchar *) machine_id, strlen (machine_id));
  msg = g_strdup_printf ("gnome-network-displays airplay-controller %u", (guint) getuid ());
  g_hmac_update (hmac, (const guchar *) msg, -1);
  g_hmac_get_digest (hmac, d, &len);

  /* RFC 9562 UUIDv8 */
  d[6] = (d[6] & 0x0f) | 0x80;
  d[8] = (d[8] & 0x3f) | 0x80;
  return g_strdup_printf ("%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                          d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7],
                          d[8], d[9], d[10], d[11], d[12], d[13], d[14], d[15]);
}

void
ap_pairing_start (ApPairing *self, ApPairDoneFunc done, gpointer user_data)
{
  self->in_setup = TRUE;
  self->done = done;
  self->user_data = user_data;

  /* Persistent pairing needs a stable controller identity: a pairing id and a
   * long-term Ed25519 key pair, exchanged in M5/M6 and used to sign the
   * pair-verify handshake. */
  self->device_id = controller_id ();
  if (ap_ed25519_keypair (self->ltpk, self->ltsk) < 0)
    {
      finish (self, FALSE, "ed25519 keypair");
      return;
    }

  /* HomeKit pairing protocol selector: persistent pairing. */
  g_hash_table_insert (self->headers, g_strdup ("X-Apple-HKP"), g_strdup ("3"));

  /* Ask the receiver to display its code first. */
  send_pin_start (self);
}

void
ap_pairing_export_identity (ApPairing *self, ApPairIdentity *out)
{
  g_return_if_fail (self != NULL && out != NULL);
  memset (out, 0, sizeof (*out));
  if (self->device_id)
    g_strlcpy (out->device_id, self->device_id, sizeof (out->device_id));
  memcpy (out->ltsk, self->ltsk, sizeof (out->ltsk));
  memcpy (out->ltpk, self->ltpk, sizeof (out->ltpk));
  memcpy (out->acc_ltpk, self->acc_ltpk, sizeof (out->acc_ltpk));
  out->valid = TRUE;
}

void
ap_pairing_start_verify (ApPairing *self, const ApPairIdentity *id,
                         ApPairDoneFunc done, gpointer user_data)
{
  g_return_if_fail (self != NULL && id != NULL && id->valid);
  self->done = done;
  self->user_data = user_data;

  self->device_id = g_strndup (id->device_id, sizeof (id->device_id));
  memcpy (self->ltsk, id->ltsk, sizeof (self->ltsk));
  memcpy (self->ltpk, id->ltpk, sizeof (self->ltpk));
  memcpy (self->acc_ltpk, id->acc_ltpk, sizeof (self->acc_ltpk));

  g_hash_table_insert (self->headers, g_strdup ("X-Apple-HKP"), g_strdup ("3"));
  /* Skip pair-setup M1..M6 entirely; the accessory already holds our LTPK. */
  send_verify1 (self);
}
