/* endpoint_type.c - endpoint types for custom providers (see endpoint_type.h). */
#define _GNU_SOURCE
#include "ai/endpoint_type.h"

#include "ai/ai.h"
#include "ai/compat_detect.h"
#include "ai/thinkprobe.h"
#include "core/core.h"
#include "core/fs.h"
#include "net/http.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#define DAY_MS (24LL * 60 * 60 * 1000)
#define DETECTED_MAX_AGE_MS (7 * DAY_MS)
#define UNDETECTED_MAX_AGE_MS DAY_MS
#define PROBE_TIMEOUT_MS 3000

const char *const ET_DISABLE_MODES[] = {"omit", "lowest-effort", "none-effort", "openrouter-enabled-false", "cline-enabled-false",
                                        "venice-disable-thinking", "zai-thinking-disabled", "qwen-enable-thinking-false",
                                        "qwen-template-false", "chat-template-thinking-false"};
const size_t ET_DISABLE_MODES_N = ARRAY_LEN(ET_DISABLE_MODES);

/* ---------- closestValue ---------- */

/* comparison key: lowercase letters and digits only (`vLLM`, `llama_cpp` -> `vllm`, `llamacpp`). Owned. */
static char *spelling(const char *v) {
    char *o = xmalloc(strlen(v) + 1), *p = o;
    for (; *v; v++) {
        unsigned char c = (unsigned char)tolower((unsigned char)*v);
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) *p++ = (char)c;
    }
    *p = 0;
    return o;
}

/* Levenshtein distance; stops early once every path exceeds `limit` */
static int edit_distance(const char *a, const char *b, int limit) {
    int la = (int)strlen(a), lb = (int)strlen(b);
    if (abs(la - lb) > limit) return limit + 1;
    int *prev = xcalloc((size_t)lb + 1, sizeof *prev), *cur = xcalloc((size_t)lb + 1, sizeof *cur);
    for (int j = 0; j <= lb; j++) prev[j] = j;
    int out = -1;
    for (int i = 1; i <= la && out < 0; i++) {
        cur[0] = i;
        int row_min = i;
        for (int j = 1; j <= lb; j++) {
            int cost = a[i - 1] == b[j - 1] ? 0 : 1;
            int d = MIN(MIN(prev[j] + 1, cur[j - 1] + 1), prev[j - 1] + cost);
            cur[j] = d;
            if (d < row_min) row_min = d;
        }
        if (row_min > limit) out = limit + 1;
        int *t = prev;
        prev = cur;
        cur = t;
    }
    if (out < 0) out = prev[lb];
    free(prev);
    free(cur);
    return out;
}

const char *et_closest_value(const char *value, const char *const *vocab, size_t n, const json_t *aliases) {
    if (!value) return NULL;
    char *wanted = spelling(value);
    const char *r = NULL;
    size_t wl = strlen(wanted);
    if (!wl) goto done;
    const char *k;
    json_t *v;
    json_obj_foreach(aliases, i, k, v) {
        char *s = spelling(k);
        bool hit = !strcmp(s, wanted);
        free(s);
        if (hit) {
            r = json_sv(v);
            goto done;
        }
    }
    for (size_t i = 0; i < n; i++) {
        char *s = spelling(vocab[i]);
        bool hit = !strcmp(s, wanted);
        free(s);
        if (hit) {
            r = vocab[i];
            goto done;
        }
    }
    if (wl >= 3) {
        const char *only = NULL;
        size_t count = 0;
        for (size_t i = 0; i < n; i++) {
            char *s = spelling(vocab[i]);
            if (str_starts(s, wanted)) only = vocab[i], count++;
            free(s);
        }
        if (count == 1) {
            r = only;
            goto done;
        }
    }
    if (wl < 4) goto done;
    int best_d = 3;
    bool tied = false;
    for (size_t i = 0; i < n; i++) {
        char *s = spelling(vocab[i]);
        int d = edit_distance(wanted, s, 2);
        free(s);
        if (d < best_d) best_d = d, r = vocab[i], tied = false;
        else if (d == best_d) tied = true;
    }
    if (tied) r = NULL;
done:
    free(wanted);
    return r;
}

