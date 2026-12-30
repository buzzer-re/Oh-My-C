/* test_auth.c - provider login flows against tests/e2e/mock_auth.py (no real credentials, no network):
 * RFC 8628 device flows (pending / slow_down / expiry / denial, headers hook, OIDC-discovered token endpoint,
 * userinfo, JWT claims, after-exchange hooks), the custom hooks (GitHub Copilot incl. enterprise domains,
 * Cursor, Codex device, Kilo, Alibaba Token Plan, Cloudflare), api-key validation (accepted, rejected, optional,
 * trustForbidden, headers hook), refresh of stored OAuth credentials (incl. Google AI Ultra's DPoP-bound refresh and
 * its revoking sign-out) and the DPoP proof itself. Runs from the repository root. */
#include "ai/ai.h"
#include "ai/dpop.h"
#include "config/auth.h"
#include "coding/loginexpiry.h"
#include "config/auth_engine.h"
#include "config/settings.h"
#include "core/fs.h"
#include "net/http.h"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef _WIN32
#include <openssl/core_names.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#endif

static int failures;

#define CHECK(cond, ...)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                                       \
            fprintf(stderr, __VA_ARGS__);                                                                              \
            fputc('\n', stderr);                                                                                       \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

/* scripted controller: answers prompts in order, records what the flow showed */
typedef struct {
    const char *answers[8];
    size_t next;
    strvec_t prompts, progress;
    char *url, *instructions;
} script_t;

static void s_auth(void *ud, const char *url, const char *launch, const char *instr) {
    script_t *s = ud;
    free(s->url);
    free(s->instructions);
    s->url = xstrdup(url);
    s->instructions = instr ? xstrdup(instr) : NULL;
}

static void s_progress(void *ud, const char *msg) { strvec_push(&((script_t *)ud)->progress, msg); }

static char *s_prompt(void *ud, const auth_prompt_t *p) {
    script_t *s = ud;
    strvec_push(&s->prompts, p->message);
    const char *a = s->next < ARRAY_LEN(s->answers) ? s->answers[s->next++] : NULL;
    return a ? xstrdup(a) : NULL;
}

static void s_free(script_t *s) {
    strvec_free(&s->prompts);
    strvec_free(&s->progress);
    free(s->url);
    free(s->instructions);
}

static int login(const char *provider, script_t *s, char **err) {
    auth_login_hooks_t h = {0};
    h.on_auth = s_auth;
    h.on_progress = s_progress;
    h.prompt = s_prompt;
    h.ud = s;
    *err = NULL;
    return auth_login_hooked(provider, &h, err);
}

static json_t *stored(const char *provider) {
    char *p = omc_agent_path("auth.json");
    size_t n;
    char *s = fs_read(p, &n);
    json_t *j = s ? json_parse(s, n, NULL) : NULL;
    free(s);
    free(p);
    json_t *e = json_clone(json_get(j, provider));
    json_free(j);
    return e;
}

static bool has_progress(const script_t *s, const char *msg) {
    for (size_t i = 0; i < s->progress.n; i++)
        if (strstr(s->progress.v[i], msg)) return true;
    return false;
}

/* rewrite every stored credential's expiry so the next auth_get_api_key refreshes it */
static void expire(const char *provider) {
    char *p = omc_agent_path("auth.json");
    size_t n;
    char *s = fs_read(p, &n);
    json_t *j = json_parse(s, n, NULL);
    json_set_int(json_get(j, provider), "expires", 1000);
    char *out = json_dump(j, 2);
    fs_write_atomic(p, out, strlen(out), 0600);
    free(out);
    free(s);
    free(p);
    json_free(j);
    auth_reload();
}

/* another process saving `row` as `provider` in auth.json, after this one loaded the store */
static void peer_write(const char *provider, const json_t *row) {
    char *p = omc_agent_path("auth.json");
    size_t n;
    char *s = fs_read(p, &n);
    json_t *j = s ? json_parse(s, n, NULL) : json_obj();
    json_set(j, provider, json_clone(row));
    char *out = json_dump(j, 2);
    fs_write_atomic(p, out, strlen(out), 0600);
    free(out);
    free(s);
    free(p);
    json_free(j);
}

static json_t *jwt_claims(const char *tok) {
    const char *a = tok ? strchr(tok, '.') : NULL, *b = a ? strchr(a + 1, '.') : NULL;
    if (!b) return NULL;
    size_t n;
    unsigned char *d = base64_decode(a + 1, (size_t)(b - a - 1), &n);
    json_t *j = d ? json_parse((const char *)d, n, NULL) : NULL;
    free(d);
    return j;
}

static json_t *mock_log(int port) {
    char *url = xasprintf("http://127.0.0.1:%d/_log", port);
    http_resp_t r;
    json_t *j = NULL;
    if (http_get(url, NULL, 5000, &r) == 0) j = json_parse_str(r.body ? r.body : "");
    http_resp_free(&r);
    free(url);
    return j;
}

static const json_t *last_req(const json_t *log, const char *path) {
    const json_t *hit = NULL, *e;
    json_arr_foreach(log, i, e) if (str_eq(json_get_str(e, "path"), path)) hit = e;
    return hit;
}

static int count_req(const json_t *log, const char *prefix) {
    int n = 0;
    json_t *e;
    json_arr_foreach(log, i, e) if (str_starts(json_get_str(e, "path"), prefix)) n++;
    return n;
}

static json_t *b64url_json(const char *s, size_t n) {
    size_t len;
    unsigned char *d = base64_decode(s, n, &len);
    json_t *j = d ? json_parse((const char *)d, len, NULL) : NULL;
    free(d);
    return j;
}

