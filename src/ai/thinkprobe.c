/* thinkprobe.c - thinking-capability probes and their cache: ports packages/ai/src/thinking-probe.ts and
 * packages/catalog/src/thinking-capability.ts. omp keeps the verdicts in the `thinking_capability` table of models.db
 * (provider_id, api, endpoint, wire_model_id -> capability JSON); omc has no SQLite and keeps the same rows in
 * <agent dir>/thinking-capability.json ({"rows":[{provider_id, api, endpoint, wire_model_id, capability}]}, the capability
 * column the same JSON text omp stores), written atomically under a flock. */
#include "ai/thinkprobe.h"

#include "ai/compat_detect.h"
#include "core/embed.h"
#include "core/fs.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

#define PROBE_TIMEOUT_MS 45000
#define PROBE_OUTPUT_TOKENS 1024
/* off-switch probes only need to see whether reasoning starts, which it does before any answer */
#define DISABLE_PROBE_OUTPUT_TOKENS 128
#define DAY_MS (24LL * 60 * 60 * 1000)
/* retry window for partial results: long enough to stop per-turn reprobing, short enough to catch recovered tiers */
#define PARTIAL_RETRY_MS (30LL * 60 * 1000)

/* THINKING_EFFORTS */
static const char *const EFFORTS[] = {"minimal", "low", "medium", "high", "xhigh", "max"};
#define N_EFFORTS 6

static int effort_index(const char *s) {
    for (int i = 0; s && i < N_EFFORTS; i++)
        if (!strcmp(s, EFFORTS[i])) return i;
    return -1;
}

static ai_effort_t effort_of(int i) { return (ai_effort_t)(EFFORT_MINIMAL + i); }

static bool is_format(const char *s) {
    static const char *const formats[] = {"openai", "openrouter", "zai", "qwen", "qwen-chat-template", "chat-template",
                                          "responses", "anthropic-adaptive", "anthropic-budget", "google-level", "google-budget",
                                          "none"};
    for (size_t i = 0; s && i < ARRAY_LEN(formats); i++)
        if (!strcmp(s, formats[i])) return true;
    return false;
}

/* TOGGLE_FORMATS */
static bool toggle_format(const char *f) { return str_eq(f, "zai") || str_eq(f, "qwen") || str_eq(f, "qwen-chat-template"); }

bool tp_unverified(const json_t *raw) { return json_get_bool(json_get_obj(raw, "thinking"), "unverified", false); }
bool tp_dialect_unverified(const json_t *raw) { return json_get_bool(json_get_obj(raw, "thinking"), "dialectUnverified", false); }

/* DISABLE_MODES (OpenAIReasoningDisableMode) */
static bool is_disable_mode(const char *s) {
    static const char *const modes[] = {"omit", "lowest-effort", "none-effort", "openrouter-enabled-false", "cline-enabled-false",
                                        "venice-disable-thinking", "zai-thinking-disabled", "qwen-enable-thinking-false",
                                        "qwen-template-false", "chat-template-thinking-false"};
    for (size_t i = 0; s && i < ARRAY_LEN(modes); i++)
        if (!strcmp(s, modes[i])) return true;
    return false;
}

/* resolveReasoningDisableMode */
static const char *disable_mode_for(const char *fmt) {
    if (str_eq(fmt, "openrouter")) return "openrouter-enabled-false";
    if (str_eq(fmt, "zai") || str_eq(fmt, "kimi")) return "zai-thinking-disabled";
    if (str_eq(fmt, "qwen")) return "qwen-enable-thinking-false";
    if (str_eq(fmt, "qwen-chat-template")) return "qwen-template-false";
    if (str_eq(fmt, "chat-template")) return "chat-template-thinking-false";
    return "lowest-effort";
}

/* ---------- formatBatches ---------- */

typedef struct {
    const char *const *f;
    size_t n;
} batch_t;

static const char *const CHAT_FORMATS[] = {"openai", "openrouter", "zai", "qwen", "qwen-chat-template", "chat-template"};
static const char *const B_RESPONSES[] = {"responses"};
static const char *const B_ANTH1[] = {"anthropic-adaptive"};
static const char *const B_ANTH2[] = {"anthropic-budget"};
static const char *const B_GOOGLE1[] = {"google-level"};
static const char *const B_GOOGLE2[] = {"google-budget"};

/* chatBatches: a known ladder on an unverified host tries the catalog's own dialect first, then the rest. `first` and
 * `rest` are caller storage (1 and 5 slots). */
static size_t chat_batches(const json_t *raw, batch_t out[2], const char **first, const char **rest) {
    const char *resolved = str_eq(json_get_str(raw, "api"), "openai-completions") && !tp_unverified(raw)
                               ? json_get_str(json_get_obj(raw, "compat"), "thinkingFormat")
                               : NULL;
    first[0] = "openai";
    for (size_t i = 0; i < ARRAY_LEN(CHAT_FORMATS); i++)
        if (str_eq(resolved, CHAT_FORMATS[i])) first[0] = CHAT_FORMATS[i];
    size_t n = 0;
    for (size_t i = 0; i < ARRAY_LEN(CHAT_FORMATS); i++)
        if (strcmp(CHAT_FORMATS[i], first[0])) rest[n++] = CHAT_FORMATS[i];
    out[0].f = first;
    out[0].n = 1;
    out[1].f = rest;
    out[1].n = n;
    return 2;
}

typedef struct {
    batch_t b[2];
    const char *first[1], *rest[ARRAY_LEN(CHAT_FORMATS)];
    size_t n;
} batches_t;

static void format_batches(const json_t *raw, batches_t *bs) {
    const char *api = json_get_str(raw, "api");
#define B(i, a) (bs->b[i].f = a, bs->b[i].n = ARRAY_LEN(a))
    bs->n = 0;
    if (str_eq(api, "openai-completions") || (str_eq(api, "openrouter") && str_eq(getenv("PI_OPENROUTER_RESPONSES"), "0"))) {
        bs->n = chat_batches(raw, bs->b, bs->first, bs->rest);
    } else if (str_eq(api, "openrouter") || str_eq(api, "openai-responses") || str_eq(api, "azure-openai-responses")) {
        B(0, B_RESPONSES);
        bs->n = 1;
    } else if (str_eq(api, "anthropic-messages")) {
        B(0, B_ANTH1);
        B(1, B_ANTH2);
        bs->n = 2;
    } else if (str_eq(api, "google-generative-ai") || str_eq(api, "google-vertex")) {
        B(0, B_GOOGLE1);
        B(1, B_GOOGLE2);
        bs->n = 2;
    }
#undef B
}

/* ---------- capability shape (isCapability) ---------- */

static bool safe_nonneg_int(const json_t *v) {
    return json_is_num(v) && v->is_int && v->u.num.i >= 0 && v->u.num.i <= 9007199254740991LL;
}

/* isEvidence */
static bool evidence_valid(const json_t *a) {
    const json_t *acc = json_get(a, "accepted"), *obs = json_get(a, "observed");
    return json_is_obj(a) && json_is_bool(acc) && json_is_bool(obs) && (!obs->u.b || acc->u.b);
}

/* isTimestamped */
static bool timestamped(const json_t *v) {
    const json_t *p = json_get(v, "partial");
    return safe_nonneg_int(json_get(v, "checkedAt")) && (!p || json_is_bool(p));
}