/* ---------- endpoint type ids ---------- */

static size_t type_ids(const char **out, size_t cap) {
    const json_t *types = compat_rules_get("endpointTypes");
    size_t n = 0;
    const char *k;
    json_t *v;
    json_obj_foreach(types, i, k, v) if (n < cap) out[n++] = k;
    return n;
}

static bool carries(const char *name, const char *label) {
    size_t nl = strlen(name), ll = strlen(label);
    if (!strcmp(name, label)) return true;
    if (nl > ll && !strncmp(name, label, ll) && name[ll] == '-') return true;
    return nl > ll && !strcmp(name + nl - ll, label) && name[nl - ll - 1] == '-';
}

const char *et_type_of_name(const char *name) {
    if (!name) return NULL;
    const char *found = NULL, *ids[64];
    size_t n = type_ids(ids, ARRAY_LEN(ids));
    for (size_t i = 0; i < n; i++) {
        if (!carries(name, ids[i])) continue;
        if (found && strcmp(found, ids[i])) return NULL;
        found = ids[i];
    }
    const char *k;
    json_t *v;
    json_obj_foreach(compat_rules_get("endpointTypeAliases"), j, k, v) {
        if (!carries(name, k) || !json_sv(v)) continue;
        if (found && strcmp(found, json_sv(v))) return NULL;
        found = json_sv(v);
    }
    return found;
}

const char *et_closest_type(const char *value) {
    const char *t = et_type_of_name(value);
    if (t) return t;
    const char *ids[64];
    size_t n = type_ids(ids, ARRAY_LEN(ids));
    return et_closest_value(value, ids, n, compat_rules_get("endpointTypeAliases"));
}

const char *et_resolve(const char *provider, const json_t *pv, const char *detected) {
    const char *t = json_get_str(pv, "type");
    if (t) return t;
    const char *dt = json_get_str(json_get_obj(pv, "discovery"), "type");
    if (dt && compat_endpoint_type(dt)) return dt;
    const char *named = compat_provider_entry(provider) ? NULL : et_type_of_name(provider);
    return named ? named : detected;
}

char *et_probe_base_url(const char *provider, const json_t *pv) {
    const char *base = json_get_str(pv, "baseUrl");
    if (!base || !(strncasecmp(base, "http://", 7) == 0 || strncasecmp(base, "https://", 8) == 0)) return NULL;
    if (compat_provider_entry(provider)) return NULL;
    /* resolveProviderApi: an explicit api, else openai-completions under a type; neither leaves it unresolved */
    const char *api = json_get_str(pv, "api");
    if (!api && json_get_str(pv, "type")) api = "openai-completions";
    if (!str_eq(api, "openai-completions")) return NULL;
    return et_resolve(provider, pv, NULL) ? NULL : xstrdup(base);
}

/* ---------- detection ---------- */

/* the sorted set of root-relative paths the `detect` rules read */
static size_t root_paths(const char **out, size_t cap) {
    size_t n = 0;
    const char *k;
    json_t *rulesv;
    json_obj_foreach(compat_rules_get("endpointTypeDetection"), i, k, rulesv) {
        json_t *r;
        json_arr_foreach(rulesv, j, r) {
            const char *g = json_get_str(r, "get");
            if (!g) continue;
            bool seen = false;
            for (size_t x = 0; x < n; x++) seen |= !strcmp(out[x], g);
            if (!seen && n < cap) out[n++] = g;
        }
    }
    for (size_t a = 1; a < n; a++) /* insertion sort: a handful of paths */
        for (size_t b = a; b > 0 && strcmp(out[b - 1], out[b]) > 0; b--) {
            const char *t = out[b];
            out[b] = out[b - 1];
            out[b - 1] = t;
        }
    return n;
}

