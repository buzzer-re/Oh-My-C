/* auth_google_ultra.c - Sign in with Google (AI Ultra), port of omp registry/oauth/google-ai-ultra.ts and
 * google-ai-ultra-consent.ts (`login "custom" hook="google-ai-ultra"`, its refresh and sign-out hooks).
 *
 * Sign-in is a loopback PKCE flow with omp's allowlisted Desktop OAuth client on an OS-assigned 127.0.0.1 port. Each
 * sign-in generates a DPoP key (RFC 9449, src/ai/dpop.c) that Google binds the refresh token to, so the code exchange
 * and every refresh carry a signed proof, and refreshes answer Google's `use_dpop_nonce` challenge. The credential
 * keeps the refresh token, its DPoP key (`dpopKey`) and the latest refresh nonce (`dpopNonce`); the grant ends 7 days
 * after sign-in, when Google refuses the refresh with `invalid_grant`. */
#define _GNU_SOURCE
#include "config/auth_engine.h"

#include "ai/dpop.h"
#include "ai/provider_google.h"
#include "core/fs.h"

#include <ctype.h>
#include <openssl/sha.h>
#include <time.h>
#include <unistd.h>

#define PROVIDER "google-ai-ultra"
#define AUTHORIZE_URL "https://accounts.google.com/o/oauth2/v2/auth"
#define TOKEN_URL "https://oauth2.googleapis.com/token" /* also the DPoP `htu` */
#define REVOKE_URL "https://oauth2.googleapis.com/revoke"
#define PER_USER_QUOTA_SCOPE "https://www.googleapis.com/auth/generative-language.peruserquota"
#define ID_TOKEN_SKEW_S 60
#define CALLBACK_TIMEOUT_MS 600000 /* room for the consent screen, including a plan upgrade checkout */
#define REQUEST_TIMEOUT_MS 30000
#define RELOGIN "run /login google-ai-ultra to sign in again"
#define RECONSENT_FILE "google-ai-ultra-reconsent.json"

/* the Desktop app client of the `stencil-omp` Google Cloud project; Google treats a Desktop client secret as public
 * (RFC 8252), and the client-specific parts stay encoded, as omp keeps them, for literal-pattern secret scanners */
static char *decoded(const char *prefix, const char *b64, const char *suffix) {
    size_t n = 0;
    unsigned char *d = base64_decode(b64, strlen(b64), &n);
    char *r = xasprintf("%s%.*s%s", prefix, (int)n, d ? (const char *)d : "", suffix);
    free(d);
    return r;
}
static char *client_id(void) {
    return decoded("194450317564-", "dWc2dmoyMjIxYWd0dDQ5MjAwb2hoNG9lYzJiM2hia2w=", ".apps.googleusercontent.com");
}
static char *client_secret(void) { return decoded("GOCSPX-", "R2VTUFhQRWJ4dFFLbVViVHVTeDVWeUNaS2dOYw==", ""); }

/* ---------- re-consent request (<agentDir>/google-ai-ultra-reconsent.json) ---------- */

static char *reconsent_path(void) { return path_join(omc_agent_dir(), RECONSENT_FILE); }

/* the request itself is written by google_ultra_request_reconsent (ai/provider_google.h): the chat transport records
 * one too, on a grant that lacks the plan scope */

/* the pending request: *email its login hint (owned, may stay NULL); false without one */
static bool read_reconsent(char **email) {
    *email = NULL;
    char *p = reconsent_path();
    size_t n = 0;
    char *s = fs_read(p, &n);
    free(p);
    if (!s) return false;
    json_t *v = json_parse_str(s);
    const char *e = json_get_str(v, "email");
    if (e && *e) *email = xstrdup(e);
    json_free(v);
    free(s);
    return true; /* a damaged request still forces consent */
}

static void clear_reconsent(void) {
    char *p = reconsent_path();
    unlink(p);
    free(p);
}

