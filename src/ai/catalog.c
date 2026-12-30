/* catalog.c - bundled model catalog (assets/models.json.z) + provider metadata + custom models. */
#include "ai.h"
#include "ai/ai_images.h"
#include "ai/endpoint_type.h"
#include "ai/compat_detect.h"
#include "ai/thinkprobe.h"
#include "core/embed.h"
#include "core/fs.h"
#include "core/proc.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <zlib.h>

static VEC(ai_model_t *) g_models;
static hmap_t g_index; /* "provider/id" -> ai_model_t* */
static hmap_t g_bundled_hosts; /* provider -> host of its bundled base URL (owned strings), before models.yml */
static json_t *g_providers; /* {providers:{id:{...}}, auth:[...]} */
static json_t *g_defaults;  /* per-api compat defaults */
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
/* models.yml can be re-read at runtime (catalog_refresh_if_stale), so the model list and index are guarded.
 * Model objects are never freed: sessions keep pointers to them across a reload. */
static pthread_rwlock_t g_lock = PTHREAD_RWLOCK_INITIALIZER;
static int64_t g_cfg_mtime = -1; /* mtime (ns) of the models config last applied; -1 = none existed */
static strvec_t g_yml_keys;      /* "provider\x1fid" of the models the last applied config defined */
static size_t g_bundled;         /* the first g_bundled entries of g_models are bundled rows */

static char *inflate_buf(const unsigned char *data, size_t len, size_t *out_len) {
    z_stream zs = {0};
    if (inflateInit(&zs) != Z_OK) return NULL;
    sb_t b = SB_INIT;
    char out[65536];
    zs.next_in = (Bytef *)data;
    zs.avail_in = (uInt)len;
    int r;
    do {
        zs.next_out = (Bytef *)out;
        zs.avail_out = sizeof out;
        r = inflate(&zs, Z_NO_FLUSH);
        if (r != Z_OK && r != Z_STREAM_END) {
            inflateEnd(&zs);
            sb_free(&b);
            return NULL;
        }
        sb_appendn(&b, out, sizeof out - zs.avail_out);
    } while (r != Z_STREAM_END);
    inflateEnd(&zs);
    *out_len = b.len;
    return sb_detach(&b);
}

static json_t *load_embedded_json(const char *name) {
    size_t len;
    const char *z = embed_get(name, &len);
    if (!z) return NULL;
    size_t n;
    char *raw = inflate_buf((const unsigned char *)z, len, &n);
    if (!raw) return NULL;
    json_t *j = json_parse(raw, n, NULL);
    free(raw);
    return j;
}

static bool g_extended; /* extendedContext */

/* #resolveContextWindowPolicies for extended off/on (model-registry.ts): the standard window caps a premium
 * long-context price tier at its input threshold (unless longContextWindowUncapped); the extended one widens to
 * the larger of the advertised and the curated maximum (compat/context-window.ts resolveMaxContextWindow).
 * Authoritative windows and pinned overrides keep the catalog window. */
static void context_tiers(ai_model_t *m) {
    json_t *r = m->raw;
    int64_t cw = m->context_window;
    m->context_window_std = m->context_window_ext = cw;
    if (m->context_window_pinned || json_get_bool(r, "contextWindowAuthoritative", false) || !json_get(r, "contextWindow"))
        return;
    const char *backend = json_get_str(r, "providerType");
    int64_t mx = json_get_int(r, "maxContextWindow", 0);
    int64_t curated = compat_max_context_window(backend ? backend : m->provider, m->api, m->id);
    m->context_window_ext = MAX(cw, MAX(mx, curated));
    json_t *lc = json_get_obj(json_get_obj(r, "cost"), "longContext");
    int64_t th = json_get_int(lc, "inputThreshold", 0);
    if (th > 0 && !json_get_bool(r, "longContextWindowUncapped", false) && cw > th) m->context_window_std = th;
}

static void fill_model(ai_model_t *m) {
    json_t *r = m->raw;
    m->id = json_get_str(r, "id");
    m->name = json_get_str(r, "name");
    if (!m->name) m->name = m->id;
    m->api = json_get_str(r, "api");
    m->provider = json_get_str(r, "provider");
    m->base_url = json_get_str(r, "baseUrl");
    if (!m->base_url) m->base_url = "";
    m->reasoning = json_get_bool(r, "reasoning", false);
    m->input_image = false;
    json_t *in = json_get(r, "input"), *it;
    json_arr_foreach(in, i, it) {
        if (str_eq(json_sv(it), "image")) m->input_image = true;
    }
    json_t *cost = json_get(r, "cost");
    /* getEffectiveTokenCost: the latest dated `timeBased.effectiveRates` card already in force (Jev 1.16's introductory
     * price, Gemini 4's repricing), else the row's rates */
    const json_t *due = NULL, *card;
    double due_at = 0, now = (double)now_ms();
    json_arr_foreach(json_get_arr(json_get_obj(cost, "timeBased"), "effectiveRates"), ci, card) {
        double at = json_get_num(card, "effectiveFrom", NAN);
        if (isfinite(at) && at <= now && (!due || at > due_at)) due = card, due_at = at;
    }
    const json_t *rates = due ? due : cost;
    m->cost_input = json_get_num(rates, "input", 0);
    m->cost_output = json_get_num(rates, "output", 0);
    m->cost_cache_read = json_get_num(rates, "cacheRead", 0);
    m->cost_cache_write = json_get_num(rates, "cacheWrite", 0);
    m->context_window = json_get_int(r, "contextWindow", 128000);
    context_tiers(m);
    m->context_window = g_extended ? m->context_window_ext : m->context_window_std;
    m->max_tokens = json_get_int(r, "maxTokens", 0);
    if (m->max_tokens <= 0) m->max_tokens = MIN(m->context_window, (int64_t)32000);
    m->compat = json_get_obj(r, "compat");
    m->headers = json_get_obj(r, "headers");
    m->thinking = json_get_obj(r, "thinking");
}

static ai_model_t *add_model(json_t *obj) {
    const char *api = json_get_str(obj, "api");
    ai_model_t *m = xcalloc(1, sizeof(*m));
    m->raw = obj;
    fill_model(m);
    m->compat_defaults = api ? json_get_obj(g_defaults, api) : NULL;
    if (!m->id || !m->api || !m->provider) {
        json_free(obj);
        free(m);
        return NULL;
    }
    /* replace existing same provider/id */
    char *key = xasprintf("%s\x1f%s", m->provider, m->id);
    ai_model_t *o = hmap_get(&g_index, key);
    if (o) {
        /* keep old allocation alive (callers may hold pointers): swap contents; old raw intentionally leaked
           because borrowed strings may still be referenced */
        *o = *m;
        free(m);
        free(key);
        return o;
    }
    hmap_put(&g_index, key, m);
    free(key);
    vec_push(&g_models, m);
    return m;
}

/* models.yml / models.json custom providers (upstream shape) */
extern json_t *yaml_parse_file_json(const char *path, char **err) __attribute__((weak));

static const char *const g_cfg_names[] = {"models.yml", "models.yaml", "models.json"};

/* mtime (ns) of the models config that would be loaded now, -1 when none exists (ModelsConfigFile.getMtimeMs) */
static int64_t cfg_mtime(void) {
    for (size_t i = 0; i < ARRAY_LEN(g_cfg_names); i++) {
        char *p = omc_agent_path(g_cfg_names[i]);
        struct stat st;
        bool ok = stat(p, &st) == 0 && S_ISREG(st.st_mode);
        free(p);
        if (ok) return (int64_t)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
    }
    return -1;
}

