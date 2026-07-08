/* ap-srp.c — SRP-6a client (user side) for AirPlay 2 / HomeKit pairing.
 *
 * Implemented from SRP-6a, RFC 5054 (SRP for TLS, incl. the 2048/3072-bit
 * groups in Appendix A and the PAD() left-pad-to-len(N) rule) + RFC 2945.
 * CLIENT (user) side only.
 *
 * The receiver drives HKP-4 transient pair-setup with SHA-512 over the 3072-bit
 * group and the identity "Pair-Setup". This module produces the client public
 * value A (M3), verifies the salt/B challenge, derives the shared key K and the
 * proof M1, and checks the server proof M2. All modular arithmetic runs on GMP;
 * SHA-1/SHA-512 come from nettle; the ephemeral secret is drawn with
 * getrandom(2). Every value that feeds a hash follows the RFC 5054 PAD() rule:
 * the multi-precision operands of k and u are left-zero-padded to len(N) before
 * hashing, which Apple receivers require.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/random.h>

#include <gmp.h>
#include <nettle/sha1.h>
#include <nettle/sha2.h>
#include <nettle/memops.h>

#include <glib.h>

#include "ap-srp.h"

/* Widest digest we emit (SHA-512). SHA-1 uses only the first 20 bytes. */
#define SRP_MAX_DIGEST 64

/* -------------------------------------------------------------------------
 * Message digest: a thin selector over nettle's SHA-1 / SHA-512 so the SRP
 * math can stay hash-agnostic.
 * ------------------------------------------------------------------------- */

typedef struct
{
  SRP_HashAlgorithm alg;
  union
  {
    struct sha1_ctx   sha1;
    struct sha512_ctx sha512;
  } state;
} md_ctx;

static int
digest_bytes (SRP_HashAlgorithm alg)
{
  return alg == SRP_SHA1 ? SHA1_DIGEST_SIZE : SHA512_DIGEST_SIZE;
}

static void
md_start (md_ctx *m, SRP_HashAlgorithm alg)
{
  m->alg = alg;
  if (alg == SRP_SHA1)
    sha1_init (&m->state.sha1);
  else
    sha512_init (&m->state.sha512);
}

static void
md_feed (md_ctx *m, const void *data, size_t len)
{
  const uint8_t *p = (const uint8_t *) data;

  if (m->alg == SRP_SHA1)
    sha1_update (&m->state.sha1, len, p);
  else
    sha512_update (&m->state.sha512, len, p);
}

static void
md_finish (md_ctx *m, uint8_t *out)
{
  if (m->alg == SRP_SHA1)
    sha1_digest (&m->state.sha1, SHA1_DIGEST_SIZE, out);
  else
    sha512_digest (&m->state.sha512, SHA512_DIGEST_SIZE, out);
}

/* -------------------------------------------------------------------------
 * GMP <-> byte-string helpers. All SRP values travel big-endian; a bare mpz
 * exports in its minimal length, matching what peers put on the wire.
 * ------------------------------------------------------------------------- */

/* Minimal big-endian byte length of v (0 for a zero value). */
static size_t
bn_bytes (const mpz_t v)
{
  if (mpz_sgn (v) == 0)
    return 0;
  return (mpz_sizeinbase (v, 2) + 7) / 8;
}

/* Serialise v big-endian, minimal length, into dst; returns bytes written. */
static size_t
bn_to_be (const mpz_t v, uint8_t *dst)
{
  size_t written = 0;

  if (mpz_sgn (v) == 0)
    return 0;
  mpz_export (dst, &written, 1, 1, 1, 0, v);
  return written;
}

/* Parse a big-endian byte string into v. */
static void
bn_from_be (mpz_t v, const uint8_t *src, size_t len)
{
  mpz_import (v, len, 1, 1, 1, 0, src);
}

/* Draw `bits` bits of fresh entropy into v. Returns 0 on success, -1 on a
 * short/failed read (fail closed rather than proceed with weak randomness). */
static int
bn_random (mpz_t v, unsigned bits)
{
  uint8_t buf[SRP_MAX_DIGEST];
  size_t need = bits / 8;

  if (need == 0 || need > sizeof buf)
    return -1;
  if (getrandom (buf, need, 0) != (ssize_t) need)
    {
      explicit_bzero (buf, sizeof buf);            /* scrub any partial entropy */
      return -1;
    }
  mpz_import (v, need, 1, 1, 1, 0, buf);
  explicit_bzero (buf, sizeof buf);
  return 0;
}

