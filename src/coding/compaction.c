/* compaction.c - context maintenance (see compaction.h). */
#include "ai/anthropic_threads.h"
#include "coding/compaction.h"
#include "session/shakedelta.h"

#include "ai/dialect.h"
#include "ai/markup_defuse.h"
#include "ai/provider_anthropic.h"
#include "coding/advisor.h"
#include "coding/branchsum.h"
#include "coding/dcr.h"
#include "coding/persistent.h"
#include "coding/turn_recovery.h"
#include "config/compaction_point.h"
#include "ai/ai_images.h"
#include "config/settings.h"
#include "core/fs.h"
#include "prompt/template.h"
#include "tools/artifacts.h"
#include "tools/readsel.h"

#include <ctype.h>
#include <math.h>

#define DEFAULT_RESERVE_TOKENS 16384
#define MAX_SUMMARY_TOKENS 16384
#define RECOVERY_BAND 0.8
#define DEFAULT_SUMMARY_INPUT_WINDOW 200000
#define MIN_SUMMARY_INPUT_TOKENS 16384
#define PLACEHOLDER_TOKEN_ESTIMATE 16
#define SUPERSEDE_SUFFIX_TOKEN_LIMIT 8000
#define PRUNE_IDLE_FLUSH_MS (90LL * 60000)

/* registry.ts DEFAULT_COMPACTION_METHOD_ORDER: the methods that read the warm prompt cache in the background first
 * (server-native, then handoff), then local ones, the portable summary last. omc runs remote, handoff, shake and soft;
 * snapcompact and smolscan are not implemented and spotlight needs the omp-hosted service (never available, as for an
 * omp session without Stencil access), so the ladders pass over those three. */
static const char *const DEFAULT_METHODS[] = {"remote", "handoff", "snapcompact", "spotlight", "shake", "smolscan", "soft"};
/* app_t.failed_spec_methods */
enum { CMP_FAILED_REMOTE = 1, CMP_FAILED_HANDOFF = 2 };
/* set while a bridge speculation is prepared: the history before the pending tool call is what it summarizes */
static __thread bool tl_bridge;
/* a claimed bridge speculation the next cmp_auto pass commits (owned until consumed) */
static __thread struct cmp_spec *tl_forced;
#define SUPERSEDED_NOTICE "[Superseded by a newer read of this file]"
#define USELESS_NOTICE "[Uneventful result elided]"
#define REMOTE_SUMMARY "Remote compaction preserved provider-native history for this session."

/* ---------- settings ---------- */

static bool is_method(const char *m) {
    for (size_t i = 0; i < ARRAY_LEN(DEFAULT_METHODS); i++)
        if (str_eq(m, DEFAULT_METHODS[i])) return true;
    return false;
}

static strvec_t configured_method_order(void) {
    strvec_t v = {0};
    json_t *o = settings_get("compaction.methodOrder"), *x;
    if (!o) {
        for (size_t i = 0; i < ARRAY_LEN(DEFAULT_METHODS); i++) strvec_push(&v, DEFAULT_METHODS[i]);
        return v;
    }
    json_arr_foreach(json_is_arr(o) ? o : NULL, i, x) if (is_method(json_sv(x)) && !strvec_contains(&v, json_sv(x)))
        strvec_push(&v, json_sv(x));
    return v;
}

static bool openai_remote_api(const char *api) {
    return str_eq(api, "openai-responses") || str_eq(api, "azure-openai-responses") || str_eq(api, "openai-codex-responses");
}

/* canReplayRemoteCompactionFrom: `reader` replays what `compactor`'s provider-native compaction writes */
static bool can_replay_remote_from(const ai_model_t *compactor, const ai_model_t *reader) {
    const char *rapi = json_get_str(json_get_obj(compactor->raw, "remoteCompaction"), "api");
    return !openai_remote_api(rapi ? rapi : compactor->api) ||
           (str_eq(compactor->provider, reader->provider) && openai_remote_api(reader->api));
}

/* SessionMaintenance#compactionSettings' method order: while a retry fallback stands in for a primary that cannot
 * replay the fallback's provider-native compaction, `remote` drops out (soft when it was the only method), so the
 * session returning to that primary does not stand on an older compaction (omp 2952caf73e) */
strvec_t cmp_method_order(const app_t *a) {
    strvec_t v = configured_method_order();
    const ai_model_t *m = a ? a->model : NULL;
    if (!m || !strvec_contains(&v, "remote")) return v;
    const ai_model_t *primary = app_retry_fallback_primary(a);
    if (!primary || can_replay_remote_from(m, primary)) return v;
    strvec_t out = {0};
    for (size_t i = 0; i < v.n; i++)
        if (!str_eq(v.v[i], "remote")) strvec_push(&out, v.v[i]);
    if (!out.n) strvec_push(&out, "soft");
    strvec_free(&v);
    return out;
}

bool cmp_noop_error(const char *err) {
    return err && (str_starts(err, "Nothing to compact") || str_eq(err, "Already compacted") || str_eq(err, "Nothing to shake"));
}

/* registry.ts manualOverrides of `/compact <mode>` */
static strvec_t mode_methods(const app_t *a, const char *mode) {
    strvec_t v = {0};
    if (!mode || !is_method(mode)) return cmp_method_order(a);
    strvec_push(&v, mode);
    if (str_eq(mode, "remote")) strvec_push(&v, "soft");
    return v;
}

static int64_t reserve_tokens(void) { return settings_int("compaction.reserveTokens", DEFAULT_RESERVE_TOKENS); }

/* resolveBudgetReserveTokens */
static int64_t budget_reserve(int64_t window) {
    int64_t prop = MAX(1, (int64_t)floor((double)window * 0.15));
    int64_t r = MAX((int64_t)floor((double)window * 0.15), reserve_tokens());
    return r >= window - prop || r >= window ? prop : r;
}

static int64_t threshold_for(const ai_model_t *m) {
    return m && m->context_window > 0 ? cp_model_threshold(m, m->context_window) : 0;
}

/* ---------- token estimates ---------- */

int64_t cmp_message_tokens(const json_t *msg) {
    /* a row kept out of context (a `!!` run, an excluded custom message) is in no request: it costs nothing */
    if (!msg || json_get_bool(msg, "excludeFromContext", false)) return 0;
    const json_t *c = json_get(msg, "content");
    if (json_is_str(c)) return ((int64_t)json_len(c) + 3) / 4;
    size_t chars = 0;
    int64_t images = 0;
    const json_t *b;
    json_arr_foreach(c, i, b) {
        const char *t = json_get_str(b, "type");
        if (str_eq(t, "text") && json_get_str(b, "text")) chars += strlen(json_get_str(b, "text"));
        else if (str_eq(t, "thinking") && json_get_str(b, "thinking")) chars += strlen(json_get_str(b, "thinking"));
        else if (str_eq(t, "toolCall")) {
            char *args = json_dump(json_get(b, "arguments"), 0);
            chars += strlen(args) + (json_get_str(b, "name") ? strlen(json_get_str(b, "name")) : 0);
            free(args);
        } else if (str_eq(t, "image")) images++;
    }
    return ((int64_t)chars + 3) / 4 + images * 1200;
}

static int64_t text_tokens(const char *s) { return s ? ((int64_t)strlen(s) + 3) / 4 : 0; }

static int64_t messages_tokens(const json_t *msgs) {
    int64_t n = 0;
    const json_t *m;
    json_arr_foreach(msgs, i, m) n += cmp_message_tokens(m);
    return n;
}

/* computeNonMessageTokens: system prompt + tool catalog */
static int64_t nonmessage_tokens(app_t *a) {
    pthread_mutex_lock(&a->agent->mu);
    char *sys = json_dump(a->agent->system_prompt, 0);
    int64_t n = text_tokens(sys);
    free(sys);
    json_t *tools = agent_request_tools(a->agent), *w;
    json_arr_foreach(tools, i, w) {
        char *d = json_dump(w, 0);
        n += text_tokens(d);
        free(d);
    }
    json_free(tools);
    pthread_mutex_unlock(&a->agent->mu);
    return n;
}

/* #estimateStoredContextTokens */
static int64_t stored_context_tokens(app_t *a) {
    pthread_mutex_lock(&a->agent->mu);
    int64_t n = messages_tokens(a->agent->messages);
    pthread_mutex_unlock(&a->agent->mu);
    return n + nonmessage_tokens(a);
}

/* SessionMaintenance.contextFitsModel: the stored context (without `excluded`, the failed turn) fits `m`'s usable
 * window (window minus the budget reserve); unknown windows fit */
bool cmp_context_fits_model(app_t *a, const ai_model_t *m, const json_t *excluded) {
    int64_t w = m ? m->context_window : 0;
    if (w <= 0) return true;
    int64_t budget = MAX(0, w - budget_reserve(w));
    int64_t n = stored_context_tokens(a);
    if (excluded) {
        bool present = false;
        pthread_mutex_lock(&a->agent->mu);
        const json_t *x;
        json_arr_foreach(a->agent->messages, i, x) present = present || x == excluded;
        pthread_mutex_unlock(&a->agent->mu);
        if (present) n -= cmp_message_tokens(excluded);
    }
    return n <= budget;
}

/* calculateContextTokens / calculatePromptTokens */
static int64_t usage_context_tokens(const json_t *u) {
    if (!u) return 0;
    if (json_get(u, "contextTokens")) return MAX(0, json_get_int(u, "contextTokens", 0));
    int64_t total = json_get_int(u, "totalTokens", 0);
    if (!total)
        total = json_get_int(u, "input", 0) + json_get_int(u, "output", 0) + json_get_int(u, "cacheRead", 0) +
                json_get_int(u, "cacheWrite", 0);
    return MAX(0, total);
}

static int64_t usage_prompt_tokens(const json_t *u) {
    if (json_get(u, "contextTokens")) return MAX(0, json_get_int(u, "contextTokens", 0));
    int64_t p = json_get_int(u, "input", 0) + json_get_int(u, "cacheRead", 0) + json_get_int(u, "cacheWrite", 0);
    return p > 0 ? p : usage_context_tokens(u);
}

bool cmp_window_exhausted(app_t *a, const json_t *assistant, int64_t *occupied) {
    const json_t *u = json_get_obj(assistant, "usage");
    int64_t w = a->model ? a->model->context_window : 0;
    *occupied = usage_context_tokens(u);
    if (w <= 0) return true;
    return MAX(0, *occupied - json_get_int(u, "output", 0)) > threshold_for(a->model) ||
           *occupied > MAX(0, MIN(w - 1, w - budget_reserve(w)));
}

/* ---------- entries -> messages ---------- */

static json_t *user_text(const char *text, const char *attribution) {
    json_t *m = msg_user_text(text);
    if (attribution) json_set_str(m, "attribution", attribution);
    return m;
}

/* a row kept out of context (sent in no request): no summarized message, turn start or cut point, so keeping it must
 * not move the cut past the reply before it (omp fc8aecb15e) */
static bool excluded_entry(const json_t *e) {
    const char *t = json_get_str(e, "type");
    if (str_eq(t, "custom_message")) return json_get_bool(e, "excludeFromContext", false);
    return str_eq(t, "message") && json_get_bool(json_get(e, "message"), "excludeFromContext", false);
}

/* getMessageFromEntry + convertToLlm (side-request form) */
static json_t *entry_llm(const json_t *e) {
    if (excluded_entry(e)) return NULL;
    const char *t = json_get_str(e, "type");
    if (str_eq(t, "message")) {
        const json_t *m = json_get(e, "message");
        const char *role = json_get_str(m, "role");
        if (str_eq(role, "custom") || str_eq(role, "hookMessage")) {
            json_t *d = json_obj();
            json_set_str(d, "role", "developer");
            const json_t *c = json_get(m, "content");
            if (json_is_str(c)) {
                json_t *arr = json_arr();
                json_push(arr, text_block(json_sv(c)));
                json_set(d, "content", arr);
            } else json_set(d, "content", c ? json_clone(c) : json_arr());
            return d;
        }
        return session_message_to_llm(m);
    }
    if (str_eq(t, "custom_message")) {
        json_t *d = json_obj();
        json_set_str(d, "role", "developer");
        const json_t *c = json_get(e, "content");
        if (json_is_str(c)) {
            json_t *arr = json_arr();
            json_push(arr, text_block(json_sv(c)));
            json_set(d, "content", arr);
        } else json_set(d, "content", c ? json_clone(c) : json_arr());
        return d;
    }
    if (str_eq(t, "branch_summary")) {
        json_t *ctx = json_obj();
        json_set_str(ctx, "summary", json_get_str(e, "summary") ? json_get_str(e, "summary") : "");
        char *txt = prompt_render("agent/compaction/prompts/branch-summary-context.md", ctx);
        json_free(ctx);
        json_t *m = user_text(txt ? txt : "", "agent");
        free(txt);
        return m;
    }
    return NULL;
}

static bool has_message(const json_t *e) {
    const char *t = json_get_str(e, "type");
    return str_eq(t, "message") || str_eq(t, "custom_message") || str_eq(t, "branch_summary");
}

static const char *entry_role(const json_t *e) { return json_get_str(json_get(e, "message"), "role"); }

/* isTurnStartEntry */
static bool turn_start(const json_t *e) {
    if (excluded_entry(e)) return false;
    const char *t = json_get_str(e, "type");
    if (str_eq(t, "branch_summary") || str_eq(t, "custom_message")) return true;
    const char *r = entry_role(e);
    return str_eq(t, "message") && (str_eq(r, "user") || str_eq(r, "bashExecution") || str_eq(r, "pythonExecution"));
}

/* findValidCutPoints membership */
static bool cut_point(const json_t *e) {
    if (excluded_entry(e)) return false;
    const char *t = json_get_str(e, "type");
    if (str_eq(t, "branch_summary") || str_eq(t, "custom_message")) return true;
    if (!str_eq(t, "message")) return false;
    static const char *const R[] = {"bashExecution", "pythonExecution", "hookMessage", "branchSummary", "compactionSummary",
                                    "user", "assistant"};
    for (size_t i = 0; i < ARRAY_LEN(R); i++)
        if (str_eq(entry_role(e), R[i])) return true;
    return false;
}

/* ---------- provider-native support ---------- */

static bool responses_api(const char *api) {
    return str_eq(api, "openai-responses") || str_eq(api, "azure-openai-responses") || str_eq(api, "openai-codex-responses");
}

/* shouldUseOpenAiRemoteCompaction for the V1 endpoint omc implements (no V2 streaming, no Bedrock OpenAI routes) */
static bool openai_v1(const ai_model_t *m) {
    const json_t *rc = json_get_obj(m->raw, "remoteCompaction");
    if (rc && json_get(rc, "enabled") && !json_get_bool(rc, "enabled", true)) return false;
    const char *api = json_get_str(rc, "api") ? json_get_str(rc, "api") : m->api;
    if (str_eq(m->provider, "openai-codex")) return json_get_str(rc, "endpoint") && *json_get_str(rc, "endpoint");
    if (str_eq(m->provider, "openai")) return str_eq(api, "openai-responses");
    if (!json_get_bool(rc, "enabled", false)) return false;
    return str_eq(api, "openai-responses") || str_eq(api, "openai-codex-responses");
}

/* shouldUseAnthropicNativeCompaction: the Anthropic Messages compaction beta (Bedrock Converse compaction through
 * InvokeModel is not implemented) */
static bool anthropic_native(const ai_model_t *m) { return str_eq(m->api, "anthropic-messages") && anthropic_compaction_supported(m); }

bool cmp_remote_supported(const ai_model_t *m) {
    if (!m || !settings_bool("compaction.remoteEnabled", true)) return false;
    return openai_v1(m) || anthropic_native(m);
}

/* compaction.remoteEndpoint (requestRemoteCompaction's generic summarizer endpoint) is not implemented: the
 * setting does not make `remote` usable */
static bool remote_endpoint_set(void) { return false; }

/* canUseRemoteCompaction */
static bool remote_usable(const ai_model_t *m) { return remote_endpoint_set() || cmp_remote_supported(m); }

/* canUseLiveProviderNativeCompaction */
static bool live_native(const ai_model_t *cand, const ai_model_t *live) {
    if (!str_eq(cand->provider, live->provider)) return false;
    bool same = str_eq(cand->api, "anthropic-messages") || str_eq(cand->api, "bedrock-converse-stream");
    if (same && (!str_eq(cand->api, live->api) || !str_eq(cand->id, live->id))) return false;
    return cmp_remote_supported(cand);
}

/* remotePreserveReusable */
static bool preserve_reusable(const json_t *compaction, const ai_model_t *m) {
    const json_t *oa = json_get_obj(json_get_obj(compaction, "preserveData"), "openaiRemoteCompaction");
    if (!oa || !json_is_arr(json_get(oa, "replacementHistory"))) return true;
    return m && str_eq(json_get_str(oa, "provider"), m->provider) && responses_api(m->api) && cmp_remote_supported(m);
}

/* ---------- preparation (compaction.ts prepareCompaction) ---------- */

typedef struct {
    json_t *path;     /* owned clones root..leaf */
    char *first_kept; /* owned */
    json_t *summarize, *prefix, *recent, *recent_ids;
    char *last_summarized;
    bool split;
    int64_t tokens_before;
    const json_t *prev; /* previous readable compaction (borrowed from path) */
    json_t *ops;
} prep_t;

static void prep_free(prep_t *p) {
    json_free(p->path);
    free(p->first_kept);
    json_free(p->summarize);
    json_free(p->prefix);
    json_free(p->recent);
    json_free(p->recent_ids);
    free(p->last_summarized);
    json_free(p->ops);
    memset(p, 0, sizeof *p);
}

static json_t *new_ops(void) {
    json_t *o = json_obj();
    json_set(o, "read", json_arr());
    json_set(o, "written", json_arr());
    json_set(o, "edited", json_arr());
    return o;
}

static void ops_add(json_t *ops, const char *key, const char *v) {
    json_t *arr = json_get(ops, key), *x;
    json_arr_foreach(arr, i, x) if (str_eq(json_sv(x), v)) return;
    json_push_str(arr, v);
}

/* 0 ok, 1 already compacted, 2 nothing to compact */
/* findPendingToolCall over a message array: index of the newest assistant message with a tool call no later result
 * answers, or -1 */
static ssize_t pending_tool_call(const json_t *msgs, const json_t *(*msg_of)(const json_t *)) {
    strvec_t answered = {0};
    ssize_t found = -1;
    for (size_t i = json_len(msgs); i-- > 0;) {
        const json_t *m = msg_of(json_at(msgs, i));
        const char *role = json_get_str(m, "role");
        if (str_eq(role, "toolResult")) {
            strvec_push(&answered, json_get_str(m, "toolCallId") ? json_get_str(m, "toolCallId") : "");
        } else if (str_eq(role, "assistant")) {
            const json_t *b;
            json_arr_foreach(json_get_arr(m, "content"), k, b) {
                if (!str_eq(json_get_str(b, "type"), "toolCall")) continue;
                bool ok = false;
                for (size_t j = 0; j < answered.n && !ok; j++) ok = str_eq(answered.v[j], json_get_str(b, "id"));
                if (!ok) found = (ssize_t)i;
            }
            break;
        }
    }
    strvec_free(&answered);
    return found;
}
static const json_t *entry_message(const json_t *e) {
    return str_eq(json_get_str(e, "type"), "message") ? json_get_obj(e, "message") : NULL;
}
static const json_t *self_message(const json_t *m) { return m; }

/* the branch a preparation reads: the session's, or for a bridge the entries before the pending tool call's; false
 * when nothing is left */
static bool prepare_path(app_t *a, json_t **path_out) {
    json_t *path = session_path_to(a->session, a->session->leaf_id);
    if (tl_bridge) {
        ssize_t i = pending_tool_call(path, entry_message);
        while (i >= 0 && json_len(path) > (size_t)i) json_free(json_arr_remove(path, json_len(path) - 1));
    }
    *path_out = path;
    return json_len(path) > 0;
}

static int prepare(app_t *a, const ai_model_t *model, prep_t *p) {
    memset(p, 0, sizeof *p);
    if (!a->session || !a->session->leaf_id) return 2;
    if (!prepare_path(a, &p->path)) return 2;
    size_t n = json_len(p->path);
    if (!n) return 2;
    const json_t *last = json_at(p->path, n - 1);
    /* a trailing boundary this preparation re-expands (one the active model cannot reuse) covers nothing yet */
    if (str_eq(json_get_str(last, "type"), "compaction") && !json_get_str(last, "providerReplayThroughEntryId") &&
        (!model || preserve_reusable(last, model)))
        return 1;
    ssize_t prev = -1, reset = -1;
    for (size_t i = n; i-- > 0 && prev < 0;) {
        const json_t *e = json_at(p->path, i);
        if (str_eq(json_get_str(e, "type"), "compaction") && preserve_reusable(e, model)) prev = (ssize_t)i;
    }
    for (size_t i = n; i-- > 0 && reset < 0;)
        if (str_eq(json_get_str(json_at(p->path, i), "type"), "reset_boundary")) reset = (ssize_t)i;
    if (reset > prev) prev = -1;
    p->prev = prev >= 0 ? json_at(p->path, (size_t)prev) : NULL;
    size_t start = (size_t)(MAX(prev, reset) + 1);
    if (p->prev) {
        const char *through = json_get_str(p->prev, "providerReplayThroughEntryId");
        const char *kept = json_get_str(p->prev, "firstKeptEntryId");
        if (json_get_obj(json_get_obj(p->prev, "preserveData"), "openaiRemoteCompaction")) {
            for (size_t i = 0; through && i < (size_t)prev; i++)
                if (str_eq(json_get_str(json_at(p->path, i), "id"), through)) start = (size_t)(MAX((ssize_t)i, reset) + 1);
        } else {
            /* the context sends a local / Anthropic compaction's kept tail from where it was kept, before an older reset
             * too (omp 586294f160): only the remote snapshot interval is bounded by the reset */
            for (size_t i = 0; kept && i < (size_t)prev; i++)
                if (str_eq(json_get_str(json_at(p->path, i), "id"), kept)) {
                    start = i;
                    break;
                }
            if (kept && !*kept && through)
                for (size_t i = 0; i < (size_t)prev; i++)
                    if (str_eq(json_get_str(json_at(p->path, i), "id"), through)) start = i + 1;
        }
    }
    /* entries that contribute a message, with their LLM form (NULL when dropped) */
    VEC(const json_t *) ents = {0};
    json_t *msgs = json_arr(); /* parallel; json null for dropped messages */
    for (size_t i = start; i < n; i++) {
        const json_t *e = json_at(p->path, i);
        if (!has_message(e)) continue;
        vec_push(&ents, e);
        json_t *m = entry_llm(e);
        json_push(msgs, m ? m : json_null());
    }
    /* tokensBefore: the last surviving assistant usage after the previous boundary */
    const json_t *usage = NULL;
    for (size_t i = n; i-- > (size_t)(MAX(prev, reset) + 1) && !usage;) {
        const json_t *e = json_at(p->path, i);
        const json_t *m = json_get(e, "message");
        if (!str_eq(json_get_str(e, "type"), "message") || !str_eq(json_get_str(m, "role"), "assistant")) continue;
        const char *st = json_get_str(m, "stopReason");
        if (str_eq(st, "aborted") || str_eq(st, "error") || !json_get_obj(m, "usage")) continue;
        usage = json_get_obj(m, "usage");
    }
    p->tokens_before = usage ? usage_context_tokens(usage) : 0;
    int64_t keep = settings_int("compaction.keepRecentTokens", 20000);
    if (model && model->context_window > 0) {
        int64_t w = model->context_window;
        int64_t band = (int64_t)floor((double)threshold_for(model) * RECOVERY_BAND);
        int64_t floor_ = MIN(budget_reserve(w), reserve_tokens());
        int64_t tail = band > floor_ ? band - floor_ : band / 2;
        keep = MIN(keep, MAX(1, tail));
    }
    size_t ne = ents.n;
    int64_t *tok = xcalloc(ne ? ne : 1, sizeof *tok);
    int64_t est = 0;
    for (size_t i = 0; i < ne; i++) est += tok[i] = cmp_message_tokens(json_at(msgs, i));
    if (usage && est > 0) {
        double ratio = (double)usage_prompt_tokens(usage) / (double)est;
        if (isfinite(ratio) && ratio > 1) keep = MAX(1, (int64_t)floor((double)keep / ratio));
    }
    /* findCutPoint */
    VEC(size_t) cps = {0};
    for (size_t i = 0; i < ne; i++)
        if (cut_point(ents.v[i])) vec_push(&cps, i);
    size_t cut = 0;
    if (cps.n) {
        ssize_t ci = (ssize_t)cps.n - 1;
        cut = cps.v[ci];
        int64_t acc = 0;
        for (size_t i = ne; i-- > 0;) {
            acc += tok[i];
            if (ci < 0 || i != cps.v[ci]) continue;
            if (acc > keep) break;
            cut = i;
            ci--;
        }
    }
    ssize_t turn = -1;
    bool is_start = ne && turn_start(ents.v[cut]);
    if (ne && !is_start)
        for (size_t i = cut + 1; i-- > 0 && turn < 0;)
            if (turn_start(ents.v[i])) turn = (ssize_t)i;
    p->split = !is_start && turn >= 0;
    int rc = 0;
    if (!ne || !json_get_str(ents.v[cut], "id")) {
        rc = 2;
        goto out;
    }
    p->first_kept = xstrdup(json_get_str(ents.v[cut], "id"));
    size_t hist_end = p->split ? (size_t)turn : cut;
    p->summarize = json_arr();
    p->prefix = json_arr();
    p->recent = json_arr();
    p->recent_ids = json_arr();
    for (size_t i = 0; i < ne; i++) {
        json_t *m = json_at(msgs, i);
        if (i >= cut) json_push_str(p->recent_ids, json_get_str(ents.v[i], "id"));
        if (json_is_null(m)) continue;
        json_push(i < hist_end ? p->summarize : i < cut ? p->prefix : p->recent, json_clone(m));
    }
    if (hist_end == 0 && !(p->split && (size_t)turn < cut)) {
        rc = 2;
        goto out;
    }
    if (cut > 0) p->last_summarized = xstrdup(json_get_str(ents.v[cut - 1], "id"));
    p->ops = new_ops();
    if (p->prev && !json_get_bool(p->prev, "fromExtension", false)) {
        const json_t *d = json_get(p->prev, "details"), *x;
        json_arr_foreach(json_get_arr(d, "readFiles"), i, x) if (json_is_str(x)) ops_add(p->ops, "read", json_sv(x));
        json_arr_foreach(json_get_arr(d, "modifiedFiles"), i, x) if (json_is_str(x)) ops_add(p->ops, "edited", json_sv(x));
    }
    const json_t *m;
    json_t *targets = branchsum_file_targets(p->path);
    json_arr_foreach(p->summarize, i, m) branchsum_extract_ops(m, targets, p->ops);
    json_arr_foreach(p->prefix, i, m) branchsum_extract_ops(m, targets, p->ops);
    json_free(targets);
out:
    vec_free(&cps);
    free(tok);
    vec_free(&ents);
    json_free(msgs);
    return rc;
}