/* omp models-config.ts normalizeModelInputModalities: drop the input modalities the catalog cannot express (the
 * `input-modalities` axis: text, image) with a warning instead of failing the file; an emptied list is removed so
 * the catalog default applies. Non-string entries stay. */
static void normalize_input(json_t *model, const char *path, const char *owner, strvec_t *warns) {
    json_t *in = json_get(model, "input");
    if (!json_is_arr(in)) return;
    json_t *keep = json_arr(), *e;
    bool dropped = false;
    json_arr_foreach(in, i, e) {
        const char *s = json_sv(e);
        if (s && strcmp(s, "text") != 0 && strcmp(s, "image") != 0) {
            char *w = xasprintf("%s: %s: input modality \"%s\" is not supported yet (allowed: text, image) — ignoring", path, owner, s);
            strvec_push(warns, w);
            free(w);
            dropped = true;
            continue;
        }
        json_push(keep, json_clone(e));
    }
    if (!dropped) json_free(keep);
    else if (json_len(keep) > 0) json_set(model, "input", keep);
    else {
        json_free(keep);
        json_del(model, "input");
    }
}

/* coerceToVocabulary: a string value outside its vocabulary becomes its closest value, or is dropped when nothing is
 * close, with a warning either way; non-string values stay */
static void coerce_to_vocabulary(json_t *rec, const char *key, const char *owner, const char *const *allowed, size_t n,
                                 const char *(*closest)(const char *), const char *path, strvec_t *warns) {
    const char *v = json_get_str(rec, key);
    if (!v) return;
    for (size_t i = 0; i < n; i++)
        if (!strcmp(allowed[i], v)) return;
    const char *mapped = closest(v);
    if (mapped) {
        strvec_push_own(warns, xasprintf("%s: %s: %s \"%s\" is not a known value — using \"%s\"", path, owner, key, v, mapped));
        json_set_str(rec, key, mapped);
        return;
    }
    sb_t list = SB_INIT;
    for (size_t i = 0; i < n; i++) sb_appendf(&list, "%s%s", i ? ", " : "", allowed[i]);
    strvec_push_own(warns, xasprintf("%s: %s: %s \"%s\" is not supported (allowed: %s) — ignoring", path, owner, key, v, list.s ? list.s : ""));
    sb_free(&list);
    json_del(rec, key);
}

static const char *closest_disable_mode(const char *v) { return et_closest_value(v, ET_DISABLE_MODES, ET_DISABLE_MODES_N, NULL); }

/* normalizeCompat: `reasoningDisableMode` in a compat block and its `whenThinking` override */
static void normalize_compat(json_t *compat, const char *owner, const char *path, strvec_t *warns) {
    if (!json_is_obj(compat)) return;
    char *o = xasprintf("%s compat", owner);
    coerce_to_vocabulary(compat, "reasoningDisableMode", o, ET_DISABLE_MODES, ET_DISABLE_MODES_N, closest_disable_mode, path, warns);
    free(o);
    json_t *wt = json_get_obj(compat, "whenThinking");
    if (wt) {
        o = xasprintf("%s compat.whenThinking", owner);
        coerce_to_vocabulary(wt, "reasoningDisableMode", o, ET_DISABLE_MODES, ET_DISABLE_MODES_N, closest_disable_mode, path, warns);
        free(o);
    }
}

static void normalize_models_config(json_t *cfg, const char *path, strvec_t *warns) {
    json_t *provs = json_get_obj(cfg, "providers"), *pv;
    const char *types[64];
    size_t ntypes = 0;
    const char *tk;
    json_t *tv;
    json_obj_foreach(compat_rules_get("endpointTypes"), t, tk, tv) if (ntypes < ARRAY_LEN(types)) types[ntypes++] = tk;
    const char *pid;
    json_obj_foreach(provs, i, pid, pv) {
        if (!json_is_obj(pv)) continue;
        char *powner = xasprintf("provider \"%s\"", pid);
        coerce_to_vocabulary(pv, "type", powner, types, ntypes, et_closest_type, path, warns);
        normalize_compat(json_get(pv, "compat"), powner, path, warns);
        free(powner);
        json_t *models = json_get(pv, "models"), *m;
        json_arr_foreach(models, k, m) {
            if (!json_is_obj(m)) continue;
            const char *id = json_get_str(m, "id") ? json_get_str(m, "id") : "<unnamed>";
            char *owner = xasprintf("provider \"%s\", model \"%s\"", pid, id);
            normalize_input(m, path, owner, warns);
            normalize_compat(json_get(m, "compat"), owner, path, warns);
            free(owner);
        }
        json_t *ovr = json_get_obj(pv, "modelOverrides"), *ov;
        const char *mid;
        json_obj_foreach(ovr, k, mid, ov) {
            if (!json_is_obj(ov)) continue;
            char *owner = xasprintf("provider \"%s\", model override \"%s\"", pid, mid);
            normalize_input(ov, path, owner, warns);
            normalize_compat(json_get(ov, "compat"), owner, path, warns);
            free(owner);
        }
    }
}

static json_t *load_custom_models_file(void) {
    g_cfg_mtime = cfg_mtime();
    for (size_t i = 0; i < ARRAY_LEN(g_cfg_names); i++) {
        char *p = omc_agent_path(g_cfg_names[i]);
        if (!fs_is_file(p)) {
            free(p);
            continue;
        }
        json_t *j = NULL;
        if (str_ends(p, ".json")) {
            size_t n;
            char *s = fs_read(p, &n);
            if (s) j = json_parse(s, n, NULL);
            free(s);
        } else if (yaml_parse_file_json) {
            char *err = NULL;
            j = yaml_parse_file_json(p, &err);
            if (err) {
                LOGW("models config %s: %s", p, err);
                free(err);
            }
        }
        if (j) {
            strvec_t warns = {0};
            normalize_models_config(j, p, &warns);
            catalog_publish_models_file_warnings(&warns);
            strvec_free(&warns);
            free(p);
            return j;
        }
        free(p);
    }
    catalog_publish_models_file_warnings(NULL);
    return NULL;
}

/* proxy reference lookup over the bundled rows; built before the first custom model joins the list. Caller holds the
 * init once or g_lock. */
static const compat_ref_index_t *reference_index(void) {
    static compat_ref_index_t *idx;
    if (!idx) {
        idx = compat_ref_index_new();
        for (size_t i = 0; i < g_bundled; i++) {
            const ai_model_t *m = g_models.v[i];
            /* omp discovers this provider's rows online; they are not bundled references */
            if (str_eq(m->provider, "charm-hyper")) continue;
            compat_ref_index_add(idx, m->raw);
        }
        compat_ref_index_finish(idx);
    }
    return idx;
}

/* buildModel({...toModelSpec(row), baseUrl, compat}): the row's policy follows its endpoint. The old object stays
 * allocated: other threads and the reference index may hold it. */
static void row_install(ai_model_t *m, json_t *o) {
    compat_resolve_model(o);
    m->raw = o;
    fill_model(m);
    if (compat_api_has_record(m->api)) m->compat_defaults = NULL;
}