static bool attempt_valid(const json_t *a) {
    if (!evidence_valid(a) || !is_format(json_get_str(a, "format"))) return false;
    const json_t *e = json_get(a, "effort");
    return !e || effort_index(json_sv(e)) >= 0;
}

/* isEnableCapability */
static bool enable_valid(const json_t *cap) {
    if (!json_is_obj(cap) || !timestamped(cap)) return false;
    const char *format = json_get_str(cap, "format");
    if (!is_format(format) || !json_is_bool(json_get(cap, "observed"))) return false;
    const json_t *efforts = json_get(cap, "efforts"), *e;
    if (!json_is_arr(efforts)) return false;
    int prev = -1;
    json_arr_foreach(efforts, i, e) {
        int k = effort_index(json_sv(e));
        if (k <= prev) return false; /* unknown, repeated or out of THINKING_EFFORTS order */
        prev = k;
    }
    if (str_eq(format, "none") ? json_len(efforts) != 0 : json_len(efforts) == 0) return false;
    const json_t *attempts = json_get(cap, "attempts"), *a;
    if (!json_is_arr(attempts)) return false;
    json_arr_foreach(attempts, j, a) if (!attempt_valid(a)) return false;
    return true;
}

/* isDisableCapability */
static bool disable_valid(const json_t *cap) {
    if (!json_is_obj(cap) || !timestamped(cap)) return false;
    const char *mode = json_get_str(cap, "mode");
    if (!str_eq(mode, "none") && !is_disable_mode(mode)) return false;
    const json_t *attempts = json_get(cap, "attempts"), *a;
    if (!json_is_arr(attempts)) return false;
    json_arr_foreach(attempts, j, a) if (!evidence_valid(a) || !is_disable_mode(json_get_str(a, "mode"))) return false;
    return true;
}

bool tp_capability_valid(const json_t *cap) {
    if (!json_is_obj(cap)) return false;
    const json_t *en = json_get(cap, "enable"), *dis = json_get(cap, "disable");
    if (!en && !dis) return false;
    return (!en || enable_valid(en)) && (!dis || disable_valid(dis));
}

/* isFresh: fresh within its window; a result that settled on no control is rechecked after a day */
static bool half_fresh(const json_t *half, bool settled_on_none) {
    int64_t age = now_ms() - json_get_int(half, "checkedAt", 0);
    int64_t max = json_get_bool(half, "partial", false) ? PARTIAL_RETRY_MS : settled_on_none ? DAY_MS : 30 * DAY_MS;
    return age >= 0 && age < max;
}

/* freshCapability over a stored text: rows saved before off-switch probing hold the enable controls alone; only the
 * fresh halves are kept. Owned or NULL. */
static json_t *fresh_capability(const char *text) {
    json_t *v = text ? json_parse_str(text) : NULL;
    if (enable_valid(v)) {
        json_t *w = json_obj();
        json_set(w, "enable", v);
        v = w;
    } else if (!tp_capability_valid(v)) {
        json_free(v);
        return NULL;
    }
    json_t *en = json_get(v, "enable"), *dis = json_get(v, "disable");
    if (en && !half_fresh(en, str_eq(json_get_str(en, "format"), "none"))) json_del(v, "enable");
    if (dis && !half_fresh(dis, str_eq(json_get_str(dis, "mode"), "none"))) json_del(v, "disable");
    if (!json_len(v)) {
        json_free(v);
        return NULL;
    }
    return v;
}

/* ---------- cache key ---------- */

/* new URL(baseUrl) with username, password, search and hash cleared, toString(), trailing slashes dropped */
char *tp_endpoint(const char *base_url) {
    if (!base_url) return NULL;
    const char *colon = strchr(base_url, ':');
    if (!colon || colon == base_url) return NULL;
    for (const char *p = base_url; p < colon; p++)
        if (!(((*p | 32) >= 'a' && (*p | 32) <= 'z') || (p > base_url && ((*p >= '0' && *p <= '9') || *p == '+' || *p == '-' || *p == '.'))))
            return NULL;
    for (const char *p = base_url; *p; p++)
        if ((unsigned char)*p <= ' ') return NULL;
    char *scheme_raw = xstrndup(base_url, (size_t)(colon - base_url)), *scheme = str_lower(scheme_raw);
    free(scheme_raw);
    bool special = str_eq(scheme, "http") || str_eq(scheme, "https") || str_eq(scheme, "ws") || str_eq(scheme, "wss") ||
                   str_eq(scheme, "ftp") || str_eq(scheme, "file");
    const char *rest = colon + 1;
    sb_t out = SB_INIT;
    sb_append(&out, scheme);
    sb_putc(&out, ':');
    const char *end = rest + strcspn(rest, "?#");
    if (str_starts(rest, "//") || special) {
        while (*rest == '/' || (special && *rest == '\\')) rest++;
        const char *auth_end = rest + strcspn(rest, "/\\?#");
        if (auth_end > end) auth_end = end;
        const char *host = rest;
        for (const char *p = rest; p < auth_end; p++)
            if (*p == '@') host = p + 1; /* userinfo dropped */
        if (host == auth_end && special && !str_eq(scheme, "file")) {
            free(scheme);
            sb_free(&out);
            return NULL; /* special URLs need a host */
        }
        const char *port = NULL;
        for (const char *p = auth_end; p > host; p--)
            if (p[-1] == ':') {
                port = p;
                break;
            } else if (p[-1] == ']') break;
        const char *host_end = port ? port - 1 : auth_end;
        sb_append(&out, "//");
        for (const char *p = host; p < host_end; p++) sb_putc(&out, special && *p >= 'A' && *p <= 'Z' ? (char)(*p + 32) : *p);
        if (port) {
            for (const char *p = port; p < auth_end; p++)
                if (*p < '0' || *p > '9') {
                    free(scheme);
                    sb_free(&out);
                    return NULL;
                }
            long n = port < auth_end ? strtol(port, NULL, 10) : -1;
            bool dflt = n < 0 || (str_eq(scheme, "http") && n == 80) || (str_eq(scheme, "https") && n == 443) ||
                        (str_eq(scheme, "ws") && n == 80) || (str_eq(scheme, "wss") && n == 443) || (str_eq(scheme, "ftp") && n == 21);
            if (n > 65535) {
                free(scheme);
                sb_free(&out);
                return NULL;
            }
            if (!dflt) sb_appendf(&out, ":%ld", n);
        }
        rest = auth_end;
        if (special && rest == end) sb_putc(&out, '/');
    }
    for (const char *p = rest; p < end; p++) sb_putc(&out, special && *p == '\\' ? '/' : *p);
    free(scheme);
    char *s = sb_detach(&out);
    size_t n = strlen(s);
    while (n && s[n - 1] == '/') s[--n] = 0;
    return s;
}

typedef struct {
    const char *provider, *api, *wire;
    char *endpoint;
} tp_key_t;

static bool key_of(const json_t *raw, tp_key_t *k) {
    k->provider = json_get_str(raw, "provider");
    k->api = json_get_str(raw, "api");
    k->wire = json_get_str(raw, "requestModelId");
    if (!k->wire) k->wire = json_get_str(raw, "id");
    k->endpoint = tp_endpoint(json_get_str(raw, "baseUrl"));
    if (!k->provider || !k->api || !k->wire || !k->endpoint) {
        free(k->endpoint);
        return false;
    }
    return true;
}

