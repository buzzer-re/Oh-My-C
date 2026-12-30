#include <ctype.h>
#include <math.h>
#include <strings.h>
#include "tui/motion.h"
#include "settings.h"
#include "ai/ai.h"

#include "core/embed.h"
#include "core/fs.h"

#include <pthread.h>

/* Built-in defaults mirroring omp's registered setting defaults (subset that omc reads). */
static const char *DEFAULTS_JSON =
    "{"
    "\"defaultThinkingLevel\":\"high\","
    "\"hideThinkingBlock\":false,"
    "\"steeringMode\":\"one-at-a-time\","
    "\"followUpMode\":\"one-at-a-time\","
    "\"interruptMode\":\"immediate\","
    "\"personality\":\"default\","
    "\"includeModelInPrompt\":true,"
    "\"textVerbosity\":\"high\","
    "\"retry\":{\"enabled\":true,\"maxRetries\":10,\"baseDelayMs\":500,\"maxDelayMs\":300000},"
    "\"tools\":{\"approvalMode\":\"yolo\",\"maxTimeout\":0,\"intentTracing\":true,\"outputMaxColumns\":768,"
    "\"artifactSpillThreshold\":50,\"artifactTailBytes\":20,\"artifactTailLines\":500,\"artifactHeadBytes\":20,\"artifactMaxBytes\":16},"
    "\"bash\":{\"enabled\":true},"
    "\"edit\":{\"mode\":\"sloppy\",\"fuzzyMatch\":true,\"fuzzyThreshold\":0.95},"
    "\"read\":{\"defaultLimit\":300},"
    "\"readLineNumbers\":false,"
    "\"compaction\":{\"enabled\":true,\"thresholdPercent\":-1,\"thresholdTokens\":-1,\"reserveTokens\":16384,\"keepRecentTokens\":20000,"
    "\"autoContinue\":true},"
    "\"theme\":{\"dark\":\"titanium\",\"light\":\"light\"},"
    "\"todo\":{\"enabled\":true},"
    "\"task\":{\"enabled\":true,\"maxConcurrency\":32,\"maxRecursionDepth\":1},"
    "\"web\":{\"enabled\":true},"
    "\"lsp\":{\"enabled\":true,\"diagnosticsOnWrite\":true,\"diagnosticsOnEdit\":false},"
    "\"startup\":{\"quiet\":false},"
    "\"ask\":{\"timeout\":0},"
    "\"providers\":{\"cacheRetention\":\"auto\",\"webSearchTimeoutSeconds\":60,\"streamIdleTimeoutSeconds\":-1},"
    "\"shellCommandPrefix\":\"\","
    "\"contextFiles\":{\"extra\":[]}"
    "}";

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static json_t *g_defaults, *g_global, *g_project, *g_overlay, *g_env, *g_runtime, *g_effective;
/* g_project as merged (#resolveProjectRead: disabledProviders may drop the native items) and the native project
 * config.yml's own modelRoles, which stay either way */
static json_t *g_project_resolved, *g_native_roles;
static char *g_global_path;
static char *g_project_dir;
static char *g_cwd;
/* the `--config` overlays in order (#readConfigOverlays: absolute path and migrated settings, NULL when unreadable);
 * one that names the main config reads the live global layer instead (#mergeConfigOverlays, omp b449ff0e82) */
static strvec_t g_overlay_paths;
static VEC(json_t *) g_overlay_srcs;
static bool g_overlay_writable;

extern json_t *yaml_parse_file_json(const char *path, char **err) __attribute__((weak));
extern char *yaml_dump(const json_t *j) __attribute__((weak));
extern char *yaml_reconcile(const char *source, const json_t *target) __attribute__((weak));

/* a legacy display.<leaf> boolean (nested wins over quoted-dotted), removed from both spots: 1 / 0, -1 when unset */
static int legacy_display_flag(json_t *raw, json_t *display, const char *leaf) {
    char *dotted_key = xasprintf("display.%s", leaf);
    const json_t *nested = display ? json_get(display, leaf) : NULL, *dotted = json_get(raw, dotted_key);
    int v = json_is_bool(nested) ? nested->u.b : json_is_bool(dotted) ? dotted->u.b : -1;
    if (display) json_del(display, leaf);
    json_del(raw, dotted_key);
    free(dotted_key);
    return v;
}

static json_t *display_obj(json_t *raw, json_t **display) {
    if (!*display) {
        *display = json_obj();
        json_set(raw, "display", *display);
    }
    return *display;
}

/* #migrateRawSettings: images.autoResize became the opt-out images.noAutoResize; an old value is dropped, not carried
 * over (full-size images are an explicit opt-in under the new key).
 * display.hideToolActivity (boolean) -> display.toolActivity (detailed | concise | hidden): true hid
 * tool calls, false drew full cards. Nested values win over quoted-dotted ones; an explicit new mode wins over both.
 * display.showTokenUsage / display.showTurnTime (booleans) -> display.usage.items: the turn footer always showed, so
 * its items stay; showTokenUsage added the request row's metrics and showTurnTime its Δ. An explicit `false` writes
 * the turn defaults so it still overrides a lower layer's `true`; an explicit item list wins over both.
 * encourageEdits was retired: the system prompt always forbids python edits. */