/* ---------- requests ---------- */

/* resolveCompactionEffort: off -> omitted, unset/inherit -> high, else the session level, clamped */
static void compaction_effort(app_t *a, const ai_model_t *m, ai_stream_opts_t *o) {
    if (!a->auto_thinking && a->thinking == EFFORT_OFF) {
        o->reasoning = EFFORT_OFF;
        return;
    }
    o->reasoning = model_clamp_effort(m, a->auto_thinking ? EFFORT_HIGH : a->thinking);
}

static char *joined_text(const json_t *msg) {
    sb_t b = SB_INIT;
    bool first = true;
    const json_t *blk;
    json_arr_foreach(json_get_arr(msg, "content"), i, blk) {
        if (!str_eq(json_get_str(blk, "type"), "text")) continue;
        if (!first) sb_putc(&b, '\n');
        sb_append(&b, json_get_str(blk, "text") ? json_get_str(blk, "text") : "");
        first = false;
    }
    return sb_detach(&b);
}

/* the cancel flag of the running pass: the live turn's, or a background speculation's own */
static __thread volatile sig_atomic_t *tl_cancel;
static volatile sig_atomic_t *cancel_ptr(app_t *a) { return tl_cancel ? tl_cancel : &a->agent->cancel; }
static bool cancelled(app_t *a) { return *cancel_ptr(a) != 0; }
/* the model_usage purpose of this pass's requests: compaction:<method> (omp 625d62739c) */
static __thread const char *tl_purpose;
/* a bridge speculation's "a provider billed one of my requests" flag (it read the cached prefix) */
static __thread volatile int *tl_accepted;
static void note(app_t *a, const char *purpose, const json_t *resp) {
    app_note_side_usage(a, purpose, resp);
    if (tl_accepted && json_get_int(json_get_obj(resp, "usage"), "totalTokens", 0) > 0) *tl_accepted = 1;
}
static void journal(app_t *a, const json_t *resp) { note(a, tl_purpose ? tl_purpose : "compaction:soft", resp); }

