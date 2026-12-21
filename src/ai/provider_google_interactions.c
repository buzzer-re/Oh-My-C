/*
 * provider_google_interactions.c - Gemini Interactions API ("google-interactions"): stateless streamed turns on the
 * per-user quota endpoint that bills the signed-in user's Google AI plan (Google AI Ultra sign-in).
 * Port of packages/ai/src/providers/google-interactions.ts and its stream.ts option mapping.
 *
 * Every request resends the full ordered step history with `store: false`. Gemini signs its reasoning in `thought`
 * steps; those steps replay verbatim, in the position Gemini produced them, ahead of the call or output they sign.
 */
#include "ai/provider_google.h"

#include "core/fs.h"
#include "text/regex.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>

#define SKIP_THOUGHT_SIGNATURE "skip_thought_signature_validator"
#define NON_VISION_IMAGE_PLACEHOLDER "[image omitted: model does not support vision]"
#define MAX_TOOL_CALL_ID_LENGTH 64
/* transient statuses retried in the transport: 503/504 back off 2 s then 4 s */
#define TRANSIENT_MAX_ATTEMPTS 3
static const int64_t TRANSIENT_RETRY_DELAYS_MS[] = {2000, 4000};
/* Google provisions a plan user's project on first use; for about a minute the endpoint alternates successes with a
 * 403 that clears by itself */
static const int64_t PERMISSION_PROPAGATION_RETRY_DELAYS_MS[] = {2000, 4000, 8000, 15000, 30000};
/* the shortest wait that is the allowance's reset countdown (a short default Retry-After must not read as the reset) */
#define RESET_COUNTDOWN_MIN_MS 300000
#define GOOGLE_AI_ULTRA_UPGRADE_URL "https://ai.dev/ultra"
#define ANTIGRAVITY_URL "https://antigravity.google/"
#define GEMINI_API_KEY_HINT "use a Gemini API key (GEMINI_API_KEY)"
#define RECONSENT_FILE "google-ai-ultra-reconsent.json"
#define PROVIDER_ERROR_RETRIES 1

/* ---------- patterns ---------- */

enum { R_PROPAGATION, R_ALLOWANCE_TEXT, R_SANITIZED_QUOTA, R_ALLOWANCE_QUOTA_ID, R_UPGRADE_TIER, R_RETRY_IN,
       R_UNSUPPORTED_LOCATION, R_INSUFFICIENT_SCOPES, R_CLIENT_NOT_AUTHORIZED, R_COUNT };
static const char *const PATTERNS[R_COUNT] = {
    [R_PROPAGATION] = "\\bpropagation of the new permission may take a few minutes\\b",
    /* Google's allowance copy, monthly or the older daily one */
    [R_ALLOWANCE_TEXT] = "\\breached (?:your monthly|today's)\\b[^\\n]*?\\b(?:allowance|limit)\\b",
    /* the sanitized fallback "Rate limit exceeded for model X (limit: 0 tokens per month)"; group 1 the stated limit */
    [R_SANITIZED_QUOTA] = ("\\brate limit exceeded(?: for model \\S+)? \\((?:limit: (\\d+) )?(?:tokens|requests|usage|allowance) "
                           "per (?:month|day)\\)"),
    [R_ALLOWANCE_QUOTA_ID] = "Month|Per30Days|Week|PerDay",
    [R_UPGRADE_TIER] = "\\bupgrade your tier\\b",
    [R_RETRY_IN] = "\\bretry in\\b",
    [R_UNSUPPORTED_LOCATION] = "\\blocation is not supported\\b|\\bnot available in your current location\\b",
    [R_INSUFFICIENT_SCOPES] = "\\binsufficient authentication scopes\\b",
    [R_CLIENT_NOT_AUTHORIZED] = "\\bOAuth client is not authorized\\b",
};
static rx_t *g_rx[R_COUNT];
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void compile_all(void) {
    for (int i = 0; i < R_COUNT; i++) {
        char *err = NULL;
        g_rx[i] = rx_compile(PATTERNS[i], i == R_ALLOWANCE_QUOTA_ID ? 0 : RX_ICASE, &err);
        if (!g_rx[i]) LOGW("google-interactions: pattern %d: %s", i, err ? err : "?");
        free(err);
    }
}

static bool rm(int id, const char *s) {
    pthread_once(&g_once, compile_all);
    return s && g_rx[id] && rx_is_match(g_rx[id], s, strlen(s), 0);
}

static bool str_blank(const char *s) {
    for (; s && *s; s++)
        if (!isspace((unsigned char)*s)) return false;
    return true;
}

/* ======================================================================
 * request
 * ====================================================================== */

static bool valid_signature(const char *s) { /* isValidThoughtSignature: base64 (TYPE_BYTES) */
    if (!s || !*s) return false;
    size_t n = strlen(s), i = 0;
    if (n % 4) return false;
    for (; i < n && (isalnum((unsigned char)s[i]) || s[i] == '+' || s[i] == '/'); i++) {}
    if (i == 0 || n - i > 2) return false;
    for (; i < n; i++)
        if (s[i] != '=') return false;
    return true;
}

static char *normalize_id(const char *id) {
    sb_t b = {0};
    for (const char *p = id ? id : ""; *p && b.len < MAX_TOOL_CALL_ID_LENGTH; p++)
        sb_putc(&b, isalnum((unsigned char)*p) || *p == '_' || *p == '-' ? *p : '_');
    return sb_detach(&b);
}

static json_t *text_item(const char *t) {
    json_t *o = json_obj();
    json_set_str(o, "type", "text");
    json_set_str(o, "text", t);
    return o;
}

static json_t *image_item(const json_t *img) {
    json_t *o = json_obj();
    json_set_str(o, "type", "image");
    const char *mime = json_get_str(img, "mimeType"), *data = json_get_str(img, "data");
    json_set_str(o, "mime_type", mime ? mime : "");
    json_set_str(o, "data", data ? data : "");
    return o;
}