static void migrate_raw(json_t *raw) {
    json_del(raw, "encourageEdits");
    json_t *images = json_get(raw, "images");
    if (json_is_obj(images)) json_del(images, "autoResize");
    json_del(raw, "images.autoResize");
    json_t *display = json_get(raw, "display");
    if (!json_is_obj(display)) display = NULL;
    int hide = legacy_display_flag(raw, display, "hideToolActivity");
    if (hide >= 0 && !(display && json_get(display, "toolActivity")) && !json_get(raw, "display.toolActivity"))
        json_set_str(display_obj(raw, &display), "toolActivity", hide ? "hidden" : "detailed");
    int tokens = legacy_display_flag(raw, display, "showTokenUsage"), turn_time = legacy_display_flag(raw, display, "showTurnTime");
    json_t *usage = display ? json_get(display, "usage") : NULL;
    if (!json_is_obj(usage)) usage = NULL;
    if (tokens < 0 || (usage && json_get(usage, "items")) || json_get(raw, "display.usage.items")) return;
    json_t *items = json_arr();
    static const char *const TURN[] = {"turn.time", "turn.tokens", "turn.cost"};
    static const char *const REQUEST[] = {"request.stamp", "request.input", "request.output",
                                          "request.cache", "request.ttft",  "request.rate"};
    for (size_t i = 0; i < ARRAY_LEN(TURN); i++) json_push(items, json_str(TURN[i]));
    for (size_t i = 0; tokens && i < ARRAY_LEN(REQUEST); i++) json_push(items, json_str(REQUEST[i]));
    if (tokens && turn_time > 0) json_push(items, json_str("request.delta"));
    if (!usage) {
        usage = json_obj();
        json_set(display_obj(raw, &display), "usage", usage);
    }
    json_set(usage, "items", items);
}

static json_t *load_file(const char *path) {
    if (!fs_is_file(path)) return NULL;
    json_t *j = NULL;
    if (str_ends(path, ".json") || str_ends(path, ".jsonc")) {
        size_t n;
        char *s = fs_read(path, &n);
        if (s) j = json_parse(s, n, NULL);
        free(s);
    } else if (yaml_parse_file_json) {
        char *err = NULL;
        j = yaml_parse_file_json(path, &err);
        if (err) {
            fprintf(stderr, "omc: warning: %s: %s\n", path, err);
            free(err);
        }
    }
    if (j && !json_is_obj(j)) {
        json_free(j);
        j = NULL;
    }
    if (j) migrate_raw(j);
    return j;
}

#define SPINNER_INTERVAL_MIN_MS 50
#define MIN_MAX_FPS 1
#define MAX_MAX_FPS 120

static void set_path(json_t *root, const char *path, json_t *val);

/* Number(value.trim() || NaN) restricted to integers: a JS numeric literal such as "80", "8e1" or "0x50" */
static bool parse_whole_number(const char *s, double *out) {
    if (!s) return false;
    while (isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) n--;
    if (!n) return false;
    char *t = xstrndup(s, n);
    char *end = NULL;
    double v = strtod(t, &end);
    bool ok = end && !*end && isfinite(v) && !strchr(t, 'n') && !strchr(t, 'N');
    free(t);
    if (!ok || v != floor(v)) return false;
    *out = v;
    return true;
}

static void set_err(char **err, char *msg) {
    if (err) *err = msg;
    else free(msg);
}

bool settings_parse_spinner_interval(const char *s, int *out, char **err) {
    double v;
    if (parse_whole_number(s, &v) && (v == TUI_SPINNER_INTERVAL_STATIC || (v >= SPINNER_INTERVAL_MIN_MS && v <= 2147483647.0))) {
        *out = (int)v;
        return true;
    }
    set_err(err, xasprintf("Spinner interval must be %d (static) or a whole number of milliseconds \xe2\x89\xa5 %d, got \"%s\".",
                           TUI_SPINNER_INTERVAL_STATIC, SPINNER_INTERVAL_MIN_MS, s ? s : ""));
    return false;
}

bool settings_parse_max_fps(const char *s, int *out, char **err) {
    double v;
    if (parse_whole_number(s, &v) && v >= MIN_MAX_FPS && v <= MAX_MAX_FPS) {
        *out = (int)v;
        return true;
    }
    set_err(err, xasprintf("Max frames per second must be a whole number from %d to %d, got \"%s\".", MIN_MAX_FPS, MAX_MAX_FPS, s ? s : ""));
    return false;
}

bool settings_parse_motion_mode(const char *s, tui_motion_mode_t *out, char **err) {
    const char *p = s ? s : "";
    while (isspace((unsigned char)*p)) p++;
    size_t n = strlen(p);
    while (n && isspace((unsigned char)p[n - 1])) n--;
    if (n == 4 && !strncasecmp(p, "full", 4)) return *out = TUI_MOTION_FULL, true;
    if (n == 7 && !strncasecmp(p, "reduced", 7)) return *out = TUI_MOTION_REDUCED, true;
    if (n == 4 && !strncasecmp(p, "none", 4)) return *out = TUI_MOTION_NONE, true;
    set_err(err, xasprintf("Motion mode must be one of full, reduced, none, got \"%s\".", s ? s : ""));
    return false;
}

