/* ap-nettle-compat.h
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* nettle 4.0 removed the trailing length / digest_size argument from the
 * one-shot digest functions (sha1_digest, sha512_digest,
 * chacha_poly1305_digest) and from hkdf_extract; hkdf_expand kept its
 * digest_size, so it is used directly. These thin wrappers present a single
 * call shape that builds against both the pre-4.0 and 4.0 ABIs.
 *
 * Every AirPlay protocol call site writes a *full* digest into a full-size buffer and
 * slices afterwards — no truncated digest is ever requested — so dropping the
 * length on 4.0 (which always writes the full digest) is exactly equivalent to
 * passing the full digest size on older nettle. The wrappers therefore take no
 * length at all, which also removes the pre-4.0 truncation footgun.
 *
 * version.h (with NETTLE_VERSION_MAJOR) has shipped since nettle 3.5, below our
 * 3.6 floor; were the macro ever absent it evaluates to 0 and the pre-4.0 path
 * is chosen, which is the safe default. */

#pragma once

#include <nettle/version.h>
#include <nettle/sha1.h>
#include <nettle/sha2.h>
#include <nettle/hkdf.h>
#include <nettle/chacha-poly1305.h>

#if NETTLE_VERSION_MAJOR >= 4

static inline void
ap_sha1_digest (struct sha1_ctx *ctx, uint8_t *digest)
{
  sha1_digest (ctx, digest);
}

static inline void
ap_sha512_digest (struct sha512_ctx *ctx, uint8_t *digest)
{
  sha512_digest (ctx, digest);
}

static inline void
ap_chacha_poly1305_digest (struct chacha_poly1305_ctx *ctx, uint8_t *digest)
{
  chacha_poly1305_digest (ctx, digest);
}

static inline void
ap_hkdf_extract (void                    *mac_ctx,
                 nettle_hash_update_func *update,
                 nettle_hash_digest_func *digest,
                 size_t                   digest_size,
                 size_t                   secret_size,
                 const uint8_t           *secret,
                 uint8_t                 *dst)
{
  (void) digest_size;
  hkdf_extract (mac_ctx, update, digest, secret_size, secret, dst);
}

#else /* nettle < 4.0 */

static inline void
ap_sha1_digest (struct sha1_ctx *ctx, uint8_t *digest)
{
  sha1_digest (ctx, SHA1_DIGEST_SIZE, digest);
}

static inline void
ap_sha512_digest (struct sha512_ctx *ctx, uint8_t *digest)
{
  sha512_digest (ctx, SHA512_DIGEST_SIZE, digest);
}

static inline void
ap_chacha_poly1305_digest (struct chacha_poly1305_ctx *ctx, uint8_t *digest)
{
  chacha_poly1305_digest (ctx, CHACHA_POLY1305_DIGEST_SIZE, digest);
}

static inline void
ap_hkdf_extract (void                    *mac_ctx,
                 nettle_hash_update_func *update,
                 nettle_hash_digest_func *digest,
                 size_t                   digest_size,
                 size_t                   secret_size,
                 const uint8_t           *secret,
                 uint8_t                 *dst)
{
  hkdf_extract (mac_ctx, update, digest, digest_size, secret_size, secret, dst);
}

#endif /* NETTLE_VERSION_MAJOR */