static json_t *user_content(const json_t *content, bool images) {
    json_t *parts = json_arr();
    if (json_is_str(content)) {
        if (!str_blank(json_sv(content))) json_push(parts, text_item(json_sv(content)));
        return parts;
    }
    bool omitted = false;
    json_t *it;
    json_arr_foreach(content, i, it) {
        const char *ty = json_get_str(it, "type");
        if (str_eq(ty, "text")) {
            const char *t = json_get_str(it, "text");
            if (!str_blank(t)) json_push(parts, text_item(t));
        } else if (str_eq(ty, "image")) {
            if (images) json_push(parts, image_item(it));
            else omitted = true;
        }
    }
    if (omitted) json_push(parts, text_item(NON_VISION_IMAGE_PLACEHOLDER));
    return parts;
}

static json_t *tool_result_value(const json_t *content, bool images) {
    sb_t text = {0};
    int n_images = 0, n_texts = 0;
    json_t *it;
    json_arr_foreach(content, i, it) {
        const char *ty = json_get_str(it, "type");
        if (str_eq(ty, "text")) { /* join("\n") over the text items */
            const char *t = json_get_str(it, "text");
            if (n_texts++) sb_putc(&text, '\n');
            sb_append(&text, t ? t : "");
        } else if (str_eq(ty, "image")) {
            n_images++;
        }
    }
    if (n_images == 0) return json_str_own(sb_detach(&text));
    if (!images) {
        char *t = text.len ? xasprintf("%s\n%s", sb_cstr(&text), NON_VISION_IMAGE_PLACEHOLDER) : xstrdup(NON_VISION_IMAGE_PLACEHOLDER);
        sb_free(&text);
        return json_str_own(t);
    }
    json_t *parts = json_arr();
    if (text.len) json_push(parts, text_item(sb_cstr(&text)));
    sb_free(&text);
    json_arr_foreach(content, i, it) {
        if (str_eq(json_get_str(it, "type"), "image")) json_push(parts, image_item(it));
    }
    return parts;
}

static json_t *step(const char *type) {
    json_t *s = json_obj();
    json_set_str(s, "type", type);
    return s;
}

/* convertInteractionSteps: the full ordered step history. The transform already demoted other models' thinking to
 * text and dropped their signatures, so a surviving signature belongs to this model; a function call with no signed
 * thought ahead of it in its turn carries the validator-skip sentinel (Gemini rejects an unsigned call). */
json_t *google_interactions_steps(const ai_model_t *m, const ai_context_t *ctx) {
    json_t *steps = json_arr();
    json_t *msgs = ai_transform_messages(ctx ? ctx->messages : NULL, m), *msg;
    json_arr_foreach(msgs, mi, msg) {
        const char *role = json_get_str(msg, "role");
        json_t *content = json_get(msg, "content");
        if (str_eq(role, "user") || str_eq(role, "developer")) {
            json_t *parts = user_content(content, m->input_image);
            if (json_len(parts) == 0) {
                json_free(parts);
                continue;
            }
            json_t *s = step("user_input");
            json_set(s, "content", parts);
            json_push(steps, s);
            continue;
        }
        if (str_eq(role, "toolResult")) {
            json_t *s = step("function_result");
            json_set(s, "call_id", json_str_own(normalize_id(json_get_str(msg, "toolCallId"))));
            const char *name = json_get_str(msg, "toolName");
            json_set_str(s, "name", name ? name : "");
            json_set(s, "result", tool_result_value(content, m->input_image));
            json_set_bool(s, "is_error", json_get_bool(msg, "isError", false));
            json_push(steps, s);
            continue;
        }
        if (!str_eq(role, "assistant")) continue;
        bool signed_ = false;
        json_t *blk;
        json_arr_foreach(content, bi, blk) {
            const char *ty = json_get_str(blk, "type");
            if (str_eq(ty, "thinking")) {
                /* an unsigned thought cannot replay: Gemini validates the signature, not the summary */
                const char *sig = json_get_str(blk, "thinkingSignature");
                if (!valid_signature(sig)) continue;
                signed_ = true;
                json_t *s = step("thought");
                json_set_str(s, "signature", sig);
                const char *summary = json_get_str(blk, "thinking");
                if (!str_blank(summary)) {
                    json_t *arr = json_arr();
                    json_push(arr, text_item(summary));
                    json_set(s, "summary", arr);
                }
                json_push(steps, s);
            } else if (str_eq(ty, "text")) {
                const char *t = json_get_str(blk, "text");
                if (str_blank(t)) continue;
                json_t *s = step("model_output"), *arr = json_arr();
                json_push(arr, text_item(t));
                json_set(s, "content", arr);
                json_push(steps, s);
            } else if (str_eq(ty, "toolCall")) {
                const char *own = json_get_str(blk, "thoughtSignature");
                const char *sig = valid_signature(own) ? own : signed_ ? NULL : SKIP_THOUGHT_SIGNATURE;
                json_t *s = step("function_call");
                json_set(s, "id", json_str_own(normalize_id(json_get_str(blk, "id"))));
                const char *name = json_get_str(blk, "name");
                json_set_str(s, "name", name ? name : "");
                json_t *args = json_get(blk, "arguments");
                json_set(s, "arguments", json_is_obj(args) ? json_clone(args) : json_obj());
                if (sig) json_set_str(s, "signature", sig);
                json_push(steps, s);
            }
        }
    }
    json_free(msgs);
    return steps;
}

/* stream.ts google-interactions options: Gemini cannot turn thinking off, so reasoning-off maps to the model's lowest
 * level; NULL for a non-reasoning model */