/* ---------- token endpoint ---------- */

static int64_t g_clock_offset_s; /* Google's clock minus ours, learned from a refused proof's Date header */

static int64_t proof_now(void) { return (int64_t)time(NULL) + g_clock_offset_s; }

static void form_add(sb_t *b, const char *k, const char *v) {
    if (b->len) sb_putc(b, '&');
    for (int pass = 0; pass < 2; pass++) {
        for (const unsigned char *c = (const unsigned char *)(pass ? v : k); *c; c++) {
            if (isalnum(*c) || *c == '*' || *c == '-' || *c == '.' || *c == '_') sb_putc(b, (char)*c);
            else if (*c == ' ') sb_putc(b, '+');
            else sb_appendf(b, "%%%02X", *c);
        }
        if (!pass) sb_putc(b, '=');
    }
}

static int post_form(const char *url, const char *proof, const char *body, const actx_t *c, http_resp_t *r) {
    http_headers_t h = {0};
    if (proof) http_headers_set(&h, "DPoP", proof);
    http_headers_set(&h, "Content-Type", "application/x-www-form-urlencoded");
    http_headers_set(&h, "Accept", "application/json");
    int rc = auth_http("POST", url, &h, body, REQUEST_TIMEOUT_MS, c, r);
    http_headers_free(&h);
    return rc;
}

/* readErrorCode: the body's `error` and `error_description` (borrowed from the parsed body, owned by *j) */
static void error_code(const http_resp_t *r, json_t **j, const char **code, const char **desc) {
    *j = r->body ? json_parse_str(r->body) : NULL;
    *code = json_get_str(*j, "error");
    *desc = json_get_str(*j, "error_description");
    if (*code && !**code) *code = NULL;
    if (*desc && !**desc) *desc = NULL;
}

/* parseTokenResponse */
static json_t *token_response(const char *body) {
    json_t *j = body ? json_parse_str(body) : NULL;
    const char *access = json_get_str(j, "access_token");
    const json_t *ein = json_get(j, "expires_in");
    if (!access || !*access || !json_is_num(ein) || !(json_get_num(j, "expires_in", 0) > 0)) {
        json_free(j);
        return NULL;
    }
    return j;
}

static const char *nonempty(const json_t *j, const char *k) {
    const char *v = json_get_str(j, k);
    return v && *v ? v : NULL;
}

/* ---------- login ---------- */

/* verifyIdToken: issuer, audience, expiry (60 s skew) and the sign-in nonce; it arrives over TLS straight from the
 * token endpoint, so its signature is not re-verified (OIDC Core 3.1.3.7). Owned claims, NULL + *err. */
static json_t *verify_id_token(const char *id_token, const char *nonce, const char *cid, char **err) {
    json_t *claims = auth_jwt_payload(id_token);
    const char *why = NULL;
    const char *iss = json_get_str(claims, "iss");
    if (!json_is_obj(claims)) why = "unreadable";
    else if (!str_eq(iss, "https://accounts.google.com") && !str_eq(iss, "accounts.google.com")) why = "issuer";
    else if (!str_eq(json_get_str(claims, "aud"), cid)) why = "audience";
    else if (!json_is_num(json_get(claims, "exp")) || json_get_num(claims, "exp", 0) + ID_TOKEN_SKEW_S < (double)now_ms() / 1000)
        why = "expired";
    else if (!str_eq(json_get_str(claims, "nonce"), nonce)) why = "nonce";
    else if (!nonempty(claims, "sub")) why = "subject";
    if (!why) return claims;
    json_free(claims);
    *err = xasprintf("Google returned an invalid ID token (%s)", why);
    return NULL;
}

static bool has_scope(const char *scopes, const char *want) {
    size_t n = strlen(want);
    for (const char *p = scopes ? strstr(scopes, want) : NULL; p; p = strstr(p + 1, want))
        if ((p == scopes || p[-1] == ' ') && (p[n] == 0 || p[n] == ' ')) return true;
    return false;
}