static void row_rebuild(ai_model_t *m, const char *url, const json_t *pcompat) {
    json_t *o = json_clone(m->raw);
    json_t *compat = compat_merge(json_get_obj(o, "compatConfig"), pcompat);
    json_del(o, "compat");
    json_del(o, "compatConfig");
    if (compat) json_set(o, "compat", compat);
    if (url) json_set_str(o, "baseUrl", url);
    row_install(m, o);
}

/* the provider's compat with disableStrictTools folded in (owned or NULL) */
static json_t *provider_compat(const json_t *pv) {
    json_t *c = json_get_obj(pv, "compat") ? json_clone(json_get(pv, "compat")) : NULL;
    if (json_get_bool(pv, "disableStrictTools", false)) {
        if (!c) c = json_obj();
        json_set_bool(c, "disableStrictTools", true);
    }
    return c;
}

/* resolveProviderBaseUrl + the baseUrlApis scope: the effective APIs of the custom models inheriting the URL, plus a
 * provider `api` when there are none; no scope covers the whole provider. Owned, NULL when the row keeps its URL. */
static char *provider_row_base_url(const json_t *pv, const ai_model_t *m, const char *base) {
    if (!base) return NULL;
    const char *papi = json_get_str(pv, "api");
    json_t *models = json_get_arr(pv, "models"), *md;
    bool scoped = false, covered = false;
    json_arr_foreach(models, i, md) {
        if (json_get_str(md, "baseUrl")) continue;
        const char *a = json_get_str(md, "api");
        if (!a) a = papi;
        if (a) {
            scoped = true;
            if (str_eq(a, m->api)) covered = true;
        }
    }
    if (papi && json_len(models) == 0) {
        scoped = true;
        if (str_eq(papi, m->api)) covered = true;
    }
    if (scoped && !covered) return NULL;
    if (!scoped && str_eq(m->api, "openrouter-decisions")) { /* openrouterDecisionsBaseUrl: the /alpha sibling of the chat root */
        char *u = xstrdup(base);
        size_t n = strlen(u);
        while (n && u[n - 1] == '/') u[--n] = 0;
        if (n >= 3 && str_eq(u + n - 3, "/v1")) u[n -= 3] = 0;
        char *r = xasprintf("%s/alpha", u);
        free(u);
        return r;
    }
    return xstrdup(base);
}

/* applyModelPatch for a `modelOverrides` entry: a compat patch merges into the row's configured compat and rebuilds;
 * limits and pricing stay as already resolved, explicit input and thinking win */
static void row_override(ai_model_t *m, json_t *mv) {
    const json_t *pc = json_get_obj(mv, "compat");
    if (!pc) {
        json_t *o = json_clone(m->raw); /* the old raw stays allocated: other threads may hold it */
        json_merge(o, mv);
        m->raw = o;
        fill_model(m);
        return;
    }
    json_t *o = json_clone(m->raw);
    json_t *compat = compat_merge(json_get_obj(o, "compatConfig"), pc);
    json_merge(o, mv);
    json_del(o, "compatConfig");
    json_set(o, "compat", compat);
    json_t *ctx = json_clone(json_get(o, "contextWindow")), *max = json_clone(json_get(o, "maxTokens"));
    json_t *cost = json_clone(json_get(o, "cost"));
    json_t *thinking = json_get_obj(mv, "thinking") ? json_clone(json_get(mv, "thinking")) : NULL;
    json_t *input = json_get(mv, "input") ? json_clone(json_get(mv, "input")) : NULL;
    compat_resolve_model(o);
    json_set(o, "contextWindow", ctx);
    json_set(o, "maxTokens", max);
    json_set(o, "cost", cost);
    if (thinking) {
        if (json_get_obj(o, "thinking")) json_set(o, "thinking", thinking);
        else json_free(thinking);
    }
    if (input) json_set(o, "input", input);
    m->raw = o;
    fill_model(m);
    if (compat_api_has_record(m->api)) m->compat_defaults = NULL;
}

/* matchesModelOverrideKey: a `modelOverrides` key whose `*` stands for any run of characters, `/` included */
static bool override_key_matches(const char *key, const char *id) {
    const char *star = strchr(key, '*');
    if (!star) return str_eq(key, id);
    size_t hl = (size_t)(star - key), il = strlen(id);
    const char *last = strrchr(key, '*'), *tail = last + 1;
    size_t tl = strlen(tail);
    if (il < hl + tl || strncmp(id, key, hl) || strcmp(id + il - tl, tail)) return false;
    size_t pos = hl, end = il - tl;
    for (const char *p = star + 1; p <= last;) {
        const char *q = strchr(p, '*');
        size_t n = (size_t)(q - p);
        if (n) {
            const char *at = NULL;
            for (size_t i = pos; i + n <= end && !at; i++)
                if (!strncmp(id + i, p, n)) at = id + i;
            if (!at) return false;
            pos = (size_t)(at - id) + n;
        }
        p = q + 1;
    }
    return true;
}

/* authoredPatchCompat: an authored `maxTokens` states the endpoint's real output ceiling, so OpenAI-family requests clamp
 * to it instead of the conservative 64k default for catalog limits; explicit `compat` keys still win (omp b973420c70) */
static void authored_patch_compat(json_t *patch) {
    if (!json_get(patch, "maxTokens")) return;
    json_t *clamp = json_obj();
    json_set_bool(clamp, "clampOutputToModelMax", true);
    json_set(patch, "compat", compat_merge(clamp, json_get_obj(patch, "compat")));
    json_free(clamp);
}

/* layerOverride: `top` over `base` (owned, returned): compat, headers, cost, promptCache and remoteCompaction merge per
 * field; every other field, thinking included, replaces */
static json_t *layer_override(json_t *base, const json_t *top) {
    static const char *const MAPS[] = {"compat", "headers", "cost", "promptCache", "remoteCompaction"};
    const char *k;
    json_t *v;
    json_obj_foreach((json_t *)top, i, k, v) {
        const json_t *b = json_get(base, k);
        bool map = false;
        for (size_t j = 0; j < ARRAY_LEN(MAPS) && !map; j++) map = !strcmp(k, MAPS[j]);
        if (map && json_is_obj(b) && json_is_obj(v)) {
            json_t *merged;
            if (!strcmp(k, "compat")) merged = compat_merge(b, v);
            else {
                merged = json_clone(b);
                const char *fk;
                json_t *fv;
                json_obj_foreach(v, f, fk, fv) json_set(merged, fk, json_clone(fv));
            }
            json_set(base, k, merged);
        } else {
            json_set(base, k, json_clone(v));
        }
    }
    return base;
}

/* resolveModelOverrideWithAliases: every wildcard key matching the id, layered in file order, with the model's own key
 * on top (omp 756bd6a05d); owned or NULL */
static json_t *resolve_model_override(const json_t *overrides, const char *id) {
    json_t *layered = NULL, *v;
    const char *k;
    json_obj_foreach((json_t *)overrides, i, k, v) {
        if (!json_is_obj(v) || !strchr(k, '*') || !override_key_matches(k, id)) continue;
        layered = layered ? layer_override(layered, v) : json_clone(v);
    }
    const json_t *own = json_get_obj(overrides, id);
    if (own) layered = layered ? layer_override(layered, own) : json_clone(own);
    return layered;
}

/* m->raw is read without the lock: the marked copy replaces it and the old one stays allocated (m's strings and
 * callers borrow from it) */