static const char *interactions_thinking_level(const ai_model_t *m, const ai_stream_opts_t *o) {
    if (!m->reasoning) return NULL;
    bool off = o->reasoning == EFFORT_OFF || o->disable_reasoning || o->force_reasoning_off;
    ai_effort_t e = EFFORT_OFF;
    if (off) {
        json_t *arr = m->thinking ? json_get_arr(m->thinking, "efforts") : NULL, *it;
        if (json_len(arr) == 0) return NULL;
        for (int x = EFFORT_MINIMAL; x <= EFFORT_MAX && e == EFFORT_OFF; x++) {
            json_arr_foreach(arr, i, it) {
                if (str_eq(json_sv(it), effort_name((ai_effort_t)x))) e = (ai_effort_t)x;
            }
        }
        if (e == EFFORT_OFF) return json_sv(json_at(arr, 0));
    } else {
        e = model_clamp_effort(m, o->reasoning);
    }
    return effort_name(e);
}

/* mapGoogleToolChoice + mapToolChoice: "auto" sends nothing */
static json_t *interactions_tool_choice(const json_t *tc) {
    if (json_is_str(tc)) {
        const char *s = json_sv(tc);
        if (!strcmp(s, "required") || !strcmp(s, "any")) return json_str("any");
        if (!strcmp(s, "none")) return json_str("none");
        return NULL;
    }
    if (!json_is_obj(tc)) return NULL;
    const char *ty = json_get_str(tc, "type"), *name = NULL;
    if (str_eq(ty, "tool")) name = json_get_str(tc, "name");
    else if (str_eq(ty, "function")) {
        json_t *fn = json_get_obj(tc, "function");
        name = fn ? json_get_str(fn, "name") : json_get_str(tc, "name");
    }
    if (!name || !*name) return NULL;
    json_t *tools = json_arr(), *allowed = json_obj(), *out = json_obj();
    json_push_str(tools, name);
    json_set_str(allowed, "mode", "any");
    json_set(allowed, "tools", tools);
    json_set(out, "allowed_tools", allowed);
    return out;
}

json_t *google_interactions_build_request(const ai_model_t *m, const ai_context_t *ctx, const ai_stream_opts_t *o) {
    json_t *body = json_obj();
    json_set_str(body, "model", m->id);
    json_set_bool(body, "store", false);
    json_set_bool(body, "stream", true);
    sb_t sys = {0};
    json_t *it;
    json_arr_foreach(ctx->system_prompt, i, it) {
        if (!json_is_str(it) || str_blank(json_sv(it))) continue;
        if (sys.len) sb_append(&sys, "\n\n");
        sb_append(&sys, json_sv(it));
    }
    if (sys.len) json_set(body, "system_instruction", json_str_own(sb_detach(&sys)));
    sb_free(&sys);
    json_t *tools = NULL;
    if (json_len(ctx->tools) > 0) {
        tools = json_arr();
        json_arr_foreach(ctx->tools, i, it) {
            json_t *t = json_obj();
            const char *name = json_get_str(it, "name"), *desc = json_get_str(it, "description");
            json_set_str(t, "type", "function");
            json_set_str(t, "name", name ? name : "");
            json_set_str(t, "description", desc ? desc : "");
            json_t *params = json_get(it, "parameters");
            json_t *ps = params ? google_normalize_schema(params) : NULL;
            if (!ps || json_is_null(ps)) {
                json_free(ps);
                ps = json_obj();
                json_set_str(ps, "type", "object");
                json_set(ps, "properties", json_obj());
            }
            json_set(t, "parameters", ps);
            json_push(tools, t);
        }
        json_set(body, "tools", tools);
    }
    json_t *gc = json_obj();
    const char *level = interactions_thinking_level(m, o);
    if (level) {
        json_set_str(gc, "thinking_level", level);
        if (!o->hide_thinking_summary) json_set_str(gc, "thinking_summaries", "auto");
    }
    /* sent only when the caller asked for a cap: the row's default would only restate the server's own */
    if (o->max_tokens > 0) json_set_int(gc, "max_output_tokens", o->max_tokens);
    if (json_len(o->stop_sequences) > 0) json_set(gc, "stop_sequences", json_clone(o->stop_sequences));
    json_t *choice = tools ? interactions_tool_choice(o->tool_choice) : NULL;
    if (choice) json_set(gc, "tool_choice", choice);
    json_set(body, "generation_config", gc);
    json_set(body, "input", google_interactions_steps(m, ctx));
    return body;
}

/* ======================================================================
 * errors
 * ====================================================================== */

void google_ultra_request_reconsent(const char *email) {
    char *p = path_join(omc_agent_dir(), RECONSENT_FILE);
    json_t *v = json_obj();
    if (email && *email) json_set_str(v, "email", email);
    char *s = json_dump_js(v);
    if (fs_write(p, s, strlen(s)) != 0) LOGW("Could not record the Google AI Ultra re-consent request");
    free(s);
    json_free(v);
    free(p);
}

typedef struct {
    bool found;
    char *message;   /* owned, may be NULL */
    char *code;      /* owned: the code as text (number or string), may be NULL */
    bool code_num;
    int64_t code_int;
    char *reason;    /* owned: google.rpc.ErrorInfo.reason */
    bool has_quota, quota_allowance, quota_has_value;
    double quota_value;
    int64_t retry_delay_ms; /* google.rpc.RetryInfo.retryDelay, -1 none */
} ierr_t;

static void ierr_free(ierr_t *e) {
    free(e->message);
    free(e->code);
    free(e->reason);
    memset(e, 0, sizeof *e);
    e->retry_delay_ms = -1;
}

static const json_t *typed_detail(const json_t *details, const char *suffix) {
    json_t *d;
    json_arr_foreach(details, i, d) {
        const char *t = json_get_str(d, "@type");
        if (json_is_obj(d) && t && str_ends(t, suffix)) return d;
    }
    return NULL;
}

static bool allowance_violation(const json_t *v) {
    const char *id = json_get_str(v, "quotaId");
    return id && rm(R_ALLOWANCE_QUOTA_ID, id);
}