char *et_root_url(const char *base_url) {
    char *trimmed = base_url ? str_trim(base_url) : NULL;
    char *u = trimmed ? tp_endpoint(trimmed) : NULL; /* no userinfo, query, fragment or trailing slashes */
    free(trimmed);
    if (!u) return NULL;
    const char *host = strstr(u, "://");
    const char *path = host ? strchr(host + 3, '/') : NULL;
    size_t n = strlen(u);
    if (path && n >= 3 && (size_t)(u + n - path) >= 3 && !strcmp(u + n - 3, "/v1")) u[n -= 3] = 0;
    while (n && u[n - 1] == '/') u[--n] = 0;
    return u;
}

char *et_models_url(const char *base_url) {
    char *t = base_url ? str_trim(base_url) : NULL;
    if (!t) return NULL;
    char *chk = tp_endpoint(t);
    if (!chk) {
        free(t);
        return NULL;
    }
    free(chk);
    t[strcspn(t, "#")] = 0;
    size_t q = strcspn(t, "?");
    char *query = xstrdup(t + q);
    t[q] = 0;
    size_t n = strlen(t);
    while (n && t[n - 1] == '/') t[--n] = 0;
    char *r = xasprintf("%s/models%s", t, query);
    free(t);
    free(query);
    return r;
}

static bool ok_status(const json_t *obs) {
    int64_t s = json_get_int(obs, "status", 0);
    return s >= 200 && s < 300;
}

/* every /models entry when the listing is a successful, non-empty array of objects */
static const json_t *model_entries(const json_t *obs, json_t **owned) {
    *owned = NULL;
    if (!obs || !ok_status(obs)) return NULL;
    const char *body = json_get_str(obs, "body");
    json_t *p = body ? json_parse_str(body) : NULL;
    const json_t *data = json_get_arr(p, "data"), *e;
    if (!data || !json_len(data)) {
        json_free(p);
        return NULL;
    }
    json_arr_foreach(data, i, e) if (!json_is_obj(e)) {
        json_free(p);
        return NULL;
    }
    *owned = p;
    return data;
}

static const json_t *json_at_path(const json_t *v, const char *dotted) {
    char *copy = xstrdup(dotted), *save = NULL;
    const json_t *cur = v;
    for (char *seg = strtok_r(copy, ".", &save); seg && cur; seg = strtok_r(NULL, ".", &save)) {
        bool digits = *seg != 0;
        for (const char *c = seg; *c; c++) digits &= isdigit((unsigned char)*c) != 0;
        if (json_is_arr(cur) && digits) cur = json_at(cur, (size_t)strtoul(seg, NULL, 10));
        else if (json_is_obj(cur)) cur = json_get(cur, seg);
        else cur = NULL;
    }
    free(copy);
    return cur;
}

static int rule_strength(const json_t *r) {
    if (json_get(r, "get") || json_get(r, "server") || json_get(r, "headerPrefix")) return 3;
    return json_get(r, "ownedBy") ? 2 : 1;
}

static bool entry_matches(const json_t *r, const json_t *entry) {
    const char *owned = json_get_str(r, "ownedBy");
    if (owned && !str_eq(json_get_str(entry, "owned_by"), owned)) return false;
    const json_t *keys = json_get_arr(r, "entryKeys"), *x;
    if (keys) {
        const char *k;
        json_t *v;
        size_t count = 0;
        json_obj_foreach(entry, i, k, v) {
            bool listed = false;
            json_arr_foreach(keys, j, x) listed |= str_eq(json_sv(x), k);
            if (!listed) return false;
            count++;
        }
        if (count != json_len(keys)) return false;
    }
    json_arr_foreach(json_get_arr(r, "entryHas"), m, x) if (!json_get(entry, json_sv(x))) return false;
    return true;
}

typedef struct {
    const json_t *obs;
    const json_t *entries; /* NULL when the listing is not usable */
    json_t *entries_owned;
} view_t;

static bool any_response(const json_t *obs, bool (*pred)(const json_t *resp, const char *arg), const char *arg) {
    const json_t *m = json_get_obj(obs, "models");
    if (m && pred(m, arg)) return true;
    const char *k;
    json_t *v;
    json_obj_foreach(json_get_obj(obs, "root"), i, k, v) if (json_is_obj(v) && pred(v, arg)) return true;
    return false;
}