int auth_google_ultra_exchange(const actx_t *c, const char *code, const char *verifier, const char *redirect,
                               const char *nonce, json_t **cred_out, char **err) {
    *cred_out = NULL;
    /* a key per sign-in: the grant Google binds to it lives and dies with this stored credential */
    json_t *key = dpop_generate_key();
    if (!key) {
        *err = xstrdup("Could not generate a DPoP key for the Google sign-in");
        return -1;
    }
    /* the proof's jti is the code's SHA-256 (a random one fails and burns the code), with no nonce */
    unsigned char dig[SHA256_DIGEST_LENGTH];
    SHA256((const unsigned char *)code, strlen(code), dig);
    char *jti = base64url_encode(dig, sizeof dig);
    char *proof = dpop_sign_proof(key, "POST", TOKEN_URL, jti, NULL, proof_now());
    free(jti);
    char *cid = client_id(), *secret = client_secret();
    sb_t b = SB_INIT;
    form_add(&b, "grant_type", "authorization_code");
    form_add(&b, "code", code);
    form_add(&b, "code_verifier", verifier);
    form_add(&b, "redirect_uri", redirect);
    form_add(&b, "client_id", cid);
    form_add(&b, "client_secret", secret);
    http_resp_t r = {0};
    int rc = -1;
    json_t *tok = NULL, *claims = NULL;
    if (!proof) {
        *err = xstrdup("Could not sign the DPoP proof for the Google sign-in");
    } else if (post_form(TOKEN_URL, proof, b.s, c, &r) != 0 || r.error) {
        *err = xasprintf("Google sign-in failed (%s)", r.error ? r.error : "network error");
    } else if (r.status < 200 || r.status >= 300) {
        json_t *ej;
        const char *ec, *ed;
        error_code(&r, &ej, &ec, &ed);
        *err = xasprintf("Google sign-in failed (%d %s)", r.status, ed ? ed : ec ? ec : "");
        json_free(ej);
    } else if (!(tok = token_response(r.body))) {
        *err = xstrdup("Google returned an invalid token response");
    } else if (!nonempty(tok, "id_token")) {
        *err = xstrdup("Google did not return an ID token");
    } else if ((claims = verify_id_token(json_get_str(tok, "id_token"), nonce, cid, err))) {
        const char *scope = nonempty(tok, "scope"), *refresh = nonempty(tok, "refresh_token");
        const char *email = nonempty(claims, "email");
        bool plan = has_scope(scope, PER_USER_QUOTA_SCOPE);
        /* a short grant only heals through Google's consent screen: the next sign-in forces it for this account; a
         * declining user stays signed in with the plan off (`required-scope` in the auth rule) */
        if (!plan || !refresh) google_ultra_request_reconsent(email);
        if (!refresh) {
            *err = xstrdup("Google did not return a refresh token; " RELOGIN);
        } else {
            if (plan) clear_reconsent();
            int64_t now = now_ms();
            json_t *cr = json_obj();
            json_set_str(cr, "type", "oauth");
            json_set_str(cr, "access", json_get_str(tok, "access_token"));
            json_set_str(cr, "refresh", refresh);
            json_set_int(cr, "expires", now + (int64_t)(json_get_num(tok, "expires_in", 0) * 1000));
            json_set_str(cr, "accountId", json_get_str(claims, "sub"));
            if (email) json_set_str(cr, "email", email);
            if (scope) json_set_str(cr, "scope", scope);
            double rexp = json_get_num(tok, "refresh_token_expires_in", 0);
            if (rexp > 0) json_set_int(cr, "refreshExpires", now + (int64_t)(rexp * 1000));
            json_set(cr, "dpopKey", key);
            key = NULL;
            *cred_out = cr;
            rc = 0;
        }
    }
    json_free(claims);
    json_free(tok);
    json_free(key);
    http_resp_free(&r);
    sb_free(&b);
    free(proof);
    free(cid);
    free(secret);
    return rc;
}

