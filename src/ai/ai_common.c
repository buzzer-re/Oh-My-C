#define _GNU_SOURCE
#include "ai.h"
#include "provider_transport.h"
#include "leaked_thinking.h"
#include "markup_defuse.h"
#include "thinkprobe.h"
#include "think_heal.h"
#include "compat_detect.h"
#include "coding/turn_recovery.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "core/fs.h"

static _Thread_local const ai_model_t *g_req_model; /* the model of this thread's ai_stream, for the dump */
static _Thread_local int g_req_status;              /* the status of the attempt that failed last, 0 after a success */


/* ---------- effort ---------- */

static const char *effort_names[] = {"off", "minimal", "low", "medium", "high", "xhigh", "max", "persistent"};

const char *effort_name(ai_effort_t e) {
    if ((int)e < 0 || (size_t)e >= ARRAY_LEN(effort_names)) return "off";
    return effort_names[e];
}

int effort_parse(const char *s, ai_effort_t *out) {
    if (!s) return -1;
    for (size_t i = 0; i < ARRAY_LEN(effort_names); i++) {
        if (strcasecmp(s, effort_names[i]) == 0) {
            *out = (ai_effort_t)i;
            return 0;
        }
    }
    if (strcasecmp(s, "none") == 0 || strcasecmp(s, "false") == 0) {
        *out = EFFORT_OFF;
        return 0;
    }
    return -1;
}

static const char *ev_names[] = {"start",        "text_start",     "text_delta",     "text_end",
                                 "thinking_start", "thinking_delta", "thinking_end",   "toolcall_start",
                                 "toolcall_delta", "toolcall_end",   "done",           "error"};

const char *ai_event_name(ai_event_type_t t) { return ev_names[t]; }

void ai_stream_opts_init(ai_stream_opts_t *o) {
    memset(o, 0, sizeof(*o));
    o->temperature = NAN;
    o->top_p = NAN;
    o->max_retries = 4; /* fetchWithRetry: 5 attempts */
    o->first_event_timeout_ms = -1;
    o->idle_timeout_ms = -1;
}

void ai_notify_retry(const ai_stream_opts_t *o, int attempt, int max_attempts, int status, const char *reason,
                     int64_t delay_ms) {
    const ai_observer_t *obs = o ? o->observer : NULL;
    if (!obs || !obs->on_retry) return;
    char *line = NULL;
    if (reason) { /* MAX_RETRY_REASON_CHARS: the first line, trimmed, at most 200 characters */
        const char *nl = strchr(reason, '\n');
        char *first = xstrndup(reason, nl ? (size_t)(nl - reason) : strlen(reason));
        line = str_trim(first);
        free(first);
        size_t cps = 0, i = 0;
        while (line[i] && cps < 200) {
            i++;
            while ((line[i] & 0xC0) == 0x80) i++;
            cps++;
        }
        line[i] = 0;
        if (!*line) {
            free(line);
            line = NULL;
        }
    }
    ai_provider_retry_t r = {.at = now_ms(), .attempt = attempt, .max_attempts = max_attempts, .status = status,
                             .reason = line, .delay_ms = delay_ms};
    obs->on_retry(obs->ud, &r);
    free(line);
}

/* ---------- model compat accessors ---------- */

json_t *model_compat_get(const ai_model_t *m, const char *key) {
    if (!m) return NULL;
    json_t *v = m->compat ? json_get(m->compat, key) : NULL;
    if (!v && m->compat_defaults) v = json_get(m->compat_defaults, key);
    return v;
}

bool ai_sampling_allowed(const ai_model_t *m, const char *name) {
    const json_t *allowed = model_compat_get(m, "samplingParameters"), *x;
    if (json_is_arr(allowed)) {
        json_arr_foreach(allowed, i, x) if (str_eq(json_sv(x), name)) return true;
        return false;
    }
    const char *api = m ? m->api : NULL;
    bool openai = str_eq(api, "openai-completions") || str_eq(api, "openrouter") || str_eq(api, "openai-responses") ||
                  str_eq(api, "azure-openai-responses") || str_eq(api, "openai-codex-responses");
    return !openai || str_eq(name, "temperature") || str_eq(name, "top_p");
}

bool model_compat_bool(const ai_model_t *m, const char *key, bool def) {
    json_t *v = model_compat_get(m, key);
    return json_is_bool(v) ? v->u.b : def;
}

const char *model_compat_str(const ai_model_t *m, const char *key) { return json_sv(model_compat_get(m, key)); }

/* ---------- registry ---------- */

typedef struct {
    char *api;
    ai_stream_fn fn;
} api_entry_t;
static VEC(api_entry_t) g_apis;

void ai_register_api(const char *api, ai_stream_fn fn) {
    for (size_t i = 0; i < g_apis.n; i++) {
        if (strcmp(g_apis.v[i].api, api) == 0) {
            g_apis.v[i].fn = fn;
            return;
        }
    }
    api_entry_t e = {xstrdup(api), fn};
    vec_push(&g_apis, e);
}

ai_stream_fn ai_lookup_api(const char *api) {
    for (size_t i = 0; i < g_apis.n; i++)
        if (strcmp(g_apis.v[i].api, api) == 0) return g_apis.v[i].fn;
    return NULL;
}

json_t *ai_usage_new(void) {
    json_t *u = json_obj();
    json_set_int(u, "input", 0);
    json_set_int(u, "output", 0);
    json_set_int(u, "cacheRead", 0);
    json_set_int(u, "cacheWrite", 0);
    json_set_int(u, "totalTokens", 0);
    json_t *c = json_obj();
    json_set_num(c, "input", 0);
    json_set_num(c, "output", 0);
    json_set_num(c, "cacheRead", 0);
    json_set_num(c, "cacheWrite", 0);
    json_set_num(c, "total", 0);
    json_set(u, "cost", c);
    return u;
}

void ai_usage_compute_cost(const ai_model_t *m, json_t *u) {
    double in = (double)json_get_int(u, "input", 0), out = (double)json_get_int(u, "output", 0);
    double cr = (double)json_get_int(u, "cacheRead", 0), cw = (double)json_get_int(u, "cacheWrite", 0);
    json_t *c = json_obj();
    double ci = m ? in * m->cost_input / 1e6 : 0, co = m ? out * m->cost_output / 1e6 : 0;
    double ccr = m ? cr * m->cost_cache_read / 1e6 : 0, ccw = m ? cw * m->cost_cache_write / 1e6 : 0;
    json_set_num(c, "input", ci);
    json_set_num(c, "output", co);
    json_set_num(c, "cacheRead", ccr);
    json_set_num(c, "cacheWrite", ccw);
    json_set_num(c, "total", ci + co + ccr + ccw);
    json_set(u, "cost", c);
    json_set_int(u, "totalTokens", (int64_t)(in + out + cr + cw));
}

static json_t *new_assistant(const ai_model_t *m) {
    json_t *msg = json_obj();
    json_set_str(msg, "role", "assistant");
    json_set(msg, "content", json_arr());
    json_set_str(msg, "api", m ? m->api : "unknown");
    json_set_str(msg, "provider", m ? m->provider : "unknown");
    json_set_str(msg, "model", m ? m->id : "unknown");
    json_set(msg, "usage", ai_usage_new());
    json_set_str(msg, "stopReason", "stop");
    json_set_int(msg, "timestamp", now_ms());
    return msg;
}

json_t *ai_error_message(const ai_model_t *m, const char *stop_reason, const char *err) {
    json_t *msg = new_assistant(m);
    json_set_str(msg, "stopReason", stop_reason ? stop_reason : "error");
    if (err) json_set_str(msg, "errorMessage", err);
    return msg;
}

/* ---------- builder ---------- */

void aib_init(ai_builder_t *b, const ai_model_t *m, ai_event_cb cb, void *ud) {
    memset(b, 0, sizeof(*b));
    b->model = m;
    b->cb = cb;
    b->ud = ud;
    b->msg = new_assistant(m);
    b->cur_index = -1;
    b->reported_cost = -1;
    b->t_start = mono_ms();
}

static void emit(ai_builder_t *b, ai_event_type_t t, int idx, const char *delta, size_t dlen, const json_t *block,
                 const char *reason) {
    if (!b->cb) return;
    ai_event_t ev = {.type = t, .content_index = idx, .delta = delta, .delta_len = dlen, .block = block,
                     .partial = b->msg, .reason = reason};
    b->cb(b->ud, &ev);
}

void aib_start(ai_builder_t *b) {
    if (b->started) return;
    b->started = true;
    emit(b, AI_EV_START, -1, NULL, 0, NULL, NULL);
}

static json_t *content(ai_builder_t *b) { return json_get(b->msg, "content"); }

int aib_block_count(const ai_builder_t *b) { return (int)json_len(json_get(b->msg, "content")); }

static void first_token(ai_builder_t *b) {
    if (!b->t_first_token) b->t_first_token = mono_ms();
}

void aib_end_block(ai_builder_t *b) {
    if (b->cur_index < 0) return;
    json_t *blk = json_at(content(b), (size_t)b->cur_index);
    int idx = b->cur_index;
    int kind = b->cur_kind;
    b->cur_index = -1;
    b->cur_kind = 0;
    if (kind == 1) {
        json_set(blk, "text", json_strn(sb_cstr(&b->buf), b->buf.len));
        sb_clear(&b->buf);
        emit(b, AI_EV_TEXT_END, idx, NULL, 0, blk, NULL);
    } else if (kind == 2) {
        json_set(blk, "thinking", json_strn(sb_cstr(&b->buf), b->buf.len));
        sb_clear(&b->buf);
        emit(b, AI_EV_THINKING_END, idx, NULL, 0, blk, NULL);
    } else if (kind == 3) {
        json_t *args = json_get(blk, "arguments");
        bool have_args = json_is_obj(args) && json_len(args) > 0;
        json_t *full = b->buf.len ? json_parse(b->buf.s, b->buf.len, NULL) : NULL;
        if (json_is_obj(full)) {
            json_set(blk, "arguments", full);
        } else if (b->buf.len && !have_args) {
            json_free(full);
            json_t *parsed = json_parse(b->buf.s, b->buf.len, NULL);
            if (!parsed) parsed = json_parse_partial(b->buf.s, b->buf.len);
            if (!json_is_obj(parsed)) {
                json_free(parsed);
                parsed = json_obj();
            }
            json_set(blk, "arguments", parsed);
        } else if (!json_is_obj(args)) {
            json_free(full);
            json_set(blk, "arguments", json_obj());
        } else {
            json_free(full);
        }
        sb_clear(&b->buf);
        if (b->defer_toolcall_end) vec_push(&b->deferred_tc, idx);
        else emit(b, AI_EV_TOOLCALL_END, idx, NULL, 0, blk, NULL);
    }
}

static json_t *open_block(ai_builder_t *b, int kind) {
    aib_start(b);
    if (b->cur_kind == kind && b->cur_index >= 0) return json_at(content(b), (size_t)b->cur_index);
    aib_end_block(b);
    json_t *blk = json_obj();
    if (kind == 1) {
        json_set_str(blk, "type", "text");
        json_set_str(blk, "text", "");
    } else if (kind == 2) {
        json_set_str(blk, "type", "thinking");
        json_set_str(blk, "thinking", "");
    }
    json_push(content(b), blk);
    b->cur_index = (int)json_len(content(b)) - 1;
    b->cur_kind = kind;
    sb_clear(&b->buf);
    if (kind == 1) emit(b, AI_EV_TEXT_START, b->cur_index, NULL, 0, NULL, NULL);
    else if (kind == 2) emit(b, AI_EV_THINKING_START, b->cur_index, NULL, 0, NULL, NULL);
    return blk;
}

void aib_open_block(ai_builder_t *b, bool thinking) {
    aib_start(b);
    aib_end_block(b);
    open_block(b, thinking ? 2 : 1);
}

void aib_text_delta(ai_builder_t *b, const char *s, size_t n) {
    if (!n) return;
    first_token(b);
    json_t *blk = open_block(b, 1);
    sb_appendn(&b->buf, s, n);
    /* keep partial in sync for renderers */
    json_set(blk, "text", json_strn(b->buf.s, b->buf.len));
    emit(b, AI_EV_TEXT_DELTA, b->cur_index, s, n, NULL, NULL);
}

void aib_thinking_delta(ai_builder_t *b, const char *s, size_t n) {
    if (!n) return;
    first_token(b);
    json_t *blk = open_block(b, 2);
    sb_appendn(&b->buf, s, n);
    json_set(blk, "thinking", json_strn(b->buf.s, b->buf.len));
    emit(b, AI_EV_THINKING_DELTA, b->cur_index, s, n, NULL, NULL);
}

static json_t *last_block_of(ai_builder_t *b, const char *type) {
    json_t *c = content(b);
    for (size_t i = json_len(c); i > 0; i--) {
        json_t *blk = json_at(c, i - 1);
        if (str_eq(json_get_str(blk, "type"), type)) return blk;
    }
    return NULL;
}

void aib_set_thinking_signature(ai_builder_t *b, const char *sig) {
    json_t *blk = last_block_of(b, "thinking");
    if (!blk) {
        open_block(b, 2);
        blk = last_block_of(b, "thinking");
    }
    if (blk && sig) json_set_str(blk, "thinkingSignature", sig);
}

void aib_signed_empty_thinking(ai_builder_t *b, const char *sig) {
    aib_start(b);
    aib_end_block(b);
    json_t *blk = json_obj();
    json_set_str(blk, "type", "thinking");
    json_set_str(blk, "thinking", "");
    json_set_str(blk, "thinkingSignature", sig ? sig : "");
    json_set_bool(blk, "summary", false);
    json_push(content(b), blk);
    int idx = (int)json_len(content(b)) - 1;
    emit(b, AI_EV_THINKING_START, idx, NULL, 0, NULL, NULL);
    emit(b, AI_EV_THINKING_END, idx, NULL, 0, blk, NULL);
}

void aib_set_text_signature(ai_builder_t *b, const char *sig) {
    json_t *blk = last_block_of(b, "text");
    if (blk && sig) json_set_str(blk, "textSignature", sig);
}

void aib_redacted_thinking(ai_builder_t *b, const char *data) {
    aib_start(b);
    aib_end_block(b);
    json_t *blk = json_obj();
    json_set_str(blk, "type", "redactedThinking");
    json_set_str(blk, "data", data ? data : "");
    json_push(content(b), blk);
}

void aib_toolcall_start(ai_builder_t *b, const char *id, const char *name) {
    first_token(b);
    aib_start(b);
    aib_end_block(b);
    json_t *blk = json_obj();
    json_set_str(blk, "type", "toolCall");
    char *gen = NULL;
    if (!id || !*id) {
        char *r = rand_hex(12);
        gen = xasprintf("call_%s", r);
        free(r);
    }
    json_set_str(blk, "id", gen ? gen : id);
    free(gen);
    json_set_str(blk, "name", name ? name : "");
    json_set(blk, "arguments", json_obj());
    json_push(content(b), blk);
    b->cur_index = (int)json_len(content(b)) - 1;
    b->cur_kind = 3;
    sb_clear(&b->buf);
    emit(b, AI_EV_TOOLCALL_START, b->cur_index, NULL, 0, NULL, NULL);
}

void aib_toolcall_delta(ai_builder_t *b, const char *s, size_t n) {
    if (b->cur_kind != 3 || !n) return;
    sb_appendn(&b->buf, s, n);
    json_t *blk = json_at(content(b), (size_t)b->cur_index);
    json_t *partial = json_parse_partial(b->buf.s, b->buf.len);
    if (json_is_obj(partial)) json_set(blk, "arguments", partial);
    else json_free(partial);
    emit(b, AI_EV_TOOLCALL_DELTA, b->cur_index, s, n, NULL, NULL);
}

void aib_toolcall_set_args(ai_builder_t *b, json_t *args) {
    if (b->cur_kind != 3) {
        json_free(args);
        return;
    }
    json_t *blk = json_at(content(b), (size_t)b->cur_index);
    if (!json_is_obj(args)) {
        json_free(args);
        args = json_obj();
    }
    json_set(blk, "arguments", args);
    sb_clear(&b->buf);
}

void aib_toolcall_set_field(ai_builder_t *b, const char *key, const char *val) {
    json_t *blk = b->cur_kind == 3 ? json_at(content(b), (size_t)b->cur_index) : last_block_of(b, "toolCall");
    if (blk && val) json_set_str(blk, key, val);
}

/* applyReportedUsageCost: replace the estimate with a valid total while keeping the components additive (each scaled
 * by its share first, so a large charge cannot overflow, omp 2995eb3ae7) */
