/* interceptor.c - tool intent interceptor: redirects or blocks tool calls using regex patterns and/or batched judge
 * questions (`toolInterceptor.enabled`, `toolInterceptor.rules`; port of omp tools/tool-interceptor.ts).
 *
 * - A rule with `pattern` only blocks as soon as the regex matches (no judge call).
 * - Rules with `question` only are batched into one judge request.
 * - A rule with both uses `pattern` as a prefilter: the judge is asked only when it matches.
 * The earliest blocking rule in `rules` order wins. Question rules fail open: without a judge, or when it fails or
 * times out (judgment.attemptTimeoutMs), they never block. */
#include "interceptor.h"

#include "config/settings.h"
#include <ctype.h>
#include "text/glob.h"
#include "text/regex.h"
#include "text/rxbt.h"

#include <math.h>
#include <pthread.h>

#define JUDGED_RULE_THRESHOLD 0.7
/* jevPrefix(.., JUDGED_CONTENT_MAX_TOKENS = 32000): omc has no Jev tokenizer, so the judged content is cut at
 * 4 bytes a token */
#define JUDGED_CONTENT_MAX_BYTES (32000 * 4)

/* a rule's targets, regex and trimmed fields */
typedef struct {
    const json_t *rule;
    strvec_t targets;
    bool has_pattern;
    rxbt_t *regex; /* NULL with has_pattern: the pattern does not compile, so it never matches */
    char *question, *suggested;
} compiled_t;

static char *trimmed_or_null(const char *s) {
    if (!s) return NULL;
    char *t = str_trim(s);
    if (*t) return t;
    free(t);
    return NULL;
}

static int js_flags(const char *f) {
    int r = 0;
    for (; f && *f; f++) {
        if (*f == 'i') r |= RX_ICASE;
        else if (*f == 'm') r |= RX_MULTILINE;
        else if (*f == 's') r |= RX_DOTALL;
    }
    return r;
}

static void compile_rule(const json_t *rule, compiled_t *c) {
    memset(c, 0, sizeof *c);
    c->rule = rule;
    const json_t *t = json_get(rule, "tools"), *x;
    if (json_is_str(t)) {
        char *s = trimmed_or_null(json_sv(t));
        if (s) strvec_push_own(&c->targets, s);
    } else {
        json_arr_foreach(t, i, x) {
            char *s = json_is_str(x) ? trimmed_or_null(json_sv(x)) : NULL;
            if (s) strvec_push_own(&c->targets, s);
        }
    }
    if (!c->targets.n) strvec_push(&c->targets, "*");
    const char *pat = json_get_str(rule, "pattern");
    if (pat && *pat) {
        c->has_pattern = true;
        c->regex = rxbt_compile(pat, js_flags(json_get_str(rule, "flags")), NULL);
    }
    c->question = trimmed_or_null(json_get_str(rule, "question"));
    c->suggested = trimmed_or_null(json_get_str(rule, "suggestedTool"));
}

static void compiled_free(compiled_t *c) {
    strvec_free(&c->targets);
    rxbt_free(c->regex);
    free(c->question);
    free(c->suggested);
}

static bool matches_tool_pattern(const char *name, const char *pattern) {
    if (str_eq(pattern, "*")) return true;
    if (!strchr(pattern, '*')) return str_eq(name, pattern);
    return glob_match(pattern, name, 0);
}

/* applicableRule: it targets one of `names`, its whenPolicy (if any) matches, its suggestedTool (if any) is
 * available, and it has a pattern or question to evaluate */
static bool applicable(const compiled_t *c, const strvec_t *names, const char *policy, const strvec_t *available) {
    const char *when = json_get_str(c->rule, "whenPolicy");
    if ((str_eq(when, "prompt") || str_eq(when, "allow")) && !str_eq(policy, when)) return false;
    if (!c->has_pattern && !c->question) return false;
    if (c->suggested && !(available && strvec_contains(available, c->suggested))) return false;
    for (size_t i = 0; i < c->targets.n; i++)
        for (size_t k = 0; k < names->n; k++)
            if (matches_tool_pattern(names->v[k], c->targets.v[i])) return true;
    return false;
}

static void push_candidate(strvec_t *out, const char *v) {
    if (!strvec_contains(out, v)) strvec_push(out, v);
    char *t = str_trim(v);
    if (strcmp(t, v) != 0 && !strvec_contains(out, t)) strvec_push(out, t);
    free(t);
}