static void mark_gone(ai_model_t *m) {
    if (json_get_bool(m->raw, "gone", false)) return;
    json_t *o = json_clone(m->raw);
    json_set_bool(o, "gone", true);
    __atomic_store_n(&m->raw, o, __ATOMIC_RELEASE);
}

void catalog_mark_gone(const ai_model_t *m) {
    if (!m) return;
    pthread_rwlock_wrlock(&g_lock);
    mark_gone((ai_model_t *)m);
    pthread_rwlock_unlock(&g_lock);
}

/* endpoint-type probe targets of the applied models config: [{provider, baseUrl, headers?}] (#configEndpointProbes) */
static pthread_mutex_t g_probe_mu = PTHREAD_MUTEX_INITIALIZER;
static json_t *g_probe_targets;

json_t *catalog_endpoint_probe_targets(void) {
    catalog_init();
    pthread_mutex_lock(&g_probe_mu);
    json_t *r = g_probe_targets ? json_clone(g_probe_targets) : json_arr();
    pthread_mutex_unlock(&g_probe_mu);
    return r;
}

static void apply_custom(json_t *cfg) {
    ai_set_fallback_image_budget(json_get(cfg, "fallbackImageCountBudget")); /* a reload without it restores 5 */
    strvec_t keys = {0};
    json_t *targets = json_arr();
    /* provider info is read without the lock (catalog_provider_info): the reload edits a private copy of the map and
     * publishes it when it differs; the map it replaces stays allocated, since a reader may hold it or its strings */
    json_t *pmap_live = json_get_obj(g_providers, "providers");
    json_t *pmap = pmap_live ? json_clone(pmap_live) : json_obj();
    json_t *provs = json_get_obj(cfg, "providers");
    const char *pid;
    json_t *pv;
    json_obj_foreach(provs, i, pid, pv) {
        const char *base = json_get_str(pv, "baseUrl");
        const char *api = json_get_str(pv, "api");
        json_t *headers = json_get_obj(pv, "headers");
        /* resolveProviderEndpointType: the engine or gateway whose catalog rules the provider's models resolve; a cached
         * fingerprint of an untyped custom endpoint is the last fallback */
        char *probe_base = et_probe_base_url(pid, pv);
        json_t *detection = probe_base ? et_read_detection(pid, probe_base) : NULL;
        const char *ptype = et_resolve(pid, pv, json_get_str(detection, "type"));
        if (probe_base) {
            json_t *t = json_obj();
            json_set_str(t, "provider", pid);
            json_set_str(t, "baseUrl", probe_base);
            if (headers) json_set(t, "headers", json_clone(headers));
            json_push(targets, t);
        }
        free(probe_base);
        /* #loadBuiltInModels: a provider override rebuilds its bundled rows under the new URL and compat */
        json_t *pover = provider_compat(pv);
        if (base || pover) {
            (void)reference_index(); /* identity/reference.ts reads the rows as bundled */
            for (size_t k = 0; k < g_bundled; k++) {
                ai_model_t *m = g_models.v[k];
                if (!str_eq(m->provider, pid)) continue;
                char *url = provider_row_base_url(pv, m, base);
                row_rebuild(m, url, pover);
                free(url);
            }
        }
        json_free(pover);
        json_t *ov = json_get_obj(pv, "modelOverrides");
        const char *mid;
        json_t *mv;
        bool wild = false;
        json_obj_foreach(ov, k2, mid, mv) wild |= strchr(mid, '*') != NULL;
        strvec_t layered_ids = {0};
        for (size_t k = 0; wild && k < g_bundled; k++) {
            ai_model_t *m = g_models.v[k];
            if (!str_eq(m->provider, pid)) continue;
            json_t *lv = resolve_model_override(ov, m->id);
            if (!lv) continue;
            if (json_get(lv, "contextWindow")) m->context_window_pinned = true;
            strvec_push(&layered_ids, m->id);
            authored_patch_compat(lv);
            row_override(m, lv);
            json_free(lv);
        }
        json_obj_foreach(ov, k2, mid, mv) {
            if (strchr(mid, '*') || !json_is_obj(mv) || strvec_contains(&layered_ids, mid)) continue;
            /* direct index lookup: this runs inside catalog_init's pthread_once (catalog_find would re-enter it) */
            char *okey = xasprintf("%s\x1f%s", pid, mid);
            ai_model_t *m = hmap_get(&g_index, okey);
            free(okey);
            if (m) {
                json_t *lv = wild ? resolve_model_override(ov, mid) : json_clone(mv);
                if (json_get(lv, "contextWindow")) m->context_window_pinned = true;
                authored_patch_compat(lv);
                row_override(m, lv);
                json_free(lv);
            }
        }
        strvec_free(&layered_ids);
        json_t *models = json_get_arr(pv, "models"), *mm;
        json_arr_foreach(models, k3, mm) {
            json_t *o = json_clone(mm);
            if (!json_get_str(o, "provider")) json_set_str(o, "provider", pid);
            if (ptype) json_set_str(o, "providerType", ptype);
            if (!json_get_str(o, "api")) json_set_str(o, "api", api ? api : "openai-completions");
            if (!json_get_str(o, "baseUrl") && base) json_set_str(o, "baseUrl", base);
            if (headers && !json_get(o, "headers")) json_set(o, "headers", json_clone(headers));
            /* buildCustomModelOverlay: the provider's compat under the model's (authored) */
            authored_patch_compat(o);
            json_t *pcompat = json_get_obj(pv, "compat") ? json_clone(json_get(pv, "compat")) : NULL;
            if (json_get_bool(pv, "disableStrictTools", false)) {
                if (!pcompat) pcompat = json_obj();
                json_set_bool(pcompat, "disableStrictTools", true);
            }
            if (pcompat) {
                json_set(o, "compat", compat_merge(pcompat, json_get_obj(o, "compat")));
                json_free(pcompat);
            }
            compat_finalize_custom(o, compat_ref_lookup(reference_index(), json_get_str(o, "id")));
            /* resolveCustomModelIsOAuth: `auth: oauth`, or an unset `auth` on an Anthropic-wire endpoint (typically a
             * Claude-Code-style proxy expecting the cloaked request shape) */
            const char *pauth = json_get_str(pv, "auth");
            if (str_eq(pauth, "oauth") || (!pauth && str_eq(json_get_str(o, "api"), "anthropic-messages")))
                json_set_bool(o, "isOAuth", true);
            /* #finalizeModels: a provisional ladder takes the capability its probes learned (withThinkingCapability) */
            json_t *learned = tp_learned_row(o);
            if (learned) {
                json_free(o);
                o = learned;
            }
            ai_model_t *added = add_model(o);
            if (added) {
                if (compat_api_has_record(added->api)) added->compat_defaults = NULL;
                /* omp's inferred context-window tiers cover catalog rows; a custom model keeps its window */
                added->context_window_pinned = true;
                fill_model(added);
                strvec_push_own(&keys, xasprintf("%s\x1f%s", added->provider, added->id));
            }
        }
        /* register provider info for key resolution */
        if (!json_get(pmap, pid)) {
            json_t *info = json_obj();
            json_set_str(info, "id", pid);
            json_set(pmap, pid, info);
        }
        json_t *info = json_get(pmap, pid);
        if (info && !json_get_bool(info, "modelsYml", false)) json_set_bool(info, "modelsYml", true);
        /* `auth: none`: an endpoint that takes no credential (keylessProviders) */
        if (info && str_eq(json_get_str(pv, "auth"), "none") && !json_get_bool(info, "keyless", false))
            json_set_bool(info, "keyless", true);
        const char *key = json_get_str(pv, "apiKey");
        if (info && key && !str_eq(json_get_str(info, "configApiKey"), key)) json_set_str(info, "configApiKey", key);
        if (info && headers) json_set(info, "headers", json_clone(headers));
        json_free(detection);
    }
    if (pmap_live && json_equal(pmap, pmap_live)) json_free(pmap);
    else (void)json_swap(g_providers, "providers", pmap); /* the replaced map is retired, never freed */
    /* a reload retires the models the previous config defined and this one no longer does (omp drops them):
     * they leave the index and are marked gone, but stay allocated for sessions that still point at them */
    for (size_t i = 0; i < g_yml_keys.n; i++) {
        if (strvec_contains(&keys, g_yml_keys.v[i])) continue;
        ai_model_t *m = hmap_del(&g_index, g_yml_keys.v[i]);
        if (m) mark_gone(m);
    }
    strvec_free(&g_yml_keys);
    g_yml_keys = keys;
    pthread_mutex_lock(&g_probe_mu);
    json_free(g_probe_targets);
    g_probe_targets = targets;
    pthread_mutex_unlock(&g_probe_mu);
}