static void apply_reported_cost(json_t *u, double reported) {
    json_t *c = json_get_obj(u, "cost");
    if (!c || reported < 0) return;
    static const char *const parts[] = {"input", "output", "cacheRead", "cacheWrite"};
    double est = json_get_num(c, "total", 0);
    for (size_t i = 0; i < ARRAY_LEN(parts); i++) {
        double v = json_get_num(c, parts[i], 0);
        json_set_num(c, parts[i], isfinite(est) && est > 0 ? v / est * reported : i == 0 ? reported : 0);
    }
    json_set_num(c, "total", reported);
}

void aib_usage(ai_builder_t *b, int64_t input, int64_t output, int64_t cache_read, int64_t cache_write) {
    json_t *u = json_get(b->msg, "usage");
    if (input >= 0) json_set_int(u, "input", input);
    if (output >= 0) json_set_int(u, "output", output);
    if (cache_read >= 0) json_set_int(u, "cacheRead", cache_read);
    if (cache_write >= 0) json_set_int(u, "cacheWrite", cache_write);
    ai_usage_compute_cost(b->model, u);
    apply_reported_cost(u, b->reported_cost);
}

/* catalog.c; weak so provider unit tests can link without the catalog */
extern json_t *catalog_provider_info(const char *provider) __attribute__((weak));

static bool finite_nonneg(const json_t *v, double *out);

void aib_provider_reported_cost(ai_builder_t *b, const json_t *raw, bool completions_cost) {
    if (!json_is_obj(raw)) return;
    double cost = -1;
    if (completions_cost) {
        finite_nonneg(json_get(raw, "cost"), &cost);
    } else {
        const char *mode = b->model && catalog_provider_info ? json_get_str(catalog_provider_info(b->model->provider), "reportedCost")
                                                             : NULL;
        if (!mode) return;
        finite_nonneg(json_get(raw, "cost"), &cost);
        /* BYOK turns run on the account's own provider key: `cost` carries only the credits charge, the upstream spend
         * comes in cost_details; both are real charges */
        double up;
        if (str_eq(mode, "credits") && json_get_bool(raw, "is_byok", false) &&
            finite_nonneg(json_get(json_get_obj(raw, "cost_details"), "upstream_inference_cost"), &up))
            cost = (cost >= 0 ? cost : 0) + up;
    }
    if (cost < 0) return;
    b->reported_cost = cost;
    apply_reported_cost(json_get(b->msg, "usage"), cost);
}

void aib_usage_add_reasoning(ai_builder_t *b, int64_t r) {
    json_t *u = json_get(b->msg, "usage");
    json_set_int(u, "reasoningTokens", r);
}

void aib_set(ai_builder_t *b, const char *key, json_t *val) { json_set(b->msg, key, val); }

json_t *aib_finish(ai_builder_t *b, const char *stop_reason, const char *error_message) {
    aib_start(b);
    aib_end_block(b);
    for (size_t i = 0; i < b->deferred_tc.n; i++)
        emit(b, AI_EV_TOOLCALL_END, b->deferred_tc.v[i], NULL, 0, json_at(content(b), (size_t)b->deferred_tc.v[i]), NULL);
    vec_free(&b->deferred_tc);
    if (!stop_reason) stop_reason = "stop";
    /* if the model emitted tool calls, the stop reason is toolUse regardless of provider wording */
    if (strcmp(stop_reason, "stop") == 0 && last_block_of(b, "toolCall")) stop_reason = "toolUse";
    json_set_str(b->msg, "stopReason", stop_reason);
    if (error_message) json_set_str(b->msg, "errorMessage", error_message);
    ai_usage_compute_cost(b->model, json_get(b->msg, "usage"));
    apply_reported_cost(json_get(b->msg, "usage"), b->reported_cost);
    int64_t end = mono_ms();
    json_set_int(b->msg, "duration", end - b->t_start);
    if (b->t_first_token) json_set_int(b->msg, "ttft", b->t_first_token - b->t_start);
    bool err = strcmp(stop_reason, "error") == 0 || strcmp(stop_reason, "aborted") == 0;
    emit(b, err ? AI_EV_ERROR : AI_EV_DONE, -1, NULL, 0, NULL, stop_reason);
    json_t *m = b->msg;
    b->msg = NULL;
    return m;
}

void aib_free(ai_builder_t *b) {
    vec_free(&b->deferred_tc);
    json_free(b->msg);
    b->msg = NULL;
    sb_free(&b->buf);
}

/* ---------- stream entry ---------- */

/* catalog.c; weak so provider unit tests can link without the catalog */
extern char *catalog_provider_disabled_error(const char *provider) __attribute__((weak));
/* agents.c: models.offline refuses a call to another provider than the session's (weak, as above) */
extern char *agents_offline_call_error(const char *provider) __attribute__((weak));

/* thinkprobe.c / catalog.c; weak like catalog_provider_disabled_error, for the provider unit tests */
extern bool tp_unverified(const json_t *raw) __attribute__((weak));
extern json_t *tp_stream(const ai_model_t *m, const ai_context_t *ctx, const ai_stream_opts_t *o, ai_event_cb cb, void *ud)
    __attribute__((weak));
extern ai_model_t *catalog_model_variant(const ai_model_t *base, json_t *raw, bool rebuilt) __attribute__((weak));
extern void catalog_model_free(ai_model_t *m) __attribute__((weak));

static json_t *paused_message(const ai_model_t *model, ai_event_cb cb, void *ud) {
    char *paused = catalog_provider_disabled_error ? catalog_provider_disabled_error(model->provider) : NULL;
    if (!paused && agents_offline_call_error) paused = agents_offline_call_error(model->provider); /* --offline */
    if (!paused) return NULL;
    json_t *m = ai_error_message(model, "error", paused);
    json_set_int(m, "errorId", AIE_CLASS | AIE_AUTH_FAILED); /* ProviderDisabledError is a MissingApiKeyError */
    free(paused);
    if (cb) {
        ai_event_t ev = {.type = AI_EV_ERROR, .content_index = -1, .partial = m, .reason = "error"};
        cb(ud, &ev);
    }
    return m;
}

/* loop_guard.c; weak like catalog_provider_disabled_error, for the provider unit tests */
extern json_t *ai_loop_guard_stream(const ai_model_t *m, const ai_context_t *ctx, const ai_stream_opts_t *o, ai_event_cb cb,
                                    void *ud,
                                    json_t *(*dispatch)(const ai_model_t *, const ai_context_t *, const ai_stream_opts_t *,
                                                        ai_event_cb, void *)) __attribute__((weak));

static json_t *stream_attempt(const ai_model_t *model, const ai_context_t *ctx, const ai_stream_opts_t *opts, ai_event_cb cb,
                              void *ud);

/* finalize describeBlankError (omp 1cb6e26806, 41a78dae11, 210b5c67e7): a failure whose message (without its trailing
 * retry hint) is blank names the provider and the HTTP status instead; a blank 429/402 reads "(no body)", which the
 * opaque-body check still takes for a usage limit */
static void describe_blank_failure(const ai_model_t *m, json_t *msg) {
    if (!json_is_obj(msg) || !str_eq(json_get_str(msg, "stopReason"), "error")) return;
    const char *em = json_get_str(msg, "errorMessage");
    if (!em) em = "";
    size_t n = strlen(em);
    const char *hint = strstr(em, " retry-after-ms=");
    size_t cause = n;
    if (hint) {
        const char *p = hint + strlen(" retry-after-ms=");
        while (isdigit((unsigned char)*p) || *p == '.') p++;
        if (!*p) cause = (size_t)(hint - em);
    }
    for (size_t i = 0; i < cause; i++)
        if (!isspace((unsigned char)em[i])) return;
    int64_t status = json_get_int(msg, "errorStatus", 0);
    const char *prov = m && m->provider ? m->provider : "Provider";
    char *d = status == 429 || status == 402 ? xasprintf("%s request failed: HTTP %lld (no body)%s", prov, (long long)status, em + cause)
              : status                       ? xasprintf("%s request failed: HTTP %lld%s", prov, (long long)status, em + cause)
                                             : xasprintf("%s request failed: Error without a message%s", prov, em + cause);
    json_set_str(msg, "errorMessage", d);
    free(d);
}

/* AssistantMessageEventStream #timeThinking (omp 9f5f6fbfb5): each thinking block's `duration` (ms) from its
 * thinking_start to its thinking_end, stamped on the block (when it has none) and, by content index, on the final
 * message. Never sent to a provider. */
typedef struct {
    ai_event_cb cb;
    void *ud;
    VEC(int64_t) since, took; /* by content index; -1 = none */
} think_clock_t;

static void clock_set(int64_t **v, size_t *n, size_t *cap, int idx, int64_t val) {
    while (*n <= (size_t)idx) {
        if (*n == *cap) {
            *cap = *cap ? *cap * 2 : 8;
            *v = xrealloc(*v, *cap * sizeof **v);
        }
        (*v)[(*n)++] = -1;
    }
    (*v)[idx] = val;
}

static void stamp_thinking(const json_t *msg, int idx, int64_t took) {
    json_t *blk = json_at(json_get_arr(msg, "content"), (size_t)idx);
    if (str_eq(json_get_str(blk, "type"), "thinking") && !json_get(blk, "duration")) json_set_int(blk, "duration", took);
}

static void stamp_all(think_clock_t *c, const json_t *msg) {
    for (size_t i = 0; i < c->took.n; i++)
        if (c->took.v[i] >= 0) stamp_thinking(msg, (int)i, c->took.v[i]);
}

static void think_clock_cb(void *ud, const ai_event_t *ev) {
    think_clock_t *c = ud;
    if (ev->type == AI_EV_THINKING_START && ev->content_index >= 0) {
        clock_set(&c->since.v, &c->since.n, &c->since.cap, ev->content_index, mono_ms());
    } else if (ev->type == AI_EV_THINKING_END && ev->content_index >= 0 && (size_t)ev->content_index < c->since.n &&
               c->since.v[ev->content_index] >= 0) {
        int64_t took = mono_ms() - c->since.v[ev->content_index];
        c->since.v[ev->content_index] = -1;
        clock_set(&c->took.v, &c->took.n, &c->took.cap, ev->content_index, took);
        if (ev->partial) stamp_thinking(ev->partial, ev->content_index, took);
    } else if ((ev->type == AI_EV_DONE || ev->type == AI_EV_ERROR) && ev->partial) {
        stamp_all(c, ev->partial);
    }
    c->cb(c->ud, ev);
}

/* stream()/streamSimple(): one loop guard per request around the whole attempt (loop_guard.h) */
json_t *ai_stream(const ai_model_t *model, const ai_context_t *ctx, const ai_stream_opts_t *opts, ai_event_cb cb,
                  void *ud) {
    ai_stream_opts_t def;
    if (!opts) {
        ai_stream_opts_init(&def);
        opts = &def;
    }
    think_clock_t clk = {.cb = cb, .ud = ud};
    ai_event_cb scb = cb ? think_clock_cb : NULL;
    void *sud = cb ? (void *)&clk : NULL;
    json_t *r = ai_loop_guard_stream ? ai_loop_guard_stream(model, ctx, opts, scb, sud, stream_attempt)
                                     : stream_attempt(model, ctx, opts, scb, sud);
    stamp_all(&clk, r);
    vec_free(&clk.since);
    vec_free(&clk.took);
    describe_blank_failure(model, r);
    return r;
}

/* streamSimpleRequest's persistent check: the mode reaches only a Codex model that offers it, mapped to `disabled`
 * (requireSupportedEffort, standardEffort, codexWireEffort). Owned error text, NULL when the request may go out. */
static char *persistent_error(const ai_model_t *m, const ai_stream_opts_t *o) {
    if (o->reasoning != EFFORT_PERSISTENT) return NULL;
    if (!m->reasoning) return xasprintf("Model %s/%s does not support thinking", m->provider, m->id);
    sb_t l = SB_INIT;
    bool offered = false;
    json_t *it;
    json_arr_foreach(json_get_arr(m->thinking, "efforts"), i, it) {
        if (l.len) sb_append(&l, ", ");
        sb_append(&l, json_sv(it) ? json_sv(it) : "");
        offered |= str_eq(json_sv(it), "persistent");
    }
    if (!offered) {
        char *e = xasprintf("Thinking effort persistent is not supported by %s/%s. Supported efforts: %s", m->provider,
                            m->id, sb_cstr(&l));
        sb_free(&l);
        return e;
    }
    sb_free(&l);
    if (!str_eq(m->api, "openai-codex-responses")) return xstrdup("Persistent reasoning requires a supported Codex model");
    if (!str_eq(json_get_str(json_get_obj(m->thinking, "effortMap"), "persistent"), "disabled"))
        return xasprintf("Missing persistent reasoning mapping for %s/%s", m->provider, m->id);
    return NULL;
}

static json_t *stream_attempt(const ai_model_t *model, const ai_context_t *ctx, const ai_stream_opts_t *opts, ai_event_cb cb,
                              void *ud) {
    ai_stream_opts_t def;
    if (!opts) {
        ai_stream_opts_init(&def);
        opts = &def;
    }
    /* persistent is unused once reasoning is off: cleared, so the chat still goes out with reasoning disabled */
    ai_stream_opts_t unpersisted;
    if (opts->reasoning == EFFORT_PERSISTENT && (opts->disable_reasoning || opts->force_reasoning_off)) {
        unpersisted = *opts;
        unpersisted.reasoning = EFFORT_OFF;
        opts = &unpersisted;
    }
    char *perr = persistent_error(model, opts);
    if (perr) {
        json_t *m = ai_error_message(model, "error", perr);
        free(perr);
        if (cb) {
            ai_event_t ev = {.type = AI_EV_ERROR, .content_index = -1, .partial = m, .reason = "error"};
            cb(ud, &ev);
        }
        return m;
    }
    /* withSupportedSamplingParams: a model that rejects every sampling override, or a route that allows only some knobs,
     * never receives the others */
    ai_stream_opts_t sampled;
    if (!isnan(opts->temperature) || !isnan(opts->top_p) || opts->top_k > 0) {
        const json_t *sp = model_compat_get(model, "supportsSamplingParams");
        bool none = json_is_bool(sp) && !sp->u.b;
        bool dt = !isnan(opts->temperature) && (none || !ai_sampling_allowed(model, "temperature"));
        bool dp = !isnan(opts->top_p) && (none || !ai_sampling_allowed(model, "top_p"));
        bool dk = opts->top_k > 0 && (none || !ai_sampling_allowed(model, "top_k"));
        if (dt || dp || dk) {
            sampled = *opts;
            if (dt) sampled.temperature = NAN;
            if (dp) sampled.top_p = NAN;
            if (dk) sampled.top_k = 0;
            opts = &sampled;
        }
    }
    /* assertProviderEnabled: a provider the auth rules turn off is never called (nor probed), even with a key passed in */
    json_t *paused = paused_message(model, cb, ud);
    if (paused) return paused;
    if (!tp_unverified || !tp_stream || !catalog_model_variant || !model->thinking)
        return ai_stream_dispatch(model, ctx, opts, cb, ud);
    /* streamSimple: requests without an effort keep unknown thinking controls off the wire (withoutUnverifiedThinking) */
    if (tp_unverified(model->raw) && (opts->reasoning == EFFORT_OFF || opts->disable_reasoning || opts->force_reasoning_off)) {
        json_t *raw = json_clone(model->raw);
        json_del(raw, "thinking");
        json_set_bool(raw, "reasoning", false);
        ai_model_t *neutral = catalog_model_variant(model, raw, false);
        json_t *r = ai_stream_dispatch(neutral, ctx, opts, cb, ud);
        catalog_model_free(neutral);
        return r;
    }
    return tp_stream(model, ctx, opts, cb, ud); /* withProbedThinking */
}

/* normalizeMandatoryReasoningOptions: mandatory-reasoning endpoints (thinking.requiresEffort, not suppressWhenOff) reject
 * disabled or omitted thinking, so an effort-less request runs at defaultSupportedEffort (the effort routed to the
 * default wire id, else the lowest supported one). EFFORT_OFF when the request keeps its options. */