/* the settings with an `env` in their definition that omc reads through this layer: an unparseable value is ignored */
static json_t *env_layer(void) {
    json_t *e = NULL;
    const char *v;
    int n;
    tui_motion_mode_t m;
    if ((v = env_get("PI_SPINNER_INTERVAL")) && settings_parse_spinner_interval(v, &n, NULL)) {
        if (!e) e = json_obj();
        set_path(e, "tui.spinnerInterval", json_num(n));
    }
    if ((v = env_get("PI_MAX_FPS")) && settings_parse_max_fps(v, &n, NULL)) {
        if (!e) e = json_obj();
        set_path(e, "tui.maxFps", json_num(n));
    }
    if ((v = env_get("PI_MOTION")) && settings_parse_motion_mode(v, &m, NULL)) {
        if (!e) e = json_obj();
        set_path(e, "tui.motion", json_str(m == TUI_MOTION_NONE ? "none" : m == TUI_MOTION_REDUCED ? "reduced" : "full"));
    }
    if ((v = env_get("PI_INTENT_TRACING"))) { /* tools.intentTracing env (boolean parser: true/1/yes/on, false/0/no/off) */
        char *t = str_trim(v);
        for (char *p = t; *p; p++) *p = (char)tolower((unsigned char)*p);
        int b = !strcmp(t, "true") || !strcmp(t, "1") || !strcmp(t, "yes") || !strcmp(t, "on")     ? 1
                : !strcmp(t, "false") || !strcmp(t, "0") || !strcmp(t, "no") || !strcmp(t, "off") ? 0
                                                                                                  : -1;
        free(t);
        if (b >= 0) {
            if (!e) e = json_obj();
            set_path(e, "tools.intentTracing", json_bool(b));
        }
    }
    return e;
}

/* ---------- layered array merges and path-scoped rule lists (omp settings.ts #deepMerge, resolvePathScopedArray) ---------- */

/* array settings declaring `merge: "prepend"` and `pathScoped: {valuesKey, itemType: "object"}` */
static const struct {
    const char *path, *values_key;
} SCOPED_LISTS[] = {
    {"bash.patterns", "patterns"}, {"bashInterceptor.patterns", "patterns"}, {"toolInterceptor.rules", "rules"}};

/* array settings declaring `merge: "append"`: disabledExtensions and enabledExtensions (omp 0cd1160e2e) */
static const char *const APPEND_LISTS[] = {"disabledExtensions", "enabledExtensions"};

int settings_list_merge(const char *path) {
    for (size_t i = 0; i < ARRAY_LEN(SCOPED_LISTS); i++)
        if (str_eq(path, SCOPED_LISTS[i].path)) return SETTINGS_MERGE_PREPEND;
    for (size_t i = 0; i < ARRAY_LEN(APPEND_LISTS); i++)
        if (str_eq(path, APPEND_LISTS[i])) return SETTINGS_MERGE_APPEND;
    return SETTINGS_MERGE_NONE;
}

bool settings_extension_disabled(const char *id) {
    /* cfgDisabledExtensions: disabledExtensions minus enabledExtensions */
    const json_t *dis = settings_get("disabledExtensions"), *en = settings_get("enabledExtensions"), *x;
    bool listed = false;
    json_arr_foreach((json_t *)dis, i, x) listed |= json_is_str(x) && str_eq(json_sv(x), id);
    if (!listed) return false;
    json_arr_foreach((json_t *)en, i, x) if (json_is_str(x) && str_eq(json_sv(x), id)) return false;
    return true;
}

/* DEFAULT_TOOL_INTERCEPTOR_RULES: one rule per entry of prompts/judge/tool-interceptor.json (owned) */
json_t *settings_tool_interceptor_default_rules(void) {
    json_t *out = json_arr();
    const char *raw = embed_get("prompts/coding-agent/prompts/judge/tool-interceptor.json", NULL);
    json_t *file = raw ? json_parse_str(raw) : NULL;
    for (size_t i = 0; json_is_obj(file) && i < file->u.obj.n; i++) {
        const json_t *spec = file->u.obj.vals[i];
        json_t *r = json_obj();
        if (json_get(spec, "tools")) json_set(r, "tools", json_clone(json_get(spec, "tools")));
        if (json_get(spec, "suggestedTool")) json_set(r, "suggestedTool", json_clone(json_get(spec, "suggestedTool")));
        if (json_get(spec, "pattern")) json_set(r, "pattern", json_clone(json_get(spec, "pattern")));
        if (json_get(spec, "instructions")) json_set(r, "question", json_clone(json_get(spec, "instructions")));
        if (json_get(spec, "message")) json_set(r, "message", json_clone(json_get(spec, "message")));
        json_push(out, r);
    }
    json_free(file);
    return out;
}

typedef enum { MERGE_REPLACE, MERGE_COMBINE, MERGE_LAYER } merge_mode_t;

static void path_scope_prefixes(const json_t *entry, strvec_t *out) {
    static const char *const keys[] = {"path", "paths", "pathPrefix", "pathPrefixes"};
    for (size_t i = 0; i < ARRAY_LEN(keys); i++) {
        const json_t *v = json_get(entry, keys[i]), *x;
        if (json_is_str(v)) strvec_push(out, json_sv(v));
        else json_arr_foreach(v, k, x) if (json_is_str(x)) strvec_push(out, json_sv(x));
    }
}

/* scopedListDefault: a non-empty list of only scoped entries keeps the setting's default (the built-in interceptor
 * rules; the bash lists have none); any unscoped entry replaces it */
static json_t *scoped_list_default(const char *path, const json_t *list) {
    if (!str_eq(path, "toolInterceptor.rules") || !json_len(list)) return json_arr();
    const json_t *e;
    json_arr_foreach(list, i, e) {
        if (!json_is_obj(e)) continue;
        strvec_t pre = {0};
        path_scope_prefixes(e, &pre);
        bool unscoped = pre.n == 0;
        strvec_free(&pre);
        if (unscoped) return json_arr();
    }
    return settings_tool_interceptor_default_rules();
}

/* #deepMerge: `src` over `dst` in place. `mode` decides how a prepend or append array combines with the lower value:
 * replace (the higher array wins), combine (prepend onto / append to the lower array as found), layer (as combine, and
 * a lower layer leaving it unset or null contributes the default from `defaults`). An empty higher array still
 * replaces. */
