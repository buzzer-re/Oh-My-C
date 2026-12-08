/* gl.c - GitLab CLI (`glab`) runner and the helpers the `mr://` reader and the `gitlab` tool share (ports of omp's
 * utils/gitlab.ts, utils/forge-cli.ts, tools/glab-mr.ts, tools/gl-common.ts, tools/gl-view.ts and the glab half of
 * tools/github-cache.ts). omc keeps no forge view cache, so every view is fetched live. */
#include "tools/gl.h"

#include "core/fs.h"
#include "core/proc.h"
#include "text/yaml.h"
#include "tools/gh_int.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <unistd.h> /* mkdtemp on macOS */

#define GLAB_TIMEOUT_MS (5 * 60 * 1000)
#define GLAB_OUTPUT_LIMIT (8u * 1024 * 1024)

bool gl_available(void) {
    char *p = which("glab");
    bool ok = p != NULL;
    free(p);
    return ok;
}

/* ---------- runner (runForgeCli with GLAB_SPEC) ---------- */

int gl_run(const char *cwd, const strvec_t *args, bool trim, gh_res_t *r, char **err) {
    memset(r, 0, sizeof *r);
    if (!gl_available()) {
        *err = xstrdup("GitLab CLI (glab) is not installed. Install it from https://gitlab.com/gitlab-org/cli.");
        return -1;
    }
    char *fals = which("false");
    char *ssh_askpass = xasprintf("SSH_ASKPASS=%s", fals ? fals : "false");
    free(fals);
    /* FORGE_NON_INTERACTIVE_ENV + GLAB_NO_PROMPT/GLAB_CHECK_UPDATE/NO_COLOR; a bare name unsets the variable */
    const char *env[] = {"GIT_ASKPASS=true", "GIT_EDITOR=true", "GIT_TERMINAL_PROMPT=0", "LC_ALL", "LC_MESSAGES=C",
                         ssh_askpass, "GLAB_NO_PROMPT=1", "GLAB_CHECK_UPDATE=false", "NO_COLOR=1", NULL};
    const char **argv = xcalloc(args->n + 2, sizeof(char *));
    argv[0] = "glab";
    for (size_t i = 0; i < args->n; i++) argv[i + 1] = args->v[i];
    proc_opts_t o = {0};
    o.cwd = cwd;
    o.env_extra = env;
    o.timeout_ms = GLAB_TIMEOUT_MS;
    o.max_output = GLAB_OUTPUT_LIMIT;
    o.new_session = true;
    proc_result_t pr;
    int rc = proc_run(argv, &o, &pr);
    free(argv);
    free(ssh_askpass);
    char *joined = strvec_join(args, " ");
    if (rc != 0 || pr.spawn_errno) {
        *err = xasprintf("GitLab CLI command failed: glab %s", joined);
        free(joined);
        proc_result_free(&pr);
        return -1;
    }
    if (pr.timed_out) {
        *err = xasprintf("GitLab CLI command timed out: glab %s", joined);
        free(joined);
        proc_result_free(&pr);
        return -1;
    }
    free(joined);
    sb_t out = SB_INIT, er = SB_INIT;
    sb_appendn(&out, pr.out ? pr.out : "", pr.out_len);
    sb_appendn(&er, pr.err ? pr.err : "", pr.err_len);
    if (pr.truncated && pr.out_len >= GLAB_OUTPUT_LIMIT) {
        sb_append(&out, "\n[glab subprocess output truncated after 8 MiB]\n");
        r->out_truncated = true;
    }
    if (pr.truncated && pr.err_len >= GLAB_OUTPUT_LIMIT) sb_append(&er, "\n[glab subprocess output truncated after 8 MiB]\n");
    r->exit_code = pr.exit_code < 0 ? 1 : pr.exit_code;
    if (trim) {
        r->out = gh_js_trim(sb_cstr(&out));
        r->err = gh_js_trim(sb_cstr(&er));
        sb_free(&out);
        sb_free(&er);
    } else {
        r->out = sb_detach(&out);
        r->err = sb_detach(&er);
    }
    proc_result_free(&pr);
    return 0;
}

/* `word` at a word boundary in s (case-insensitive) */
static bool has_word_ci(const char *s, const char *word) {
    size_t n = strlen(word);
    for (const char *p = str_istr(s, word); p; p = str_istr(p + 1, word)) {
        bool before = p == s || !(isalnum((unsigned char)p[-1]) || p[-1] == '_');
        bool after = !(isalnum((unsigned char)p[n]) || p[n] == '_');
        if (before && after) return true;
    }
    return false;
}

/* GLAB_AUTH_FAILURE_PATTERN */
static bool glab_auth_failure(const char *m) {
    if (str_istr(m, "glab auth login") || str_istr(m, "401 Unauthorized") || str_istr(m, "has not been authenticated") ||
        str_istr(m, "token is expired") || has_word_ci(m, "invalid_grant") || has_word_ci(m, "invalid_token"))
        return true;
    for (const char *p = str_istr(m, "oauth2:"); p; p = str_istr(p + 1, "oauth2:")) { /* oauth2:\s*"?unauthorized_client */
        const char *q = p + 7;
        while (isspace((unsigned char)*q)) q++;
        if (*q == '"') q++;
        if (!strncasecmp(q, "unauthorized_client", 19)) return true;
    }
    return false;
}

/* normalizeHost: a bare `host[:port]` or a URL's host, lowercased; NULL when it is neither (owned) */
static char *glab_host(const char *raw) {
    if (!raw) return NULL;
    char *t = str_trim(raw);
    const char *c = t;
    size_t n = strlen(t);
    const char *sch = strstr(t, "://");
    if (sch) { /* new URL(raw).host */
        c = sch + 3;
        n = strcspn(c, "/?#");
        const char *at = memchr(c, '@', n);
        if (at) n -= (size_t)(at + 1 - c), c = at + 1;
    }
    char *h = xstrndup(c, n);
    free(t);
    for (char *p = h; *p; p++) *p = (char)tolower((unsigned char)*p);
    size_t k = strspn(h, "abcdefghijklmnopqrstuvwxyz0123456789.-");
    bool ok = k > 0 && (!h[k] || (h[k] == ':' && h[k + 1] && strspn(h + k + 1, "0123456789") == strlen(h + k + 1)));
    if (!ok) {
        free(h);
        return NULL;
    }
    return h;
}

/* extractHostFromRepoArg: a URL, or the first path segment when it looks like a host */
static char *glab_repo_host(const char *v) {
    if (strstr(v, "://")) return glab_host(v);
    char *first = xstrndup(v, strcspn(v, "/"));
    char *r = *first && (strchr(first, '.') || strchr(first, ':') || !strcasecmp(first, "localhost")) ? glab_host(first) : NULL;
    free(first);
    return r;
}