static bool row_matches(const json_t *row, const tp_key_t *k) {
    return str_eq(json_get_str(row, "provider_id"), k->provider) && str_eq(json_get_str(row, "api"), k->api) &&
           str_eq(json_get_str(row, "endpoint"), k->endpoint) && str_eq(json_get_str(row, "wire_model_id"), k->wire);
}

/* ---------- cache file ---------- */

static char *cache_path(void) { return omc_agent_path("thinking-capability.json"); }

static json_t *cache_load(const char *path) {
    char *s = fs_read_limit(path, 16u << 20, NULL, NULL);
    json_t *j = s ? json_parse_str(s) : NULL;
    free(s);
    if (!json_is_obj(j) || !json_is_arr(json_get(j, "rows"))) {
        json_free(j);
        j = json_obj();
        json_set(j, "rows", json_arr());
    }
    return j;
}

static json_t *read_locked(const char *path, const tp_key_t *k) {
    json_t *cap = NULL;
    if (!fs_is_file(path)) return NULL;
    json_t *j = cache_load(path), *row;
    json_arr_foreach(json_get_arr(j, "rows"), i, row) {
        if (!row_matches(row, k)) continue;
        cap = fresh_capability(json_get_str(row, "capability"));
        break;
    }
    json_free(j);
    return cap;
}

json_t *tp_read(const json_t *raw) {
    tp_key_t k;
    if (!key_of(raw, &k)) return NULL; /* an unresolved runtime endpoint cannot share learned metadata */
    char *path = cache_path();
    json_t *cap = read_locked(path, &k);
    free(path);
    free(k.endpoint);
    return cap;
}

/* mergeHalf: partial evidence never replaces a fresh complete half */
static json_t *merge_half(const json_t *stored, const json_t *incoming) {
    if (!incoming || (json_get_bool(incoming, "partial", false) && stored && !json_get_bool(stored, "partial", false)))
        return stored ? json_clone(stored) : NULL;
    return json_clone(incoming);
}

json_t *tp_write(const json_t *raw, const json_t *cap) {
    tp_key_t k;
    if (!tp_capability_valid(cap) || !key_of(raw, &k)) return cap ? json_clone(cap) : NULL;
    char *path = cache_path(), *lp = xasprintf("%s.lock", path), *dir = path_dirname(path);
    fs_mkdir_p(dir, 0700);
    int fd = open(lp, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) flock(fd, LOCK_EX); /* omp retries a compare-and-set; the lock makes read-merge-write atomic */
    json_t *stored = read_locked(path, &k);
    json_t *merged = json_obj();
    json_t *en = merge_half(json_get(stored, "enable"), json_get(cap, "enable"));
    json_t *dis = merge_half(json_get(stored, "disable"), json_get(cap, "disable"));
    if (en) json_set(merged, "enable", en);
    if (dis) json_set(merged, "disable", dis);
    if (!stored || !json_equal(stored, merged)) {
        json_t *j = cache_load(path), *rows = json_get_arr(j, "rows"), *row, *hit = NULL;
        json_arr_foreach(rows, i, row) if (!hit && row_matches(row, &k)) hit = row;
        if (!hit) {
            hit = json_obj();
            json_set_str(hit, "provider_id", k.provider);
            json_set_str(hit, "api", k.api);
            json_set_str(hit, "endpoint", k.endpoint);
            json_set_str(hit, "wire_model_id", k.wire);
            json_push(rows, hit);
        }
        json_set(hit, "capability", json_str_own(json_dump_js(merged))); /* JSON.stringify(capability) */
        char *text = json_dump(j, 0);
        if (fs_write_atomic(path, text, strlen(text), 0644) != 0) LOGW("thinking capability cache %s: %s", path, strerror(errno));
        free(text);
        json_free(j);
    }
    json_free(stored);
    if (fd >= 0) {
        flock(fd, LOCK_UN);
        close(fd);
    }
    free(lp);
    free(dir);
    free(path);
    free(k.endpoint);
    return merged;
}

/* ---------- applyThinkingCapability ---------- */

static json_t *identity_map(const json_t *efforts) {
    json_t *m = json_obj(), *e;
    json_arr_foreach(efforts, i, e) json_set_str(m, json_sv(e), json_sv(e));
    return m;
}

/* openAIOverrides (owned or NULL). `resolved` is the dialect a known ladder already resolved to; NULL for an unverified
 * ladder, whose learned controls replace everything. */
static json_t *openai_overrides(const json_t *en, bool ladder_known, const char *resolved) {
    const char *format = json_get_str(en, "format");
    json_t *c = json_obj();
    if (str_eq(format, "none")) {
        json_set_bool(c, "supportsReasoningParams", false);
        json_set_bool(c, "supportsReasoningEffort", false);
        json_set_bool(c, "omitReasoningEffort", true);
        json_set_str(c, "reasoningDisableMode", "omit");
        json_set_bool(c, "trustExplicitThinkingOnly", true);
        return c;
    }
    /* a known ladder keeps its own effort wire values; a learned one is sent verbatim */
    json_t *map = ladder_known ? NULL : identity_map(json_get_arr(en, "efforts"));
    if (str_eq(format, "responses")) {
        json_set_bool(c, "supportsReasoningParams", true);
        json_set_bool(c, "supportsReasoningEffort", true);
        json_set_bool(c, "omitReasoningEffort", false);
        if (map) json_set(c, "reasoningEffortMap", map);
        return c;
    }
    if (!str_eq(format, "openai") && !str_eq(format, "openrouter") && !toggle_format(format) && !str_eq(format, "chat-template")) {
        json_free(map);
        json_free(c);
        return NULL;
    }
    bool effort_accepted = false;
    const json_t *a;
    json_arr_foreach(json_get_arr(en, "attempts"), i, a) {
        if (str_eq(json_get_str(a, "format"), format) && json_get_bool(a, "accepted", false) && json_get_str(a, "effort"))
            effort_accepted = true;
    }
    bool toggle_only = toggle_format(format) && !effort_accepted;
    /* a probed plain `openai` format on an unknown ladder never learned an off switch: omit the fields instead of the
     * catalog's lowest-effort fallback. A known ladder confirmed in its resolved dialect keeps that dialect's off switch;
     * off-switch probing refines both. */
    const char *disable = !ladder_known ? (str_eq(format, "openai") ? "omit" : disable_mode_for(format))
                          : str_eq(format, resolved) ? NULL
                                                     : disable_mode_for(format);
    json_set_str(c, "thinkingFormat", format);
    if (disable) json_set_str(c, "reasoningDisableMode", disable);
    json_set_bool(c, "supportsReasoningParams", true);
    json_set_bool(c, "supportsReasoningEffort", !toggle_only);
    json_set_bool(c, "omitReasoningEffort", toggle_only);
    if (map) json_set(c, "reasoningEffortMap", map);
    if (str_eq(format, "qwen") || str_eq(format, "qwen-chat-template")) json_set_bool(c, "qwenTemplateReasoningEffort", effort_accepted);
    if (str_eq(format, "zai")) json_set_bool(c, "zaiReasoningEffortDialect", effort_accepted);
    return c;
}