static ai_effort_t mandatory_reasoning_floor(const ai_model_t *m, const ai_stream_opts_t *o) {
    const json_t *th = m->thinking;
    if (!m->reasoning || !th || !json_get_bool(th, "requiresEffort", false) || json_get_bool(th, "suppressWhenOff", false))
        return EFFORT_OFF;
    if (o->reasoning != EFFORT_OFF && !o->disable_reasoning && !o->force_reasoning_off) return EFFORT_OFF;
    json_t *efforts = json_get_arr(th, "efforts");
    if (json_len(efforts) == 0) return EFFORT_OFF;
    json_t *routing = json_get_obj(th, "effortRouting");
    const char *wire = json_get_str(m->raw, "requestModelId");
    for (int pass = routing && wire ? 0 : 1; pass < 2; pass++)
        for (int e = EFFORT_MINIMAL; e <= EFFORT_MAX; e++) {
            bool listed = false;
            json_t *it;
            json_arr_foreach(efforts, i, it) if (str_eq(json_sv(it), effort_name((ai_effort_t)e))) listed = true;
            if (listed && (pass == 1 || str_eq(json_get_str(routing, effort_name((ai_effort_t)e)), wire))) return (ai_effort_t)e;
        }
    ai_effort_t first;
    return effort_parse(json_sv(json_at(efforts, 0)), &first) == 0 ? first : EFFORT_OFF;
}

typedef struct {
    ai_event_cb cb;
    void *ud;
    md_wire_t *wire;
} defuse_ud_t;

/* a block is shared by its toolcall_end event and the final message: restored where it is first seen */
static void defuse_cb(void *ud, const ai_event_t *ev) {
    defuse_ud_t *d = ud;
    if (ev->type == AI_EV_TOOLCALL_END && ev->block) md_wire_restore_call(d->wire, (json_t *)ev->block);
    else if ((ev->type == AI_EV_DONE || ev->type == AI_EV_ERROR) && ev->partial) md_wire_restore_message(d->wire, (json_t *)ev->partial);
    if (d->cb) d->cb(d->ud, ev);
}

json_t *ai_stream_dispatch(const ai_model_t *model, const ai_context_t *ctx, const ai_stream_opts_t *opts, ai_event_cb cb,
                           void *ud) {
    ai_stream_fn fn;
    ai_stream_opts_t def;
    if (!opts) {
        ai_stream_opts_init(&def);
        opts = &def;
    }
    ai_stream_opts_t tiered;
    bool withheld_tier = false;
    if (opts->has_service_tiers) { /* effectiveServiceTier(model): the entry for this model's family */
        tiered = *opts;
        tiered.service_tier = ai_resolve_model_service_tier(&opts->service_tiers, model);
        /* a credential known not to offer the requested tier serves at standard speed (stream.ts withheldTier) */
        if (tiered.service_tier && opts->service_tier_refused && opts->service_tier_refused(opts->fast_mode_ud, model, tiered.service_tier)) {
            tiered.service_tier = NULL;
            withheld_tier = true;
        }
        opts = &tiered;
    }
    ai_stream_opts_t mandatory;
    ai_effort_t floor = mandatory_reasoning_floor(model, opts);
    if (floor != EFFORT_OFF) {
        mandatory = *opts;
        mandatory.reasoning = floor;
        mandatory.disable_reasoning = mandatory.force_reasoning_off = false;
        opts = &mandatory;
    }
    json_t *paused = paused_message(model, cb, ud);
    if (paused) return paused;
    ai_transport_t t;
    char *terr = NULL;
    if (ai_transport_prepare(model, ctx, opts, &t, &terr) != 0) {
        json_t *m = ai_error_message(model, "error", terr ? terr : "provider configuration error");
        free(terr);
        ai_transport_free(&t);
        if (cb) {
            ai_event_t ev = {.type = AI_EV_ERROR, .content_index = -1, .partial = m, .reason = "error"};
            cb(ud, &ev);
        }
        return m;
    }
    fn = ai_lookup_api(t.model.api);
    if (!fn) {
        char *e = xasprintf("Unsupported API \"%s\" for model %s/%s", t.model.api, model->provider, model->id);
        json_t *m = ai_error_message(model, "error", e);
        free(e);
        ai_transport_free(&t);
        if (cb) {
            ai_event_t ev = {.type = AI_EV_ERROR, .content_index = -1, .partial = m, .reason = "error"};
            cb(ud, &ev);
        }
        return m;
    }
    const ai_model_t *outer = g_req_model;
    g_req_model = &t.model;
    g_req_status = 0;
    /* withDefusedToolMarkup: the wire copy with live markup defused, the reply's call arguments restored */
    ai_context_t wire_ctx;
    defuse_ud_t du = {.cb = cb, .ud = ud, .wire = md_wire_defuse(&t.model, ctx, &wire_ctx)};
    if (du.wire) {
        cb = defuse_cb;
        ud = &du;
    }
    /* healLeakedThinking: leaked reasoning markup becomes thinking blocks live, except on official endpoints */
    leaked_thinking_t *heal = ai_reaches_official_endpoint(&t.model) ? NULL : leaked_thinking_new(cb, ud);
    json_t *r = heal ? leaked_thinking_finish(heal, ai_stream_guarded(fn, &t.model, &wire_ctx, &t.opts, leaked_thinking_cb, heal))
                     : ai_stream_guarded(fn, &t.model, &wire_ctx, &t.opts, cb, ud);
    leaked_thinking_free(heal);
    if (du.wire) {
        md_wire_restore_message(du.wire, r);
        md_wire_free(du.wire);
    }
    g_req_model = outer;
    if (g_req_status && str_eq(json_get_str(r, "stopReason"), "error") && !json_get(r, "errorStatus"))
        json_set_int(r, "errorStatus", g_req_status);
    g_req_status = 0;
    ai_transport_finish(&t, r);
    ai_transport_free(&t);
    if (withheld_tier && r) ai_message_disable_feature(r, "service-tier");
    return r;
}

void ai_message_disable_feature(json_t *msg, const char *feature) {
    json_t *arr = json_get_arr(msg, "disabledFeatures"), *x;
    json_arr_foreach(arr, i, x) if (str_eq(json_sv(x), feature)) return;
    if (!arr) {
        arr = json_arr();
        json_set(msg, "disabledFeatures", arr);
    }
    json_push_str(arr, feature);
}

json_t *ai_complete(const ai_model_t *model, const ai_context_t *ctx, const ai_stream_opts_t *opts) {
    return ai_stream(model, ctx, opts, NULL, NULL);
}

char *ai_message_text(const json_t *msg) {
    sb_t b = SB_INIT;
    json_t *c = json_get(msg, "content");
    if (json_is_str(c)) return xstrdup(json_sv(c));
    json_t *blk;
    json_arr_foreach(c, i, blk) {
        if (str_eq(json_get_str(blk, "type"), "text")) sb_append(&b, json_get_str(blk, "text"));
    }
    return sb_detach(&b);
}

/* ---------- HTTP helpers ---------- */

char *ai_rewrite_url(const char *url) {
    const char *rw = env_get("OMC_PROVIDER_URL_REWRITE");
    char *out = NULL;
    if (rw && *rw && url) {
        strvec_t parts = str_split(rw, ",");
        for (size_t i = 0; i < parts.n && !out; i++) {
            char *eq = strchr(parts.v[i], '=');
            if (!eq) continue;
            *eq = 0;
            char *from = str_trim(parts.v[i]), *to = str_trim(eq + 1);
            if (*from && str_starts(url, from)) out = xasprintf("%s%s", to, url + strlen(from));
            free(from);
            free(to);
        }
        strvec_free(&parts);
    }
    return out ? out : xstrdup(url ? url : "");
}

void ai_apply_headers(http_headers_t *h, const ai_model_t *m, const ai_stream_opts_t *o) {
    const char *k;
    json_t *v;
    if (m && json_is_obj(m->headers)) {
        json_obj_foreach(m->headers, i, k, v) {
            if (json_is_str(v)) http_headers_set(h, k, json_sv(v));
        }
    }
    if (o && json_is_obj(o->headers)) {
        json_obj_foreach(o->headers, i, k, v) {
            if (json_is_str(v)) http_headers_set(h, k, json_sv(v));
        }
    }
}

char *ai_extract_error(int status, const char *body) {
    json_t *j = body ? json_parse_str(body) : NULL;
    char *msg = NULL;
    if (j) {
        json_t *e = json_get(j, "error");
        const char *s = NULL;
        if (json_is_obj(e)) s = json_get_str(e, "message");
        else if (json_is_str(e)) s = json_sv(e);
        if (!s) s = json_get_str(j, "message");
        if (!s) s = json_get_str(j, "detail");
        if (!s && json_is_arr(j)) {
            json_t *first = json_at(j, 0);
            json_t *fe = json_get(first, "error");
            if (fe) s = json_get_str(fe, "message");
        }
        if (s) msg = xstrdup(s);
        json_free(j);
    }
    if (!msg) {
        if (body && *body) {
            size_t n = strlen(body);
            msg = n > 600 ? xasprintf("%.600s…", body) : xstrdup(body);
        } else {
            msg = xstrdup("(empty response)");
        }
    }
    char *r = status ? xasprintf("%d %s", status, msg) : xstrdup(msg);
    free(msg);
    return r;
}

const char *ai_cache_affinity_session(const ai_stream_opts_t *o) {
    const char *route = o->cache_affinity_session_id ? o->cache_affinity_session_id : o->parent_session_id;
    if (str_empty(route)) return NULL;
    const char *ret = o->cache_retention ? o->cache_retention : env_get("PI_CACHE_RETENTION");
    return str_eq(ret, "none") ? NULL : route;
}

void ai_apply_inference_headers(http_headers_t *h, const ai_model_t *m, const char *session_id,
                                const char *affinity_session_id, ai_protocol_t protocol, bool compat_headers) {
    const char *backend = json_get_str(m->raw, "providerType") ? json_get_str(m->raw, "providerType") : m->provider;
    if (str_eq(backend, "vercel-ai-gateway")) {
        if (!http_headers_get(h, "http-referer")) http_headers_set(h, "http-referer", "https://github.com/can1357/oh-my-pi");
        if (!http_headers_get(h, "x-title")) http_headers_set(h, "x-title", OMC_NAME);
    }
    bool opencode = str_eq(backend, "opencode-go") || str_eq(backend, "opencode-zen");
    if (str_empty(session_id)) return;
    /* routing headers carry the affinity session (a side request's parent); identity headers keep the request's own */
    const char *routing = !str_empty(affinity_session_id) ? affinity_session_id : session_id;
    /* a host with its own session header gets only that; every other OpenAI- or Anthropic-protocol host also gets
     * `x-session-id`, which most gateways and proxies route on (a caller-set value wins) */
    bool host_header = opencode || (compat_headers && (!str_empty(model_compat_str(m, "sessionHeader")) ||
                                                       !str_empty(model_compat_str(m, "promptCacheSessionHeader"))));
    if (protocol == AI_PROTO_ANTHROPIC) {
        http_headers_set(h, "X-Claude-Code-Session-Id", session_id);
        host_header = host_header || str_eq(backend, "anthropic"); /* official Anthropic keeps Claude Code's set */
    } else if (protocol == AI_PROTO_OPENAI && str_eq(backend, "openai")) {
        /* codex-rs build_session_headers: hyphenated ids on every auth path; a root thread's session = thread id */
        http_headers_set(h, "session-id", routing); /* gateways route prompt-cache affinity by it */
        http_headers_set(h, "thread-id", session_id);
        http_headers_set(h, "x-client-request-id", session_id);
        host_header = true;
    } else if (str_eq(backend, "openai-codex")) {
        host_header = true; /* the Codex transport sets codex-rs's session headers itself */
    }
    if (!host_header && protocol != AI_PROTO_GOOGLE && !http_headers_get(h, "x-session-id"))
        http_headers_set(h, "x-session-id", routing);
    /* compat additiveSessionHeader rides next to the protocol's session headers (Copilot's `/v1/messages` answers
     * `msg_blocked` without `X-Client-Session-Id`) */
    const char *additive = model_compat_str(m, "additiveSessionHeader");
    if (!str_empty(additive) && !http_headers_get(h, additive)) http_headers_set(h, additive, session_id);
    if (opencode) {
        if (!http_headers_get(h, "User-Agent")) http_headers_set(h, "User-Agent", OMC_NAME "/" OMC_VERSION);
        /* side requests ride their parent conversation's id, so they land on the worker holding its prompt cache */
        http_headers_set(h, "x-opencode-session", routing);
    }
}

/* ---------- unresolved blob image references (utils/blob-ref.ts) ---------- */

static bool blob_hash(const char *h, size_t n) {
    if (n != 64) return false;
    for (size_t i = 0; i < n; i++)
        if (!((h[i] >= '0' && h[i] <= '9') || (h[i] >= 'a' && h[i] <= 'f'))) return false;
    return true;
}

bool ai_is_unresolved_blob_ref(const char *v) {
    static const char pfx[] = "blob:sha256:";
    if (!v) return false;
    if (!strncmp(v, pfx, sizeof pfx - 1)) return blob_hash(v + sizeof pfx - 1, strlen(v + sizeof pfx - 1));
    /* /^data:[^;,]+;base64,(blob:sha256:[a-f0-9]{64})$/ */
    if (strncmp(v, "data:", 5)) return false;
    const char *p = v + 5, *q = p;
    while (*q && *q != ';' && *q != ',') q++;
    if (q == p || strncmp(q, ";base64,", 8)) return false;
    q += 8;
    return !strncmp(q, pfx, sizeof pfx - 1) && blob_hash(q + sizeof pfx - 1, strlen(q + sizeof pfx - 1));
}

bool ai_unresolved_blob_image(const json_t *img) {
    return !json_get_str(img, "url") && ai_is_unresolved_blob_ref(json_get_str(img, "data"));
}

/* ---------- GitHub Copilot AI credits (providers/github-copilot-billing.ts) ---------- */

extern const json_t *compat_catalog_policy(const char *provider, const char *api, const char *id, const char *key)
    __attribute__((weak));

bool ai_reports_aiu(const ai_model_t *m) {
    if (!m || !compat_catalog_policy) return false;
    const char *backend = json_get_str(m->raw, "providerType") ? json_get_str(m->raw, "providerType") : m->provider;
    const json_t *v = compat_catalog_policy(backend, m->api, m->id, "reportsAiu");
    return json_is_bool(v) && v->u.b;
}

bool ai_reports_completions_cost(const ai_model_t *m) {
    if (!m || !compat_catalog_policy) return false;
    const json_t *v = compat_catalog_policy(m->provider, m->api, m->id, "reportsCompletionsCost");
    return json_is_bool(v) && v->u.b;
}

static bool finite_nonneg(const json_t *v, double *out) {
    if (!json_is_num(v)) return false;
    double d = v->u.num.d;
    if (!isfinite(d) || d < 0) return false;
    *out = d;
    return true;
}

void ai_copilot_usage_frame(json_t *usage, const json_t *event) {
    /* parseCopilotUsageFrame: unknown, never zero, without a valid total_nano_aiu */
    const json_t *f = json_get_obj(event, "copilot_usage");
    double nano;
    if (!usage || !f || !finite_nonneg(json_get(f, "total_nano_aiu"), &nano)) return;
    json_t *aiu = json_obj();
    json_set_num(aiu, "nano", nano);
    static const char *const types[][2] = {{"input", "input"}, {"cache_read", "cacheRead"}, {"cache_write", "cacheWrite"},
                                           {"output", "output"}};
    json_t *by = NULL, *row;
    json_arr_foreach(json_get_arr(f, "token_details"), i, row) {
        const char *tt = json_get_str(row, "token_type");
        const char *key = NULL;
        for (size_t k = 0; tt && k < ARRAY_LEN(types) && !key; k++)
            if (!strcmp(tt, types[k][0])) key = types[k][1];
        double count, per, size;
        if (!key || !finite_nonneg(json_get(row, "token_count"), &count) || !finite_nonneg(json_get(row, "cost_per_batch"), &per) ||
            !finite_nonneg(json_get(row, "batch_size"), &size) || size == 0)
            continue;
        if (!by) by = json_obj();
        json_set_num(by, key, json_get_num(by, key, 0) + count * per / size);
    }
    if (by) json_set(aiu, "nanoByType", by);
    json_set(usage, "aiu", aiu);
}

void ai_copilot_mark_missing(const ai_model_t *m, json_t *msg) {
    json_t *usage = json_get_obj(msg, "usage");
    if (!usage || json_get(usage, "aiu") || !ai_reports_aiu(m)) return;
    const char *stop = json_get_str(msg, "stopReason");
    /* a call that ended before any token or content never reached the frame */
    if ((str_eq(stop, "error") || str_eq(stop, "aborted")) && json_get_int(usage, "totalTokens", 0) == 0 &&
        json_len(json_get(msg, "content")) == 0)
        return;
    json_set_bool(usage, "aiuMissing", true);
}

/* ---------- provider error text and the rejected-request dump (http-inspector.ts, openai-http.ts, classes.ts) ---------- */