static bool refresh(bool force) {
    catalog_init();
    if (!force && cfg_mtime() == g_cfg_mtime) return false;
    /* parse outside the lock; an empty config (file deleted) still retires the previous models */
    json_t *custom = load_custom_models_file();
    pthread_rwlock_wrlock(&g_lock);
    json_t *empty = custom ? NULL : json_obj();
    apply_custom(custom ? custom : empty);
    pthread_rwlock_unlock(&g_lock);
    json_free(custom);
    json_free(empty);
    LOGI("models config changed on disk: catalog reloaded");
    return true;
}

bool catalog_refresh_if_stale(void) { return refresh(false); }
void catalog_reload_models_file(void) { refresh(true); }

/* Stencil Cloud (omp pass) is omp-hosted and not ported: its rows, provider entry, login and role-chain entries never
 * load, so nothing lists or resolves to it and role chains start at the entry omp falls through to without a Stencil
 * login */
static bool unported_provider(const char *id) { return str_eq(id, "stencil"); }

static void do_init(void) {
    json_t *cat = load_embedded_json("assets/models.json.z");
    g_providers = load_embedded_json("assets/providers.json.z");
    if (!g_providers) g_providers = json_obj();
    if (!json_get(g_providers, "providers")) json_set(g_providers, "providers", json_obj());
    json_t *pinfo = json_get_obj(g_providers, "providers"), *auth = json_get_arr(g_providers, "auth");
    json_del(pinfo, "stencil"); /* unported_provider */
    for (size_t i = json_len(auth); i > 0; i--)
        if (unported_provider(json_get_str(json_at(auth, i - 1), "id"))) json_free(json_arr_remove(auth, i - 1));
    const char *role;
    json_t *chain;
    json_obj_foreach(json_get_obj(g_providers, "roleDefaults"), i, role, chain) {
        for (size_t k = json_len(chain); k > 0; k--) {
            const char *pat = json_sv(json_at(chain, k - 1)), *sl = pat ? strchr(pat, '/') : NULL;
            char *prov = sl ? xstrndup(pat, (size_t)(sl - pat)) : NULL;
            if (unported_provider(prov)) json_free(json_arr_remove(chain, k - 1));
            free(prov);
        }
    }
    if (cat) {
        g_defaults = json_take(cat, "defaults");
        json_t *provs = json_get_obj(cat, "providers");
        const char *pid;
        json_t *pv;
        json_obj_foreach(provs, i, pid, pv) {
            if (unported_provider(pid)) continue;
            const char *mid;
            json_t *mv;
            json_obj_foreach(pv, j, mid, mv) {
                /* steal the object out of the tree to avoid a deep copy */
                pv->u.obj.vals[j] = json_null();
                add_model(mv);
            }
        }
        json_free(cat);
        g_bundled = g_models.n;
        hmap_init(&g_bundled_hosts);
        for (size_t i = 0; i < g_bundled; i++) {
            const ai_model_t *m = g_models.v[i];
            if (!m->provider || !m->base_url || hmap_has(&g_bundled_hosts, m->provider)) continue;
            const char *h = strstr(m->base_url, "://");
            h = h ? h + 3 : m->base_url;
            size_t n = strcspn(h, "/:?#");
            if (n) hmap_put(&g_bundled_hosts, m->provider, xstrndup(h, n));
        }
    } else {
        LOGE("bundled model catalog missing or corrupt");
    }
    json_t *custom = load_custom_models_file();
    if (custom) {
        apply_custom(custom);
        json_free(custom);
    }
}

void catalog_init(void) { pthread_once(&g_once, do_init); }

size_t catalog_count(void) {
    catalog_init();
    pthread_rwlock_rdlock(&g_lock);
    size_t n = g_models.n;
    pthread_rwlock_unlock(&g_lock);
    return n;
}

const ai_model_t *catalog_at(size_t i) {
    catalog_init();
    pthread_rwlock_rdlock(&g_lock);
    const ai_model_t *m = i < g_models.n ? g_models.v[i] : NULL;
    pthread_rwlock_unlock(&g_lock);
    return m;
}

const ai_model_t *catalog_register(json_t *obj) {
    catalog_init();
    bool resolved = json_is_obj(obj) && !json_get(obj, "compat"); /* discovered local models */
    if (resolved) compat_resolve_model(obj);
    json_t *learned = resolved ? tp_learned_row(obj) : NULL; /* #finalizeModels: withThinkingCapability */
    if (learned) {
        json_free(obj);
        obj = learned;
    }
    pthread_rwlock_wrlock(&g_lock);
    ai_model_t *m = add_model(obj);
    if (m && resolved && compat_api_has_record(m->api)) m->compat_defaults = NULL;
    pthread_rwlock_unlock(&g_lock);
    return m;
}

ai_model_t *catalog_model_variant(const ai_model_t *base, json_t *raw, bool rebuilt) {
    ai_model_t *m = xcalloc(1, sizeof *m);
    m->raw = raw;
    m->context_window_pinned = base && base->context_window_pinned;
    fill_model(m);
    m->compat_defaults = base ? base->compat_defaults : NULL;
    if (rebuilt && m->api && compat_api_has_record(m->api)) m->compat_defaults = NULL;
    return m;
}

void catalog_model_free(ai_model_t *m) {
    if (!m) return;
    json_free(m->raw);
    free(m);
}

/* callers hold g_lock (read) */
static const ai_model_t *find_unlocked(const char *provider, const char *id) {
    if (!id) return NULL;
    if (provider) {
        char *key = xasprintf("%s\x1f%s", provider, id);
        ai_model_t *m = hmap_get(&g_index, key);
        free(key);
        return m;
    }
    for (size_t i = 0; i < g_models.n; i++) {
        ai_model_t *m = g_models.v[i];
        if (strcmp(m->id, id) == 0) return m;
    }
    return NULL;
}