/* Wipe an mpz's secret magnitude out of the heap before releasing it: mpz_clear
 * only frees the limbs, so zero them first. Uses the documented limb interface;
 * the stored value is destroyed, which is exactly what we want here. */
static void
mpz_scrub_clear (mpz_t v)
{
  size_t n = mpz_size (v);

  if (n > 0)
    explicit_bzero (mpz_limbs_modify (v, (mp_size_t) n), n * sizeof (mp_limb_t));
  mpz_clear (v);
}

/* -------------------------------------------------------------------------
 * Groups: the RFC 5054 Appendix A safe-prime moduli and their generators.
 * Indexed by SRP_NGType; n_len is the fixed on-wire width len(N) used for
 * PAD().
 * ------------------------------------------------------------------------- */

struct srp_group
{
  int         n_len;
  const char *n_hex;
  const char *g_hex;
};

static const struct srp_group srp_groups[] = {
  [SRP_NG_2048] = {
    256,
    "AC6BDB41324A9A9BF166DE5E1389582FAF72B6651987EE07FC3192943DB56050A37329CBB4"
    "A099ED8193E0757767A13DD52312AB4B03310DCD7F48A9DA04FD50E8083969EDB767B0CF60"
    "95179A163AB3661A05FBD5FAAAE82918A9962F0B93B855F97993EC975EEAA80D740ADBF4FF"
    "747359D041D5C33EA71D281E446B14773BCA97B43A23FB801676BD207A436C6481F1D2B907"
    "8717461A5B9D32E688F87748544523B524B0D57D5EA77A2775D2ECFA032CFBDBF52FB37861"
    "60279004E57AE6AF874E7303CE53299CCC041C7BC308D82A5698F3A8D0C38271AE35F8E9DB"
    "FBB694B5C803D89F7AE435DE236D525F54759B65E372FCD68EF20FA7111F9E4AFF73",
    "2"
  },
  [SRP_NG_3072] = {
    384,
    "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B"
    "139B22514A08798E3404DDEF9519B3CD3A431B302B0A6DF25F14374FE1356D6D51C245E485"
    "B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7EDEE386BFB5A899FA5AE9F24117C4B1F"
    "E649286651ECE45B3DC2007CB8A163BF0598DA48361C55D39A69163FA8FD24CF5F83655D23"
    "DCA3AD961C62F356208552BB9ED529077096966D670C354E4ABC9804F1746C08CA18217C32"
    "905E462E36CE3BE39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF69558"
    "17183995497CEA956AE515D2261898FA051015728E5A8AAAC42DAD33170D04507A33A85521"
    "ABDF1CBA64ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7ABF5AE8CDB0933D7"
    "1E8C94E04A25619DCEE3D2261AD2EE6BF12FFA06D98A0864D87602733EC86A64521F2B1817"
    "7B200CBBE117577A615D6C770988C0BAD946E208E24FA074E5AB3143DB5BFCE0FD108E4B82"
    "D120A93AD2CAFFFFFFFFFFFFFFFF",
    "5"
  },
};

static int
group_is_known (SRP_NGType ng_type)
{
  return ng_type == SRP_NG_2048 || ng_type == SRP_NG_3072;
}

int
get_N_len (SRP_NGType ng_type)
{
  if (!group_is_known (ng_type))
    return -1;
  return srp_groups[ng_type].n_len;
}

/* -------------------------------------------------------------------------
 * Client session state (opaque to callers).
 * ------------------------------------------------------------------------- */

struct SRPUser
{
  SRP_HashAlgorithm alg;

  mpz_t             N; /* group modulus */
  mpz_t             g; /* group generator */
  int               n_len; /* len(N) in bytes — PAD() target */

  mpz_t             a; /* ephemeral private exponent */
  mpz_t             A; /* client public value g^a mod N */

  uint8_t          *pub;   /* A serialised as sent on the wire */
  int               pub_len;

  char             *identity; /* username I */
  uint8_t          *secret;  /* password / PIN bytes */
  int               secret_len;

  int               ready;   /* K/M1/M2 have been derived */
  int               confirmed; /* server proof M2 matched */

  uint8_t           proof[SRP_MAX_DIGEST]; /* M1: our proof to the receiver */
  uint8_t           expect[SRP_MAX_DIGEST]; /* M2: the receiver proof we expect */
  uint8_t           key[SRP_MAX_DIGEST];   /* K: shared session key */
};

/* -------------------------------------------------------------------------
 * SRP hashing primitives, each following the RFC 5054 padding conventions.
 * ------------------------------------------------------------------------- */