#ifndef _WIN32
/* the proof's ES256 signature verifies under the public key its header carries */
static bool es256_verifies(const char *jwt) {
    const char *a = strchr(jwt, '.'), *b = a ? strchr(a + 1, '.') : NULL;
    if (!b) return false;
    json_t *hdr = b64url_json(jwt, (size_t)(a - jwt));
    const json_t *jwk = json_get_obj(hdr, "jwk");
    size_t xl = 0, yl = 0, sl = 0;
    const char *xs = json_get_str(jwk, "x"), *ys = json_get_str(jwk, "y");
    unsigned char *x = xs ? base64_decode(xs, strlen(xs), &xl) : NULL, *y = ys ? base64_decode(ys, strlen(ys), &yl) : NULL;
    unsigned char *sig = base64_decode(b + 1, strlen(b + 1), &sl);
    bool ok = false;
    if (x && y && xl == 32 && yl == 32 && sl == 64) {
        unsigned char pub[65] = {0x04};
        memcpy(pub + 1, x, 32);
        memcpy(pub + 33, y, 32);
        OSSL_PARAM_BLD *bld = OSSL_PARAM_BLD_new();
        OSSL_PARAM_BLD_push_utf8_string(bld, OSSL_PKEY_PARAM_GROUP_NAME, "prime256v1", 0);
        OSSL_PARAM_BLD_push_octet_string(bld, OSSL_PKEY_PARAM_PUB_KEY, pub, sizeof pub);
        OSSL_PARAM *params = OSSL_PARAM_BLD_to_param(bld);
        EVP_PKEY_CTX *pc = EVP_PKEY_CTX_new_from_name(NULL, "EC", NULL);
        EVP_PKEY *pkey = NULL;
        if (pc && EVP_PKEY_fromdata_init(pc) == 1) EVP_PKEY_fromdata(pc, &pkey, EVP_PKEY_PUBLIC_KEY, params);
        ECDSA_SIG *es = ECDSA_SIG_new();
        ECDSA_SIG_set0(es, BN_bin2bn(sig, 32, NULL), BN_bin2bn(sig + 32, 32, NULL));
        unsigned char *der = NULL;
        int dl = i2d_ECDSA_SIG(es, &der);
        EVP_MD_CTX *md = EVP_MD_CTX_new();
        ok = pkey && dl > 0 && EVP_DigestVerifyInit(md, NULL, EVP_sha256(), NULL, pkey) == 1 &&
             EVP_DigestVerify(md, der, (size_t)dl, (const unsigned char *)jwt, (size_t)(b - jwt)) == 1;
        EVP_MD_CTX_free(md);
        OPENSSL_free(der);
        ECDSA_SIG_free(es);
        EVP_PKEY_free(pkey);
        EVP_PKEY_CTX_free(pc);
        OSSL_PARAM_free(params);
        OSSL_PARAM_BLD_free(bld);
    }
    free(x);
    free(y);
    free(sig);
    json_free(hdr);
    return ok;
}
#endif

/* DPoP proofs (RFC 9449): the dpop+jwt header carries the public JWK only; the payload names the request */
static void test_dpop_proof(void) {
    json_t *key = dpop_generate_key();
    CHECK(dpop_valid_key(key) && str_eq(json_get_str(key, "crv"), "P-256") && json_get_str(key, "d"), "dpop key");
    char *proof = dpop_sign_proof(key, "POST", "https://oauth2.googleapis.com/token", "jti-1", "n-1", 1700000000);
    const char *a = proof ? strchr(proof, '.') : NULL, *b = a ? strchr(a + 1, '.') : NULL;
    CHECK(b != NULL, "dpop proof shape: %s", proof ? proof : "(null)");
    if (b) {
        json_t *hdr = b64url_json(proof, (size_t)(a - proof)), *pl = b64url_json(a + 1, (size_t)(b - a - 1));
        const json_t *jwk = json_get_obj(hdr, "jwk");
        CHECK(str_eq(json_get_str(hdr, "typ"), "dpop+jwt") && str_eq(json_get_str(hdr, "alg"), "ES256") &&
                  str_eq(json_get_str(jwk, "x"), json_get_str(key, "x")) && !json_get(jwk, "d"),
              "dpop header");
        CHECK(str_eq(json_get_str(pl, "jti"), "jti-1") && str_eq(json_get_str(pl, "htm"), "POST") &&
                  str_eq(json_get_str(pl, "htu"), "https://oauth2.googleapis.com/token") && json_get_int(pl, "iat", 0) == 1700000000 &&
                  str_eq(json_get_str(pl, "nonce"), "n-1"),
              "dpop payload");
#ifndef _WIN32
        CHECK(es256_verifies(proof), "dpop signature verifies");
        char *forged = xstrdup(proof);
        forged[a - proof + 2] = forged[a - proof + 2] == 'A' ? 'B' : 'A';
        CHECK(!es256_verifies(forged), "a changed payload fails");
        free(forged);
#endif
        json_free(hdr);
        json_free(pl);
    }
    free(proof);
    json_t *pub = json_clone(key);
    json_del(pub, "d");
    CHECK(!dpop_valid_key(pub), "a public JWK is no signing key");
    json_free(pub);
    json_free(key);
}

/* omp 72e2ad2d61: one warning per login in each of its last three days, naming the /login that renews its scopes */
static void test_login_expiry(void) {
    const int64_t DAY = 86400000, now = now_ms();
    json_t *c = json_parse_str("{\"access\":\"a\"}");
    CHECK(login_deadline(c, 30 * DAY) == 0, "login expiry");
    json_set_int(c, "authorizedAt", now - 28 * DAY);
    CHECK(login_deadline(c, 30 * DAY) == now + 2 * DAY && login_deadline(c, 0) == 0, "login expiry");
    json_set_int(c, "refreshExpires", now + DAY);
    CHECK(login_deadline(c, 30 * DAY) == now + DAY, "login expiry");
    json_set_int(c, "expires", now + 300 * DAY); /* a long-lived token outlasts its grant */
    CHECK(login_deadline(c, 30 * DAY) == now + 300 * DAY, "login expiry");
    json_free(c);
    char *path = omc_agent_path("auth.json"), *dir = path_dirname(path);
    fs_mkdir_p(dir, 0700);
    char *saved = fs_read(path, NULL);
    char *store = xasprintf("{\"anthropic\":{\"type\":\"oauth\",\"access\":\"a\",\"refresh\":\"r\",\"expires\":%lld,\"email\":\"me@x.io\","
                            "\"scope\":\"user:profile user:inference\",\"authorizedAt\":%lld}}",
                            (long long)(now + 1000), (long long)(now - 28 * DAY - 3600000));
    fs_write_atomic(path, store, strlen(store), 0600);
    strvec_t n = login_expiry_notices(now);
    CHECK(n.n == 1 && str_eq(n.v[0], "Anthropic login for me@x.io expires in 1d23h. Run /login anthropic-long-lived to renew it."), "login expiry");
    strvec_free(&n);
    n = login_expiry_notices(now + 1000); /* claimed for the day */
    CHECK(n.n == 0, "login expiry");
    strvec_free(&n);
    n = login_expiry_notices(now + DAY);
    CHECK(n.n == 1, "login expiry");
    strvec_free(&n);
    if (saved) fs_write_atomic(path, saved, strlen(saved), 0600);
    else unlink(path);
    free(saved), free(store), free(dir), free(path);
}