/* enableOverrides (owned or NULL) */
static json_t *enable_overrides(const json_t *raw, const json_t *en, bool ladder_known) {
    const char *api = json_get_str(raw, "api"), *format = json_get_str(en, "format");
    if (str_eq(api, "openai-completions") || str_eq(api, "openrouter") || str_eq(api, "openai-responses") ||
        str_eq(api, "azure-openai-responses") || str_eq(api, "openai-codex-responses"))
        return openai_overrides(en, ladder_known, ladder_known ? json_get_str(json_get_obj(raw, "compat"), "thinkingFormat") : NULL);
    if (!str_eq(api, "anthropic-messages")) return NULL;
    json_t *over = NULL;
    if (str_eq(format, "anthropic-adaptive")) {
        over = json_obj();
        json_set_bool(over, "disableAdaptiveThinking", false);
        json_set_bool(over, "supportsOutputEffort", true);
    } else if (str_eq(format, "none")) {
        over = json_obj();
        json_set_str(over, "disabledThinking", "omit");
        json_set_bool(over, "supportsOutputEffort", false);
    }
    return over;
}

/* learnedThinking (owned or NULL) */
static json_t *learned_thinking(const json_t *en) {
    const char *format = json_get_str(en, "format");
    if (str_eq(format, "none")) return NULL;
    const char *mode = str_eq(format, "anthropic-adaptive")                                  ? "anthropic-adaptive"
                       : str_eq(format, "google-level")                                      ? "google-level"
                       : str_eq(format, "anthropic-budget") || str_eq(format, "google-budget") ? "budget"
                                                                                               : "effort";
    json_t *t = json_obj();
    json_set_str(t, "mode", mode);
    json_set(t, "efforts", json_clone(json_get(en, "efforts")));
    json_set(t, "effortMap", identity_map(json_get_arr(en, "efforts")));
    if (str_eq(format, "google-budget")) { /* GOOGLE_THINKING_BUDGETS */
        static const int64_t budgets[N_EFFORTS] = {1024, 4096, 8192, 16384, 24575, 32768};
        json_t *b = json_obj();
        for (int i = 0; i < N_EFFORTS; i++) json_set_int(b, EFFORTS[i], budgets[i]);
        json_set(t, "effortBudgets", b);
    }
    return t;
}

/* acceptedLadder: a known ladder narrowed to the tiers the host accepted; binary toggles send no effort, so keep it
 * whole. Owned. */
static json_t *accepted_ladder(const json_t *thinking, const json_t *en, const json_t *over) {
    json_t *t = json_clone(thinking);
    if (json_get_bool(over, "omitReasoningEffort", false)) return t;
    json_t *kept = json_arr(), *e, *x;
    json_arr_foreach(json_get_arr(thinking, "efforts"), i, e) {
        bool ok = false;
        json_arr_foreach(json_get_arr(en, "efforts"), j, x) ok |= str_eq(json_sv(x), json_sv(e));
        if (ok) json_push(kept, json_clone(e));
    }
    if (json_len(kept) && json_len(kept) != json_len(json_get_arr(thinking, "efforts"))) json_set(t, "efforts", kept);
    else json_free(kept);
    return t;
}

json_t *tp_apply_raw(const json_t *raw, const json_t *cap) {
    const json_t *current = json_get_obj(raw, "thinking");
    if (!current || (!tp_unverified(raw) && !tp_dialect_unverified(raw)) || !tp_capability_valid(cap)) return NULL;
    const json_t *en = json_get(cap, "enable"), *dis = json_get(cap, "disable");
    bool ladder_known = !tp_unverified(raw);
    const char *api = json_get_str(raw, "api");
    const char *dmode = str_eq(api, "openai-completions") ? json_get_str(dis, "mode") : NULL;
    bool off = dmode && !str_eq(dmode, "none");
    /* an unverified ladder only changes with learned enable controls */
    if (!en && (!ladder_known || !off)) return NULL;
    json_t *over = en ? enable_overrides(raw, en, ladder_known) : NULL;
    /* toModelSpec: the authored compat; derived thinking and reasoning are not authored input */
    json_t *o = json_clone(raw);
    json_t *compat = json_get_obj(o, "compatConfig") ? json_clone(json_get(o, "compatConfig")) : NULL;
    json_del(o, "compat");
    json_del(o, "compatConfig");
    if (over || off) {
        if (!compat) compat = json_obj();
        const char *k;
        json_t *v;
        json_obj_foreach(over, i, k, v) json_set(compat, k, json_clone(v)); /* Object.assign: shallow */
        if (off) json_set_str(compat, "reasoningDisableMode", dmode);
    }
    if (compat) json_set(o, "compat", compat);
    json_t *thinking;
    if (en && (!ladder_known || str_eq(json_get_str(en, "format"), "none"))) {
        thinking = learned_thinking(en);
        json_del(o, "thinking");
        json_set_bool(o, "reasoning", !str_eq(json_get_str(en, "format"), "none") || json_get_bool(en, "observed", false));
        if (thinking) json_set(o, "thinking", json_clone(thinking));
    } else {
        thinking = en ? accepted_ladder(current, en, over) : json_clone(current);
    }
    json_free(over);
    /* resolved limits, prices, kind and prompt cache stay as the row already has them */
    static const char *const keep[] = {"cost", "contextWindow", "maxTokens", "kind", "promptCache"};
    json_t *kept[ARRAY_LEN(keep)];
    for (size_t i = 0; i < ARRAY_LEN(keep); i++) kept[i] = json_get(raw, keep[i]) ? json_clone(json_get(raw, keep[i])) : NULL;
    compat_resolve_model(o);
    for (size_t i = 0; i < ARRAY_LEN(keep); i++)
        if (kept[i]) json_set(o, keep[i], kept[i]);
    /* learned controls are exact, not inputs for further rule-owned ladder expansion; a direction not yet learned can
     * still be probed while the host dialect stays unverified */
    if (thinking && tp_dialect_unverified(raw)) {
        json_del(thinking, "unverified");
        json_del(thinking, "dialectUnverified");
        json_set_bool(thinking, "dialectUnverified", true);
    }
    if (thinking) json_set(o, "thinking", thinking);
    else json_del(o, "thinking");
    return o;
}

json_t *tp_learned_row(const json_t *raw) {
    if (!tp_unverified(raw) && !tp_dialect_unverified(raw)) return NULL;
    json_t *cap = tp_read(raw);
    /* partial halves stay request-time only: projecting one would clear `unverified` on a long-lived row */
    if (json_get_bool(json_get(cap, "enable"), "partial", false)) json_del(cap, "enable");
    if (json_get_bool(json_get(cap, "disable"), "partial", false)) json_del(cap, "disable");
    json_t *o = cap && json_len(cap) ? tp_apply_raw(raw, cap) : NULL;
    json_free(cap);
    return o;
}

/* hypothesis(format) */
static json_t *hypothesis(const char *format) {
    json_t *c = json_obj();
    json_set_int(c, "checkedAt", now_ms());
    json_set_str(c, "format", format);
    json_t *e = json_arr();
    if (toggle_format(format)) json_push_str(e, "high");
    else
        for (int i = 0; i < N_EFFORTS; i++) json_push_str(e, EFFORTS[i]);
    json_set(c, "efforts", e);
    json_set_bool(c, "observed", false);
    json_set(c, "attempts", json_arr());
    return c;
}