static void layer_merge(json_t *dst, const json_t *src, const char *prefix, merge_mode_t mode, const json_t *defaults) {
    if (!json_is_obj(dst) || !json_is_obj(src)) return;
    for (size_t i = 0; i < src->u.obj.n; i++) {
        const char *k = src->u.obj.keys[i];
        json_t *sv = src->u.obj.vals[i];
        json_t *dv = json_get(dst, k);
        char *sp = *prefix ? xasprintf("%s.%s", prefix, k) : xstrdup(k);
        if (json_is_obj(sv) && (json_is_obj(dv) || (!dv && mode == MERGE_LAYER))) {
            if (!dv) {
                json_set(dst, k, json_obj());
                dv = json_get(dst, k);
            }
            layer_merge(dv, sv, sp, mode, defaults);
        } else if (mode != MERGE_REPLACE && json_is_arr(sv) && settings_list_merge(sp) && json_len(sv) > 0) {
            json_t *base = NULL;
            if (json_is_arr(dv)) {
                base = json_clone(dv);
                json_t *d = scoped_list_default(sp, dv), *x;
                json_arr_foreach(d, j, x) json_push(base, json_clone(x));
                json_free(d);
            } else if (mode == MERGE_LAYER && json_is_null(dv)) {
                const json_t *def = defaults ? json_path((json_t *)defaults, sp) : NULL;
                if (json_is_arr(def)) base = json_clone(def);
                else if (defaults && str_eq(sp, "toolInterceptor.rules")) base = settings_tool_interceptor_default_rules();
            }
            json_t *out, *x;
            if (settings_list_merge(sp) == SETTINGS_MERGE_APPEND) {
                out = base ? base : json_arr();
                base = NULL;
                json_arr_foreach(sv, j, x) json_push(out, json_clone(x));
            } else {
                out = json_clone(sv);
                json_arr_foreach(base, j, x) json_push(out, json_clone(x));
            }
            json_free(base);
            json_set(dst, k, out);
        } else {
            json_set(dst, k, json_clone(sv));
        }
        free(sp);
    }
}

static bool path_matches_prefix(const char *cwd, const char *prefix, const char *proc_cwd) {
    char *p = path_abs(prefix, proc_cwd), *c = path_abs(cwd, proc_cwd);
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/') p[--n] = 0;
    bool ok = !strncmp(c, p, n) && (c[n] == 0 || c[n] == '/' || (n == 1 && p[0] == '/'));
    free(p);
    free(c);
    return ok;
}

/* resolvePathScopedObjects: unscoped entries pass through; a scoped entry whose prefix covers `cwd` contributes its
 * other fields as an inline rule, then its nested `values` / `items` / <values_key> entries resolved the same way */
static void resolve_scoped_objects(const json_t *entries, const char *values_key, const char *cwd, const char *proc_cwd,
                                   json_t *out, int depth) {
    if (depth > 32) return;
    json_t *e;
    json_arr_foreach(entries, i, e) {
        if (!json_is_obj(e)) continue;
        strvec_t pre = {0};
        path_scope_prefixes(e, &pre);
        if (!pre.n) {
            json_push(out, json_clone(e));
            strvec_free(&pre);
            continue;
        }
        bool in = false;
        for (size_t k = 0; k < pre.n && !in; k++) in = path_matches_prefix(cwd, pre.v[k], proc_cwd);
        strvec_free(&pre);
        if (!in) continue;
        const char *const drop[] = {"path", "paths", "pathPrefix", "pathPrefixes", "values", "items", values_key};
        json_t *inl = json_obj();
        for (size_t k = 0; k < e->u.obj.n; k++) {
            bool skip = false;
            for (size_t d = 0; d < ARRAY_LEN(drop) && !skip; d++) skip = str_eq(e->u.obj.keys[k], drop[d]);
            if (!skip) json_set(inl, e->u.obj.keys[k], json_clone(e->u.obj.vals[k]));
        }
        if (json_len(inl) > 0) json_push(out, inl);
        else json_free(inl);
        const char *const nested[] = {"values", "items", values_key};
        for (size_t d = 0; d < ARRAY_LEN(nested); d++)
            if (json_is_arr(json_get(e, nested[d])))
                resolve_scoped_objects(json_get(e, nested[d]), values_key, cwd, proc_cwd, out, depth + 1);
    }
}

/* the merged view's path-scoped rule lists resolved for `cwd` (configuredValue) */
static void resolve_path_scoped(json_t *view, const char *cwd) {
    char *proc_cwd = get_cwd();
    for (size_t i = 0; i < ARRAY_LEN(SCOPED_LISTS); i++) {
        json_t *v = json_path(view, SCOPED_LISTS[i].path);
        if (!json_is_arr(v)) continue;
        json_t *out = json_arr();
        resolve_scoped_objects(v, SCOPED_LISTS[i].values_key, cwd ? cwd : proc_cwd, proc_cwd, out, 0);
        json_t *d = scoped_list_default(SCOPED_LISTS[i].path, v), *x;
        json_arr_foreach(d, j, x) json_push(out, json_clone(x));
        json_free(d);
        set_path(view, SCOPED_LISTS[i].path, out);
    }
    free(proc_cwd);
}