static bool parse_error_candidate(const char *text, size_t len, ierr_t *out) {
    while (len && isspace((unsigned char)*text)) text++, len--;
    if (!len || (*text != '{' && *text != '[')) return false;
    json_t *parsed = json_parse(text, len, NULL);
    /* 401s and gateway 403s arrive as a one-element array of google.rpc.Status */
    const json_t *status = json_is_arr(parsed) ? json_at(parsed, 0) : parsed;
    const json_t *error = json_get_obj(status, "error");
    if (!error) {
        json_free(parsed);
        return false;
    }
    out->found = true;
    const char *msg = json_get_str(error, "message");
    if (msg) out->message = xstrdup(msg);
    const json_t *code = json_get(error, "code");
    if (json_is_str(code)) out->code = xstrdup(json_sv(code));
    else if (json_is_num(code)) {
        out->code_num = true;
        out->code_int = json_get_int(error, "code", 0);
        out->code = xasprintf("%lld", (long long)out->code_int);
    }
    const json_t *details = json_get_arr(error, "details");
    const json_t *info = typed_detail(details, "google.rpc.ErrorInfo");
    if (!info) {
        json_t *d;
        json_arr_foreach(details, i, d) {
            if (json_is_str(json_get(d, "reason"))) {
                info = d;
                break;
            }
        }
    }
    const char *reason = json_get_str(info, "reason");
    if (reason) out->reason = xstrdup(reason);
    const json_t *violations = json_get_arr(typed_detail(details, "google.rpc.QuotaFailure"), "violations");
    if (violations) {
        const json_t *v = NULL, *x;
        json_arr_foreach(violations, i, x) {
            if (json_is_obj(x) && allowance_violation(x)) {
                v = x;
                break;
            }
        }
        if (!v) {
            json_arr_foreach(violations, i, x) {
                if (json_is_obj(x)) {
                    v = x;
                    break;
                }
            }
        }
        if (v) {
            out->has_quota = true;
            out->quota_allowance = allowance_violation(v);
            /* quotaValue is an int64, which JSON carries as a string */
            const json_t *raw = json_get(v, "quotaValue");
            if (json_is_num(raw)) {
                out->quota_has_value = true;
                out->quota_value = raw->is_int ? (double)raw->u.num.i : raw->u.num.d;
            } else if (json_is_str(raw) && !str_blank(json_sv(raw))) {
                char *end;
                double d = strtod(json_sv(raw), &end);
                if (str_blank(end) && isfinite(d)) {
                    out->quota_has_value = true;
                    out->quota_value = d;
                }
            }
        }
    }
    const char *delay = json_get_str(typed_detail(details, "google.rpc.RetryInfo"), "retryDelay");
    if (delay) {
        char *end;
        double s = strtod(delay, &end);
        if (end != delay && isdigit((unsigned char)*delay) && !strcmp(end, "s")) out->retry_delay_ms = (int64_t)llround(s * 1000);
    }
    json_free(parsed);
    return true;
}

/* parseInteractionsErrorBody: `{"error":{message,code}}` from a JSON body or from the SSE `event: error` frame Google
 * sends on a rejected stream */
static void parse_error_body(const char *body, ierr_t *out) {
    memset(out, 0, sizeof *out);
    out->retry_delay_ms = -1;
    if (!body) return;
    if (parse_error_candidate(body, strlen(body), out)) return;
    for (const char *line = body; *line;) {
        const char *nl = strchr(line, '\n');
        size_t n = nl ? (size_t)(nl - line) : strlen(line);
        if (n && line[n - 1] == '\r') n--;
        if (n >= 5 && !strncmp(line, "data:", 5) && parse_error_candidate(line + 5, n - 5, out)) return;
        if (!nl) break;
        line = nl + 1;
    }
}

typedef enum { REFUSAL_UNAVAILABLE, REFUSAL_ALLOWANCE, REFUSAL_BURST } refusal_t;

/* classifyQuotaRefusal: a zero quota never resets; a spent monthly allowance every plan model shares; a per-minute
 * burst limit that clears after a short wait */
static refusal_t classify_refusal(const ierr_t *e, const char *detail, int64_t wait_ms) {
    bool allowance_text = rm(R_ALLOWANCE_TEXT, detail);
    bool sanitized = false, sanitized_zero = false;
    pthread_once(&g_once, compile_all);
    rx_match_t mt;
    if (detail && g_rx[R_SANITIZED_QUOTA] && rx_search(g_rx[R_SANITIZED_QUOTA], detail, strlen(detail), 0, &mt)) {
        sanitized = true;
        sanitized_zero = mt.ngroups > 1 && mt.groups[1].start >= 0 && mt.groups[1].end - mt.groups[1].start == 1 &&
                         detail[mt.groups[1].start] == '0';
    }
    bool upgrade_only = rm(R_UPGRADE_TIER, detail) && !rm(R_RETRY_IN, detail) && wait_ms < 0;
    if (sanitized_zero || (!allowance_text && ((e->quota_has_value && e->quota_value == 0) || upgrade_only)))
        return REFUSAL_UNAVAILABLE;
    if (allowance_text || sanitized || (e->has_quota && e->quota_allowance) || wait_ms >= RESET_COUNTDOWN_MIN_MS)
        return REFUSAL_ALLOWANCE;
    return REFUSAL_BURST;
}

static bool scope_insufficient(int status, const ierr_t *e, const char *detail) {
    return status == 403 && (str_eq(e->reason, "ACCESS_TOKEN_SCOPE_INSUFFICIENT") || rm(R_INSUFFICIENT_SCOPES, detail));
}

/* the latest response's facts the error mapping and the retry decision read */
typedef struct {
    const ai_model_t *m;
    const ai_stream_opts_t *o;
    const char *url, *body;
    http_headers_t *h;
    char content_type[128];
    int64_t header_wait_ms; /* Retry-After (headers), -1 none */
    int transient_retries, propagation_retries;
    bool skip_replay;
} iat_t;