int main(void) {
    char tmpl[] = "/tmp/omc-auth-test.XXXXXX";
    char *dir = mkdtemp(tmpl);
    if (!dir) return 1;
    setenv("OMC_CODING_AGENT_DIR", dir, 1);
    setenv("OMC_NO_BROWSER", "1", 1);
    setenv("OMC_AUTH_POLL_SCALE_MS", "20", 1);
    test_login_expiry();
    srand((unsigned)getpid());
    /* random port; retry on another one when the mock can't bind (other test suites may hold it) */
    int port = 0;
    pid_t mock = -1;
    char *base = NULL;
    for (int attempt = 0; attempt < 8; attempt++) {
        port = 30000 + rand() % 20000;
        char ports[16];
        snprintf(ports, sizeof ports, "%d", port);
#ifdef _WIN32
        {
            /* python3 if the install has one, else the py launcher / python.exe */
            const char *py = getenv("OMC_TEST_PYTHON");
            char *pargv[] = {(char *)(py && *py ? py : "python3"), "-I", "tests/e2e/mock_auth.py", ports, NULL};
            omc_win_spawn_opts_t so = {.fd_in = -1, .fd_out = OMC_WIN_INHERIT, .fd_err = OMC_WIN_INHERIT};
            mock = omc_win_spawn(pargv, &so);
        }
#else
        mock = fork();
        if (mock == 0) {
            execlp("python3", "python3", "-I", "tests/e2e/mock_auth.py", ports, (char *)NULL);
            _exit(127);
        }
#endif
        free(base);
        base = xasprintf("http://127.0.0.1:%d", port);
        bool ready = false;
        for (int i = 0; i < 100 && !ready; i++) {
            int status;
            if (waitpid(mock, &status, WNOHANG) == mock) break; /* mock exited (port taken) */
            http_resp_t r;
            char *u = xasprintf("%s/_log", base);
            int rc = http_get(u, NULL, 1000, &r);
            int st = r.status;
            http_resp_free(&r);
            free(u);
            if (rc == 0 && st == 200) ready = true;
            else usleep(100000);
        }
        if (ready) break;
        kill(mock, SIGTERM);
        waitpid(mock, NULL, 0);
        mock = -1;
    }
    /* every rewrite target is the mock (no positional printf arguments: MinGW printf lacks them) */
    char *rw = str_replace("https://github.com=@B/gh,https://api.github.com=@B/ghapi,https://api.individual.githubcopilot.com=@B/capi,"
                           "https://ghe.example.com=@B/ghe,https://auth.x.ai=@B/xauth,https://api.x.ai=@B/xaiapi,"
                           "https://api2.cursor.sh=@B/cursor,https://auth.openai.com=@B/oai,https://api.kilo.ai=@B/kilo,"
                           "https://auth.meta.com=@B/meta,https://api.meta.ai=@B/metaapi,"
                           "https://api.z.ai=@B/zaiapi,https://api.subq.ai=@B/subq,https://api.code.umans.ai=@B/umans,"
                           "https://api.commandcode.ai=@B/cmdcode,https://api.inference.wandb.ai=@B/coreweave,"
                           "https://token-plan.ap-southeast-1.maas.aliyuncs.com=@B/tp,https://console.mistral.ai=@B/mistral,"
                           "https://eu.api.otari.ai=@B/otarieu,https://api.otari.ai=@B/otari,https://platform.claude.com=@B/antplat,"
                           "https://oauth2.googleapis.com=@B/gtok,https://inference.coralbricks.ai=@B/coral",
                           "@B", base);
    setenv("OMC_AUTH_URL_REWRITE", rw, 1);
    auth_init();
    char *err = NULL;

    /* ---- device code: Kimi (headers hook, pending -> slow_down -> token, JWT claim accountId) ---- */
    {
        char *host = xasprintf("%s/kimi", base);
        setenv("KIMI_CODE_OAUTH_HOST", host, 1);
        script_t s = {0};
        int rc = login("kimi-code", &s, &err);
        CHECK(rc == 0, "kimi login: %s", err ? err : "?");
        CHECK(s.url && strstr(s.url, "/verify?user_code=ABCD-1234"), "kimi verification url: %s", s.url ? s.url : "(null)");
        CHECK(str_eq(s.instructions, "Enter code: ABCD-1234"), "kimi instructions: %s", s.instructions ? s.instructions : "(null)");
        CHECK(has_progress(&s, "Requesting device authorization...") && has_progress(&s, "Waiting for device authorization..."),
              "kimi progress");
        json_t *c = stored("kimi-code");
        CHECK(str_eq(json_get_str(c, "refresh"), "kimi-r1"), "kimi refresh token");
        CHECK(str_eq(json_get_str(c, "accountId"), "kimi-user"), "kimi accountId from JWT claim");
        int64_t exp = json_get_int(c, "expires", 0);
        CHECK(exp > now_ms() + 3000000 && exp < now_ms() + 3400000, "kimi expiry (3600 s - 300 s skew): %lld", (long long)exp);
        json_free(c);
        json_t *log = mock_log(port);
        const json_t *d = last_req(log, "/kimi/api/oauth/device_authorization");
        CHECK(str_eq(json_get_str(json_get(d, "headers"), "x-msh-platform"), "kimi_cli"), "kimi fingerprint header");
        CHECK(json_get_str(json_get(d, "headers"), "x-msh-device-id") && strlen(json_get_str(json_get(d, "headers"), "x-msh-device-id")) == 32,
              "kimi device id");
        CHECK(str_eq(json_get_str(json_get(d, "form"), "client_id"), "17e5f671-d194-4dfb-9706-5516cb48c098"), "kimi client id");
        CHECK(count_req(log, "/kimi/api/oauth/token") == 3, "kimi polled 3 times: %d", count_req(log, "/kimi/api/oauth/token"));
        const json_t *t = last_req(log, "/kimi/api/oauth/token");
        CHECK(str_eq(json_get_str(json_get(t, "form"), "grant_type"), "urn:ietf:params:oauth:grant-type:device_code"), "device grant");
        json_free(log);
        free(err);
        s_free(&s);
        /* refresh: request rule with the kimi headers hook */
        expire("kimi-code");
        char *k = auth_get_api_key("kimi-code");
        json_t *p = jwt_claims(k);
        CHECK(json_get_int(p, "n", 0) == 2, "kimi refreshed access token: %s", k ? k : "(null)");
        json_free(p);
        free(k);
        c = stored("kimi-code");
        CHECK(str_eq(json_get_str(c, "refresh"), "kimi-r2") && json_get_int(c, "expires", 0) > now_ms(), "kimi refresh stored");
        json_free(c);
        free(host);

        /* expiry and denial */
        host = xasprintf("%s/kimi-expire", base);
        setenv("KIMI_CODE_OAUTH_HOST", host, 1);
        script_t s2 = {0};
        err = NULL;
        rc = login("kimi-code", &s2, &err);
        CHECK(rc != 0 && str_eq(err, "Device flow timed out"), "kimi expiry: %s", err ? err : "(none)");
        free(err);
        s_free(&s2);
        free(host);
        host = xasprintf("%s/kimi-deny", base);
        setenv("KIMI_CODE_OAUTH_HOST", host, 1);
        script_t s3 = {0};
        rc = login("kimi-code", &s3, &err);
        CHECK(rc != 0 && str_eq(err, "kimi-code device authorization was denied"), "kimi denied: %s", err ? err : "(none)");
        free(err);
        s_free(&s3);
        free(host);
        unsetenv("KIMI_CODE_OAUTH_HOST");
    }

    /* ---- device code with an OIDC-discovered token endpoint + userinfo (xAI) ---- */
    {
        script_t s = {0};
        int rc = login("xai-oauth", &s, &err);
        CHECK(rc == 0, "xai login: %s", err ? err : "?");
        json_t *c = stored("xai-oauth");
        CHECK(str_eq(json_get_str(c, "email"), "me@x.ai") && str_eq(json_get_str(c, "accountId"), "xai-sub"), "xai identity");
        json_free(c);
        json_t *log = mock_log(port);
        const json_t *d = last_req(log, "/xauth/oauth2/device/code");
        CHECK(str_eq(json_get_str(json_get(d, "form"), "scope"), "openid profile email offline_access grok-cli:access api:access"), "xai scope");
        json_free(log);
        free(err);
        s_free(&s);
        expire("xai-oauth");
        char *k = auth_get_api_key("xai-oauth");
        c = stored("xai-oauth");
        CHECK(str_eq(json_get_str(c, "refresh"), "xr2") && str_eq(json_get_str(c, "email"), "me@x.ai"), "xai refresh keeps identity");
        json_free(c);
        free(k);
    }

    /* ---- Mistral Vibe browser sign-in: PKCE-bound exchange, poll classification, the key stored as a plain API key ---- */
    {
        char *u = xasprintf("%s/mistral/_scenario?name=ok", base);
        http_resp_t hr;
        http_get(u, NULL, 5000, &hr);
        http_resp_free(&hr);
        free(u);
        script_t s = {0};
        int rc = login("mistral", &s, &err);
        CHECK(rc == 0, "mistral login: %s", err ? err : "?");
        CHECK(str_eq(s.url, "https://console.mistral.ai/vibe/approve?p=1"), "mistral sign-in url: %s", s.url ? s.url : "?");
        CHECK(str_eq(s.instructions, "Sign in with your Mistral account and approve Mistral Vibe access, then return here."),
              "mistral instructions");
        CHECK(strvec_contains(&s.progress, "Waiting for Mistral sign-in to complete...") &&
                  strvec_contains(&s.progress, "Exchanging sign-in for a Mistral API key..."),
              "mistral progress");
        json_t *c = stored("mistral");
        CHECK(str_eq(json_get_str(c, "type"), "api_key") && str_eq(json_get_str(c, "key"), "vibe-key"), "mistral key stored as an API key");
        json_free(c);
        free(err);
        err = NULL;
        s_free(&s);
        auth_logout("mistral");

        static const struct {
            const char *scenario, *want;
        } fail_cases[] = {
            {"expired", "Mistral sign-in expired; run /login again"},
            {"denied", "Mistral sign-in was denied"},
            {"hung-up", "console said no"},
            {"unknown", "Mistral sign-in returned unknown state \"sideways\""},
            {"no-token", "Mistral sign-in completed without an exchange token"},
            {"down", "Mistral sign-in status unavailable: HTTP 503"},
            {"workspace", "Your Mistral workspace can't be used for Mistral Vibe; run /login again and pick another workspace in the browser, or ask your administrator"},
            {"bad-url", "Failed to start Mistral browser sign-in: unexpected URL https://evil.example.com/api/poll"},
            {"start-500", "Failed to start Mistral browser sign-in: HTTP 500"},
            {"expires-now", "Device flow timed out"},
        };
        for (size_t i = 0; i < ARRAY_LEN(fail_cases); i++) {
            u = xasprintf("%s/mistral/_scenario?name=%s", base, fail_cases[i].scenario);
            http_get(u, NULL, 5000, &hr);
            http_resp_free(&hr);
            free(u);
            script_t f = {0};
            rc = login("mistral", &f, &err);
            CHECK(rc != 0 && str_eq(err, fail_cases[i].want), "mistral %s: %s", fail_cases[i].scenario, err ? err : "(no error)");
            json_t *none = stored("mistral");
            CHECK(!none, "mistral %s stored nothing", fail_cases[i].scenario);
            json_free(none);
            free(err);
            err = NULL;
            s_free(&f);
        }

        /* two transient poll failures ride out; a 429 stretches only that wait */
        static const char *const ok_cases[] = {"flaky", "throttled"};
        for (size_t i = 0; i < ARRAY_LEN(ok_cases); i++) {
            u = xasprintf("%s/mistral/_scenario?name=%s", base, ok_cases[i]);
            http_get(u, NULL, 5000, &hr);
            http_resp_free(&hr);
            free(u);
            script_t f = {0};
            rc = login("mistral", &f, &err);
            CHECK(rc == 0, "mistral %s: %s", ok_cases[i], err ? err : "?");
            free(err);
            err = NULL;
            s_free(&f);
            auth_logout("mistral");
        }

        /* already cancelled: the console is never contacted */
        volatile int abort_now = 1;
        script_t f = {0};
        auth_login_hooks_t h = {0};
        h.abort = &abort_now;
        h.ud = &f;
        h.on_auth = s_auth;
        h.on_progress = s_progress;
        h.prompt = s_prompt;
        json_t *lg = mock_log(port);
        int before = count_req(lg, "/mistral/api/");
        json_free(lg);
        rc = auth_login_hooked("mistral", &h, &err);
        CHECK(rc != 0 && str_eq(err, "Login cancelled"), "mistral cancelled: %s", err ? err : "?");
        lg = mock_log(port);
        CHECK(count_req(lg, "/mistral/api/") == before, "mistral cancelled before any request");
        json_free(lg);
        free(err);
        err = NULL;
        s_free(&f);
    }

    /* ---- after-exchange hook: Muse key mint ---- */
    {
        script_t s = {0};
        int rc = login("muse-code", &s, &err);
        CHECK(rc == 0, "muse login: %s", err ? err : "?");
        json_t *c = stored("muse-code");
        json_t *bundle = json_parse_str(json_get_str(c, "access") ? json_get_str(c, "access") : "");
        CHECK(str_eq(json_get_str(bundle, "apiKey"), "muse-key") && str_eq(json_get_str(bundle, "oauthAccessToken"), "meta-at"), "muse bundle");
        CHECK(str_eq(json_get_str(c, "email"), "muse@example.com") && str_eq(json_get_str(c, "accountId"), "u1"), "muse identity");
        CHECK(json_get_int(c, "expires", 0) > 8000000000000000LL, "muse never expires");
        json_free(bundle);
        json_free(c);
        free(err);
        s_free(&s);
    }

    /* ---- GitHub Copilot: domain prompt, device flow, endpoint discovery, model policies, refresh hook ---- */
    {
        script_t s = {.answers = {""}};
        int rc = login("github-copilot", &s, &err);
        CHECK(rc == 0, "copilot login: %s", err ? err : "?");
        CHECK(s.prompts.n == 1 && str_eq(s.prompts.v[0], "GitHub Enterprise URL/domain (blank for github.com)"), "copilot prompt");
        CHECK(str_eq(s.url, "https://github.com/login/device") && str_eq(s.instructions, "Enter code: WXYZ-0001"), "copilot auth info");
        CHECK(has_progress(&s, "Enabling models..."), "copilot enabling models");
        json_t *c = stored("github-copilot");
        CHECK(str_eq(json_get_str(c, "access"), "gho_test") && str_eq(json_get_str(c, "refresh"), "gho_test"), "copilot token");
        CHECK(str_eq(json_get_str(c, "apiEndpoint"), "https://api.individual.githubcopilot.com"), "copilot api endpoint");
        CHECK(!json_get(c, "enterpriseUrl"), "copilot public has no enterprise url");
        json_free(c);
        json_t *log = mock_log(port);
        CHECK(count_req(log, "/gh/login/oauth/access_token") == 3, "copilot polls");
        CHECK(count_req(log, "/capi/models/") > 0, "copilot model policies posted");
        const json_t *pol = last_req(log, "/capi/models/claude-sonnet-4.5/policy");
        if (!pol) {
            json_t *e;
            json_arr_foreach(log, i, e) if (str_starts(json_get_str(e, "path"), "/capi/models/")) pol = e;
        }
        CHECK(str_eq(json_get_str(json_get(pol, "headers"), "openai-intent"), "chat-policy") &&
                  str_eq(json_get_str(json_get(pol, "headers"), "copilot-integration-id"), "copilot-chat"),
              "copilot policy headers");
        json_free(log);
        free(err);
        s_free(&s);
        /* structured api key carries the endpoint */
        char *k = auth_get_api_key("github-copilot");
        json_t *kj = json_parse_str(k ? k : "");
        CHECK(str_eq(json_get_str(kj, "token"), "gho_test") && str_eq(json_get_str(kj, "apiEndpoint"), "https://api.individual.githubcopilot.com"),
              "copilot structured key: %s", k ? k : "(null)");
        json_free(kj);
        free(k);
        expire("github-copilot");
        k = auth_get_api_key("github-copilot");
        c = stored("github-copilot");
        CHECK(json_get_int(c, "expires", 0) > now_ms() + 300LL * 24 * 3600 * 1000 &&
                  str_eq(json_get_str(c, "apiEndpoint"), "https://api.individual.githubcopilot.com"),
              "copilot refresh hook");
        json_free(c);
        free(k);
        /* enterprise domain: Copilot CLI client id, enterpriseUrl stored */
        script_t e = {.answers = {"https://GHE.example.com/"}};
        rc = login("github-copilot", &e, &err);
        CHECK(rc == 0, "copilot enterprise login: %s", err ? err : "?");
        c = stored("github-copilot");
        CHECK(str_eq(json_get_str(c, "enterpriseUrl"), "ghe.example.com") && str_eq(json_get_str(c, "access"), "gho_ent"), "copilot enterprise");
        json_free(c);
        free(err);
        s_free(&e);
        script_t bad = {.answers = {"not a host!"}};
        rc = login("github-copilot", &bad, &err);
        CHECK(rc != 0 && str_eq(err, "Invalid GitHub Enterprise URL/domain"), "copilot invalid domain: %s", err ? err : "(none)");
        free(err);
        s_free(&bad);
    }

    /* ---- Cursor (poll + email), Codex device (stored as openai-codex), Kilo ---- */
    {
        script_t s = {0};
        int rc = login("cursor", &s, &err);
        CHECK(rc == 0, "cursor login: %s", err ? err : "?");
        CHECK(s.url && str_starts(s.url, "https://cursor.com/loginDeepControl?challenge=") && strstr(s.url, "&mode=login&redirectTarget=cli"),
              "cursor url");
        json_t *c = stored("cursor");
        CHECK(str_eq(json_get_str(c, "email"), "cur@example.com") && str_eq(json_get_str(c, "refresh"), "cur-r1"), "cursor stored");
        json_free(c);
        free(err);
        s_free(&s);
        expire("cursor");
        char *k = auth_get_api_key("cursor");
        c = stored("cursor");
        CHECK(str_eq(json_get_str(c, "refresh"), "cur-r1") && json_get_int(c, "expires", 0) > now_ms() + 3600000,
              "cursor refresh keeps refresh token");
        json_free(c);
        free(k);

        /* processes sharing auth.json (omp auth/refresh.ts): a refresh writes back only its own row, so a login
         * another process saved meanwhile stays */
        json_t *fresh = stored("cursor");
        expire("cursor");
        json_t *other = json_obj();
        json_set_str(other, "type", "api_key");
        json_set_str(other, "key", "K-peer");
        peer_write("peer-only", other);
        json_free(other);
        free(auth_get_api_key("cursor"));
        c = stored("peer-only");
        CHECK(str_eq(json_get_str(c, "key"), "K-peer"), "a refresh keeps the rows another process saved");
        json_free(c);
        /* another process refreshed first and rotated the refresh token: its row is taken, not refreshed again
         * with the token it consumed */
        expire("cursor");
        json_set_str(fresh, "refresh", "cur-peer-r");
        json_set_str(fresh, "email", "peer@example.com");
        peer_write("cursor", fresh);
        json_t *log = mock_log(port);
        int refreshes = count_req(log, "/cursor/oauth/token");
        json_free(log);
        k = auth_get_api_key("cursor");
        log = mock_log(port);
        CHECK(count_req(log, "/cursor/oauth/token") == refreshes, "no refresh after a peer's rotation");
        json_free(log);
        CHECK(str_eq(k, json_get_str(fresh, "access")), "the peer's token: %s", k ? k : "(none)");
        free(k);
        c = auth_get_credential_raw("cursor");
        CHECK(str_eq(json_get_str(c, "refresh"), "cur-peer-r") && str_eq(json_get_str(c, "email"), "peer@example.com"),
              "the peer's row replaces the stale one");
        json_free(c);
        json_free(fresh);

        /* omp 611ab7a8a2: Anthropic refreshes like Claude Code (window, scopes, invalid_scope retry, refreshExpires) */
        {
            json_t *row = json_obj();
            json_set_str(row, "type", "oauth");
            json_set_str(row, "access", "ant-a1");
            json_set_str(row, "refresh", "ant-r-scope");
            json_set_int(row, "expires", now_ms() + 120000); /* inside the 5-minute window */
            json_set_int(row, "refreshExpires", now_ms() + 1000000);
            json_set_str(row, "accountId", "acc-1");
            json_set_str(row, "email", "ant@example.com");
            peer_write("anthropic", row);
            auth_reload();
            json_t *alog = mock_log(port);
            int before = count_req(alog, "/antplat/v1/oauth/token");
            json_free(alog);
            char *ak = auth_get_api_key("anthropic");
            CHECK(str_eq(ak, "ant-a2"), "anthropic refresh in its 5-minute window: %s", ak ? ak : "(none)");
            free(ak);
            alog = mock_log(port);
            CHECK(count_req(alog, "/antplat/v1/oauth/token") == before + 2, "invalid_scope retried once without scope");
            json_t *first = NULL, *e;
            int seen = 0;
            json_arr_foreach(alog, i, e) if (str_eq(json_get_str(e, "path"), "/antplat/v1/oauth/token") && seen++ == before) first = e;
            CHECK(str_eq(json_get_str(json_get(first, "json"), "scope"),
                         "user:profile user:inference user:sessions:claude_code user:mcp_servers user:file_upload user:plugins"),
                  "refresh requests Claude Code's scope set");
            json_free(alog);
            json_t *ac = stored("anthropic");
            CHECK(str_eq(json_get_str(ac, "refresh"), "ant-r2") && json_get_int(ac, "refreshExpires", 0) < now_ms() + 1000000 + 5000 &&
                      json_get_int(ac, "refreshExpires", 0) > now_ms(),
                  "a refresh only brings the grant's end forward");
            json_free(ac);
            /* a failed proactive refresh keeps the unexpired token and holds the exchange back */
            json_set_str(row, "access", "ant-a-held");
            json_set_str(row, "refresh", "ant-r-down");
            json_del(row, "refreshExpires");
            peer_write("anthropic", row);
            auth_reload();
            ak = auth_get_api_key("anthropic");
            CHECK(str_eq(ak, "ant-a-held"), "unexpired token served after a failed refresh: %s", ak ? ak : "(none)");
            free(ak);
            alog = mock_log(port);
            before = count_req(alog, "/antplat/v1/oauth/token");
            json_free(alog);
            free(auth_get_api_key("anthropic"));
            alog = mock_log(port);
            CHECK(count_req(alog, "/antplat/v1/oauth/token") == before, "renewal held back after the failure");
            json_free(alog);
            /* a login without a recorded grant end gets none from a refresh */
            json_set_str(row, "access", "ant-a3");
            json_set_str(row, "refresh", "ant-r-ok");
            peer_write("anthropic", row);
            auth_reload();
            free(auth_get_api_key("anthropic"));
            ac = stored("anthropic");
            CHECK(str_eq(json_get_str(ac, "access"), "ant-a2") && !json_get(ac, "refreshExpires"), "no refreshExpires invented");
            json_free(ac);
            json_free(row);
        }

        script_t x = {0};
        rc = login("openai-codex-device", &x, &err);
        CHECK(rc == 0, "codex device login: %s", err ? err : "?");
        CHECK(str_eq(x.url, "https://auth.openai.com/codex/device") && str_eq(x.instructions, "Enter code: CODX-0001"), "codex device auth");
        c = stored("openai-codex");
        CHECK(c && str_eq(json_get_str(c, "accountId"), "acct-1") && str_eq(json_get_str(c, "email"), "me@example.com") &&
                  str_eq(json_get_str(c, "orgName"), "pro"),
              "codex identity stored under openai-codex");
        json_free(c);
        c = stored("openai-codex-device");
        CHECK(!c, "nothing stored under the login alias");
        json_free(c);
        free(err);
        s_free(&x);
        expire("openai-codex");
        k = auth_get_api_key("openai-codex");
        c = stored("openai-codex");
        CHECK(str_eq(json_get_str(c, "refresh"), "or2") && str_eq(json_get_str(c, "orgName"), "pro"), "codex refresh + profile hook");
        json_free(c);
        free(k);

        script_t kl = {0};
        rc = login("kilo", &kl, &err);
        CHECK(rc == 0 && str_eq(kl.instructions, "Enter code: KILO1"), "kilo login: %s", err ? err : "?");
        c = stored("kilo");
        CHECK(str_eq(json_get_str(c, "access"), "kilo-tok"), "kilo token");
        json_free(c);
        free(err);
        s_free(&kl);
    }

    /* ---- api-key logins and validation ---- */
    {
        script_t s = {.answers = {"good-key"}};
        int rc = login("xai", &s, &err);
        CHECK(rc == 0, "xai api key: %s", err ? err : "?");
        CHECK(str_eq(s.url, "https://console.x.ai/team/default/api-keys") && has_progress(&s, "Validating API key..."), "xai api-key flow");
        json_t *c = stored("xai");
        CHECK(str_eq(json_get_str(c, "type"), "api_key") && str_eq(json_get_str(c, "key"), "good-key"), "xai key stored");
        json_free(c);
        free(err);
        s_free(&s);
        auth_logout("xai");
        script_t b = {.answers = {"wrong-key"}};
        rc = login("xai", &b, &err);
        CHECK(rc != 0 && err && str_starts(err, "xAI API key validation failed (401): ") && strstr(err, "Incorrect API key"),
              "xai rejected: %s", err ? err : "(none)");
        c = stored("xai");
        CHECK(!c, "rejected key not stored");
        json_free(c);
        free(err);
        s_free(&b);

        script_t z = {.answers = {"good-key"}};
        rc = login("zai", &z, &err);
        CHECK(rc == 0, "zai chat-completions probe: %s", err ? err : "?");
        free(err);
        s_free(&z);

        /* omp b24a3beb5c..828095c062: a Z.ai sign-in issues a project access token for the "oh-my-pi" key (created
         * once, Coding Plan scene) and keeps the biz token as `refresh` to issue the next one */
        actx_t zc = {"zai-coding-plan", "Z.AI", NULL, NULL};
        json_t *zcred = json_parse_str("{\"type\":\"oauth\",\"access\":\"oauth-1\",\"expires\":8640000000000000}");
        int64_t before = now_ms();
        err = NULL;
        rc = auth_after_exchange("zai-project-token", &zc, "login", &zcred, NULL, NULL, &err);
        CHECK(rc == 0, "zai project token: %s", err ? err : "?");
        CHECK(str_eq(json_get_str(zcred, "access"), "pat-1") && str_eq(json_get_str(zcred, "refresh"), "biz-oauth-1"),
              "zai token and biz refresh");
        int64_t zexp = json_get_int(zcred, "expires", 0);
        CHECK(zexp >= before + 3600000 && zexp <= now_ms() + 3600000, "zai expiry counts from the request");
        free(err);
        json_t *zout = NULL;
        bool dead = false;
        err = NULL;
        rc = auth_custom_hook_refresh("zai-project-token", "zai", zcred, &zout, &dead, &err);
        CHECK(rc == 0 && !dead && str_eq(json_get_str(zout, "access"), "pat-2") &&
                  str_eq(json_get_str(zout, "refresh"), "biz-oauth-1"),
              "zai refresh reissues: %s", err ? err : "?");
        json_t *zlog = mock_log(port), *ze;
        int creates = 0;
        json_arr_foreach(zlog, i, ze) if (str_eq(json_get_str(ze, "method"), "POST") && str_ends(json_get_str(ze, "path"), "/api_keys"))
            creates++;
        CHECK(creates == 1, "zai key created once, reused on refresh (%d)", creates);
        json_free(zlog);
        json_free(zout);
        free(err);
        /* a rejected biz token (in-band code 401 or HTTP 401) is definitive; a pre-project-token login must sign in again */
        static const char *const zdead[][2] = {
            {"{\"refresh\":\"biz-dead\"}", "Z.ai customer lookup failed: token expired (code 401)"},
            {"{\"access\":\"id.secret\"}", "Z.ai credentials predate project tokens; run /login zai-coding-plan again"}};
        for (size_t i = 0; i < ARRAY_LEN(zdead); i++) {
            json_t *st = json_parse_str(zdead[i][0]);
            zout = NULL;
            dead = false;
            err = NULL;
            rc = auth_custom_hook_refresh("zai-project-token", "zai", st, &zout, &dead, &err);
            CHECK(rc != 0 && dead && str_eq(err, zdead[i][1]), "zai dead grant: %s", err ? err : "?");
            free(err);
            json_free(st);
        }
        json_set_str(zcred, "refresh", "biz-gone");
        dead = false;
        err = NULL;
        rc = auth_custom_hook_refresh("zai-project-token", "zai", zcred, &zout, &dead, &err);
        CHECK(rc != 0 && dead && err && str_starts(err, "Z.ai customer lookup failed: HTTP 401: \"xxx") && strlen(err) == 39 + 500,
              "zai HTTP 401: %s", err ? err : "?");
        free(err);
        json_free(zcred);
        /* omp 17eb4f46fb: SubQ's model list is public, so its key check asks Snap one question */
        script_t sq = {.answers = {"good-key"}};
        rc = login("subq", &sq, &err);
        CHECK(rc == 0, "subq systemone probe: %s", err ? err : "?");
        free(err);
        s_free(&sq);
        script_t sqb = {.answers = {"bad"}};
        rc = login("subq", &sqb, &err);
        CHECK(rc != 0 && err && str_starts(err, "SubQ API key validation failed (401): "), "subq rejected: %s", err ? err : "(none)");
        free(err);
        s_free(&sqb);
        script_t um = {.answers = {"good-key"}};
        rc = login("umans", &um, &err);
        CHECK(rc == 0, "umans anthropic probe: %s", err ? err : "?");
        free(err);
        s_free(&um);
        script_t um2 = {.answers = {"bad"}};
        rc = login("umans", &um2, &err);
        CHECK(rc != 0 && err && strstr(err, "API key validation failed (401)"), "umans rejected: %s", err ? err : "(none)");
        free(err);
        s_free(&um2);

        /* a models-endpoint probe naming a model: only a key whose roster lists it is entitled (omp 1770de4e11) */
        script_t cb = {.answers = {"good-key"}};
        rc = login("coralbricks-subscription", &cb, &err);
        CHECK(rc == 0, "coralbricks subscription key: %s", err ? err : "?");
        free(err);
        s_free(&cb);
        script_t cb2 = {.answers = {"api-plan-key"}};
        rc = login("coralbricks-subscription", &cb2, &err);
        CHECK(rc != 0 && err &&
                  str_eq(err, "CoralBricks API key validation failed: models endpoint does not list required model "
                              "\"deepseek-v4.1-flash-value\"; the key is not entitled to this login"),
              "coralbricks other plan rejected: %s", err ? err : "(none)");
        free(err);
        s_free(&cb2);
        /* its plan allows one request at a time: the auth rule's cap applies without a settings entry, and an entry may
         * lower a plan's cap but never raise it (omp 31b472268f) */
        json_t *caps = json_parse_str("{\"coralbricks-subscription\":4,\"openrouter\":3}");
        CHECK(ai_in_flight_limit("coralbricks-subscription", NULL) == 1 && ai_in_flight_limit("coralbricks-subscription", caps) == 1 &&
                  ai_in_flight_limit("openrouter", caps) == 3 && ai_in_flight_limit("openai", caps) == 0,
              "plan in-flight caps");
        json_free(caps);

        script_t o = {.answers = {"flaky"}};
        rc = login("commandcode", &o, &err);
        CHECK(rc == 0 && has_progress(&o, "Validating API key (optional)...") &&
                  has_progress(&o, "Skipping Command Code validation endpoint; continuing with provided API key."),
              "optional probe 500 skipped: %s", err ? err : "?");
        free(err);
        s_free(&o);
        script_t fb = {.answers = {"forbidden"}};
        rc = login("commandcode", &fb, &err);
        CHECK(rc == 0, "trustForbidden 403 accepted: %s", err ? err : "?");
        free(err);
        s_free(&fb);
        script_t un = {.answers = {"nope"}};
        rc = login("commandcode", &un, &err);
        CHECK(rc != 0, "optional probe 401 rejects");
        free(err);
        s_free(&un);

        script_t emp = {.answers = {"  "}};
        rc = login("xai", &emp, &err);
        CHECK(rc != 0 && str_eq(err, "API key is required"), "empty key: %s", err ? err : "(none)");
        free(err);
        s_free(&emp);
        script_t ol = {.answers = {""}};
        rc = login("ollama", &ol, &err);
        c = stored("ollama");
        CHECK(rc == 0 && !c, "ollama empty fallback stores nothing: %s", err ? err : "");
        json_free(c);
        free(err);
        s_free(&ol);

        unsetenv("COREWEAVE_PROJECT");
        unsetenv("WANDB_INFERENCE_PROJECT");
        unsetenv("WANDB_PROJECT");
        script_t cw = {.answers = {"good-key"}};
        rc = login("coreweave", &cw, &err);
        CHECK(rc != 0 && err && strstr(err, "requires OpenAI-Project"), "coreweave missing project: %s", err ? err : "(none)");
        free(err);
        s_free(&cw);
        setenv("COREWEAVE_PROJECT", "team/proj", 1);
        script_t cw2 = {.answers = {"good-key"}};
        rc = login("coreweave", &cw2, &err);
        CHECK(rc == 0, "coreweave headers hook: %s", err ? err : "?");
        free(err);
        s_free(&cw2);
    }

    /* ---- multi-prompt custom logins ---- */
    {
        script_t s = {.answers = {"", "good-key", "Cookie: a=1; b=2"}};
        int rc = login("alibaba-token-plan", &s, &err);
        CHECK(rc == 0 && s.prompts.n == 3, "token plan login: %s", err ? err : "?");
        json_t *c = stored("alibaba-token-plan");
        json_t *k = json_parse_str(json_get_str(c, "key") ? json_get_str(c, "key") : "");
        CHECK(str_eq(json_get_str(k, "token"), "good-key") && str_eq(json_get_str(k, "cookie"), "a=1; b=2") && !json_get(k, "baseUrl"),
              "token plan credential: %s", json_get_str(c, "key") ? json_get_str(c, "key") : "(null)");
        json_free(k);
        json_free(c);
        free(err);
        s_free(&s);
        script_t bc = {.answers = {"1", "good-key", "justavalue"}};
        rc = login("alibaba-token-plan", &bc, &err);
        CHECK(rc != 0 && err && strstr(err, "Invalid QwenCloud Cookie header"), "token plan bad cookie: %s", err ? err : "(none)");
        free(err);
        s_free(&bc);

        /* omp 3dc2653436 / 9e490848e0: Otari asks for the region first; only an explicit non-US pick is stored */
        unsetenv("OTARI_BASE_URL");
        script_t ot = {.answers = {"2", "good-key"}};
        rc = login("otari", &ot, &err);
        c = stored("otari");
        CHECK(rc == 0 && ot.prompts.n == 2 &&
                  str_eq(json_get_str(c, "key"), "{\"token\":\"good-key\",\"baseUrl\":\"https://eu.api.otari.ai/api/v1\"}"),
              "otari eu login: %s / %s", err ? err : "-", json_get_str(c, "key") ? json_get_str(c, "key") : "(null)");
        /* omp be1b546246: the key page is /keys */
        CHECK(str_eq(ot.url, "https://app.otari.ai/keys") &&
                  str_eq(ot.instructions, "Create a workspace API key in Otari (API keys) and paste it here"),
              "otari auth page: %s", ot.url ? ot.url : "(null)");
        json_free(c);
        free(err);
        err = NULL;
        s_free(&ot);
        script_t ou = {.answers = {"", "good-key"}};
        rc = login("otari", &ou, &err);
        c = stored("otari");
        CHECK(rc == 0 && str_eq(json_get_str(c, "key"), "good-key"), "otari us login: %s", err ? err : "-");
        json_free(c);
        free(err);
        err = NULL;
        s_free(&ou);
        script_t ob = {.answers = {"1", "bad-key"}};
        rc = login("otari", &ob, &err);
        CHECK(rc != 0, "otari bad key accepted");
        free(err);
        err = NULL;
        s_free(&ob);

        script_t cf = {.answers = {" tok ", "acct", "gw"}};
        rc = login("cloudflare-ai-gateway", &cf, &err);
        c = stored("cloudflare-ai-gateway");
        CHECK(rc == 0 && str_eq(json_get_str(c, "key"), "{\"token\":\"tok\",\"accountId\":\"acct\",\"gatewayId\":\"gw\"}"), "cloudflare gateway");
        json_free(c);
        free(err);
        s_free(&cf);
        script_t cw = {.answers = {"tok", ""}};
        rc = login("cloudflare-workers-ai", &cw, &err);
        CHECK(rc != 0 && str_eq(err, "Cloudflare account ID is required"), "cloudflare account required: %s", err ? err : "(none)");
        free(err);
        s_free(&cw);

        script_t cancel = {.answers = {NULL}};
        rc = login("cloudflare-workers-ai", &cancel, &err);
        CHECK(rc != 0 && str_eq(err, "Login cancelled"), "cancelled prompt: %s", err ? err : "(none)");
        free(err);
        s_free(&cancel);

        script_t sf = {.answers = {"http://evil.example.com"}};
        rc = login("snowflake", &sf, &err);
        CHECK(rc != 0 && str_eq(err, "Snowflake account URL must use https"), "snowflake https only: %s", err ? err : "(none)");
        free(err);
        s_free(&sf);
    }

    /* ---- Google AI Ultra: the DPoP-bound refresh (server nonce retry) and the revoking sign-out ---- */
    {
        json_t *row = json_obj();
        json_set_str(row, "type", "oauth");
        json_set_str(row, "access", "gu-a1");
        json_set_str(row, "refresh", "gu-r1");
        json_set_int(row, "expires", 1000);
        json_set(row, "dpopKey", dpop_generate_key());
        peer_write("google-ai-ultra", row);
        json_free(row);
        auth_reload();
        char *k = auth_get_api_key("google-ai-ultra");
        CHECK(str_eq(k, "gu-a2"), "ultra refresh: %s", k ? k : "(none)");
        free(k);
        json_t *c = stored("google-ai-ultra");
        CHECK(str_eq(json_get_str(c, "dpopNonce"), "gn-1") && str_eq(json_get_str(c, "refresh"), "gu-r1") &&
                  dpop_valid_key(json_get(c, "dpopKey")) && json_get_int(c, "expires", 0) > now_ms() + 3000000,
              "ultra refresh stores the nonce and keeps the key");
        json_free(c);
        json_t *log = mock_log(port);
        CHECK(count_req(log, "/gtok/token") == 2, "ultra refresh retried once with the server nonce");
        json_free(log);
        CHECK(auth_logout("google-ai-ultra") == 0, "ultra sign-out");
        log = mock_log(port);
        const json_t *rv = last_req(log, "/gtok/revoke");
        CHECK(rv && str_eq(json_get_str(json_get_obj(rv, "form"), "token"), "gu-r1"), "ultra sign-out revokes the grant");
        json_free(log);
        c = stored("google-ai-ultra");
        CHECK(c == NULL, "ultra sign-out removes the credential");
        json_free(c);
    }
    /* ---- loginFollowUps: a grant without the plan scope leaves the plan off, else the terms notice; then manage-url ---- */
    {
        json_t *row = json_obj();
        json_set_str(row, "type", "oauth");
        json_set_str(row, "access", "gu-a1");
        json_set_str(row, "refresh", "gu-r1");
        json_set_int(row, "expires", now_ms() + 3600000);
        json_set_str(row, "scope", "openid email");
        peer_write("google-ai-ultra", row);
        auth_reload();
        json_t *fu = auth_login_follow_ups("google-ai-ultra", "/login google-ai-ultra");
        CHECK(json_len(fu) == 2 && str_eq(json_get_str(json_at(fu, 0), "tone"), "warning") &&
                  str_eq(json_get_str(json_at(fu, 0), "text"),
                         "Google AI Ultra is off: the sign-in did not grant it. Run /login google-ai-ultra to turn it on.") &&
                  str_eq(json_get_str(json_at(fu, 1), "tone"), "dim") &&
                  str_eq(json_get_str(json_at(fu, 1), "text"), "Manage omc's access: https://myaccount.google.com/connections"),
              "ultra follow-ups without the plan scope");
        json_free(fu);
        json_set_str(row, "scope", "openid https://www.googleapis.com/auth/generative-language.peruserquota email");
        peer_write("google-ai-ultra", row);
        auth_reload();
        fu = auth_login_follow_ups("google-ai-ultra", "/login google-ai-ultra");
        CHECK(json_len(fu) == 2 && str_starts(json_get_str(json_at(fu, 0), "text"), "Google AI Ultra requests follow the Gemini API Unpaid Services Terms"),
              "ultra follow-ups with the plan scope show the terms notice");
        json_free(fu);
        fu = auth_login_follow_ups("anthropic", "/login anthropic");
        CHECK(json_len(fu) == 0, "no follow-ups without notice rules");
        json_free(fu);
        json_free(row);
        auth_logout("google-ai-ultra");
    }
    test_dpop_proof();

    if (mock > 0) {
        kill(mock, SIGTERM);
        waitpid(mock, NULL, 0);
    }
    char *cmd = xasprintf("rm -rf '%s'", dir);
    if (system(cmd) != 0) {}
    free(cmd);
    free(rw);
    free(base);
    if (failures) fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