const ai_model_t *catalog_find(const char *provider, const char *id) {
    catalog_init();
    pthread_rwlock_rdlock(&g_lock);
    const ai_model_t *m = find_unlocked(provider, id);
    pthread_rwlock_unlock(&g_lock);
    return m;
}

/* provider preference order when an id is ambiguous */
static int provider_rank(const char *p) {
    static const char *order[] = {"anthropic", "openai", "google", "openai-codex", "xai", "groq", "cerebras",
                                  "mistral", "deepseek", "openrouter"};
    for (size_t i = 0; i < ARRAY_LEN(order); i++)
        if (strcmp(order[i], p) == 0) return (int)i;
    return 100;
}

static bool provider_has_credentials(const char *p);

static const ai_model_t *resolve_unlocked(const char *pattern);

const ai_model_t *catalog_resolve(const char *pattern) {
    catalog_init();
    if (!pattern || !*pattern) return NULL;
    pthread_rwlock_rdlock(&g_lock);
    const ai_model_t *m = resolve_unlocked(pattern);
    pthread_rwlock_unlock(&g_lock);
    return m;
}

/* callers hold g_lock (read) */
static const ai_model_t *resolve_unlocked(const char *pattern) {
    const char *slash = strchr(pattern, '/');
    if (slash) {
        char *prov = xstrndup(pattern, (size_t)(slash - pattern));
        const ai_model_t *m = find_unlocked(prov, slash + 1);
        if (!m) {
            /* fuzzy within provider */
            const ai_model_t *best = NULL;
            for (size_t i = 0; i < g_models.n; i++) {
                ai_model_t *c = g_models.v[i];
                if (strcmp(c->provider, prov) != 0) continue;
                if (str_istr(c->id, slash + 1) && (!best || strlen(c->id) < strlen(best->id))) best = c;
            }
            m = best;
        }
        free(prov);
        if (m) return m;
        /* ids like "openrouter-style/vendor/model" */
        const ai_model_t *exact = find_unlocked(NULL, pattern);
        if (exact) return exact;
    }
    /* exact id across providers: prefer authenticated, then provider rank */
    const ai_model_t *best = NULL;
    int best_score = 1 << 30;
    for (size_t i = 0; i < g_models.n; i++) {
        ai_model_t *m = g_models.v[i];
        if (strcasecmp(m->id, pattern) != 0) continue;
        int score = provider_rank(m->provider) + (provider_has_credentials(m->provider) ? 0 : 1000);
        if (score < best_score) {
            best = m;
            best_score = score;
        }
    }
    if (best) return best;
    /* substring match: shortest id, authenticated first */
    for (size_t i = 0; i < g_models.n; i++) {
        ai_model_t *m = g_models.v[i];
        if (!str_istr(m->id, pattern) && !str_istr(m->name, pattern)) continue;
        int score = (int)strlen(m->id) * 4 + provider_rank(m->provider) + (provider_has_credentials(m->provider) ? 0 : 5000);
        if (score < best_score) {
            best = m;
            best_score = score;
        }
    }
    return best;
}

json_t *catalog_provider_info(const char *provider) {
    catalog_init();
    return json_get(json_get_obj(g_providers, "providers"), provider);
}

json_t *catalog_api_defaults(const char *api) {
    catalog_init();
    return api ? json_get_obj(g_defaults, api) : NULL;
}

json_t *catalog_auth_providers(void) {
    catalog_init();
    return json_get_arr(g_providers, "auth");
}

/* Paused provider ids the operator turned back on (setUnpausedProviders; `auth.unpausedProviders` from operator
 * layers only, pushed by the settings module on every rebuild). */
static pthread_mutex_t g_unpaused_mu = PTHREAD_MUTEX_INITIALIZER;
static strvec_t g_unpaused;

void catalog_set_unpaused_providers(const json_t *ids) {
    strvec_t next = {0};
    json_t *v;
    json_arr_foreach(ids, i, v) if (json_is_str(v) && !strvec_contains(&next, json_sv(v))) strvec_push(&next, json_sv(v));
    pthread_mutex_lock(&g_unpaused_mu);
    strvec_t old = g_unpaused;
    g_unpaused = next;
    pthread_mutex_unlock(&g_unpaused_mu);
    strvec_free(&old);
}

static bool unpaused(const char *provider) {
    pthread_mutex_lock(&g_unpaused_mu);
    bool r = strvec_contains(&g_unpaused, provider);
    pthread_mutex_unlock(&g_unpaused_mu);
    return r;
}

static const json_t *auth_descriptor(const char *provider) {
    json_t *d;
    json_arr_foreach(catalog_auth_providers(), i, d) if (str_eq(json_get_str(d, "id"), provider)) return d;
    return NULL;
}

/* providerDisabledReason (compat/auth.ts): why the auth rules turn `provider` off (`disabled "<reason>"`); a
 * `from=` instant (`disabledFrom`, Unix ms) still ahead of now leaves it on. Borrowed. */
const char *catalog_provider_disabled_reason(const char *provider) {
    const json_t *d = provider ? auth_descriptor(provider) : NULL;
    const char *r = json_get_str(d, "disabled");
    if (!r || !*r) return NULL;
    if (json_get_num(d, "disabledFrom", -1) > (double)now_ms()) return NULL;
    return r;
}

/* providerListedFrom: when login pickers start offering `provider` (`listed-from "<instant>"`, Unix ms), else -1 */
int64_t catalog_provider_listed_from(const char *provider) {
    return (int64_t)json_get_num(provider ? auth_descriptor(provider) : NULL, "listedFrom", -1);
}

/* authPolicyFor(provider).maxInFlight: the plan's concurrent-request ceiling (`max-in-flight`, CoralBricks
 * Subscription's 1), else 0 */
int64_t catalog_provider_max_in_flight(const char *provider) {
    double v = json_get_num(provider ? auth_descriptor(provider) : NULL, "maxInFlight", 0);
    return isfinite(v) && v > 0 ? MAX((int64_t)1, (int64_t)floor(v)) : 0;
}

/* providerPauseReason: the disabled reason, unless `auth.unpausedProviders` lists the id (the end user's choice);
 * omc has no extension-registered logins that could take it back. A scheduled pause takes effect in running
 * sessions too: every read checks the clock. Borrowed. */
const char *catalog_provider_pause_reason(const char *provider) {
    if (!provider || unpaused(provider)) return NULL;
    return catalog_provider_disabled_reason(provider);
}

const char *catalog_provider_login_warning(const char *provider) {
    if (!provider) return NULL;
    json_t *d;
    json_arr_foreach(catalog_auth_providers(), i, d) if (str_eq(json_get_str(d, "id"), provider)) {
        const char *w = json_get_str(d, "loginWarning");
        return w && *w ? w : NULL;
    }
    return NULL;
}

/* compat/auth.ts providerConnectedName / providerActiveNotice / providerLoginNotice / providerManageUrl /
 * providerRequiredScope: one string field of the provider's auth rule (`connected-name`, `active-notice`, ...). Borrowed */
const char *catalog_provider_auth_text(const char *provider, const char *field) {
    const char *v = json_get_str(provider ? auth_descriptor(provider) : NULL, field);
    return v && *v ? v : NULL;
}

/* providerDisplayName: the provider's label outside sign-in prompts: `connected-name`, `name`, then its exact id */
const char *catalog_provider_display_name(const char *provider) {
    const char *v = catalog_provider_auth_text(provider, "connectedName");
    if (!v) v = catalog_provider_auth_text(provider, "name");
    return v ? v : provider;
}