/* extractCandidateStrings: eval's code or bash's command alone, else the primary string arguments and the arguments
 * (without `i`) as JSON */
static void candidate_strings(const char *tool, const json_t *args, strvec_t *out) {
    if (json_is_str(args)) {
        push_candidate(out, json_sv(args));
        return;
    }
    if (!json_is_obj(args)) return;
    if (str_eq(tool, "eval") && json_get_str(args, "code")) {
        push_candidate(out, json_get_str(args, "code"));
        return;
    }
    if (str_eq(tool, "bash") && json_get_str(args, "command")) {
        push_candidate(out, json_get_str(args, "command"));
        return;
    }
    static const char *const KEYS[] = {"code", "command", "input", "content", "path", "query"};
    for (size_t i = 0; i < ARRAY_LEN(KEYS); i++)
        if (json_get_str(args, KEYS[i])) push_candidate(out, json_get_str(args, KEYS[i]));
    json_t *rest = json_clone(args);
    json_del(rest, "i");
    char *s = json_dump(rest, 0);
    push_candidate(out, s);
    free(s);
    json_free(rest);
}

static bool pattern_matches(const rxbt_t *rx, const strvec_t *cands) {
    for (size_t i = 0; i < cands->n; i++)
        if (rxbt_search(rx, cands->v[i], strlen(cands->v[i]), 0, NULL, 0)) return true;
    return false;
}

static char *jev_prefix(const char *s) {
    size_t n = strlen(s);
    if (n <= JUDGED_CONTENT_MAX_BYTES) return xstrdup(s);
    n = JUDGED_CONTENT_MAX_BYTES;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    return xstrndup(s, n);
}

/* buildToolJudgmentState */
static json_t *judgment_state(const char *tool, const json_t *args) {
    json_t *st = json_obj();
    json_set_str(st, "tool", tool);
    if (json_is_obj(args) && str_eq(tool, "eval") && json_get_str(args, "code")) {
        if (json_get_str(args, "language")) json_set_str(st, "language", json_get_str(args, "language"));
        json_set(st, "code", json_str_own(jev_prefix(json_get_str(args, "code"))));
        return st;
    }
    char *ser = json_is_obj(args) ? json_dump(args, 2) : json_is_str(args) ? xstrdup(json_sv(args)) : xstrdup("");
    json_set(st, "arguments", json_str_own(jev_prefix(ser)));
    free(ser);
    return st;
}

/* formatInterceptionDenyReason: the message, naming the suggested tool when the message does not */
static char *deny_reason(const char *message, const char *suggested) {
    char *msg = trimmed_or_null(message);
    if (!msg) return suggested ? xasprintf("Use the `%s` tool instead.", suggested) : NULL;
    if (!suggested) return msg;
    size_t sl = strlen(suggested);
    for (const char *p = strstr(msg, suggested); p; p = strstr(p + 1, suggested)) {
        char b = p == msg ? 0 : p[-1], a = p[sl];
        bool lb = !b || !(isalnum((unsigned char)b) || b == '_' || b == '-');
        bool rb = !a || !(isalnum((unsigned char)a) || a == '_' || a == '-');
        if (lb && rb) return msg;
    }
    char *r = xasprintf("%s (Suggested tool: `%s`)", msg, suggested);
    free(msg);
    return r;
}

/* the built-in rules when toolInterceptor.rules is unset */
static const json_t *rules_setting(json_t **owned) {
    const json_t *v = settings_get("toolInterceptor.rules");
    if (json_is_arr(v)) return v;
    *owned = settings_tool_interceptor_default_rules();
    return *owned;
}

typedef struct {
    volatile sig_atomic_t flag;
    volatile sig_atomic_t *caller;
    int64_t deadline;
    bool done;
    pthread_mutex_t mu;
    pthread_cond_t cv;
} timer_t_;

/* AbortSignal.any([caller, timeout]): raises `flag` when the caller cancels or the attempt timeout passes */
static void *timer_main(void *p) {
    timer_t_ *t = p;
    pthread_mutex_lock(&t->mu);
    while (!t->done) {
        if ((t->caller && *t->caller) || mono_ms() >= t->deadline) {
            t->flag = 1;
            break;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 20 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&t->cv, &t->mu, &ts);
    }
    pthread_mutex_unlock(&t->mu);
    return NULL;
}

static bool g_warned_no_judge;