static bool server_starts(const json_t *resp, const char *prefix) {
    const char *s = json_get_str(json_get_obj(resp, "headers"), "server");
    return s && str_starts(s, prefix);
}

static bool header_prefixed(const json_t *resp, const char *prefix) {
    const char *k;
    json_t *v;
    json_obj_foreach(json_get_obj(resp, "headers"), i, k, v) if (str_starts(k, prefix)) return true;
    return false;
}

static bool body_matches(const view_t *vw, const json_t *r, const char *path) {
    const json_t *o = json_get(json_get_obj(vw->obs, "root"), path);
    if (!json_is_obj(o) || !ok_status(o)) return false;
    const char *body = json_get_str(o, "body");
    if (!body) body = "";
    const char *prefix = json_get_str(r, "textPrefix");
    if (prefix) return str_starts(body, prefix);
    json_t *j = json_parse_str(body);
    bool ok = json_is_obj(j) || json_is_arr(j);
    const char *key = json_get_str(r, "jsonKey");
    if (ok && key) {
        const json_t *v = json_at_path(j, key);
        const json_t *eq = json_get(r, "jsonEquals");
        ok = eq ? v && json_equal(v, eq) : v != NULL;
    }
    json_free(j);
    return ok;
}

static bool view_matches(const view_t *vw, const json_t *r) {
    if (json_get(r, "ownedBy") || json_get(r, "entryKeys") || json_get(r, "entryHas")) {
        const json_t *e;
        if (!vw->entries) return false;
        json_arr_foreach(vw->entries, i, e) if (!entry_matches(r, e)) return false;
    }
    const char *server = json_get_str(r, "server");
    if (server && !any_response(vw->obs, server_starts, server)) return false;
    const char *hp = json_get_str(r, "headerPrefix");
    if (hp && !any_response(vw->obs, header_prefixed, hp)) return false;
    const char *get = json_get_str(r, "get");
    return !get || body_matches(vw, r, get);
}

/* describeRule: the matched rule in KDL property form */
static char *describe_rule(const json_t *r) {
    static const char *const props[][2] = {{"ownedBy", "owned-by"},   {"entryKeys", "entry-keys"}, {"entryHas", "entry-has"},
                                           {"server", "server"},      {"headerPrefix", "header-prefix"}, {"get", "get"},
                                           {"jsonKey", "json-key"},   {"jsonEquals", "json-equals"}, {"textPrefix", "text-prefix"}};
    sb_t b = SB_INIT;
    for (size_t i = 0; i < ARRAY_LEN(props); i++) {
        const json_t *v = json_get(r, props[i][0]);
        if (!v) continue;
        json_t *s;
        if (json_is_arr(v)) {
            sb_t j = SB_INIT;
            const json_t *x;
            json_arr_foreach(v, k, x) {
                if (k) sb_putc(&j, ' ');
                sb_append(&j, json_sv(x) ? json_sv(x) : "");
            }
            s = json_str_own(sb_detach(&j));
        } else {
            s = json_clone(v);
        }
        char *js = json_dump_js(s);
        json_free(s);
        if (b.len) sb_putc(&b, ' ');
        sb_appendf(&b, "%s=%s", props[i][1], js);
        free(js);
    }
    return sb_detach(&b);
}

json_t *et_detect(const json_t *observations) {
    view_t vw = {.obs = observations};
    vw.entries = model_entries(json_get_obj(observations, "models"), &vw.entries_owned);
    int best = 0;
    const char *type = NULL;
    const json_t *rule = NULL;
    bool ambiguous = false;
    const char *k;
    json_t *rulesv;
    json_obj_foreach(compat_rules_get("endpointTypeDetection"), i, k, rulesv) {
        json_t *r;
        json_arr_foreach(rulesv, j, r) {
            int strength = rule_strength(r);
            if (strength < best || !view_matches(&vw, r)) continue;
            if (strength > best) {
                best = strength;
                type = k;
                rule = r;
                ambiguous = false;
            } else if (!str_eq(type, k)) {
                ambiguous = true;
            }
        }
    }
    json_free(vw.entries_owned);
    if (ambiguous || !type) return NULL;
    json_t *m = json_obj();
    json_set_str(m, "type", type);
    json_set(m, "evidence", json_str_own(describe_rule(rule)));
    return m;
}