/* the wait a 429 states: RetryInfo, else the Retry-After header */
static int64_t stated_wait_ms(const ierr_t *e, int64_t header_wait_ms) { return e->retry_delay_ms >= 0 ? e->retry_delay_ms : header_wait_ms; }

/* httpError + interactionRefusal: the plan's own copy for a spent allowance, a zero quota, plan eligibility, a
 * declined scope and unsupported regions (Google's text links a Gemini API key tier upgrade, which does not apply to
 * per-user quota). err is the transport's text (its retry hint and request dump ride along). Owned. */
static char *interaction_refusal(const char *model_id, int status, const char *body, const char *content_type,
                                 int64_t header_wait_ms, const char *err) {
    ierr_t e;
    parse_error_body(body, &e);
    char *detail = NULL;
    if (e.message && !str_blank(e.message)) detail = str_trim(e.message);
    if (!detail) detail = ai_summarize_html_error(body, status, content_type && *content_type ? content_type : NULL);
    if (!detail && body && !str_blank(body)) detail = str_trim(body);
    if (!detail) detail = xstrdup("Unknown error");
    const char *scope_text = e.message ? e.message : body;
    if (scope_insufficient(status, &e, scope_text)) google_ultra_request_reconsent(NULL);
    char *text = NULL;
    bool own_hint = false;
    if (status == 429) {
        int64_t wait = stated_wait_ms(&e, header_wait_ms);
        refusal_t r = classify_refusal(&e, detail, wait);
        if (r == REFUSAL_UNAVAILABLE) {
            text = xasprintf("Model %s is not supported for per-user quota requests: your Google AI Ultra plan does not cover "
                             "this model or a feature the request uses. Switch to another Gemini model or " GEMINI_API_KEY_HINT ".",
                             model_id);
        } else if (r == REFUSAL_ALLOWANCE) {
            /* only a reset countdown times the block; the error keeps no other retry headers */
            own_hint = true;
            int64_t reset_ms = wait >= RESET_COUNTDOWN_MIN_MS ? wait : -1;
            char *reset = NULL;
            if (reset_ms >= 0) {
                char *d = ai_format_duration(reset_ms);
                reset = xasprintf("; it resets in %s", d);
                free(d);
            }
            char *hint = reset_ms >= 0 ? xasprintf(" retry-after-ms=%lld", (long long)reset_ms) : xstrdup("");
            text = xasprintf("You've reached your monthly Google AI Ultra allowance in third-party apps%s. Every Gemini model on "
                             "the plan shares it: " GEMINI_API_KEY_HINT ", or keep working in Antigravity (" ANTIGRAVITY_URL
                             ") on your weekly Google AI Ultra limits.%s",
                             reset ? reset : "", hint);
            free(reset);
            free(hint);
        }
    }
    if (!text && status == 403 && (str_eq(e.reason, "SERVICE_DISABLED") || rm(R_CLIENT_NOT_AUTHORIZED, detail)))
        text = xstrdup("Google has turned off Gemini access for omp's sign-in right now; signing in again will not help. Try "
                       "again later or " GEMINI_API_KEY_HINT ".");
    /* the sign-in stays stored: a grant without the scope (declined, or turned off at Google) is off, not dead */
    if (!text && scope_insufficient(status, &e, detail))
        text = xstrdup("Your Google AI Ultra plan is off for this Google account (declined at sign-in or turned off at "
                       "https://myaccount.google.com/connections). Run /login google-ai-ultra to turn it on.");
    /* Google's text carries the verification link, the only action that restores access */
    if (!text && status == 403 && ai_gemini_verification_required(detail))
        text = xasprintf("Google requires account verification before Gemini can be used: %s", detail);
    /* every other 403 is the plan-eligibility refusal: no Ultra plan, or it lapsed during the grant */
    if (!text && status == 403 && !rm(R_PROPAGATION, detail))
        text = xstrdup("Using your Google AI Ultra plan in omp requires an active Google AI Ultra subscription. Upgrade to Google "
                       "AI Ultra at " GOOGLE_AI_ULTRA_UPGRADE_URL ", or " GEMINI_API_KEY_HINT ".");
    if (!text && status == 400 && rm(R_UNSUPPORTED_LOCATION, detail))
        text = xasprintf("Gemini API access is not available in your region (%s)", detail);
    if (!text) {
        bool same = e.code_num && e.code_int == status;
        text = e.code && !same ? xasprintf("Gemini API error (%d %s): %s", status, e.code, detail)
                               : xasprintf("Gemini API error (%d): %s", status, detail);
        if (!err && header_wait_ms >= 0) { /* appendRetryAfterHint, when no transport text carries it */
            char *t = xasprintf("%s retry-after-ms=%lld", text, (long long)header_wait_ms);
            free(text);
            text = t;
        }
    }
    char *out;
    if (own_hint) { /* the transport's hint (a short default) must not reach the block: keep only the dump */
        const char *dump = err ? strstr(err, "\nraw-http-request") : NULL;
        out = xasprintf("%s%s", text, dump ? dump : "");
    } else {
        out = err ? ai_rewrap_http_error(text, err) : xstrdup(text);
    }
    free(text);
    free(detail);
    ierr_free(&e);
    return out;
}

char *google_interactions_refusal(const char *model_id, int status, const char *body, const http_headers_t *h) {
    return interaction_refusal(model_id, status, body, h ? http_headers_get(h, "content-type") : NULL,
                               h ? ai_retry_after_from_headers(h) : -1, NULL);
}

bool google_interactions_retryable(int status, const http_headers_t *h, const char *body) {
    if (status != 429) return true;
    ierr_t e;
    parse_error_body(body, &e);
    bool burst = classify_refusal(&e, e.message ? e.message : body, stated_wait_ms(&e, h ? ai_retry_after_from_headers(h) : -1)) ==
                 REFUSAL_BURST;
    ierr_free(&e);
    return burst;
}