/* the disabledProviders strings the layers resolve to with `project` as the project layer */
static strvec_t disabled_providers(const json_t *project) {
    json_t *m = json_obj();
    const json_t *layers[] = {g_global, project, g_overlay, g_env, g_runtime};
    for (size_t i = 0; i < ARRAY_LEN(layers); i++)
        if (layers[i]) json_merge(m, layers[i]);
    strvec_t out = {0};
    json_t *x;
    json_arr_foreach(json_get(m, "disabledProviders"), i, x) if (json_is_str(x) && !strvec_contains(&out, json_sv(x)))
        strvec_push(&out, json_sv(x));
    json_free(m);
    return out;
}

static bool same_set(const strvec_t *a, const strvec_t *b) {
    if (a->n != b->n) return false;
    for (size_t i = 0; i < a->n; i++)
        if (!strvec_contains(b, a->v[i])) return false;
    return true;
}

/* #resolveProjectRead: `disabledProviders`, from any layer (the project's own native config included), drops the
 * native provider's project items; the native config.yml's modelRoles stay. A project config that disables itself
 * keeps only that switch, so removing its other settings cannot undo the decision. Owned. */
static json_t *resolve_project(void) {
    if (!g_project || !g_project_dir) return g_project ? json_clone(g_project) : NULL;
    strvec_t disabled = disabled_providers(g_project);
    json_t *out;
    if (!strvec_contains(&disabled, "native")) {
        out = json_clone(g_project);
    } else {
        out = json_obj();
        if (g_native_roles) json_set(out, "modelRoles", json_clone(g_native_roles));
        const json_t *sw = json_get(g_project, "disabledProviders");
        if (sw) {
            strvec_t remaining = disabled_providers(out);
            if (!same_set(&disabled, &remaining)) json_set(out, "disabledProviders", json_clone(sw));
            strvec_free(&remaining);
        }
    }
    strvec_free(&disabled);
    return out;
}

/* The effective tree is read without the lock (settings_get and friends hand out borrowed pointers into it), from
 * any thread: an embedder runs sessions on several threads, and creating one writes a runtime setting. So a rebuild
 * makes a new tree and publishes it whole, and a superseded tree is retired, never freed: a reader on another thread
 * may still be inside it or hold a value from it. Writes that change nothing do not rebuild, so the retired trees
 * grow only with real changes. Caller holds g_mu. */
static json_t **g_retired;
static size_t g_nretired, g_capretired;

static void publish_effective(json_t *eff) {
    json_t *old = __atomic_load_n(&g_effective, __ATOMIC_RELAXED);
    __atomic_store_n(&g_effective, eff, __ATOMIC_RELEASE);
    if (!old) return;
    if (g_nretired == g_capretired) {
        g_capretired = g_capretired ? g_capretired * 2 : 8;
        g_retired = xrealloc(g_retired, g_capretired * sizeof *g_retired);
    }
    g_retired[g_nretired++] = old;
}

static json_t *effective(void) { return __atomic_load_n(&g_effective, __ATOMIC_ACQUIRE); }

static void rebuild(void) {
    json_t *eff = json_clone(g_defaults);
    json_free(g_env);
    g_env = env_layer();
    json_free(g_project_resolved);
    g_project_resolved = resolve_project();
    /* projectLayerForMerge: a cleared (null) project model role falls back to the global one */
    json_t *project = g_project_resolved ? json_clone(g_project_resolved) : NULL;
    json_t *proles = json_get_obj(project, "modelRoles");
    for (size_t i = 0; proles && i < proles->u.obj.n;) {
        json_t *v = proles->u.obj.vals[i];
        if (!json_is_str(v) && !json_is_arr(v)) json_del(proles, proles->u.obj.keys[i]);
        else i++;
    }
    /* precedence: runtime override (flags, session-only writes), the definition's environment variable, overlay, project, global */
    json_t *layers[] = {g_global, project, g_overlay, g_env, g_runtime};
    /* #mergeOwnLayers: project and the `--config` overlay layer prepend-merged lists over the lower layers */
    static const merge_mode_t modes[] = {MERGE_REPLACE, MERGE_LAYER, MERGE_LAYER, MERGE_REPLACE, MERGE_REPLACE};
    for (size_t i = 0; i < ARRAY_LEN(layers); i++)
        if (layers[i]) layer_merge(eff, layers[i], "", modes[i], g_defaults);
    json_free(project);
    resolve_path_scoped(eff, g_cwd);
    publish_effective(eff);
    /* effect(cfgOperatorUnpausedProviders, setUnpausedProviders): the operator layers' value (never a project
     * layer's) decides which paused providers are back on, applied to the process at once */
    json_t *op = json_path(g_defaults, "auth.unpausedProviders");
    json_t *olayers[] = {g_global, g_overlay, g_env, g_runtime};
    for (size_t i = 0; i < ARRAY_LEN(olayers); i++) {
        json_t *v = olayers[i] ? json_path(olayers[i], "auth.unpausedProviders") : NULL;
        if (v) op = v;
    }
    catalog_set_unpaused_providers(json_is_arr(op) ? op : NULL);
}

/* the project layer (<cwd>/.omc or <cwd>/.omp config files); caller holds g_mu */
static void load_project(const char *cwd) {
    json_free(g_project);
    g_project = json_obj();
    json_free(g_native_roles);
    g_native_roles = NULL;
    free(g_project_dir);
    g_project_dir = NULL;
    char *c = cwd ? xstrdup(cwd) : get_cwd();
    free(g_cwd);
    g_cwd = xstrdup(c);
    const char *pdirs[] = {".omc", ".omp"};
    for (size_t i = 0; i < ARRAY_LEN(pdirs) && !g_project_dir && project_trusted(); i++) {
        char *d = path_join(c, pdirs[i]);
        if (fs_is_dir(d)) {
            g_project_dir = xstrdup(d);
            const char *pf[] = {"settings.json", "config.yml", "config.yaml"};
            for (size_t k = 0; k < ARRAY_LEN(pf); k++) {
                char *p = path_join(d, pf[k]);
                json_t *j = load_file(p);
                if (j) {
                    if (str_eq(pf[k], "config.yml") && json_get(j, "modelRoles"))
                        g_native_roles = json_clone(json_get(j, "modelRoles"));
                    layer_merge(g_project, j, "", MERGE_COMBINE, NULL); /* #mergeProjectItems */
                    json_free(j);
                }
                free(p);
            }
        }
        free(d);
    }
    free(c);
}