static char *trimmed_copy(const char *s) {
    if (!s) return xstrdup("");
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) n--;
    return xstrndup(s, n);
}

/* ---------- HTML error pages (error/html-body.ts) ---------- */

static bool html_word_ch(char c) { return isalnum((unsigned char)c) || c == '_'; }

/* `name` at p, case-insensitive, followed by a word boundary (\b) */
static bool html_name_at(const char *p, const char *name) {
    size_t n = strlen(name);
    return !strncasecmp(p, name, n) && !html_word_ch(p[n]);
}

bool ai_html_error_body(const char *body, const char *content_type) {
    if (content_type && strcasestr(content_type, "text/html")) return true;
    if (!body) return false;
    while (isspace((unsigned char)*body)) body++;
    if (!strncasecmp(body, "<html", 5) && !html_word_ch(body[5])) return true;
    if (strncasecmp(body, "<!doctype", 9) || !isspace((unsigned char)body[9])) return false;
    const char *p = body + 9;
    while (isspace((unsigned char)*p)) p++;
    return html_name_at(p, "html");
}

/* cleanHtmlFragment: tags to spaces, the common entities decoded (one pass), whitespace runs collapsed, trimmed, and cut
 * at 200 UTF-16 units */
static char *html_clean_fragment(const char *s, size_t n) {
    static const char *const ent[][2] = {{"&amp;", "&"},   {"&lt;", "<"},   {"&gt;", ">"},    {"&quot;", "\""},
                                         {"&#39;", "'"},   {"&#x27;", "'"}, {"&apos;", "'"},  {"&nbsp;", " "}};
    sb_t t = SB_INIT;
    for (size_t i = 0; i < n;) {
        if (s[i] == '<') {
            const char *gt = memchr(s + i, '>', n - i);
            if (gt) {
                sb_putc(&t, ' ');
                i = (size_t)(gt - s) + 1;
                continue;
            }
        }
        sb_putc(&t, s[i++]);
    }
    sb_t d = SB_INIT;
    for (size_t i = 0; i < t.len;) {
        size_t k = 0;
        if (t.s[i] == '&')
            for (; k < ARRAY_LEN(ent); k++)
                if (!strncasecmp(t.s + i, ent[k][0], strlen(ent[k][0]))) break;
        if (t.s[i] == '&' && k < ARRAY_LEN(ent)) {
            sb_append(&d, ent[k][1]);
            i += strlen(ent[k][0]);
        } else {
            sb_putc(&d, t.s[i++]);
        }
    }
    sb_free(&t);
    sb_t o = SB_INIT;
    size_t units = 0;
    bool space = false;
    for (size_t i = 0; i < d.len;) {
        if (isspace((unsigned char)d.s[i])) {
            space = true;
            i++;
            continue;
        }
        if (space && o.len) {
            if (++units > 200) break;
            sb_putc(&o, ' ');
        }
        space = false;
        unsigned char c = (unsigned char)d.s[i];
        size_t len = c < 0x80 ? 1 : c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1;
        if (i + len > d.len) len = d.len - i;
        units += len == 4 ? 2 : 1;
        if (units > 200) break;
        sb_appendn(&o, d.s + i, len);
        i += len;
    }
    sb_free(&d);
    return sb_detach(&o);
}

char *ai_wrap_tool_result_json(const char *text, bool is_error) {
    json_t *o = json_obj();
    json_set_str(o, is_error ? "error" : "output", text ? text : "");
    char *s = json_dump_js(o);
    json_free(o);
    return s;
}

char *ai_summarize_html_error(const char *body, int status, const char *content_type) {
    if (!ai_html_error_body(body, content_type)) return NULL;
    if (!body) body = "";
    /* <title\b[^>]*>([\s\S]*?)</title> */
    for (const char *p = strcasestr(body, "<title"); p; p = strcasestr(p + 1, "<title")) {
        if (html_word_ch(p[6])) continue;
        const char *gt = strchr(p + 6, '>');
        const char *end = gt ? strcasestr(gt + 1, "</title>") : NULL;
        if (!end) break;
        char *title = html_clean_fragment(gt + 1, (size_t)(end - gt - 1));
        if (*title) return title;
        free(title);
        break;
    }
    /* script/style/noscript/svg blocks dropped; an unterminated one (body cut by the capture cap) runs to the end */
    static const char *const noise[] = {"script", "style", "noscript", "svg"};
    sb_t b = SB_INIT;
    for (const char *p = body; *p;) {
        size_t k = ARRAY_LEN(noise);
        const char *gt = NULL;
        if (*p == '<')
            for (k = 0; k < ARRAY_LEN(noise); k++)
                if (html_name_at(p + 1, noise[k]) && (gt = strchr(p + 1, '>'))) break;
        if (k == ARRAY_LEN(noise)) {
            sb_putc(&b, *p++);
            continue;
        }
        size_t nl = strlen(noise[k]);
        const char *q = gt + 1, *stop = NULL;
        for (const char *c = strstr(q, "</"); c && !stop; c = strstr(c + 1, "</")) {
            if (strncasecmp(c + 2, noise[k], nl)) continue;
            const char *r = c + 2 + nl;
            while (isspace((unsigned char)*r)) r++;
            if (*r == '>') stop = r + 1;
        }
        sb_putc(&b, ' ');
        p = stop ? stop : p + strlen(p);
    }
    char *stripped = html_clean_fragment(b.s ? b.s : "", b.len);
    sb_free(&b);
    if (*stripped) return stripped;
    free(stripped);
    return status ? xasprintf("HTTP %d HTML error page", status) : xstrdup("HTML error page");
}

/* getStringProperty: a string that is not blank */
static const char *nonblank_prop(const json_t *o, const char *k) {
    const char *v = json_get_str(o, k);
    if (!v) return NULL;
    for (const char *p = v; *p; p++)
        if (!isspace((unsigned char)*p)) return v;
    return NULL;
}

/* createOpenAIHttpError's message merged with the captured body: `<status> <detail>` carrying the core message once,
 * plus the ` (type=… param=… code=…)` suffix of the payload (formatCapturedHttpErrorParts) */
static char *openai_error_text(int status, const char *raw, const char *notice, const char *content_type) {
    char *body = trimmed_copy(raw);
    if (!*body) {
        free(body);
        return xasprintf("%d status code (no body)%s%s", status, notice ? " " : "", notice ? notice : "");
    }
    json_t *j = json_parse_str(body);
    /* captureOpenAIHttpError: a body that is no JSON but an HTML page is reduced to its summary */
    char *html = j ? NULL : ai_summarize_html_error(raw, status, content_type);
    if (html) {
        free(body);
        body = html;
    }
    const json_t *obj = json_is_obj(j) ? j : NULL;
    const json_t *eo = json_get_obj(obj, "error");
    const char *es = json_get_str(obj, "error");
    const char *emsg = eo ? json_get_str(eo, "message") : NULL;
    /* parseEnvelope */
    const char *detail = body;
    if (eo) detail = emsg && *emsg ? emsg : body;
    else if (es && *es) detail = es;
    else if (json_get_str(obj, "message") && *json_get_str(obj, "message")) detail = json_get_str(obj, "message");
    /* formatCapturedHttpErrorParts */
    const char *core = body;
    sb_t suffix = SB_INIT;
    if (obj) {
        const json_t *ep = eo ? eo : obj;
        core = nonblank_prop(ep, "message");
        if (!core) core = nonblank_prop(obj, "message");
        if (!core && !eo) core = nonblank_prop(obj, "error");
        if (!core) core = body;
        static const char *const keys[] = {"type", "param", "code"};
        int n = 0;
        for (size_t i = 0; i < ARRAY_LEN(keys); i++) {
            const char *v = nonblank_prop(ep, keys[i]);
            if (!v) v = nonblank_prop(obj, keys[i]);
            if (v) {
                sb_appendf(&suffix, "%s%s=%s", n ? " " : " (", keys[i], v);
                n++;
            }
        }
        if (n) sb_putc(&suffix, ')');
    }
    /* mergeCapturedBody */
    char *msg = xasprintf("%d %s%s%s", status, detail, notice ? " " : "", notice ? notice : "");
    char *r;
    if (strstr(msg, core)) r = suffix.len && !strstr(msg, suffix.s) ? xasprintf("%s%s", msg, suffix.s) : xstrdup(msg);
    else r = xasprintf("%s\n%s%s", msg, core, suffix.len ? suffix.s : "");
    free(msg);
    sb_free(&suffix);
    /* readOpenRouterRawMetadata: some providers behind OpenRouter explain themselves here */
    const char *rawm = nonblank_prop(json_get_obj(eo, "metadata"), "raw");
    if (rawm) {
        char *t = trimmed_copy(rawm);
        char *r2 = xasprintf("%s\n%s", r, t);
        free(t);
        free(r);
        r = r2;
    }
    json_free(j);
    free(body);
    return r;
}

/* formatCapturedHttpErrorParts' text: core message and type/param/code suffix, "" for a blank body. Owned. */
static char *captured_error_text(const char *raw) {
    char *body = trimmed_copy(raw);
    if (!*body) return body;
    json_t *j = json_parse_str(body);
    const json_t *obj = json_is_obj(j) ? j : NULL;
    sb_t b = SB_INIT;
    if (!obj) {
        sb_append(&b, body);
    } else {
        const json_t *eo = json_get_obj(obj, "error");
        const json_t *ep = eo ? eo : obj;
        const char *core = nonblank_prop(ep, "message");
        if (!core) core = nonblank_prop(obj, "message");
        if (!core && !eo) core = nonblank_prop(obj, "error");
        sb_append(&b, core ? core : body);
        static const char *const keys[] = {"type", "param", "code"};
        int n = 0;
        for (size_t i = 0; i < ARRAY_LEN(keys); i++) {
            const char *v = nonblank_prop(ep, keys[i]);
            if (!v) v = nonblank_prop(obj, keys[i]);
            if (v) {
                sb_appendf(&b, "%s%s=%s", n ? " " : " (", keys[n], v);
                n++;
            }
        }
        if (n) sb_putc(&b, ')');
    }
    json_free(j);
    free(body);
    return sb_detach(&b);
}

/* AnthropicApiError.fromResponse: the body as it came, cut at 64 KiB */
static char *anthropic_error_text(int status, const char *raw, const char *content_type) {
    char *body = trimmed_copy(raw);
    char *r;
    json_t *j = *body ? json_parse_str(body) : NULL;
    /* a body that is no JSON but an HTML page is reduced to its summary */
    char *html = *body && !j ? ai_summarize_html_error(body, status, content_type) : NULL;
    json_free(j);
    if (html) {
        free(body);
        body = html;
    }
    if (!*body) r = xasprintf("%d status code (no body)", status);
    else if (strlen(body) > 64 * 1024) r = xasprintf("%d %.*s\n[Response body truncated after 64 KiB]", status, 64 * 1024, body);
    else r = xasprintf("%d %s", status, body);
    free(body);
    return r;
}

/* OpenAIHttpError's message alone: azure-openai-responses hands finalize no captured response */
static char *azure_error_text(int status, const char *raw) {
    char *body = trimmed_copy(raw);
    char *r;
    if (!*body) {
        r = xasprintf("%d status code (no body)", status);
    } else {
        json_t *j = json_parse_str(body);
        const json_t *eo = json_is_obj(j) ? json_get_obj(j, "error") : NULL;
        const char *es = json_is_obj(j) ? json_get_str(j, "error") : NULL;
        const char *top = json_is_obj(j) ? json_get_str(j, "message") : NULL;
        const char *detail = body;
        if (eo) detail = json_get_str(eo, "message") && *json_get_str(eo, "message") ? json_get_str(eo, "message") : body;
        else if (es && *es) detail = es;
        else if (top && *top) detail = top;
        r = xasprintf("%d %.4096s", status, detail); /* MAX_DETAIL_CHARS */
        json_free(j);
    }
    free(body);
    return r;
}

/* OllamaApiError over the captured body (mergeCapturedBody: the message never holds it) */
static char *ollama_error_text(int status, const char *url, const char *raw) {
    char *captured = captured_error_text(raw);
    char *r = *captured ? xasprintf("HTTP %d from %s\n%s", status, url, captured) : xasprintf("HTTP %d from %s", status, url);
    free(captured);
    return r;
}

const char *ai_http_status_text(int status) {
    switch (status) {
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 402: return "Payment Required";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 422: return "Unprocessable Entity";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default: return "";
    }
}

/* parseCodexError: friendlyMessage || error.message || the raw body || the status text */
static char *codex_error_text(int status, const char *raw, const http_headers_t *h) {
    const char *body = raw ? raw : "";
    const char *status_text = ai_http_status_text(status);
    json_t *j = json_parse_str(body);
    const json_t *err = json_is_obj(j) ? json_get_obj(j, "error") : NULL;
    const char *code = json_get_str(err, "code");
    if (!code) code = json_get_str(err, "type");
    bool have_resets = json_is_num(json_get(err, "resets_at"));
    double err_resets = json_get_num(err, "resets_at", 0);
    double primary = 0, secondary = 0, pused = -1, sused = -1;
    const char *v;
    if ((v = http_headers_get(h, "x-codex-primary-reset-at"))) primary = atof(v);
    if ((v = http_headers_get(h, "x-codex-secondary-reset-at"))) secondary = atof(v);
    if ((v = http_headers_get(h, "x-codex-primary-used-percent"))) pused = atof(v);
    if ((v = http_headers_get(h, "x-codex-secondary-used-percent"))) sused = atof(v);
    char *friendly = NULL;
    double resets = 0;
    if (code && (str_istr(code, "usage_limit_reached") || str_istr(code, "usage_not_included"))) {
        const char *plan = json_get_str(err, "plan_type");
        resets = have_resets ? err_resets : primary ? primary : secondary;
        sb_t b = SB_INIT;
        sb_append(&b, "You have hit your ChatGPT usage limit");
        if (plan && *plan) {
            char *low = xstrdup(plan);
            for (char *p = low; *p; p++) *p = (char)tolower((unsigned char)*p);
            sb_appendf(&b, " (%s plan)", low);
            free(low);
        }
        sb_putc(&b, '.');
        if (resets > 0) sb_appendf(&b, " Try again in ~%lld min.", (long long)MAX(0.0, llround((resets * 1000 - (double)now_ms()) / 60000.0)));
        friendly = sb_detach(&b);
    } else if (j && ((code && str_istr(code, "rate_limit_exceeded")) || status == 429)) {
        /* only the error's own resets_at or an exhausted window's reset; with both spent the later one */
        double exhausted = 0;
        if (pused >= 100 && primary > 0) exhausted = MAX(exhausted, primary);
        if (sused >= 100 && secondary > 0) exhausted = MAX(exhausted, secondary);
        resets = have_resets ? err_resets : exhausted;
        sb_t b = SB_INIT;
        sb_append(&b, "ChatGPT rate limit exceeded.");
        if (resets > 0) sb_appendf(&b, " Try again in ~%lld min.", (long long)MAX(0.0, llround((resets * 1000 - (double)now_ms()) / 60000.0)));
        friendly = sb_detach(&b);
    }
    char *r;
    const char *emsg = json_get_str(err, "message");
    if (friendly) r = friendly;
    else if (emsg && *emsg) r = xstrdup(emsg);
    else if (*body) r = xstrdup(body);
    else r = xstrdup(*status_text ? status_text : "Request failed");
    json_free(j);
    return r;
}

static char *http_error_text(int policy, int status, const char *url, const http_headers_t *h, const char *body) {
    switch (policy) {
    case AI_RETRY_ANTHROPIC: return anthropic_error_text(status, body, http_headers_get(h, "content-type"));
    case AI_RETRY_OPENAI: {
        if (g_req_model && str_eq(g_req_model->api, "azure-openai-responses")) return azure_error_text(status, body);
        /* captureOpenAIHttpError: headers do not reach persisted turns, so a zero x-ratelimit-limit-* allowance rides
         * in the text for the retry/rotation classifiers and the user (formatZeroAllowanceNotice) */
        const char *zero = status == 429 ? ai_zero_rate_limit_header(h) : NULL;
        if (!zero) return openai_error_text(status, body, NULL, http_headers_get(h, "content-type"));
        char *lname = str_lower(zero);
        char *notice = xasprintf("(%s: 0 \xe2\x80\x94 this plan grants no allowance for the model; switch models or upgrade the plan)", lname);
        char *t = openai_error_text(status, body, notice, http_headers_get(h, "content-type"));
        free(notice);
        free(lname);
        return t;
    }
    case AI_RETRY_OLLAMA: return ollama_error_text(status, url, body);
    case AI_RETRY_CODEX: return codex_error_text(status, body, h);
    default: return ai_extract_error(status, body);
    }
}

