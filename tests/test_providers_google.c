/*
 * test_providers_google.c - offline tests for google-vertex ADC: RS256 JWT signing (verified with libcrypto against a
 * key generated here), ADC token exchange/caching/impersonation, leaked-thinking healing and the generateContent
 * finish mapping. Network flows run against an in-process loopback HTTP server; no real credentials.
 */
#include "ai/ai.h"
#include "ai/google_auth.h"
#include "ai/provider_google.h"
#include "ai/think_heal.h"
#include "core/fs.h"

#include <math.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

char *ai_env_api_key(const char *provider) {
    (void)provider;
    return NULL;
}

static int g_fail, g_pass;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (c) g_pass++;                                                                                               \
        else {                                                                                                         \
            g_fail++;                                                                                                  \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c);                                      \
        }                                                                                                              \
    } while (0)
#define CHECK_STR(a, b)                                                                                                \
    do {                                                                                                               \
        const char *a_ = (a), *b_ = (b);                                                                               \
        if (str_eq(a_, b_)) g_pass++;                                                                                  \
        else {                                                                                                         \
            g_fail++;                                                                                                  \
            fprintf(stderr, "%s:%d: '%s' != '%s'\n", __FILE__, __LINE__, a_ ? a_ : "(null)", b_ ? b_ : "(null)");      \
        }                                                                                                              \
    } while (0)