/* ======================================================================
 * streaming: Interactions events folded into the assistant message, step by step
 * ====================================================================== */

typedef struct {
    int index;
    int content_index;
    int kind; /* 1 text, 2 thought, 3 call */
} istep_t;

typedef struct {
    ai_builder_t b;
    const ai_model_t *m;
    VEC(istep_t) open;
    char *completed_status; /* owned: interaction.status once interaction.completed arrived */
    char *completed_errors; /* owned: the final interaction.errors as "message (code); ...", reported with a failed status */
    char *error;            /* owned: an in-band `error` event */
} ifold_t;

static json_t *icontent(ifold_t *f) { return json_get(f->b.msg, "content"); }

static istep_t *find_open(ifold_t *f, int index) {
    for (size_t i = 0; i < f->open.n; i++)
        if (f->open.v[i].index == index) return &f->open.v[i];
    return NULL;
}

static bool current(ifold_t *f, const istep_t *s) { return f->b.cur_index >= 0 && f->b.cur_index == s->content_index; }

static void stop_step(ifold_t *f, int index) {
    for (size_t i = 0; i < f->open.n; i++) {
        if (f->open.v[i].index != index) continue;
        if (current(f, &f->open.v[i])) aib_end_block(&f->b);
        f->open.v[i] = f->open.v[--f->open.n];
        return;
    }
}

static void close_all(ifold_t *f) {
    while (f->open.n) {
        int lo = 0;
        for (size_t i = 1; i < f->open.n; i++)
            if (f->open.v[i].index < f->open.v[lo].index) lo = (int)i;
        stop_step(f, f->open.v[lo].index);
    }
}

static bool has_tool_call(ifold_t *f) {
    json_t *b;
    json_arr_foreach(icontent(f), i, b) {
        if (str_eq(json_get_str(b, "type"), "toolCall")) return true;
    }
    return false;
}

static bool tool_id_used(ifold_t *f, const char *id) {
    json_t *b;
    json_arr_foreach(icontent(f), i, b) {
        if (str_eq(json_get_str(b, "type"), "toolCall") && str_eq(json_get_str(b, "id"), id)) return true;
    }
    return false;
}

static istep_t *open_step(ifold_t *f, int index, const char *type, const json_t *st) {
    istep_t s = {.index = index};
    if (str_eq(type, "thought") || str_eq(type, "model_output")) {
        s.kind = str_eq(type, "thought") ? 2 : 1;
        aib_open_block(&f->b, s.kind == 2);
        s.content_index = f->b.cur_index;
    } else if (str_eq(type, "function_call")) {
        const char *name = json_get_str(st, "name"), *id = json_get_str(st, "id");
        char *gen = !id || !*id || tool_id_used(f, id) ? google_next_tool_call_id(name && *name ? name : "tool") : NULL;
        aib_toolcall_start(&f->b, gen ? gen : id, name ? name : "");
        free(gen);
        s.kind = 3;
        s.content_index = f->b.cur_index;
        const json_t *args = json_get(st, "arguments");
        if (json_is_obj(args) && json_len(args) > 0) {
            char *a = json_dump(args, 0);
            aib_toolcall_delta(&f->b, a, strlen(a));
            free(a);
        }
    } else {
        return NULL; /* server-side tool steps are never requested */
    }
    vec_push(&f->open, s);
    return &f->open.v[f->open.n - 1];
}

static void append_text(ifold_t *f, const istep_t *s, const char *t) {
    if (!t || !*t) return;
    if (current(f, s)) {
        if (s->kind == 2) aib_thinking_delta(&f->b, t, strlen(t));
        else aib_text_delta(&f->b, t, strlen(t));
        return;
    }
    /* a step whose block another step closed: its text still lands in its own block */
    json_t *blk = json_at(icontent(f), (size_t)s->content_index);
    const char *key = s->kind == 2 ? "thinking" : "text";
    char *joined = xasprintf("%s%s", json_get_str(blk, key) ? json_get_str(blk, key) : "", t);
    json_set(blk, key, json_str_own(joined));
}

static void sign(ifold_t *f, const istep_t *s, const char *sig) {
    if (!sig || !*sig) return;
    json_t *blk = json_at(icontent(f), (size_t)s->content_index);
    if (s->kind == 2) json_set_str(blk, "thinkingSignature", sig);
    else if (s->kind == 3) json_set_str(blk, "thoughtSignature", sig);
}

static void on_step_start(ifold_t *f, int index, const json_t *st) {
    if (find_open(f, index)) return;
    istep_t *s = open_step(f, index, json_get_str(st, "type"), st);
    if (!s) return;
    istep_t copy = *s;
    json_t *part;
    if (copy.kind == 2) {
        sign(f, &copy, json_get_str(st, "signature"));
        json_arr_foreach(json_get_arr(st, "summary"), i, part) append_text(f, &copy, json_get_str(part, "text"));
    } else if (copy.kind == 1) {
        json_arr_foreach(json_get_arr(st, "content"), i, part) append_text(f, &copy, json_get_str(part, "text"));
    } else {
        sign(f, &copy, json_get_str(st, "signature"));
    }
}

static void on_step_delta(ifold_t *f, int index, const json_t *d) {
    const char *ty = json_get_str(d, "type");
    istep_t *s = find_open(f, index);
    if (!s) { /* a delta before its step.start: infer the step from the delta kind */
        const char *st = str_eq(ty, "text") ? "model_output"
                         : str_eq(ty, "arguments_delta")                                     ? "function_call"
                         : str_eq(ty, "thought_summary") || str_eq(ty, "thought_signature") ? "thought"
                                                                                             : NULL;
        if (!st) return;
        s = open_step(f, index, st, NULL);
        if (!s) return;
    }
    istep_t copy = *s;
    if (str_eq(ty, "thought_summary")) {
        if (copy.kind == 2) append_text(f, &copy, json_get_str(json_get_obj(d, "content"), "text"));
    } else if (str_eq(ty, "thought_signature")) {
        sign(f, &copy, json_get_str(d, "signature"));
    } else if (str_eq(ty, "text")) {
        if (copy.kind == 1) append_text(f, &copy, json_get_str(d, "text"));
    } else if (str_eq(ty, "arguments_delta")) {
        const char *a = json_get_str(d, "arguments");
        if (copy.kind == 3 && a && *a && current(f, &copy)) aib_toolcall_delta(&f->b, a, strlen(a));
    }
}