char *ai_rewrap_http_error(const char *text, const char *err) {
    const char *dump = err ? strstr(err, "\nraw-http-request") : NULL;
    const char *hint = err ? strstr(err, " retry-after-ms=") : NULL;
    if (hint && dump && hint > dump) hint = NULL;
    size_t hint_len = !hint ? 0 : dump ? (size_t)(dump - hint) : strlen(hint);
    return xasprintf("%s%.*s%s", text, (int)hint_len, hint ? hint : "", dump ? dump : "");
}

/* pruneHttpRequestDumps: walking newest first, `*.json` older than 7 days or past the 64 MiB running total go */
typedef struct {
    char *name;
    int64_t size;
    time_t mtime;
} req_dump_t;

static int req_dump_newest_first(const void *pa, const void *pb) {
    const req_dump_t *a = pa, *b = pb;
    if (a->mtime != b->mtime) return a->mtime > b->mtime ? -1 : 1;
    return -strcmp(a->name, b->name);
}

static void prune_request_dumps(const char *dir, const char *keep) {
    DIR *d = opendir(dir);
    if (!d) return;
    VEC(req_dump_t) v = {0};
    time_t now = time(NULL);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!str_ends(e->d_name, ".json")) continue;
        char *p = path_join(dir, e->d_name);
        struct stat st;
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) {
            req_dump_t x = {xstrdup(e->d_name), st.st_size, st.st_mtime};
            vec_push(&v, x);
        }
        free(p);
    }
    closedir(d);
    xqsort(v.v, v.n, sizeof *v.v, req_dump_newest_first);
    int64_t retained = 0;
    for (size_t i = 0; i < v.n; i++) {
        bool stay = str_eq(v.v[i].name, keep) || (now - v.v[i].mtime <= 7 * 24 * 3600 && retained + v.v[i].size <= 64LL * 1024 * 1024);
        if (stay) {
            retained += v.v[i].size;
        } else {
            char *p = path_join(dir, v.v[i].name);
            unlink(p);
            free(p);
        }
        free(v.v[i].name);
    }
    free(v.v);
}

/* sanitizeDump: the request a dump keeps (provider, api, model, method, url without its query, headers with
 * credential-like names redacted, body); owned */
json_t *ai_request_dump_payload(const ai_model_t *m, const char *url, const http_headers_t *headers, const char *body) {
    json_t *o = json_obj();
    json_set_str(o, "provider", m->provider);
    json_set_str(o, "api", m->api);
    json_set_str(o, "model", m->id);
    json_set_str(o, "method", "POST");
    const char *q = strchr(url, '?');
    if (q) json_set(o, "url", json_str_own(xasprintf("%.*s[redacted-query]", (int)(q - url), url)));
    else json_set_str(o, "url", url);
    json_t *hs = json_obj();
    static const char *const sensitive[] = {"key", "token", "secret", "auth", "credential", "cookie"};
    for (size_t i = 0; headers && i < headers->n; i++) {
        bool redact = false;
        for (size_t k = 0; k < ARRAY_LEN(sensitive) && !redact; k++) redact = str_istr(headers->v[i].name, sensitive[k]) != NULL;
        json_set_str(hs, headers->v[i].name, redact ? "[redacted]" : headers->v[i].value);
    }
    json_set(o, "headers", hs);
    json_t *b = body ? json_parse_str(body) : NULL;
    if (b) json_set(o, "body", b);
    else if (body) json_set_str(o, "body", body);
    return o;
}

/* writeRequestDump: `payload` under <root>/logs/http-400-requests (kept 7 days, 64 MB), then the file (or the write
 * failure) on a line after msg. Takes msg, returns the text to use. */
char *ai_write_request_dump(char *msg, const json_t *payload) {
    char *text = json_dump(payload, 2);
    uint64_t h = 1469598103934665603ULL; /* FNV-1a: only names the file */
    for (const char *p = text; *p; p++) h = (h ^ (unsigned char)*p) * 1099511628211ULL;
    char id[16];
    size_t n = 0;
    do {
        id[n++] = "0123456789abcdefghijklmnopqrstuvwxyz"[h % 36];
        h /= 36;
    } while (h && n < sizeof id - 1);
    id[n] = 0;
    char *root = path_join(omc_config_dir(), "logs/http-400-requests");
    char *name = xasprintf("%lld-%s.json", (long long)now_ms(), id);
    char *file = path_join(root, name);
    char *content = xasprintf("%s\n", text);
    fs_mkdir_p(root, 0700);
    char *r;
    if (fs_write_atomic(file, content, strlen(content), 0600) == 0) {
        prune_request_dumps(root, name);
        r = xasprintf("%s\nraw-http-request=%s", msg, file);
    } else {
        r = xasprintf("%s\nraw-http-request-save-failed=%s", msg, strerror(errno));
    }
    free(content);
    free(file);
    free(name);
    free(root);
    free(text);
    free(msg);
    return r;
}

/* appendRawHttpRequestDumpFor400: a 400 or 413 keeps its request, credentials redacted, and the error names the file.
 * Takes msg, returns the text to use. */
static char *with_request_dump(char *msg, int status, const char *url, const http_headers_t *headers, const char *body) {
    if ((status != 400 && status != 413) || !msg || !g_req_model) return msg;
    json_t *o = ai_request_dump_payload(g_req_model, url, headers, body);
    json_t *er = json_obj();
    json_set_int(er, "status", status);
    json_set_str(er, "message", msg);
    json_set(o, "errorResponse", er);
    char *r = ai_write_request_dump(msg, o);
    json_free(o);
    return r;
}

/* every dump line goes, also when later context (a retry fallback explanation) follows them (omp 2530993d44) */
char *ai_strip_request_dump_lines(const char *msg) {
    if (!msg) return NULL;
    sb_t b = SB_INIT;
    bool first = true;
    for (const char *p = msg;;) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        if (!str_starts(p, "raw-http-request=") && !str_starts(p, "raw-http-request-save-failed=")) {
            if (!first) sb_putc(&b, '\n');
            sb_appendn(&b, p, n);
            first = false;
        }
        if (!nl) break;
        p = nl + 1;
    }
    return sb_detach(&b);
}

typedef struct {
    int status;
    bool ok;
    bool got_data;
    sb_t errbody;
    sse_parser_t sse;
    http_data_cb raw_cb;
    ai_sse_cb sse_cb;
    void *ud;
    int abort_rc;
    http_headers_t hdrs; /* headers of a failed (non-2xx) attempt: retry hints */
    ai_post_ex_t *ex;
    const ai_observer_t *obs; /* opts->observer */
} sse_ctx_t;

static int on_hdr(void *ud, int status, const http_headers_t *h) {
    sse_ctx_t *c = ud;
    c->status = status;
    c->ok = status >= 200 && status < 300;
    if (c->ex && c->ex->on_headers) c->ex->on_headers(c->ex->hook_ud, status, h);
    if (c->obs && c->obs->on_response) c->obs->on_response(c->obs->ud, status, h, false);
    if (!c->ok && h)
        for (size_t i = 0; i < h->n; i++) http_headers_add(&c->hdrs, h->v[i].name, h->v[i].value);
    return 0;
}

static int on_body(void *ud, const char *data, size_t len) {
    sse_ctx_t *c = ud;
    if (!c->ok) {
        if (c->errbody.len < 65536) sb_appendn(&c->errbody, data, len);
        return 0;
    }
    c->got_data = true;
    if (c->raw_cb) {
        if (c->obs && c->obs->on_frame) c->obs->on_frame(c->obs->ud, NULL, len, NULL);
        int rc = c->raw_cb(c->ud, data, len);
        if (rc) c->abort_rc = rc;
        return rc;
    }
    int rc = sse_feed(&c->sse, data, len);
    if (rc) c->abort_rc = rc;
    return rc;
}

/* one dispatched SSE event: the observer sees it first (a stream without event names reads "message" here, which
 * omp's frames carry as a null event) */
static int on_sse_event(void *ud, const char *event, const char *data, size_t len) {
    sse_ctx_t *c = ud;
    if (c->obs && c->obs->on_frame) c->obs->on_frame(c->obs->ud, str_eq(event, "message") ? NULL : event, len, NULL);
    return c->sse_cb(c->ud, event, data, len);
}

static void on_sse_comment(void *ud, const char *text, size_t len) {
    sse_ctx_t *c = ud;
    char *t = xstrndup(text, len);
    c->obs->on_frame(c->obs->ud, NULL, 0, t);
    free(t);
}

static bool copilot_model_not_supported(const char *body) {
    json_t *j = body ? json_parse_str(body) : NULL;
    bool r = str_eq(json_get_str(json_get_obj(j, "error"), "code"), "model_not_supported");
    json_free(j);
    return r;
}


/* byte-level read timeout: 300 s, widened so it never fires before the stream watchdog (stream_guard.c) */
static int64_t http_idle_ms(const ai_stream_opts_t *opts, const ai_post_ex_t *ex) {
    int64_t t = ex && ex->idle_timeout_ms > 0 ? ex->idle_timeout_ms : 300000;
    if (opts && (opts->first_event_timeout_ms == 0 || opts->idle_timeout_ms == 0)) return MAX(t, 24LL * 3600 * 1000);
    if (opts && opts->first_event_timeout_ms > t) t = opts->first_event_timeout_ms;
    if (opts && opts->idle_timeout_ms > t) t = opts->idle_timeout_ms;
    return t;
}

/* transport retry policies (ai.h AI_RETRY_*) */
static int64_t policy_default_delay(int policy, int attempt) {
    static const int64_t ollama[] = {2000, 5000, 10000}; /* OLLAMA_RETRY_DELAYS_MS */
    int n = MIN(attempt, 30);
    switch (policy) {
    case AI_RETRY_OLLAMA: return ollama[MIN(attempt, 2)];
    case AI_RETRY_CODEX: return 500LL * (attempt + 1);     /* CODEX_RETRY_DELAY_MS * (attempt + 1) */
    default: return 500LL << n;                            /* fetchWithRetry: 500 ms * 2 ** attempt */
    }
}

/* calculateAnthropicRetryDelayMs: min(0.5 s * 2^n, 8 s) with up to 25% downward jitter */
static int64_t anthropic_backoff_ms(int attempt) {
    double secs = MIN(0.5 * (double)(1LL << MIN(attempt, 30)), 8.0);
    double jitter = 1 - ((double)rand() / ((double)RAND_MAX + 1)) * 0.25;
    return (int64_t)(secs * jitter * 1000);
}

/* LiteLLM concurrency-admission 429 (`rate_limit_type: max_parallel_requests`): session recovery owns it */
static bool admission_rejection(const http_headers_t *h, const char *body) {
    const char *t = http_headers_get(h, "rate_limit_type");
    if (t) {
        while (*t == ' ') t++;
        size_t n = strlen(t);
        while (n && t[n - 1] == ' ') n--;
        if (n == strlen("max_parallel_requests") && !strncmp(t, "max_parallel_requests", n)) return true;
    }
    const char *p = body ? strstr(body, "\"rate_limit_type\"") : NULL;
    if (!p) return false;
    p += strlen("\"rate_limit_type\"");
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p++ != ':') return false;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return !strncmp(p, "\"max_parallel_requests\"", strlen("\"max_parallel_requests\""));
}

/* formatErrorMessageWithRetryAfter: a final HTTP error carries the header timing as " retry-after-ms=N" */
static char *with_retry_after(char *msg, const http_headers_t *h) {
    if (!msg || strstr(msg, "retry-after-ms=")) return msg;
    int64_t ms = ai_retry_after_from_headers(h);
    if (ms < 0) return msg;
    char *r = xasprintf("%s retry-after-ms=%lld", msg, (long long)ms);
    free(msg);
    return r;
}

static void ctx_reset(sse_ctx_t *c, http_resp_t *resp) {
    http_resp_free(resp);
    sse_free(&c->sse);
    sb_free(&c->errbody);
    http_headers_free(&c->hdrs);
}

/* error/network-cause.ts networkFailureMessage over the transport's own wording (net/http.c). `requestUrl`'s host wins. */
char *ai_network_failure_message(const char *http_error, const char *url) {
    const char *e = http_error ? http_error : "";
    const char *kind = NULL, *detail = NULL;
    if (str_starts(e, "TLS certificate verification failed for ")) {
        kind = "tls";
        const char *sep = strstr(e, ": ");
        detail = sep ? sep + 2 : NULL;
    } else if (str_starts(e, "DNS lookup failed for ")) {
        if (strstr(e, "Temporary failure")) {
            kind = "offline";
            detail = "getaddrinfo EAI_AGAIN";
        } else {
            kind = "unreachable";
            detail = "getaddrinfo ENOTFOUND";
        }
    } else if (str_starts(e, "connect to ")) {
        if (strstr(e, "Connection refused")) kind = "refused";
        else if (strstr(e, "Network is unreachable")) kind = "offline", detail = "ENETUNREACH";
        else if (strstr(e, "No route to host")) kind = "offline", detail = "EHOSTUNREACH";
        else if (strstr(e, "timed out")) kind = "offline", detail = "ETIMEOUT";
    }
    if (!kind) return xstrdup(*e ? e : "network error");
    url_t u;
    char *host = NULL;
    if (url && url_parse(url, &u) == 0) {
        bool def_port = (str_eq(u.scheme, "https") && u.port == 443) || (str_eq(u.scheme, "http") && u.port == 80);
        host = def_port ? xstrdup(u.host) : xasprintf("%s:%d", u.host, u.port);
        url_free(&u);
    }
    char *d = detail ? xasprintf(" (%s)", detail) : xstrdup("");
    const char *h = host ? host : "the API host";
    char *msg;
    if (str_eq(kind, "offline"))
        msg = xasprintf("No internet connection: couldn't reach %s%s. Check your network or proxy and try again.", h, d);
    else if (str_eq(kind, "unreachable")) msg = xasprintf("Couldn't reach %s%s. Check the URL, your network, or proxy.", h, d);
    else if (str_eq(kind, "refused"))
        msg = xasprintf("Couldn't connect to %s (connection refused). Check that the server is running and reachable.", h);
    else
        msg = xasprintf("TLS certificate verification failed for %s%s. If you're behind a TLS-inspecting proxy, its CA may need "
                        "to be trusted.", h, d);
    free(d);
    free(host);
    return msg;
}

/* pi-utils formatDuration */
char *ai_format_duration(int64_t ms) {
    const int64_t SEC = 1000, MIN_ = 60 * SEC, HOUR = 60 * MIN_, DAY = 24 * HOUR;
    if (ms <= 0) return xstrdup("0ms");
    if (ms < SEC) return xasprintf("%lldms", (long long)ms);
    if (ms < MIN_) {
        int64_t tenths = (ms + 50) / 100; /* Math.round(ms / 100) */
        return tenths < 600 ? xasprintf("%lld.%llds", (long long)(tenths / 10), (long long)(tenths % 10)) : xstrdup("1m");
    }
    if (ms < HOUR) {
        int64_t m = ms / MIN_, sec = (ms % MIN_) / SEC;
        return sec ? xasprintf("%lldm%llds", (long long)m, (long long)sec) : xasprintf("%lldm", (long long)m);
    }
    if (ms < DAY) {
        int64_t h = ms / HOUR, m = (ms % HOUR) / MIN_;
        return m ? xasprintf("%lldh%lldm", (long long)h, (long long)m) : xasprintf("%lldh", (long long)h);
    }
    int64_t d = ms / DAY, h = (ms % DAY) / HOUR;
    return h ? xasprintf("%lldd%lldh", (long long)d, (long long)h) : xasprintf("%lldd", (long long)d);
}

/* unansweredRequestText: a transport that does not report upload progress names the elapsed time and the body's size only.
 * Retry classification takes any 4xx or 5xx figure in the text for an HTTP status, so "503ms" is written "0.5s" and "401.0KB"
 * "0.4MB"; a body under 0.1MB is left out (omp 9cbd061a5c, cf2b9937a1). Bun names a closed socket ECONNRESET. */
char *ai_unanswered_request_message(const http_resp_t *resp) {
    char *dur = resp->elapsed_ms < 1000 ? xasprintf("%.1fs", (double)resp->elapsed_ms / 1000) : ai_format_duration(resp->elapsed_ms);
    double mb = (double)resp->body_bytes / (1024.0 * 1024.0);
    char *size = mb < 0.1 ? xstrdup("") : xasprintf(", %.*fMB request body", mb < 100 ? 1 : 0, mb);
    char *msg = xasprintf("connection lost after %s%s, no response received (ECONNRESET)", dur, size);
    free(dur);
    free(size);
    return msg;
}

