/* dpop.c - DPoP proofs (see dpop.h). */
#include "ai/dpop.h"

#include "core/core.h"

#ifdef _WIN32
#include "plat/win/win.h"

#include <bcrypt.h>
#include <openssl/sha.h>
#else
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#endif

#define COORD 32 /* P-256 coordinate and scalar size */

/* base64url (unpadded) to bytes; exactly `want` bytes or false */
static bool b64url_bytes(const char *s, unsigned char *out, size_t want) {
    if (!s) return false;
    size_t n = strlen(s);
    char *t = xmalloc(n + 4);
    for (size_t i = 0; i < n; i++) t[i] = s[i] == '-' ? '+' : s[i] == '_' ? '/' : s[i];
    while (n % 4) t[n++] = '=';
    t[n] = 0;
    size_t got = 0;
    unsigned char *d = base64_decode(t, n, &got);
    free(t);
    bool ok = d && got == want;
    if (ok) memcpy(out, d, want);
    free(d);
    return ok;
}

bool dpop_valid_key(const json_t *v) {
    unsigned char b[COORD];
    return json_is_obj(v) && str_eq(json_get_str(v, "kty"), "EC") && str_eq(json_get_str(v, "crv"), "P-256") &&
           b64url_bytes(json_get_str(v, "x"), b, COORD) && b64url_bytes(json_get_str(v, "y"), b, COORD) &&
           b64url_bytes(json_get_str(v, "d"), b, COORD);
}

static json_t *jwk_from(const unsigned char *x, const unsigned char *y, const unsigned char *d) {
    json_t *j = json_obj();
    json_set_str(j, "kty", "EC");
    json_set_str(j, "crv", "P-256");
    json_set(j, "x", json_str_own(base64url_encode(x, COORD)));
    json_set(j, "y", json_str_own(base64url_encode(y, COORD)));
    json_set(j, "d", json_str_own(base64url_encode(d, COORD)));
    return j;
}

#ifdef _WIN32

/* BCRYPT_ECCKEY_BLOB header, then X || Y || d */
json_t *dpop_generate_key(void) {
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_KEY_HANDLE key = NULL;
    json_t *out = NULL;
    unsigned char blob[sizeof(BCRYPT_ECCKEY_BLOB) + 3 * COORD];
    ULONG len = 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, NULL, 0) != 0) return NULL;
    if (BCryptGenerateKeyPair(alg, &key, 256, 0) == 0 && BCryptFinalizeKeyPair(key, 0) == 0 &&
        BCryptExportKey(key, NULL, BCRYPT_ECCPRIVATE_BLOB, blob, sizeof blob, &len, 0) == 0 && len == sizeof blob) {
        const unsigned char *p = blob + sizeof(BCRYPT_ECCKEY_BLOB);
        out = jwk_from(p, p + COORD, p + 2 * COORD);
    }
    if (key) BCryptDestroyKey(key);
    BCryptCloseAlgorithmProvider(alg, 0);
    SecureZeroMemory(blob, sizeof blob);
    return out;
}

/* raw r || s over SHA-256(input) */
static bool es256_sign(const json_t *jwk, const char *input, unsigned char sig[2 * COORD]) {
    unsigned char blob[sizeof(BCRYPT_ECCKEY_BLOB) + 3 * COORD];
    BCRYPT_ECCKEY_BLOB *hdr = (BCRYPT_ECCKEY_BLOB *)blob;
    hdr->dwMagic = BCRYPT_ECDSA_PRIVATE_P256_MAGIC;
    hdr->cbKey = COORD;
    unsigned char *p = blob + sizeof(BCRYPT_ECCKEY_BLOB);
    if (!b64url_bytes(json_get_str(jwk, "x"), p, COORD) || !b64url_bytes(json_get_str(jwk, "y"), p + COORD, COORD) ||
        !b64url_bytes(json_get_str(jwk, "d"), p + 2 * COORD, COORD))
        return false;
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_KEY_HANDLE key = NULL;
    bool ok = false;
    unsigned char hash[32];
    SHA256((const unsigned char *)input, strlen(input), hash);
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, NULL, 0) == 0) {
        ULONG len = 0;
        if (BCryptImportKeyPair(alg, NULL, BCRYPT_ECCPRIVATE_BLOB, &key, blob, sizeof blob, 0) == 0 &&
            BCryptSignHash(key, NULL, hash, sizeof hash, sig, 2 * COORD, &len, 0) == 0 && len == 2 * COORD)
            ok = true;
        if (key) BCryptDestroyKey(key);
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    SecureZeroMemory(blob, sizeof blob);
    return ok;
}

#else

static bool bn_param(EVP_PKEY *pk, const char *name, unsigned char out[COORD]) {
    BIGNUM *bn = NULL;
    bool ok = EVP_PKEY_get_bn_param(pk, name, &bn) == 1 && BN_bn2binpad(bn, out, COORD) == COORD;
    BN_clear_free(bn);
    return ok;
}

