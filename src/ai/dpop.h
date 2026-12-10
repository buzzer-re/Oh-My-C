/* dpop.h - DPoP (RFC 9449) proofs for token endpoints that bind refresh tokens to a device key (port of omp
 * registry/oauth/dpop.ts). Keys are ES256 (P-256) pairs generated on this device and stored as private JWKs
 * {kty:"EC", crv:"P-256", x, y, d}; signatures are raw r||s (the JWS encoding). OpenSSL on POSIX, CNG on Windows. */
#ifndef OMC_AI_DPOP_H
#define OMC_AI_DPOP_H

#include "core/json.h"

#include <stdint.h>

/* generateDpopKey: a fresh P-256 private JWK. Owned, NULL on failure. */
json_t *dpop_generate_key(void);
/* parseDpopPrivateJwk: whether `v` is a P-256 private JWK */
bool dpop_valid_key(const json_t *v);
/* signDpopProof: a compact `dpop+jwt` proof (header typ/alg/jwk, payload jti/htm/htu/iat[/nonce]). Owned, NULL on
 * failure. */
char *dpop_sign_proof(const json_t *jwk, const char *htm, const char *htu, const char *jti, const char *nonce, int64_t iat);
/* randomDpopJti: 24 random bytes, base64url. Owned. */
char *dpop_random_jti(void);

#endif