/* H(PAD(x) || PAD(y)) reduced back into an mpz, where PAD() left-zero-pads to
 * `width` bytes (len(N)). Used for the multiplier k and the scrambler u. An
 * operand wider than len(N) — only ever possible for an attacker-supplied B —
 * is rejected with -1 instead of overflowing the buffer. */
static int
hash_padded_pair (SRP_HashAlgorithm alg, const mpz_t x, const mpz_t y,
                  int width, mpz_t out)
{
  uint8_t digest[SRP_MAX_DIGEST];
  size_t lx = bn_bytes (x);
  size_t ly = bn_bytes (y);
  size_t span = (size_t) width * 2;
  uint8_t *buf;
  md_ctx md;

  if (width <= 0 || lx > (size_t) width || ly > (size_t) width)
    return -1;

  /* Zeroed so the leading PAD() bytes are genuinely zero before hashing. */
  buf = calloc (1, span);
  if (!buf)
    return -1;

  bn_to_be (x, buf + ((size_t) width - lx));
  bn_to_be (y, buf + (span - ly));

  md_start (&md, alg);
  md_feed (&md, buf, span);
  md_finish (&md, digest);
  free (buf);

  bn_from_be (out, digest, (size_t) digest_bytes (alg));
  return 0;
}

/* H(minimal(v)) into a raw digest. Used for H(N), H(g) and the session key
 * K = H(S): the operand is hashed at its minimal big-endian length, matching
 * the AirPlay/HomeKit receiver (S is not PAD()ed here). */
static void
hash_bignum (SRP_HashAlgorithm alg, const mpz_t v, uint8_t *out)
{
  size_t n = bn_bytes (v);
  uint8_t *tmp = g_malloc (n ? n : 1);        /* aborts on OOM: never a partial hash */
  md_ctx md;

  bn_to_be (v, tmp);
  md_start (&md, alg);
  md_feed (&md, tmp, n);
  md_finish (&md, out);
  g_free (tmp);
}

/* x = H(salt || H(I || ":" || p))  (RFC 2945 / RFC 5054 §2.6). The salt is
 * hashed exactly as delivered by the server. Returns -1 on an empty salt. */
static int
derive_x (SRP_HashAlgorithm alg, const uint8_t *salt, int salt_len,
          const char *identity, const uint8_t *secret, int secret_len,
          mpz_t out)
{
  uint8_t up[SRP_MAX_DIGEST];         /* H(I ":" p) */
  uint8_t xd[SRP_MAX_DIGEST];         /* H(salt || up) */
  md_ctx md;

  if (!salt || salt_len <= 0)
    return -1;

  md_start (&md, alg);
  md_feed (&md, identity, strlen (identity));
  md_feed (&md, ":", 1);
  md_feed (&md, secret, secret_len > 0 ? (size_t) secret_len : 0);
  md_finish (&md, up);

  md_start (&md, alg);
  md_feed (&md, salt, (size_t) salt_len);
  md_feed (&md, up, (size_t) digest_bytes (alg));
  md_finish (&md, xd);

  bn_from_be (out, xd, (size_t) digest_bytes (alg));
  explicit_bzero (up, sizeof up);
  explicit_bzero (xd, sizeof xd);
  return 0;
}

/* M1 = H( (H(N) XOR H(g)) || H(I) || salt || A || B || K )  (RFC 2945). The A
 * and B operands are the exact bytes exchanged on the wire, so both ends prove
 * over identical input. */
static void
client_proof (SRP_HashAlgorithm alg, const mpz_t N, const mpz_t g,
              const char *identity,
              const uint8_t *salt, int salt_len,
              const uint8_t *A, int A_len,
              const uint8_t *B, int B_len,
              const uint8_t *K, uint8_t *out)
{
  uint8_t h_n[SRP_MAX_DIGEST];
  uint8_t h_g[SRP_MAX_DIGEST];
  uint8_t h_i[SRP_MAX_DIGEST];
  uint8_t xored[SRP_MAX_DIGEST];
  int dl = digest_bytes (alg);
  int i;
  md_ctx md;

  hash_bignum (alg, N, h_n);
  hash_bignum (alg, g, h_g);
  for (i = 0; i < dl; i++)
    xored[i] = h_n[i] ^ h_g[i];

  md_start (&md, alg);
  md_feed (&md, identity, strlen (identity));
  md_finish (&md, h_i);

  md_start (&md, alg);
  md_feed (&md, xored, (size_t) dl);
  md_feed (&md, h_i, (size_t) dl);
  md_feed (&md, salt, (size_t) salt_len);
  md_feed (&md, A, (size_t) A_len);
  md_feed (&md, B, (size_t) B_len);
  md_feed (&md, K, (size_t) dl);
  md_finish (&md, out);
}