/* one summarization oneshot: owned text, NULL + *err (owned) on failure; *status the HTTP status if known */
static char *oneshot_ex(app_t *a, const ai_model_t *m, const char *system, const char *user, int64_t max_tokens,
                        const char *what, char **err, int *status, bool disable_reasoning) {
    if (cancelled(a)) { /* cancellation ends before any request */
        *err = xstrdup("Compaction cancelled");
        return NULL;
    }
    json_t *sys = json_arr();
    json_push_str(sys, system ? system : "");
    json_t *msgs = json_arr();
    json_push(msgs, msg_user_text(user));
    ai_context_t ctx = {.system_prompt = sys, .messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    char *key = app_api_key_for(m);
    o.api_key = key;
    o.max_tokens = max_tokens;
    if (disable_reasoning) o.disable_reasoning = true;
    else compaction_effort(a, m, &o);
    o.session_id = a->agent->session_id;
    o.provider_session_state = true;
    o.metadata = (json_t *)app_session_metadata(a, m->provider);
    o.cancel = cancel_ptr(a);
    app_omit_demoted_opts(a, m, &o); /* #sideStreamFn */
    json_t *r = ai_complete(m, &ctx, &o);
    journal(a, r);
    char *text = NULL;
    const char *stop = json_get_str(r, "stopReason");
    if (status) *status = (int)json_get_int(r, "errorStatus", 0);
    if (str_eq(stop, "aborted") || cancelled(a)) *err = xstrdup("Compaction cancelled");
    else if (str_eq(stop, "error") || !r) {
        const char *em = json_get_str(r, "errorMessage");
        *err = xasprintf("%s: %s", what, em && *em ? em : "Unknown error");
    } else if (str_eq(stop, "length")) *err = xasprintf("%s: model output ended incomplete (stopReason: length)", what);
    else {
        text = joined_text(r);
        if (!text[strspn(text, " \t\n\r\f\v")]) { /* a blank summary would replace the conversation with nothing */
            free(text);
            text = NULL;
            *err = xasprintf("%s: empty summary", what);
        }
    }
    json_free(r);
    json_free(sys);
    json_free(msgs);
    free(key);
    return text;
}

static char *oneshot(app_t *a, const ai_model_t *m, const char *system, const char *user, int64_t max_tokens,
                     const char *what, char **err, int *status) {
    return oneshot_ex(a, m, system, user, max_tokens, what, err, status, false);
}

static char *load_prompt(const char *name) {
    char *rel = xasprintf("agent/compaction/prompts/%s.md", name);
    char *p = prompt_render(rel, NULL);
    free(rel);
    return p ? p : xstrdup("");
}

static int64_t min_summary_input(const ai_model_t *m) {
    int64_t w = m->context_window > 0 ? m->context_window : DEFAULT_SUMMARY_INPUT_WINDOW;
    return MIN(MIN_SUMMARY_INPUT_TOKENS, MAX(1024, w / 8));
}

static char *clamp_to_budget(const char *text, int64_t budget, int64_t tokens) {
    if (tokens <= budget) return xstrdup(text);
    size_t len = strlen(text);
    size_t keep = MAX((size_t)1024, (size_t)floor((double)len * (double)budget * 0.95 / (double)tokens));
    if (keep >= len) return xstrdup(text);
    while (keep > 0 && ((unsigned char)text[keep] & 0xc0) == 0x80) keep--;
    return xasprintf("%.*s\n\n[... %zu more characters truncated]", (int)keep, text, len - keep);
}

/* summarizeConversationWindow: `prev` is the already-escaped carried summary (NULL or empty: none) */
static char *summarize_window(app_t *a, const ai_model_t *m, const char *conv, const char *prev, int64_t max_tokens,
                              const char *instructions, const char *override, char **err, int *status) {
    bool has_prev = prev && *prev;
    char *base = override ? xstrdup(override) : load_prompt(has_prev ? "compaction-update-summary" : "compaction-summary");
    if (instructions && *instructions) {
        char *b2 = xasprintf("%s\n\nAdditional focus: %s", base, instructions);
        free(base);
        base = b2;
    }
    sb_t p = SB_INIT;
    sb_appendf(&p, "<conversation>\n%s\n</conversation>\n\n", conv);
    if (has_prev) sb_appendf(&p, "<previous-summary>\n%s\n</previous-summary>\n\n", prev);
    sb_append(&p, base);
    free(base);
    char *sys = load_prompt("summarization-system");
    char *out = oneshot(a, m, sys, sb_cstr(&p), max_tokens, "Summarization failed", err, status);
    free(sys);
    sb_free(&p);
    return out;
}

/* regularSummaryMaxTokens: min(0.8 x reserve, MAX_SUMMARY_TOKENS) unless `compaction.summaryMaxTokens` is set (> 0),
 * which replaces it, bounded by the summarizer's own output limit (omp e2c57a3455) */
static int64_t regular_summary_max_tokens(const ai_model_t *m) {
    double conf = settings_num("compaction.summaryMaxTokens", -1);
    if (!(conf > 0) || !isfinite(conf)) return MIN((int64_t)floor(0.8 * (double)reserve_tokens()), MAX_SUMMARY_TOKENS);
    int64_t requested = (int64_t)floor(conf);
    return m->max_tokens > 0 ? MIN(requested, m->max_tokens) : requested;
}

static int64_t window_tokens(const json_t *msgs, size_t start, size_t end, const char *dialect, bool drop, char **text) {
    json_t *win = json_arr();
    for (size_t i = start; i < end; i++) json_push(win, json_clone(json_at(msgs, i)));
    char *t = dialect_serialize_for_summary(win, dialect, drop);
    json_free(win);
    int64_t n = text_tokens(t);
    if (text) *text = t;
    else free(t);
    return n;
}

/* generateSummary: the conversation folded through windows that each fit the summarizer's input budget less the
 * summary actually carried into it; a provider context overflow halves the window and retries it (omp 21d6b30d93) */
static char *generate_summary(app_t *a, const ai_model_t *m, const json_t *msgs, const char *instructions,
                              const char *prev, char **err) {
    int64_t max_tokens = regular_summary_max_tokens(m);
    const char *dialect = dialect_for_model(m);
    bool drop = dialect_drops_thinking(m);
    int64_t w = m->context_window > 0 ? m->context_window : DEFAULT_SUMMARY_INPUT_WINDOW;
    int64_t catalog_budget = MAX(1, (int64_t)floor((double)w * 0.8) - max_tokens), input_budget = catalog_budget;
    size_t n = json_len(msgs), start = 0;
    int64_t *msg_tokens = NULL;
    char *carried = prev ? xstrdup(prev) : NULL;
    do {
        char *escaped = carried && *carried ? dialect_escape_summary_tags(carried) : NULL;
        int64_t carried_tokens = escaped ? text_tokens(escaped) : 0;
        int64_t budget = MAX(1, input_budget - carried_tokens);
        /* nextWindow: most histories fit without a per-message sizing pass */
        char *text = NULL;
        size_t end = start;
        int64_t tokens = 0;
        bool done = false;
        if (start == 0 && input_budget == catalog_budget) {
            tokens = window_tokens(msgs, 0, n, dialect, drop, &text);
            if (tokens <= budget || n <= 1) end = n, done = true;
            else free(text), text = NULL;
        }
        if (!done) {
            if (!msg_tokens) {
                msg_tokens = xcalloc(n ? n : 1, sizeof *msg_tokens);
                for (size_t i = 0; i < n; i++) msg_tokens[i] = -1;
            }
            int64_t sum = 0;
            while (end < n) {
                if (msg_tokens[end] < 0) msg_tokens[end] = window_tokens(msgs, end, end + 1, dialect, drop, NULL);
                if (end > start && sum + msg_tokens[end] > budget) break;
                sum += msg_tokens[end];
                end++;
            }
            /* separators can make the packed conversation larger than its parts: split at a message boundary */
            for (;;) {
                tokens = window_tokens(msgs, start, end, dialect, drop, &text);
                if (tokens <= budget || end <= start + 1) break;
                free(text);
                end--;
            }
        }
        char *clamped = clamp_to_budget(text, budget, tokens);
        free(text);
        int status = 0;
        char *s = summarize_window(a, m, clamped, escaped, max_tokens, instructions, NULL, err, &status);
        free(clamped);
        free(escaped);
        if (!s) {
            int64_t sent = MIN(budget, tokens);
            bool overflow = *err && aie_is(aie_classify_text(*err, status, m->api, m->provider), AIE_CONTEXT_OVERFLOW);
            if (!overflow || sent <= min_summary_input(m) || cancelled(a)) {
                free(carried);
                free(msg_tokens);
                return NULL;
            }
            free(*err);
            *err = NULL;
            input_budget = carried_tokens + MAX(min_summary_input(m), sent / 2);
            continue;
        }
        free(carried);
        carried = s;
        start = end;
    } while (start < n);
    free(msg_tokens);
    return carried ? carried : xstrdup("");
}

/* generateTurnPrefixSummary */
static char *turn_prefix_summary(app_t *a, const ai_model_t *m, const json_t *msgs, char **err) {
    int64_t max_tokens = MIN((int64_t)floor(0.5 * (double)reserve_tokens()), MAX_SUMMARY_TOKENS);
    char *conv = dialect_serialize_for_summary(msgs, dialect_for_model(m), dialect_drops_thinking(m));
    char *tp = load_prompt("compaction-turn-prefix");
    char *user = xasprintf("<conversation>\n%s\n</conversation>\n\n%s", conv, tp);
    char *sys = load_prompt("summarization-system");
    char *out = oneshot(a, m, sys, user, max_tokens, "Turn prefix summarization failed", err, NULL);
    free(conv), free(tp), free(user), free(sys);
    return out;
}

/* generateShortSummary: NULL on any failure (display only) */
static char *short_summary(app_t *a, const ai_model_t *m, const json_t *recent, const char *history) {
    int64_t max_tokens = MIN(512, (int64_t)floor(0.2 * (double)reserve_tokens()));
    char *conv = dialect_serialize_for_summary(recent, dialect_for_model(m), dialect_drops_thinking(m));
    sb_t p = SB_INIT;
    sb_appendf(&p, "<conversation>\n%s\n</conversation>\n\n", conv);
    free(conv);
    if (history) {
        char *esc = dialect_escape_summary_tags(history);
        sb_appendf(&p, "<previous-summary>\n%s\n</previous-summary>\n\n", esc);
        free(esc);
    }
    char *sp = load_prompt("compaction-short-summary");
    sb_append(&p, sp);
    free(sp);
    char *sys = load_prompt("summarization-system");
    char *err = NULL;
    /* display-only summary under a 512-token cap: reasoning would consume the whole budget (the full summary keeps
     * the session's effort) */
    char *out = oneshot_ex(a, m, sys, sb_cstr(&p), max_tokens, "Short summary failed", &err, NULL, true);
    free(sys);
    sb_free(&p);
    free(err);
    return out;
}

static void spec_cancel(app_t *a);
static void clear_failure(app_t *a);

/* ---------- results ---------- */

typedef struct {
    char *summary, *short_summary, *first_kept, *replay_through;
    int64_t tokens_before;
    json_t *details, *preserve;
    bool native_error; /* NativeCompactionError: a provider-native request failed */
    int status;        /* HTTP status of the failure, when known */
} result_t;

static void result_free(result_t *r) {
    free(r->summary);
    free(r->short_summary);
    free(r->first_kept);
    free(r->replay_through);
    json_free(r->details);
    json_free(r->preserve);
    memset(r, 0, sizeof *r);
}

/* the compaction summary message as the live context renders it */
static json_t *summary_message(const char *summary, const char *method) {
    json_t *ctx = json_obj();
    json_set_str(ctx, "summary", summary ? summary : "");
    char *t = prompt_render(str_eq(method, "handoff") ? "agent/compaction/prompts/handoff-summary-context.md"
                                                      : "agent/compaction/prompts/compaction-summary-context.md",
                            ctx);
    json_free(ctx);
    json_t *m = user_text(t ? t : "", "agent");
    free(t);
    return m;
}

/* the live system prompt joined (remoteSystemPrompt) */
static char *live_system_prompt(app_t *a) {
    pthread_mutex_lock(&a->agent->mu);
    strvec_t parts = {0};
    const json_t *x;
    json_arr_foreach(a->agent->system_prompt, i, x) if (json_is_str(x)) strvec_push(&parts, json_sv(x));
    pthread_mutex_unlock(&a->agent->mu);
    char *s = strvec_join(&parts, "\n\n");
    strvec_free(&parts);
    return s;
}

/* findAnthropicCompactionCut over LLM messages: the keep-tail boundary moved forward until the summary/tail
 * boundary alternates wire roles and no tool call is separated from its result */
static size_t anthropic_cut(const json_t *msgs, size_t initial) {
    size_t n = json_len(msgs);
    ssize_t *last_result = xcalloc(n ? n : 1, sizeof *last_result);
    for (size_t i = 0; i < n; i++) last_result[i] = -1;
    for (size_t i = 0; i < n; i++) {
        const json_t *m = json_at(msgs, i);
        if (!str_eq(json_get_str(m, "role"), "toolResult")) continue;
        const char *id = json_get_str(m, "toolCallId");
        for (size_t k = 0; k < i && id; k++) {
            const json_t *am = json_at(msgs, k), *b;
            if (!str_eq(json_get_str(am, "role"), "assistant")) continue;
            json_arr_foreach(json_get_arr(am, "content"), x, b) if (str_eq(json_get_str(b, "type"), "toolCall") &&
                                                                    str_eq(json_get_str(b, "id"), id)) last_result[k] = (ssize_t)i;
        }
    }
    ssize_t prot = -1;
    for (size_t i = 0; i < initial && i < n; i++) prot = MAX(prot, last_result[i]);
    size_t out = n;
    for (size_t cut = initial; cut < n; cut++) {
        if (cut > 0) prot = MAX(prot, last_result[cut - 1]);
        if ((ssize_t)cut <= prot) continue;
        const char *r = json_get_str(json_at(msgs, cut), "role");
        if (str_eq(r, "system") || str_eq(r, "developer") || cut == 0) continue;
        bool pa = str_eq(json_get_str(json_at(msgs, cut - 1), "role"), "assistant");
        if (pa != str_eq(r, "assistant")) {
            out = cut;
            break;
        }
    }
    free(last_result);
    return out;
}

/* the Anthropic compaction beta request over the summarized prefix (requestAnthropicNativeCompaction) */
static bool anthropic_compact(app_t *a, const ai_model_t *m, const prep_t *p, const char *instructions, result_t *r,
                              char **err) {
    json_t *all = json_arr();
    const json_t *x;
    json_arr_foreach(p->summarize, i, x) json_push(all, json_clone(x));
    json_arr_foreach(p->prefix, i, x) json_push(all, json_clone(x));
    size_t orig = json_len(all);
    json_arr_foreach(p->recent, i, x) json_push(all, json_clone(x));
    size_t cut = anthropic_cut(all, orig);
    size_t recent_off = cut - orig; /* recent messages also summarized (cut past the original boundary) */
    const char *first_kept = cut == json_len(all) ? "" : cut == orig ? p->first_kept : NULL;
    if (!first_kept) {
        /* entry id of the moved boundary (recent messages and recent ids are parallel only when no recent entry
         * was dropped by convertToLlm; otherwise summarize everything) */
        first_kept = json_len(p->recent_ids) == json_len(p->recent) && recent_off < json_len(p->recent_ids)
                         ? json_sv(json_at(p->recent_ids, recent_off))
                         : "";
        if (!*first_kept) cut = json_len(all);
    }
    if (cut > orig) {
        json_t *targets = branchsum_file_targets(p->path);
        for (size_t i = orig; i < cut; i++) branchsum_extract_ops(json_at(all, i), targets, p->ops);
        json_free(targets);
    }
    json_t *msgs = json_arr();
    const char *prev = p->prev ? json_get_str(p->prev, "summary") : NULL;
    if (prev) {
        json_t *sm = summary_message(prev, json_get_str(p->prev, "method"));
        bool oh = false;
        json_t *payload = session_compaction_payload(p->prev, &oh);
        if (payload && !oh && str_eq(json_get_str(payload, "provider"), m->provider)) json_set(sm, "providerPayload", payload);
        else json_free(payload);
        json_push(msgs, sm);
    }
    for (size_t i = 0; i < cut; i++) json_push(msgs, json_clone(json_at(all, i)));
    size_t prefix_len = json_len(msgs);
    for (size_t i = cut; i < json_len(all); i++) json_push(msgs, json_clone(json_at(all, i)));
    json_free(all);
    /* the live system prompt and tools, so the summarized prefix matches what the turns sent */
    pthread_mutex_lock(&a->agent->mu);
    json_t *sys = json_clone(a->agent->system_prompt);
    json_t *tools = agent_request_tools(a->agent); /* the committed head the turns sent */
    pthread_mutex_unlock(&a->agent->mu);
    /* transform the whole history as the live turn does, then cut it. Date/cwd reminder controls are the only messages
     * the transform inserts: count past them, and leave out any at the cut, so the kept turns follow the summarized
     * range directly */
    json_t *tx = a->agent->hooks.transform_context ? a->agent->hooks.transform_context(a->agent->hooks.ud, a->agent, msgs) : NULL;
    const json_t *live = tx ? tx : msgs;
    json_t *sent = json_arr();
    size_t counted = 0;
    for (size_t i = 0; i < json_len(live) && counted < prefix_len; i++) {
        const json_t *lm = json_at(live, i);
        if (!dcr_is_control(lm)) counted++;
        json_push(sent, json_clone(lm));
    }
    json_t *replayed = persist_replay_prefix(a->persist, live, json_len(sent), m);
    if (replayed) {
        json_free(sent);
        sent = replayed;
    }
    json_t *wire = ai_transform_messages(sent, m);
    json_free(sent);
    json_free(tx);
    json_free(msgs);
    /* instructions (anthropic-compaction-instructions.md) */
    json_t *ctx = json_obj();
    char *basep = load_prompt("compaction-summary");
    json_set_str(ctx, "basePrompt", basep);
    free(basep);
    if (instructions && *instructions) json_set_str(ctx, "customInstructions", instructions);
    char *instr = prompt_render("agent/compaction/prompts/anthropic-compaction-instructions.md", ctx);
    json_free(ctx);
    json_t *ac = json_obj();
    json_set_str(ac, "instructions", instr ? instr : "");
    free(instr);
    ai_context_t c = {.system_prompt = sys, .messages = wire, .tools = json_len(tools) ? tools : NULL};
    ai_stream_opts_t o = a->agent->base_opts;
    char *key = app_api_key_for(m);
    o.api_key = key;
    app_omit_demoted_opts(a, m, &o); /* side requests over the history send it as the live turns do (omp 69f22a4733) */
    o.max_tokens = MIN((int64_t)floor(0.8 * (double)reserve_tokens()), MAX_SUMMARY_TOKENS);
    compaction_effort(a, m, &o);
    /* Claude 5.6 cuts a summary off, or omits it, below 16K output tokens (64K at xhigh and max); the provider adds the
     * effort's thinking allowance (4K at low, 32K at xhigh and max) to this cap (omp 1810e9cf95) */
    if (str_eq(m->api, "anthropic-messages"))
        o.max_tokens = MAX(o.max_tokens, o.reasoning == EFFORT_XHIGH || o.reasoning == EFFORT_MAX ? 32000 : 12000);
    o.disable_reasoning = false;
    o.session_id = a->agent->session_id;
    o.provider_session_state = true;
    o.metadata = (json_t *)app_session_metadata(a, m->provider);
    o.cancel = cancel_ptr(a);
    o.on_payload = NULL;
    o.cursor_exec = NULL;
    o.tool_choice = NULL;
    o.anthropic_compaction = ac;
    json_t *resp = ai_complete(m, &c, &o);
    journal(a, resp);
    json_free(ac);
    json_free(sys);
    json_free(tools);
    json_free(wire);
    free(key);
    const char *stop = json_get_str(resp, "stopReason");
    const json_t *payload = json_get_obj(resp, "providerPayload");
    bool ok = false;
    r->status = (int)json_get_int(resp, "errorStatus", 0);
    if (str_eq(stop, "aborted") || cancelled(a)) *err = xstrdup("Compaction cancelled");
    else if (str_eq(stop, "error")) {
        const char *em = json_get_str(resp, "errorMessage");
        *err = xasprintf("Anthropic compaction failed: %s", em ? em : "unknown error");
    } else if (!str_eq(json_get_str(json_get_obj(resp, "stopDetails"), "type"), "compaction") ||
               !str_eq(json_get_str(payload, "type"), "anthropicCompaction") || !json_get_str(payload, "content") ||
               !json_get_str(payload, "signature")) {
        const char *sd = json_get_str(json_get_obj(resp, "stopDetails"), "type");
        *err = str_eq(sd, "compaction") ? xstrdup("Anthropic compaction returned no signed summary")
                                        : xasprintf("Anthropic compaction response carried no compaction block (stop reason: %s)",
                                                    sd ? sd : stop ? stop : "unknown");
    } else {
        ok = true;
        free(r->summary);
        r->summary = xstrdup(json_get_str(payload, "content"));
        free(r->first_kept);
        r->first_kept = xstrdup(first_kept);
        json_t *keep = json_obj();
        json_set_str(keep, "provider", m->provider);
        json_set_str(keep, "content", json_get_str(payload, "content"));
        json_set_str(keep, "signature", json_get_str(payload, "signature"));
        if (json_is_arr(json_get(payload, "toolChanges"))) json_set(keep, "toolChanges", json_clone(json_get(payload, "toolChanges")));
        json_set_bool(keep, "exactTail", true);
        json_set_str(keep, "model", json_get_str(resp, "model") ? json_get_str(resp, "model") : m->id);
        json_set_int(keep, "usedTokens", usage_prompt_tokens(json_get_obj(resp, "usage")));
        if (!r->preserve) r->preserve = json_obj();
        json_set(r->preserve, "anthropicCompaction", keep);
    }
    json_free(resp);
    return ok;
}

/* OpenAI Responses /responses/compact (requestOpenAiRemoteCompaction) over the whole history, built as a live turn
 * builds it (buildLiveRemoteContext, omp c36aff7a90): the previous summary leads as the live context renders it (its
 * replacement history rides in its payload), the request-time transform adds the date/cwd reminder, and the live
 * system prompt is the instructions, so the request shares the main loop's cached prefix */
static bool openai_compact(app_t *a, const ai_model_t *m, const prep_t *p, result_t *r, char **err) {
    json_t *msgs = json_arr();
    const json_t *x;
    if (p->prev && json_get_str(p->prev, "summary")) {
        json_t *sm = summary_message(json_get_str(p->prev, "summary"), json_get_str(p->prev, "method"));
        const json_t *oa = json_get_obj(json_get_obj(p->prev, "preserveData"), "openaiRemoteCompaction");
        if (oa && str_eq(json_get_str(oa, "provider"), m->provider) && json_is_arr(json_get(oa, "replacementHistory"))) {
            json_t *pl = json_obj();
            json_set_str(pl, "type", "openaiResponsesHistory");
            json_set_str(pl, "provider", m->provider);
            json_set(pl, "items", json_clone(json_get(oa, "replacementHistory")));
            json_set(sm, "providerPayload", pl);
        }
        json_push(msgs, sm);
    }
    json_arr_foreach(p->summarize, i, x) json_push(msgs, json_clone(x));
    json_arr_foreach(p->prefix, i, x) json_push(msgs, json_clone(x));
    json_arr_foreach(p->recent, i, x) json_push(msgs, json_clone(x));
    json_t *tx = a->agent->hooks.transform_context ? a->agent->hooks.transform_context(a->agent->hooks.ud, a->agent, msgs) : NULL;
    if (tx) {
        json_free(msgs);
        msgs = tx;
    }
    json_t *replayed = persist_replay_prefix(a->persist, msgs, json_len(msgs), m);
    if (replayed) {
        json_free(msgs);
        msgs = replayed;
    }
    char *instr = live_system_prompt(a);
    if (!*instr) {
        free(instr);
        instr = load_prompt("summarization-system");
    }
    /* defused as a normal turn sends it, so the request shares that turn's cached prefix (omp 18e6b939a0) */
    pthread_mutex_lock(&a->agent->mu);
    json_t *tools = agent_request_tools(a->agent);
    pthread_mutex_unlock(&a->agent->mu);
    char *edit_tool = agent_request_edit_payload_tool(a->agent, tools);
    json_t *sys = json_arr();
    json_push_str(sys, instr);
    ai_context_t live = {.system_prompt = sys, .messages = msgs, .tools = json_len(tools) ? tools : NULL,
                         .edit_payload_tool = edit_tool},
                 wire;
    md_wire_t *dw = md_wire_defuse(m, &live, &wire);
    char *key = app_api_key_for(m);
    json_t *out = ai_openai_remote_compact(m, key, wire.messages, NULL, json_sv(json_at(wire.system_prompt, 0)),
                                           a->agent->session_id, cancel_ptr(a), err, &r->status);
    md_wire_free(dw);
    free(key);
    free(edit_tool);
    json_free(sys);
    json_free(tools);
    free(instr);
    json_free(msgs);
    if (!out) return false;
    if (json_get(out, "usageMessage")) journal(a, json_get(out, "usageMessage"));
    json_t *keep = json_obj();
    json_set_str(keep, "provider", m->provider);
    json_set(keep, "replacementHistory", json_take(out, "replacementHistory"));
    json_set(keep, "compactionItem", json_take(out, "compactionItem"));
    json_free(out);
    if (!r->preserve) r->preserve = json_obj();
    json_set(r->preserve, "openaiRemoteCompaction", keep);
    free(r->summary);
    r->summary = xstrdup(REMOTE_SUMMARY);
    return true;
}

/* compact(): the summary for `prep` on `m` (remote when the method is remote and the model supports it) */
static bool compact_with(app_t *a, const ai_model_t *m, prep_t *p, const char *instructions, bool remote, result_t *r,
                         char **err) {
    memset(r, 0, sizeof *r);
    r->first_kept = xstrdup(p->first_kept);
    r->tokens_before = p->tokens_before;
    tl_purpose = remote ? "compaction:remote" : "compaction:soft";
    bool used_remote = false, native = false;
    const char *prev = p->prev ? json_get_str(p->prev, "summary") : NULL;
    if (remote && settings_bool("compaction.remoteEnabled", true)) {
        if (openai_v1(m)) {
            if (openai_compact(a, m, p, r, err)) used_remote = true;
            else if (cancelled(a)) return false;
            else native = true;
        }
        if (!used_remote && anthropic_native(m)) {
            free(*err);
            *err = NULL;
            if (anthropic_compact(a, m, p, instructions, r, err)) {
                used_remote = true;
                native = false;
            } else if (cancelled(a)) return false;
            else native = true;
        }
        if (!used_remote && native) {
            r->native_error = true;
            return false;
        }
        free(*err);
        *err = NULL;
    }
    char *summary = NULL;
    bool anthropic = r->preserve && json_get(r->preserve, "anthropicCompaction");
    if (anthropic) summary = xstrdup(r->summary);
    else if (used_remote) summary = xstrdup(REMOTE_SUMMARY);
    else if (p->split && json_len(p->prefix)) {
        char *hist = json_len(p->summarize) || prev ? generate_summary(a, m, p->summarize, instructions, prev, err)
                                                    : xstrdup("No prior history.");
        if (!hist) return false;
        char *tp = turn_prefix_summary(a, m, p->prefix, err);
        if (!tp) {
            free(hist);
            return false;
        }
        summary = xasprintf("%s\n\n---\n\n**Turn Context (split turn):**\n\n%s", hist, tp);
        free(hist), free(tp);
    } else if (json_len(p->summarize)) {
        summary = generate_summary(a, m, p->summarize, instructions, prev, err);
        if (!summary) return false;
    } else summary = xstrdup(prev ? prev : "No prior history.");
    free(r->short_summary);
    r->short_summary = used_remote ? xstrdup("Remote compaction") : short_summary(a, m, p->recent, summary);
    if (cancelled(a)) {
        free(summary);
        *err = xstrdup("Compaction cancelled");
        return false;
    }
    json_t *rf = NULL, *mf = NULL;
    char *full = branchsum_upsert_files(summary, p->ops, &rf, &mf);
    if (anthropic) {
        /* the replayed block stays byte-identical; the file lists travel beside it */
        json_t *rf2 = NULL, *mf2 = NULL;
        char *files = branchsum_upsert_files("", p->ops, &rf2, &mf2);
        if (*files) json_set_str(json_get(r->preserve, "anthropicCompaction"), "filesText", files);
        free(files);
        json_free(rf2), json_free(mf2);
    }
    free(summary);
    free(r->summary);
    r->summary = full;
    r->details = json_obj();
    json_set(r->details, "readFiles", rf);
    json_set(r->details, "modifiedFiles", mf);
    return true;
}

static bool auth_failure(const result_t *r, const char *err) {
    return r->status == 401 || r->status == 403 || (err && (strstr(err, "credentials") || strstr(err, "No API key")));
}

/* runAutoCompaction's per-candidate retry (omp 1ac5127d05): a transient, usage-limit or retry-after failure of
 * candidate `c` is retried under the provider retry settings (retry.enabled / maxRetries / baseDelayMs / maxDelayMs),
 * after base·2^attempt (at least the provider's own hint). A failure whose input cannot fit, an auth failure or a
 * timeout is not; neither is a native failure whose transport retried already (Anthropic Messages): the next method
 * gets it at once (#21885). With another candidate a wait over 30 s moves on instead; the last waits within
 * retry.maxDelayMs (0 = uncapped). True after the wait, false when the caller moves on. */
static bool auto_retry_wait(app_t *a, const ai_model_t *c, const result_t *res, const char *err, int attempt, bool more) {
    if (!settings_bool("retry.enabled", true) || attempt >= settings_int("retry.maxRetries", 10)) return false;
    if (res->native_error && str_eq(c->api, "anthropic-messages")) return false;
    uint32_t id = aie_classify_text(err, res->status, c->api, c->provider);
    if (aie_is(id, AIE_AUTH_FAILED) || aie_is(id, AIE_TIMEOUT) || aie_is(id, AIE_CONTEXT_OVERFLOW)) return false;
    int64_t hint = app_retry_after_ms(err);
    if (hint < 0 && !aie_is(id, AIE_TRANSIENT) && !aie_is(id, AIE_USAGE_LIMIT)) return false;
    double delay = (double)settings_int("retry.baseDelayMs", 500) * pow(2, attempt);
    if (hint >= 0 && (double)hint > delay) delay = (double)hint;
    int64_t max_delay = settings_int("retry.maxDelayMs", 5 * 60 * 1000);
    double cap = more ? 30000.0 : max_delay > 0 ? (double)max_delay : INFINITY;
    if (delay > cap) {
        LOGW("Auto-compaction retry delay too long, advancing fallback delayMs=%.0f model=%s/%s", delay, c->provider, c->id);
        return false;
    }
    LOGW("Auto-compaction failed, retrying attempt=%d delayMs=%.0f error=%s model=%s/%s", attempt + 1, delay, err ? err : "",
         c->provider, c->id);
    if (aie_is(id, AIE_USAGE_LIMIT)) app_usage_reset_wait(c->provider, now_ms() + (int64_t)delay, cancel_ptr(a));
    else
        for (int64_t end = mono_ms() + (int64_t)delay; mono_ms() < end && !cancelled(a);) sleep_ms(50);
    return !cancelled(a);
}

/* #compactWithFallbackModel / the auto candidate loop: every candidate with credentials in order. The auto loop
 * (`any_error_falls_through`) retries each candidate as auto_retry_wait decides. */
static bool compact_candidates(app_t *a, prep_t *p, const char *instructions, bool remote, bool any_error_falls_through,
                               result_t *r, char **err) {
    mr_pool_t cands = {0};
    app_compaction_candidates(a, &cands);
    bool ok = false, tried = false;
    char *native_err = NULL;
    const char *native_provider = NULL;
    int native_status = 0, last_status = 0;
    for (size_t i = 0; i < cands.n && !ok; i++) {
        const ai_model_t *c = cands.v[i];
        if (remote && !remote_endpoint_set() && a->model && !live_native(c, a->model)) continue;
        char *key = app_api_key_for(c);
        bool keyed = key && *key;
        free(key);
        if (!keyed && !catalog_provider_keyless(c->provider)) continue;
        if (native_err && (!str_eq(c->provider, native_provider) || !cmp_remote_supported(c))) break;
        tried = true;
        free(*err);
        *err = NULL;
        result_t tmp;
        bool done;
        for (int attempt = 0; !(done = compact_with(a, c, p, instructions, remote, &tmp, err)) && any_error_falls_through &&
                              !cancelled(a) && auto_retry_wait(a, c, &tmp, *err, attempt, i + 1 < cands.n);
             attempt++) {
            result_free(&tmp);
            free(*err);
            *err = NULL;
        }
        if (done) {
            *r = tmp;
            ok = true;
            break;
        }
        if (cancelled(a)) {
            result_free(&tmp);
            break;
        }
        if (tmp.native_error) {
            if (!native_err) {
                native_err = *err ? xstrdup(*err) : xstrdup("Remote compaction failed");
                native_provider = c->provider;
                native_status = tmp.status;
            }
            result_free(&tmp);
            continue;
        }
        last_status = tmp.status;
        bool auth = auth_failure(&tmp, *err);
        result_free(&tmp);
        if (auth || any_error_falls_through) continue;
        break;
    }
    if (!ok) { /* the failure the caller classifies: a native one wins, as its error does */
        r->native_error = native_err != NULL;
        r->status = native_err ? native_status : last_status;
    }
    if (!ok && native_err) {
        free(*err);
        *err = native_err;
        native_err = NULL;
    }
    free(native_err);
    if (!ok && !*err) {
        const ai_model_t *m = a->model;
        *err = !tried && m ? xasprintf("Compaction requires usable credentials for %s/%s. Configure %s credentials or assign an "
                                       "authenticated fallback role such as modelRoles.smol.",
                                       m->provider, m->id, m->provider)
                           : xstrdup("Compaction failed: no available model");
    }
    mr_pool_free(&cands);
    return ok;
}

/* #projectCompactionContextTokens: the context a pending compaction entry would rebuild on the current branch */
static int64_t project_after(app_t *a, const prep_t *p, const result_t *r, const char *method) {
    UNUSED(p);
    json_t *path = a->session && a->session->leaf_id ? session_path_to(a->session, a->session->leaf_id) : json_arr();
    json_t *e = json_obj();
    json_set_str(e, "type", "compaction");
    json_set_str(e, "id", "projection");
    json_set_str(e, "summary", r->summary ? r->summary : "");
    json_set_str(e, "firstKeptEntryId", r->first_kept ? r->first_kept : "");
    if (method) json_set_str(e, "method", method);
    if (r->replay_through) json_set_str(e, "providerReplayThroughEntryId", r->replay_through);
    if (r->preserve) json_set(e, "preserveData", json_clone(r->preserve));
    json_push(path, e);
    session_context_t sc;
    session_build_context_for(path, &sc);
    int64_t n = 0;
    const json_t *m;
    json_arr_foreach(sc.messages, i, m) {
        const json_t *pl = json_get_obj(m, "providerPayload");
        if (str_eq(json_get_str(pl, "type"), "openaiResponsesHistory")) {
            char *d = json_dump(json_get(pl, "items"), 0);
            n += text_tokens(d);
            free(d);
        } else n += cmp_message_tokens(m);
    }
    session_context_free(&sc);
    json_free(path);
    return n + nonmessage_tokens(a);
}

static int64_t branch_tokens(app_t *a) {
    session_context_t sc; /* as the active model reads it */
    session_build_context_as(a->session, a->model ? a->model->provider : NULL, a->model ? a->model->api : NULL, &sc);
    int64_t n = messages_tokens(sc.messages);
    session_context_free(&sc);
    return n + nonmessage_tokens(a);
}

/* #commitCompactionEntry */
static void commit(app_t *a, const prep_t *p, const result_t *r, const char *method) {
    /* a committed compaction starts a new cycle: failed methods get a fresh try */
    free(a->failed_spec_key);
    a->failed_spec_key = NULL;
    session_compaction_t c = {.summary = r->summary,
                              .short_summary = r->short_summary,
                              .first_kept_id = r->first_kept,
                              .method = method,
                              .replay_through_id = r->replay_through,
                              .tokens_before = r->tokens_before,
                              .tokens_after = project_after(a, p, r, method),
                              .details = r->details,
                              .preserve_data = r->preserve};
    session_append_compaction_ex(a->session, &c);
    app_reload_context(a);
    a->last_context_tokens = 0;
    a->plan_reference_sent = false;
    advisor_reset(a->advisor);
}

/* ---------- events ---------- */

static const char *action_of(const char *method) {
    return str_eq(method, "remote") ? "remote" : str_eq(method, "snapcompact") ? "snapcompact" : str_eq(method, "handoff") ? "handoff"
                                                                                : str_eq(method, "shake") ? "shake" : "context-full";
}

static const char *reason_name(cmp_reason_t r) {
    return r == CMP_OVERFLOW ? "overflow" : r == CMP_IDLE ? "idle" : r == CMP_INCOMPLETE ? "incomplete" : "threshold";
}

static void emit(app_t *a, const char *type, json_t *ev) {
    json_t *o = json_obj();
    json_set_str(o, "type", type);
    const char *k;
    json_t *v;
    json_obj_foreach(ev, i, k, v) json_set(o, k, json_clone(v));
    json_free(ev);
    char *s = json_dump(o, 0);
    json_free(o);
    app_notice(a, type, "%s", s);
    free(s);
}

static void emit_start(app_t *a, cmp_reason_t reason, const char *action) {
    json_t *e = json_obj();
    json_set_str(e, "reason", reason_name(reason));
    json_set_str(e, "action", action);
    emit(a, "auto_compaction_start", e);
}

/* outcome: "aborted" | "skipped" | "error" | "ok"; result: the compaction result or NULL */
static void emit_end(app_t *a, const char *action, const char *outcome, const char *message, bool will_retry,
                     const result_t *r) {
    json_t *e = json_obj();
    json_set_str(e, "action", action);
    if (r) {
        json_t *res = json_obj();
        json_set_str(res, "summary", r->summary ? r->summary : "");
        if (r->short_summary) json_set_str(res, "shortSummary", r->short_summary);
        json_set_str(res, "firstKeptEntryId", r->first_kept ? r->first_kept : "");
        json_set_int(res, "tokensBefore", r->tokens_before);
        if (r->details) json_set(res, "details", json_clone(r->details));
        json_set(e, "result", res);
    }
    json_set_bool(e, "aborted", str_eq(outcome, "aborted"));
    json_set_bool(e, "willRetry", will_retry);
    if (str_eq(outcome, "skipped")) json_set_bool(e, "skipped", true);
    else if (str_eq(outcome, "error") && strcmp(action, "shake") == 0) json_set_bool(e, "skipped", false);
    if (message) json_set_str(e, "errorMessage", message);
    emit(a, "auto_compaction_end", e);
}

/* ---------- shake ---------- */

typedef struct {
    int64_t protect, min_savings, fence_min;
    bool protect_artifact_reads;
    const char *boundary; /* latest compaction firstKeptEntryId */
} shake_cfg_t;

static const shake_cfg_t DEFAULT_SHAKE = {16000, 4000, 400, true, NULL};
static const shake_cfg_t AGGRESSIVE_SHAKE = {4000, 0, 400, false, NULL};
static const shake_cfg_t RESCUE_SHAKE = {0, 0, 400, true, NULL};

typedef struct {
    bool tool;      /* whole tool result, else a block region */
    bool thinking;  /* every thinking block of an assistant turn, dropped whole without a placeholder */
    int blocks;     /* thinking: blocks removed with it */
    json_t *entry;  /* borrowed session entry */
    int block;      /* content index, -1 for string content */
    size_t start, end;
    int64_t tokens;
    char *text;
    const char *label;
} region_t;

typedef VEC(region_t) regions_t;

static void regions_free(regions_t *r) {
    for (size_t i = 0; i < r->n; i++) free(r->v[i].text);
    vec_free(r);
}

/* branch entries root..leaf (borrowed from the session) */
typedef VEC(json_t *) entvec_t;

static void branch_entries(app_t *a, entvec_t *out) {
    entvec_t rev = {0};
    for (const char *id = a->session->leaf_id; id;) {
        json_t *e = session_get(a->session, id);
        if (!e || rev.n > 1000000) break;
        vec_push(&rev, e);
        id = json_get_str(e, "parentId");
    }
    for (size_t i = rev.n; i-- > 0;) vec_push(out, rev.v[i]);
    vec_free(&rev);
}

static const char *latest_kept_boundary(json_t **ents, size_t n) {
    for (size_t i = n; i-- > 0;)
        if (str_eq(json_get_str(ents[i], "type"), "compaction")) return json_get_str(ents[i], "firstKeptEntryId");
    return NULL;
}

static const json_t *find_call(json_t **ents, size_t n, const char *id) {
    const json_t *found = NULL;
    for (size_t i = 0; i < n && id; i++) {
        const json_t *m = json_get(ents[i], "message"), *b;
        if (!str_eq(json_get_str(ents[i], "type"), "message") || !str_eq(json_get_str(m, "role"), "assistant")) continue;
        json_arr_foreach(json_get_arr(m, "content"), k, b) if (str_eq(json_get_str(b, "type"), "toolCall") &&
                                                                str_eq(json_get_str(b, "id"), id)) found = b;
    }
    return found;
}

static const char *read_path(const json_t *result, const json_t *call) {
    if (!str_eq(json_get_str(result, "toolName"), "read") || !str_eq(json_get_str(call, "name"), "read")) return NULL;
    return json_get_str(json_get(call, "arguments"), "path");
}

/* isProtectedToolResult with BASE_PROTECTED_TOOLS (loaded skills, and `ask` answers, the user's own words: a model that
 * loses one asks for the same decision again) and local://N.log spill recovery reads */
static bool protected_result(const json_t *result, const json_t *call, bool artifact_reads) {
    const char *tool = json_get_str(result, "toolName");
    if (str_eq(tool, "skill") || str_eq(tool, "ask")) return true;
    const char *p = read_path(result, call);
    if (p && str_starts(p, "skill://")) return true;
    if (!artifact_reads) return false;
    if (p && artifacts_parse_spill_url(p) >= 0) return true;
    const json_t *src = json_get_obj(json_get_obj(json_get_obj(result, "details"), "meta"), "source");
    return str_eq(json_get_str(src, "type"), "internal") && artifacts_parse_spill_url(json_get_str(src, "value")) >= 0;
}

static bool opening_xml(const char *line, size_t len, char *tag, size_t tagcap) {
    if (len < 3 || line[0] != '<' || line[len - 1] != '>') return false;
    size_t i = 1;
    while (i < len - 1 && (islower((unsigned char)line[i]) || line[i] == '_' || line[i] == '-')) i++;
    if (i == 1) return false;
    size_t tl = i - 1;
    if (i < len - 1) {
        if (!isspace((unsigned char)line[i])) return false;
        for (size_t k = i; k < len - 1; k++)
            if (line[k] == '>') return false;
    }
    if (tl >= tagcap) return false;
    memcpy(tag, line + 1, tl);
    tag[tl] = 0;
    return true;
}

static bool closing_xml(const char *line, size_t len, char *tag, size_t tagcap) {
    if (len < 4 || line[0] != '<' || line[1] != '/' || line[len - 1] != '>') return false;
    size_t tl = len - 3;
    for (size_t k = 2; k < len - 1; k++)
        if (!(islower((unsigned char)line[k]) || line[k] == '_' || line[k] == '-')) return false;
    if (tl >= tagcap) return false;
    memcpy(tag, line + 2, tl);
    tag[tl] = 0;
    return true;
}

static int cmp_range(const void *x, const void *y) {
    const size_t *a = x, *b = y;
    return a[0] < b[0] ? -1 : a[0] > b[0];
}

size_t cmp_block_ranges(const char *text, size_t **out) {
    VEC(size_t) r = {0};
    bool in_fence = false;
    size_t fence_start = 0, xml_start = 0;
    strvec_t stack = {0};
    bool xml_open = false;
    size_t len = strlen(text), ls = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i != len && text[i] != '\n') continue;
        const char *line = text + ls;
        size_t ll = i - ls;
        size_t lead = 0;
        while (lead < ll && isspace((unsigned char)line[lead])) lead++;
        const char *ts = line + lead;
        size_t tl = ll - lead;
        if ((tl >= 3 && !strncmp(ts, "```", 3)) || (tl >= 3 && !strncmp(ts, "~~~", 3))) {
            if (!in_fence) {
                in_fence = true;
                fence_start = ls;
            } else {
                in_fence = false;
                vec_push(&r, fence_start);
                vec_push(&r, i);
            }
            ls = i + 1;
            continue;
        }
        if (!in_fence) {
            char tag[128];
            if (lead == 0 && opening_xml(ts, tl, tag, sizeof tag)) {
                if (!stack.n) {
                    xml_start = ls;
                    xml_open = true;
                }
                strvec_push(&stack, tag);
            } else if (closing_xml(ts, tl, tag, sizeof tag) && stack.n && !strcmp(stack.v[stack.n - 1], tag)) {
                free(stack.v[--stack.n]);
                if (!stack.n && xml_open) {
                    vec_push(&r, xml_start);
                    vec_push(&r, i);
                    xml_open = false;
                }
            }
        }
        ls = i + 1;
    }
    strvec_free(&stack);
    size_t n = r.n / 2;
    xqsort(r.v, n, 2 * sizeof(size_t), cmp_range);
    /* mergeRanges: drop ranges overlapping an earlier kept one */
    size_t *kept = xcalloc(n ? 2 * n : 2, sizeof *kept), k = 0;
    size_t last_end = 0;
    bool any = false;
    for (size_t i = 0; i < n; i++) {
        if (any && r.v[2 * i] < last_end) continue;
        kept[2 * k] = r.v[2 * i];
        kept[2 * k + 1] = r.v[2 * i + 1];
        last_end = r.v[2 * i + 1];
        any = true;
        k++;
    }
    vec_free(&r);
    *out = kept;
    return k;
}