/* clampThinkingLevelForModel */
static ai_effort_t clamp_for(const ai_model_t *m, ai_effort_t requested) {
    if (!m->reasoning || requested == EFFORT_OFF) return EFFORT_OFF;
    const json_t *levels = json_get_arr(m->thinking, "efforts"), *e;
    int req = (int)requested - EFFORT_MINIMAL;
    json_arr_foreach(levels, i, e) if (effort_index(json_sv(e)) == req) return requested;
    const json_t *map = json_get_obj(m->thinking, "effortMap");
    const char *alias = json_get_str(map, EFFORTS[req]);
    int ai = effort_index(alias);
    if (ai >= 0) {
        bool listed = false;
        json_arr_foreach(levels, j, e) if (effort_index(json_sv(e)) == ai) listed = true;
        const char *self = json_get_str(map, alias);
        if (listed && (!self || !strcmp(self, alias))) return effort_of(ai);
    }
    int clamped = -1, first = -1;
    json_arr_foreach(levels, k, e) {
        int x = effort_index(json_sv(e));
        if (first < 0) first = x;
        if (x > req) break;
        clamped = x;
    }
    if (clamped < 0) clamped = first;
    return clamped < 0 ? EFFORT_OFF : effort_of(clamped);
}

/* ---------- probes ---------- */

typedef struct {
    const char *format;  /* enable probes: the dialect ("none" for the plain control) */
    const char *mode;    /* disable probes: the off encoding */
    int effort;          /* the ladder tier under test (EFFORTS index), -1 for toggles and the plain control */
    int sent;            /* the requested level (EFFORTS index), -1 for none */
    bool disable;        /* an off request */
    ai_model_t *model;
    ai_stream_opts_t o;
    volatile sig_atomic_t cancel;
    int payloads;
    int verdict; /* -1 inconclusive, 0 rejected, 1 accepted, 2 server error (500/501) */
    bool observed, done;
    pthread_mutex_t *mu;
    pthread_cond_t *cv;
} attempt_t;

typedef struct flight {
    char *key;
    bool disable;      /* the off-switch probe (learnDisable) */
    json_t *raw;       /* the row (owned) */
    ai_model_t *model; /* over raw */
    char *api_key;
    json_t *headers, *max_in_flight;
    ai_effort_t requested;
    volatile sig_atomic_t cancel; /* every waiter left */
    int refs, waiters;
    bool done;
    json_t *cap; /* the capability this turn dispatches with, NULL when aborted */
    pthread_cond_t cv;
    struct flight *next;
} flight_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static flight_t *g_flights;

static void on_probe_payload(void *ud, const json_t *payload) {
    attempt_t *a = ud;
    (void)payload;
    /* validation retries would turn a rejected tier into a false positive: a second dispatch aborts the probe */
    if (++a->payloads > 1) a->cancel = 1;
}

/* probeRequest: one small real request */
static void *attempt_main(void *arg) {
    attempt_t *a = arg;
    size_t plen = 0;
    const char *prompt = embed_get("prompts/ai/prompts/thinking-probe.md", &plen);
    json_t *msgs = json_arr(), *u = json_obj();
    json_set_str(u, "role", "user");
    json_set(u, "content", json_strn(prompt ? prompt : "", prompt ? plen : 0));
    json_set_int(u, "timestamp", now_ms());
    json_push(msgs, u);
    ai_context_t ctx = {.messages = msgs};
    json_t *r = ai_stream_dispatch(a->model, &ctx, &a->o, NULL, NULL);
    int64_t status = json_get_int(r, "errorStatus", 0);
    const char *stop = json_get_str(r, "stopReason");
    if (status == 400 || status == 422) {
        a->verdict = 0;
    } else if (status == 500 || status == 501) {
        /* a failure on the request itself; an overloaded or unreachable upstream (502-504, 529) is plain inconclusive */
        a->verdict = 2;
    } else if (str_eq(stop, "error") || str_eq(stop, "aborted")) {
        a->verdict = -1;
    } else {
        a->verdict = 1;
        a->observed = json_get_int(json_get_obj(r, "usage"), "reasoningTokens", 0) > 0;
        const json_t *b;
        json_arr_foreach(json_get_arr(r, "content"), i, b) {
            if (!str_eq(json_get_str(b, "type"), "thinking")) continue;
            const char *th = json_get_str(b, "thinking"), *sig = json_get_str(b, "thinkingSignature");
            if ((th && *th) || (sig && *sig)) a->observed = true;
        }
    }
    json_free(r);
    json_free(msgs);
    pthread_mutex_lock(a->mu);
    a->done = true;
    pthread_cond_broadcast(a->cv);
    pthread_mutex_unlock(a->mu);
    return NULL;
}

static ai_model_t *variant_of(const flight_t *f, json_t *raw, bool rebuilt) {
    return raw ? catalog_model_variant(f->model, raw, rebuilt) : catalog_model_variant(f->model, json_clone(f->raw), false);
}

/* the candidate model of one enable attempt: the format's hypothesis applied, or the plain control, which carries no
 * thinking fields at all whatever the model's ladder */
static ai_model_t *candidate(const flight_t *f, const char *format) {
    if (str_eq(format, "none")) {
        json_t *raw = json_clone(f->raw);
        json_del(raw, "thinking");
        json_set_bool(raw, "reasoning", false);
        return catalog_model_variant(f->model, raw, false);
    }
    json_t *cap = json_obj();
    json_set(cap, "enable", hypothesis(format));
    json_t *raw = tp_apply_raw(f->raw, cap);
    json_free(cap);
    return variant_of(f, raw, raw != NULL);
}

static void attempt_opts(const flight_t *f, attempt_t *a) {
    ai_stream_opts_init(&a->o);
    a->o.api_key = f->api_key;
    a->o.headers = f->headers;
    a->o.max_in_flight = f->max_in_flight;
    a->o.reasoning = a->sent >= 0 ? effort_of(a->sent) : EFFORT_OFF;
    a->o.disable_reasoning = a->disable;
    a->o.max_tokens = a->disable ? DISABLE_PROBE_OUTPUT_TOKENS : PROBE_OUTPUT_TOKENS;
    a->o.max_http_attempts = 1;
    a->o.single_http_attempt = true;
    a->o.max_retry_delay_ms = -1; /* maxRetryDelayMs: 0 -> no wait is ever taken */
    a->o.first_event_timeout_ms = PROBE_TIMEOUT_MS;
    a->o.idle_timeout_ms = PROBE_TIMEOUT_MS;
    a->o.cache_retention = "none";
    a->o.stateful_responses = -1;
    a->o.prefer_websockets = -1;
    a->o.accept_empty_response = true;
    a->o.cancel = &a->cancel;
    a->o.on_payload = on_probe_payload;
    a->o.payload_ud = a;
}

/* run attempts in parallel; false when the flight was aborted */
static bool run_batch(flight_t *f, attempt_t *at, size_t n) {
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
    pthread_t *th = xcalloc(n, sizeof *th);
    bool *started = xcalloc(n, sizeof *started);
    for (size_t i = 0; i < n; i++) {
        at[i].mu = &mu;
        at[i].cv = &cv;
        at[i].verdict = -1;
        if (!at[i].model) { /* nothing to send: inconclusive */
            at[i].done = true;
            continue;
        }
        attempt_opts(f, &at[i]);
        started[i] = pthread_create(&th[i], NULL, attempt_main, &at[i]) == 0;
        if (!started[i]) attempt_main(&at[i]);
    }
    int64_t deadline = mono_ms() + PROBE_TIMEOUT_MS;
    pthread_mutex_lock(&mu);
    for (;;) {
        size_t done = 0;
        for (size_t i = 0; i < n; i++) done += at[i].done;
        if (done == n) break;
        bool stop = f->cancel || mono_ms() >= deadline;
        for (size_t i = 0; stop && i < n; i++) at[i].cancel = 1; /* AbortSignal.timeout / the flight's controller */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) ts.tv_sec++, ts.tv_nsec -= 1000000000L;
        pthread_cond_timedwait(&cv, &mu, &ts);
    }
    pthread_mutex_unlock(&mu);
    for (size_t i = 0; i < n; i++)
        if (started[i]) pthread_join(th[i], NULL);
    free(th);
    free(started);
    return !f->cancel;
}