char *ai_connection_lost_message(const http_resp_t *resp) {
    char *dur = ai_format_duration(resp->elapsed_ms), *size = fmt_bytes(resp->body_bytes);
    char *code = resp->lost_code ? xasprintf(" (%s)", resp->lost_code) : xstrdup("");
    char *msg;
    if (resp->body_bytes == 0) msg = xasprintf("connection lost after %s, before any response%s", dur, code);
    else if (resp->body_sent)
        msg = xasprintf("connection lost after %s, after the %s request body was written to the socket, before any "
                        "response%s",
                        dur, size, code);
    else msg = xasprintf("connection lost after %s while uploading the %s request body; no response received%s", dur, size, code);
    free(dur);
    free(size);
    free(code);
    return msg;
}

/* the transports omp re-describes a rejected fetch on: postOpenAIStream, Codex, the Anthropic connection error.
 * The Cowork transport (direct HTTPS, no proxy) turns a connection lost after connect into the AnthropicConnectionError
 * "Connection error: <how far the body got>." (omp 0fc9f0ead9, a6e107e2b6, a0e27a294a) */
static char *network_failure_message(const http_resp_t *resp, const char *url, int policy, const ai_post_ex_t *ex) {
    if (policy == AI_RETRY_ANTHROPIC && ex && ex->cowork && resp->lost_before_response && !resp->via_proxy &&
        str_starts(url, "https://")) {
        char *lost = ai_connection_lost_message(resp);
        char *msg = xasprintf("Connection error: %s.", lost);
        free(lost);
        return msg;
    }
    if (resp->lost_before_response) {
        char *lost = ai_unanswered_request_message(resp);
        if (policy != AI_RETRY_ANTHROPIC) return lost;
        char *msg = xasprintf("Connection error: %s.", lost);
        free(lost);
        return msg;
    }
    if (policy == AI_RETRY_OPENAI || policy == AI_RETRY_CODEX || policy == AI_RETRY_ANTHROPIC)
        return ai_network_failure_message(resp->error, url);
    return xstrdup(resp->error ? resp->error : "network error");
}

static int stream_post_url(const char *url, http_headers_t *headers, const char *body, const ai_stream_opts_t *opts,
                           ai_sse_cb sse_cb, http_data_cb raw_cb, void *ud, int *status, char **err, ai_post_ex_t *ex) {
    if (!http_headers_get(headers, "Content-Type")) http_headers_add(headers, "Content-Type", "application/json");
    if (sse_cb && !http_headers_get(headers, "Accept")) http_headers_add(headers, "Accept", "text/event-stream");
    int max_retries = opts && opts->max_retries > 0 && !opts->single_http_attempt ? opts->max_retries : 0;
    int policy = opts ? opts->retry_policy : AI_RETRY_FETCH;
    /* the per-delay cap: maxRetryDelayMs for anthropic, codex and the openai wire (postOpenAIStream, omp 818d587ca4),
     * fetchWithRetry's 60 s default elsewhere */
    int64_t max_delay = 60000;
    if ((policy == AI_RETRY_ANTHROPIC || policy == AI_RETRY_CODEX || policy == AI_RETRY_OPENAI) && opts &&
        opts->max_retry_delay_ms)
        max_delay = opts->max_retry_delay_ms;
    *err = NULL;
    *status = 0;
    const char *identity_retry = NULL; /* Copilot identity the one-shot denial retry switched to */
    for (int attempt = 0;; attempt++) {
        sse_ctx_t c = {0};
        c.sse_cb = sse_cb;
        c.raw_cb = raw_cb;
        c.ud = ud;
        c.ex = ex;
        c.obs = opts ? opts->observer : NULL;
        if (sse_cb) {
            sse_init(&c.sse, on_sse_event, &c);
            if (c.obs && c.obs->on_frame) c.sse.on_comment = on_sse_comment;
        }
        http_req_t req = {.method = "POST",
                          .url = url,
                          .headers = headers,
                          .body = body,
                          .body_len = strlen(body),
                          .idle_timeout_ms = http_idle_ms(opts, ex),
                          .on_headers = on_hdr,
                          .on_data = on_body,
                          .ud = &c,
                          .cancel = opts ? opts->cancel : NULL};
        http_resp_t resp;
        int rc = http_request(&req, &resp);
        if (sse_cb && rc == 0 && c.ok && !c.abort_rc && !resp.aborted) {
            int frc = sse_finish(&c.sse);
            if (frc) c.abort_rc = frc;
        }
        *status = c.status;
        bool cancelled = opts && opts->cancel && *opts->cancel;
        if (cancelled) {
            *err = xstrdup("Request was aborted");
            ctx_reset(&c, &resp);
            return -2;
        }
        if (identity_retry && opts->copilot_cache_key && rc == 0)
            ai_copilot_cache_set(opts->copilot_cache_key, c.ok ? identity_retry : NULL);
        if (rc == 0 && c.ok) {
            int ret = 0;
            if (c.abort_rc) ret = c.abort_rc;
            else if (resp.error) {
                *err = xstrdup(resp.error);
                ret = -1;
            }
            ctx_reset(&c, &resp);
            return ret;
        }
        /* GitHub Copilot client-identity denial (wrapFetchForCopilotFallback): retry once as the other surface */
        if (opts && opts->copilot_identity_retry && !opts->single_http_attempt && !identity_retry && rc == 0 &&
            (c.status == 403 || (c.status == 400 && copilot_model_not_supported(sb_cstr(&c.errbody))))) {
            const char *out = http_headers_get(headers, "Copilot-Integration-Id");
            const char *alt = NULL;
            if (str_eq(out, "copilot-chat")) alt = "copilot-developer-cli";
            else if (str_eq(out, "copilot-developer-cli") && opts->copilot_cache_key &&
                     str_eq(opts->copilot_cache_snapshot, "copilot-developer-cli"))
                alt = "copilot-chat";
            if (alt) {
                LOGW("GitHub Copilot %s identity denied (HTTP %d); retrying once as %s",
                     str_eq(alt, "copilot-chat") ? "CLI" : "chat", c.status, str_eq(alt, "copilot-chat") ? alt : "the Copilot CLI");
                http_headers_set(headers, "Copilot-Integration-Id", alt);
                identity_retry = alt;
                ctx_reset(&c, &resp);
                attempt--;
                continue;
            }
        }
        /* failure: a caller hook decides first (slow-mode lanes, rejected options) */
        if (ex && ex->on_failure && !c.got_data && !(opts && opts->single_http_attempt)) {
            int64_t d = ex->on_failure(ex->hook_ud, rc == 0 ? c.status : 0, sb_cstr(&c.errbody), headers);
            if (d >= 0) {
                ctx_reset(&c, &resp);
                int64_t until = mono_ms() + d;
                while (mono_ms() < until) {
                    if (opts && opts->cancel && *opts->cancel) {
                        *err = xstrdup("Request was aborted");
                        return -2;
                    }
                    sleep_ms(MIN((int64_t)50, MAX((int64_t)1, until - mono_ms())));
                }
                attempt--;
                continue;
            }
            if (d == -2) {
                *err = rc != 0 ? network_failure_message(&resp, url, policy, ex) : http_error_text(policy, c.status, url, &c.hdrs, sb_cstr(&c.errbody));
                if (rc == 0) {
                    g_req_status = c.status;
                    *err = with_retry_after(*err, &c.hdrs);
                    *err = with_request_dump(*err, c.status, url, headers, body);
                }
                free(ex->err_body);
                ex->err_body = rc == 0 ? xstrdup(sb_cstr(&c.errbody)) : NULL;
                ctx_reset(&c, &resp);
                return -1;
            }
        }
        /* failure: decide retry (fetchWithRetry / the anthropic.ts provider loop) */
        const char *ebody = sb_cstr(&c.errbody);
        bool http_fail = rc == 0;
        char *msg = !http_fail ? network_failure_message(&resp, url, policy, ex) : http_error_text(policy, c.status, url, &c.hdrs, ebody);
        bool retry;
        int64_t delay;
        if (policy == AI_RETRY_ANTHROPIC) {
            retry = !c.got_data && (!http_fail || ai_provider_retryable_error(msg, c.status));
            /* a captured x-should-retry overrides the status and text heuristics, usage limits still stop */
            int verdict = http_fail ? ai_should_retry_verdict(&c.hdrs) : -1;
            if (verdict >= 0 && !c.got_data && !ai_usage_limit_text(msg, c.status)) retry = verdict == 1;
            int64_t backoff = anthropic_backoff_ms(attempt), hdr = http_fail ? ai_retry_after_from_headers(&c.hdrs) : -1;
            if (retry && hdr >= 0 && max_delay > 0 && hdr > max_delay) retry = false; /* over-cap hint: surface now */
            delay = hdr >= 0 ? MAX(hdr, backoff) : backoff;
        } else {
            retry = !c.got_data && (!http_fail || c.status >= 500 || c.status == 408 || c.status == 429);
            /* postOpenAIStream: a gateway's `x-should-retry: false` is terminal, as is a concurrency-admission 429 */
            /* ... and so is a 429 with a zero x-ratelimit-limit-* allowance: the plan cannot serve the model */
            if (retry && http_fail && policy == AI_RETRY_OPENAI &&
                (ai_should_retry_verdict(&c.hdrs) == 0 || admission_rejection(&c.hdrs, ebody) ||
                 (c.status == 429 && ai_zero_rate_limit_header(&c.hdrs)) ||
                 /* a relayed 5xx carrying a usage-policy refusal fails identically on replay */
                 ai_prompt_policy_refusal(ebody)))
                retry = false;
            if (retry && http_fail && policy == AI_RETRY_OLLAMA && c.status >= 500 &&
                (str_istr(ebody, "failed to parse tool call arguments as json") ||
                 str_istr(ebody, "[json.exception.parse_error.101]")))
                retry = false;
            int64_t hint = http_fail ? ai_extract_retry_hint(&c.hdrs, ebody) : -1;
            if (retry && hint >= 0 && max_delay >= 0 && hint > max_delay) retry = false; /* caller deals with it */
            delay = hint >= 0 ? hint : policy_default_delay(policy, attempt);
            if (max_delay >= 0) delay = MIN(delay, max_delay);
        }
        if (http_fail) msg = with_retry_after(msg, &c.hdrs);
        if (ex) {
            free(ex->err_body);
            ex->err_body = http_fail ? xstrdup(ebody) : NULL;
        }
        ctx_reset(&c, &resp);
        if (opts && opts->copilot_cache_key && http_fail && (c.status == 401 || c.status == 403)) {
            /* http-inspector.ts rewriteCopilotError */
            free(msg);
            msg = xstrdup(c.status == 401
                              ? "GitHub Copilot authentication failed (HTTP 401). Your token may have been revoked. Please re-login "
                                "with /login github-copilot"
                              : "GitHub Copilot access denied (HTTP 403). Your token is valid but the account may not have access to "
                                "this model or feature. Check your Copilot plan or model policy settings. Business organizations can "
                                "also restrict which clients may call the API: omc sends Copilot-Integration-Id copilot-chat by "
                                "default (COPILOT_INTEGRATION_ID overrides it) and retries a denied default-identity request once as "
                                "the Copilot CLI (copilot-developer-cli). If both identities are denied, ask your org admin to allow "
                                "one of them; if you pinned an identity, try the other.");
            retry = false;
        }
        if (!retry || attempt >= max_retries) {
            if (http_fail) {
                g_req_status = c.status;
                msg = with_request_dump(msg, c.status, url, headers, body);
            }
            /* formatMessage's rewriteOpenCodeFreeTierError, on the provider's text (custom providers fronting it get it
             * too): OpenCode Console (formerly Zen, omp 53041387c8) answers its free models only from the OpenCode app */
            if (msg && strcasestr(msg, "free tier can only be used from within OpenCode")) {
                char *t = xasprintf("OpenCode Console only serves its free models to the OpenCode app, so omp cannot use this one; "
                                    "your key still works for paid Console models. Pick another model with /model, or run this one "
                                    "in OpenCode.\n%s",
                                    msg);
                free(msg);
                msg = t;
            }
            *err = msg;
            return -1;
        }
        LOGW("transient provider error (attempt %d): %s; retrying in %lldms", attempt + 1, msg, (long long)delay);
        /* the anthropic.ts loop reports its failure text, fetchWithRetry a network error's message or the statusText */
        const char *why = policy == AI_RETRY_ANTHROPIC || !http_fail ? msg : ai_http_status_text(c.status);
        ai_notify_retry(opts, attempt + 1, max_retries + 1, http_fail ? c.status : 0, why && *why ? why : NULL, delay);
        free(msg);
        int64_t until = mono_ms() + delay;
        while (mono_ms() < until) {
            if (opts && opts->cancel && *opts->cancel) {
                *err = xstrdup("Request was aborted");
                return -2;
            }
            sleep_ms(MIN((int64_t)50, MAX((int64_t)1, until - mono_ms())));
        }
    }
}

static int stream_post(const char *url, http_headers_t *headers, const char *body, const ai_stream_opts_t *opts,
                       ai_sse_cb sse_cb, http_data_cb raw_cb, void *ud, int *status, char **err, ai_post_ex_t *ex) {
    char *u = ai_rewrite_url(url);
    int rc = stream_post_url(u, headers, body, opts, sse_cb, raw_cb, ud, status, err, ex);
    free(u);
    return rc;
}

int ai_sse_post(const char *url, http_headers_t *headers, const char *body, const ai_stream_opts_t *opts,
                ai_sse_cb on_event, void *ud, int *status, char **err) {
    return stream_post(url, headers, body, opts, on_event, NULL, ud, status, err, NULL);
}

int ai_sse_post_ex(const char *url, http_headers_t *headers, const char *body, const ai_stream_opts_t *opts,
                   ai_sse_cb on_event, void *ud, int *status, char **err, ai_post_ex_t *ex) {
    return stream_post(url, headers, body, opts, on_event, NULL, ud, status, err, ex);
}

int ai_stream_post(const char *url, http_headers_t *headers, const char *body, const ai_stream_opts_t *opts,
                   http_data_cb on_data, void *ud, int *status, char **err) {
    return stream_post(url, headers, body, opts, NULL, on_data, ud, status, err, NULL);
}

int ai_stream_post_ex(const char *url, http_headers_t *headers, const char *body, const ai_stream_opts_t *opts,
                      http_data_cb on_data, void *ud, int *status, char **err, ai_post_ex_t *ex) {
    return stream_post(url, headers, body, opts, NULL, on_data, ud, status, err, ex);
}

/* ---------- thinking budgets ---------- */

long ai_system_prompt_cache_anchor(const json_t *segments) {
    long n = (long)json_len(segments);
    const json_t *s;
    json_arr_foreach(segments, i, s) {
        const char *t = json_is_str(s) ? json_sv(s) : json_get_str(s, "text");
        if (t && (str_starts(t, "<memories>") || str_starts(t, "<project-context>"))) return i == 0 ? n - 1 : (long)i - 1;
    }
    return n - 1;
}

int64_t ai_thinking_budget(const ai_model_t *m, ai_effort_t e, const json_t *custom) {
    if (custom) {
        int64_t v = json_get_int(custom, effort_name(e), -1);
        if (v > 0) return v;
    }
    int64_t b;
    bool google = m && m->api && str_starts(m->api, "google");
    switch (e) {
    case EFFORT_MINIMAL: b = 1024; break;
    case EFFORT_LOW: b = google ? 2048 : 4096; break;
    case EFFORT_MEDIUM: b = google ? 8192 : 8192; break;
    case EFFORT_HIGH: b = google ? 24575 : 16384; break;
    case EFFORT_XHIGH: b = 32768; break;
    case EFFORT_MAX: b = 32768; break;
    default: b = 0;
    }
    if (m && m->max_tokens > 0 && b >= m->max_tokens) b = m->max_tokens > 2048 ? m->max_tokens - 1024 : m->max_tokens / 2;
    return b;
}

/* ---------- transform messages ---------- */

/* foldUserMessagesIntoToolResults: each user/developer message that directly follows a tool result is appended to that
 * result's content, so the request never continues with user text after a function response. Folding every position,
 * not only the tail, keeps earlier turns byte-stable for prompt caching; messages carrying native provider history
 * (providerPayload) stay separate turns. Consumes `in`. */