/* providerAccessOff: a login whose grant (`scope`, space-separated; NULL = unknown) lacks the `required-scope` */
bool catalog_provider_access_off(const char *provider, const char *scope) {
    const char *req = catalog_provider_auth_text(provider, "requiredScope");
    if (!req || !scope) return false;
    size_t n = strlen(req);
    for (const char *p = strstr(scope, req); p; p = strstr(p + 1, req))
        if ((p == scope || p[-1] == ' ') && (p[n] == 0 || p[n] == ' ')) return false;
    return true;
}

char *catalog_provider_disabled_error(const char *provider) {
    const char *r = catalog_provider_pause_reason(provider);
    return r ? xasprintf("%s is turned off: %s", provider, r) : NULL;
}

json_t *catalog_role_defaults(void) {
    catalog_init();
    return json_get_obj(g_providers, "roleDefaults");
}

bool catalog_provider_keyless(const char *provider) {
    return provider && json_get_bool(catalog_provider_info(provider), "keyless", false);
}

const char *catalog_model_kind(const ai_model_t *m) {
    const char *k = m ? json_get_str(m->raw, "kind") : NULL;
    return k && *k ? k : "chat";
}

/* bundledHost: the host of the provider's bundled base URL (every provider bundles one origin), NULL without rows */
const char *catalog_bundled_host(const char *provider) {
    catalog_init();
    return provider ? hmap_get(&g_bundled_hosts, provider) : NULL;
}

const char *catalog_provider_default_model(const char *provider) {
    return json_get_str(catalog_provider_info(provider), "defaultModel");
}

bool model_supports_effort(const ai_model_t *m, ai_effort_t e) {
    if (e == EFFORT_OFF) return true;
    if (!m || !m->reasoning) return false;
    json_t *efforts = json_get_arr(m->thinking, "efforts");
    if (!efforts) return e <= EFFORT_HIGH;
    json_t *it;
    json_arr_foreach(efforts, i, it) {
        if (str_eq(json_sv(it), effort_name(e))) return true;
    }
    return false;
}

bool model_can_turn_thinking_off(const ai_model_t *m) {
    const json_t *th = m ? m->thinking : NULL;
    return !json_get_bool(th, "requiresEffort", false) || json_get_bool(th, "suppressWhenOff", false);
}

ai_effort_t model_resolve_off(const ai_model_t *m, ai_effort_t e) {
    if (e != EFFORT_OFF || !m || model_can_turn_thinking_off(m)) return e;
    for (int k = EFFORT_MINIMAL; k <= EFFORT_MAX; k++)
        if (model_supports_effort(m, (ai_effort_t)k)) return (ai_effort_t)k;
    return EFFORT_OFF;
}

ai_effort_t model_served_effort(const ai_model_t *m, ai_effort_t e) {
    if (e == EFFORT_OFF || !m || !m->reasoning) return EFFORT_OFF;
    if (model_supports_effort(m, e)) return e;
    if (e == EFFORT_PERSISTENT) return EFFORT_OFF;
    /* a thinking.effortMap entry that sends an unserved effort to a served tier reaching the wire unchanged (a gateway
     * answering `medium` as `high`) */
    const json_t *map = json_get_obj(m->thinking, "effortMap");
    const char *aliased = json_get_str(map, effort_name(e));
    ai_effort_t a = EFFORT_OFF;
    for (int k = EFFORT_MINIMAL; aliased && k <= EFFORT_MAX; k++)
        if (str_eq(aliased, effort_name((ai_effort_t)k))) a = (ai_effort_t)k;
    const char *self = a != EFFORT_OFF ? json_get_str(map, effort_name(a)) : NULL;
    return a != EFFORT_OFF && model_supports_effort(m, a) && (!self || str_eq(self, aliased)) ? a : EFFORT_OFF;
}

ai_effort_t model_clamp_effort(const ai_model_t *m, ai_effort_t e) {
    if (e == EFFORT_OFF || !m || !m->reasoning) return m && m->reasoning ? e : EFFORT_OFF;
    ai_effort_t served = model_served_effort(m, e); /* an alias is followed instead of stepping down */
    if (served != EFFORT_OFF) return served;
    if (e == EFFORT_PERSISTENT) { /* not a depth: only a declared model default stands in for it */
        ai_effort_t d;
        const char *dl = json_get_str(m->thinking, "defaultLevel");
        return dl && effort_parse(dl, &d) == 0 && model_supports_effort(m, d) ? d : EFFORT_OFF;
    }
    /* nearest lower supported, else nearest higher */
    for (int k = (int)e - 1; k >= EFFORT_MINIMAL; k--)
        if (model_supports_effort(m, (ai_effort_t)k)) return (ai_effort_t)k;
    for (int k = (int)e + 1; k <= EFFORT_MAX; k++)
        if (model_supports_effort(m, (ai_effort_t)k)) return (ai_effort_t)k;
    return e;
}

/* ---------- env api keys ---------- */

static const struct {
    const char *provider;
    const char *env;
} legacy_env[] = {
    {"azure-openai-responses", "AZURE_OPENAI_API_KEY"},
    {"jina", "JINA_API_KEY"},
    {"brave", "BRAVE_API_KEY"},
    {"tavily", "TAVILY_API_KEY"},
    {"perplexity", "PERPLEXITY_API_KEY"},
    {"tinyfish", "TINYFISH_API_KEY"},
    {"keenable", "KEENABLE_API_KEY"},
    {"sofya", "SOFYA_API_KEY"},
    {"firecrawl", "FIRECRAWL_API_KEY"},
    {"anthropic", "ANTHROPIC_OAUTH_TOKEN"},
    {"google", "GOOGLE_API_KEY"},
    {"github-copilot", "COPILOT_GITHUB_TOKEN"},
};

const char *ai_env_api_key_name(const char *provider) {
    json_t *info = catalog_provider_info(provider);
    json_t *vars = json_get_arr(info, "envVars"), *v;
    json_arr_foreach(vars, i, v) {
        if (json_is_str(v) && env_get(json_sv(v))) return json_sv(v);
    }
    if (vars && json_len(vars)) return json_sv(json_at(vars, 0));
    for (size_t i = 0; i < ARRAY_LEN(legacy_env); i++)
        if (strcmp(legacy_env[i].provider, provider) == 0) return legacy_env[i].env;
    return NULL;
}

char *ai_env_api_key(const char *provider) {
    json_t *info = catalog_provider_info(provider);
    json_t *vars = json_get_arr(info, "envVars"), *v;
    json_arr_foreach(vars, i, v) {
        const char *val = json_is_str(v) ? env_get(json_sv(v)) : NULL;
        if (val) return xstrdup(val);
    }
    for (size_t i = 0; i < ARRAY_LEN(legacy_env); i++) {
        if (strcmp(legacy_env[i].provider, provider) == 0) {
            const char *val = env_get(legacy_env[i].env);
            if (val) return xstrdup(val);
        }
    }
    /* models.yml apiKey: env var name or literal */
    const char *ck = json_get_str(info, "configApiKey");
    if (ck) {
        const char *ev = env_get(ck);
        if (ev) return xstrdup(ev);
        if (ck[0] == '!') return ai_command_values_enabled() ? proc_shell_capture(ck + 1, NULL, 10000) : NULL;
        return xstrdup(ck);
    }
    return NULL;
}