/* #mergeConfigOverlays: the overlays merged in order, the live global layer at every position naming the main config,
 * so a /settings or /model write shows at once instead of the file's text from startup */
static void merge_overlays(void) {
    json_free(g_overlay);
    g_overlay = json_obj();
    g_overlay_writable = false;
    char *main_path = g_global_path ? path_abs(g_global_path, NULL) : NULL;
    for (size_t i = 0; i < g_overlay_srcs.n; i++) {
        bool writable = main_path && str_eq(g_overlay_paths.v[i], main_path);
        if (writable) g_overlay_writable = true;
        const json_t *src = writable ? g_global : g_overlay_srcs.v[i];
        if (src) layer_merge(g_overlay, src, "", MERGE_COMBINE, NULL);
    }
    free(main_path);
}

/* a global-layer write: #refreshWritableConfigOverlay, then the merged view */
static void rebuild_global(void) {
    if (g_overlay_writable) merge_overlays();
    rebuild();
}

void settings_init(const char *cwd, const strvec_t *overlay_files) {
    pthread_mutex_lock(&g_mu);
    if (!g_defaults) g_defaults = json_parse_str(DEFAULTS_JSON);
    const char *names[] = {"config.yml", "config.yaml", "settings.json"};
    free(g_global_path);
    g_global_path = NULL;
    json_free(g_global);
    g_global = NULL;
    for (size_t i = 0; i < ARRAY_LEN(names) && !g_global; i++) {
        char *p = omc_agent_path(names[i]);
        g_global = load_file(p);
        if (g_global || i == 0) {
            free(g_global_path);
            g_global_path = xstrdup(p);
        }
        free(p);
    }
    if (!g_global) g_global = json_obj();
    if (str_ends(g_global_path, "settings.json")) {
        free(g_global_path);
        g_global_path = omc_agent_path("config.yml");
    }
    load_project(cwd);
    for (size_t i = 0; i < g_overlay_srcs.n; i++) json_free(g_overlay_srcs.v[i]);
    g_overlay_srcs.n = 0;
    strvec_free(&g_overlay_paths);
    if (overlay_files) {
        for (size_t i = 0; i < overlay_files->n; i++) {
            char *abs = path_abs(overlay_files->v[i], project_trusted() ? NULL : omc_agent_dir());
            json_t *j = load_file(abs);
            if (!j) fprintf(stderr, "omc: warning: cannot load config %s\n", overlay_files->v[i]);
            strvec_push(&g_overlay_paths, abs);
            free(abs);
            vec_push(&g_overlay_srcs, j);
        }
    }
    merge_overlays();
    if (!g_runtime) g_runtime = json_obj();
    rebuild();
    pthread_mutex_unlock(&g_mu);
}

static void ensure(void);

void settings_reload_for_cwd(const char *cwd) {
    ensure();
    pthread_mutex_lock(&g_mu);
    load_project(cwd);
    rebuild();
    pthread_mutex_unlock(&g_mu);
}

static void ensure(void) {
    if (!effective()) settings_init(NULL, NULL);
}

json_t *settings_get(const char *path) {
    ensure();
    return json_path(effective(), path);
}

const char *settings_str(const char *path, const char *def) {
    json_t *v = settings_get(path);
    return json_is_str(v) ? json_sv(v) : def;
}

int64_t settings_int(const char *path, int64_t def) {
    json_t *v = settings_get(path);
    if (json_is_num(v)) return v->is_int ? v->u.num.i : json_d2i(v->u.num.d);
    if (json_is_str(v)) return strtoll(json_sv(v), NULL, 10);
    return def;
}

double settings_num(const char *path, double def) {
    json_t *v = settings_get(path);
    if (json_is_num(v)) return v->u.num.d;
    if (json_is_str(v)) return strtod(json_sv(v), NULL);
    return def;
}

bool settings_bool(const char *path, bool def) {
    json_t *v = settings_get(path);
    if (json_is_bool(v)) return v->u.b;
    if (json_is_str(v)) return str_ieq(json_sv(v), "true") || !strcmp(json_sv(v), "1");
    return def;
}

bool settings_is_configured(const char *path) {
    ensure();
    pthread_mutex_lock(&g_mu);
    json_t *layers[] = {g_global, g_project_resolved, g_overlay, g_runtime};
    bool r = false;
    for (size_t i = 0; i < ARRAY_LEN(layers) && !r; i++) r = layers[i] && json_path(layers[i], path) != NULL;
    pthread_mutex_unlock(&g_mu);
    return r;
}

/* set by dotted path creating intermediate objects */
static void set_path(json_t *root, const char *path, json_t *val) {
    strvec_t parts = str_split(path, ".");
    json_t *cur = root;
    for (size_t i = 0; i + 1 < parts.n; i++) {
        json_t *next = json_get(cur, parts.v[i]);
        if (!json_is_obj(next)) {
            next = json_obj();
            json_set(cur, parts.v[i], next);
        }
        cur = next;
    }
    json_set(cur, parts.v[parts.n - 1], val);
    strvec_free(&parts);
}