#define CHECK_INT(a, b)                                                                                                \
    do {                                                                                                               \
        long long a_ = (long long)(a), b_ = (long long)(b);                                                            \
        if (a_ == b_) g_pass++;                                                                                        \
        else {                                                                                                         \
            g_fail++;                                                                                                  \
            fprintf(stderr, "%s:%d: %s = %lld, expected %lld\n", __FILE__, __LINE__, #a, a_, b_);                      \
        }                                                                                                              \
    } while (0)

/* JSON with single quotes for readability */
static json_t *JQ(const char *s) {
    char *t = xstrdup(s);
    for (char *p = t; *p; p++)
        if (*p == '\'') *p = '"';
    char *err = NULL;
    json_t *j = json_parse(t, strlen(t), &err);
    if (!j) {
        fprintf(stderr, "bad test json: %s\n%s\n", err ? err : "?", t);
        exit(2);
    }
    free(err);
    free(t);
    return j;
}

static const char *P(const json_t *j, const char *path) { return json_sv(json_path(j, path)); }

static ai_model_t mk_model(json_t *raw) {
    ai_model_t m = {0};
    m.raw = raw;
    m.id = json_get_str(raw, "id");
    m.name = m.id;
    m.api = json_get_str(raw, "api");
    m.provider = json_get_str(raw, "provider");
    m.base_url = json_get_str(raw, "baseUrl");
    if (!m.base_url) m.base_url = "";
    m.reasoning = json_get_bool(raw, "reasoning", false);
    json_t *in;
    json_arr_foreach(json_get(raw, "input"), i, in) {
        if (str_eq(json_sv(in), "image")) m.input_image = true;
    }
    m.context_window = json_get_int(raw, "contextWindow", 128000);
    m.max_tokens = json_get_int(raw, "maxTokens", 32000);
    m.compat = json_get_obj(raw, "compat");
    m.thinking = json_get_obj(raw, "thinking");
    return m;
}

/* ====================================================================== loopback HTTP server */

typedef struct {
    int status;
    const char *ctype;
    char *body; /* owned */
} reply_t;

typedef reply_t (*route_fn)(const char *method, const char *path, const http_headers_t *h, const char *body);

static int g_port;
static route_fn g_route;
static int g_hits;
static pthread_mutex_t g_srv_mu = PTHREAD_MUTEX_INITIALIZER;

static void *server_main(void *arg) {
    int lfd = (int)(intptr_t)arg;
    for (;;) {
        int c = accept(lfd, NULL, NULL);
        if (c < 0) continue;
        sb_t in = SB_INIT;
        char buf[8192];
        size_t hdr_end = 0, need = 0;
        for (;;) {
            ssize_t n = recv(c, buf, sizeof buf, 0);
            if (n <= 0) break;
            sb_appendn(&in, buf, (size_t)n);
            if (!hdr_end) {
                char *e = strstr(in.s, "\r\n\r\n");
                if (e) {
                    hdr_end = (size_t)(e - in.s) + 4;
                    const char *cl = str_istr(in.s, "content-length:");
                    need = cl && cl < e ? (size_t)strtoul(cl + 15, NULL, 10) : 0;
                }
            }
            if (hdr_end && in.len >= hdr_end + need) break;
        }
        if (!hdr_end) {
            sb_free(&in);
            close(c);
            continue;
        }
        char method[16] = {0}, path[2048] = {0};
        sscanf(in.s, "%15s %2047s", method, path);
        http_headers_t h = {0};
        char *line = strstr(in.s, "\r\n") + 2;
        while (line < in.s + hdr_end - 2) {
            char *eol = strstr(line, "\r\n");
            char *colon = memchr(line, ':', (size_t)(eol - line));
            if (colon) {
                char *k = xstrndup(line, (size_t)(colon - line));
                const char *v = colon + 1;
                while (*v == ' ') v++;
                char *val = xstrndup(v, (size_t)(eol - v));
                http_headers_add(&h, k, val);
                free(k);
                free(val);
            }
            line = eol + 2;
        }
        char *body = xstrndup(in.s + hdr_end, need);
        pthread_mutex_lock(&g_srv_mu);
        g_hits++;
        reply_t r = g_route(method, path, &h, body);
        pthread_mutex_unlock(&g_srv_mu);
        const char *rb = r.body ? r.body : "";
        char *head = xasprintf("HTTP/1.1 %d X\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", r.status,
                               r.ctype ? r.ctype : "application/json", strlen(rb));
        if (send(c, head, strlen(head), MSG_NOSIGNAL) < 0 || send(c, rb, strlen(rb), MSG_NOSIGNAL) < 0) {}
        free(head);
        free(r.body);
        free(body);
        http_headers_free(&h);
        sb_free(&in);
        close(c);
    }
    return NULL;
}

static void start_server(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 16)) {
        perror("bind");
        exit(2);
    }
    socklen_t al = sizeof a;
    getsockname(fd, (struct sockaddr *)&a, &al);
    g_port = ntohs(a.sin_port);
    pthread_t t;
    pthread_create(&t, NULL, server_main, (void *)(intptr_t)fd);
    pthread_detach(t);
}

static reply_t R(int status, const char *ctype, const char *body) {
    reply_t r = {status, ctype, body ? xstrdup(body) : NULL};
    return r;
}

static char *form_get(const char *body, const char *key) {
    size_t kl = strlen(key);
    for (const char *p = body; p && *p;) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            const char *v = p + kl + 1;
            char *raw = xstrndup(v, strcspn(v, "&"));
            char *d = url_decode(raw);
            free(raw);
            return d;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return NULL;
}

/* ====================================================================== JWT */

static EVP_PKEY *g_key;
static char *g_key_pem; /* PKCS#8 */

static void make_key(void) {
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
    EVP_PKEY_keygen_init(ctx);
    EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048);
    EVP_PKEY_keygen(ctx, &g_key);
    EVP_PKEY_CTX_free(ctx);
    BIO *b = BIO_new(BIO_s_mem());
    PEM_write_bio_PrivateKey(b, g_key, NULL, NULL, 0, NULL, NULL);
    char *data;
    long n = BIO_get_mem_data(b, &data);
    g_key_pem = xstrndup(data, (size_t)n);
    BIO_free(b);
}