char *tool_interceptor_check(tool_env_t *env, const tool_interceptor_call_t *call, bool *aborted) {
    *aborted = false;
    json_t *owned = NULL;
    const json_t *rules = rules_setting(&owned);
    strvec_t names = {0}, cands = {0};
    strvec_push(&names, call->tool);
    for (size_t i = 0; call->aliases && i < call->aliases->n; i++)
        if (*call->aliases->v[i] && !str_eq(call->aliases->v[i], call->tool)) strvec_push(&names, call->aliases->v[i]);
    bool have_cands = false;
    VEC(compiled_t) judged = {0};
    char *block = NULL;
    const json_t *r;
    json_arr_foreach(rules, ri, r) {
        if (!json_is_obj(r)) continue;
        compiled_t c;
        compile_rule(r, &c);
        if (!applicable(&c, &names, call->policy, call->available)) {
            compiled_free(&c);
            continue;
        }
        if (c.has_pattern) {
            if (!have_cands) candidate_strings(call->tool, call->args, &cands), have_cands = true;
            if (!c.regex || !pattern_matches(c.regex, &cands)) {
                compiled_free(&c);
                continue;
            }
        }
        if (!c.question) { /* a matched pattern-only rule ends the scan */
            block = deny_reason(json_get_str(r, "message"), c.suggested);
            if (!block) block = xstrdup("");
            compiled_free(&c);
            break;
        }
        vec_push(&judged, c);
    }
    strvec_free(&cands);
    strvec_free(&names);
    if (judged.n && env->judge) {
        json_t *questions = json_obj();
        for (size_t i = 0; i < judged.n; i++) {
            json_t *q = json_obj();
            json_set_str(q, "type", "bool"); /* a NoulQuestion: omc's judgment names it `bool` */
            json_set_str(q, "instructions", judged.v[i].question);
            char key[24];
            snprintf(key, sizeof key, "q%zu", i);
            json_set(questions, key, q);
        }
        json_t *state = judgment_state(call->tool, call->judgment_args ? call->judgment_args : call->args);
        int64_t tmo = settings_int("judgment.attemptTimeoutMs", 3000);
        timer_t_ t = {.caller = call->cancel, .deadline = mono_ms() + (tmo > 0 ? tmo : 3000)};
        pthread_mutex_init(&t.mu, NULL);
        pthread_cond_init(&t.cv, NULL);
        pthread_t th;
        bool th_ok = pthread_create(&th, NULL, timer_main, &t) == 0;
        char *err = NULL;
        json_t *answers = env->judge(env, NULL, state, questions, th_ok ? &t.flag : call->cancel, NULL, &err);
        pthread_mutex_lock(&t.mu);
        t.done = true;
        pthread_cond_signal(&t.cv);
        pthread_mutex_unlock(&t.mu);
        if (th_ok) pthread_join(th, NULL);
        pthread_mutex_destroy(&t.mu);
        pthread_cond_destroy(&t.cv);
        if (call->cancel && *call->cancel) {
            *aborted = true; /* a caller abort is rethrown */
        } else if (!answers) {
            LOGW("toolInterceptor: judge evaluation failed; question-backed rules are failing open (tool %s: %s)", call->tool,
                 err ? err : "no answer");
        } else {
            for (size_t i = 0; i < judged.n; i++) {
                char key[24];
                snprintf(key, sizeof key, "q%zu", i);
                const json_t *a = json_get(answers, key);
                const json_t *v = json_get(a, "bool");
                if (!v) v = json_get(a, "noul");
                double p = json_is_num(v) && isfinite(v->u.num.d) ? v->u.num.d : 0;
                const json_t *th_v = json_get(judged.v[i].rule, "threshold");
                double thr = json_is_num(th_v) ? th_v->u.num.d : JUDGED_RULE_THRESHOLD;
                if (p >= thr) {
                    free(block);
                    block = deny_reason(json_get_str(judged.v[i].rule, "message"), judged.v[i].suggested);
                    if (!block) block = xstrdup("");
                    break;
                }
            }
        }
        free(err);
        json_free(answers);
        json_free(state);
        json_free(questions);
    } else if (judged.n && !g_warned_no_judge) {
        g_warned_no_judge = true; /* a missing judge role is a standing state, reported once */
        LOGW("toolInterceptor: judge role unavailable; question-backed rules are failing open (tool %s)", call->tool);
    }
    for (size_t i = 0; i < judged.n; i++) compiled_free(&judged.v[i]);
    vec_free(&judged);
    json_free(owned);
    if (*aborted) {
        free(block);
        return NULL;
    }
    return block;
}