/* extractGlabHost: --hostname, then -R/--repo, then a URL in the message, then GITLAB_HOST/GITLAB_URI/GITLAB_URL/GL_HOST */
static char *glab_target_host(const strvec_t *args, const char *msg) {
    char *h = NULL;
    for (size_t i = 0; !h && i < args->n; i++) {
        const char *a = args->v[i];
        if (!strcmp(a, "--hostname") && i + 1 < args->n) h = glab_host(args->v[i + 1]);
        else if (str_starts(a, "--hostname=")) h = glab_host(a + 11);
    }
    for (size_t i = 0; !h && i < args->n; i++) {
        const char *a = args->v[i];
        if ((!strcmp(a, "-R") || !strcmp(a, "--repo")) && i + 1 < args->n) h = glab_repo_host(args->v[i + 1]);
        else if (str_starts(a, "-R=")) h = glab_repo_host(a + 3);
        else if (str_starts(a, "--repo=")) h = glab_repo_host(a + 7);
    }
    /* MESSAGE_URL_HOST_PATTERN: https?://(host(:port)?) before `/`, a quote, whitespace or the end */
    for (const char *p = str_istr(msg, "http"); !h && p; p = str_istr(p + 1, "http")) {
        const char *q = p + 4;
        if (*q == 's' || *q == 'S') q++;
        if (strncmp(q, "://", 3)) continue;
        q += 3;
        size_t n = strspn(q, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-");
        if (!n) continue;
        size_t end = n;
        if (q[n] == ':' && isdigit((unsigned char)q[n + 1])) {
            size_t d = strspn(q + n + 1, "0123456789");
            char t = q[n + 1 + d];
            if (!t || t == '/' || t == '"' || t == '\'' || isspace((unsigned char)t)) end = n + 1 + d;
        }
        char t = q[end];
        if (end == n && !(!t || t == '/' || t == '"' || t == '\'' || isspace((unsigned char)t))) continue;
        char *cand = xstrndup(q, end);
        h = glab_host(cand);
        free(cand);
    }
    static const char *const ENV_KEYS[] = {"GITLAB_HOST", "GITLAB_URI", "GITLAB_URL", "GL_HOST"};
    for (size_t i = 0; !h && i < ARRAY_LEN(ENV_KEYS); i++) h = glab_host(env_get(ENV_KEYS[i]));
    return h;
}

/* formatGlabFailure: an OAuth failure (expired or revoked token included) names the host to log in to */
static char *glab_failure(const strvec_t *args, const char *out, const char *err) {
    char *msg = gh_js_trim(err && *err ? err : out ? out : "");
    if (glab_auth_failure(msg)) {
        char *host = glab_target_host(args, msg);
        free(msg);
        if (!host) return xstrdup("GitLab CLI is not authenticated. Run `glab auth login`.");
        char *r = xasprintf("GitLab CLI is not authenticated for %s. Run `glab auth login --hostname %s`.", host, host);
        free(host);
        return r;
    }
    if (*msg) return msg;
    free(msg);
    char *j = strvec_join(args, " ");
    char *r = xasprintf("GitLab CLI command failed: glab %s", j);
    free(j);
    return r;
}

json_t *gl_json(const char *cwd, const strvec_t *args, char **err) {
    gh_res_t r;
    if (gl_run(cwd, args, true, &r, err) != 0) return NULL;
    json_t *v = NULL;
    if (r.exit_code != 0) *err = glab_failure(args, r.out, r.err);
    else if (!r.out || !*r.out) *err = xstrdup("GitLab CLI returned empty output.");
    else if (!(v = json_parse(r.out, strlen(r.out), NULL))) *err = xstrdup("GitLab CLI returned invalid JSON output.");
    gh_res_free(&r);
    return v;
}

char *gl_text(const char *cwd, const strvec_t *args, bool trim, char **err) {
    gh_res_t r;
    if (gl_run(cwd, args, trim, &r, err) != 0) return NULL;
    char *out = NULL;
    if (r.exit_code != 0) *err = glab_failure(args, r.out, r.err);
    else out = xstrdup(r.out ? r.out : "");
    gh_res_free(&r);
    return out;
}

/* ---------- patterns and URLs ---------- */

bool gl_segment_ok(const char *s) {
    if (!s || !*s) return false;
    for (; *s; s++)
        if (!isalnum((unsigned char)*s) && !strchr("_.-", *s)) return false;
    return true;
}

bool gl_host_ok(const char *s) {
    if (!s) return false;
    const char *p = s;
    while (*p && (isalnum((unsigned char)*p) || *p == '.' || *p == '-')) p++;
    if (p == s) return false;
    if (!*p) return true;
    if (*p != ':' || !p[1]) return false;
    for (p++; *p; p++)
        if (!isdigit((unsigned char)*p)) return false;
    return true;
}

bool gl_is_host_segment(const char *s) { return strchr(s, '.') || strchr(s, ':') || !strcmp(s, "localhost"); }

static void lower(char *s) {
    for (; s && *s; s++) *s = (char)tolower((unsigned char)*s);
}

/* new URL(value) for an absolute URL: lowercased scheme, whether userinfo carries a name or password, URL.host
 * (lowercased, default http/https port dropped) and the pathname; false when it does not parse */
typedef struct {
    char *scheme, *host, *path;
    bool creds;
} glurl_t;

static void glurl_free(glurl_t *u) {
    free(u->scheme);
    free(u->host);
    free(u->path);
}

static bool glurl_parse(const char *s, glurl_t *u) {
    memset(u, 0, sizeof *u);
    const char *c = strstr(s, "://");
    if (!c || c == s) return false;
    for (const char *p = s; p < c; p++)
        if (!isalnum((unsigned char)*p) && !strchr("+-.", *p)) return false;
    if (!isalpha((unsigned char)*s)) return false;
    const char *auth = c + 3;
    size_t alen = strcspn(auth, "/?#\\");
    const char *at = NULL;
    for (const char *p = auth; p < auth + alen; p++)
        if (*p == '@') at = p;
    const char *hs = at ? at + 1 : auth;
    if (hs >= auth + alen) return false;
    for (const char *p = hs; p < auth + alen; p++)
        if (isspace((unsigned char)*p) || strchr("<>^|%\"", *p)) return false;
    u->scheme = xstrndup(s, (size_t)(c - s));
    lower(u->scheme);
    u->creds = at && !(at == auth || (at == auth + 1 && *auth == ':'));
    u->host = xstrndup(hs, (size_t)(auth + alen - hs));
    lower(u->host);
    char *colon = strrchr(u->host, ':');
    if (colon && ((!strcmp(u->scheme, "https") && !strcmp(colon + 1, "443")) ||
                  (!strcmp(u->scheme, "http") && !strcmp(colon + 1, "80")) || !colon[1]))
        *colon = 0;
    const char *path = auth + alen;
    size_t plen = strcspn(path, "?#");
    u->path = plen ? xstrndup(path, plen) : xstrdup("/");
    for (char *p = u->path; *p; p++)
        if (*p == '\\') *p = '/';
    return true;
}

static bool is_http_url(const char *s) { return !strncasecmp(s, "http://", 7) || !strncasecmp(s, "https://", 8); }

char *gl_project_from_web_url(const char *web) {
    if (!web) return NULL;
    glurl_t u;
    if (!glurl_parse(web, &u)) return NULL;
    char *r = NULL;
    if (!strcmp(u.scheme, "http") || !strcmp(u.scheme, "https")) {
        strvec_t segs = str_split(u.path, "/");
        sb_t b = SB_INIT;
        sb_append(&b, u.host);
        size_t n = 0;
        bool ok = true;
        for (size_t i = 0; i < segs.n; i++) {
            if (!*segs.v[i]) continue;
            if (!gl_segment_ok(segs.v[i])) ok = false;
            sb_appendf(&b, "/%s", segs.v[i]);
            n++;
        }
        strvec_free(&segs);
        if (ok && n >= 2) r = sb_detach(&b);
        else sb_free(&b);
    }
    glurl_free(&u);
    return r;
}

void gl_ref_free(gl_ref_t *r) {
    free(r->host);
    free(r->path);
    free(r->full);
    memset(r, 0, sizeof *r);
}

static void ref_set(gl_ref_t *r, const char *host, const char *path) {
    r->host = xstrdup(host);
    lower(r->host);
    r->path = xstrdup(path);
    r->full = xasprintf("%s/%s", r->host, r->path);
}

/* ---------- default project (CwdLookupMemo; failures are not cached) ---------- */

static pthread_mutex_t g_memo_mu = PTHREAD_MUTEX_INITIALIZER;
static json_t *g_memo; /* cwd -> project */

char *gl_default_project(const char *cwd, char **err) {
    char *key = path_real(cwd);
    if (!key) key = xstrdup(cwd);
    pthread_mutex_lock(&g_memo_mu);
    const char *hit = json_get_str(g_memo, key);
    char *r = hit ? xstrdup(hit) : NULL;
    pthread_mutex_unlock(&g_memo_mu);
    if (r) {
        free(key);
        return r;
    }
    strvec_t a = gh_args("repo", "view", "-F", "json", NULL);
    json_t *v = gl_json(cwd, &a, err);
    strvec_free(&a);
    if (v) {
        const json_t *web = json_get(v, "web_url");
        r = gl_project_from_web_url(json_is_str(web) ? json_sv(web) : "");
        const char *http = json_get_str(v, "http_url_to_repo");
        if (!r && http) {
            char *h = xstrdup(http);
            size_t n = strlen(h);
            if (n > 4 && !strcmp(h + n - 4, ".git")) h[n - 4] = 0;
            r = gl_project_from_web_url(h);
            free(h);
        }
        if (!r) {
            char *w = gh_jsv(web);
            *err = xasprintf("GitLab CLI returned an unrecognized project URL: %s", w);
            free(w);
        }
        json_free(v);
    }
    if (r) {
        pthread_mutex_lock(&g_memo_mu);
        if (!g_memo) g_memo = json_obj();
        json_set_str(g_memo, key, r);
        pthread_mutex_unlock(&g_memo_mu);
    }
    free(key);
    return r;
}

/* ---------- host trust (assertGitlabHostTrustedForEnvToken) ---------- */

/* getGlabConfigPath: GLAB_CONFIG_DIR, legacy ~/.config/glab-cli, then XDG / macOS / Windows; first existing, else first */
static char *glab_config_path(void) {
    const char *ov = getenv("GLAB_CONFIG_DIR");
    if (ov && *ov) return path_join(ov, "config.yml");
    const char *home = home_env() ? home_env() : "";
    char *first = path_join3(home, ".config/glab-cli", "config.yml");
    if (fs_exists(first)) return first;
    const char *xdg = getenv("XDG_CONFIG_HOME");
    char *second = NULL;
    if (xdg && *xdg) second = path_join3(xdg, "glab-cli", "config.yml");
#ifdef __APPLE__
    else second = path_join3(home, "Library/Application Support/glab-cli", "config.yml");
#elif defined(_WIN32)
    else {
        const char *lad = getenv("LOCALAPPDATA");
        char *base = lad && *lad ? xstrdup(lad) : path_join(home, "AppData/Local");
        second = path_join3(base, "glab-cli", "config.yml");
        free(base);
    }
#endif
    if (second && fs_exists(second)) {
        free(first);
        return second;
    }
    free(second);
    return first;
}

static const char *const GITLAB_TOKEN_ENV_VARS[] = {"GITLAB_TOKEN", "GITLAB_ACCESS_TOKEN", "OAUTH_TOKEN"};
static const char *const DEFAULT_HOST_ENV_VARS[] = {"GITLAB_HOST", "GITLAB_URI", "GITLAB_URL", "GL_HOST"};

/* `new URL(value.includes("://") ? value : `https://${value}`)` of a host env var */
static bool env_host_url(const char *name, glurl_t *u) {
    const char *raw = getenv(name);
    if (!raw) return false;
    char *v = gh_js_trim(raw);
    bool ok = false;
    if (*v) {
        char *full = strstr(v, "://") ? xstrdup(v) : xasprintf("https://%s", v);
        ok = glurl_parse(full, u);
        free(full);
    }
    free(v);
    return ok;
}

/* gitlabHostFromEnv: the first of GITLAB_HOST / GITLAB_URI / GITLAB_URL / GL_HOST that parses to a valid host without
 * userinfo (owned) or NULL */
static char *gl_host_from_env(void) {
    for (size_t i = 0; i < ARRAY_LEN(DEFAULT_HOST_ENV_VARS); i++) {
        glurl_t u;
        if (!env_host_url(DEFAULT_HOST_ENV_VARS[i], &u)) continue;
        char *h = !u.creds && gl_host_ok(u.host) ? xstrdup(u.host) : NULL;
        glurl_free(&u);
        if (h) return h;
    }
    return NULL;
}

bool gl_host_trusted(const char *host, const char *cwd, char **err) {
    bool any = false;
    for (size_t i = 0; i < ARRAY_LEN(GITLAB_TOKEN_ENV_VARS); i++) any |= getenv(GITLAB_TOKEN_ENV_VARS[i]) && *getenv(GITLAB_TOKEN_ENV_VARS[i]);
    if (!any) return true;
    strvec_t t = {0};
    strvec_push(&t, "gitlab.com");
    /* the configured default host, validated like any other (omp 0c12a9bf06) */
    char *envh = gl_host_from_env();
    if (envh && !strvec_contains(&t, envh)) strvec_push(&t, envh);
    free(envh);
    bool ok = strvec_contains(&t, host);
    if (!ok) {
        char *cp = glab_config_path();
        size_t len = 0;
        char *text = fs_read(cp, &len);
        free(cp);
        if (text) {
            json_t *cfg = yaml_parse(text, len, NULL);
            const char *k;
            json_t *v;
            json_obj_foreach(json_get_obj(cfg, "hosts"), i, k, v) {
                (void)v;
                char *lk = xstrdup(k);
                lower(lk);
                if (!strvec_contains(&t, lk)) strvec_push(&t, lk);
                free(lk);
            }
            json_free(cfg);
            free(text);
        }
        ok = strvec_contains(&t, host);
    }
    if (!ok) {
        char *e = NULL;
        char *own = gl_default_project(cwd, &e);
        free(e);
        if (own) {
            size_t hl = strcspn(own, "/");
            ok = strlen(host) == hl && !strncmp(own, host, hl);
            free(own);
        }
    }
    strvec_free(&t);
    if (!ok)
        *err = xasprintf("Refusing to send GitLab token environment variables to %s: it is not gitlab.com, GITLAB_HOST, a host in "
                         "glab's config, or this checkout's GitLab host. Run `glab auth login --hostname %s` or set "
                         "GITLAB_HOST to trust it.",
                         host, host);
    return ok;
}

char *gl_default_host(const char *cwd) {
    char *envh = gl_host_from_env();
    if (envh) return envh;
    char *e = NULL;
    char *own = gl_default_project(cwd, &e);
    free(e);
    if (own) {
        size_t hl = strcspn(own, "/");
        if (hl) {
            char *h = xstrndup(own, hl);
            lower(h);
            free(own);
            return h;
        }
        free(own);
    }
    return xstrdup("gitlab.com");
}

/* ---------- references (gl-common.ts) ---------- */

/* `s` without leading/trailing slashes and a `.git` suffix (owned) */
static char *clean_ref(const char *s) {
    while (*s == '/') s++;
    size_t n = strlen(s);
    while (n && s[n - 1] == '/') n--;
    char *r = xstrndup(s, n);
    if (n >= 4 && !strcmp(r + n - 4, ".git")) r[n - 4] = 0;
    return r;
}

static void split_nonempty(const char *s, strvec_t *out) {
    memset(out, 0, sizeof *out);
    strvec_t all = str_split(s, "/");
    for (size_t i = 0; i < all.n; i++)
        if (*all.v[i]) strvec_push(out, all.v[i]);
    strvec_free(&all);
}

static char *join_from(const strvec_t *v, size_t from, size_t to) {
    sb_t b = SB_INIT;
    for (size_t i = from; i < to; i++) sb_appendf(&b, "%s%s", i > from ? "/" : "", v->v[i]);
    return sb_detach(&b);
}

static bool all_segments_ok(const strvec_t *v, size_t from, size_t to) {
    for (size_t i = from; i < to; i++)
        if (!gl_segment_ok(v->v[i])) return false;
    return true;
}

/* parseGitlabNamespaceRef */
static bool parse_namespace_ref(const char *raw, const char *fallback, int min, const char *label, gl_ref_t *out, char **err) {
    memset(out, 0, sizeof *out);
    char *t = gh_js_trim(raw);
    if (!*t) {
        *err = xasprintf("%s must not be empty.", label);
        free(t);
        return false;
    }
    char *host = NULL;
    strvec_t segs = {0};
    if (is_http_url(t)) {
        glurl_t u;
        if (!glurl_parse(t, &u)) {
            *err = xasprintf("Invalid GitLab %s URL: %s", label, raw);
            free(t);
            return false;
        }
        if (u.creds || !gl_host_ok(u.host)) {
            *err = xasprintf("Invalid GitLab host in %s: %s", label, raw);
            glurl_free(&u);
            free(t);
            return false;
        }
        host = xstrdup(u.host);
        size_t n = strlen(u.path);
        while (n && u.path[n - 1] == '/') u.path[--n] = 0;
        if (n >= 4 && !strcmp(u.path + n - 4, ".git")) u.path[n - 4] = 0;
        split_nonempty(u.path, &segs);
        glurl_free(&u);
    } else {
        char *c = clean_ref(t);
        strvec_t parts;
        split_nonempty(c, &parts);
        free(c);
        if ((int)parts.n >= min + 1 && gl_is_host_segment(parts.v[0])) {
            host = xstrdup(parts.v[0]);
            for (size_t i = 1; i < parts.n; i++) strvec_push(&segs, parts.v[i]);
        } else {
            host = xstrdup(fallback);
            for (size_t i = 0; i < parts.n; i++) strvec_push(&segs, parts.v[i]);
        }
        strvec_free(&parts);
        lower(host);
    }
    free(t);
    bool ok = true;
    if (!gl_host_ok(host)) {
        *err = xasprintf("Invalid GitLab host: %s", host);
        ok = false;
    } else if ((int)segs.n < min || !all_segments_ok(&segs, 0, segs.n)) {
        *err = min >= 2 ? xasprintf("Invalid GitLab repository '%s'. Expected [<host>/]<group>/<project>.", raw)
                        : xasprintf("Invalid GitLab group '%s'. Expected [<host>/]<group>.", raw);
        ok = false;
    } else {
        char *p = join_from(&segs, 0, segs.n);
        ref_set(out, host, p);
        free(p);
    }
    free(host);
    strvec_free(&segs);
    return ok;
}

bool gl_has_explicit_host(const char *raw, int min) {
    char *t = gh_js_trim(raw);
    bool r;
    if (is_http_url(t)) r = true;
    else {
        const char *s = t;
        while (*s == '/') s++;
        char *c = xstrdup(s);
        size_t n = strlen(c);
        while (n && c[n - 1] == '/') c[--n] = 0;
        strvec_t parts;
        split_nonempty(c, &parts);
        r = (int)parts.n >= min + 1 && gl_is_host_segment(parts.v[0]);
        strvec_free(&parts);
        free(c);
    }
    free(t);
    return r;
}

bool gl_parse_project_ref(const char *raw, const char *fallback, gl_ref_t *out, char **err) {
    return parse_namespace_ref(raw, fallback, 2, "repository", out, err);
}

bool gl_parse_group_ref(const char *raw, const char *fallback, gl_ref_t *out, char **err) {
    return parse_namespace_ref(raw, fallback, 1, "group", out, err);
}

bool gl_parse_canonical(const char *project, gl_ref_t *out, char **err) {
    memset(out, 0, sizeof *out);
    char *t = gh_js_trim(project);
    char *c = clean_ref(t);
    free(t);
    strvec_t parts;
    split_nonempty(c, &parts);
    free(c);
    char *host = parts.n ? xstrdup(parts.v[0]) : xstrdup("");
    lower(host);
    bool ok = gl_host_ok(host) && parts.n >= 3 && all_segments_ok(&parts, 1, parts.n);
    if (ok) {
        char *p = join_from(&parts, 1, parts.n);
        ref_set(out, host, p);
        free(p);
    } else {
        *err = xasprintf("Invalid GitLab project reference '%s'. Expected <host>/<group>/<project>.", project);
    }
    free(host);
    strvec_free(&parts);
    return ok;
}

bool gl_consistent_url_project(const char *const *projects, size_t n, char **out, char **err) {
    *out = NULL;
    gl_ref_t resolved = {0};
    for (size_t i = 0; i < n; i++) {
        if (!projects[i]) continue;
        gl_ref_t p;
        if (!gl_parse_canonical(projects[i], &p, err)) {
            gl_ref_free(&resolved);
            return false;
        }
        if (resolved.full && strcasecmp(resolved.full, p.full)) {
            *err = xasprintf("Conflicting GitLab project URLs: '%s' does not match '%s'.", resolved.full, p.full);
            gl_ref_free(&p);
            gl_ref_free(&resolved);
            return false;
        }
        gl_ref_free(&resolved);
        resolved = p;
    }
    if (resolved.full) *out = xstrdup(resolved.full);
    gl_ref_free(&resolved);
    return true;
}

bool gl_resolve_project(const char *cwd, const char *explicit_repo, const char *url_project, gl_ref_t *out, char **err) {
    memset(out, 0, sizeof *out);
    gl_ref_t url_ref = {0};
    if (url_project && !gl_parse_canonical(url_project, &url_ref, err)) return false;
    if (explicit_repo) {
        char *fallback = gl_has_explicit_host(explicit_repo, 2) ? xstrdup("gitlab.com") : gl_default_host(cwd);
        bool ok = gl_parse_project_ref(explicit_repo, fallback, out, err);
        free(fallback);
        if (!ok) {
            gl_ref_free(&url_ref);
            return false;
        }
        if (url_ref.full && strcasecmp(out->full, url_ref.full)) {
            *err = xasprintf("Conflicting GitLab project targets: repo '%s' does not match URL project '%s'.", out->full,
                             url_ref.full);
            gl_ref_free(out);
            gl_ref_free(&url_ref);
            return false;
        }
        gl_ref_free(&url_ref);
    } else if (url_ref.full) {
        *out = url_ref;
    } else {
        char *def = gl_default_project(cwd, err);
        if (!def) return false;
        bool ok = gl_parse_canonical(def, out, err);
        free(def);
        if (!ok) return false;
    }
    if (!gl_host_trusted(out->host, cwd, err)) {
        gl_ref_free(out);
        return false;
    }
    return true;
}

int64_t gl_parse_resource_url(const char *value, const char *resource, char **project) {
    *project = NULL;
    if (!value) return -1;
    char *t = gh_js_trim(value);
    int64_t id = -1;
    glurl_t u;
    if (!is_http_url(t) || !glurl_parse(t, &u)) {
        free(t);
        return -1;
    }
    free(t);
    if (u.creds || !gl_host_ok(u.host)) {
        glurl_free(&u);
        return -1;
    }
    strvec_t segs;
    split_nonempty(u.path, &segs);
    bool done = false;
    for (size_t i = 2; i + 1 < segs.n && !done; i++) {
        if (!strcmp(segs.v[i], "-") && !strcmp(segs.v[i + 1], resource) && i + 2 < segs.n) {
            int64_t n = gh_parse_pos_int(segs.v[i + 2]);
            if (n > 0 && all_segments_ok(&segs, 0, i)) {
                char *p = join_from(&segs, 0, i);
                *project = xasprintf("%s/%s", u.host, p);
                free(p);
                id = n;
            }
            done = true;
        }
    }
    for (size_t i = 2; i + 1 < segs.n && !done; i++) {
        if (!strcmp(segs.v[i], resource)) {
            int64_t n = gh_parse_pos_int(segs.v[i + 1]);
            if (n > 0 && all_segments_ok(&segs, 0, i)) {
                char *p = join_from(&segs, 0, i);
                *project = xasprintf("%s/%s", u.host, p);
                free(p);
                id = n;
            }
            done = true;
        }
    }
    strvec_free(&segs);
    glurl_free(&u);
    return id;
}

/* ---------- glab api ---------- */

char *gl_encode(const char *s) { return gh_uri_component(s); }

static void push_query(strvec_t *pairs, const json_t *query) {
    const char *k;
    json_t *v;
    json_obj_foreach(query, i, k, v) {
        if (json_is_null(v)) continue;
        if (json_is_arr(v)) {
            for (size_t j = 0; j < json_len(v); j++) {
                char *s = gh_jsv(json_at(v, j));
                strvec_push_own(pairs, xasprintf("%s=%s", k, s));
                free(s);
            }
        } else {
            char *s = gh_jsv(v);
            strvec_push_own(pairs, xasprintf("%s=%s", k, s));
            free(s);
        }
    }
}

/* prepareGlabApiArgs; *tmpdir (owned) holds the JSON body file */
static bool api_args(const char *cwd, const char *host, const char *endpoint, const char *method, const json_t *query,
                     const json_t *body, strvec_t *args, char **tmpdir, char **err) {
    *tmpdir = NULL;
    memset(args, 0, sizeof *args);
    if (!gl_host_trusted(host, cwd, err)) return false;
    strvec_push(args, "api");
    strvec_push(args, "--hostname");
    strvec_push(args, host);
    strvec_t pairs = {0};
    push_query(&pairs, query);
    if (method) {
        strvec_push(args, "-X");
        strvec_push(args, method);
    } else if (body) {
        strvec_push(args, "-X");
        strvec_push(args, "POST");
    } else if (pairs.n) {
        strvec_push(args, "-X");
        strvec_push(args, "GET");
    }
    strvec_push(args, endpoint);
    for (size_t i = 0; i < pairs.n; i++) {
        strvec_push(args, "-f");
        strvec_push(args, pairs.v[i]);
    }
    strvec_free(&pairs);
    if (body) {
        const char *tmp = env_get("TMPDIR");
        char *tmpl = xasprintf("%s/gl-api-XXXXXX", tmp && *tmp ? tmp : "/tmp");
        if (!mkdtemp(tmpl)) {
            *err = xasprintf("mkdtemp failed: %s", strerror(errno));
            free(tmpl);
            strvec_free(args);
            return false;
        }
        *tmpdir = tmpl;
        char *bp = path_join(tmpl, "body.json");
        char *js = json_dump_js(body);
        fs_write(bp, js, strlen(js));
        free(js);
        strvec_push(args, "-H");
        strvec_push(args, "Content-Type: application/json");
        strvec_push(args, "--input");
        strvec_push_own(args, bp);
    }
    return true;
}

json_t *gl_api_json(const char *cwd, const char *host, const char *endpoint, const char *method, const json_t *query,
                    const json_t *body, char **err) {
    strvec_t a;
    char *tmp = NULL;
    if (!api_args(cwd, host, endpoint, method, query, body, &a, &tmp, err)) return NULL;
    json_t *r = gl_json(cwd, &a, err);
    strvec_free(&a);
    if (tmp) {
        fs_rm_rf(tmp);
        free(tmp);
    }
    return r;
}

char *gl_api_text(const char *cwd, const char *host, const char *endpoint, const json_t *query, bool trim, char **err) {
    strvec_t a;
    char *tmp = NULL;
    if (!api_args(cwd, host, endpoint, NULL, query, NULL, &a, &tmp, err)) return NULL;
    char *r = gl_text(cwd, &a, trim, err);
    strvec_free(&a);
    free(tmp);
    return r;
}

json_t *gl_api_paginated(const char *cwd, const char *host, const char *endpoint, const json_t *query, int max_pages,
                         bool *truncated, char **err) {
    if (truncated) *truncated = false;
    json_t *items = json_arr();
    for (int page = 1; page <= max_pages; page++) {
        json_t *q = query ? json_clone(query) : json_obj();
        json_set_int(q, "per_page", 100);
        json_set_int(q, "page", page);
        json_t *got = gl_api_json(cwd, host, endpoint, NULL, q, NULL, err);
        json_free(q);
        if (!got) {
            json_free(items);
            return NULL;
        }
        size_t n = json_is_arr(got) ? json_len(got) : 0;
        if (!n) {
            json_free(got);
            break;
        }
        while (json_len(got)) json_push(items, json_arr_remove(got, 0));
        json_free(got);
        if (n < 100) break;
        if (page == max_pages && truncated) *truncated = true;
    }
    return items;
}

char *gl_current_branch(const char *cwd, char **err) {
    char *b = gh_git_current_branch(cwd);
    if (!b || !*b) {
        free(b);
        *err = xstrdup("Current git branch is unavailable. Pass `branch` or `run` explicitly.");
        return NULL;
    }
    return b;
}

bool gl_single_mr(const json_t *mr, const char *op, char **out, char **err) {
    *out = NULL;
    if (json_is_arr(mr)) {
        *err = xasprintf("mr must be a single merge request identifier for %s.", op);
        return false;
    }
    *out = gh_norm_opt(json_sv(mr));
    return true;
}

/* `!1, !2` of the MRs that carry an iid */
static char *iid_list(const json_t *mrs, size_t *count, int64_t *first) {
    strvec_t ids = {0};
    *count = 0;
    for (size_t i = 0; i < json_len(mrs); i++) {
        const json_t *iid = json_get(json_at(mrs, i), "iid");
        if (!iid) continue;
        if (!*count) *first = json_get_int(json_at(mrs, i), "iid", -1);
        (*count)++;
        char *s = gh_jsv(iid);
        strvec_push_own(&ids, xasprintf("!%s", s));
        free(s);
    }
    char *r = strvec_join(&ids, ", ");
    strvec_free(&ids);
    return r;
}

static json_t *mrs_for_branch(const char *cwd, const gl_ref_t *ref, const char *branch, bool opened, char **err) {
    char *enc = gl_encode(ref->path);
    char *ep = xasprintf("projects/%s/merge_requests", enc);
    free(enc);
    json_t *q = json_obj();
    json_set_str(q, "source_branch", branch);
    if (opened) json_set_str(q, "state", "opened");
    json_set_int(q, "per_page", 5);
    json_t *r = gl_api_json(cwd, ref->host, ep, NULL, q, NULL, err);
    json_free(q);
    free(ep);
    return r;
}

int64_t gl_resolve_mr_iid(const char *cwd, const gl_ref_t *ref, const char *mr, char **err) {
    char *t = mr ? gh_js_trim(mr) : NULL;
    if (t && *t) {
        int64_t res = -1;
        if (t[0] == '-') {
            *err = xasprintf("Invalid merge request identifier '%s'. Pass an IID, !IID, URL, or branch name.", t);
            free(t);
            return -1;
        }
        char *proj = NULL;
        int64_t from_url = gl_parse_resource_url(t, "merge_requests", &proj);
        free(proj);
        if (from_url > 0) {
            free(t);
            return from_url;
        }
        const char *d = t[0] == '!' ? t + 1 : t;
        if (*d && strspn(d, "0123456789") == strlen(d)) {
            int64_t n = gh_parse_pos_int(d);
            if (n > 0) {
                free(t);
                return n;
            }
        }
        for (int pass = 0; pass < 2 && res < 0 && !*err; pass++) {
            json_t *mrs = mrs_for_branch(cwd, ref, t, pass == 0, err);
            if (!mrs) break;
            size_t count = 0;
            int64_t first = -1;
            char *ids = iid_list(mrs, &count, &first);
            if (count > 1)
                *err = xasprintf("Ambiguous merge request branch '%s' in %s: matched multiple %s (%s). Pass an explicit IID or URL.",
                                 t, ref->full, pass == 0 ? "open MRs" : "MRs", ids);
            else if (count == 1) res = first;
            free(ids);
            json_free(mrs);
        }
        if (res < 0 && !*err) *err = xasprintf("No merge request found for branch '%s' in %s.", t, ref->full);
        free(t);
        return res;
    }
    free(t);
    char *branch = gl_current_branch(cwd, err);
    if (!branch) return -1;
    json_t *mrs = mrs_for_branch(cwd, ref, branch, true, err);
    int64_t res = -1;
    if (mrs) {
        size_t count = 0;
        int64_t first = -1;
        char *ids = iid_list(mrs, &count, &first);
        if (count > 1)
            *err = xasprintf("Ambiguous open merge requests for current branch '%s' in %s (%s). Pass `mr` explicitly (IID or URL).",
                             branch, ref->full, ids);
        else if (count == 0)
            *err = xasprintf("No open merge request found for current branch '%s' in %s. Pass `mr` explicitly.", branch, ref->full);
        else res = first;
        free(ids);
        json_free(mrs);
    }
    free(branch);
    return res;
}

/* ---------- formatters ---------- */

char *gl_user(const json_t *u) {
    if (!json_is_obj(u)) return NULL;
    const json_t *un = json_get(u, "username"), *nm = json_get(u, "name");
    if (gh_truthy(un) && gh_truthy(nm)) {
        char *a = gh_jsv(nm), *b = gh_jsv(un);
        char *r = xasprintf("%s (@%s)", a, b);
        free(a);
        free(b);
        return r;
    }
    if (gh_truthy(un)) {
        char *b = gh_jsv(un);
        char *r = xasprintf("@%s", b);
        free(b);
        return r;
    }
    return gh_truthy(nm) ? gh_jsv(nm) : NULL;
}

char *gl_users(const json_t *users) {
    if (!json_is_arr(users) || !json_len(users)) return NULL;
    strvec_t v = {0};
    for (size_t i = 0; i < json_len(users); i++) {
        char *s = gl_user(json_at(users, i));
        if (s) strvec_push_own(&v, s);
    }
    char *r = v.n ? strvec_join(&v, ", ") : NULL;
    strvec_free(&v);
    return r;
}

char *gl_labels(const json_t *labels) {
    if (!json_is_arr(labels) || !json_len(labels)) return NULL;
    strvec_t v = {0};
    for (size_t i = 0; i < json_len(labels); i++) {
        const char *s = json_sv(json_at(labels, i));
        char *t = gh_js_trim(s ? s : "");
        if (*t) strvec_push_own(&v, t);
        else free(t);
    }
    char *r = v.n ? strvec_join(&v, ", ") : NULL;
    strvec_free(&v);
    return r;
}

/* ---------- MR view (gl-view.ts) ---------- */

static bool note_system(const json_t *n) { return gh_truthy(json_get(n, "system")); }
static bool is_true(const json_t *v) { return json_is_bool(v) && v->u.b; }

bool gl_discussion_unresolved(const json_t *d) {
    const json_t *notes = json_get_arr(d, "notes");
    for (size_t i = 0; i < json_len(notes); i++) {
        const json_t *n = json_at(notes, i);
        if (!note_system(n) && is_true(json_get(n, "resolvable")) && !is_true(json_get(n, "resolved"))) return true;
    }
    return false;
}

bool gl_discussion_resolved(const json_t *d) {
    const json_t *notes = json_get_arr(d, "notes");
    size_t n = 0;
    for (size_t i = 0; i < json_len(notes); i++) {
        const json_t *x = json_at(notes, i);
        if (note_system(x) || !is_true(json_get(x, "resolvable"))) continue;
        n++;
        if (!is_true(json_get(x, "resolved"))) return false;
    }
    return n > 0;
}

/* formatDiscussionPosition (owned or NULL) */
static char *discussion_position(const json_t *p) {
    if (!json_is_obj(p)) return NULL;
    const json_t *nl = gh_nn(json_get(p, "new_line")), *ol = gh_nn(json_get(p, "old_line"));
    bool old_only = !nl && ol;
    const json_t *np = json_get(p, "new_path"), *op = json_get(p, "old_path");
    const json_t *path = old_only ? (gh_truthy(op) ? op : np) : (gh_truthy(np) ? np : op);
    if (!gh_truthy(path)) return NULL;
    char *ps = gh_jsv(path);
    const json_t *line = nl ? nl : ol;
    if (!line) return ps;
    char *ls = gh_jsv(line);
    char *r = xasprintf("%s:%s", ps, ls);
    free(ps);
    free(ls);
    return r;
}

static bool has_non_system(const json_t *d) {
    const json_t *notes = json_get_arr(d, "notes");
    for (size_t i = 0; i < json_len(notes); i++)
        if (!note_system(json_at(notes, i))) return true;
    return false;
}

void gl_format_discussions(strvec_t *L, const json_t *discussions, bool unresolved_only, bool include_system) {
    for (size_t di = 0; di < json_len(discussions); di++) {
        const json_t *d = json_at(discussions, di);
        if (!include_system && !has_non_system(d)) continue;
        if (unresolved_only && !gl_discussion_unresolved(d)) continue;
        const json_t *notes = json_get_arr(d, "notes");
        json_t *shown = json_arr();
        for (size_t i = 0; i < json_len(notes); i++)
            if (include_system || !note_system(json_at(notes, i))) json_push(shown, json_clone(json_at(notes, i)));
        if (!json_len(shown)) {
            json_free(shown);
            continue;
        }
        bool resolvable = false;
        for (size_t i = 0; i < json_len(shown); i++) resolvable |= is_true(json_get(json_at(shown, i), "resolvable"));
        const char *badge = resolvable ? (gl_discussion_unresolved(d) ? "[UNRESOLVED]" : "[RESOLVED]") : "[note]";
        const json_t *idv = json_get(d, "id");
        char *id = idv && !json_is_null(idv) ? gh_jsv(idv) : xstrdup("unknown");
        char *sid = xstrndup(id, 8); /* code units; discussion ids are hex */
        strvec_push_own(L, xasprintf("### %s Discussion `%s` (%s)", badge, id, sid));
        free(sid);
        free(id);
        for (size_t i = 0; i < json_len(shown); i++) {
            char *loc = discussion_position(json_get(json_at(shown, i), "position"));
            if (loc) {
                strvec_push_own(L, xasprintf("Location: %s", loc));
                free(loc);
                break;
            }
        }
        for (size_t i = 0; i < json_len(shown); i++) {
            const json_t *n = json_at(shown, i);
            char *author = gl_user(json_get(n, "author"));
            const json_t *ca = json_get(n, "created_at");
            char *created = gh_truthy(ca) ? gh_jsv(ca) : NULL;
            char *body = gh_norm_text(json_sv(json_get(n, "body")));
            strvec_push(L, "");
            strvec_push_own(L, xasprintf("- **%s**%s%s%s%s", author ? author : "unknown", created ? " \xc2\xb7 " : "",
                                         created ? created : "", gh_truthy(json_get(n, "internal")) ? " [internal]" : "",
                                         note_system(n) ? " [system]" : ""));
            strvec_push_own(L, xasprintf("  %s", *body ? body : "No comment body."));
            free(body);
            free(created);
            free(author);
        }
        strvec_push(L, "");
        json_free(shown);
    }
}

char *gl_format_mr_view(const json_t *payload, bool unresolved_only) {
    const json_t *mr = json_get(payload, "mr"), *approvals = gh_nn(json_get(payload, "approvals"));
    const json_t *discussions = json_get(payload, "discussions");
    strvec_t L = {0};
    const json_t *iidv = gh_nn(json_get(mr, "iid")), *title = gh_nn(json_get(mr, "title"));
    char *iid = iidv ? gh_jsv(iidv) : xstrdup("?");
    char *ts = title ? gh_jsv(title) : xstrdup("Untitled");
    strvec_push_own(&L, xasprintf("# Merge Request !%s: %s", iid, ts));
    free(iid);
    free(ts);
    strvec_push(&L, "");
    bool draft = gh_truthy(json_get(mr, "draft")) || gh_truthy(json_get(mr, "work_in_progress"));
    const json_t *st = gh_nn(json_get(mr, "state"));
    char *sts = st ? gh_jsv(st) : xstrdup("unknown");
    strvec_push_own(&L, xasprintf("State: %s%s", sts, draft ? " [draft]" : ""));
    free(sts);
    const json_t *sb = gh_nn(json_get(mr, "source_branch")), *tb = gh_nn(json_get(mr, "target_branch"));
    char *sbs = sb ? gh_jsv(sb) : xstrdup("?"), *tbs = tb ? gh_jsv(tb) : xstrdup("?");
    strvec_push_own(&L, xasprintf("Branch: %s \xe2\x86\x92 %s", sbs, tbs));
    free(sbs);
    free(tbs);
    char *s;
    if ((s = gl_user(json_get(mr, "author")))) gh_push_s(&L, "Author", s), free(s);
    if ((s = gl_users(json_get(mr, "assignees")))) gh_push_s(&L, "Assignees", s), free(s);
    if ((s = gl_users(json_get(mr, "reviewers")))) gh_push_s(&L, "Reviewers", s), free(s);
    if ((s = gl_labels(json_get(mr, "labels")))) gh_push_s(&L, "Labels", s), free(s);
    gh_push(&L, "Milestone", gh_oc(json_get(mr, "milestone"), "title"));
    const json_t *ms = gh_nn(json_get(mr, "detailed_merge_status"));
    gh_push(&L, "Merge status", ms ? ms : json_get(mr, "merge_status"));
    if (json_get(mr, "has_conflicts")) gh_push(&L, "Conflicts", json_get(mr, "has_conflicts"));
    if (json_get(mr, "blocking_discussions_resolved"))
        gh_push(&L, "Blocking discussions resolved", json_get(mr, "blocking_discussions_resolved"));
    if (approvals) {
        strvec_t who = {0};
        const json_t *by = json_get_arr(approvals, "approved_by");
        for (size_t i = 0; i < json_len(by); i++) {
            char *u = gl_user(gh_oc(json_at(by, i), "user"));
            if (u) strvec_push_own(&who, u);
        }
        const json_t *req = json_get(approvals, "approvals_required");
        char *reqs = NULL;
        if (req) {
            char *r = gh_jsv(req);
            reqs = xasprintf(" / %s required", r);
            free(r);
        }
        char *wj = who.n ? strvec_join(&who, ", ") : NULL;
        strvec_push_own(&L, xasprintf("Approvals: %zu%s%s%s%s", who.n, reqs ? reqs : "", wj ? " (" : "", wj ? wj : "", wj ? ")" : ""));
        free(wj);
        free(reqs);
        strvec_free(&who);
    }
    const json_t *hp = gh_nn(json_get(mr, "head_pipeline"));
    if (!hp) hp = json_get(mr, "pipeline");
    const json_t *hpid = gh_oc(hp, "id");
    if (hpid) {
        char *ids = gh_jsv(hpid);
        const json_t *pst = gh_nn(json_get(hp, "status")), *wu = json_get(hp, "web_url");
        char *ps = pst ? gh_jsv(pst) : xstrdup("unknown");
        char *us = gh_truthy(wu) ? gh_jsv(wu) : NULL;
        strvec_push_own(&L, xasprintf("Head pipeline: #%s [%s]%s%s", ids, ps, us ? " " : "", us ? us : ""));
        free(ids);
        free(ps);
        free(us);
    }
    gh_push(&L, "Created", json_get(mr, "created_at"));
    gh_push(&L, "Updated", json_get(mr, "updated_at"));
    gh_push(&L, "URL", json_get(mr, "web_url"));
    strvec_push(&L, "");
    strvec_push(&L, "## Description");
    strvec_push(&L, "");
    char *desc = gh_norm_text(json_sv(json_get(mr, "description")));
    strvec_push(&L, *desc ? desc : "No description provided.");
    free(desc);
    if (discussions) {
        strvec_t R = {0};
        gl_format_discussions(&R, discussions, unresolved_only, false);
        size_t visible = 0;
        for (size_t i = 0; i < R.n; i++) visible += str_starts(R.v[i], "### ");
        strvec_push(&L, "");
        const char *head = unresolved_only ? "## Unresolved Discussions" : "## Discussions";
        if (visible) strvec_push_own(&L, xasprintf("%s (%zu)", head, visible));
        else strvec_push(&L, head);
        strvec_push(&L, "");
        if (!R.n) strvec_push(&L, unresolved_only ? "No unresolved discussions." : "No discussions.");
        for (size_t i = 0; i < R.n; i++) strvec_push(&L, R.v[i]);
        strvec_free(&R);
    }
    char *r = gh_join_trim(&L);
    strvec_free(&L);
    return r;
}

json_t *gl_fetch_mr_view(const char *cwd, const char *project, int64_t iid, bool comments, char **err) {
    gl_ref_t ref;
    if (!gl_parse_canonical(project, &ref, err)) return NULL;
    if (!gl_host_trusted(ref.host, cwd, err)) {
        gl_ref_free(&ref);
        return NULL;
    }
    char *enc = gl_encode(ref.path);
    char *base = xasprintf("projects/%s/merge_requests/%lld", enc, (long long)iid);
    free(enc);
    json_t *payload = NULL;
    json_t *mr = gl_api_json(cwd, ref.host, base, NULL, NULL, NULL, err);
    if (mr) {
        payload = json_obj();
        json_t *state = json_get(mr, "state");
        if (state) json_set(payload, "state", json_clone(state));
        json_set(payload, "mr", mr);
        char *ep = xasprintf("%s/approvals", base);
        char *e = NULL;
        json_t *ap = gl_api_json(cwd, ref.host, ep, NULL, NULL, NULL, &e);
        free(e);
        free(ep);
        if (ap) json_set(payload, "approvals", ap);
        if (comments) {
            ep = xasprintf("%s/discussions", base);
            json_t *ds = gl_api_paginated(cwd, ref.host, ep, NULL, 10, NULL, err);
            free(ep);
            if (!ds) {
                json_free(payload);
                payload = NULL;
            } else {
                json_set(payload, "discussions", ds);
            }
        }
    }
    free(base);
    gl_ref_free(&ref);
    return payload;
}

/* ---------- MR diff (fetchMrDiffFresh) ---------- */

char *gl_mr_diff_text(const char *cwd, const char *project, int64_t iid, char **err) {
    size_t hl = strcspn(project, "/");
    char *host = xstrndup(project, hl);
    bool trusted = gl_host_trusted(host, cwd, err);
    free(host);
    if (!trusted) return NULL;
    char *iids = xasprintf("%lld", (long long)iid);
    char *repo = xasprintf("https://%s", project);
    strvec_t a = gh_args("mr", "diff", iids, "-R", repo, NULL);
    strvec_t raw = {0};
    for (size_t i = 0; i < a.n; i++) strvec_push(&raw, a.v[i]);
    strvec_push(&raw, "--raw");
    strvec_push(&raw, "--color");
    strvec_push(&raw, "never");
    char *e = NULL;
    char *text = gl_text(cwd, &raw, false, &e);
    if (!text) {
        if (strstr(e, "unknown flag: --raw")) {
            free(e);
            e = xstrdup("GitLab CLI is too old for `glab mr diff --raw`; upgrade glab.");
        } else if (strstr(e, "could not obtain raw diff") && strstr(e, "404")) {
            /* instances without the raw_diffs endpoint: glab's rendered diff still carries `diff --git` headers */
            free(e);
            e = NULL;
            strvec_push(&a, "--color");
            strvec_push(&a, "never");
            text = gl_text(cwd, &a, false, &e);
        }
    }
    strvec_free(&raw);
    strvec_free(&a);
    free(iids);
    free(repo);
    if (!text) {
        *err = e;
        return NULL;
    }
    gh_diff_files_t files;
    gh_parse_unified_diff(text, &files);
    bool blank = true;
    for (const char *c = text; *c && blank; c++) blank = isspace((unsigned char)*c);
    size_t nf = files.n;
    gh_diff_files_free(&files);
    if (!nf && !blank) {
        free(text);
        *err = xstrdup("GitLab CLI returned a diff without `diff --git` file headers; upgrade glab.");
        return NULL;
    }
    return text;
}