static void apply_usage(ifold_t *f, const json_t *u) {
    json_t *meta = json_obj();
    static const char *const MAP[][2] = {{"total_input_tokens", "promptTokenCount"},
                                         {"total_cached_tokens", "cachedContentTokenCount"},
                                         {"total_output_tokens", "candidatesTokenCount"},
                                         {"total_thought_tokens", "thoughtsTokenCount"},
                                         {"total_tokens", "totalTokenCount"}};
    for (size_t i = 0; i < ARRAY_LEN(MAP); i++) {
        const json_t *v = json_get(u, MAP[i][0]);
        if (json_is_num(v)) json_set_int(meta, MAP[i][1], json_get_int(u, MAP[i][0], 0));
    }
    google_apply_usage(&f->b, meta);
    json_free(meta);
}

static int ifold_event(void *ud, const char *event, const char *data, size_t len) {
    ifold_t *f = ud;
    json_t *ev = json_parse(data, len, NULL);
    if (!json_is_obj(ev)) {
        json_free(ev);
        return 0;
    }
    const char *type = json_get_str(ev, "event_type");
    if (!type && str_eq(event, "error")) type = "error";
    const json_t *idx = json_get(ev, "index");
    bool has_index = json_is_num(idx);
    int index = has_index ? (int)json_get_int(ev, "index", 0) : 0;
    int rc = 0;
    if (str_eq(type, "step.start")) {
        const json_t *st = json_get_obj(ev, "step");
        if (has_index && st) on_step_start(f, index, st);
    } else if (str_eq(type, "step.delta")) {
        const json_t *d = json_get_obj(ev, "delta");
        if (has_index && d) on_step_delta(f, index, d);
    } else if (str_eq(type, "step.stop")) {
        if (has_index) stop_step(f, index);
    } else if (str_eq(type, "interaction.completed")) {
        close_all(f);
        const json_t *in = json_get_obj(ev, "interaction");
        const char *st = json_get_str(in, "status");
        free(f->completed_status);
        f->completed_status = xstrdup(st ? st : "unknown");
        free(f->completed_errors);
        f->completed_errors = NULL;
        const json_t *errs = json_get_arr(in, "errors"), *e;
        if (json_len(errs)) {
            sb_t b = SB_INIT;
            json_arr_foreach(errs, i, e) {
                char *msg = str_trim(json_get_str(e, "message"));
                const json_t *code = json_get(e, "code");
                if (i) sb_append(&b, "; ");
                sb_append(&b, !str_empty(msg) ? msg : "unknown error");
                if (json_is_str(code)) sb_appendf(&b, " (%s)", json_sv(code));
                else if (json_is_num(code)) sb_appendf(&b, " (%.15g)", code->u.num.d);
                free(msg);
            }
            f->completed_errors = sb_detach(&b);
        }
        const json_t *u = json_get_obj(in, "usage");
        if (u) apply_usage(f, u);
    } else if (str_eq(type, "error")) {
        const json_t *e = json_get_obj(ev, "error");
        const char *msg = json_get_str(e, "message");
        char *m = msg && !str_blank(msg) ? str_trim(msg) : xstrdup("unknown error");
        const json_t *code = json_get(e, "code");
        char *c = json_is_str(code) ? xasprintf(" (%s)", json_sv(code))
                  : json_is_num(code) ? xasprintf(" (%lld)", (long long)json_get_int(e, "code", 0))
                                      : xstrdup("");
        if (!f->error) f->error = xasprintf("Gemini stream error%s: %s", c, m);
        free(m);
        free(c);
        rc = 2;
    }
    /* interaction.created / interaction.status_update carry nothing to render */
    json_free(ev);
    return rc;
}

static void ifold_free(ifold_t *f) {
    vec_free(&f->open);
    free(f->completed_status);
    free(f->completed_errors);
    free(f->error);
    aib_free(&f->b);
}

/* fetchWithRetry's verdict (isRetryableInteractionResponse) plus the permission-propagation retries */
static int64_t ia_on_failure(void *ud, int status, const char *body, http_headers_t *headers) {
    (void)headers;
    iat_t *at = ud;
    ierr_t e;
    parse_error_body(body, &e);
    int64_t d = -1;
    if (status == 403 && at->propagation_retries < (int)ARRAY_LEN(PERMISSION_PROPAGATION_RETRY_DELAYS_MS) &&
        rm(R_PROPAGATION, e.message ? e.message : body)) {
        d = PERMISSION_PROPAGATION_RETRY_DELAYS_MS[at->propagation_retries++];
        LOGW("Google AI Ultra permission propagation pending (attempt %d); retrying in %lldms", at->propagation_retries,
             (long long)d);
        ierr_free(&e);
        return d;
    }
    bool retryable = status == 0 || status == 408 || status == 429 || status >= 500;
    /* a 429 for a spent allowance or a zero quota never clears in time */
    if (retryable && status == 429 &&
        classify_refusal(&e, e.message ? e.message : body, stated_wait_ms(&e, at->header_wait_ms)) != REFUSAL_BURST)
        retryable = false;
    if (retryable && at->transient_retries < TRANSIENT_MAX_ATTEMPTS - 1) {
        int64_t cap = at->o->max_retry_delay_ms > 0 ? at->o->max_retry_delay_ms : 60000;
        int64_t hint = status ? ai_extract_retry_hint(NULL, body) : -1;
        if (hint < 0 && status) hint = at->header_wait_ms;
        if (hint < 0 || hint <= cap) {
            d = MIN(hint >= 0 ? hint : TRANSIENT_RETRY_DELAYS_MS[MIN(at->transient_retries, 1)], cap);
            at->transient_retries++;
            LOGW("transient provider error (attempt %d): HTTP %d; retrying in %lldms", at->transient_retries, status, (long long)d);
        }
    }
    ierr_free(&e);
    return d >= 0 ? d : -2;
}