static unsigned char *b64url_decode(const char *s, size_t len, size_t *out) {
    char *t = xmalloc(len + 4);
    size_t n = 0;
    for (size_t i = 0; i < len; i++) t[n++] = s[i] == '-' ? '+' : s[i] == '_' ? '/' : s[i];
    while (n % 4) t[n++] = '=';
    unsigned char *d = base64_decode(t, n, out);
    free(t);
    return d;
}

/* verify an RS256 JWT against g_key; returns the decoded claims (owned) or NULL */
static json_t *jwt_verify(const char *jwt, json_t **header_out) {
    const char *d1 = strchr(jwt, '.'), *d2 = d1 ? strchr(d1 + 1, '.') : NULL;
    if (!d2) return NULL;
    size_t sl;
    unsigned char *sig = b64url_decode(d2 + 1, strlen(d2 + 1), &sl);
    EVP_MD_CTX *md = EVP_MD_CTX_new();
    bool ok = EVP_DigestVerifyInit(md, NULL, EVP_sha256(), NULL, g_key) == 1 &&
              EVP_DigestVerifyUpdate(md, jwt, (size_t)(d2 - jwt)) == 1 && EVP_DigestVerifyFinal(md, sig, sl) == 1;
    EVP_MD_CTX_free(md);
    free(sig);
    if (!ok) return NULL;
    size_t n;
    unsigned char *h = b64url_decode(jwt, (size_t)(d1 - jwt), &n);
    if (header_out) *header_out = json_parse((char *)h, n, NULL);
    free(h);
    unsigned char *c = b64url_decode(d1 + 1, (size_t)(d2 - d1 - 1), &n);
    json_t *claims = json_parse((char *)c, n, NULL);
    free(c);
    return claims;
}

static void test_jwt(void) {
    json_t *claims = JQ("{'iss':'sa@proj.iam.gserviceaccount.com','scope':'s','aud':'a','exp':2,'iat':1}");
    char *err = NULL;
    char *jwt = google_jwt_rs256(claims, g_key_pem, "kid-1", &err);
    CHECK(jwt != NULL);
    json_t *hdr = NULL;
    json_t *got = jwt ? jwt_verify(jwt, &hdr) : NULL;
    CHECK(got != NULL);
    CHECK(json_equal(got, claims));
    CHECK_STR(json_get_str(hdr, "alg"), "RS256");
    CHECK_STR(json_get_str(hdr, "typ"), "JWT");
    CHECK_STR(json_get_str(hdr, "kid"), "kid-1");
    CHECK(strchr(jwt, '=') == NULL && strchr(jwt, '+') == NULL);
    /* tampering breaks the signature */
    char *bad = xstrdup(jwt);
    bad[strchr(bad, '.') - bad + 3] ^= 1;
    json_t *nope = jwt_verify(bad, NULL);
    CHECK(nope == NULL);
    free(bad);
    json_free(got);
    json_free(hdr);
    free(jwt);
    /* a non-RSA / garbage key is rejected */
    jwt = google_jwt_rs256(claims, "-----BEGIN PRIVATE KEY-----\nAAAA\n-----END PRIVATE KEY-----\n", NULL, &err);
    CHECK(jwt == NULL && err != NULL);
    free(err);
    json_free(claims);
}

/* ====================================================================== ADC */