static json_t *attempt_row(const char *format, int effort, bool accepted, bool observed) {
    json_t *o = json_obj();
    json_set_str(o, "format", format);
    if (effort >= 0) json_set_str(o, "effort", EFFORTS[effort]);
    json_set_bool(o, "accepted", accepted);
    json_set_bool(o, "observed", observed);
    return o;
}

/* capabilityFor: the format's accepted efforts (a toggle format records "high") */
static json_t *capability_for(const char *fmt, const json_t *attempts) {
    bool accepted[N_EFFORTS] = {0}, observed = false;
    const json_t *a;
    json_arr_foreach(attempts, x, a) {
        if (!str_eq(json_get_str(a, "format"), fmt) || !json_get_bool(a, "accepted", false)) continue;
        if (json_get_bool(a, "observed", false)) observed = true;
        int e = effort_index(json_get_str(a, "effort"));
        if (e >= 0) accepted[e] = true;
    }
    json_t *cap = json_obj();
    json_set_int(cap, "checkedAt", now_ms());
    json_set_str(cap, "format", fmt);
    json_t *ef = json_arr();
    if (toggle_format(fmt)) json_push_str(ef, "high");
    else
        for (int e = 0; e < N_EFFORTS; e++)
            if (accepted[e]) json_push_str(ef, EFFORTS[e]);
    json_set(cap, "efforts", ef);
    json_set_bool(cap, "observed", observed);
    json_set(cap, "attempts", json_clone(attempts));
    return cap;
}

static json_t *none_capability(bool observed, const json_t *attempts) {
    json_t *cap = json_obj();
    json_set_int(cap, "checkedAt", now_ms());
    json_set_str(cap, "format", "none");
    json_set(cap, "efforts", json_arr());
    json_set_bool(cap, "observed", observed);
    json_set(cap, "attempts", json_clone(attempts));
    return cap;
}

/* the conclusive rows a format has (inconclusive attempts are not rows) */
static size_t rows_of(const json_t *attempts, const char *fmt, bool *any_accepted, bool rejected[N_EFFORTS]) {
    size_t n = 0;
    const json_t *a;
    if (any_accepted) *any_accepted = false;
    if (rejected) memset(rejected, 0, N_EFFORTS * sizeof *rejected);
    json_arr_foreach(attempts, x, a) {
        if (!str_eq(json_get_str(a, "format"), fmt)) continue;
        n++;
        bool ok = json_get_bool(a, "accepted", false);
        if (ok && any_accepted) *any_accepted = true;
        int e = effort_index(json_get_str(a, "effort"));
        if (!ok && e >= 0 && rejected) rejected[e] = true;
    }
    return n;
}

static bool ladder_complete(const json_t *attempts, const char *fmt, size_t effort_count) {
    return rows_of(attempts, fmt, NULL, NULL) == (toggle_format(fmt) ? 1u : effort_count);
}

/* probe(): the enable capability this turn dispatches with (NULL when aborted); *persist (owned or NULL) when some
 * format was accepted (`partial` when its own ladder or a preferred format ahead of it did not finish) or the probe
 * settled on plain requests. A quota, auth, transport or timeout failure is not a rejection, and it belongs only to the
 * format that failed. */
static json_t *probe(flight_t *f, json_t **persist) {
    *persist = NULL;
    batches_t bs;
    format_batches(f->raw, &bs);
    /* a known ladder is lineage truth; only an unverified one tries every tier */
    int ladder[N_EFFORTS], nl = 0;
    const json_t *known = tp_unverified(f->raw) ? NULL : json_get_arr(f->model->thinking, "efforts"), *e;
    json_arr_foreach(known, i, e) if (effort_index(json_sv(e)) >= 0 && nl < N_EFFORTS) ladder[nl++] = effort_index(json_sv(e));
    if (!nl)
        for (int i = 0; i < N_EFFORTS; i++) ladder[nl++] = i;
    int req = f->requested == EFFORT_OFF ? 3 : (int)f->requested - EFFORT_MINIMAL;
    bool req_in = false, high_in = false;
    for (int i = 0; i < nl; i++) req_in |= ladder[i] == req, high_in |= ladder[i] == 3;
    int order[N_EFFORTS], no = 0;
    if (req_in) order[no++] = req;
    for (int i = 0; i < nl; i++)
        if (!req_in || ladder[i] != req) order[no++] = ladder[i];
    /* a toggle sends no tier, but the request must still name one the model serves */
    int toggle_effort = high_in ? 3 : order[0];
    json_t *attempts = json_arr();
    int baseline = -2; /* the plain control's verdict (-2: never concluded) */
    bool baseline_observed = false;
    for (size_t bi = 0; bi < bs.n; bi++) {
        const batch_t *b = &bs.b[bi];
        size_t n = 0;
        for (size_t k = 0; k < b->n; k++) n += toggle_format(b->f[k]) ? 1 : (size_t)no;
        if (bi == 0) n++;
        attempt_t *at = xcalloc(n, sizeof *at);
        size_t j = 0;
        for (size_t k = 0; k < b->n; k++) {
            const char *fmt = b->f[k];
            ai_model_t *shared = candidate(f, fmt);
            if (toggle_format(fmt)) {
                at[j] = (attempt_t){.format = fmt, .effort = -1, .sent = toggle_effort, .model = shared};
                j++;
                continue;
            }
            for (int x = 0; x < no; x++) {
                at[j] = (attempt_t){.format = fmt, .effort = order[x], .sent = order[x]};
                at[j++].model = x == 0 ? shared : shared ? catalog_model_variant(shared, json_clone(shared->raw), false) : NULL;
            }
        }
        if (bi == 0) at[j++] = (attempt_t){.format = "none", .effort = -1, .sent = -1, .model = candidate(f, "none")};
        bool ok = run_batch(f, at, n);
        for (size_t i = 0; i < n; i++) catalog_model_free(at[i].model);
        if (!ok) {
            free(at);
            json_free(attempts);
            return NULL;
        }
        if (bi == 0 && (at[n - 1].verdict == 0 || at[n - 1].verdict == 1)) {
            baseline = at[n - 1].verdict, baseline_observed = at[n - 1].observed;
            json_push(attempts, attempt_row("none", -1, baseline == 1, baseline == 1 && baseline_observed));
        }
        json_t *server_errors = json_arr();
        for (size_t i = 0; i < n; i++) {
            if (str_eq(at[i].format, "none") || at[i].verdict < 0) continue;
            if (at[i].verdict == 2) {
                json_push(server_errors, attempt_row(at[i].format, at[i].effort, false, false));
                continue;
            }
            json_push(attempts, attempt_row(at[i].format, at[i].effort, at[i].verdict == 1, at[i].verdict == 1 && at[i].observed));
        }
        free(at);
        /* with the plain control served, a format the host only ever answered with 500/501 fails on its own fields (a
         * relay forwarding unknown fields as SDK kwargs crashes instead of answering 400); a 500/501 beside an accepted
         * tier of the same format stays inconclusive */
        if (baseline == 1) {
            const json_t *se;
            json_arr_foreach(server_errors, i, se) {
                bool any = false;
                rows_of(attempts, json_get_str(se, "format"), &any, NULL);
                if (!any) json_push(attempts, json_clone(se));
            }
        }
        json_free(server_errors);
        /* a winning format whose own ladder or a preferred format ahead of it did not finish is still proven for its
         * accepted tiers; it is cached as partial so later turns retry the inconclusive tiers after a short window */
        bool prior_complete = true;
        for (size_t k = 0; k < b->n; k++) {
            const char *fmt = b->f[k];
            bool any = false;
            rows_of(attempts, fmt, &any, NULL);
            bool complete = ladder_complete(attempts, fmt, (size_t)no);
            if (any) {
                json_t *cap = capability_for(fmt, attempts);
                if (!prior_complete || !complete) json_set_bool(cap, "partial", true);
                *persist = json_clone(cap);
                json_free(attempts);
                return cap;
            }
            if (!complete) prior_complete = false;
        }
        /* no format in this batch was accepted yet: a format that did not finish stops before later batches and
         * dispatches its first unrejected hypothesis, never an effort those probes refused (omp 537c08fe41) */
        for (size_t k = 0; k < b->n; k++) {
            const char *fmt = b->f[k];
            if (ladder_complete(attempts, fmt, (size_t)no)) continue;
            bool rejected[N_EFFORTS], any_rejected = false;
            rows_of(attempts, fmt, NULL, rejected);
            for (int x = 0; x < N_EFFORTS; x++) any_rejected |= rejected[x];
            json_t *cap;
            if (toggle_format(fmt) || !any_rejected) {
                cap = hypothesis(fmt);
                json_set(cap, "attempts", json_clone(attempts));
            } else {
                cap = json_obj();
                json_set_int(cap, "checkedAt", now_ms());
                json_set_str(cap, "format", fmt);
                json_t *ef = json_arr();
                for (int x = 0; x < N_EFFORTS; x++)
                    if (!rejected[x]) json_push_str(ef, EFFORTS[x]);
                json_set(cap, "efforts", ef);
                json_set_bool(cap, "observed", false);
                json_set(cap, "attempts", json_clone(attempts));
            }
            json_free(attempts);
            return cap;
        }
    }
    json_t *cap;
    if (baseline == 1) {
        cap = none_capability(baseline_observed, attempts);
        *persist = json_clone(cap);
    } else if (baseline == -2) {
        /* every dialect finished as a rejection; a plain check that never completed is not a refusal: plain, unsaved */
        cap = none_capability(false, attempts);
    } else {
        cap = hypothesis(bs.n ? bs.b[0].f[0] : "openai");
        json_set(cap, "attempts", json_clone(attempts));
    }
    json_free(attempts);
    return cap;
}