/* M2 = H( A || M1 || K ): the server proof the receiver returns to us. */
static void
server_proof (SRP_HashAlgorithm alg, const uint8_t *A, int A_len,
              const uint8_t *M1, const uint8_t *K, uint8_t *out)
{
  int dl = digest_bytes (alg);
  md_ctx md;

  md_start (&md, alg);
  md_feed (&md, A, (size_t) A_len);
  md_feed (&md, M1, (size_t) dl);
  md_feed (&md, K, (size_t) dl);
  md_finish (&md, out);
}

/* -------------------------------------------------------------------------
 * Public interface (ap-srp.h).
 * ------------------------------------------------------------------------- */

struct SRPUser *
srp_user_new (SRP_HashAlgorithm alg, SRP_NGType ng_type, const char *username,
              const unsigned char *bytes_password, int len_password, const char *n_hex, const char *g_hex)
{
  struct SRPUser *usr;
  const char *n_str;
  const char *g_str;
  int width;
  size_t id_size;

  if (!username || len_password < 0 || (len_password > 0 && !bytes_password))
    return NULL;

  /* Honour an explicit (N, g) pair when the caller supplies both; otherwise
   * fall back to the RFC 5054 Appendix A group selected by ng_type. */
  if (n_hex && g_hex)
    {
      n_str = n_hex;
      g_str = g_hex;
      width = -1;                           /* derive len(N) from the parsed modulus */
    }
  else if (group_is_known (ng_type))
    {
      n_str = srp_groups[ng_type].n_hex;
      g_str = srp_groups[ng_type].g_hex;
      width = srp_groups[ng_type].n_len;
    }
  else
    return NULL;

  usr = calloc (1, sizeof *usr);
  if (!usr)
    return NULL;

  usr->alg = alg;
  mpz_inits (usr->N, usr->g, usr->a, usr->A, NULL);

  if (mpz_set_str (usr->N, n_str, 16) != 0 || mpz_sgn (usr->N) <= 0)
    goto fail;
  if (mpz_set_str (usr->g, g_str, 16) != 0 || mpz_sgn (usr->g) <= 0)
    goto fail;
  usr->n_len = width >= 0 ? width : (int) bn_bytes (usr->N);

  id_size = strlen (username) + 1;
  usr->identity = malloc (id_size);
  usr->secret   = malloc (len_password > 0 ? (size_t) len_password : 1);
  if (!usr->identity || !usr->secret)
    goto fail;

  memcpy (usr->identity, username, id_size);
  if (len_password > 0)
    memcpy (usr->secret, bytes_password, (size_t) len_password);
  usr->secret_len = len_password;

  return usr;

fail:
  srp_user_free (usr);
  return NULL;
}

void
srp_user_free (struct SRPUser *usr)
{
  if (!usr)
    return;

  mpz_clears (usr->N, usr->g, usr->a, usr->A, NULL);

  free (usr->pub);
  free (usr->identity);
  if (usr->secret)
    {
      explicit_bzero (usr->secret, usr->secret_len > 0 ? (size_t) usr->secret_len : 0);
      free (usr->secret);
    }

  /* Scrub derived secrets before releasing the block. */
  explicit_bzero (usr->key,    sizeof usr->key);
  explicit_bzero (usr->proof,  sizeof usr->proof);
  explicit_bzero (usr->expect, sizeof usr->expect);
  free (usr);
}

void
srp_user_start_authentication (struct SRPUser *usr, const char **username,
                               const unsigned char **bytes_A, int *len_A)
{
  if (username)
    *username = NULL;
  if (bytes_A)
    *bytes_A = NULL;
  if (len_A)
    *len_A = 0;

  /* Ephemeral secret a: at least 256 bits per RFC 5054 §3. */
  if (bn_random (usr->a, 256) < 0)
    {
      g_warning ("ap-srp: getrandom() failed; cannot start authentication");
      return;
    }

  mpz_powm (usr->A, usr->g, usr->a, usr->N);        /* A = g^a mod N */

  usr->pub_len = (int) bn_bytes (usr->A);
  usr->pub = malloc (usr->pub_len ? (size_t) usr->pub_len : 1);
  if (!usr->pub)
    {
      usr->pub_len = 0;
      return;
    }
  bn_to_be (usr->A, usr->pub);

  if (username)
    *username = usr->identity;
  if (bytes_A)
    *bytes_A = usr->pub;
  if (len_A)
    *len_A = usr->pub_len;
}