/* the login descriptor auth_oauth_code_flow runs: loopback on an OS-assigned 127.0.0.1 port, PKCE, a sign-in nonce,
 * and Google's consent screen forced only when a re-consent is pending */
int auth_google_ultra_login(const actx_t *c, json_t **cred, char **err) {
    char *cid = client_id();
    json_t *login = json_obj();
    json_set_str(login, "kind", "oauth-code");
    json_set_str(login, "authorizeUrl", AUTHORIZE_URL);
    json_set_str(login, "clientId", cid);
    json_set_str(login, "state", "token");
    json_set_bool(login, "nonce", true);
    json_set_bool(login, "standardAuthorizeParams", false);
    json_t *scopes = json_arr();
    json_push_str(scopes, "openid");
    json_push_str(scopes, "email");
    json_push_str(scopes, "profile");
    json_push_str(scopes, PER_USER_QUOTA_SCOPE);
    json_set(login, "scopes", scopes);
    json_t *cb = json_obj();
    json_set_str(cb, "hostname", "127.0.0.1");
    json_set_str(cb, "path", "/oauth2callback");
    json_set_bool(cb, "ephemeral", true);
    json_set_int(cb, "timeoutMs", CALLBACK_TIMEOUT_MS);
    json_set(login, "callback", cb);
    /* URLSearchParams order of generateAuthUrl */
    json_t *ap = json_obj();
    json_set_str(ap, "client_id", "{client_id}");
    json_set_str(ap, "redirect_uri", "{redirect_uri}");
    json_set_str(ap, "response_type", "code");
    json_set_str(ap, "scope", "{scope}");
    json_set_str(ap, "code_challenge", "{code_challenge}");
    json_set_str(ap, "code_challenge_method", "S256");
    json_set_str(ap, "state", "{state}");
    json_set_str(ap, "nonce", "{nonce}");
    char *hint = NULL;
    if (read_reconsent(&hint)) {
        json_set_str(ap, "prompt", "consent");
        if (hint) json_set_str(ap, "login_hint", hint);
    }
    free(hint);
    json_set(login, "authorizeParams", ap);
    /* before consent, so a user on confidential code can stop here */
    json_set_str(login, "instructions",
                 "Sign in with Google in your browser to use your Google AI Ultra plan; plan limits apply "
                 "(https://ai.dev/connect). Requests follow the Gemini API Unpaid Services Terms, which let Google use and "
                 "review what you send; don't use it for confidential code.");
    json_set_str(login, "exchangeHook", PROVIDER);
    int rc = auth_oauth_code_flow(c, login, cred, err);
    json_free(login);
    free(cid);
    return rc;
}

/* ---------- refresh ---------- */