json_t *et_conclude(const char *base_url, const json_t *observations, int64_t checked_at) {
    json_t *match = et_detect(observations);
    json_t *d = json_obj();
    json_set_int(d, "checkedAt", checked_at);
    if (match) {
        json_set_str(d, "type", json_get_str(match, "type"));
        json_set_str(d, "evidence", json_get_str(match, "evidence"));
        json_free(match);
        return d;
    }
    (void)base_url;
    bool complete = json_get_obj(observations, "models") != NULL;
    const char *paths[16];
    size_t n = root_paths(paths, ARRAY_LEN(paths));
    for (size_t i = 0; complete && i < n; i++) complete = json_is_obj(json_get(json_get_obj(observations, "root"), paths[i]));
    if (!complete) {
        json_free(d);
        return NULL;
    }
    return d;
}

/* ---------- cache ---------- */

static bool detection_valid(const json_t *v) {
    const json_t *at = json_get(v, "checkedAt");
    if (!json_is_obj(v) || !json_is_num(at) || !at->is_int || at->u.num.i < 0 || at->u.num.i > 9007199254740991LL) return false;
    const json_t *t = json_get(v, "type");
    if (t && (!json_is_str(t) || !compat_endpoint_type(json_sv(t)))) return false; /* a type the rules dropped is stale */
    const json_t *e = json_get(v, "evidence");
    return !e || json_is_str(e);
}

static char *cache_path(void) { return omc_agent_path("endpoint-types.json"); }

/* secret-free cache identity: credentials, query and fragment never key a row */
static char *cache_base(const char *base_url) { return tp_endpoint(base_url); }

static json_t *cache_load(const char *path) {
    char *s = fs_read_limit(path, 4u << 20, NULL, NULL);
    json_t *j = s ? json_parse_str(s) : NULL;
    free(s);
    if (!json_is_obj(j) || !json_is_arr(json_get(j, "rows"))) {
        json_free(j);
        j = json_obj();
        json_set(j, "rows", json_arr());
    }
    return j;
}

json_t *et_read_detection(const char *provider, const char *base_url) {
    char *base = provider ? cache_base(base_url) : NULL;
    if (!base) return NULL;
    char *path = cache_path();
    json_t *out = NULL;
    if (fs_is_file(path)) {
        json_t *j = cache_load(path), *row;
        json_arr_foreach(json_get_arr(j, "rows"), i, row) {
            if (!str_eq(json_get_str(row, "provider"), provider) || !str_eq(json_get_str(row, "base_url"), base)) continue;
            const char *text = json_get_str(row, "detection");
            json_t *v = text ? json_parse_str(text) : NULL;
            if (detection_valid(v)) {
                int64_t age = now_ms() - json_get_int(v, "checkedAt", 0);
                int64_t max = json_get(v, "type") ? DETECTED_MAX_AGE_MS : UNDETECTED_MAX_AGE_MS;
                if (age >= 0 && age < max) out = v, v = NULL;
            }
            json_free(v);
            break;
        }
        json_free(j);
    }
    free(path);
    free(base);
    return out;
}