/* probeDisable: every off encoding at once, the resolved one first; the first in preference order accepted with no
 * reasoning observed wins, else "none". An unfinished request ahead of the winner (or anywhere, without one) makes the
 * result partial; NULL when nothing finished (or the flight was aborted). */
static json_t *probe_disable(flight_t *f, const json_t *base_raw) {
    static const char *const CANDIDATES[] = {"none-effort", "chat-template-thinking-false", "qwen-enable-thinking-false",
                                             "openrouter-enabled-false"};
    const char *modes[1 + ARRAY_LEN(CANDIDATES)];
    size_t nm = 0;
    const char *resolved = str_eq(json_get_str(base_raw, "api"), "openai-completions")
                               ? json_get_str(json_get_obj(base_raw, "compat"), "reasoningDisableMode")
                               : NULL;
    if (resolved) modes[nm++] = resolved;
    for (size_t i = 0; i < ARRAY_LEN(CANDIDATES); i++)
        if (!str_eq(resolved, CANDIDATES[i])) modes[nm++] = CANDIDATES[i];
    attempt_t *at = xcalloc(nm, sizeof *at);
    for (size_t i = 0; i < nm; i++) {
        json_t *cap = json_obj(), *d = json_obj();
        json_set_int(d, "checkedAt", now_ms());
        json_set_str(d, "mode", modes[i]);
        json_set(d, "attempts", json_arr());
        json_set(cap, "disable", d);
        json_t *raw = tp_apply_raw(base_raw, cap);
        json_free(cap);
        at[i] = (attempt_t){.mode = modes[i], .effort = -1, .sent = -1, .disable = true};
        at[i].model = catalog_model_variant(f->model, raw ? raw : json_clone(base_raw), raw != NULL);
    }
    bool ok = run_batch(f, at, nm);
    json_t *out = NULL;
    if (ok) {
        json_t *attempts = json_arr();
        const char *winner = NULL;
        bool inconclusive_ahead = false, inconclusive = false;
        for (size_t i = 0; i < nm; i++) {
            if (at[i].verdict < 0 || at[i].verdict == 2) {
                inconclusive = true;
                if (!winner) inconclusive_ahead = true;
                continue;
            }
            json_t *a = json_obj();
            json_set_str(a, "mode", at[i].mode);
            json_set_bool(a, "accepted", at[i].verdict == 1);
            json_set_bool(a, "observed", at[i].verdict == 1 && at[i].observed);
            json_push(attempts, a);
            if (!winner && at[i].verdict == 1 && !at[i].observed) winner = at[i].mode;
        }
        if (json_len(attempts)) {
            out = json_obj();
            json_set_int(out, "checkedAt", now_ms());
            json_set_str(out, "mode", winner ? winner : "none");
            json_set(out, "attempts", attempts);
            if (winner ? inconclusive_ahead : inconclusive) json_set_bool(out, "partial", true);
        } else {
            json_free(attempts);
        }
    }
    for (size_t i = 0; i < nm; i++) catalog_model_free(at[i].model);
    free(at);
    return out;
}

static void flight_release(flight_t *f) { /* g_mu held */
    if (--f->refs > 0) return;
    pthread_cond_destroy(&f->cv);
    catalog_model_free(f->model);
    json_free(f->cap);
    json_free(f->headers);
    json_free(f->max_in_flight);
    free(f->api_key);
    free(f->key);
    free(f);
}

/* learnEnable's shared probe: the capability in effect afterwards, the dispatch format in its `enable` */
static json_t *flight_enable(flight_t *f) {
    json_t *cached = tp_read(f->raw);
    json_t *persist = NULL;
    json_t *dispatch = probe(f, &persist);
    json_t *out = NULL;
    if (dispatch && !persist) {
        out = cached ? json_clone(cached) : json_obj();
        json_set(out, "enable", dispatch);
        dispatch = NULL;
    } else if (dispatch && !f->cancel) {
        json_t *wrap = json_obj();
        json_set(wrap, "enable", json_clone(persist));
        json_t *saved = tp_write(f->raw, wrap);
        json_free(wrap);
        const json_t *en = json_get(saved, "enable");
        if (!en) en = persist;
        char *ef = json_dump(json_get(en, "efforts"), 0);
        LOGD("Learned thinking capability: provider=%s model=%s format=%s efforts=%s observed=%s partial=%s", f->model->provider,
             f->model->id, json_get_str(en, "format"), ef, json_get_bool(en, "observed", false) ? "true" : "false",
             json_get_bool(en, "partial", false) ? "true" : "false");
        free(ef);
        /* a complete half saved by another process outranks this run's partial evidence */
        out = saved;
        if (json_equal(json_get(saved, "enable"), persist)) json_set(out, "enable", json_clone(dispatch));
    }
    json_free(dispatch);
    json_free(persist);
    json_free(cached);
    return out;
}