json_t *dpop_generate_key(void) {
    EVP_PKEY *pk = EVP_EC_gen("P-256");
    if (!pk) return NULL;
    unsigned char x[COORD], y[COORD], d[COORD];
    json_t *out = NULL;
    if (bn_param(pk, OSSL_PKEY_PARAM_EC_PUB_X, x) && bn_param(pk, OSSL_PKEY_PARAM_EC_PUB_Y, y) &&
        bn_param(pk, OSSL_PKEY_PARAM_PRIV_KEY, d))
        out = jwk_from(x, y, d);
    OPENSSL_cleanse(d, sizeof d);
    EVP_PKEY_free(pk);
    return out;
}

static EVP_PKEY *import_key(const json_t *jwk) {
    unsigned char pub[1 + 2 * COORD], d[COORD];
    pub[0] = 0x04; /* uncompressed point */
    if (!b64url_bytes(json_get_str(jwk, "x"), pub + 1, COORD) || !b64url_bytes(json_get_str(jwk, "y"), pub + 1 + COORD, COORD) ||
        !b64url_bytes(json_get_str(jwk, "d"), d, COORD))
        return NULL;
    EVP_PKEY *pk = NULL;
    BIGNUM *priv = BN_bin2bn(d, COORD, NULL);
    OSSL_PARAM_BLD *bld = OSSL_PARAM_BLD_new();
    OSSL_PARAM *params = NULL;
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_from_name(NULL, "EC", NULL);
    if (priv && bld && ctx && OSSL_PARAM_BLD_push_utf8_string(bld, OSSL_PKEY_PARAM_GROUP_NAME, "prime256v1", 0) == 1 &&
        OSSL_PARAM_BLD_push_octet_string(bld, OSSL_PKEY_PARAM_PUB_KEY, pub, sizeof pub) == 1 &&
        OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_PRIV_KEY, priv) == 1 && (params = OSSL_PARAM_BLD_to_param(bld)) &&
        EVP_PKEY_fromdata_init(ctx) == 1)
        if (EVP_PKEY_fromdata(ctx, &pk, EVP_PKEY_KEYPAIR, params) != 1) pk = NULL;
    OSSL_PARAM_free(params);
    OSSL_PARAM_BLD_free(bld);
    EVP_PKEY_CTX_free(ctx);
    BN_clear_free(priv);
    OPENSSL_cleanse(d, sizeof d);
    return pk;
}

static bool es256_sign(const json_t *jwk, const char *input, unsigned char sig[2 * COORD]) {
    EVP_PKEY *pk = import_key(jwk);
    if (!pk) return false;
    EVP_MD_CTX *md = EVP_MD_CTX_new();
    unsigned char der[80];
    size_t dlen = sizeof der;
    bool ok = false;
    if (md && EVP_DigestSignInit(md, NULL, EVP_sha256(), NULL, pk) == 1 &&
        EVP_DigestSign(md, der, &dlen, (const unsigned char *)input, strlen(input)) == 1) {
        const unsigned char *p = der;
        ECDSA_SIG *es = d2i_ECDSA_SIG(NULL, &p, (long)dlen);
        if (es) {
            const BIGNUM *r = NULL, *s = NULL;
            ECDSA_SIG_get0(es, &r, &s);
            ok = BN_bn2binpad(r, sig, COORD) == COORD && BN_bn2binpad(s, sig + COORD, COORD) == COORD;
            ECDSA_SIG_free(es);
        }
    }
    EVP_MD_CTX_free(md);
    EVP_PKEY_free(pk);
    return ok;
}

#endif

char *dpop_sign_proof(const json_t *jwk, const char *htm, const char *htu, const char *jti, const char *nonce, int64_t iat) {
    if (!dpop_valid_key(jwk)) return NULL;
    json_t *pub = json_obj();
    json_set_str(pub, "kty", "EC");
    json_set_str(pub, "crv", "P-256");
    json_set_str(pub, "x", json_get_str(jwk, "x"));
    json_set_str(pub, "y", json_get_str(jwk, "y"));
    json_t *hdr = json_obj();
    json_set_str(hdr, "typ", "dpop+jwt");
    json_set_str(hdr, "alg", "ES256");
    json_set(hdr, "jwk", pub);
    json_t *pl = json_obj();
    json_set_str(pl, "jti", jti);
    json_set_str(pl, "htm", htm);
    json_set_str(pl, "htu", htu);
    json_set_int(pl, "iat", iat);
    if (nonce) json_set_str(pl, "nonce", nonce);
    char *hs = json_dump_js(hdr), *ps = json_dump_js(pl);
    char *he = base64url_encode(hs, strlen(hs)), *pe = base64url_encode(ps, strlen(ps));
    char *input = xasprintf("%s.%s", he, pe);
    free(hs), free(ps), free(he), free(pe);
    json_free(hdr);
    json_free(pl);
    unsigned char sig[2 * COORD];
    char *out = NULL;
    if (es256_sign(jwk, input, sig)) {
        char *se = base64url_encode(sig, sizeof sig);
        out = xasprintf("%s.%s", input, se);
        free(se);
    }
    free(input);
    return out;
}

char *dpop_random_jti(void) {
    unsigned char b[24];
    rand_bytes(b, sizeof b);
    return base64url_encode(b, sizeof b);
}