static reply_t adc_route(const char *method, const char *path, const http_headers_t *h, const char *body) {
    const char *auth = http_headers_get(h, "Authorization");
    if (!strcmp(path, "/token")) {
        char *gt = form_get(body, "grant_type");
        reply_t r = R(400, NULL, "{\"error\":\"invalid_grant\"}");
        if (str_eq(gt, "urn:ietf:params:oauth:grant-type:jwt-bearer")) {
            char *as = form_get(body, "assertion");
            json_t *c = as ? jwt_verify(as, NULL) : NULL;
            char *aud = xasprintf("http://127.0.0.1:%d/token", g_port);
            if (c && str_eq(json_get_str(c, "iss"), "sa@proj.iam.gserviceaccount.com") && str_eq(json_get_str(c, "aud"), aud) &&
                str_eq(json_get_str(c, "scope"), GOOGLE_CLOUD_PLATFORM_SCOPE) && json_get_int(c, "exp", 0) - json_get_int(c, "iat", 0) == 3600) {
                free(r.body);
                r = R(200, NULL, "{\"access_token\":\"ya29.sa-token\",\"expires_in\":3600,\"token_type\":\"Bearer\"}");
            }
            free(aud);
            json_free(c);
            free(as);
        } else if (str_eq(gt, "refresh_token")) {
            char *rt = form_get(body, "refresh_token"), *cs = form_get(body, "client_secret");
            if (str_eq(rt, "rt-1") && str_eq(cs, "secret-1")) {
                free(r.body);
                r = R(200, NULL, "{\"access_token\":\"ya29.user-token\",\"expires_in\":3600}");
            }
            free(rt);
            free(cs);
        }
        free(gt);
        return r;
    }
    if (!strcmp(path, "/v1/oauthtoken")) {
        /* Basic base64("workforce-client:workforce-secret"); body exactly grant_type + refresh_token */
        if (!str_eq(auth, "Basic d29ya2ZvcmNlLWNsaWVudDp3b3JrZm9yY2Utc2VjcmV0")) return R(401, NULL, "{\"error\":\"bad client\"}");
        if (str_eq(body, "grant_type=refresh_token&refresh_token=file-refresh"))
            return R(200, NULL, "{\"access_token\":\"first-access\",\"expires_in\":0,\"refresh_token\":\"rotated-refresh\"}");
        if (str_eq(body, "grant_type=refresh_token&refresh_token=rotated-refresh"))
            return R(200, NULL, "{\"access_token\":\"second-access\",\"expires_in\":3600}");
        return R(400, NULL, "{\"error\":\"invalid_grant\"}");
    }
    if (!strcmp(path, "/v1/projects/-/serviceAccounts/target@proj.iam.gserviceaccount.com:generateAccessToken")) {
        json_t *b = json_parse_str(body);
        bool ok = str_eq(auth, "Bearer ya29.user-token") && str_eq(json_get_str(b, "lifetime"), "3600s") &&
                  str_eq(P(b, "scope.0"), GOOGLE_CLOUD_PLATFORM_SCOPE) && str_eq(P(b, "delegates.0"), "d@x");
        json_free(b);
        return ok ? R(200, NULL, "{\"accessToken\":\"ya29.imp-token\",\"expireTime\":\"2099-01-01T00:00:00Z\"}")
                  : R(403, NULL, "{\"error\":{\"message\":\"denied\"}}");
    }
    if (str_starts(path, "/v1beta1/projects/proj-9/locations/us-central1/publishers/google/models/gemini-x:streamGenerateContent")) {
        if (!str_eq(auth, "Bearer ya29.sa-token")) return R(401, NULL, "{\"error\":{\"message\":\"bad token\"}}");
        return R(200, "text/event-stream",
                 "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{\"text\":\"vertex says hi\"}]},"
                 "\"finishReason\":\"STOP\"}],\"usageMetadata\":{\"promptTokenCount\":5,\"candidatesTokenCount\":3,"
                 "\"totalTokenCount\":8}}\n\n");
    }
    return R(404, NULL, "{}");
}

static char *g_tmp;

static void write_creds(const char *json) {
    char *p = path_join(g_tmp, "creds.json");
    fs_write(p, json, strlen(json));
    setenv("GOOGLE_APPLICATION_CREDENTIALS", p, 1);
    free(p);
    google_auth_reset_cache();
}