void
srp_user_process_challenge (struct SRPUser *usr, const unsigned char *bytes_s, int len_s,
                            const unsigned char *bytes_B, int len_B, const unsigned char **bytes_M, int *len_M)
{
  mpz_t B, k, u, x, tmp, base, expo, S;
  int dl = digest_bytes (usr->alg);

  if (bytes_M)
    *bytes_M = NULL;
  if (len_M)
    *len_M = 0;

  /* Server input must be present; never assert on a peer-controlled buffer. */
  if (!bytes_s || len_s <= 0 || !bytes_B || len_B <= 0 || !usr->pub)
    return;

  mpz_inits (B, k, u, x, tmp, base, expo, S, NULL);

  bn_from_be (B, bytes_B, (size_t) len_B);

  /* k = H(PAD(N) || PAD(g)) and u = H(PAD(A) || PAD(B)) — both operands
   * left-padded to len(N) (RFC 5054 §2.6). A B wider than len(N) is
   * rejected by hash_padded_pair. */
  if (hash_padded_pair (usr->alg, usr->N, usr->g, usr->n_len, k) < 0)
    goto done;
  if (hash_padded_pair (usr->alg, usr->A, B, usr->n_len, u) < 0)
    goto done;

  if (derive_x (usr->alg, bytes_s, len_s, usr->identity,
                usr->secret, usr->secret_len, x) < 0)
    goto done;

  /* SRP-6a safety checks (RFC 5054 §2.5.4 / §3): abort if B ≡ 0 (mod N) —
   * not merely B == 0, which would still admit B = N, 2N, … — or if u == 0. */
  mpz_mod (tmp, B, usr->N);
  if (mpz_sgn (tmp) == 0 || mpz_sgn (u) == 0)
    {
      g_warning ("ap-srp: server public key failed the SRP-6a safety "
                 "check (B mod N == 0 or u == 0); aborting authentication");
      goto done;
    }

  /* S = (B - k * g^x) ^ (a + u*x) mod N.  GMP reduces the possibly-negative
   * base (B - k*g^x) modulo N inside mpz_powm. */
  mpz_powm (tmp, usr->g, x, usr->N);        /* tmp  = g^x mod N   */
  mpz_mul (tmp, k, tmp);                    /* tmp  = k * g^x     */
  mpz_sub (base, B, tmp);                   /* base = B - k*g^x   */
  mpz_mul (expo, u, x);                     /* expo = u * x       */
  mpz_add (expo, usr->a, expo);             /* expo = a + u*x     */
  mpz_powm (S, base, expo, usr->N);

  /* K = H(S) over the minimal-length premaster secret. */
  hash_bignum (usr->alg, S, usr->key);

  client_proof (usr->alg, usr->N, usr->g, usr->identity,
                bytes_s, len_s, usr->pub, usr->pub_len,
                bytes_B, len_B, usr->key, usr->proof);
  server_proof (usr->alg, usr->pub, usr->pub_len, usr->proof, usr->key, usr->expect);

  usr->ready = 1;
  if (bytes_M)
    *bytes_M = usr->proof;
  if (len_M)
    *len_M = dl;

done:
  /* Wipe the secret-bearing values (x, the intermediates and S itself)
   * before releasing them; B, k and u hold only public, on-wire data. */
  mpz_scrub_clear (x);
  mpz_scrub_clear (tmp);
  mpz_scrub_clear (base);
  mpz_scrub_clear (expo);
  mpz_scrub_clear (S);
  mpz_clears (B, k, u, NULL);
}

int
srp_user_is_authenticated (struct SRPUser *usr)
{
  return usr->confirmed;
}

const unsigned char *
srp_user_get_session_key (struct SRPUser *usr, int *key_length)
{
  if (key_length)
    *key_length = digest_bytes (usr->alg);
  return usr->key;
}

void
srp_user_verify_session (struct SRPUser *usr, const unsigned char *bytes_HAMK)
{
  /* Refuse to authenticate before a session was actually derived: a
   * degenerate exchange leaves `ready` clear and `expect` all-zero, so a peer
   * echoing a zero proof must not pass. The compare is constant-time to avoid
   * leaking the expected verifier through timing. */
  if (!usr->ready || !bytes_HAMK)
    return;

  if (nettle_memeql_sec (usr->expect, bytes_HAMK, (size_t) digest_bytes (usr->alg)))
    usr->confirmed = 1;
}