static void push_blocks(region_t base, const char *text, const shake_cfg_t *cfg, regions_t *out) {
    size_t *rg = NULL;
    size_t n = cmp_block_ranges(text, &rg);
    for (size_t i = 0; i < n; i++) {
        if (rg[2 * i + 1] <= rg[2 * i]) continue;
        char *slice = xstrndup(text + rg[2 * i], rg[2 * i + 1] - rg[2 * i]);
        int64_t t = text_tokens(slice);
        if (t < cfg->fence_min) {
            free(slice);
            continue;
        }
        region_t r = base;
        r.start = rg[2 * i];
        r.end = rg[2 * i + 1];
        r.tokens = t;
        r.text = slice;
        vec_push(out, r);
    }
    free(rg);
}

static void scan_content(json_t *entry, const json_t *content, const char *label, const shake_cfg_t *cfg, regions_t *out) {
    region_t base = {.entry = entry, .label = label};
    if (json_is_str(content)) {
        base.block = -1;
        push_blocks(base, json_sv(content), cfg, out);
        return;
    }
    const json_t *b;
    json_arr_foreach(content, i, b) if (str_eq(json_get_str(b, "type"), "text") && json_get_str(b, "text")) {
        base.block = (int)i;
        push_blocks(base, json_get_str(b, "text"), cfg, out);
    }
}

static int64_t entry_tokens(const json_t *e) {
    const char *t = json_get_str(e, "type");
    if (str_eq(t, "message")) return cmp_message_tokens(json_get(e, "message"));
    if (str_eq(t, "custom_message")) {
        json_t *m = json_obj();
        json_set(m, "content", json_clone(json_get(e, "content")));
        int64_t n = cmp_message_tokens(m);
        json_free(m);
        return n;
    }
    return 0;
}

/* stripThinking */
static json_t *strip_thinking(const json_t *content) {
    json_t *kept = json_arr(), *b;
    json_arr_foreach(json_is_arr(content) ? content : NULL, i, b) {
        const char *t = json_get_str(b, "type");
        if (!str_eq(t, "thinking") && !str_eq(t, "redactedThinking")) json_push(kept, json_clone(b));
    }
    return kept;
}

/* pushThinkingRegion: an older turn's reasoning, elided whole (signed reasoning cannot be rewritten in place) and saved
 * to the artifact; the tokens are what the next request stops sending (#thinkingSavings: omc replays no provider-native
 * history, so every dropped block counts). 0 tokens (signed empty thinking): it only goes along with another rewrite of
 * the same turn, whose original text its signature may cover */
static void push_thinking(json_t *e, json_t *m, regions_t *out) {
    sb_t texts = SB_INIT;
    int blocks = 0;
    const json_t *b;
    json_arr_foreach(json_get_arr(m, "content"), i, b) {
        const char *t = json_get_str(b, "type");
        const char *tx = NULL;
        if (str_eq(t, "thinking")) tx = json_get_str(b, "thinking");
        else if (str_eq(t, "redactedThinking")) tx = "[redacted thinking]";
        else continue;
        blocks++;
        if (tx && *tx) sb_appendf(&texts, "%s%s", texts.len ? "\n\n" : "", tx);
    }
    if (!blocks) {
        sb_free(&texts);
        return;
    }
    json_t *stripped = json_clone(m);
    json_set(stripped, "content", strip_thinking(json_get(m, "content")));
    int64_t saved = MAX(0, cmp_message_tokens(m) - cmp_message_tokens(stripped));
    json_free(stripped);
    region_t r = {.thinking = true, .blocks = blocks, .entry = e, .tokens = saved, .label = "thinking"};
    r.text = sb_detach(&texts);
    vec_push(out, r);
}

/* collectShakeRegions */
static void collect_regions(json_t **ents, size_t n, const shake_cfg_t *cfg, regions_t *out) {
    size_t boundary = 0;
    if (cfg->boundary)
        for (size_t i = 0; i < n; i++)
            if (str_eq(json_get_str(ents[i], "id"), cfg->boundary)) boundary = i;
    /* tokens of the entries after each one, from the boundary on: history before it is neither sent nor shaken, and
     * on a long session it outweighs the live context many times over (omp dbac5f2603) */
    int64_t *after = xcalloc(n ? n : 1, sizeof *after), acc = 0;
    for (size_t i = n; i-- > boundary;) {
        after[i] = acc;
        acc += entry_tokens(ents[i]);
    }
    for (size_t i = boundary; i < n; i++) {
        json_t *e = ents[i];
        const char *t = json_get_str(e, "type");
        json_t *m = json_get(e, "message");
        bool is_result = str_eq(t, "message") && str_eq(json_get_str(m, "role"), "toolResult");
        bool useless = is_result && json_get_bool(m, "useless", false) && !json_get_bool(m, "isError", false);
        if (!useless && after[i] < cfg->protect) continue;
        if (is_result) {
            if (json_get(m, "prunedAt")) continue;
            if (protected_result(m, find_call(ents, n, json_get_str(m, "toolCallId")), cfg->protect_artifact_reads)) continue;
            sb_t txt = SB_INIT;
            bool any = false;
            const json_t *b;
            json_arr_foreach(json_get_arr(m, "content"), k, b) {
                const char *tx = json_get_str(b, "text");
                if (!str_eq(json_get_str(b, "type"), "text") || !tx || !*tx) continue;
                if (any) sb_putc(&txt, '\n');
                sb_append(&txt, tx);
                any = true;
            }
            if (!any) {
                sb_free(&txt);
                continue;
            }
            region_t r = {.tool = true, .entry = e, .tokens = text_tokens(sb_cstr(&txt)), .label = json_get_str(m, "toolName")};
            /* replacing a result no larger than its placeholder only grows context (omp d59ab9dba4) */
            if (r.tokens <= PLACEHOLDER_TOKEN_ESTIMATE) {
                sb_free(&txt);
                continue;
            }
            r.text = sb_detach(&txt);
            if (!r.label) r.label = "tool";
            vec_push(out, r);
            continue;
        }
        if (str_eq(t, "message")) {
            const char *role = json_get_str(m, "role");
            if (str_eq(role, "assistant")) {
                /* reasoning leads its turn, so its region precedes the turn's text regions (omp 276b053c4c) */
                push_thinking(e, m, out);
                const json_t *b;
                json_arr_foreach(json_get_arr(m, "content"), k, b) if (str_eq(json_get_str(b, "type"), "text") && json_get_str(b, "text")) {
                    region_t base = {.entry = e, .block = (int)k, .label = "assistant"};
                    push_blocks(base, json_get_str(b, "text"), cfg, out);
                }
            } else if (str_eq(role, "user") || str_eq(role, "developer"))
                scan_content(e, json_get(m, "content"), str_eq(role, "user") ? "user" : "developer", cfg, out);
        } else if (str_eq(t, "custom_message")) {
            scan_content(e, json_get(e, "content"), json_get_str(e, "customType") ? json_get_str(e, "customType") : "custom", cfg, out);
        }
    }
    free(after);
    int64_t savings = 0;
    for (size_t i = 0; i < out->n; i++) savings += out->v[i].thinking ? out->v[i].tokens : MAX(0, out->v[i].tokens - PLACEHOLDER_TOKEN_ESTIMATE);
    if (savings < cfg->min_savings) {
        regions_free(out);
        memset(out, 0, sizeof *out);
    }
    /* a turn's thinking region precedes its text regions: one that frees nothing stays only ahead of those */
    size_t k = 0;
    for (size_t i = 0; i < out->n; i++) {
        region_t *r = &out->v[i];
        if (r->thinking && !r->tokens && !(i + 1 < out->n && out->v[i + 1].entry == r->entry)) free(r->text);
        else out->v[k++] = *r;
    }
    out->n = k;
}

static char *placeholder(const region_t *r, size_t index, const char *artifact) {
    if (artifact)
        return xasprintf("[shaken ~%lld tokens \xe2\x80\x94 recover: local://%s.log (region %zu)]", (long long)r->tokens, artifact, index + 1);
    return xasprintf("[shaken ~%lld tokens]", (long long)r->tokens);
}

static int shake_elide_locked(app_t *a, const shake_cfg_t *cfg_in, bool require_artifact, bool tool_results_only, app_shake_result_t *res);

/* shake("elide"): returns -1 when a required artifact could not be saved. */
/* plans on the model's view and appends its delta under the session lock, so the branch cannot move in between */
static int shake_elide(app_t *a, const shake_cfg_t *cfg_in, bool require_artifact, bool tool_results_only, app_shake_result_t *res) {
    session_lock(a->session);
    int rc = shake_elide_locked(a, cfg_in, require_artifact, tool_results_only, res);
    session_unlock(a->session);
    return rc;
}

/* the model's view of the branch: session entries (cloned) with the shake deltas applied (getModelBranchView) */
static json_t *model_branch(app_t *a, entvec_t *out) {
    json_t *path = a->session->leaf_id ? session_path_to(a->session, a->session->leaf_id) : json_arr(), *e;
    shake_project_branch(path);
    json_arr_foreach(path, i, e) vec_push(out, e);
    return path;
}

/* #commitShake: the pass becomes a shake-delta entry that edits only the model's view of its ancestors (the transcript
 * keeps the original messages), then the live context is rebuilt from that view */
static void commit_shake(app_t *a, json_t *ops, const app_shake_result_t *res, int64_t tokens_before) {
    json_t *d = json_obj();
    json_set_int(d, "at", now_ms());
    json_set(d, "ops", ops);
    json_t *mk = json_obj();
    json_set_str(mk, "method", "shake");
    json_set_str(mk, "trigger", "shake");
    json_set_int(mk, "tokensBefore", tokens_before);
    json_set_int(mk, "tokensFreed", res->tokens_freed);
    json_set(d, "marker", mk);
    session_append_custom(a->session, SHAKE_DELTA_TYPE, d);
    app_reload_context(a);
    advisor_reset(a->advisor);
}

static json_t *edit_op(const char *kind, const json_t *entry) {
    json_t *op = json_obj();
    json_set_str(op, "entryId", json_get_str(entry, "id"));
    json_set_str(op, "kind", kind);
    return op;
}

/* shakePlanDelta's replacement fields, in its key order */
static json_t *replace_op(const json_t *entry, const char *replacement, const char *kind) {
    json_t *op = json_obj();
    json_set_str(op, "entryId", json_get_str(entry, "id"));
    json_set_str(op, "level", "elide");
    json_set_str(op, "replacement", replacement);
    json_set_int(op, "replacementTokens", text_tokens(replacement));
    json_set_str(op, "kind", kind);
    return op;
}

static int shake_elide_locked(app_t *a, const shake_cfg_t *cfg_in, bool require_artifact, bool tool_results_only, app_shake_result_t *res) {
    entvec_t ents = {0};
    json_t *view = model_branch(a, &ents);
    shake_cfg_t cfg = *cfg_in;
    cfg.boundary = latest_kept_boundary(ents.v, ents.n);
    regions_t regions = {0};
    collect_regions(ents.v, ents.n, &cfg, &regions);
    if (tool_results_only) {
        size_t k = 0;
        for (size_t i = 0; i < regions.n; i++) {
            if (regions.v[i].tool) regions.v[k++] = regions.v[i];
            else free(regions.v[i].text);
        }
        regions.n = k;
    }
    if (!regions.n) {
        regions_free(&regions);
        vec_free(&ents);
        json_free(view);
        return 0;
    }
    /* artifact offload */
    sb_t art = SB_INIT;
    for (size_t i = 0; i < regions.n; i++)
        sb_appendf(&art, "%s### region %zu (%s, ~%lld tok)\n\n%s\n", i ? "\n" : "", i + 1, regions.v[i].label,
                   (long long)regions.v[i].tokens, regions.v[i].text);
    char *artifact = a->env && a->env->artifacts ? artifacts_save(a->env->artifacts, "shake", sb_cstr(&art), art.len) : NULL;
    sb_free(&art);
    if (require_artifact && !artifact) {
        regions_free(&regions);
        vec_free(&ents);
        json_free(view);
        return -1;
    }
    int64_t before = stored_context_tokens(a);
    json_t *ops = json_arr();
    int64_t orig = 0, repl = 0;
    for (size_t i = 0; i < regions.n; i++) {
        region_t *r = &regions.v[i];
        if (r->thinking) { /* thinking leaves no placeholder */
            json_push(ops, edit_op("thinking", r->entry));
            orig += r->tokens;
            res->thinking_dropped += r->blocks;
            continue;
        }
        char *ph = placeholder(r, i, artifact);
        orig += r->tokens;
        repl += text_tokens(ph);
        json_t *m = json_get(r->entry, "message");
        if (r->tool) {
            json_t *op = replace_op(r->entry, ph, "toolResult");
            json_set_str(op, "toolCallId", json_get_str(m, "toolCallId"));
            json_set(op, "digest", json_str_own(shake_result_digest(json_get_arr(m, "content"))));
            json_push(ops, op);
            res->tool_results_dropped++;
        } else {
            json_t *owner = str_eq(json_get_str(r->entry, "type"), "message") ? m : r->entry;
            json_t *c = json_get(owner, "content");
            const char *text = r->block < 0 ? json_sv(c) : json_get_str(json_at(c, (size_t)r->block), "text");
            json_t *op = replace_op(r->entry, ph, "block");
            json_set_int(op, "blockIndex", r->block);
            json_set_int(op, "start", (int64_t)shake_utf16_len(text, r->start));
            json_set_int(op, "end", (int64_t)shake_utf16_len(text, r->end));
            json_set_int(op, "tokens", r->tokens);
            json_set(op, "digest", json_str_own(shake_digest(text + r->start, r->end - r->start)));
            json_push(ops, op);
            res->blocks_dropped++;
        }
        free(ph);
    }
    res->tokens_freed = MAX(0, orig - repl);
    free(artifact);
    regions_free(&regions);
    vec_free(&ents);
    json_free(view);
    commit_shake(a, ops, res, before);
    return 1;
}

static void shake_blocks_locked(app_t *a, app_shake_result_t *r);

void app_shake(app_t *a, const char *mode, app_shake_result_t *r) {
    memset(r, 0, sizeof *r);
    r->mode = str_eq(mode, "images") ? "images" : str_eq(mode, "thinking") ? "thinking" : "elide";
    if (!a->session) return;
    if (!a->compacting) cmp_clear_failure(a); /* the user made room */
    if (!strcmp(r->mode, "elide")) {
        shake_elide(a, &AGGRESSIVE_SHAKE, false, false, r);
        return;
    }
    session_lock(a->session); /* the branch view must not move under the pass (see shake_elide) */
    shake_blocks_locked(a, r);
    session_unlock(a->session);
}

/* /shake images | thinking: what each message would lose, counted on the model's view */
static void shake_blocks_locked(app_t *a, app_shake_result_t *r) {
    entvec_t ents = {0};
    json_t *view = model_branch(a, &ents);
    bool images = !strcmp(r->mode, "images");
    int64_t before_all = stored_context_tokens(a);
    json_t *ops = json_arr();
    for (size_t i = 0; i < ents.n; i++) {
        json_t *e = ents.v[i];
        const char *type = json_get_str(e, "type");
        json_t *owner = str_eq(type, "message") ? json_get(e, "message") : str_eq(type, "custom_message") && images ? e : NULL;
        if (!owner || !json_is_arr(json_get(owner, "content"))) continue;
        if (!images && !str_eq(json_get_str(owner, "role"), "assistant")) continue;
        int64_t before = cmp_message_tokens(owner);
        json_t *b, *kept = json_arr();
        int dropped = 0;
        json_arr_foreach(json_get_arr(owner, "content"), k, b) {
            const char *bt = json_get_str(b, "type");
            bool drop = images ? str_eq(bt, "image") : (str_eq(bt, "thinking") || str_eq(bt, "redactedThinking"));
            if (drop) dropped++;
            else json_push(kept, json_clone(b));
        }
        if (!dropped) {
            json_free(kept);
            continue;
        }
        if (images && !json_len(kept)) json_push(kept, text_block("[image removed]"));
        json_set(owner, "content", kept); /* the view is a copy */
        r->tokens_freed += MAX(0, before - cmp_message_tokens(owner));
        json_push(ops, edit_op(images ? "images" : "thinking", e));
        if (images) r->images_dropped += dropped;
        else r->thinking_dropped += dropped;
    }
    vec_free(&ents);
    json_free(view);
    if (r->images_dropped + r->thinking_dropped == 0) {
        r->tokens_freed = 0;
        json_free(ops);
        return;
    }
    commit_shake(a, ops, r, before_all);
}

/* shake-types.ts formatShakeSummary */
char *app_shake_summary(const app_shake_result_t *r) {
    if (!strcmp(r->mode, "images")) {
        int n = r->images_dropped;
        return n == 0 ? xstrdup("No images in the model context.") : xasprintf("Dropped %d image%s from the model context.", n, n == 1 ? "" : "s");
    }
    if (!strcmp(r->mode, "thinking")) {
        int n = r->thinking_dropped;
        if (n == 0) return xstrdup("No thinking blocks in the model context.");
        char *freed = r->tokens_freed > 0 ? xasprintf(" (~%lld tokens freed)", (long long)r->tokens_freed) : xstrdup("");
        char *s = xasprintf("Dropped %d thinking block%s from the model context%s.", n, n == 1 ? "" : "s", freed);
        free(freed);
        return s;
    }
    sb_t b = SB_INIT;
    if (r->tool_results_dropped > 0) sb_appendf(&b, "%d tool result%s", r->tool_results_dropped, r->tool_results_dropped == 1 ? "" : "s");
    if (r->blocks_dropped > 0) sb_appendf(&b, "%s%d block%s", b.len ? " + " : "", r->blocks_dropped, r->blocks_dropped == 1 ? "" : "s");
    if (r->thinking_dropped > 0)
        sb_appendf(&b, "%s%d thinking block%s", b.len ? " + " : "", r->thinking_dropped, r->thinking_dropped == 1 ? "" : "s");
    if (!b.len) {
        sb_free(&b);
        return xstrdup("Nothing to shake.");
    }
    char *s = xasprintf("Shook %s (~%lld tokens freed).", sb_cstr(&b), (long long)r->tokens_freed);
    sb_free(&b);
    return s;
}

/* ---------- handoff ---------- */

typedef struct {
    json_t *sys, *tools, *wire;
    char *sid, *main_sid;
} handoff_req_t;

static void handoff_req_free(handoff_req_t *h) {
    if (h->sid) anth_threads_release_session(h->sid);
    json_free(h->sys);
    json_free(h->tools);
    json_free(h->wire);
    free(h->sid);
    free(h->main_sid);
    memset(h, 0, sizeof *h);
}

/* the handoff request built through the live turn's pipeline (context hooks run on the calling thread) */
static bool handoff_build(app_t *a, const char *focus, handoff_req_t *h, char **err) {
    memset(h, 0, sizeof *h);
    const ai_model_t *model = a->model;
    if (!model) {
        *err = xstrdup("No model selected for handoff");
        return false;
    }
    char *key = app_api_key_for(model);
    bool keyed = key && *key;
    free(key);
    if (!keyed && !catalog_provider_keyless(model->provider)) {
        *err = xasprintf("No API key for %s", model->provider);
        return false;
    }
    json_t *ctx = json_obj();
    if (focus && *focus) json_set_str(ctx, "additionalFocus", focus);
    char *prompt = prompt_render("agent/compaction/prompts/handoff-document.md", ctx);
    json_free(ctx);
    pthread_mutex_lock(&a->agent->mu);
    json_t *msgs = json_clone(a->agent->messages);
    if (tl_bridge) { /* a bridge summarizes what preceded the pending tool call */
        ssize_t pi = pending_tool_call(msgs, self_message);
        while (pi >= 0 && json_len(msgs) > (size_t)pi) json_free(json_arr_remove(msgs, json_len(msgs) - 1));
    }
    h->sys = json_clone(a->agent->system_prompt);
    h->tools = agent_request_tools(a->agent);
    h->main_sid = a->agent->session_id ? xstrdup(a->agent->session_id) : NULL;
    pthread_mutex_unlock(&a->agent->mu);
    json_t *um = user_text(prompt ? prompt : "", "agent");
    json_set_bool(um, PERSIST_SIDE_START_KEY, true);
    json_push(msgs, um);
    free(prompt);
    json_t *tx = a->agent->hooks.transform_context ? a->agent->hooks.transform_context(a->agent->hooks.ud, a->agent, msgs) : NULL;
    json_t *px = persist_replay_side(a->persist, tx ? tx : msgs, model, h->main_sid);
    if (px) {
        json_free(tx);
        tx = px;
    }
    json_t *snap = tx ? tx : msgs;
    app_prepare_images(a, snap, model, h->sys, h->tools);
    h->wire = ai_transform_messages(snap, model);
    json_free(tx);
    json_free(msgs);
    char *rid = short_id();
    h->sid = xasprintf("%s:side:%s", h->main_sid ? h->main_sid : "", rid);
    free(rid);
    return true;
}