static void del_path(json_t *root, const char *path) {
    strvec_t parts = str_split(path, ".");
    json_t *cur = root;
    for (size_t i = 0; cur && i + 1 < parts.n; i++) cur = json_get_obj(cur, parts.v[i]);
    if (cur) json_del(cur, parts.v[parts.n - 1]);
    strvec_free(&parts);
}

/* change listeners (omp Setting.listen): called after a write, outside the lock, on the writing thread */
#define MAX_LISTENERS 8
static struct {
    void (*fn)(void *ud);
    void *ud;
} g_listeners[MAX_LISTENERS];
static size_t g_nlisteners;

void settings_on_change(void (*fn)(void *ud), void *ud) {
    pthread_mutex_lock(&g_mu);
    if (g_nlisteners < MAX_LISTENERS) g_listeners[g_nlisteners++] = (typeof(g_listeners[0])){fn, ud};
    pthread_mutex_unlock(&g_mu);
}

void settings_off_change(void (*fn)(void *ud), void *ud) {
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_nlisteners; i++) {
        if (g_listeners[i].fn != fn || g_listeners[i].ud != ud) continue;
        memmove(&g_listeners[i], &g_listeners[i + 1], (g_nlisteners - i - 1) * sizeof g_listeners[0]);
        g_nlisteners--;
        break;
    }
    pthread_mutex_unlock(&g_mu);
}

static void notify_change(void) {
    typeof(g_listeners[0]) copy[MAX_LISTENERS];
    pthread_mutex_lock(&g_mu);
    size_t n = g_nlisteners;
    memcpy(copy, g_listeners, n * sizeof copy[0]);
    pthread_mutex_unlock(&g_mu);
    for (size_t i = 0; i < n; i++) copy[i].fn(copy[i].ud);
}

void settings_set_runtime(const char *path, json_t *val) {
    ensure();
    pthread_mutex_lock(&g_mu);
    json_t *cur = json_path(g_runtime, path);
    if (cur && val && json_equal(cur, val)) { /* the same value: nothing to rebuild or tell */
        pthread_mutex_unlock(&g_mu);
        json_free(val);
        return;
    }
    set_path(g_runtime, path, val);
    rebuild();
    pthread_mutex_unlock(&g_mu);
    notify_change();
}

void settings_set_runtime_quiet(const char *path, json_t *val) {
    ensure();
    pthread_mutex_lock(&g_mu);
    json_t *cur = json_path(g_runtime, path);
    if (cur && val && json_equal(cur, val)) {
        pthread_mutex_unlock(&g_mu);
        json_free(val);
        return;
    }
    set_path(g_runtime, path, val);
    rebuild();
    pthread_mutex_unlock(&g_mu);
}

void settings_unset_runtime(const char *path) {
    ensure();
    pthread_mutex_lock(&g_mu);
    del_path(g_runtime, path);
    rebuild();
    pthread_mutex_unlock(&g_mu);
    notify_change();
}

/* Bun's YAML.stringify (omp stringifyYamlConfig) ends the document without a trailing newline */
static char *yaml_text(const json_t *j) {
    char *text = yaml_dump(j);
    size_t n = strlen(text);
    while (n && text[n - 1] == '\n') text[--n] = 0;
    return text;
}

/* reconcileYamlConfig (omp 0e1843250f): the file's own text edited to hold `target`, so a hand-maintained config.yml
 * keeps its comments and formatting; a blank file, or one the editor cannot follow, is serialized whole (the latter
 * with omp's warning). NULL when the text already holds `target` (nothing to write). */
static char *yaml_config_text(const char *path, const json_t *target) {
    char *source = fs_read(path, NULL);
    char *trimmed = source ? str_trim(source) : NULL;
    bool blank = !trimmed || !*trimmed;
    free(trimmed);
    if (blank || !yaml_reconcile) {
        free(source);
        return yaml_text(target);
    }
    char *r = yaml_reconcile(source, target);
    if (r && !strcmp(r, source)) {
        free(r);
        free(source);
        return NULL;
    }
    free(source);
    if (r) return r;
    LOGW("Settings: rewrote config without preserving its comments path=%s", path);
    return yaml_text(target);
}

static int save_global(void) {
    char *text;
    if (yaml_dump && !str_ends(g_global_path, ".json")) {
        text = yaml_config_text(g_global_path, g_global);
        if (!text) return 0;
    } else text = json_dump(g_global, 2);
    int rc = fs_write_atomic(g_global_path, text, strlen(text), 0600);
    free(text);
    return rc;
}

int settings_set_global(const char *path, json_t *val) {
    ensure();
    pthread_mutex_lock(&g_mu);
    /* #globalWriteIsNoop: re-setting the persisted value stages no config.yml rewrite */
    json_t *cur = json_path(g_global, path);
    if (cur && json_equal(cur, val)) {
        json_free(val);
        pthread_mutex_unlock(&g_mu);
        return 0;
    }
    set_path(g_global, path, val);
    rebuild_global();
    int rc = save_global();
    pthread_mutex_unlock(&g_mu);
    notify_change();
    return rc;
}

int settings_unset_global(const char *path) {
    ensure();
    pthread_mutex_lock(&g_mu);
    del_path(g_global, path);
    rebuild_global();
    int rc = save_global();
    pthread_mutex_unlock(&g_mu);
    notify_change();
    return rc;
}

json_t *settings_effective(void) {
    ensure();
    return effective();
}