static void test_adc(void) {
    g_route = adc_route;
    char *err = NULL;
    /* explicit token wins and is never cached */
    setenv("GOOGLE_CLOUD_ACCESS_TOKEN", "ya29.explicit", 1);
    char *t = google_vertex_access_token(&err);
    CHECK_STR(t, "ya29.explicit");
    free(t);
    unsetenv("GOOGLE_CLOUD_ACCESS_TOKEN");

    /* service account -> RS256 JWT bearer grant (token_uri honoured), cached */
    json_t *sa = json_obj();
    json_set_str(sa, "type", "service_account");
    json_set_str(sa, "client_email", "sa@proj.iam.gserviceaccount.com");
    json_set_str(sa, "private_key", g_key_pem);
    json_set_str(sa, "private_key_id", "k1");
    char *tu = xasprintf("http://127.0.0.1:%d/token", g_port);
    json_set_str(sa, "token_uri", tu);
    char *saj = json_dump(sa, 0);
    write_creds(saj);
    int hits0 = g_hits;
    t = google_vertex_access_token(&err);
    CHECK_STR(t, "ya29.sa-token");
    if (!t) fprintf(stderr, "  adc err: %s\n", err ? err : "?");
    free(t);
    free(err);
    err = NULL;
    t = google_vertex_access_token(&err);
    CHECK_STR(t, "ya29.sa-token");
    free(t);
    CHECK_INT(g_hits - hits0, 1);

    /* authorized_user -> refresh grant with client secret */
    char *au = xasprintf("{\"type\":\"authorized_user\",\"client_id\":\"cid\",\"client_secret\":\"secret-1\","
                         "\"refresh_token\":\"rt-1\",\"token_uri\":\"%s\"}", tu);
    write_creds(au);
    t = google_vertex_access_token(&err);
    CHECK_STR(t, "ya29.user-token");
    free(t);

    /* impersonated service account: source credential, then iamcredentials generateAccessToken */
    char *imp = xasprintf("{\"type\":\"impersonated_service_account\",\"delegates\":[\"d@x\"],"
                          "\"service_account_impersonation_url\":\"http://127.0.0.1:%d/v1/projects/-/serviceAccounts/"
                          "target@proj.iam.gserviceaccount.com:generateAccessToken\",\"source_credentials\":%s}", g_port, au);
    write_creds(imp);
    t = google_vertex_access_token(&err);
    CHECK_STR(t, "ya29.imp-token");
    free(t);

    /* workforce ADC: refresh at the file's STS token_url with Basic client auth; a rotated token replaces the
     * file's on later refreshes (expires_in 0 forces the second exchange) */
    char *wf = xasprintf("{\"type\":\"external_account_authorized_user\",\"client_id\":\"workforce-client\","
                         "\"client_secret\":\"workforce-secret\",\"refresh_token\":\"file-refresh\","
                         "\"token_url\":\"http://127.0.0.1:%d/v1/oauthtoken\"}", g_port);
    write_creds(wf);
    int wf0 = g_hits;
    t = google_vertex_access_token(&err);
    CHECK_STR(t, "first-access");
    free(t);
    t = google_vertex_access_token(&err);
    CHECK_STR(t, "second-access");
    free(t);
    CHECK_INT(g_hits - wf0, 2);
    free(wf);

    /* unknown ADC types are rejected before any token request */
    write_creds("{\"type\":\"unrecognized_adc\",\"client_id\":\"id\",\"client_secret\":\"secret\",\"refresh_token\":\"token\"}");
    int un0 = g_hits;
    t = google_vertex_access_token(&err);
    CHECK(t == NULL && err && strstr(err, "Unsupported ADC credential type: unrecognized_adc"));
    CHECK_INT(g_hits - un0, 0);
    free(err);
    err = NULL;

    /* missing file named by GOOGLE_APPLICATION_CREDENTIALS */
    setenv("GOOGLE_APPLICATION_CREDENTIALS", "/nonexistent/creds.json", 1);
    google_auth_reset_cache();
    t = google_vertex_access_token(&err);
    CHECK(t == NULL && err && strstr(err, "points to a missing file"));
    free(err);
    err = NULL;

    /* env hook: ADC file + project + location */
    write_creds(saj);
    unsetenv("GOOGLE_CLOUD_API_KEY");
    setenv("GOOGLE_CLOUD_PROJECT", "proj-9", 1);
    unsetenv("GOOGLE_CLOUD_LOCATION");
    CHECK(!google_vertex_has_credentials());
    setenv("GOOGLE_CLOUD_LOCATION", "us-central1", 1);
    CHECK(google_vertex_has_credentials());

    /* full Vertex stream through ADC against a gateway baseUrl */
    char *base = xasprintf("http://127.0.0.1:%d", g_port);
    json_t *raw = JQ("{'id':'gemini-x','api':'google-vertex','provider':'google-vertex','reasoning':false,'maxTokens':1000}");
    json_set_str(raw, "baseUrl", base);
    ai_model_t m = mk_model(raw);
    json_t *msgs = JQ("[{'role':'user','content':'hi'}]");
    ai_context_t ctx = {.messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    o.max_retries = 0;
    json_t *msg = provider_google_stream(&m, &ctx, &o, NULL, NULL);
    CHECK_STR(json_get_str(msg, "stopReason"), "stop");
    CHECK_STR(P(msg, "content.0.text"), "vertex says hi");
    json_free(msg);
    unsetenv("GOOGLE_CLOUD_PROJECT");
    msg = provider_google_stream(&m, &ctx, &o, NULL, NULL);
    CHECK(strstr(json_get_str(msg, "errorMessage") ? json_get_str(msg, "errorMessage") : "", "requires a project ID"));
    json_free(msg);
    json_free(msgs);
    json_free(raw);
    free(base);
    unsetenv("GOOGLE_CLOUD_LOCATION");
    unsetenv("GOOGLE_APPLICATION_CREDENTIALS");
    free(imp);
    free(au);
    free(saj);
    free(tu);
    json_free(sa);
}

/* ====================================================================== think_heal */

typedef struct {
    sb_t text, thinking;
} heal_rec_t;

static void heal_cb(void *ud, int kind, const char *s, size_t n) {
    heal_rec_t *r = ud;
    if (kind == THINK_HEAL_IMPLIED_END) sb_append(&r->text, "[implied]");
    else sb_appendn(kind == THINK_HEAL_THINKING ? &r->thinking : &r->text, s, n);
}

static void heal_mode(bool implied, const char *const *chunks, const char *want_text, const char *want_thinking) {
    think_heal_t h;
    think_heal_init(&h);
    h.implied_open = implied;
    heal_rec_t r = {SB_INIT, SB_INIT};
    for (size_t i = 0; chunks[i]; i++) think_heal_feed(&h, chunks[i], strlen(chunks[i]), heal_cb, &r);
    think_heal_flush(&h, heal_cb, &r);
    CHECK_STR(sb_cstr(&r.text), want_text);
    CHECK_STR(sb_cstr(&r.thinking), want_thinking);
    think_heal_free(&h);
    sb_free(&r.text);
    sb_free(&r.thinking);
}

static void heal(const char *const *chunks, const char *want_text, const char *want_thinking) {
    heal_mode(false, chunks, want_text, want_thinking);
}

static void test_think_heal(void) {
    heal((const char *[]){"<thi", "nk>abc</th", "ink>tail", NULL}, "tail", "abc");
    heal((const char *[]){"plain text only", NULL}, "plain text only", "");
    heal((const char *[]){"use `<think>` literally", NULL}, "use `<think>` literally", "");
    heal((const char *[]){"```thinking\nreason\n", "```\nreply", NULL}, "\nreply", "reason\n");
    heal((const char *[]){"```thinking\na\n```rs\nfn x(){}\n```\nb\n```\nafter", NULL}, "\nafter", "a\n```rs\nfn x(){}\n```\nb\n");
    heal((const char *[]){"```c\n<think>x</think>\n```\n", NULL}, "```c\n<think>x</think>\n```\n", "");
    heal((const char *[]){"<thinking>unterminated", NULL}, "", "unterminated");
    heal((const char *[]){"a <", NULL}, "a <", "");
    /* implied opens (the central projector): a bare </think> is reported, split across chunks too */
    heal((const char *[]){"plan</think>answer", NULL}, "plan</think>answer", "");
    heal_mode(true, (const char *[]){"plan</th", "ink>answer", NULL}, "plan[implied]answer", "");
    heal_mode(true, (const char *[]){"plan</thinking>answer", NULL}, "plan</thinking>answer", "");
    heal_mode(true, (const char *[]){"<think>a</think>b", NULL}, "b", "a");
    heal_mode(true, (const char *[]){"x </th", NULL}, "x </th", "");
}

/* MALFORMED_RESPONSE: an error stop that keeps the chunk's usage; the shared classifier marks its finish message
 * transient on every transport (test_turn_recovery), so the stream attaches no errorId */
static void test_malformed_response_finish(void) {
    json_t *raw = json_parse_str("{\"id\":\"gemini-x\",\"api\":\"google-generative-ai\",\"provider\":\"google\"}");
    ai_model_t m;
    memset(&m, 0, sizeof m);
    m.id = "gemini-x";
    m.api = "google-generative-ai";
    m.provider = "google";
    m.raw = raw;
    static const char *const reasons[] = {"MALFORMED_RESPONSE", "MALFORMED_FUNCTION_CALL"};
    for (int i = 0; i < 2; i++) {
        google_sse_t s;
        google_sse_init(&s, &m, NULL, NULL);
        char *data = xasprintf("{\"candidates\":[{\"finishReason\":\"%s\"}],\"usageMetadata\":{\"promptTokenCount\":7,"
                               "\"candidatesTokenCount\":3,\"totalTokenCount\":10}}", reasons[i]);
        google_sse_event(&s, NULL, data, strlen(data));
        free(data);
        json_t *msg = google_sse_finish(&s, 0, NULL);
        CHECK(str_eq(json_get_str(msg, "stopReason"), "error"));
        char *want = xasprintf("Generation failed with finish reason: %s", reasons[i]);
        CHECK(str_eq(json_get_str(msg, "errorMessage"), want));
        free(want);
        CHECK(json_get_int(json_get(msg, "usage"), "input", 0) == 7);
        CHECK(json_get_int(json_get(msg, "usage"), "output", 0) == 3);
        CHECK(!json_get(msg, "errorId"));
        json_free(msg);
        google_sse_free(&s);
    }
    json_free(raw);
}

int main(void) {
    /* never touch real Google credentials */
    static const char *const vars[] = {"GOOGLE_APPLICATION_CREDENTIALS", "GOOGLE_CLOUD_ACCESS_TOKEN", "CLOUDSDK_AUTH_ACCESS_TOKEN",
                                       "GOOGLE_CLOUD_API_KEY", "GOOGLE_CLOUD_PROJECT", "GCP_PROJECT", "GCLOUD_PROJECT",
                                       "GOOGLE_VERTEX_LOCATION", "GOOGLE_CLOUD_LOCATION", "VERTEX_LOCATION",
                                       "HTTPS_PROXY", "HTTP_PROXY",
                                       "https_proxy", "http_proxy", "ALL_PROXY", "all_proxy"};
    for (size_t i = 0; i < ARRAY_LEN(vars); i++) unsetenv(vars[i]);
    g_tmp = fs_mktempdir("omc-gtest");
    setenv("HOME", g_tmp, 1);
    setenv("GCE_METADATA_HOST", "127.0.0.1:1", 1);
    http_global_init();
    make_key();
    start_server();
    test_malformed_response_finish();
    test_jwt();
    test_adc();
    test_think_heal();
    fs_rm_rf(g_tmp);
    printf("test_providers_google: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