/* learnDisable's shared probe: probed from the learned dialect, so its own off switch is the first candidate */
static json_t *flight_disable(flight_t *f) {
    json_t *cached = tp_read(f->raw);
    json_t *base = NULL;
    if (json_get(cached, "enable")) {
        json_t *en = json_obj();
        json_set(en, "enable", json_clone(json_get(cached, "enable")));
        base = tp_apply_raw(f->raw, en);
        json_free(en);
    }
    json_t *dis = probe_disable(f, base ? base : f->raw);
    json_free(base);
    json_t *out;
    if (!dis || f->cancel) {
        out = cached ? cached : json_obj();
        cached = NULL;
    } else {
        json_t *wrap = json_obj();
        json_set(wrap, "disable", json_clone(dis));
        out = tp_write(f->raw, wrap);
        json_free(wrap);
        LOGD("Learned thinking off switch: provider=%s model=%s mode=%s partial=%s", f->model->provider, f->model->id,
             json_get_str(json_get(out, "disable"), "mode"), json_get_bool(json_get(out, "disable"), "partial", false) ? "true" : "false");
    }
    json_free(dis);
    json_free(cached);
    return out;
}

static void *flight_main(void *arg) {
    flight_t *f = arg;
    json_t *cap = f->disable ? flight_disable(f) : flight_enable(f);
    if (f->cancel) {
        json_free(cap);
        cap = NULL;
    }
    pthread_mutex_lock(&g_mu);
    for (flight_t **p = &g_flights; *p; p = &(*p)->next)
        if (*p == f) {
            *p = f->next;
            break;
        }
    f->cap = cap;
    f->done = true;
    pthread_cond_broadcast(&f->cv);
    flight_release(f);
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

/* shareProbe: one probe per direction and key across concurrent turns, cancelled only when every waiter has gone. The
 * capability (owned) or NULL; *aborted when the caller cancelled first. */
static json_t *share_probe(const ai_model_t *m, const ai_stream_opts_t *o, bool disable, bool *aborted) {
    *aborted = false;
    const char *wire = json_get_str(m->raw, "requestModelId");
    char *key = xasprintf("%s\x1f%s\x1f%s\x1f%s\x1f%s", disable ? "disable" : "enable", m->provider, m->api,
                          m->base_url ? m->base_url : "", wire ? wire : m->id);
    pthread_mutex_lock(&g_mu);
    flight_t *f = g_flights;
    while (f && strcmp(f->key, key)) f = f->next;
    if (!f) {
        f = xcalloc(1, sizeof *f);
        f->key = key;
        key = NULL;
        f->disable = disable;
        f->raw = json_clone(m->raw);
        f->model = catalog_model_variant(m, f->raw, false);
        f->api_key = o->api_key ? xstrdup(o->api_key) : NULL;
        f->headers = o->headers ? json_clone(o->headers) : NULL;
        f->max_in_flight = o->max_in_flight ? json_clone(o->max_in_flight) : NULL;
        f->requested = o->reasoning;
        pthread_cond_init(&f->cv, NULL);
        f->refs = 1; /* the worker */
        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, flight_main, f) != 0) {
            pthread_attr_destroy(&attr);
            f->refs = 0;
            flight_release(f);
            pthread_mutex_unlock(&g_mu);
            free(key);
            return NULL;
        }
        pthread_attr_destroy(&attr);
        f->next = g_flights;
        g_flights = f;
    }
    free(key);
    f->refs++;
    f->waiters++;
    while (!f->done) {
        if (o->cancel && *o->cancel) { /* untilAborted: this caller leaves; the last one aborts the probes */
            *aborted = true;
            break;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) ts.tv_sec++, ts.tv_nsec -= 1000000000L;
        pthread_cond_timedwait(&f->cv, &g_mu, &ts);
    }
    json_t *cap = !*aborted && f->cap ? json_clone(f->cap) : NULL;
    if (--f->waiters == 0 && !f->done) f->cancel = 1;
    flight_release(f);
    pthread_mutex_unlock(&g_mu);
    return cap;
}

/* learnEnable / learnDisable: the cached half when fresh, else the shared probe */
static json_t *learn(const ai_model_t *m, const ai_stream_opts_t *o, bool disable, bool *aborted) {
    *aborted = false;
    json_t *cached = tp_read(m->raw);
    if (json_get(cached, disable ? "disable" : "enable")) return cached;
    json_free(cached);
    return share_probe(m, o, disable, aborted);
}

/* dispatchLearned */
static json_t *dispatch_learned(const ai_model_t *m, const ai_context_t *ctx, const ai_stream_opts_t *o, ai_event_cb cb, void *ud,
                                bool disable) {
    bool aborted;
    json_t *cap = learn(m, o, disable, &aborted);
    if (aborted || (o->cancel && *o->cancel)) {
        json_free(cap);
        json_t *msg = ai_error_message(m, "aborted", "Request was aborted");
        if (cb) {
            ai_event_t ev = {.type = AI_EV_ERROR, .content_index = -1, .partial = msg, .reason = "aborted"};
            cb(ud, &ev);
        }
        return msg;
    }
    json_t *raw = cap && json_len(cap) ? tp_apply_raw(m->raw, cap) : NULL;
    json_free(cap);
    ai_model_t *learned = raw ? catalog_model_variant(m, raw, true) : NULL;
    const ai_model_t *run = learned ? learned : m;
    ai_stream_opts_t lo = *o;
    if (!o->disable_reasoning) lo.reasoning = clamp_for(run, o->reasoning);
    json_t *r = ai_stream_dispatch(run, ctx, &lo, cb, ud);
    catalog_model_free(learned);
    return r;
}

json_t *tp_stream(const ai_model_t *m, const ai_context_t *ctx, const ai_stream_opts_t *o, ai_event_cb cb, void *ud) {
    if (!m->thinking) return ai_stream_dispatch(m, ctx, o, cb, ud);
    if (o->disable_reasoning || o->force_reasoning_off) {
        /* off switches are chat-completions encodings */
        if (!tp_dialect_unverified(m->raw) || !m->reasoning || !str_eq(m->api, "openai-completions"))
            return ai_stream_dispatch(m, ctx, o, cb, ud);
        /* forceReasoningOff (external scratchpads) never probes: it applies only what earlier requests learned */
        if (o->force_reasoning_off || !o->disable_reasoning) {
            json_t *cached = tp_read(m->raw);
            json_t *raw = cached ? tp_apply_raw(m->raw, cached) : NULL;
            json_free(cached);
            ai_model_t *learned = raw ? catalog_model_variant(m, raw, true) : NULL;
            json_t *r = ai_stream_dispatch(learned ? learned : m, ctx, o, cb, ud);
            catalog_model_free(learned);
            return r;
        }
        return dispatch_learned(m, ctx, o, cb, ud, true);
    }
    batches_t bs;
    format_batches(m->raw, &bs);
    if (o->reasoning == EFFORT_OFF || (!tp_unverified(m->raw) && !tp_dialect_unverified(m->raw)) || !bs.n)
        return ai_stream_dispatch(m, ctx, o, cb, ud);
    /* a format this run accepted, else the first one it did not reject: never repeat a dialect already refused */
    return dispatch_learned(m, ctx, o, cb, ud, false);
}