int auth_google_ultra_refresh(const json_t *stored, json_t **out, char **err) {
    *out = NULL;
    const json_t *key = json_get(stored, "dpopKey");
    if (!dpop_valid_key(key)) {
        *err = xstrdup("This sign-in has no DPoP key; " RELOGIN);
        return -1;
    }
    char *nonce = json_get_str(stored, "dpopNonce") ? xstrdup(json_get_str(stored, "dpopNonce")) : NULL;
    const char *refresh = json_get_str(stored, "refresh") ? json_get_str(stored, "refresh") : "";
    char *cid = client_id(), *secret = client_secret();
    sb_t b = SB_INIT;
    form_add(&b, "grant_type", "refresh_token");
    form_add(&b, "refresh_token", refresh);
    form_add(&b, "client_id", cid);
    form_add(&b, "client_secret", secret);
    bool nonce_retried = false, clock_retried = false;
    int rc = -1;
    for (;;) {
        char *jti = dpop_random_jti();
        char *proof = dpop_sign_proof(key, "POST", TOKEN_URL, jti, nonce, proof_now());
        free(jti);
        if (!proof) {
            *err = xstrdup("Could not sign the DPoP proof for the Google token refresh");
            break;
        }
        http_resp_t r = {0};
        int hr = post_form(TOKEN_URL, proof, b.s, NULL, &r);
        free(proof);
        if (hr != 0 || r.error) {
            *err = xasprintf("Google token refresh failed (%s)", r.error ? r.error : "network error");
            http_resp_free(&r);
            break;
        }
        const char *dn = http_headers_get(&r.headers, "DPoP-Nonce");
        if (dn) {
            free(nonce);
            nonce = xstrdup(dn);
        }
        if (r.status >= 200 && r.status < 300) {
            json_t *tok = token_response(r.body);
            if (!tok) {
                *err = xstrdup("Google returned an invalid token response");
            } else {
                json_t *cr = json_clone(stored);
                json_set_str(cr, "access", json_get_str(tok, "access_token"));
                json_set_int(cr, "expires", now_ms() + (int64_t)(json_get_num(tok, "expires_in", 0) * 1000));
                if (nonempty(tok, "refresh_token")) json_set_str(cr, "refresh", json_get_str(tok, "refresh_token"));
                /* Google reports the grant's current scopes: a plan turned off at Google shows the provider as off */
                if (nonempty(tok, "scope")) json_set_str(cr, "scope", json_get_str(tok, "scope"));
                if (nonce) json_set_str(cr, "dpopNonce", nonce);
                else json_del(cr, "dpopNonce");
                *out = cr;
                rc = 0;
            }
            json_free(tok);
            http_resp_free(&r);
            break;
        }
        json_t *ej;
        const char *code, *desc;
        error_code(&r, &ej, &code, &desc);
        if (r.status == 400 && str_eq(code, "use_dpop_nonce") && nonce && !nonce_retried) {
            nonce_retried = true;
            json_free(ej);
            http_resp_free(&r);
            continue;
        }
        const char *date = http_headers_get(&r.headers, "Date");
        int64_t server = -1;
        if (date) {
            struct tm tm = {0};
            if (strptime(date, "%a, %d %b %Y %H:%M:%S GMT", &tm)) server = (int64_t)timegm(&tm);
        }
        if (r.status == 400 && str_eq(code, "invalid_dpop_proof") && !clock_retried && server >= 0) {
            clock_retried = true;
            g_clock_offset_s = server - (int64_t)time(NULL);
            json_free(ej);
            http_resp_free(&r);
            continue;
        }
        /* invalid_grant (the 7-day sign-in ended or access was revoked) and unauthorized_client end the grant */
        bool definitive = str_eq(code, "invalid_grant") || str_eq(code, "unauthorized_client");
        *err = definitive ? xasprintf("Google sign-in ended (%s); " RELOGIN, desc ? desc : code)
                          : xasprintf("Google token refresh failed (%d %s)", r.status, desc ? desc : code ? code : "");
        json_free(ej);
        http_resp_free(&r);
        break;
    }
    sb_free(&b);
    free(nonce);
    free(cid);
    free(secret);
    return rc;
}

/* ---------- sign-out ---------- */

int auth_google_ultra_sign_out(const json_t *stored, char **err) {
    sb_t b = SB_INIT;
    form_add(&b, "token", json_get_str(stored, "refresh") ? json_get_str(stored, "refresh") : "");
    http_resp_t r = {0};
    int rc = 0;
    if (post_form(REVOKE_URL, NULL, b.s, NULL, &r) != 0 || r.error || r.status < 200 || r.status >= 300) {
        json_t *ej;
        const char *code, *desc;
        error_code(&r, &ej, &code, &desc);
        *err = xasprintf("Google did not revoke the sign-in (%d %s); remove omp at https://myaccount.google.com/connections",
                         r.status, desc ? desc : code ? code : "");
        json_free(ej);
        rc = -1;
    }
    http_resp_free(&r);
    sb_free(&b);
    return rc;
}