static json_t *fold_user_into_tool_results(json_t *in) {
    json_t *out = json_arr();
    while (json_len(in)) {
        json_t *msg = json_arr_remove(in, 0);
        json_t *prev = json_len(out) ? json_at(out, json_len(out) - 1) : NULL;
        const char *role = json_get_str(msg, "role");
        if (!prev || !str_eq(json_get_str(prev, "role"), "toolResult") || !(str_eq(role, "user") || str_eq(role, "developer")) ||
            !json_is_null(json_get(msg, "providerPayload"))) {
            json_push(out, msg);
            continue;
        }
        json_t *pc = json_get(prev, "content");
        if (!json_is_arr(pc)) {
            json_t *arr = json_arr();
            if (json_is_str(pc)) {
                json_t *t = json_obj();
                json_set_str(t, "type", "text");
                json_set_str(t, "text", json_sv(pc));
                json_push(arr, t);
            }
            json_set(prev, "content", arr);
            pc = arr;
        }
        json_t *c = json_get(msg, "content");
        if (json_is_str(c)) {
            char *t = str_trim(json_sv(c));
            if (*t) {
                json_t *p = json_obj();
                json_set_str(p, "type", "text");
                json_set_str(p, "text", json_sv(c));
                json_push(pc, p);
            }
            free(t);
        } else {
            json_t *p;
            json_arr_foreach(c, i, p) json_push(pc, json_clone(p));
        }
        json_free(msg);
    }
    json_free(in);
    return out;
}

/* splitAssistantToolCalls (compat splitToolCalls, omp 02eb912b76): each call of a multi-call assistant turn replays as its
 * own assistant message, directly followed by that call's result; vLLM's Llama 3 chat templates reject an assistant
 * message holding several tool calls. The turn's text and thinking stay with its first call, and the pieces drop the
 * turn's native Responses items, which would replay the calls side by side again. Consumes `in`. */
static json_t *split_tool_calls(json_t *in) {
    json_t *out = json_arr();
    while (json_len(in)) {
        json_t *msg = json_arr_remove(in, 0), *blk;
        size_t calls = 0;
        if (str_eq(json_get_str(msg, "role"), "assistant"))
            json_arr_foreach(json_get(msg, "content"), i, blk) calls += str_eq(json_get_str(blk, "type"), "toolCall");
        if (calls < 2) {
            json_push(out, msg);
            continue;
        }
        json_t *results = json_arr();
        while (json_len(in) && str_eq(json_get_str(json_at(in, 0), "role"), "toolResult"))
            json_push(results, json_arr_remove(in, 0));
        json_t *content = json_get(msg, "content");
        bool first = true;
        json_arr_foreach(content, i, blk) {
            if (!str_eq(json_get_str(blk, "type"), "toolCall")) continue;
            json_t *piece = json_clone(msg), *pc = json_arr(), *other;
            json_del(piece, "providerPayload");
            if (first)
                json_arr_foreach(content, j, other) {
                    if (!str_eq(json_get_str(other, "type"), "toolCall")) json_push(pc, json_clone(other));
                }
            json_push(pc, json_clone(blk));
            json_set(piece, "content", pc);
            json_push(out, piece);
            first = false;
            const char *id = json_get_str(blk, "id");
            for (size_t k = 0; k < json_len(results); k++) {
                if (!str_eq(json_get_str(json_at(results, k), "toolCallId"), id)) continue;
                json_push(out, json_arr_remove(results, k));
                break;
            }
        }
        while (json_len(results)) json_push(out, json_arr_remove(results, 0));
        json_free(results);
        json_free(msg);
    }
    json_free(in);
    return out;
}

/* compat_detect.c; weak so the provider unit tests link without it (a "claude" id then stands in for the class) */
extern void model_identity_classify(const char *provider, const char *id, model_identity_t *out) __attribute__((weak));

/* classifyModel(provider, id, {lenient: true}).class === "anthropic" */
static bool anthropic_class(const char *provider, const char *id) {
    if (!id) return false;
    if (!model_identity_classify) return str_istr(id, "claude") != NULL;
    model_identity_t idn;
    model_identity_classify(provider ? provider : "", id, &idn);
    return str_eq(idn.cls, "anthropic");
}

bool ai_model_is_claude(const ai_model_t *m) { return m && anthropic_class(m->provider, m->id); }

static bool unknown_class(const char *provider, const char *id) {
    if (!model_identity_classify) return !str_istr(id, "claude");
    model_identity_t idn;
    model_identity_classify(provider ? provider : "", id ? id : "", &idn);
    return str_eq(idn.cls, "unknown");
}

static bool blank_str(const char *s) {
    for (; s && *s; s++)
        if (!isspace((unsigned char)*s)) return false;
    return true;
}

/* DIRECT_REPLAY_APIS[api] === false: agent-proxy wires whose unclassified selectors may serve Claude */
static bool agent_proxy_api(const char *api) {
    return str_eq(api, "cursor-agent") || str_eq(api, "gitlab-duo-agent") ||
           str_eq(api, "devin-agent") || str_eq(api, "antigravity-acp");
}

static json_t *demoted_text_block(const ai_model_t *target, const char *th) {
    char *txt;
    if (str_istr(target->id, "claude")) txt = xstrdup(th);
    else if (str_istr(target->id, "gemini")) txt = xasprintf("```thinking\n%s\n```", th);
    else txt = xasprintf("<think>\n%s\n</think>", th);
    json_t *tb = json_obj();
    json_set_str(tb, "type", "text");
    json_set_str(tb, "text", txt);
    json_set_bool(tb, AI_DEMOTED_THINKING_KEY, true); /* kDemotedThinking: never on the wire */
    free(txt);
    return tb;
}

typedef struct {
    sb_t visible, thinking;
    bool visible_seen, in_span, quoted; /* quoted: a span opened after visible text */
    json_t *blocks;
    const ai_model_t *target;
} inband_split_t;

static void inband_push_visible(inband_split_t *st) {
    bool blank = true;
    for (size_t i = 0; i < st->visible.len; i++) blank &= isspace((unsigned char)st->visible.s[i]) != 0;
    if (!blank) {
        json_t *t = json_obj();
        json_set_str(t, "type", "text");
        json_set(t, "text", json_strn(st->visible.s, st->visible.len));
        json_push(st->blocks, t);
    }
    sb_clear(&st->visible);
}

static void inband_end_span(inband_split_t *st) {
    if (!st->in_span) return;
    st->in_span = false;
    bool blank = true;
    for (size_t i = 0; i < st->thinking.len; i++) blank &= isspace((unsigned char)st->thinking.s[i]) != 0;
    if (!blank) json_push(st->blocks, demoted_text_block(st->target, sb_cstr(&st->thinking)));
    sb_clear(&st->thinking);
}

static void inband_emit(void *ud, int kind, const char *s, size_t n) {
    inband_split_t *st = ud;
    if (kind == THINK_HEAL_THINKING) {
        if (!st->in_span) {
            if (st->visible_seen) st->quoted = true; /* only the leading run of spans is reasoning */
            inband_push_visible(st);
            st->in_span = true;
        }
        sb_appendn(&st->thinking, s, n);
    } else if (kind == THINK_HEAL_TEXT) {
        inband_end_span(st);
        for (size_t i = 0; i < n; i++) st->visible_seen |= !isspace((unsigned char)s[i]);
        sb_appendn(&st->visible, s, n);
    }
}

/* splitInbandThinking: reasoning another model wrote into its visible text (`<think>...</think>` or another idiom the
 * healer reads) split into demoted-thinking blocks, so a Claude target counts and omits it like other foreign
 * reasoning. Only a leading run of closed spans splits; NULL leaves the block as written. Owned. */
static json_t *split_inband_thinking(const char *text, const ai_model_t *target) {
    const char *p = text;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '<' && *p != '`') return NULL;
    think_heal_t h;
    think_heal_init(&h);
    inband_split_t st = {.visible = SB_INIT, .thinking = SB_INIT, .blocks = json_arr(), .target = target};
    think_heal_feed(&h, text, strlen(text), inband_emit, &st);
    bool open = h.close_tag != NULL && !h.fenced; /* an unclosed ```thinking fence runs to the end of the block */
    think_heal_flush(&h, inband_emit, &st);
    bool split = st.in_span || json_len(st.blocks) > 0 || st.thinking.len > 0;
    inband_end_span(&st);
    bool any_thinking = false;
    json_t *b;
    json_arr_foreach(st.blocks, i, b) any_thinking |= json_get_bool(b, AI_DEMOTED_THINKING_KEY, false);
    json_t *out = NULL;
    if (split && any_thinking && !open && !st.quoted) {
        inband_push_visible(&st);
        out = st.blocks;
        st.blocks = NULL;
    }
    json_free(st.blocks);
    sb_free(&st.visible);
    sb_free(&st.thinking);
    think_heal_free(&h);
    return out;
}

json_t *ai_transform_messages(const json_t *messages, const ai_model_t *target) {
    /* targets with a CoT-extraction classifier (catalog classifierCotExtraction) drop foreign reasoning from assistant
     * turns; reasoning another model wrote inline as `<think>` text is marked the same way */
    const json_t *cot = target && compat_catalog_policy
                            ? compat_catalog_policy(target->provider, target->api, target->id, "classifierCotExtraction")
                            : NULL;
    bool strips_foreign = json_is_bool(cot) && cot->u.b;
    bool splits_inband = target && (strips_foreign || anthropic_class("", target->id));
    bool claude_target = target && anthropic_class(target->provider, target->id);
    bool prefix_bound = target && json_get_bool(target->thinking, "prefixBinding", false);
    double rewrite_at = -HUGE_VAL; /* newest rewrite of the history before the message at hand */
    json_t *out = json_arr();
    json_t *msg;
    /* pending tool calls awaiting results: ids */
    strvec_t pending_ids = {0}, pending_names = {0};
    bool pending_aborted = false; /* the pending calls belong to an errored/aborted turn: missing results read "aborted" */
    json_arr_foreach(messages, i, msg) {
        const char *role = json_get_str(msg, "role");
        if (!role) continue;
        /* signed thinking whose conversation prefix was rewritten after the reply is dropped (Claude's, or an unclassified
         * model's that may be Claude; another model's plain reasoning is bound to nothing). A shake can rewrite an
         * assistant's own text or calls without changing the prefix of the thinking that leads that turn. */
        bool drop_bound = false;
        if (prefix_bound) {
            if (strcmp(role, "assistant") == 0 && json_get_num(msg, "timestamp", HUGE_VAL) <= rewrite_at) {
                const char *src = json_get_str(msg, "upstreamModel") ? json_get_str(msg, "upstreamModel") : json_get_str(msg, "model");
                drop_bound = anthropic_class(json_get_str(msg, "provider"), src) || unknown_class(json_get_str(msg, "provider"), src);
            }
            static const char *const STAMPS[] = {"historyRewriteAt", "prunedAt", "compactedAt", "shakeRewriteAt"};
            static const char *const ROLES[] = {"user", "toolResult", "toolResult", NULL};
            for (size_t k = 0; k < ARRAY_LEN(STAMPS); k++)
                if (!ROLES[k] || !strcmp(role, ROLES[k])) rewrite_at = MAX(rewrite_at, json_get_num(msg, STAMPS[k], -HUGE_VAL));
        }
        if (strcmp(role, "assistant") == 0) {
            /* synthesize missing results for previous assistant's tool calls */
            for (size_t k = 0; k < pending_ids.n; k++) {
                json_t *tr = json_obj();
                json_set_str(tr, "role", "toolResult");
                json_set_str(tr, "toolCallId", pending_ids.v[k]);
                json_set_str(tr, "toolName", pending_names.v[k]);
                json_t *c = json_arr();
                json_t *t = json_obj();
                json_set_str(t, "type", "text");
                json_set_str(t, "text", pending_aborted ? "aborted" : "No result provided");
                json_push(c, t);
                json_set(tr, "content", c);
                json_set_bool(tr, "isError", true);
                json_set_int(tr, "timestamp", now_ms());
                json_push(out, tr);
            }
            strvec_free(&pending_ids);
            strvec_free(&pending_names);
            const char *stop = json_get_str(msg, "stopReason");
            bool truncated = str_eq(stop, "error") || str_eq(stop, "aborted");
            pending_aborted = truncated;
            if (truncated || str_eq(stop, "length")) {
                /* shouldDropTruncatedThinkingOnlyAssistant: a cut-off turn without text or tool calls is dropped; an
                 * errored turn keeps its calls, paired with their (synthetic) results or "aborted" */
                bool keep = false;
                json_t *blk;
                json_arr_foreach(json_get(msg, "content"), j, blk) {
                    const char *bt = json_get_str(blk, "type");
                    if (str_eq(bt, "text") || str_eq(bt, "toolCall")) keep = true;
                }
                if (!keep) continue;
            }
            bool same = target && str_eq(json_get_str(msg, "provider"), target->provider) &&
                        str_eq(json_get_str(msg, "model"), target->id) && str_eq(json_get_str(msg, "api"), target->api);
            bool same_api = target && str_eq(json_get_str(msg, "api"), target->api);
            json_t *nm = json_clone(msg);
            json_t *nc = json_arr();
            json_t *blk;
            json_t *oc = json_get(msg, "content");
            json_arr_foreach(oc, j, blk) {
                const char *t = json_get_str(blk, "type");
                if (drop_bound && (str_eq(t, "thinking") || str_eq(t, "redactedThinking"))) continue;
                if (str_eq(t, "thinking")) {
                    /* titles describe the reasoning without carrying it: only their signed block replays */
                    if (json_get_bool(blk, "titles", false) &&
                        (blank_str(json_get_str(blk, "thinkingSignature")) || !(same || same_api)))
                        continue;
                    if (same || (same_api && json_get_str(blk, "thinkingSignature"))) {
                        json_push(nc, json_clone(blk));
                    } else {
                        const char *th = json_get_str(blk, "thinking");
                        if (!blank_str(th) && target) {
                            /* Claude's reasoning from a non-Anthropic wire (cursor-agent, Bedrock Converse) carries no
                             * signature a Claude target can verify, and demoting Claude's own trace risks
                             * reasoning_extraction refusals: it is dropped, as is an unclassified agent-proxy
                             * selector's unsigned reasoning; user-addressed narration stays as plain text */
                            const char *src_provider = json_get_str(msg, "provider");
                            const char *src_model = json_get_str(msg, "upstreamModel") ? json_get_str(msg, "upstreamModel")
                                                                                         : json_get_str(msg, "model");
                            bool proxy_unsigned = agent_proxy_api(json_get_str(msg, "api")) &&
                                                  unknown_class(src_provider, src_model) &&
                                                  blank_str(json_get_str(blk, "thinkingSignature"));
                            if (claude_target && (anthropic_class(src_provider, src_model) || proxy_unsigned)) {
                                if (json_get_bool(blk, "narration", false)) {
                                    json_t *tb = json_obj();
                                    json_set_str(tb, "type", "text");
                                    json_set_str(tb, "text", th);
                                    json_push(nc, tb);
                                }
                            } else {
                                /* foreign thinking: demote to text in the target model's thinking dialect */
                                json_push(nc, demoted_text_block(target, th));
                            }
                        }
                    }
                } else if (str_eq(t, "redactedThinking")) {
                    if (same) json_push(nc, json_clone(blk));
                } else if (str_eq(t, "toolCall")) {
                    json_t *tc = json_clone(blk);
                    if (!same) json_del(tc, "thoughtSignature");
                    json_push(nc, tc);
                    strvec_push(&pending_ids, json_get_str(blk, "id") ? json_get_str(blk, "id") : "");
                    strvec_push(&pending_names, json_get_str(blk, "name") ? json_get_str(blk, "name") : "");
                } else if (str_eq(t, "text")) {
                    json_t *split = !same && splits_inband ? split_inband_thinking(json_get_str(blk, "text") ? json_get_str(blk, "text") : "", target)
                                                           : NULL;
                    if (split) {
                        json_t *sb;
                        json_arr_foreach(split, k, sb) json_push(nc, json_clone(sb));
                        json_free(split);
                        continue;
                    }
                    json_t *tb = json_clone(blk);
                    if (!same) json_del(tb, "textSignature");
                    json_push(nc, tb);
                } else if (str_eq(t, "image")) {
                    json_push(nc, json_clone(blk));
                }
            }
            if (strips_foreign) { /* demoted foreign reasoning never reaches the target; a turn left empty is dropped */
                bool demoted = false;
                for (size_t j = json_len(nc); j-- > 0;)
                    if (json_get_bool(json_at(nc, j), AI_DEMOTED_THINKING_KEY, false)) {
                        json_free(json_arr_remove(nc, j));
                        demoted = true;
                    }
                if (demoted && !json_len(nc)) {
                    json_free(nc);
                    json_free(nm);
                    continue;
                }
            }
            json_set(nm, "content", nc);
            json_push(out, nm);
        } else if (strcmp(role, "toolResult") == 0) {
            const char *id = json_get_str(msg, "toolCallId");
            bool matched = false;
            for (size_t k = 0; k < pending_ids.n; k++) {
                if (str_eq(pending_ids.v[k], id)) {
                    free(pending_ids.v[k]);
                    free(pending_names.v[k]);
                    memmove(pending_ids.v + k, pending_ids.v + k + 1, (pending_ids.n - k - 1) * sizeof(char *));
                    memmove(pending_names.v + k, pending_names.v + k + 1, (pending_names.n - k - 1) * sizeof(char *));
                    pending_ids.n--;
                    pending_names.n--;
                    matched = true;
                    break;
                }
            }
            if (!matched) continue; /* orphaned result: drop */
            json_t *nm = json_clone(msg);
            if (target && !target->input_image) {
                json_t *c = json_get(nm, "content");
                json_t *nc = json_arr();
                json_t *blk;
                bool dropped = false;
                json_arr_foreach(c, j, blk) {
                    if (str_eq(json_get_str(blk, "type"), "image")) dropped = true;
                    else json_push(nc, json_clone(blk));
                }
                if (dropped) {
                    json_t *t = json_obj();
                    json_set_str(t, "type", "text");
                    json_set_str(t, "text", "[image omitted: model does not support vision]");
                    json_push(nc, t);
                }
                json_set(nm, "content", nc);
            }
            json_push(out, nm);
        } else {
            /* user/developer: flush pending (user interrupted before results) */
            for (size_t k = 0; k < pending_ids.n; k++) {
                json_t *tr = json_obj();
                json_set_str(tr, "role", "toolResult");
                json_set_str(tr, "toolCallId", pending_ids.v[k]);
                json_set_str(tr, "toolName", pending_names.v[k]);
                json_t *c = json_arr();
                json_t *t = json_obj();
                json_set_str(t, "type", "text");
                json_set_str(t, "text", pending_aborted ? "aborted" : "No result provided");
                json_push(c, t);
                json_set(tr, "content", c);
                json_set_bool(tr, "isError", true);
                json_set_int(tr, "timestamp", now_ms());
                json_push(out, tr);
            }
            strvec_free(&pending_ids);
            strvec_free(&pending_names);
            json_t *nm = json_clone(msg);
            if (target && !target->input_image && json_is_arr(json_get(nm, "content"))) {
                json_t *c = json_get(nm, "content");
                json_t *nc = json_arr();
                json_t *blk;
                json_arr_foreach(c, j, blk) {
                    if (!str_eq(json_get_str(blk, "type"), "image")) json_push(nc, json_clone(blk));
                }
                json_set(nm, "content", nc);
            }
            json_push(out, nm);
        }
    }
    for (size_t k = 0; k < pending_ids.n; k++) {
        json_t *tr = json_obj();
        json_set_str(tr, "role", "toolResult");
        json_set_str(tr, "toolCallId", pending_ids.v[k]);
        json_set_str(tr, "toolName", pending_names.v[k]);
        json_t *c = json_arr();
        json_t *t = json_obj();
        json_set_str(t, "type", "text");
        json_set_str(t, "text", pending_aborted ? "aborted" : "No result provided");
        json_push(c, t);
        json_set(tr, "content", c);
        json_set_bool(tr, "isError", true);
        json_set_int(tr, "timestamp", now_ms());
        json_push(out, tr);
    }
    strvec_free(&pending_ids);
    strvec_free(&pending_names);
    json_t *split = target ? json_get(target->compat, "splitToolCalls") : NULL;
    if (!split && target) split = json_get(target->compat_defaults, "splitToolCalls");
    if (json_is_bool(split) && split->u.b) out = split_tool_calls(out);
    /* compat foldUserAfterToolResult (omp ec588c2710: Gemini 4 on chat-completions / Responses records) */
    json_t *fold = target ? json_get(target->compat, "foldUserAfterToolResult") : NULL;
    if (!fold && target) fold = json_get(target->compat_defaults, "foldUserAfterToolResult");
    if (json_is_bool(fold) && fold->u.b) out = fold_user_into_tool_results(out);
    return out;
}