/* JS line terminators (\n, \r, U+2028, U+2029): the ^/$ boundaries of a multiline regex */
static size_t js_line_term(const char *p) {
    if (*p == '\n' || *p == '\r') return 1;
    if ((unsigned char)p[0] == 0xE2 && (unsigned char)p[1] == 0x80 && ((unsigned char)p[2] == 0xA8 || (unsigned char)p[2] == 0xA9))
        return 3;
    return 0;
}

bool cmp_handoff_has_goal(const char *text) {
    for (const char *line = text; line && *line;) {
        if (str_starts(line, "## Goal")) {
            const char *p = line + 7;
            while (*p == ' ' || *p == '\t') p++;
            if (!*p || js_line_term(p)) return true; /* `\r?$`: a \r is a line end itself */
        }
        const char *q = line;
        while (*q && !js_line_term(q)) q++;
        line = *q ? q + js_line_term(q) : NULL;
    }
    return false;
}

/* output-budget.ts MIN_FITTED_OUTPUT_TOKENS (the smallest output cap a request asks for) and OUTPUT_FIT_HEADWAY_TOKENS (the
 * per-request framing no message count sees) */
#define MIN_FITTED_OUTPUT_TOKENS 1024
#define OUTPUT_FIT_HEADWAY_TOKENS 64

/* countContextOverrun: the local prompt count of a prepared request when it leaves `m` no room for the smallest output the
 * transport asks for, else 0 (also for an unknown window). No usage anchor is trusted and no tokenizer margin is added, so
 * only a clear overrun counts; encrypted reasoning is not counted, and counting stops at the first message past the
 * window, so the count is a floor. */
static int64_t context_overrun(const ai_model_t *m, const json_t *sys, const json_t *tools, const json_t *msgs) {
    if (!m || m->context_window <= 0) return 0;
    int64_t budget = m->context_window - OUTPUT_FIT_HEADWAY_TOKENS - MIN_FITTED_OUTPUT_TOKENS, tokens = 0;
    const json_t *x;
    json_arr_foreach(sys, i, x) tokens += text_tokens(json_is_str(x) ? json_sv(x) : NULL);
    json_arr_foreach(tools, i, x) {
        char *params = json_dump(json_get(x, "parameters"), 0);
        tokens += text_tokens(json_get_str(x, "name")) + text_tokens(json_get_str(x, "description")) + text_tokens(params);
        free(params);
    }
    json_arr_foreach(msgs, i, x) {
        if (tokens > budget) break;
        tokens += cmp_message_tokens(x);
    }
    return tokens > budget ? tokens : 0;
}

/* compaction.handoffTimeoutSeconds: a wall-clock limit on one handoff generation. The request watches a private flag
 * that mirrors the caller's cancel and is also raised when the deadline passes; a fired deadline is a failure, not a
 * cancel, so automatic maintenance moves on to its next method (omp 74d0c63d35). */
typedef struct {
    volatile sig_atomic_t flag;
    volatile sig_atomic_t *source;
    int64_t deadline_ms;
    bool done, fired;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t th;
} handoff_deadline_t;

static void *handoff_deadline_main(void *arg) {
    handoff_deadline_t *d = arg;
    pthread_mutex_lock(&d->mu);
    while (!d->done) {
        if (d->source && *d->source) d->flag = 1;
        if (now_ms() >= d->deadline_ms) {
            d->fired = true;
            d->flag = 1;
        }
        if (d->flag) break;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) ts.tv_sec++, ts.tv_nsec -= 1000000000L;
        pthread_cond_timedwait(&d->cv, &d->mu, &ts);
    }
    pthread_mutex_unlock(&d->mu);
    return NULL;
}

static char *js_seconds(double v) {
    return v == floor(v) && fabs(v) < 1e15 ? xasprintf("%lld", (long long)v) : xasprintf("%g", v);
}

#define HANDOFF_TIMED_OUT "Handoff timed out after "

/* SessionHandoff.generateDocument's request: owned text, NULL + *err on failure (*status, may be NULL: its HTTP status);
 * NULL without *err for an empty auto-triggered document */
static char *handoff_exec(app_t *a, handoff_req_t *h, bool auto_triggered, char **err, int *status) {
    const ai_model_t *model = a->model;
    /* generateHandoffFromContext: a handoff reads the whole prepared context, which may have expanded behind a native
     * compaction this model cannot replay; one that cannot fit is refused before the provider is called, so automatic
     * maintenance moves on to its next method (omp 7e27048049, 108af4ea8e) */
    int64_t overrun = context_overrun(model, h->sys, h->tools, h->wire);
    if (overrun) {
        *err = xasprintf("Handoff input does not fit %s/%s: at least %lld prompt tokens leave no room for output in its "
                         "%lld-token window",
                         model->provider, model->id, (long long)overrun, (long long)model->context_window);
        return NULL;
    }
    ai_context_t c = {.system_prompt = h->sys, .messages = h->wire, .tools = json_len(h->tools) ? h->tools : NULL};
    ai_stream_opts_t o = a->agent->base_opts;
    char *key = app_api_key_for(model);
    o.api_key = key;
    app_fill_request_opts(a, &o);
    app_omit_demoted_opts(a, model, &o); /* #sideStreamFn */
    o.session_id = h->sid;
    o.provider_session_state = true;
    o.metadata = (json_t *)app_session_metadata(a, model->provider);
    o.prompt_cache_key = h->main_sid;
    char *fork_key = app_fork_cache_key(a, false);
    app_apply_fork_cache_key(model, fork_key, &o);
    compaction_effort(a, model, &o);
    o.disable_reasoning = false;
    o.cancel = cancel_ptr(a);
    o.on_payload = NULL;
    o.cursor_exec = NULL;
    /* bound the document like a summary: a local server without its own limit would stream forever, and hitting the
     * cap ends with stopReason "length", rejected below (omp 74d0c63d35) */
    o.max_tokens = MAX_SUMMARY_TOKENS;
    double timeout_s = settings_num("compaction.handoffTimeoutSeconds", 0);
    handoff_deadline_t dl = {0};
    bool timed = timeout_s > 0 && isfinite(timeout_s);
    if (timed) {
        dl.source = cancel_ptr(a);
        dl.deadline_ms = now_ms() + (int64_t)(timeout_s * 1000);
        pthread_mutex_init(&dl.mu, NULL);
        pthread_cond_init(&dl.cv, NULL);
        if (pthread_create(&dl.th, NULL, handoff_deadline_main, &dl) == 0) o.cancel = &dl.flag;
        else timed = false;
    }
    json_t *none = json_str("none"), *autoc = json_str("auto");
    o.tool_choice = none;
    json_t *r = ai_complete(model, &c, &o);
    note(a, "compaction:handoff", r);
    const char *em = json_get_str(r, "errorMessage");
    if (str_eq(json_get_str(r, "stopReason"), "error") && json_get_int(r, "errorStatus", 0) == 400 && em &&
        str_istr(em, "tool_choice") && str_istr(em, "auto") && str_istr(em, "supported")) {
        json_free(r);
        o.tool_choice = autoc;
        r = ai_complete(model, &c, &o);
        note(a, "compaction:handoff", r);
    }
    json_free(none), json_free(autoc);
    bool timed_out = false;
    if (timed) {
        pthread_mutex_lock(&dl.mu);
        dl.done = true;
        pthread_cond_broadcast(&dl.cv);
        pthread_mutex_unlock(&dl.mu);
        pthread_join(dl.th, NULL);
        timed_out = dl.fired && !cancelled(a);
        pthread_mutex_destroy(&dl.mu);
        pthread_cond_destroy(&dl.cv);
    }
    char *text = NULL;
    const char *stop = json_get_str(r, "stopReason");
    if (cancelled(a)) *err = xstrdup("Handoff cancelled");
    else if (timed_out) {
        /* an aborted stream returns its partial text; never validate or commit it */
        char *secs = js_seconds(timeout_s);
        *err = xasprintf(HANDOFF_TIMED_OUT "%ss (compaction.handoffTimeoutSeconds)", secs);
        free(secs);
    } else if (str_eq(stop, "aborted")) *err = xstrdup("Handoff cancelled");
    else if (str_eq(stop, "error") || !r) {
        em = json_get_str(r, "errorMessage");
        *err = xasprintf("Handoff generation failed: %s", em && *em ? em : "Unknown error");
        if (status) *status = (int)json_get_int(r, "errorStatus", 0);
    } else if (str_eq(stop, "length")) {
        *err = xstrdup("Handoff generation failed: model output ended incomplete (stopReason: length)");
    } else {
        text = joined_text(r);
        char *t = str_trim(text);
        /* a document needs a Goal heading line (`/^## Goal[ \t]*\r?$/m`, text before it allowed: omp ad5bcde746), or
         * it would replace the user's goal; an automatic handoff advances to the next compaction method */
        const char *failure = !*t ? "no content" : !cmp_handoff_has_goal(text) ? "an invalid document" : NULL;
        free(t);
        if (failure) {
            LOGW("Handoff generation produced %s", failure);
            free(text);
            text = NULL;
            if (!auto_triggered) *err = xasprintf("Handoff generation produced %s", failure);
        }
    }
    json_free(r);
    free(key);
    free(fork_key);
    if (text && auto_triggered && settings_bool("compaction.handoffSaveToDisk", false) && a->env && a->env->artifacts &&
        artifacts_dir(a->env->artifacts)) {
        /* handoff-<ISO timestamp with : and . as -> .md in the session artifacts dir */
        char *iso = iso8601_now();
        for (char *q = iso; *q; q++)
            if (*q == ':' || *q == '.') *q = '-';
        char *path = xasprintf("%s/handoff-%s.md", artifacts_dir(a->env->artifacts), iso);
        char *body = xasprintf("%s\n", text);
        if (fs_write(path, body, strlen(body)) != 0) LOGW("Failed to save handoff document to disk: %s", path);
        free(body), free(path), free(iso);
    }
    return text;
}

static char *handoff_document(app_t *a, const char *focus, bool auto_triggered, char **err) {
    handoff_req_t h;
    if (!handoff_build(a, focus, &h, err)) return NULL;
    char *doc = handoff_exec(a, &h, auto_triggered, err, NULL);
    handoff_req_free(&h);
    return doc;
}

/* handoffSummaryFromDocument */
static void handoff_result(const prep_t *p, const char *doc, result_t *r) {
    memset(r, 0, sizeof *r);
    json_t *rf = NULL, *mf = NULL;
    r->summary = branchsum_upsert_files(doc, p->ops, &rf, &mf);
    r->details = json_obj();
    json_set(r->details, "readFiles", rf);
    json_set(r->details, "modifiedFiles", mf);
    r->first_kept = xstrdup(p->first_kept);
    r->tokens_before = p->tokens_before;
}

/* ---------- background handoff (compact(focus, {mode: "handoff"})) ---------- */

/* A background compaction prepares its summary against a branch snapshot without interrupting the live turn,
 * then applies at a safe boundary: between tool turns (cmp_mid_turn), when the run ends (cmp_after_turn), or once
 * the session is idle (the caller's idle hook). Messages appended meanwhile stay after the summary verbatim. */
static ssize_t branch_index(json_t **ents, size_t n, const char *id);

enum { BG_GENERATING, BG_READY, BG_APPLIED, BG_FAILED };

struct cmp_bg {
    int state;
    volatile sig_atomic_t cancel;
    prep_t prep;
    result_t result;
    char *snapshot_leaf;
    char *err;
};

static pthread_mutex_t g_bg_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_bg_cv = PTHREAD_COND_INITIALIZER;

/* the commit check of SessionMaintenance.compact: the snapshot is still on the active branch, no newer
 * compaction or reset superseded it, and the kept tail starts inside it */
static bool bg_snapshot_valid(app_t *a, const struct cmp_bg *bg) {
    if (a->compacting) return false;
    entvec_t ents = {0};
    branch_entries(a, &ents);
    ssize_t leaf = branch_index(ents.v, ents.n, bg->snapshot_leaf);
    ssize_t kept = branch_index(ents.v, ents.n, bg->result.first_kept);
    bool ok = leaf >= 0 && kept >= 0 && kept <= leaf;
    for (size_t i = (size_t)(leaf + 1); ok && i < ents.n; i++) {
        const char *t = json_get_str(ents.v[i], "type");
        if (str_eq(t, "compaction") || str_eq(t, "reset_boundary")) ok = false;
    }
    vec_free(&ents);
    return ok;
}

bool cmp_bg_apply(app_t *a) {
    pthread_mutex_lock(&g_bg_mu);
    struct cmp_bg *bg = a->cmp_bg;
    if (!bg || bg->state != BG_READY) {
        pthread_mutex_unlock(&g_bg_mu);
        return false;
    }
    bool applied = false;
    if (bg->cancel) {
        bg->state = BG_FAILED;
        bg->err = xstrdup("Compaction cancelled");
    } else if (!bg_snapshot_valid(a, bg)) {
        bg->state = BG_FAILED;
        bg->err = xstrdup("Conversation changed while compacting; discarded the summary");
    } else {
        commit(a, &bg->prep, &bg->result, "handoff");
        bg->state = BG_APPLIED;
        applied = true;
    }
    pthread_cond_broadcast(&g_bg_cv);
    pthread_mutex_unlock(&g_bg_mu);
    return applied;
}

bool cmp_bg_active(app_t *a) {
    pthread_mutex_lock(&g_bg_mu);
    bool on = a->cmp_bg != NULL;
    pthread_mutex_unlock(&g_bg_mu);
    return on;
}

bool cmp_bg_abort(app_t *a) {
    pthread_mutex_lock(&g_bg_mu);
    struct cmp_bg *bg = a->cmp_bg;
    if (bg) {
        bg->cancel = 1;
        if (bg->state == BG_READY) {
            bg->state = BG_FAILED;
            bg->err = xstrdup("Compaction cancelled");
        }
        pthread_cond_broadcast(&g_bg_cv);
    }
    pthread_mutex_unlock(&g_bg_mu);
    return bg != NULL;
}

/* without a caller hook the session is idle when no run holds the agent (print mode, text slash commands) */
static bool bg_idle_default(app_t *a, void *ud) {
    UNUSED(ud);
    return !agent_is_running(a->agent) && cmp_bg_apply(a);
}

int app_handoff_background(app_t *a, const char *focus, bool (*idle_commit)(app_t *, void *), void *ud, char **err) {
    *err = NULL;
    if (!a->model) {
        *err = xstrdup("No model selected");
        return -1;
    }
    pthread_mutex_lock(&g_bg_mu);
    if (a->cmp_bg || a->compacting) {
        pthread_mutex_unlock(&g_bg_mu);
        *err = xstrdup("Compaction already in progress");
        return -1;
    }
    struct cmp_bg *bg = xcalloc(1, sizeof *bg);
    bg->state = BG_GENERATING;
    a->cmp_bg = bg;
    pthread_mutex_unlock(&g_bg_mu);
    volatile sig_atomic_t *prev_cancel = tl_cancel;
    tl_cancel = &bg->cancel;
    dcr_set_side_thread(true); /* the turn that writes the session may still be running */
    int rc = -1;
    handoff_req_t h;
    memset(&h, 0, sizeof h);
    int pr = prepare(a, a->model, &bg->prep);
    char *leaf = a->session ? session_leaf_dup(a->session) : NULL;
    if (pr || !leaf) {
        *err = xstrdup(pr == 1 ? "Already compacted" : "Nothing to compact (session too small)");
        free(leaf);
        goto done;
    }
    bg->snapshot_leaf = leaf;
    if (!handoff_build(a, focus, &h, err)) goto done;
    char *doc = handoff_exec(a, &h, false, err, NULL);
    handoff_req_free(&h);
    if (!doc) {
        if (bg->cancel) {
            free(*err);
            *err = xstrdup("Compaction cancelled");
        }
        goto done;
    }
    pthread_mutex_lock(&g_bg_mu);
    handoff_result(&bg->prep, doc, &bg->result);
    free(doc);
    if (bg->cancel) {
        bg->state = BG_FAILED;
        bg->err = xstrdup("Compaction cancelled");
    } else bg->state = BG_READY;
    pthread_mutex_unlock(&g_bg_mu);
    /* #waitForCompactionBoundary: a turn boundary applies it, or the idle hook once no run holds the session */
    for (;;) {
        pthread_mutex_lock(&g_bg_mu);
        int st = bg->state;
        pthread_mutex_unlock(&g_bg_mu);
        if (st != BG_READY) break;
        if ((idle_commit ? idle_commit : bg_idle_default)(a, ud)) break;
        pthread_mutex_lock(&g_bg_mu);
        if (bg->state == BG_READY) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 200 * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&g_bg_cv, &g_bg_mu, &ts);
        }
        pthread_mutex_unlock(&g_bg_mu);
    }
    pthread_mutex_lock(&g_bg_mu);
    if (bg->state == BG_APPLIED) rc = 0;
    else if (bg->err) *err = xstrdup(bg->err);
    else *err = xstrdup("Compaction failed");
    pthread_mutex_unlock(&g_bg_mu);
done:
    tl_cancel = prev_cancel;
    pthread_mutex_lock(&g_bg_mu);
    a->cmp_bg = NULL;
    pthread_mutex_unlock(&g_bg_mu);
    prep_free(&bg->prep);
    result_free(&bg->result);
    free(bg->snapshot_leaf);
    free(bg->err);
    free(bg);
    return rc;
}

/* ---------- manual ---------- */

/* SessionMaintenance.overrunsNativeCompaction: `reader` cannot replay the OpenAI-native compaction the active model
 * reads, nor hold the history behind it (omp e5014b6962, dce1b54a61) */
bool cmp_overruns_native(app_t *a, const ai_model_t *reader) {
    const ai_model_t *m = a->model;
    if (!m || !reader || !a->session) return false;
    const char *id = session_readable_compaction(a->session, m->provider, m->api);
    const json_t *e = id ? session_get(a->session, id) : NULL;
    if (!e || session_compaction_readable(e, reader->provider, reader->api)) return false;
    return !cmp_context_fits_model(a, reader, NULL);
}

/* SessionMaintenance.compact: manual /compact over the (mode-overridden) method order */
static int manual(app_t *a, const char *mode, const char *instructions, char **err) {
    const ai_model_t *model = a->model;
    if (!model) {
        *err = xstrdup("No model selected");
        return -1;
    }
    strvec_t methods = mode_methods(a, mode);
    bool explicit_snap = str_eq(mode, "snapcompact");
    /* a manual pass always compacts: soft summarization runs on any model, so it ends a configured order that omits
     * it; `/compact <mode>` keeps its pinned chain */
    bool pinned = mode && is_method(mode);
    if (!pinned && !strvec_contains(&methods, "soft")) strvec_push(&methods, "soft");
    /* one handoff request by the active model instead of a summary of history the switch target cannot hold, even
     * outside methodOrder */
    bool handoff_for_reader = !pinned && (!mode || !*mode) && cmp_overruns_native(a, a->compact_reader);
    if (handoff_for_reader) {
        strvec_t v = {0};
        strvec_push(&v, "handoff");
        for (size_t i = 0; i < methods.n; i++)
            if (!str_eq(methods.v[i], "handoff")) strvec_push(&v, methods.v[i]);
        strvec_free(&methods);
        methods = v;
    }
    int rc = -1;
    for (size_t idx = 0; idx < methods.n; idx++) {
        const char *m = methods.v[idx];
        /* the next method this pass can run if this one fails */
        bool has_next = false;
        for (size_t k = idx + 1; k < methods.n && !has_next; k++)
            has_next = str_eq(methods.v[k], "soft") || (str_eq(methods.v[k], "remote") && remote_usable(model)) ||
                       (str_eq(methods.v[k], "snapcompact") && explicit_snap);
        if (str_eq(m, "handoff") && handoff_for_reader) {
            prep_t p;
            int pr = prepare(a, model, &p);
            if (pr) {
                *err = xstrdup(pr == 1 ? "Already compacted" : "Nothing to compact (session too small)");
                prep_free(&p);
                break;
            }
            app_notice(a, "info", "Compacting context\xe2\x80\xa6");
            free(*err);
            *err = NULL;
            char *doc = handoff_document(a, instructions, false, err);
            if (doc) {
                result_t r;
                memset(&r, 0, sizeof r);
                handoff_result(&p, doc, &r);
                free(doc);
                commit(a, &p, &r, "handoff");
                result_free(&r);
                prep_free(&p);
                app_notice(a, "info", "Context compacted");
                rc = 0;
                break;
            }
            prep_free(&p);
            if (cancelled(a)) {
                free(*err);
                *err = xstrdup("Compaction cancelled");
                break;
            }
            if (!has_next) break;
            app_notice(a, "warning", "%s compaction failed (%s); trying the next preferred method", m, *err ? *err : "unknown error");
            continue;
        }
        if (str_eq(m, "remote")) {
            if (!remote_usable(model)) continue;
        } else if (str_eq(m, "snapcompact")) {
            /* omc has no snapcompact renderer: an explicit request reports it once, naming the /compact mode of the next
             * manual method (remote or soft); the ladder passes over it */
            if (!explicit_snap) continue;
            const char *fallback = "soft";
            strvec_t order = cmp_method_order(a);
            for (size_t k = 0; k < order.n; k++) {
                if (str_eq(order.v[k], "soft") || (str_eq(order.v[k], "remote") && remote_usable(model))) {
                    fallback = str_eq(order.v[k], "remote") ? "remote" : "soft";
                    break;
                }
            }
            strvec_free(&order);
            if (!model->input_image)
                *err = xasprintf("snapcompact needs a vision-capable model (%s is text-only). Run /compact %s instead.", model->id, fallback);
            else *err = xasprintf("snapcompact is not implemented in omc. Run /compact %s instead.", fallback);
            break;
        } else if (str_eq(m, "shake")) {
            /* runsManually: only `/compact shake`; a progressive elide pass in place, no summary entry */
            if (!str_eq(mode, "shake")) continue;
            app_shake_result_t sr;
            memset(&sr, 0, sizeof sr);
            sr.mode = "elide";
            shake_elide(a, &AGGRESSIVE_SHAKE, false, false, &sr);
            if (cancelled(a)) {
                *err = xstrdup("Compaction cancelled");
                break;
            }
            if (sr.tool_results_dropped + sr.blocks_dropped + sr.thinking_dropped == 0 || sr.tokens_freed == 0) {
                *err = xstrdup("Nothing to shake"); /* ManualCompactionNoOpError */
                break;
            }
            rc = 0;
            break;
        } else if (str_eq(m, "spotlight")) {
            /* omc has no Spotlight client: only an explicit request reports it, the way omp reports a session the
             * service does not serve */
            if (!str_eq(mode, "spotlight")) continue;
            *err = xstrdup("spotlight compaction requires Stencil auth and Spotlight access (unavailable). Run /compact shake instead.");
            break;
        } else if (str_eq(m, "smolscan")) {
            if (!str_eq(mode, "smolscan")) continue;
            *err = xstrdup("smolscan is not implemented in omc. Run /compact soft instead.");
            break;
        } else if (!str_eq(m, "soft")) continue;
        bool remote = str_eq(m, "remote");
        if (remote && !remote_endpoint_set()) {
            mr_pool_t cands = {0};
            app_compaction_candidates(a, &cands);
            bool any = false;
            for (size_t i = 0; i < cands.n && !any; i++) any = live_native(cands.v[i], model);
            mr_pool_free(&cands);
            if (!any) {
                if (!has_next) {
                    *err = xasprintf("remote compaction is unavailable for %s", model->id);
                    break;
                }
                app_notice(a, "warning", "remote compaction is unavailable for %s; trying the next preferred method", model->id);
                continue;
            }
        }
        prep_t p;
        int pr = prepare(a, model, &p);
        if (pr) {
            *err = xstrdup(pr == 1 ? "Already compacted" : "Nothing to compact (session too small)");
            prep_free(&p);
            break;
        }
        app_notice(a, "info", "Compacting context\xe2\x80\xa6");
        result_t r;
        free(*err);
        *err = NULL;
        if (compact_candidates(a, &p, instructions, remote, false, &r, err)) {
            commit(a, &p, &r, m);
            result_free(&r);
            prep_free(&p);
            app_notice(a, "info", "Context compacted");
            free(*err);
            *err = NULL;
            rc = 0;
            break;
        }
        prep_free(&p);
        if (cancelled(a)) {
            free(*err);
            *err = xstrdup("Compaction cancelled");
            break;
        }
        if (!has_next) break; /* the method's own error stands */
        app_notice(a, "warning", "%s compaction failed (%s); trying the next preferred method", m, *err ? *err : "unknown error");
    }
    if (rc != 0 && !*err) *err = xstrdup("No configured compaction method can run manually.");
    strvec_free(&methods);
    return rc;
}