json_t *settings_global(void) {
    ensure();
    return g_global;
}

const char *settings_global_path(void) {
    ensure();
    return g_global_path;
}

const strvec_t *settings_overlay_paths(void) { return &g_overlay_paths; }

const char *settings_project_dir(void) {
    ensure();
    return g_project_dir;
}

/* the json object at a dotted parent path inside `root`, created on demand */
static json_t *parent_obj(json_t *root, const char *parent, bool create) {
    strvec_t parts = str_split(parent, ".");
    json_t *cur = root;
    for (size_t i = 0; cur && i < parts.n; i++) {
        json_t *next = json_get(cur, parts.v[i]);
        if (!json_is_obj(next)) {
            if (!create) {
                cur = NULL;
                break;
            }
            next = json_obj();
            json_set(cur, parts.v[i], next);
        }
        cur = next;
    }
    strvec_free(&parts);
    return cur;
}

int settings_set_global_entry(const char *parent, const char *key, json_t *val) {
    ensure();
    pthread_mutex_lock(&g_mu);
    if (val) {
        json_t *o = parent_obj(g_global, parent, false), *cur = o ? json_get(o, key) : NULL;
        if (cur && json_equal(cur, val)) { /* no-op write: no rewrite */
            json_free(val);
            pthread_mutex_unlock(&g_mu);
            return 0;
        }
        json_set(parent_obj(g_global, parent, true), key, val);
    } else {
        json_t *o = parent_obj(g_global, parent, false);
        if (!o || !json_get(o, key)) {
            pthread_mutex_unlock(&g_mu);
            return 0;
        }
        json_del(o, key);
    }
    rebuild_global();
    int rc = save_global();
    pthread_mutex_unlock(&g_mu);
    return rc;
}

json_t *settings_project(void) {
    ensure();
    return g_project_resolved ? g_project_resolved : g_project;
}

char *settings_project_config_path(void) {
    ensure();
    if (g_project_dir) return path_join(g_project_dir, "config.yml");
    char *d = path_join(g_cwd ? g_cwd : ".", ".omc");
    char *p = path_join(d, "config.yml");
    free(d);
    return p;
}

/* omp #saveProjectNow: re-read the project config.yml, set this one entry, write it back */
int settings_set_project_entry(const char *parent, const char *key, json_t *val) {
    ensure();
    pthread_mutex_lock(&g_mu);
    char *path = settings_project_config_path();
    json_t *file = load_file(path);
    if (!file) file = json_obj();
    if (val) {
        json_set(parent_obj(file, parent, true), key, json_clone(val));
        json_set(parent_obj(g_project, parent, true), key, val);
    } else {
        json_t *o = parent_obj(file, parent, false);
        if (o) json_del(o, key);
        o = parent_obj(g_project, parent, false);
        if (o) json_del(o, key);
    }
    json_free(g_native_roles);
    g_native_roles = json_get(file, "modelRoles") ? json_clone(json_get(file, "modelRoles")) : NULL;
    char *dir = path_dirname(path);
    fs_mkdir_p(dir, 0755);
    if (!g_project_dir) g_project_dir = xstrdup(dir);
    free(dir);
    char *text = yaml_dump ? yaml_config_text(path, file) : json_dump(file, 2);
    int rc = text ? fs_write_atomic(path, text, strlen(text), 0644) : 0;
    free(text);
    free(path);
    json_free(file);
    rebuild();
    pthread_mutex_unlock(&g_mu);
    return rc;
}

/* omp Settings.getProvenance: the highest layer holding a non-null value at `path` */
const char *settings_provenance(const char *path) {
    ensure();
    pthread_mutex_lock(&g_mu);
    const char *r = "default";
    const json_t *layers[] = {g_runtime, g_env, g_overlay, g_project_resolved, g_global};
    static const char *const names[] = {"runtime", "env", "overlay", "project", "global"};
    for (size_t i = 0; i < ARRAY_LEN(layers); i++) {
        const json_t *v = layers[i] ? json_path(layers[i], path) : NULL;
        if (v && !json_is_null(v)) {
            r = names[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

json_t *settings_layer_get(const char *layer, const char *path) {
    ensure();
    pthread_mutex_lock(&g_mu);
    const json_t *l = str_eq(layer, "runtime")   ? g_runtime
                      : str_eq(layer, "env")     ? g_env
                      : str_eq(layer, "overlay") ? g_overlay
                      : str_eq(layer, "project") ? g_project_resolved
                      : str_eq(layer, "global")  ? g_global
                                                 : NULL;
    const json_t *v = l ? json_path(l, path) : NULL;
    json_t *r = v && !json_is_null(v) ? json_clone(v) : NULL;
    pthread_mutex_unlock(&g_mu);
    return r;
}

bool settings_configured(const char *path) { return strcmp(settings_provenance(path), "default") != 0; }

json_t *settings_operator_get(const char *path) {
    ensure();
    pthread_mutex_lock(&g_mu);
    json_t *view = json_clone(g_defaults);
    json_t *layers[] = {g_global, g_overlay, g_env, g_runtime};
    static const merge_mode_t modes[] = {MERGE_REPLACE, MERGE_LAYER, MERGE_REPLACE, MERGE_REPLACE};
    for (size_t i = 0; i < ARRAY_LEN(layers); i++)
        if (layers[i]) layer_merge(view, layers[i], "", modes[i], g_defaults);
    resolve_path_scoped(view, g_cwd);
    json_t *v = json_path(view, path);
    json_t *r = v ? json_clone(v) : NULL;
    json_free(view);
    pthread_mutex_unlock(&g_mu);
    return r;
}