/* isThinkingPrefixBindingError: the preserved-thinking 400 caused by rewriting a signed block's conversation prefix
 * (Anthropic's and Bedrock's wording; never a compaction error) */
static bool pb_word_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static const char *pb_skip_ws(const char *q) {
    const char *s = q;
    while (*q && strchr(" \t\n\r\f\v", *q)) q++;
    return q == s ? NULL : q;
}

static const char *pb_expect_word(const char *q, const char *w) {
    size_t n = strlen(w);
    return q && !strncmp(q, w, n) ? q + n : NULL;
}

/* /invalid\s+`?signature`?\s+in\s+`?thinking`?/ on a lowercased message */
static bool pb_invalid_signature(const char *l) {
    for (const char *p = strstr(l, "invalid"); p; p = strstr(p + 1, "invalid")) {
        const char *q = pb_skip_ws(p + 7);
        if (q && *q == '`') q++;
        q = pb_expect_word(q, "signature");
        if (q && *q == '`') q++;
        q = q ? pb_skip_ws(q) : NULL;
        q = pb_expect_word(q, "in");
        q = q ? pb_skip_ws(q) : NULL;
        if (q && *q == '`') q++;
        if (pb_expect_word(q, "thinking")) return true;
    }
    return false;
}

bool ai_thinking_prefix_binding_error(const char *msg) {
    if (!msg) return false;
    char *l = str_lower(msg);
    bool compaction = false;
    for (const char *p = strstr(l, "compaction_"); p; p = strstr(p + 1, "compaction_")) {
        char nx = p[11];
        if ((p == l || !pb_word_char(p[-1])) && ((nx >= 'a' && nx <= 'z') || nx == '_')) compaction = true;
    }
    bool ok = !compaction && pb_invalid_signature(l) &&
              (strstr(l, "bound to a different conversation") || strstr(l, "prefix_mismatch_behavior"));
    free(l);
    return ok;
}

/* ---------- in-band provider errors (error/body-error.ts createInBandProviderError) ---------- */

#define IN_BAND_DETAIL_PLACEHOLDER "Provider returned an in-band provider error"
#define MAX_IN_BAND_DETAIL_CHARS 4096

/* aie_opaque_status_body lives in the coding layer; the provider-only test binaries link without it */
extern bool aie_opaque_status_body(const char *s) __attribute__((weak));

/* `a`, at most `gap` characters, then `b` (`a.{0,gap}b`), case-insensitive; `word` requires a word boundary before `a` */
static bool ib_seq(const char *s, const char *a, const char *b, int gap, bool word) {
    size_t al = strlen(a), bl = strlen(b);
    for (const char *p = str_istr(s, a); p; p = str_istr(p + 1, a)) {
        if (word && p > s && (isalnum((unsigned char)p[-1]) || p[-1] == '_')) continue;
        const char *q = p + al;
        for (int k = 0; k <= gap && *q; k++, q++)
            if (!strncasecmp(q, b, bl)) return true;
    }
    return false;
}

/* `words` separated by runs of whitespace (`w1\s+w2\s+…`), case-insensitive; the last is a prefix */
static bool ib_words(const char *s, const char *const *words, size_t n) {
    for (const char *p = str_istr(s, words[0]); p; p = str_istr(p + 1, words[0])) {
        const char *q = p + strlen(words[0]);
        size_t k = 1;
        for (; k < n; k++) {
            if (!isspace((unsigned char)*q)) break;
            while (isspace((unsigned char)*q)) q++;
            if (strncasecmp(q, words[k], strlen(words[k]))) break;
            q += strlen(words[k]);
        }
        if (k == n) return true;
    }
    return false;
}

/* IN_BAND_RETRYABLE_TEXT_PATTERN: throttle or overload wording in a code or a body */
static bool ib_retryable_text(const char *s) {
    if (!s) return false;
    static const char *const many[] = {"too", "many", "concurren"}, *const temp[] = {"temporarily", "unavailable"},
                             *const req[] = {"retry", "request"}, *const yreq[] = {"retry", "your", "request"},
                             *const please[] = {"please", "retry"};
    return ib_seq(s, "rate", "limit", 1, true) || str_istr(s, "too many requests") || ib_words(s, many, 3) ||
           ib_seq(s, "service", "unavailable", 20, false) || ib_words(s, temp, 2) ||
           ib_seq(s, "server", "error", 1, false) || ib_seq(s, "internal", "error", 1, false) ||
           str_istr(s, "overloaded") || str_istr(s, "capacity") || str_istr(s, "throttl") || ib_words(s, req, 2) ||
           ib_words(s, yreq, 3) || ib_words(s, please, 2);
}

/* NON_RETRYABLE_CODE_PATTERN over a normalized code: an account/billing cap or a bad request */
static bool ib_non_retryable_code(const char *c) {
    return ib_seq(c, "insufficient", "quota", 1, false) || ib_seq(c, "usage", "limit", 1, false) ||
           ib_seq(c, "quota", "exceeded", 1, false) || ib_seq(c, "quota", "reached", 1, false) ||
           ib_seq(c, "quota", "insufficient", 1, false) || strstr(c, "invalid_request") ||
           strstr(c, "content_filter") || strstr(c, "context_length") || strstr(c, "context_window") || strstr(c, "billing") ||
           strstr(c, "balance");
}

/* normalizeCodeToken: snake_case of a string or number code (owned), NULL otherwise */
static char *ib_code(const json_t *v) {
    if (json_is_num(v)) return json_dump(v, 0);
    if (!json_is_str(v)) return NULL;
    char *t = str_trim(json_sv(v));
    sb_t b = SB_INIT;
    for (const char *p = t; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (isupper(c) && p > t && (islower((unsigned char)p[-1]) || isdigit((unsigned char)p[-1]))) sb_putc(&b, '_');
        if (c == '-' || c == '.' || isspace(c)) c = '_';
        if (c == '_' && b.len && b.s[b.len - 1] == '_') continue;
        sb_putc(&b, (char)tolower(c));
    }
    free(t);
    if (!b.len) {
        sb_free(&b);
        return NULL;
    }
    return sb_detach(&b);
}

/* readInBandDetail: one line of visible text (tags and control characters flattened), capped; NULL when empty */
static char *ib_detail(const json_t *v) {
    if (!json_is_str(v)) return NULL;
    sb_t b = SB_INIT;
    bool tag = false, space = false;
    for (const char *p = json_sv(v); *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '<') tag = true;
        if (tag || c < 0x20 || c == 0x7f || isspace(c)) {
            if (c == '>') tag = false;
            space = b.len > 0;
            continue;
        }
        if (space) sb_putc(&b, ' ');
        space = false;
        sb_putc(&b, (char)c);
    }
    if (!b.len) {
        sb_free(&b);
        return NULL;
    }
    if (b.len > MAX_IN_BAND_DETAIL_CHARS) b.s[b.len = MAX_IN_BAND_DETAIL_CHARS] = 0;
    return sb_detach(&b);
}

/* readStatusField */
static int ib_status_field(const json_t *v) {
    if (json_is_num(v) && v->u.num.d == (int)v->u.num.d && v->u.num.d >= 100 && v->u.num.d <= 599) return (int)v->u.num.d;
    if (json_is_str(v)) {
        char *t = str_trim(json_sv(v));
        int st = strlen(t) == 3 && isdigit((unsigned char)t[0]) && isdigit((unsigned char)t[1]) && isdigit((unsigned char)t[2])
                     ? atoi(t)
                     : 0;
        free(t);
        return st >= 100 && st <= 599 ? st : 0;
    }
    return 0;
}

static bool ib_retryable_status(int st) { return st == 429 || (st >= 500 && st <= 599); }

/* RETRYABLE_STATUS_BY_CODE */
static int ib_status_for_code(const char *c) {
    static const char *const r429[] = {"rate_limit_error", "rate_limit_exceeded", "rate_limit", "rate_limit_reached",
                                       "rate_limited", "ratelimit", "too_many_requests", "request_throttled", "throttled",
                                       "throttling", "throttling_error", "throttling_exception",
                                       "throttling_allocation_quota", "request_limit_exceeded", "retry_later"};
    static const char *const r503[] = {"overloaded_error", "server_overloaded", "model_overloaded", "overloaded",
                                       "service_unavailable", "server_busy", "high_demand", "capacity_exceeded"};
    for (size_t i = 0; c && i < ARRAY_LEN(r429); i++)
        if (!strcmp(c, r429[i])) return 429;
    for (size_t i = 0; c && i < ARRAY_LEN(r503); i++)
        if (!strcmp(c, r503[i])) return 503;
    return 0;
}

/* LEADING_STATUS_PATTERN: a 4xx/5xx status as the first token, optionally after `HTTP/1.1 ` */
static int ib_leading_status(const char *s) {
    while (isspace((unsigned char)*s)) s++;
    if (!strncasecmp(s, "http", 4) && (s[4] == '/' || s[4] == '.') && isdigit((unsigned char)s[5])) {
        s += 6;
        if (*s == '.' && isdigit((unsigned char)s[1])) s += 2;
        if (!isspace((unsigned char)*s)) return 0;
        while (isspace((unsigned char)*s)) s++;
    }
    if ((s[0] == '4' || s[0] == '5') && isdigit((unsigned char)s[1]) && isdigit((unsigned char)s[2]) &&
        !(isalnum((unsigned char)s[3]) || s[3] == '_'))
        return (s[0] - '0') * 100 + (s[1] - '0') * 10 + (s[2] - '0');
    return 0;
}

static const json_t *ib_member(const json_t *o, const char *k) {
    const json_t *v = json_get(o, k);
    return json_is_null(v) ? NULL : v;
}

char *ai_in_band_error(const json_t *frame, int *status_out) {
    *status_out = 0;
    if (!json_is_obj(frame)) return NULL;
    const json_t *nested = ib_member(frame, "error");
    if (!nested) nested = ib_member(json_get_obj(frame, "response"), "error");
    const json_t *err = NULL;
    if (json_is_obj(nested)) {
        err = nested;
        for (int d = 0; d < 2 && json_get_obj(err, "error"); d++) err = json_get_obj(err, "error");
    }
    const json_t *cv = ib_member(err, "code");
    char *code = ib_code(cv ? cv : ib_member(frame, "code"));
    if (!code) {
        const json_t *tv = ib_member(err, "type");
        code = ib_code(tv ? tv : ib_member(frame, "type"));
    }
    char *msg = NULL, *detail = NULL;
    if (code && ib_non_retryable_code(code)) goto out;
    bool retryable_code = code && ib_retryable_text(code);
    if (!retryable_code && !nested && !ib_member(frame, "status") && !ib_member(frame, "code") && !ib_member(frame, "message"))
        goto out;
    detail = ib_detail(ib_member(err, "message"));
    if (!detail) detail = ib_detail(ib_member(frame, "message"));
    if (!detail && json_is_str(nested)) detail = ib_detail(nested);
    const json_t *holder = err ? err : frame;
    const json_t *reported[4] = {ib_member(holder, "status"), ib_member(holder, "code"),
                                 holder == frame ? NULL : ib_member(frame, "status"),
                                 holder == frame ? NULL : ib_member(frame, "code")};
    int status = 0;
    for (size_t i = 0; i < 4 && !status; i++)
        if (ib_retryable_status(ib_status_field(reported[i]))) status = ib_status_field(reported[i]);
    if (!status) status = ib_status_for_code(code);
    if (status) {
        /* formatInBandMessage: the status leads unless the detail carries it; a code the text lacks is appended */
        const char *body = detail ? detail : IN_BAND_DETAIL_PLACEHOLDER;
        bool numeric = code && strspn(code, "0123456789") == strlen(code);
        bool suffix = code && !numeric && !str_istr(body, code);
        char *m = ib_leading_status(body) == status ? xstrdup(body) : xasprintf("%d %s", status, body);
        if (aie_opaque_status_body && aie_opaque_status_body(m)) {
            free(m);
            m = xasprintf("%d %s", status, IN_BAND_DETAIL_PLACEHOLDER);
        }
        msg = suffix ? xasprintf("%s (%s)", m, code) : xstrdup(m);
        free(m);
        *status_out = status;
        goto out;
    }
    /* no reported status: only unambiguous throttle wording in the message qualifies */
    if (!detail || !ib_retryable_text(detail)) goto out;
    msg = code ? xasprintf("%s (%s)", detail, code) : xstrdup(detail);
out:
    free(code);
    free(detail);
    return msg;
}