static int app_compact_mode_locked(app_t *a, const char *mode, const char *instructions, char **err) {
    *err = NULL;
    if (str_eq(mode, "handoff")) return app_handoff_background(a, instructions, NULL, NULL, err); /* background mode */
    if (a->compacting) {
        *err = xstrdup("compaction already running");
        return -1;
    }
    spec_cancel(a); /* a manual pass supersedes background speculation */
    clear_failure(a);
    a->compacting = true;
    if (!agent_is_running(a->agent)) a->agent->cancel = 0; /* a stale Esc must not cancel this pass */
    int rc = manual(a, mode, instructions, err);
    a->compacting = false;
    return rc;
}

int app_compact(app_t *a, const char *instructions, char **err) { return app_compact_mode(a, NULL, instructions, err); }

/* ---------- dead-end rescue ---------- */

static char *thousands(int64_t v) {
    char raw[32];
    snprintf(raw, sizeof raw, "%lld", (long long)(v < 0 ? -v : v));
    sb_t b = SB_INIT;
    if (v < 0) sb_putc(&b, '-');
    size_t n = strlen(raw);
    for (size_t i = 0; i < n; i++) {
        if (i && (n - i) % 3 == 0) sb_putc(&b, ',');
        sb_putc(&b, raw[i]);
    }
    return sb_detach(&b);
}

enum { PROGRESS_PREPARE, PROGRESS_HEADROOM, PROGRESS_RETRY_FIT };

/* #compactionCreatedHeadroom / #compactionCreatedRetryFit */
static bool has_progress(app_t *a, int kind) {
    const ai_model_t *m = a->model;
    if (!m || m->context_window <= 0) return true;
    if (kind == PROGRESS_PREPARE) {
        prep_t p;
        bool ok = prepare(a, m, &p) == 0;
        prep_free(&p);
        return ok;
    }
    int64_t stored = stored_context_tokens(a);
    if (kind == PROGRESS_HEADROOM) return stored <= (int64_t)floor((double)threshold_for(m) * RECOVERY_BAND);
    int64_t w = m->context_window;
    int64_t budget = MAX(0, MIN(w - 1, w - budget_reserve(w)));
    return stored <= budget;
}

/* #rescueCompactionDeadEnd: elide inside the kept tail (also after a `shake` method, which spares the recent tail), and
 * drop images, which no artifact keeps, only when that was not enough */
static bool rescue_dead_end(app_t *a, int kind, int *flags) {
    if (cancelled(a)) return false;
    int elided = 0;
    int64_t elided_tokens = 0;
    bool artifact = false;
    app_shake_result_t r;
    memset(&r, 0, sizeof r);
    r.mode = "elide";
    if (shake_elide(a, &RESCUE_SHAKE, false, false, &r) > 0) {
        elided = r.tool_results_dropped + r.blocks_dropped + r.thinking_dropped; /* countShakenItems */
        elided_tokens = r.tokens_freed;
        artifact = a->env && a->env->artifacts && artifacts_dir(a->env->artifacts);
        *flags |= CMP_REWRITTEN;
    }
    if (elided > 0 && has_progress(a, kind)) {
        char *t = thousands(elided_tokens);
        app_notice(a, "info", "Compaction dead-end recovery: elided %d heavy block%s (~%s tokens) to %s so maintenance could make progress.",
                   elided, elided == 1 ? "" : "s", t, artifact ? "an artifact" : "placeholders");
        free(t);
        return true;
    }
    if (cancelled(a)) return false;
    app_shake_result_t ir;
    app_shake(a, "images", &ir);
    if (ir.images_dropped > 0) *flags |= CMP_REWRITTEN;
    if (ir.images_dropped > 0 && has_progress(a, kind)) {
        char *part = NULL;
        if (elided > 0) {
            char *t = thousands(elided_tokens);
            part = xasprintf("elided %d heavy block%s (~%s tokens) to %s and ", elided, elided == 1 ? "" : "s", t,
                             artifact ? "an artifact" : "placeholders");
            free(t);
        }
        app_notice(a, "info", "Compaction dead-end recovery: %sdropped %d attached image%s so maintenance could make progress.",
                   part ? part : "", ir.images_dropped, ir.images_dropped == 1 ? "" : "s");
        free(part);
        return true;
    }
    return false;
}

#define FIXED_CONTEXT_DEAD_END                                                                                                      \
    "Compaction cannot create headroom. The system prompt and always-sent tool schemas alone exceed the recovery band; reduce "      \
    "fixed context or adjust compaction.modelThresholds."

/* #fixedContextExceedsRecoveryBand: the system prompt and tool schemas alone leave a pass nothing to land under */
static bool fixed_context_exceeds_band(app_t *a, const ai_model_t *m) {
    return m && m->context_window > 0 && nonmessage_tokens(a) > (int64_t)floor((double)threshold_for(m) * RECOVERY_BAND);
}

/* #compactionDeadEndWarning (owned) */
static char *dead_end_warning(app_t *a, const char *remedies) {
    if (fixed_context_exceeds_band(a, a->model)) return xstrdup(FIXED_CONTEXT_DEAD_END);
    return xasprintf("Compaction freed too little context to make progress. The most recent turn alone is too large to reduce further; "
                     "%s or switch to a larger-context model.",
                     remedies);
}

/* stamp the dead-end warning on the branch's latest compaction entry (the divider badge) */
static void stamp_warning(app_t *a, const char *warning) {
    entvec_t ents = {0};
    session_lock(a->session); /* edits an entry in place (see shake_elide) */
    branch_entries(a, &ents);
    for (size_t i = ents.n; i-- > 0;)
        if (str_eq(json_get_str(ents.v[i], "type"), "compaction")) {
            json_set_str(ents.v[i], "warning", warning);
            session_rewrite(a->session);
            break;
        }
    session_unlock(a->session);
    vec_free(&ents);
}

/* ---------- async (speculative) compaction ---------- */

#define SPECULATION_LEAD_MIN_TOKENS 8192
#define SPECULATION_LEAD_MAX_TOKENS 32000

/* a bridge speculation's outcome, shared with the cache warmer waiting on it (refcounted under g_ticket_mu) */
typedef struct {
    int refs;
    volatile int state; /* 0 pending, else CMP_BRIDGE_* */
} bridge_ticket_t;
static pthread_mutex_t g_ticket_mu = PTHREAD_MUTEX_INITIALIZER;

static void ticket_release(bridge_ticket_t *t) {
    if (!t) return;
    pthread_mutex_lock(&g_ticket_mu);
    bool last = --t->refs == 0;
    pthread_mutex_unlock(&g_ticket_mu);
    if (last) free(t);
}

struct cmp_spec {
    app_t *a;
    pthread_t th;
    volatile sig_atomic_t cancel;
    volatile int done; /* the thread finished (armed or failed) */
    volatile int accepted; /* a provider billed one of its requests (which read the cached prefix) */
    bool bridge;           /* bridges a long tool call: the armed result commits at the next mid-run boundary */
    bridge_ticket_t *ticket;
    bool armed, joined;
    bool failed;        /* the run failed for a reason a retry would hit again (set by the run's thread) */
    bool latched;       /* failed was taken into app_t.failed_spec_methods */
    char *latch_key;    /* #speculationKey of the session and model when the run started */
    const ai_model_t *latch_model; /* that model (catalog-owned) */
    char *method; /* remote | handoff | soft */
    char *snapshot_leaf;
    int64_t ctx_at_start;
    prep_t prep;
    handoff_req_t hreq;
    result_t result;
};

/* resolveSpeculationLeadTokens */
static int64_t spec_lead(int64_t threshold) {
    return MIN(SPECULATION_LEAD_MAX_TOKENS, MAX(SPECULATION_LEAD_MIN_TOKENS, (int64_t)floor((double)threshold * 0.125)));
}

static bool async_enabled(void) {
    return settings_bool("compaction.enabled", true) && settings_bool("compaction.asyncEnabled", true);
}

static unsigned failed_bit(const char *method) {
    return str_eq(method, "remote") ? CMP_FAILED_REMOTE : str_eq(method, "handoff") ? CMP_FAILED_HANDOFF : 0;
}

/* resolveSpeculationMethod: the first available configured method outside `failed` when it is an LLM one; local methods
 * (shake, snapcompact) are instant and are not speculated. Anthropic-native compaction replays the live
 * turn's transformed prefix, which a background thread cannot rebuild, so it is not speculated in omc. */
static const char *spec_method(app_t *a, unsigned failed) {
    const ai_model_t *m = a->model;
    strvec_t methods = cmp_method_order(a);
    const char *out = NULL;
    for (size_t i = 0; i < methods.n; i++) {
        const char *c = methods.v[i];
        if (failed & failed_bit(c)) continue;
        if (str_eq(c, "remote")) {
            if (!remote_usable(m)) continue;
            out = (remote_endpoint_set() || openai_v1(m)) ? "remote" : NULL;
            break;
        }
        if (str_eq(c, "snapcompact")) {
            if (m && m->input_image) break; /* local: nothing to speculate */
            continue;
        }
        if (str_eq(c, "spotlight")) continue; /* never available in omc (no Stencil access) */
        if (str_eq(c, "handoff") || str_eq(c, "soft")) out = str_eq(c, "handoff") ? "handoff" : "soft";
        break;
    }
    strvec_free(&methods);
    return out;
}

static void spec_settle_ticket(struct cmp_spec *sp) {
    pthread_mutex_lock(&g_ticket_mu);
    if (sp->ticket && !sp->ticket->state)
        sp->ticket->state = sp->armed ? CMP_BRIDGE_ARMED : sp->accepted ? CMP_BRIDGE_FAILED_ACCEPTED : CMP_BRIDGE_FAILED_UNACCEPTED;
    pthread_mutex_unlock(&g_ticket_mu);
}

static void *spec_main(void *arg) {
    struct cmp_spec *sp = arg;
    tl_cancel = &sp->cancel;
    tl_accepted = &sp->accepted;
    tl_purpose = NULL;
    dcr_set_side_thread(true); /* the turn that writes the session may still be running */
    char *err = NULL;
    bool ok, spent = false; /* spent: asking again would fail the same way, whatever the error's class */
    int status = 0;
    if (str_eq(sp->method, "handoff")) {
        char *doc = handoff_exec(sp->a, &sp->hreq, true, &err, &status);
        ok = doc != NULL;
        if (ok) handoff_result(&sp->prep, doc, &sp->result);
        free(doc);
        /* no usable document, or one that outlived compaction.handoffTimeoutSeconds and would run as long again */
        spent = !ok && (!err || str_starts(err, HANDOFF_TIMED_OUT));
    } else {
        ok = compact_candidates(sp->a, &sp->prep, NULL, str_eq(sp->method, "remote"), false, &sp->result, &err);
        status = sp->result.status;
        /* a native failure whose transport already retried (Anthropic Messages), as in the blocking pass */
        spent = !ok && sp->result.native_error && str_eq(sp->latch_model->api, "anthropic-messages");
        if (!ok) result_free(&sp->result);
    }
    /* any other failure but a retriable one (429, 5xx, timeouts, network) keeps the method out until a compaction
     * commits, a native rejection and an endpoint one alike */
    if (!ok && !sp->cancel && failed_bit(sp->method) &&
        (spent || !aie_retriable(aie_classify_text(err, status, sp->latch_model->api, sp->latch_model->provider))))
        sp->failed = true;
    free(err);
    sp->armed = ok && !sp->cancel;
    __atomic_store_n(&sp->done, 1, __ATOMIC_RELEASE);
    spec_settle_ticket(sp);
    return NULL;
}

/* take a settled run's verdict into the session's failed methods */
static void spec_latch(struct cmp_spec *sp) {
    app_t *a = sp->a;
    if (!sp->failed || sp->latched) return;
    if (!str_eq(a->failed_spec_key, sp->latch_key)) {
        free(a->failed_spec_key);
        a->failed_spec_key = xstrdup(sp->latch_key);
        a->failed_spec_methods = 0;
    }
    a->failed_spec_methods |= failed_bit(sp->method);
    sp->latched = true;
}

static void spec_free(struct cmp_spec *sp) {
    if (!sp) return;
    sp->cancel = 1;
    if (!sp->joined) pthread_join(sp->th, NULL);
    spec_latch(sp);
    free(sp->latch_key);
    prep_free(&sp->prep);
    handoff_req_free(&sp->hreq);
    result_free(&sp->result);
    free(sp->method);
    free(sp->snapshot_leaf);
    ticket_release(sp->ticket);
    free(sp);
}

/* cancelSpeculation */
static void spec_cancel(app_t *a) {
    spec_free(a->cmp_spec);
    a->cmp_spec = NULL;
}


static bool spec_done(const struct cmp_spec *sp) { return __atomic_load_n(&sp->done, __ATOMIC_ACQUIRE) != 0; }

/* #speculationKey: the session and model a speculation ran for (owned) */
static char *spec_key(app_t *a, const ai_model_t *m) {
    return xasprintf("%s/%s/%s", a->session ? session_id(a->session) : "", m->provider, m->id);
}

/* #failedSpeculationMethods: the methods whose speculation on `m` already failed for good this cycle (they outlive the
 * run until a compaction commits) */
static unsigned failed_specs(app_t *a, const ai_model_t *m) {
    struct cmp_spec *sp = a->cmp_spec;
    if (sp && spec_done(sp)) spec_latch(sp);
    if (!m || !a->failed_spec_key) return 0;
    char *k = spec_key(a, m);
    bool same = str_eq(k, a->failed_spec_key);
    free(k);
    return same ? a->failed_spec_methods : 0;
}

/* a->cmp_spec is driven from the agent thread's maintenance hooks and, for a bridge compaction, from the cache
 * warmer's thread: one recursive lock serializes them (a hook's blocking pass holds it; the warmer only tries it) */
static pthread_mutex_t g_spec_mu;
static pthread_once_t g_spec_once = PTHREAD_ONCE_INIT;
static void spec_mu_init(void) {
    pthread_mutexattr_t at;
    pthread_mutexattr_init(&at);
    pthread_mutexattr_settype(&at, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_spec_mu, &at);
    pthread_mutexattr_destroy(&at);
}
static void spec_lock(void) {
    pthread_once(&g_spec_once, spec_mu_init);
    pthread_mutex_lock(&g_spec_mu);
}
static bool spec_trylock(void) {
    pthread_once(&g_spec_once, spec_mu_init);
    return pthread_mutex_trylock(&g_spec_mu) == 0;
}
static void spec_unlock(void) { pthread_mutex_unlock(&g_spec_mu); }

int cmp_speculation(app_t *a) {
    static const app_t *seen_app;
    static int seen;
    if (spec_trylock()) {
        const struct cmp_spec *sp = a->cmp_spec;
        seen_app = a;
        seen = !sp ? 0 : !spec_done(sp) ? 1 : sp->armed ? 2 : 0;
        spec_unlock();
    }
    return seen_app == a ? seen : 0;
}

/* #startSpeculationRun: the branch snapshot is prepared here; only the model requests run in the background */
static void spec_start(app_t *a, int64_t ctx, const char *method) {
    struct cmp_spec *sp = xcalloc(1, sizeof *sp);
    sp->a = a;
    sp->bridge = tl_bridge;
    if (prepare(a, a->model, &sp->prep) != 0 || !a->session->leaf_id) {
        prep_free(&sp->prep);
        free(sp);
        return;
    }
    if (str_eq(method, "handoff")) {
        char *focus = prompt_render("agent/compaction/prompts/auto-handoff-threshold-focus.md", NULL), *err = NULL;
        bool ok = handoff_build(a, focus, &sp->hreq, &err);
        free(focus);
        free(err);
        if (!ok) {
            prep_free(&sp->prep);
            free(sp);
            return;
        }
    }
    sp->method = xstrdup(method);
    sp->latch_model = a->model; /* keyed now: the session can switch before the run settles */
    sp->latch_key = spec_key(a, a->model);
    /* a bridge's snapshot ends before the pending tool call: the call and its coming result stay in the kept tail */
    const json_t *last = json_at(sp->prep.path, json_len(sp->prep.path) - 1);
    sp->snapshot_leaf = xstrdup(sp->bridge && json_get_str(last, "id") ? json_get_str(last, "id") : a->session->leaf_id);
    sp->ctx_at_start = ctx;
    if (pthread_create(&sp->th, NULL, spec_main, sp) != 0) {
        prep_free(&sp->prep);
        handoff_req_free(&sp->hreq);
        free(sp->method);
        free(sp->snapshot_leaf);
        free(sp->latch_key);
        free(sp);
        return;
    }
    a->cmp_spec = sp;
}

/* index of an entry id on the current branch (entries borrowed), -1 when absent */
static ssize_t branch_index(json_t **ents, size_t n, const char *id) {
    for (size_t i = 0; id && i < n; i++)
        if (str_eq(json_get_str(ents[i], "id"), id)) return (ssize_t)i;
    return -1;
}

/* #armedSpeculationValid */
static bool spec_valid(app_t *a, struct cmp_spec *sp, int64_t trigger) {
    const ai_model_t *m = a->model;
    if (!m || !sp->armed) return false;
    const json_t *oa = json_get_obj(sp->result.preserve, "openaiRemoteCompaction");
    if (oa && !(str_eq(json_get_str(oa, "provider"), m->provider) && responses_api(m->api) && cmp_remote_supported(m))) return false;
    entvec_t ents = {0};
    branch_entries(a, &ents);
    ssize_t leaf = branch_index(ents.v, ents.n, sp->snapshot_leaf);
    bool ok = leaf >= 0;
    for (size_t i = (size_t)(leaf + 1); ok && i < ents.n; i++) {
        const char *t = json_get_str(ents.v[i], "type");
        if (str_eq(t, "compaction") || str_eq(t, "reset_boundary")) ok = false;
    }
    bool grew = ok && (size_t)leaf + 1 < ents.n;
    bool native_anthropic = json_get(sp->result.preserve, "anthropicCompaction") != NULL;
    if (ok && grew && branch_index(ents.v, ents.n, sp->result.first_kept) < 0 &&
        !(native_anthropic && str_eq(sp->result.first_kept, "")))
        ok = false;
    vec_free(&ents);
    if (!ok) return false;
    free(sp->result.replay_through);
    sp->result.replay_through = (oa || (native_anthropic && grew)) ? xstrdup(sp->snapshot_leaf) : NULL;
    int64_t projected = project_after(a, NULL, &sp->result, sp->method);
    int64_t now = branch_tokens(a);
    int64_t baseline = MAX(MAX(now, sp->ctx_at_start), MAX(sp->result.tokens_before, trigger));
    if (projected >= baseline) return false;
    if (grew && !native_anthropic) {
        int64_t band = (int64_t)floor((double)threshold_for(m) * RECOVERY_BAND);
        if (projected > band) return false;
        int64_t stored = stored_context_tokens(a);
        if (stored > 0 && projected >= stored) return false;
        if (trigger > 0 && projected >= trigger) return false;
    }
    return true;
}

/* #claimArmedSpeculation: an in-flight run is aborted; an armed result is returned when still valid (owned) */
static struct cmp_spec *spec_claim(app_t *a, int64_t trigger) {
    struct cmp_spec *sp = a->cmp_spec;
    if (!sp) return NULL;
    a->cmp_spec = NULL;
    if (!spec_done(sp) || !sp->armed || !settings_bool("compaction.asyncEnabled", true) || !spec_valid(a, sp, trigger)) {
        spec_free(sp);
        return NULL;
    }
    pthread_join(sp->th, NULL);
    sp->joined = true;
    return sp;
}

/* #canAwaitInFlightSpeculation: whether a blocking pass for `method` waits for the background run already writing its
 * summary instead of cancelling and restarting it. A run that could not pass spec_valid once finished is refused: another
 * method or model, a branch it no longer describes, or so much history added since that even an empty summary would not
 * free enough. */
static bool can_await(app_t *a, const struct cmp_spec *sp, const char *method, int64_t trigger) {
    const ai_model_t *m = a->model;
    if (!sp || spec_done(sp) || sp->cancel || !settings_bool("compaction.asyncEnabled", true) || !str_eq(sp->method, method)) return false;
    if (!m || !str_eq(m->provider, sp->latch_model->provider) || !str_eq(m->id, sp->latch_model->id)) return false;
    entvec_t ents = {0};
    branch_entries(a, &ents);
    ssize_t leaf = branch_index(ents.v, ents.n, sp->snapshot_leaf);
    bool ok = leaf >= 0;
    for (size_t i = (size_t)(leaf + 1); ok && i < ents.n; i++) {
        const char *t = json_get_str(ents.v[i], "type");
        if (str_eq(t, "compaction") || str_eq(t, "reset_boundary")) ok = false;
    }
    bool grew = ok && (size_t)leaf + 1 < ents.n;
    if (grew && branch_index(ents.v, ents.n, sp->prep.first_kept) < 0) ok = false;
    vec_free(&ents);
    if (!ok || !grew) return ok;
    result_t least = {.summary = "", .first_kept = sp->prep.first_kept};
    if (str_eq(sp->method, "remote")) { /* replays only what came after the snapshot */
        json_t *oa = json_obj();
        json_set_str(oa, "provider", m->provider);
        json_set(oa, "replacementHistory", json_arr());
        least.preserve = json_obj();
        json_set(least.preserve, "openaiRemoteCompaction", oa);
        least.replay_through = sp->snapshot_leaf;
    }
    int64_t projected = project_after(a, NULL, &least, sp->method), stored = stored_context_tokens(a);
    json_free(least.preserve);
    return projected < branch_tokens(a) && projected <= (int64_t)floor((double)threshold_for(m) * RECOVERY_BAND) &&
           !(stored > 0 && projected >= stored) && !(trigger > 0 && projected >= trigger);
}