static void ia_on_headers(void *ud, int status, const http_headers_t *h) {
    iat_t *at = ud;
    at->content_type[0] = 0;
    at->header_wait_ms = -1;
    if (status < 400) return;
    const char *ct = http_headers_get(h, "content-type");
    if (ct) snprintf(at->content_type, sizeof at->content_type, "%s", ct);
    at->header_wait_ms = ai_retry_after_from_headers(h);
}

/* streamGoogleInteractionsOnce */
static json_t *interactions_once(void *self, ai_event_cb cb, void *ud) {
    iat_t *at = self;
    ifold_t f = {0};
    aib_init(&f.b, at->m, cb, ud);
    f.m = at->m;
    at->transient_retries = at->propagation_retries = 0;
    int status = 0;
    char *err = NULL;
    ai_post_ex_t ex = {.on_headers = ia_on_headers, .on_failure = ia_on_failure, .hook_ud = at};
    int rc = ai_sse_post_ex(at->url, at->h, at->body, at->o, ifold_event, &f, &status, &err, &ex);
    json_t *result;
    if (rc == -2) {
        result = aib_finish(&f.b, "aborted", err ? err : "Request was aborted");
    } else if (rc == -1) {
        char *msg = status >= 400 ? interaction_refusal(at->m->id, status, ex.err_body, at->content_type, at->header_wait_ms, err)
                                  : xstrdup(err ? err : "request failed");
        /* the transport already spent its retries on this status; a replay would multiply them */
        if (status == 408 || status == 429 || status >= 500) ai_mark_transport_exhausted();
        result = aib_finish(&f.b, "error", msg);
        free(msg);
    } else if (f.error) {
        result = aib_finish(&f.b, "error", f.error);
    } else if (rc != 0 && rc != 1) {
        result = aib_finish(&f.b, "error", err ? err : "request failed");
    } else if (!f.completed_status) {
        close_all(&f);
        result = aib_finish(&f.b, "error", "Gemini stream ended before terminal completion event (interaction.completed)");
    } else {
        const char *st = f.completed_status;
        const char *reason = str_eq(st, "requires_action") ? "toolUse"
                             : str_eq(st, "incomplete")    ? "length"
                             : str_eq(st, "completed")     ? (has_tool_call(&f) ? "toolUse" : "stop")
                                                           : NULL;
        if (reason) {
            result = aib_finish(&f.b, reason, NULL);
        } else {
            /* interactionStatusError: the interaction's own errors (e.g. malformed_tool_call) let the shared classifiers
             * tell a retryable failure from a terminal one */
            char *e = f.completed_errors ? xasprintf("Gemini interaction ended with status %s: %s", st, f.completed_errors)
                                         : xasprintf("Gemini interaction ended with status %s", st);
            result = aib_finish(&f.b, "error", e);
            free(e);
        }
    }
    free(ex.err_body);
    free(err);
    ifold_free(&f);
    return result;
}

json_t *provider_google_interactions_stream(const ai_model_t *m, const ai_context_t *ctx, const ai_stream_opts_t *o,
                                            ai_event_cb cb, void *ud) {
    ai_stream_opts_t defo;
    if (!o) {
        ai_stream_opts_init(&defo);
        o = &defo;
    }
    const char *key = o->api_key;
    if (!key || !*key) {
        char *e = xasprintf("No API key for provider %s", m->provider);
        ai_builder_t b;
        aib_init(&b, m, cb, ud);
        json_t *msg = aib_finish(&b, "error", e);
        aib_free(&b);
        free(e);
        return msg;
    }
    /* GOOGLE_INTERACTIONS_PATH is the per-user quota method: the standard `/interactions` method rejects per-user quota
     * tokens (403 ACCESS_TOKEN_SCOPE_INSUFFICIENT) */
    const char *base_in = m->base_url && !str_blank(m->base_url) ? m->base_url : GOOGLE_INTERACTIONS_BASE_URL;
    char *base = str_trim(base_in);
    size_t bl = strlen(base);
    while (bl && base[bl - 1] == '/') base[--bl] = 0;
    char *url = xasprintf("%s" GOOGLE_INTERACTIONS_PATH, base);
    free(base);
    http_headers_t h = {0};
    ai_apply_headers(&h, m, o);
    /* Google attributes plan traffic by the client's own User-Agent; no header override may replace it */
    http_headers_set(&h, "User-Agent", OMC_NAME "/" OMC_VERSION);
    char *bearer = xasprintf("Bearer %s", key);
    http_headers_set(&h, "Authorization", bearer);
    free(bearer);
    http_headers_set(&h, "Content-Type", "application/json");
    http_headers_set(&h, "Accept", "text/event-stream");
    ai_stream_opts_t io = *o; /* the attempt's on_failure hook owns the transport retries */
    io.max_retries = 0;
    json_t *params = google_interactions_build_request(m, ctx, &io);
    if (io.on_payload) io.on_payload(io.payload_ud, params);
    char *body = json_dump(params, 0);
    json_free(params);
    iat_t at = {.m = m, .o = &io, .url = url, .body = body, .h = &h, .header_wait_ms = -1};
    /* streamGoogleInteractions: empty completions and transient failures before any output replay once more */
    json_t *result = ai_replay_safe_stream(interactions_once, &at, &io, cb, ud, true, PROVIDER_ERROR_RETRIES);
    free(body);
    free(url);
    http_headers_free(&h);
    return result;
}