void et_write_detection(const char *provider, const char *base_url, const json_t *detection) {
    char *base = provider ? cache_base(base_url) : NULL;
    if (!base || !detection_valid(detection)) {
        free(base);
        return;
    }
    json_t *d = json_obj(); /* JSON.stringify({checkedAt, type, evidence}) */
    json_set(d, "checkedAt", json_clone(json_get(detection, "checkedAt")));
    if (json_get(detection, "type")) json_set(d, "type", json_clone(json_get(detection, "type")));
    if (json_get(detection, "evidence")) json_set(d, "evidence", json_clone(json_get(detection, "evidence")));
    char *path = cache_path(), *lp = xasprintf("%s.lock", path), *dir = path_dirname(path);
    fs_mkdir_p(dir, 0700);
    int fd = open(lp, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) flock(fd, LOCK_EX);
    json_t *j = cache_load(path), *rows = json_get_arr(j, "rows"), *row, *hit = NULL;
    json_arr_foreach(rows, i, row) if (!hit && str_eq(json_get_str(row, "provider"), provider) && str_eq(json_get_str(row, "base_url"), base)) hit = row;
    if (!hit) {
        hit = json_obj();
        json_set_str(hit, "provider", provider);
        json_set_str(hit, "base_url", base);
        json_push(rows, hit);
    }
    json_set(hit, "detection", json_str_own(json_dump_js(d)));
    char *text = json_dump(j, 0);
    if (fs_write_atomic(path, text, strlen(text), 0644) != 0) LOGW("endpoint type cache %s: %s", path, strerror(errno));
    free(text);
    json_free(j);
    json_free(d);
    if (fd >= 0) {
        flock(fd, LOCK_UN);
        close(fd);
    }
    free(lp);
    free(dir);
    free(path);
    free(base);
}

/* ---------- probe ---------- */

typedef struct {
    const char *url;
    const http_headers_t *headers;
    json_t *obs; /* NULL on a transport failure or timeout */
} get_t;

static void *get_main(void *arg) {
    get_t *g = arg;
    http_resp_t r = {0};
    http_req_t q = {.url = g->url, .headers = g->headers, .timeout_ms = PROBE_TIMEOUT_MS, .connect_timeout_ms = PROBE_TIMEOUT_MS,
                    .max_body = 8u << 20};
    if (http_request(&q, &r) == 0 && !r.error) {
        g->obs = json_obj();
        json_set_int(g->obs, "status", r.status);
        json_t *h = json_obj();
        for (size_t i = 0; i < r.headers.n; i++) {
            char *name = str_lower(r.headers.v[i].name);
            json_set_str(h, name, r.headers.v[i].value);
            free(name);
        }
        json_set(g->obs, "headers", h);
        json_set(g->obs, "body", json_strn(r.body ? r.body : "", r.body ? r.body_len : 0));
    }
    http_resp_free(&r);
    return NULL;
}

json_t *et_probe(const char *base_url, const json_t *headers, const char *api_key) {
    char *models = et_models_url(base_url), *root = et_root_url(base_url);
    if (!models || !root) {
        free(models);
        free(root);
        return NULL;
    }
    http_headers_t h = {0};
    const char *k;
    json_t *v;
    json_obj_foreach(headers, i, k, v) if (json_sv(v)) http_headers_set(&h, k, json_sv(v));
    if (api_key && *api_key) {
        char *bearer = xasprintf("Bearer %s", api_key);
        http_headers_set(&h, "Authorization", bearer);
        free(bearer);
    }
    get_t first = {.url = models, .headers = &h};
    get_main(&first);
    json_t *out = NULL;
    if (first.obs) { /* an unreachable host answers no route either */
        json_t *obs = json_obj();
        json_set(obs, "models", first.obs);
        json_t *rootv = json_obj();
        json_set(obs, "root", rootv);
        out = et_conclude(base_url, obs, now_ms()); /* a listing that decides the type needs no root route */
        if (!out) {
            const char *paths[16];
            size_t n = root_paths(paths, ARRAY_LEN(paths));
            get_t gets[16] = {0};
            pthread_t th[16];
            bool started[16] = {0};
            char *urls[16] = {0};
            for (size_t i = 0; i < n; i++) {
                urls[i] = xasprintf("%s%s", root, paths[i]);
                gets[i] = (get_t){.url = urls[i], .headers = &h};
                started[i] = pthread_create(&th[i], NULL, get_main, &gets[i]) == 0;
                if (!started[i]) get_main(&gets[i]);
            }
            for (size_t i = 0; i < n; i++) {
                if (started[i]) pthread_join(th[i], NULL);
                if (gets[i].obs) json_set(rootv, paths[i], gets[i].obs);
                free(urls[i]);
            }
            out = et_conclude(base_url, obs, now_ms());
        }
        json_free(obs);
    }
    http_headers_free(&h);
    free(models);
    free(root);
    return out;
}