/* setCommandConfigValuesEnabled: metadata-only callers (`omc models` listing) never run `!command` values */
static volatile bool g_command_values = true;
void ai_set_command_values_enabled(bool on) { g_command_values = on; }
bool ai_command_values_enabled(void) { return g_command_values; }

/* hook implemented by the auth module; weak so ai can link standalone */
extern bool auth_has_credentials(const char *provider) __attribute__((weak));

static bool provider_has_credentials(const char *p) {
    if (auth_has_credentials && auth_has_credentials(p)) return true;
    if (catalog_provider_keyless(p)) return true;
    char *k = ai_env_api_key(p);
    bool ok = k != NULL;
    free(k);
    return ok;
}

/* hasVertexUrlTemplate / vertexUrlTemplateValues (omp c28434de2a): a Vertex partner row carries its address as a
 * `{project}` / `{location}` template only GOOGLE_CLOUD_PROJECT|GCP_PROJECT|GCLOUD_PROJECT with
 * GOOGLE_VERTEX_LOCATION|GOOGLE_CLOUD_LOCATION|VERTEX_LOCATION fill; with either unset no request can address it */
static bool unaddressable(const ai_model_t *m) {
    const char *u = m->base_url;
    if (!u || str_eq(m->api, "google-vertex")) return false;
    if (!strstr(u, "{project}") && !strstr(u, "{location}") && !strstr(u, "%7Bproject%7D") && !strstr(u, "%7Blocation%7D"))
        return false;
    bool project = !str_empty(env_get("GOOGLE_CLOUD_PROJECT")) || !str_empty(env_get("GCP_PROJECT")) || !str_empty(env_get("GCLOUD_PROJECT"));
    bool location = !str_empty(env_get("GOOGLE_VERTEX_LOCATION")) || !str_empty(env_get("GOOGLE_CLOUD_LOCATION")) ||
                    !str_empty(env_get("VERTEX_LOCATION"));
    return !(project && location);
}

bool catalog_model_available(const ai_model_t *m) {
    return m && !json_get_bool(m->raw, "gone", false) && !unaddressable(m) && provider_has_credentials(m->provider);
}

/* Port of catalog compat delegation (rules.json cascade: classes/openai.kdl): openai-class revision 5.6.0 is
 * "gated", >= 6.0.0 "restrained", everything else "eager". Identity comes from the catalog row; custom models
 * without one are classified from a `gpt-N[.M]` id like upstream's lenient classifier. */
static void parse_revision(const char *s, int v[3]) {
    v[0] = v[1] = v[2] = 0;
    for (int i = 0; i < 3 && s && *s; i++) {
        if (!isdigit((unsigned char)*s)) break;
        v[i] = (int)strtol(s, (char **)&s, 10);
        if (*s != '.') break;
        s++;
    }
}

/* compat/delegation.ts resolveDelegationBias: `balanced` when no rule assigns one (task/prompt-policy.ts: also before
 * a model is bound) */
const char *model_delegation_bias(const ai_model_t *m) {
    if (!m) return "balanced";
    json_t *ident = m->raw ? json_get_obj(m->raw, "identity") : NULL;
    const char *cls = json_get_str(ident, "class");
    const char *rev = json_get_str(ident, "revision");
    int v[3] = {0, 0, 0};
    bool have = false;
    if (cls) {
        if (rev) parse_revision(rev, v), have = true;
    } else if (m->id) {
        const char *id = strrchr(m->id, '/');
        id = id ? id + 1 : m->id;
        if (!strncasecmp(id, "gpt-", 4) && isdigit((unsigned char)id[4])) {
            cls = "openai";
            parse_revision(id + 4, v);
            have = true;
        }
    }
    if (!cls || strcmp(cls, "openai") != 0 || !have) return "balanced";
    if (v[0] == 5 && v[1] == 6 && v[2] == 0) return "gated";
    if (v[0] >= 6) return "restrained";
    return "balanced";
}

/* catalog compat cascade `web-search` / `web-search-model` (classes/{anthropic,gemini,openai,xai}.kdl and
 * providers/{anthropic,google,openai-codex,openrouter,xai,xai-oauth}.kdl; provider rules run after
 * the class rules). A model's own `webSearch` / `webSearchModel` field wins. */
static bool class_rev(const ai_model_t *m, const char *cls, int major) {
    json_t *ident = m->raw ? json_get_obj(m->raw, "identity") : NULL;
    if (!str_eq(json_get_str(ident, "class"), cls)) return false;
    if (major <= 0) return true;
    const char *rev = json_get_str(ident, "revision");
    if (!rev) return false;
    int v[3];
    parse_revision(rev, v);
    return v[0] >= major;
}

const char *model_web_search(const ai_model_t *m) {
    if (!m) return NULL;
    const char *own = m->raw ? json_get_str(m->raw, "webSearch") : NULL;
    if (own) return own;
    const char *r = NULL;
    if (class_rev(m, "anthropic", 4) && str_eq(m->api, "anthropic-messages")) r = "anthropic";
    if (class_rev(m, "gemini", 2) && str_eq(m->api, "google-generative-ai"))
        r = "gemini";
    if (class_rev(m, "openai", 5) && str_eq(m->api, "openai-responses")) r = "openai";
    const char *p = m->provider ? m->provider : "";
    if (!strcmp(p, "anthropic")) r = "anthropic";
    else if (!strcmp(p, "google")) r = "gemini";
    else if (!strcmp(p, "openai-codex")) r = "codex";
    else if (!strcmp(p, "openrouter")) r = "openrouter";
    else if (!strcmp(p, "xai") || !strcmp(p, "xai-oauth")) r = "xai";
    return r;
}

const char *model_web_search_model(const ai_model_t *m) {
    if (!m) return NULL;
    const char *own = m->raw ? json_get_str(m->raw, "webSearchModel") : NULL;
    if (own) return own;
    if (class_rev(m, "anthropic", 4) && str_eq(m->api, "anthropic-messages")) return "claude-haiku-4-5";
    if (class_rev(m, "gemini", 2) && str_eq(m->api, "google-generative-ai"))
        return "gemini-2.5-flash";
    if (class_rev(m, "openai", 5) && (str_eq(m->api, "openai-responses") || str_eq(m->api, "openai-codex-responses")))
        return "gpt-6-luna";
    if (class_rev(m, "xai", 0)) return "grok-4.5";
    return NULL;
}

void catalog_apply_context_policy(bool extended, bool (*opt_in)(const ai_model_t *m, int64_t standard)) {
    catalog_init();
    pthread_rwlock_wrlock(&g_lock);
    g_extended = extended;
    for (size_t i = 0; i < g_models.n; i++) {
        ai_model_t *m = g_models.v[i];
        bool ext = extended || (opt_in && m->context_window_ext > m->context_window_std && opt_in(m, m->context_window_std));
        m->context_window = ext ? m->context_window_ext : m->context_window_std;
    }
    pthread_rwlock_unlock(&g_lock);
}

bool catalog_context_tiers(const ai_model_t *m, int64_t *standard, int64_t *extended) {
    if (!m || m->context_window_ext <= m->context_window_std) return false;
    if (standard) *standard = m->context_window_std;
    if (extended) *extended = m->context_window_ext;
    return true;
}