/* #compactionKey: what a threshold pass measures against (owned) */
static char *compaction_key(app_t *a) {
    const ai_model_t *m = a->model;
    strvec_t order = cmp_method_order(a);
    sb_t b = SB_INIT;
    sb_appendf(&b, "%u/%s/%s/%s/%lld", a->compaction_epoch, a->session ? session_id(a->session) : "", m ? m->provider : "",
               m ? m->id : "", (long long)threshold_for(m));
    for (size_t i = 0; i < order.n; i++) sb_appendf(&b, "/%s", order.v[i]);
    strvec_free(&order);
    return sb_detach(&b);
}

/* #compactionFailed: the last threshold pass left the context over the ceiling and nothing it measured changed */
static bool compaction_failed(app_t *a) {
    if (!a->failed_compaction_key) return false;
    char *k = compaction_key(a);
    bool same = str_eq(k, a->failed_compaction_key);
    free(k);
    return same;
}

/* clearCompactionFailure: automatic compaction runs again */
static void clear_failure(app_t *a) {
    free(a->failed_compaction_key);
    a->failed_compaction_key = NULL;
    a->compaction_epoch++;
}

/* maybeStartSpeculativeCompaction: inside [threshold - lead, threshold) a background run prepares the summary */
static void spec_maybe_start(app_t *a, int64_t ctx) {
    const ai_model_t *m = a->model;
    if (!m || m->context_window <= 0 || !async_enabled() || a->compacting || !a->session) return;
    int64_t th = threshold_for(m);
    if (compaction_failed(a)) {
        if ((double)ctx > RECOVERY_BAND * (double)th) return;
        clear_failure(a);
    }
    if (ctx >= th || th - ctx > spec_lead(th)) return;
    struct cmp_spec *sp = a->cmp_spec;
    unsigned failed = failed_specs(a, a->model);
    if (sp) {
        if (!spec_done(sp) || sp->bridge) return; /* one run at a time; a bridge result waits for the boundary that commits it */
        if (sp->armed) {
            /* refresh on growth: a fresh cut reclaims more once the kept tail grew past the keep budget */
            int64_t growth = ctx - sp->ctx_at_start;
            int64_t budget = MAX(settings_int("compaction.keepRecentTokens", 20000), SPECULATION_LEAD_MIN_TOKENS);
            if ((growth <= budget || json_get(sp->result.preserve, "anthropicCompaction")) && spec_valid(a, sp, 0)) return;
        }
        spec_cancel(a);
    }
    const char *method = spec_method(a, failed);
    if (method) spec_start(a, ctx, method);
}

/* deferThresholdCompactionToSpeculation: within the grace band above the threshold a live run absorbs the
 * pass; true while deferral is in effect */
static bool spec_defer(app_t *a, int64_t ctx) {
    const ai_model_t *m = a->model;
    if (!m || m->context_window <= 0 || !async_enabled() || a->compacting || !a->session) return false;
    struct cmp_spec *sp = a->cmp_spec;
    const char *method = spec_method(a, failed_specs(a, a->model));
    if (!method) return false;
    int64_t th = threshold_for(m);
    int64_t grace = MIN(th + spec_lead(th), m->context_window - SPECULATION_LEAD_MIN_TOKENS);
    if (ctx >= grace) return false;
    if (sp) {
        if (!spec_done(sp)) return true; /* still summarizing in the background */
        if (sp->armed) {
            if (!spec_valid(a, sp, 0)) {
                spec_cancel(a);
                return false;
            }
            return false; /* ready: the real pass splices it in now */
        }
        spec_cancel(a); /* failed: a fresh run */
    }
    spec_start(a, ctx, method);
    return a->cmp_spec != NULL;
}

/* ---------- automatic ---------- */

static bool method_usable(const char *m, cmp_reason_t reason, const ai_model_t *model) {
    if (str_eq(m, "remote")) return remote_usable(model);
    /* snapcompact and smolscan are not implemented in omc; spotlight needs Stencil access omc never has */
    if (str_eq(m, "snapcompact") || str_eq(m, "smolscan") || str_eq(m, "spotlight")) return false;
    if (str_eq(m, "handoff")) return reason != CMP_OVERFLOW;
    return true;
}

static bool later_usable(const strvec_t *methods, size_t from, cmp_reason_t reason, const ai_model_t *model) {
    for (size_t i = from; i < methods->n; i++)
        if (method_usable(methods->v[i], reason, model)) return true;
    return false;
}

/* drop a trailing failed assistant before a retry (error, or a truncated incomplete turn) */
static void drop_failed_tail(app_t *a, cmp_reason_t reason) {
    pthread_mutex_lock(&a->agent->mu);
    size_t n = json_len(a->agent->messages);
    json_t *last = n ? json_at(a->agent->messages, n - 1) : NULL;
    const char *st = json_get_str(last, "stopReason");
    if (str_eq(json_get_str(last, "role"), "assistant") && (str_eq(st, "error") || (reason == CMP_INCOMPLETE && str_eq(st, "length"))))
        json_free(json_arr_remove(a->agent->messages, n - 1));
    pthread_mutex_unlock(&a->agent->mu);
}

/* #runAutoShake: 0 done, 1 fall back to the next method with *freed the tokens it already trimmed */
static int auto_shake(app_t *a, cmp_reason_t reason, bool will_retry, int64_t trigger, int *flags, int64_t *freed) {
    *freed = 0;
    emit_start(a, reason, "shake");
    app_shake_result_t r;
    memset(&r, 0, sizeof r);
    r.mode = "elide";
    shake_elide(a, &DEFAULT_SHAKE, false, false, &r);
    if (cancelled(a)) {
        emit_end(a, "shake", "aborted", NULL, false, NULL);
        return 0;
    }
    bool reclaimed = r.tool_results_dropped + r.blocks_dropped + r.thinking_dropped > 0;
    bool still_over = false;
    const ai_model_t *m = a->model;
    if (m && m->context_window > 0) {
        int64_t th = threshold_for(m);
        if (trigger > 0) still_over = MAX(0, trigger - r.tokens_freed) > (int64_t)floor((double)th * RECOVERY_BAND);
        else still_over = stored_context_tokens(a) > th;
    }
    if (reason != CMP_IDLE && ((reason == CMP_OVERFLOW && !reclaimed) || still_over)) {
        char *msg = reclaimed ? xasprintf("Auto-shake reclaimed ~%lld tokens but context is still above the threshold; trying the "
                                          "next preferred compaction method.",
                                          (long long)r.tokens_freed)
                              : xstrdup("Auto-shake found nothing eligible to drop; trying the next preferred compaction method.");
        json_t *e = json_obj();
        json_set_str(e, "action", "shake");
        json_set_bool(e, "aborted", false);
        json_set_bool(e, "willRetry", false);
        json_set_bool(e, "skipped", !reclaimed);
        json_set_str(e, "errorMessage", msg);
        emit(a, "auto_compaction_end", e);
        free(msg);
        if (reclaimed) *flags |= CMP_REWRITTEN;
        *freed = r.tokens_freed;
        return 1;
    }
    json_t *e = json_obj();
    json_set_str(e, "action", "shake");
    json_set_bool(e, "aborted", false);
    json_set_bool(e, "willRetry", will_retry);
    json_set_bool(e, "skipped", !reclaimed);
    emit(a, "auto_compaction_end", e);
    if (will_retry) drop_failed_tail(a, reason);
    if (reclaimed) *flags |= CMP_REWRITTEN | CMP_COMMITTED;
    else if (will_retry) *flags |= CMP_COMMITTED;
    return 0;
}

static const char *context_prefix(cmp_reason_t reason) {
    return reason == CMP_OVERFLOW ? "Context overflow recovery failed: " : reason == CMP_INCOMPLETE ? "Incomplete response recovery failed: "
                                                                                                    : "Auto-compaction failed: ";
}

/* #thresholdFixedContextDeadEnd: when the system prompt and tool schemas alone exceed the recovery band, no threshold
 * pass can land under it, and re-running one every turn loops (#18589). Warns once per session. */
static bool threshold_fixed_context_dead_end(app_t *a) {
    if (!fixed_context_exceeds_band(a, a->model)) {
        free(a->fixed_dead_end_session);
        a->fixed_dead_end_session = NULL;
        return false;
    }
    const char *sid = a->session ? session_id(a->session) : NULL;
    if (!sid || !str_eq(a->fixed_dead_end_session, sid)) {
        app_notice(a, "warning", "%s", FIXED_CONTEXT_DEAD_END);
        free(a->fixed_dead_end_session);
        a->fixed_dead_end_session = sid ? xstrdup(sid) : NULL;
    }
    return true;
}

/* set by a mid-turn pass after a failed one: only the local `shake` runs */
static __thread bool tl_shake_only;

static int cmp_auto_locked(app_t *a, cmp_reason_t reason, bool will_retry, int64_t trigger) {
    if (reason != CMP_IDLE && !settings_bool("compaction.enabled", true)) return CMP_NONE;
    if (a->compacting || !a->session) return CMP_NONE;
    /* every threshold caller and strategy goes through here, so the fixed-context gate lives here once */
    /* a competing threshold pass would invalidate the background handoff's snapshot (omp bc5b941da7) */
    if (reason == CMP_THRESHOLD && a->cmp_bg) return CMP_NONE;
    if (reason == CMP_THRESHOLD && threshold_fixed_context_dead_end(a)) return CMP_BLOCKED;
    strvec_t methods = cmp_method_order(a);
    if (!methods.n) {
        strvec_free(&methods);
        return CMP_NONE;
    }
    a->compacting = true;
    if (!agent_is_running(a->agent)) a->agent->cancel = 0;
    int flags = CMP_NONE;
    bool settled = false; /* a method ended the pass; else the order ran out */
    for (size_t idx = 0; idx < methods.n; idx++) {
        const char *m = methods.v[idx];
        /* a claimed bridge result commits under its own method whatever the configured order, with no fallback */
        struct cmp_spec *forced = tl_forced;
        tl_forced = NULL;
        if (!forced && (!method_usable(m, reason, a->model) || (tl_shake_only && !str_eq(m, "shake")))) continue;
        /* re-sending a request that just failed for good only delays the fallback: skipped while a later method can
         * still run */
        if (!forced && a->model && (failed_specs(a, a->model) & failed_bit(m)) && later_usable(&methods, idx + 1, reason, a->model)) {
            LOGD("Skipping compaction method after a failed speculative attempt method=%s model=%s/%s", m, a->model->provider, a->model->id);
            continue;
        }
        /* a native remote pass of history already over the model's window would be rejected: a later method runs
         * (omp 0b9f4e9799; omc has no compaction.remoteEndpoint, which would still be tried) */
        if (!forced && str_eq(m, "remote") && a->model && a->model->context_window > 0 &&
            later_usable(&methods, idx + 1, reason, a->model) && stored_context_tokens(a) > a->model->context_window) {
            LOGD("Skipping native remote compaction of history over the model's window model=%s/%s", a->model->provider, a->model->id);
            continue;
        }
        /* an armed background speculation supplies this pass's summary; one still writing it for the same method is
         * waited for, so reaching the grace cap does not throw away a request already paid for and start it again */
        bool awaited = !forced && can_await(a, a->cmp_spec, m, trigger);
        if (awaited) {
            emit_start(a, reason, action_of(m));
            LOGD("Awaiting in-flight speculative compaction method=%s reason=%s", m, reason_name(reason));
            while (!spec_done(a->cmp_spec) && !cancelled(a)) sleep_ms(20);
            if (cancelled(a)) {
                emit_end(a, action_of(m), "aborted", NULL, false, NULL);
                settled = true;
                break;
            }
        }
        struct cmp_spec *armed = forced ? forced : spec_claim(a, trigger);
        if (awaited && !armed && (failed_specs(a, a->model) & failed_bit(m)) && later_usable(&methods, idx + 1, reason, a->model)) {
            char *msg = xasprintf("Speculative %s compaction failed; trying the next preferred compaction method.", m);
            emit_end(a, action_of(m), "error", msg, false, NULL);
            free(msg);
            continue;
        }
        if (armed) {
            const char *action = action_of(armed->method);
            if (!awaited) emit_start(a, reason, action);
            result_t *r = &armed->result;
            r->tokens_before = MAX(MAX(r->tokens_before, trigger > 0 ? trigger : 0), branch_tokens(a));
            commit(a, &armed->prep, r, armed->method);
            flags |= CMP_REWRITTEN;
            bool progress = true;
            if (will_retry) {
                drop_failed_tail(a, reason);
                progress = has_progress(a, PROGRESS_RETRY_FIT) || rescue_dead_end(a, PROGRESS_RETRY_FIT, &flags);
            } else if (reason != CMP_IDLE) {
                progress = has_progress(a, PROGRESS_HEADROOM) || rescue_dead_end(a, PROGRESS_HEADROOM, &flags);
            }
            char *warning = progress ? NULL : dead_end_warning(a, "clear large tool output");
            if (warning) stamp_warning(a, warning);
            emit_end(a, action, "ok", NULL, will_retry, r);
            if (warning) app_notice(a, "warning", "%s", warning);
            free(warning);
            spec_free(armed);
            flags |= progress ? CMP_COMMITTED : CMP_BLOCKED;
            settled = true;
            break;
        }
        if (str_eq(m, "shake")) {
            int64_t freed;
            if (auto_shake(a, reason, will_retry, trigger, &flags, &freed) == 1) {
                /* the rewritten history's savings count against the threshold trigger figure, so the next method's
                 * recovery-band check sees the chain's combined reduction (omp 969ad96388) */
                if (reason == CMP_THRESHOLD && freed > 0 && trigger > 0) trigger = MAX(0, trigger - freed);
                continue;
            }
            settled = true;
            break;
        }
        const char *action = action_of(m);
        if (!awaited) emit_start(a, reason, action);
        if (!a->model) {
            emit_end(a, action, "skipped", NULL, false, NULL);
            settled = true;
            break;
        }
        prep_t p;
        int pr = prepare(a, a->model, &p);
        if (pr && reason != CMP_IDLE && rescue_dead_end(a, PROGRESS_PREPARE, &flags)) {
            /* dead-end rescue: an oversized kept tail was reduced so the cut can move */
            prep_free(&p);
            pr = prepare(a, a->model, &p);
        }
        if (pr) {
            prep_free(&p);
            emit_end(a, action, "skipped", NULL, false, NULL);
            if (reason != CMP_IDLE) {
                char *w = dead_end_warning(a, "shrink it (e.g. clear large tool output)");
                app_notice(a, "warning", "%s", w);
                free(w);
                flags |= CMP_BLOCKED;
            }
            settled = true;
            break;
        }
        result_t r;
        memset(&r, 0, sizeof r);
        char *err = NULL;
        bool ok;
        if (str_eq(m, "handoff")) {
            char *auto_focus = prompt_render("agent/compaction/prompts/auto-handoff-threshold-focus.md", NULL);
            char *doc = handoff_document(a, auto_focus, true, &err);
            free(auto_focus);
            if (cancelled(a)) {
                free(doc);
                free(err);
                prep_free(&p);
                emit_end(a, action, "aborted", NULL, false, NULL);
                settled = true;
                break;
            }
            if (!doc && !err) {
                prep_free(&p);
                emit_end(a, action, "error", "Auto-handoff returned no document; trying the next preferred compaction method.", false, NULL);
                continue;
            }
            ok = doc != NULL;
            if (ok) handoff_result(&p, doc, &r);
            free(doc);
        } else {
            ok = compact_candidates(a, &p, NULL, str_eq(m, "remote"), true, &r, &err);
        }
        if (!ok) {
            prep_free(&p);
            if (cancelled(a)) {
                free(err);
                emit_end(a, action, "aborted", NULL, false, NULL);
                settled = true;
                break;
            }
            char *msg = xasprintf("%s%s", context_prefix(reason), err ? err : "compaction failed");
            free(err);
            if (idx + 1 < methods.n) {
                char *m2 = xasprintf("%s; trying the next preferred compaction method.", msg);
                emit_end(a, action, "error", m2, false, NULL);
                free(m2);
                free(msg);
                continue;
            }
            emit_end(a, action, "error", msg, false, NULL);
            free(msg);
            break;
        }
        free(err);
        /* #compactionReducesContext */
        int64_t before_branch = branch_tokens(a);
        int64_t effective = MAX(r.tokens_before, trigger > 0 ? trigger : 0);
        int64_t after = project_after(a, &p, &r, m);
        int64_t baseline = MAX(effective, before_branch);
        if (after >= baseline) {
            bool later = later_usable(&methods, idx + 1, reason, a->model);
            char *msg = later ? xasprintf("%s compaction would not reduce context; trying the next preferred compaction method.", action)
                              : xasprintf("%s compaction would not reduce context.", action);
            app_notice(a, "warning", "%s", msg);
            json_t *e = json_obj();
            json_set_str(e, "action", action);
            json_set_bool(e, "aborted", false);
            json_set_bool(e, "willRetry", false);
            json_set_bool(e, "skipped", !later);
            json_set_str(e, "errorMessage", msg);
            emit(a, "auto_compaction_end", e);
            free(msg);
            result_free(&r);
            prep_free(&p);
            if (later) continue;
            break;
        }
        if (after < MAX(effective, before_branch)) r.tokens_before = MAX(effective, before_branch);
        commit(a, &p, &r, m);
        flags |= CMP_REWRITTEN;
        /* post-maintenance progress guard: a retry only has to fit, a threshold pass needs the recovery band */
        bool progress = true;
        if (will_retry) {
            drop_failed_tail(a, reason);
            progress = has_progress(a, PROGRESS_RETRY_FIT) || rescue_dead_end(a, PROGRESS_RETRY_FIT, &flags);
        } else if (reason != CMP_IDLE) {
            progress = has_progress(a, PROGRESS_HEADROOM) || rescue_dead_end(a, PROGRESS_HEADROOM, &flags);
        }
        char *warning = progress ? NULL : dead_end_warning(a, "clear large tool output");
        if (warning) stamp_warning(a, warning);
        emit_end(a, action, "ok", NULL, will_retry, &r);
        if (warning) app_notice(a, "warning", "%s", warning);
        free(warning);
        result_free(&r);
        prep_free(&p);
        if (progress) flags |= CMP_COMMITTED;
        else flags |= CMP_BLOCKED;
        settled = true;
        break;
    }
    if (!settled && reason == CMP_THRESHOLD) flags |= CMP_BLOCKED; /* every method failed, or none could run */
    strvec_free(&methods);
    a->compacting = false;
    return flags;
}

static const char *latest_compaction_id(app_t *a) {
    entvec_t ents = {0};
    branch_entries(a, &ents);
    const char *id = NULL;
    for (size_t i = ents.n; i-- > 0 && !id;)
        if (str_eq(json_get_str(ents.v[i], "type"), "compaction")) id = json_get_str(ents.v[i], "id");
    vec_free(&ents);
    return id;
}

/* #runThresholdPass: a pass that leaves the context over the ceiling is logged, and shown unless the one before failed
 * too: the running turn goes on, only the end of a turn (or a request the model rejects as too long) starts another full
 * pass, and automatic follow-up turns stay blocked. `trigger` is the context that fired it, `pending` the tokens of a
 * prompt not sent yet. */
static void threshold_pass(app_t *a, int64_t trigger, int64_t pending, bool shake_only) {
    bool shown = compaction_failed(a);
    free(a->failed_compaction_key);
    a->failed_compaction_key = NULL;
    char *key = compaction_key(a);
    const char *cid = latest_compaction_id(a);
    char *before = cid ? xstrdup(cid) : NULL;
    int64_t stored_before = stored_context_tokens(a);
    tl_shake_only = shake_only;
    int flags = cmp_auto_locked(a, CMP_THRESHOLD, false, trigger);
    tl_shake_only = false;
    char *now = compaction_key(a);
    /* a model, session or branch that replaced the one this pass measured gets a pass of its own */
    bool blocked = (flags & CMP_BLOCKED) && str_eq(now, key);
    free(now);
    int64_t stored = blocked ? stored_context_tokens(a) : 0;
    int64_t tokens = !str_eq(latest_compaction_id(a), before) ? stored + pending
                                                              : (trigger > 0 ? trigger : stored_before) - MAX(0, stored_before - stored);
    free(before);
    int64_t ceiling = threshold_for(a->model);
    if (!blocked || tokens <= ceiling) {
        free(key);
        return;
    }
    a->failed_compaction_key = key;
    if (shown) return;
    LOGW("Automatic compaction failed to get context under the ceiling; continuing model=%s/%s tokens=%lld ceiling=%lld", a->model->provider,
         a->model->id, (long long)tokens, (long long)ceiling);
    char *t = fmt_number((double)tokens, 1), *c = fmt_number((double)ceiling, 1);
    app_notice(a, "warning",
               "Compaction failed: context is still ~%s tokens, over the %s-token ceiling. omp tries again at the end of each turn, and "
               "starts no goal or other follow-up turns until it succeeds.",
               t, c);
    free(t), free(c);
}

/* ---------- pruning (compaction/pruning.ts) ---------- */

char *cmp_read_supersede_key(const char *tool, const json_t *args, const json_t *result) {
    if (!str_eq(tool, "read")) return NULL;
    const char *path = json_get_str(args, "path");
    if (!path || !*path || strstr(path, "://")) return NULL;
    const json_t *target = json_get_obj(json_get_obj(result, "details"), "readTarget");
    char *base = NULL, *sel = NULL;
    if (json_get_str(target, "path")) {
        base = xstrdup(json_get_str(target, "path"));
        if (json_get_str(target, "sel")) sel = xstrdup(json_get_str(target, "sel"));
    } else read_split_path_sel(path, &base, &sel);
    if (!sel) return base;
    /* isAlternateFormReadSelector */
    bool alt = false;
    strvec_t parts = str_split(sel, ":");
    for (size_t i = 0; i < parts.n; i++)
        alt |= !strcasecmp(parts.v[i], "raw") || !strcasecmp(parts.v[i], "conflicts") || !strcasecmp(parts.v[i], "img");
    strvec_free(&parts);
    char *k = xasprintf("%s%c%s", base, alt ? '\x02' : '\x01', sel);
    free(base);
    free(sel);
    return k;
}

/* isCompleteReadResult */
static bool complete_read(const json_t *msg) {
    const json_t *d = json_get_obj(msg, "details");
    if (!d || json_truthy(json_get(d, "summary")) || json_get_bool(json_get_obj(d, "truncation"), "truncated", false)) return false;
    const json_t *meta = json_get_obj(d, "meta");
    if (json_truthy(json_get(meta, "truncation")) || json_get_bool(json_get_obj(meta, "limits"), "columnTruncated", false)) return false;
    if (json_get(d, "totalLines")) return true;
    const json_t *b;
    json_arr_foreach(json_get_arr(msg, "content"), i, b) if (str_eq(json_get_str(b, "type"), "image")) return true;
    return false;
}

typedef struct {
    json_t *msg;
    size_t index;
    int64_t tokens;
    const char *notice;
} cand_t;

typedef VEC(cand_t) cands_t;

typedef struct {
    char *key;
    bool success, complete;
} newer_t;
typedef VEC(newer_t) newers_t;

static newer_t *newer_get(newers_t *v, const char *key) {
    for (size_t i = 0; i < v->n; i++)
        if (!strcmp(v->v[i].key, key)) return &v->v[i];
    return NULL;
}

static json_t *result_msg(json_t *e) {
    json_t *m = json_get(e, "message");
    return str_eq(json_get_str(e, "type"), "message") && str_eq(json_get_str(m, "role"), "toolResult") ? m : NULL;
}

/* collectSupersededResults (message order) */
static void collect_superseded(json_t **ents, size_t n, size_t start, cands_t *out) {
    newers_t newer = {0};
    cands_t rev = {0};
    for (size_t i = n; i-- > start;) {
        json_t *m = result_msg(ents[i]);
        if (!m || json_get(m, "prunedAt")) continue;
        const json_t *call = find_call(ents, n, json_get_str(m, "toolCallId"));
        if (!call || protected_result(m, call, false)) continue;
        char *key = cmp_read_supersede_key(json_get_str(call, "name"), json_get(call, "arguments"), m);
        if (!key) continue;
        char *sep = strchr(key, '\x01');
        char *parent_key = sep ? xstrndup(key, (size_t)(sep - key)) : NULL;
        newer_t *same = newer_get(&newer, key);
        newer_t *parent = parent_key ? newer_get(&newer, parent_key) : NULL;
        bool err = json_get_bool(m, "isError", false);
        bool superseded = err ? (same != NULL || (parent && parent->success)) : ((same && same->success) || (parent && parent->complete));
        if (!same) {
            newer_t nn = {.key = xstrdup(key)};
            vec_push(&newer, nn);
            same = &newer.v[newer.n - 1];
        }
        if (!err && !same->success) {
            same->success = true;
            same->complete = complete_read(m);
        }
        free(key);
        free(parent_key);
        if (!superseded) continue;
        cand_t c = {.msg = m, .index = i, .tokens = cmp_message_tokens(m), .notice = SUPERSEDED_NOTICE};
        vec_push(&rev, c);
    }
    for (size_t i = rev.n; i-- > 0;) vec_push(out, rev.v[i]);
    vec_free(&rev);
    for (size_t i = 0; i < newer.n; i++) free(newer.v[i].key);
    vec_free(&newer);
}

static int64_t pruned_savings(int64_t tokens, const char *notice) { return MAX(0, tokens - (int64_t)((strlen(notice) + 3) / 4)); }

static bool cand_has(const cands_t *c, const json_t *m) {
    for (size_t i = 0; i < c->n; i++)
        if (c->v[i].msg == m) return true;
    return false;
}

static void collect_useless(json_t **ents, size_t n, size_t start, const cands_t *exclude, cands_t *out) {
    for (size_t i = start; i < n; i++) {
        json_t *m = result_msg(ents[i]);
        if (!m || !json_get_bool(m, "useless", false) || json_get(m, "prunedAt") || json_get_bool(m, "isError", false)) continue;
        if (cand_has(exclude, m)) continue;
        if (protected_result(m, find_call(ents, n, json_get_str(m, "toolCallId")), false)) continue;
        int64_t t = cmp_message_tokens(m);
        if (pruned_savings(t, USELESS_NOTICE) <= 0) continue;
        cand_t c = {.msg = m, .index = i, .tokens = t, .notice = USELESS_NOTICE};
        vec_push(out, c);
    }
}

static int cmp_cand(const void *x, const void *y) {
    const cand_t *a = x, *b = y;
    return a->index < b->index ? -1 : a->index > b->index;
}

static size_t boundary_index(json_t **ents, size_t n) {
    const char *b = latest_kept_boundary(ents, n);
    for (size_t i = n; b && i-- > 0;)
        if (str_eq(json_get_str(ents[i], "id"), b)) return i;
    return 0;
}

static int64_t prune_stale_locked(app_t *a);

static int64_t prune_stale(app_t *a) {
    session_lock(a->session);
    int64_t saved = prune_stale_locked(a);
    session_unlock(a->session);
    return saved;
}

/* #pruneStaleToolResults over planSupersededToolResults: cache-aware (small suffix, or an idle cold cache). The pass
 * appends a branch-local shake delta of `prune` ops over the model's view (omp 6de152e43b): the transcript and sibling
 * or rewound branches keep the original outputs, while this branch's model context, forks and resume replay the same
 * pruned prefix */
static int64_t prune_stale_locked(app_t *a) {
    bool supersede = settings_bool("compaction.supersedeReads", true), useless = settings_bool("compaction.dropUseless", true);
    if (!supersede && !useless) return 0;
    entvec_t ents = {0};
    json_t *path = model_branch(a, &ents);
    size_t start = boundary_index(ents.v, ents.n);
    cands_t c = {0};
    if (supersede) collect_superseded(ents.v, ents.n, start, &c);
    if (useless) {
        cands_t u = {0};
        collect_useless(ents.v, ents.n, start, &c, &u);
        for (size_t i = 0; i < u.n; i++) vec_push(&c, u.v[i]);
        vec_free(&u);
        if (c.n > 1) xqsort(c.v, c.n, sizeof *c.v, cmp_cand);
    }
    int64_t saved = 0;
    if (c.n) {
        int64_t last_ts = -1;
        for (size_t i = ents.n; i-- > 0 && last_ts < 0;)
            if (str_eq(json_get_str(ents.v[i], "type"), "message")) last_ts = json_get_int(json_get(ents.v[i], "message"), "timestamp", 0);
        bool idle = last_ts > 0 && now_ms() - last_ts >= PRUNE_IDLE_FLUSH_MS;
        int64_t limit = (a->model && a->model->thinking && json_get_bool(a->model->thinking, "prefixBinding", false)) ? 0
                                                                                                                     : SUPERSEDE_SUFFIX_TOKEN_LIMIT;
        cands_t take = {0};
        if (idle) {
            for (size_t i = 0; i < c.n; i++) vec_push(&take, c.v[i]);
        } else {
            int64_t suffix = 0;
            ssize_t next = (ssize_t)c.n - 1;
            for (size_t i = ents.n; i-- > 0 && next >= 0 && suffix <= limit;) {
                while (next >= 0 && c.v[next].index == i) vec_push(&take, c.v[next--]);
                if (str_eq(json_get_str(ents.v[i], "type"), "message")) suffix += cmp_message_tokens(json_get(ents.v[i], "message"));
                if (i == 0) break;
            }
            /* collected newest first */
            for (size_t i = 0, j = take.n; i + 1 < j; i++, j--) {
                cand_t t = take.v[i];
                take.v[i] = take.v[j - 1];
                take.v[j - 1] = t;
            }
        }
        if (take.n) {
            json_t *ops = json_arr();
            for (size_t i = 0; i < take.n; i++) {
                saved += pruned_savings(take.v[i].tokens, take.v[i].notice);
                json_t *op = json_obj();
                json_set_str(op, "kind", "prune");
                json_set_str(op, "entryId", json_get_str(ents.v[take.v[i].index], "id"));
                json_set_str(op, "toolCallId", json_get_str(take.v[i].msg, "toolCallId"));
                json_set_str(op, "notice", take.v[i].notice);
                json_push(ops, op);
            }
            json_t *d = json_obj();
            json_set_int(d, "at", now_ms());
            json_set(d, "ops", ops);
            session_append_custom(a->session, SHAKE_DELTA_TYPE, d);
            app_reload_context(a);
        }
        vec_free(&take);
    }
    vec_free(&c);
    vec_free(&ents);
    json_free(path);
    return saved;
}

/* ---------- triggers ---------- */

static const json_t *last_assistant_msg(app_t *a) {
    const json_t *m = NULL, *x;
    json_arr_foreach(a->agent->messages, i, x) if (str_eq(json_get_str(x, "role"), "assistant")) m = x;
    return m;
}

static void cmp_after_turn_locked(app_t *a) {
    if (!a->session || !a->model) return;
    cmp_bg_apply(a); /* a background compaction ready for the run's end */
    prune_stale(a);
    if (!settings_bool("compaction.enabled", true)) return;
    strvec_t methods = cmp_method_order(a);
    size_t nm = methods.n;
    strvec_free(&methods);
    if (!nm) return;
    pthread_mutex_lock(&a->agent->mu);
    const json_t *la = last_assistant_msg(a);
    bool errored = la && str_eq(json_get_str(la, "stopReason"), "error");
    pthread_mutex_unlock(&a->agent->mu);
    if (errored) return;
    int64_t window = a->model->context_window;
    if (window <= 0) return;
    int64_t th = threshold_for(a->model);
    int64_t ctx = MAX(a->last_context_tokens, stored_context_tokens(a));
    if (th <= 0) return;
    if (ctx <= th) {
        spec_maybe_start(a, ctx);
        return;
    }
    if (spec_defer(a, ctx)) return; /* a background speculation absorbs the blocking summarization */
    threshold_pass(a, ctx, 0, false);
}

static void cmp_before_prompt_locked(app_t *a, const json_t *pending) {
    if (!a->session || !a->model || a->compacting || a->model->context_window <= 0) return;
    if (!settings_bool("compaction.enabled", true)) return;
    strvec_t methods = cmp_method_order(a);
    size_t nm = methods.n;
    strvec_free(&methods);
    if (!nm) return;
    int64_t th = threshold_for(a->model);
    int64_t added = messages_tokens(pending), ctx = stored_context_tokens(a) + added;
    if (th <= 0) return;
    if (ctx <= th) {
        spec_maybe_start(a, ctx);
        return;
    }
    if (compaction_failed(a) || spec_defer(a, ctx)) return;
    threshold_pass(a, ctx, added, false);
}

static void cmp_mid_turn_locked(app_t *a, const json_t *assistant) {
    if (!a->session || !a->model || a->compacting || cancelled(a)) return;
    if (cmp_bg_apply(a)) return; /* maintainContextMidRun: a prepared background compaction lands first */
    if (!settings_bool("compaction.enabled", true) || !settings_bool("compaction.midTurnEnabled", true)) return;
    strvec_t methods = cmp_method_order(a);
    size_t nm = methods.n;
    strvec_free(&methods);
    if (!nm || !assistant) return;
    const char *st = json_get_str(assistant, "stopReason");
    if (str_eq(st, "aborted") || str_eq(st, "error")) return;
    if (a->model->context_window <= 0) return;
    int64_t billed = usage_context_tokens(json_get_obj(assistant, "usage"));
    int64_t ctx = MAX(billed, stored_context_tokens(a));
    /* a bridge compaction replaced the long tool call's prompt-cache entry: its result lands here, whatever the
     * threshold says; one still summarizing leaves this turn on the old, still warm, context */
    struct cmp_spec *bs = a->cmp_spec;
    if (bs && bs->bridge && spec_done(bs) && bs->armed && !compaction_failed(a)) {
        struct cmp_spec *claimed = spec_claim(a, ctx);
        if (claimed) {
            tl_forced = claimed;
            cmp_auto_locked(a, CMP_THRESHOLD, false, ctx);
            if (tl_forced) spec_free(tl_forced); /* not consumed */
            tl_forced = NULL;
            LOGD("Bridge compaction committed between provider calls");
            return;
        }
    }
    int64_t th = threshold_for(a->model);
    if (th <= 0) return;
    if (ctx <= th) {
        spec_maybe_start(a, ctx);
        return;
    }
    /* after a failed pass only a configured `shake` still runs at every step: it is local, and skips itself while there
     * is too little to remove */
    bool shake_only = compaction_failed(a);
    if (shake_only) {
        methods = cmp_method_order(a);
        bool shakes = strvec_contains(&methods, "shake");
        strvec_free(&methods);
        if (!shakes) return;
    } else if (spec_defer(a, ctx)) return;
    threshold_pass(a, ctx, 0, shake_only);
}

/* ---------- locked entry points ---------- */

void cmp_clear_failure(app_t *a) {
    spec_lock();
    clear_failure(a);
    spec_unlock();
}

bool cmp_blocks_follow_up(app_t *a) {
    spec_lock();
    bool failed = compaction_failed(a);
    spec_unlock();
    return failed;
}

json_t *cmp_boundaries(app_t *a) {
    const ai_model_t *m = a->model;
    int64_t window = m ? m->context_window : 0;
    if (window <= 0 || !settings_bool("compaction.enabled", true)) return json_null();
    strvec_t methods = cmp_method_order(a);
    bool compacts = later_usable(&methods, 0, CMP_THRESHOLD, m);
    strvec_free(&methods);
    int64_t th = threshold_for(m);
    if (!compacts || th <= 0 || th > window || fixed_context_exceeds_band(a, m)) return json_null();
    unsigned failed = 0;
    if (spec_trylock()) { /* a blocking pass owns the state: its verdict is not known yet */
        failed = failed_specs(a, m);
        spec_unlock();
    }
    bool speculates = settings_bool("compaction.asyncEnabled", true) && spec_method(a, failed);
    json_t *o = json_obj();
    json_set_num(o, "thresholdPercent", (double)th / (double)window * 100);
    if (speculates) json_set_num(o, "speculationPercent", (double)MAX(0, th - spec_lead(th)) / (double)window * 100);
    else json_set(o, "speculationPercent", json_null());
    return o;
}

void cmp_cancel_speculation(app_t *a) {
    spec_lock();
    spec_cancel(a);
    clear_failure(a);
    spec_unlock();
}

int cmp_auto(app_t *a, cmp_reason_t reason, bool will_retry, int64_t trigger) {
    spec_lock();
    int r = cmp_auto_locked(a, reason, will_retry, trigger);
    spec_unlock();
    return r;
}

/* contentToText: text parts joined by newlines, other media as placeholders */
static char *content_to_text(const json_t *content) {
    if (json_is_str(content)) return xstrdup(json_sv(content));
    sb_t b = SB_INIT;
    const json_t *blk;
    json_arr_foreach(content, i, blk) {
        const char *t = json_get_str(blk, "type");
        if (i) sb_putc(&b, '\n');
        if (str_eq(t, "text")) sb_append(&b, json_get_str(blk, "text") ? json_get_str(blk, "text") : "");
        else if (str_eq(t, "audio")) sb_append(&b, "[audio]");
        else if (str_eq(t, "video")) sb_append(&b, "[video]");
        else sb_append(&b, "[image]");
    }
    return sb_detach(&b);
}

/* operatorTitleText: what the operator asked, for a user turn or a user-invoked skill prompt */
static char *operator_title_text(const json_t *m) {
    const char *role = json_get_str(m, "role");
    if (str_eq(role, "custom")) return session_skill_prompt_title(m);
    if (!str_eq(role, "user") || !str_eq(json_get_str(m, "attribution"), "user")) return NULL;
    char *t = content_to_text(json_get(m, "content"));
    if (*t) return t;
    free(t);
    return NULL;
}

/* localHandoff: the requests, images to reattach, paths named by calls and per-tool outcomes since the last /clear;
 * it reports observed outcomes, not inferred filesystem state. Owned JSON text, NULL without a recorded task. */
static char *local_handoff_brief(const json_t *entries, const char *cwd) {
    size_t start = 0, n = json_len(entries);
    for (size_t i = n; i-- > 0;)
        if (str_eq(json_get_str(json_at(entries, i), "type"), "reset_boundary")) {
            start = i + 1;
            break;
        }
    json_t *requests = json_arr(), *activity = json_obj(), *ops = json_obj(), *targets = branchsum_file_targets(entries);
    json_set(ops, "read", json_arr());
    json_set(ops, "written", json_arr());
    json_set(ops, "edited", json_arr());
    const char *delegated = NULL;
    int64_t images = 0;
    for (size_t i = start; i < n; i++) {
        const json_t *e = json_at(entries, i);
        const char *type = json_get_str(e, "type");
        if (str_eq(type, "session_init")) delegated = json_get_str(e, "task");
        if (!str_eq(type, "message")) continue;
        const json_t *m = json_get_obj(e, "message");
        if (json_get_bool(m, "excludeFromContext", false)) continue;
        const char *role = json_get_str(m, "role");
        if (str_eq(role, "user") || str_eq(role, "custom")) {
            char *text = str_eq(role, "user") && !json_get(m, "attribution") ? content_to_text(json_get(m, "content"))
                                                                              : operator_title_text(m);
            if (text && *text) json_push(requests, json_str_own(text));
            else free(text);
            if (str_eq(role, "user") && !str_eq(json_get_str(m, "attribution"), "agent")) {
                const json_t *blk;
                json_arr_foreach(json_get_arr(m, "content"), k, blk) if (str_eq(json_get_str(blk, "type"), "image")) images++;
            }
        } else if (str_eq(role, "assistant")) {
            branchsum_extract_ops(m, targets, ops);
            const json_t *blk;
            json_arr_foreach(json_get_arr(m, "content"), k, blk) {
                if (!str_eq(json_get_str(blk, "type"), "toolCall")) continue;
                const char *name = json_get_str(blk, "name") ? json_get_str(blk, "name") : "";
                json_t *rec = json_get_obj(activity, name);
                if (!rec) {
                    rec = json_parse_str("{\"calls\":0,\"ok\":0,\"errors\":0,\"notExecuted\":0,\"unknown\":0}");
                    json_set(activity, name, rec);
                }
                json_set_int(rec, "calls", json_get_int(rec, "calls", 0) + 1);
            }
        } else if (str_eq(role, "toolResult")) {
            const char *name = json_get_str(m, "toolName") ? json_get_str(m, "toolName") : "";
            json_t *rec = json_get_obj(activity, name);
            if (!rec) {
                rec = json_parse_str("{\"calls\":0,\"ok\":0,\"errors\":0,\"notExecuted\":0,\"unknown\":0}");
                json_set(activity, name, rec);
            }
            const json_t *d = json_get_obj(m, "details");
            const char *k = json_get_bool(d, "__synthetic", false)
                                ? (json_is_bool(json_get(d, "executed")) && !json_get_bool(d, "executed", true) ? "notExecuted" : "unknown")
                            : json_get_bool(m, "isError", false) ? "errors"
                                                                 : "ok";
            json_set_int(rec, k, json_get_int(rec, k, 0) + 1);
        }
    }
    if (delegated) {
        bool seen = false;
        const json_t *r;
        json_arr_foreach(requests, i, r) seen |= str_eq(json_sv(r), delegated);
        if (!seen) json_arr_insert(requests, 0, json_str(delegated));
    }
    char *out = NULL;
    if (json_len(requests) || images) {
        json_t *read = NULL, *modified = NULL;
        free(branchsum_upsert_files("", ops, &read, &modified));
        json_t *brief = json_obj();
        json_set_str(brief, "cwd", cwd);
        json_set(brief, "requests", requests);
        requests = NULL;
        json_set_int(brief, "imagesToReattach", images);
        json_t *paths = json_obj();
        json_set(paths, "read", read ? read : json_arr());
        json_set(paths, "writeOrEdit", modified ? modified : json_arr());
        json_set(brief, "pathsNamedByCalls", paths);
        json_set(brief, "toolActivity", activity);
        activity = NULL;
        out = json_dump(brief, 2);
        json_free(brief);
    }
    json_free(requests);
    json_free(activity);
    json_free(targets);
    json_free(ops);
    return out;
}

int app_save_local_handoff(app_t *a, char **file) {
    *file = NULL;
    json_t *path = a->session ? session_current_path(a->session) : json_arr();
    char *brief = local_handoff_brief(path, a->cwd);
    json_free(path);
    if (!brief) return 1;
    char *id = a->env && a->env->artifacts ? artifacts_save(a->env->artifacts, "handoff", brief, strlen(brief)) : NULL;
    *file = id ? artifacts_find(a->env->artifacts, id) : NULL;
    free(id);
    free(brief);
    return *file ? 0 : -1;
}

char *app_local_handoff(app_t *a) {
    char *file = NULL;
    int rc = app_save_local_handoff(a, &file);
    if (rc > 0) return xstrdup("No recorded task to hand off.");
    if (rc < 0) return xstrdup(LOCAL_HANDOFF_SAVE_FAILED);
    char *r = xasprintf("Local handoff: %s\nReview it, then use /new in the same workspace and attach that file. No model was "
                        "called; the original session is unchanged.",
                        file);
    free(file);
    return r;
}

int app_compact_mode(app_t *a, const char *mode, const char *instructions, char **err) {
    spec_lock();
    int r = app_compact_mode_locked(a, mode, instructions, err);
    spec_unlock();
    return r;
}

void cmp_after_turn(app_t *a) {
    spec_lock();
    cmp_after_turn_locked(a);
    spec_unlock();
}

void cmp_before_prompt(app_t *a, const json_t *pending) {
    spec_lock();
    cmp_before_prompt_locked(a, pending);
    spec_unlock();
}

void cmp_mid_turn(app_t *a, const json_t *assistant) {
    spec_lock();
    cmp_mid_turn_locked(a, assistant);
    spec_unlock();
}

/* ---------- cache-warming bridge compaction (session-maintenance.ts, omp 0501d518bd) ---------- */

#define BRIDGE_SUMMARY_TOKENS 5000 /* measured remote summaries run ~3-5k tokens */

/* #bridgeMethod: the first available configured method speculation can run in the background, minus soft (its
 * summary request reads nothing from the prompt cache); NULL when automatic, async or mid-turn compaction is off or
 * another compaction owns the session */
static const char *bridge_method(app_t *a) {
    if (!a->session || !a->model) return NULL;
    if (!settings_bool("compaction.enabled", true) || !settings_bool("compaction.asyncEnabled", true) ||
        !settings_bool("compaction.midTurnEnabled", true))
        return NULL;
    if (a->compacting || cmp_bg_active(a)) return NULL;
    unsigned failed = failed_specs(a, a->model);
    const char *m = spec_method(a, failed);
    if (str_eq(m, "soft")) {
        /* resolveSpeculationMethod over the order without soft */
        strvec_t methods = cmp_method_order(a);
        m = NULL;
        for (size_t i = 0; i < methods.n && !m; i++) {
            const char *c = methods.v[i];
            if (failed & failed_bit(c)) continue;
            if (str_eq(c, "remote") && remote_usable(a->model) && (remote_endpoint_set() || openai_v1(a->model))) m = "remote";
            else if (str_eq(c, "handoff")) m = "handoff";
            else if (str_eq(c, "snapcompact") && a->model->input_image) break;
        }
        strvec_free(&methods);
    }
    return m;
}

bool cmp_bridge_estimate(app_t *a, int64_t prompt_tokens, int64_t *summary_tokens, int64_t *kept_tokens) {
    if (!spec_trylock()) return false; /* the speculation state belongs to a pass running now */
    bool can = bridge_method(a) != NULL;
    spec_unlock();
    if (!can) return false;
    *summary_tokens = BRIDGE_SUMMARY_TOKENS;
    /* omc keeps no tokensAfter on compaction entries: the keep-recent budget plus the summary, never above the prompt */
    *kept_tokens = MIN(settings_int("compaction.keepRecentTokens", 20000) + BRIDGE_SUMMARY_TOKENS, prompt_tokens);
    return true;
}

int cmp_bridge_start(app_t *a, volatile sig_atomic_t *stop) {
    if (!spec_trylock()) return CMP_BRIDGE_FAILED_UNACCEPTED; /* a blocking pass owns the session */
    const char *method = compaction_failed(a) ? NULL : bridge_method(a);
    bridge_ticket_t *t = NULL;
    if (method) {
        t = xcalloc(1, sizeof *t);
        t->refs = 1;
        struct cmp_spec *sp = a->cmp_spec;
        if (sp && !str_eq(sp->method, "soft") && !sp->ticket) {
            /* a run already summarizing with a bridge-capable method is taken over */
            sp->bridge = true;
        } else {
            spec_cancel(a);
            int64_t ctx = MAX(a->last_context_tokens, stored_context_tokens(a));
            tl_bridge = true;
            dcr_set_side_thread(true);
            spec_start(a, ctx, method);
            dcr_set_side_thread(false);
            tl_bridge = false;
            sp = a->cmp_spec;
        }
        if (sp && !sp->ticket) {
            pthread_mutex_lock(&g_ticket_mu);
            t->refs++;
            sp->ticket = t;
            pthread_mutex_unlock(&g_ticket_mu);
            if (spec_done(sp)) spec_settle_ticket(sp);
        } else {
            t->state = CMP_BRIDGE_FAILED_UNACCEPTED;
        }
    }
    spec_unlock();
    if (!t) return CMP_BRIDGE_FAILED_UNACCEPTED;
    int state;
    while (!(state = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE))) {
        if (stop && *stop) break;
        sleep_ms(100);
    }
    ticket_release(t);
    return state ? state : CMP_BRIDGE_FAILED_UNACCEPTED;
}
