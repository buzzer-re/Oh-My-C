/* ttsr.c - the rules of a session: registration, matching against streams and completed output, repeat policy and the
 * texts that deliver them. See ttsr.h; the session side is ttsr_session.c. */
#define _GNU_SOURCE /* memmem */
#include "ttsr.h"

#include "config/settings.h"
#include "core/fs.h"
#include "prompt/template.h"
#include "text/glob.h"
#include "text/regex.h"
#include "text/rxbt.h"
#include "tools/approval.h"
#include "tools/astpat.h"
#include "tools/jobs.h"

#include <ctype.h>
#include <pthread.h>

/* ---------- conditions ---------- */

struct ttsr_cond {
    rx_t *rx;     /* linear engine */
    rxbt_t *bt;   /* look-around and backreferences */
};

/* a JS pattern in the engines' syntax: JS's own \w, \d and \s, `[` literal inside a class, `\uXXXX`, and a `{` that opens
 * no count */
static char *js_pattern(const char *p) {
    static const struct {
        char esc;
        const char *set;
    } SETS[] = {{'w', "0-9A-Za-z_"},
                {'d', "0-9"},
                {'s', "\\t-\\r \xc2\xa0\xe1\x9a\x80\xe2\x80\x80-\xe2\x80\x8a\xe2\x80\xa8\xe2\x80\xa9\xe2\x80\xaf\xe2\x81\x9f\xe3\x80\x80\xef\xbb\xbf"}};
    sb_t b = SB_INIT;
    bool cls = false;
    for (; *p; p++) {
        if (*p == '\\' && p[1]) {
            const char *set = NULL;
            for (size_t i = 0; i < ARRAY_LEN(SETS); i++)
                if (tolower((unsigned char)p[1]) == SETS[i].esc) set = SETS[i].set;
            bool negated = isupper((unsigned char)p[1]);
            if (set && !(cls && negated)) {
                sb_append(&b, cls ? "" : negated ? "[^" : "[");
                sb_append(&b, set);
                if (!cls) sb_putc(&b, ']');
                p++;
                continue;
            }
            if (p[1] == 'u' && isxdigit((unsigned char)p[2]) && isxdigit((unsigned char)p[3]) && isxdigit((unsigned char)p[4]) && isxdigit((unsigned char)p[5])) {
                char hex[5] = {p[2], p[3], p[4], p[5], 0}, ch[8];
                uint32_t cp = (uint32_t)strtoul(hex, NULL, 16);
                unsigned hi = 0;
                /* a class range over the surrogates takes the halves of any character past U+FFFF */
                if (cls && cp <= 0xD800 && sscanf(p + 6, "-\\u%4x", &hi) == 1 && hi >= 0xDFFF) sb_append(&b, "\xf0\x90\x80\x80-\xf4\x8f\xbf\xbf");
                if (cp < 0x80) sb_appendf(&b, "\\x%02X", cp);
                else sb_appendn(&b, ch, (size_t)utf8_encode(cp, ch));
                p += 5;
                continue;
            }
            sb_putc(&b, *p++);
        } else if (cls) {
            if (*p == ']') cls = false;
            else if (*p == '[' || (p[1] == *p && strchr("&~-", *p))) sb_putc(&b, '\\');
        } else if (*p == '[') {
            cls = true;
            sb_putc(&b, *p);
            if (p[1] == '^') sb_putc(&b, *++p);
            continue;
        } else if (*p == '{') {
            const char *q = p + 1;
            while (isdigit((unsigned char)*q)) q++;
            if (q > p + 1 && *q == ',') for (q++; isdigit((unsigned char)*q);) q++;
            if (q == p + 1 || *q != '}') sb_putc(&b, '\\');
        }
        sb_putc(&b, *p);
    }
    return sb_detach(&b);
}

ttsr_cond_t *ttsr_cond_new(const char *pattern, char **err) {
    ttsr_cond_t c = {0};
    char *js = js_pattern(pattern);
    c.rx = rx_compile(js, 0, NULL);
    if (!c.rx) c.bt = rxbt_compile(js, 0, err);
    free(js);
    return c.rx || c.bt ? memcpy(xmalloc(sizeof c), &c, sizeof c) : NULL;
}

void ttsr_cond_free(ttsr_cond_t *c) {
    if (!c) return;
    rx_free(c->rx);
    rxbt_free(c->bt);
    free(c);
}

static bool cond_test(const ttsr_cond_t *c, const char *text, size_t len, size_t from) {
    return c->rx ? rx_is_match(c->rx, text, len, from) : rxbt_search(c->bt, text, len, from, NULL, 0);
}

bool ttsr_cond_matches(const ttsr_cond_t *c, const char *text, size_t len) { return cond_test(c, text, len, 0); }

/* ---------- state ---------- */

typedef struct {
    char *tool; /* lowercase, NULL: any tool */
    char *glob; /* NULL: any path */
} tool_scope_t;

typedef struct {
    rule_t rule;
    VEC(ttsr_cond_t *) conds;
    VEC(astpat_t *) asts;
    bool text, thinking, any_tool;
    VEC(tool_scope_t) tools;
    bool injected;        /* has an injection record */
    int last_injected_at; /* the turn its reminder landed in (TtsrManager lastInjectedAt) */
    bool reserved;        /* a queued notice carries it (TtsrCoordinator #deferredReservations) */
    char *excerpt;        /* the text that matched, for a pending match */
} trule_t;

typedef VEC(trule_t *) trules_t;

/* one stream of the current response: a kind of prose, or a tool call */
typedef struct {
    int index; /* content index of a tool call; -1 prose */
    ttsr_source_t source;
    sb_t buf;
    size_t line;     /* the start of the line the last scan ended in */
    size_t scanned;  /* buffer length at that scan */
    size_t full;     /* buffer length at the last scan of the whole buffer */
    /* partial checks of a tool call: when the last one ran, whether text arrived since and completed a line */
    bool checked, line_done;
    int64_t checked_at;
    bool ended; /* its end event came: the final check ran */
} stream_t;

struct ttsr {
    trules_t rules;
    bool live; /* follows the ttsr.* settings */
    VEC(stream_t) streams;
    trules_t pending;       /* matches for the interrupt or the notice after the message */
    json_t *tool_reminders; /* tool_call_id -> [rule names] (#perToolInjections) */
    json_t *announced;      /* stream key -> {rule name: true} (#emittedTriggerRules) */
    int message_count;      /* completed turns (TtsrManager #messageCount) */
    pthread_mutex_t mu;
};

static bool enabled(const ttsr_t *t) { return !t->live || settings_bool("ttsr.enabled", true); }

/* TtsrManager #canTrigger: a rule's own `repeatMode` wins over ttsr.repeatMode; `once` never repeats, `after-gap`
 * waits ttsr.repeatGap completed turns after the turn its reminder landed in, `always` one (omp 8c71a84a79,
 * ba99634f57, e792797d1c) */
static bool can_trigger(const ttsr_t *t, const trule_t *r) {
    if (r->reserved) return false;
    if (!r->injected) return true;
    const char *mode = r->rule.repeat_mode ? r->rule.repeat_mode : t->live ? settings_str("ttsr.repeatMode", "once") : "once";
    if (!str_eq(mode, "after-gap") && !str_eq(mode, "always")) return false;
    int64_t gap = str_eq(mode, "always") ? 1 : t->live ? settings_int("ttsr.repeatGap", 10) : 10;
    return t->message_count - r->last_injected_at >= gap;
}

/* markInjectedByNames: the record is the delivery turn, never earlier than the current one */
static void mark_injected(ttsr_t *t, trule_t *r, int delivery_turn) {
    int at = MAX(delivery_turn, t->message_count);
    r->last_injected_at = r->injected ? MAX(r->last_injected_at, at) : at;
    r->injected = true;
    r->reserved = false;
}

/* TtsrManager.interrupts: the rule's own `interruptMode` wins over ttsr.interruptMode */
static bool interrupts(const ttsr_t *t, const trule_t *r, ttsr_source_t source) {
    const char *mode = r->rule.interrupt_mode ? r->rule.interrupt_mode : t->live ? settings_str("ttsr.interruptMode", "always") : "always";
    if (!strcmp(mode, "always")) return true;
    if (!strcmp(mode, "prose-only")) return source != TTSR_TOOL;
    return !strcmp(mode, "tool-only") && source == TTSR_TOOL;
}

/* ---------- registration ---------- */

static char *lower(const char *s, size_t n) {
    char *r = xstrndup(s, n);
    for (char *p = r; *p; p++) *p = (char)tolower((unsigned char)*p);
    return r;
}

/* parseToolScopeToken: `tool[:name][(glob)]` or `name[(glob)]`; false when the token is not one */
static bool tool_scope_parse(const char *tok, tool_scope_t *out) {
    memset(out, 0, sizeof *out);
    const char *p = tok;
    while (isalnum((unsigned char)*p) || *p == '_' || *p == '-') p++;
    const char *name = tok;
    size_t n = (size_t)(p - tok);
    if (!n) return false;
    if (n == 4 && !strncasecmp(tok, "tool", 4)) {
        name = NULL;
        if (*p == ':') {
            name = ++p;
            while (isalnum((unsigned char)*p) || *p == '_' || *p == '-') p++;
            n = (size_t)(p - name);
            if (!n) return false;
        }
    }
    if (*p == '(') {
        const char *close = strchr(p + 1, ')');
        if (!close || close == p + 1 || close[1]) return false;
        char *raw = xstrndup(p + 1, (size_t)(close - p - 1));
        out->glob = str_trim(raw);
        free(raw);
        if (!*out->glob) {
            free(out->glob);
            out->glob = NULL;
        }
    } else if (*p) {
        return false;
    }
    if (name) out->tool = lower(name, n);
    return true;
}

static void build_scope(trule_t *r) {
    const strvec_t *scope = &r->rule.scope;
    if (!scope->n) {
        r->text = r->any_tool = true;
        return;
    }
    for (size_t i = 0; i < scope->n; i++) {
        const char *tok = scope->v[i];
        tool_scope_t ts;
        if (!strcasecmp(tok, "text")) r->text = true;
        else if (!strcasecmp(tok, "thinking")) r->thinking = true;
        else if (!strcasecmp(tok, "tool") || !strcasecmp(tok, "toolcall")) r->any_tool = true;
        else if (!tool_scope_parse(tok, &ts)) LOGW("ttsr rule %s: invalid scope token %s, skipping it", r->rule.name, tok);
        else if (!ts.tool && !ts.glob) r->any_tool = true;
        else vec_push(&r->tools, ts);
    }
}

static void trule_free(trule_t *r) {
    if (!r) return;
    for (size_t i = 0; i < r->conds.n; i++) ttsr_cond_free(r->conds.v[i]);
    for (size_t i = 0; i < r->asts.n; i++) astpat_free(r->asts.v[i]);
    for (size_t i = 0; i < r->tools.n; i++) free(r->tools.v[i].tool), free(r->tools.v[i].glob);
    vec_free(&r->conds);
    vec_free(&r->asts);
    vec_free(&r->tools);
    free(r->excerpt);
    rule_clear(&r->rule);
    free(r);
}

/* the compiled rule, or NULL with *err (owned): no usable trigger, a structural pattern omc cannot read, or a scope that
 * admits nothing. A regex that does not compile is only skipped while another trigger remains. */
static trule_t *trule_new(const rule_t *rule, char **err) {
    trule_t *r = xcalloc(1, sizeof *r);
    rule_copy(&r->rule, rule);
    char *why = NULL, *e = NULL;
    for (size_t i = 0; i < rule->condition.n; i++) {
        ttsr_cond_t *c = ttsr_cond_new(rule->condition.v[i], &e);
        if (c) {
            vec_push(&r->conds, c);
            continue;
        }
        LOGW("ttsr rule %s: invalid condition %s: %s", rule->name, rule->condition.v[i], e ? e : "?");
        if (!why) why = xasprintf("condition %s is not a valid regex: %s", rule->condition.v[i], e ? e : "?");
        free(e);
        e = NULL;
    }
    bool bad = false;
    for (size_t i = 0; i < rule->ast_condition.n && !bad; i++) {
        astpat_t *p = astpat_compile(rule->ast_condition.v[i], &e);
        if (p) {
            vec_push(&r->asts, p);
            continue;
        }
        bad = true;
        free(why);
        why = xasprintf("astCondition %s cannot be matched: %s", rule->ast_condition.v[i], e);
        free(e);
    }
    build_scope(r);
    if (!bad && !r->conds.n && !r->asts.n && !rule->question) {
        bad = true;
        if (!why) why = xstrdup("it has no condition, astCondition or question");
    } else if (!bad && !r->text && !r->thinking && !r->any_tool && !r->tools.n) {
        bad = true;
        free(why);
        why = xstrdup("its scope excludes every stream");
    }
    if (!bad) {
        free(why);
        return r;
    }
    trule_free(r);
    *err = why;
    return NULL;
}

static trule_t *find_rule(const ttsr_t *t, const char *name) {
    for (size_t i = 0; name && i < t->rules.n; i++)
        if (!strcmp(t->rules.v[i]->rule.name, name)) return t->rules.v[i];
    return NULL;
}

static void drop_pending(ttsr_t *t) {
    for (size_t i = 0; i < t->pending.n; i++) {
        free(t->pending.v[i]->excerpt);
        t->pending.v[i]->excerpt = NULL;
    }
    t->pending.n = 0;
}

static void drop_buckets(ttsr_t *t) {
    json_free(t->tool_reminders);
    t->tool_reminders = json_obj();
}

static void drop_streams(ttsr_t *t) {
    for (size_t i = 0; i < t->streams.n; i++) sb_free(&t->streams.v[i].buf);
    t->streams.n = 0;
}

bool ttsr_add_rule(ttsr_t *t, const rule_t *rule, char **err) {
    char *why = NULL;
    trule_t *r = trule_new(rule, &why);
    if (!r) {
        if (err) *err = why;
        else free(why);
        return false;
    }
    if (err) *err = NULL;
    pthread_mutex_lock(&t->mu);
    trule_t *old = find_rule(t, rule->name);
    if (old) {
        drop_pending(t); /* it may hold the replaced rule */
        for (size_t i = 0; i < t->rules.n; i++)
            if (t->rules.v[i] == old) t->rules.v[i] = r;
        r->injected = old->injected;
        r->last_injected_at = old->last_injected_at;
        r->reserved = old->reserved;
        trule_free(old);
    } else {
        vec_push(&t->rules, r);
    }
    pthread_mutex_unlock(&t->mu);
    return true;
}

void ttsr_set_rules(ttsr_t *t, discovery_t *disc) {
    trules_t next = {0};
    for (size_t i = 0; disc && i < disc->rules.n; i++) {
        rule_t *rule = &disc->rules.v[i];
        rule->ttsr_rejected = false;
        if (!rule_has_trigger(rule) || rule_disabled(rule)) continue;
        char *why = NULL;
        trule_t *r = trule_new(rule, &why);
        if (r) {
            vec_push(&next, r);
            continue;
        }
        rule->ttsr_rejected = true;
        LOGW("ttsr rule %s (%s) is not used: %s", rule->name, rule->path, why);
        free(why);
    }
    pthread_mutex_lock(&t->mu);
    for (size_t i = 0; i < next.n; i++) {
        const trule_t *old = find_rule(t, next.v[i]->rule.name);
        if (!old) continue;
        next.v[i]->injected = old->injected;
        next.v[i]->last_injected_at = old->last_injected_at;
        next.v[i]->reserved = old->reserved;
    }
    drop_pending(t);
    drop_streams(t);
    trules_t old = t->rules;
    t->rules = next;
    pthread_mutex_unlock(&t->mu);
    for (size_t i = 0; i < old.n; i++) trule_free(old.v[i]);
    vec_free(&old);
}

ttsr_t *ttsr_new(discovery_t *disc) {
    ttsr_t *t = xcalloc(1, sizeof(*t));
    pthread_mutex_init(&t->mu, NULL);
    t->tool_reminders = json_obj();
    t->announced = json_obj();
    t->live = disc != NULL;
    if (disc) ttsr_set_rules(t, disc);
    return t;
}

void ttsr_free(ttsr_t *t) {
    if (!t) return;
    for (size_t i = 0; i < t->rules.n; i++) trule_free(t->rules.v[i]);
    vec_free(&t->rules);
    drop_streams(t);
    vec_free(&t->streams);
    vec_free(&t->pending);
    json_free(t->tool_reminders);
    json_free(t->announced);
    pthread_mutex_destroy(&t->mu);
    free(t);
}

size_t ttsr_rule_count(const ttsr_t *t) { return t ? t->rules.n : 0; }
const rule_t *ttsr_rule(const ttsr_t *t, size_t i) { return &t->rules.v[i]->rule; }

/* ---------- repeat history ---------- */

void ttsr_reset(ttsr_t *t) {
    if (!t) return;
    pthread_mutex_lock(&t->mu);
    drop_streams(t);
    pthread_mutex_unlock(&t->mu);
}

void ttsr_reset_session(ttsr_t *t) {
    if (!t) return;
    pthread_mutex_lock(&t->mu);
    for (size_t i = 0; i < t->rules.n; i++) {
        t->rules.v[i]->injected = t->rules.v[i]->reserved = false;
        t->rules.v[i]->last_injected_at = 0;
    }
    t->message_count = 0;
    drop_streams(t);
    drop_pending(t);
    drop_buckets(t);
    pthread_mutex_unlock(&t->mu);
}

void ttsr_restore(ttsr_t *t, const json_t *names) {
    const json_t *x;
    pthread_mutex_lock(&t->mu);
    json_arr_foreach(names, i, x) {
        trule_t *r = find_rule(t, json_sv(x));
        if (r) r->injected = true, r->last_injected_at = 0;
    }
    pthread_mutex_unlock(&t->mu);
}

void ttsr_mark(ttsr_t *t, const json_t *names) {
    const json_t *x;
    pthread_mutex_lock(&t->mu);
    json_arr_foreach(names, i, x) {
        trule_t *r = find_rule(t, json_sv(x));
        if (r) mark_injected(t, r, t->message_count);
    }
    pthread_mutex_unlock(&t->mu);
}

void ttsr_release(ttsr_t *t) {
    pthread_mutex_lock(&t->mu);
    for (size_t i = 0; i < t->rules.n; i++) t->rules.v[i]->reserved = false;
    pthread_mutex_unlock(&t->mu);
}

void ttsr_turn_end(ttsr_t *t) {
    if (!t) return;
    pthread_mutex_lock(&t->mu);
    t->message_count++;
    json_free(t->announced);
    t->announced = json_obj();
    /* the turn's calls have all run or been skipped: an undelivered bucket must not keep claiming its rules (omp
     * a13df85ff0, f439429b8c) */
    drop_buckets(t);
    pthread_mutex_unlock(&t->mu);
}

void ttsr_message_failed(ttsr_t *t) {
    if (!t) return;
    pthread_mutex_lock(&t->mu);
    drop_buckets(t);
    drop_pending(t);
    pthread_mutex_unlock(&t->mu);
}

/* ---------- outputs (TtsrToolInspector) ---------- */

static void output_clear(ttsr_output_t *o) {
    free(o->tool_name);
    free(o->content);
    free(o->subject);
    strvec_free(&o->paths);
}

void ttsr_outputs_free(ttsr_outputs_t *v) {
    for (size_t i = 0; i < v->n; i++) output_clear(&v->v[i]);
    vec_free(v);
}

static void path_push(strvec_t *out, char *p) {
#ifdef _WIN32
    for (char *c = p; *c; c++)
        if (*c == '\\') *c = '/';
#endif
    if (strvec_contains(out, p)) free(p);
    else strvec_push_own(out, p);
}

/* #normalizePathCandidates: the path as written, without `./`, absolute, and relative to the working directory */
static void path_candidates(const ttsr_env_t *env, const char *raw, strvec_t *out) {
    char *t = str_trim(raw);
    if (*t) {
        path_push(out, xstrdup(t));
        if (str_starts(t, "./")) path_push(out, xstrdup(t + 2));
        char *cwd = env && env->cwd ? xstrdup(env->cwd) : get_cwd(), *abs = path_abs(t, cwd);
        char *rel = path_relative(cwd, abs);
        path_push(out, abs);
        if (rel && *rel && strcmp(rel, ".") != 0 && strcmp(rel, "..") != 0 && !str_starts(rel, "../") && !path_is_absolute(rel)) path_push(out, rel);
        else free(rel);
        free(cwd);
    }
    free(t);
}

static bool key_ends(const char *key, const char *suffix) {
    size_t n = strlen(key), m = strlen(suffix);
    return n >= m && !strcasecmp(key + n - m, suffix);
}

/* #filePathsFromArgs: the `path`, `…path`, `paths` and `…paths` arguments */
static void args_paths(const ttsr_env_t *env, const json_t *args, strvec_t *out) {
    const char *k;
    const json_t *v, *x;
    if (!json_is_obj(args)) return;
    json_obj_foreach(args, i, k, v) {
        if (json_is_str(v) && key_ends(k, "path")) path_candidates(env, json_sv(v), out);
        else if (json_is_arr(v) && key_ends(k, "paths")) json_arr_foreach(v, j, x) if (json_is_str(x)) path_candidates(env, json_sv(x), out);
    }
}

static bool is_edit(const char *tool) { return str_eq(tool, "edit") || str_eq(tool, "apply_patch"); }

/* #toolCallOutputs; *source: the content is source text, which structural patterns can read */
static void call_outputs(const ttsr_env_t *env, const char *tool, const json_t *args, ttsr_outputs_t *out, bool *source) {
    const char *mode = str_eq(tool, "apply_patch") ? tool : env && env->edit_mode ? env->edit_mode : "sloppy";
    *source = false;
    ttsr_output_t o = {.source = TTSR_TOOL};
    if (is_edit(tool)) {
        edit_entries_t files = {0};
        edit_written_text(mode, args, &files);
        for (size_t i = 0; i < files.n; i++) {
            o = (ttsr_output_t){.source = TTSR_TOOL, .tool_name = xstrdup(tool), .content = files.v[i].text};
            files.v[i].text = NULL;
            path_candidates(env, files.v[i].path, &o.paths);
            o.subject = xasprintf("`%s` call on `%s`", tool, files.v[i].path);
            vec_push(out, o);
        }
        *source = files.n > 0;
        edit_entries_free(&files);
        if (*source) return;
        strvec_t named = {0};
        edit_input_paths(mode, args, &named);
        for (size_t i = 0; i < named.n; i++) path_candidates(env, named.v[i], &o.paths);
        strvec_free(&named);
    }
    if (!o.paths.n) args_paths(env, args, &o.paths);
    if (str_eq(tool, "write") && json_get_str(args, "content")) {
        o.content = xstrdup(json_get_str(args, "content"));
        *source = true;
    } else {
        o.content = json_is_str(args) ? xstrdup(json_sv(args)) : args ? json_dump(args, 0) : xstrdup("{}");
    }
    o.tool_name = xstrdup(tool ? tool : "");
    o.subject = o.paths.n ? xasprintf("`%s` call on `%s`", o.tool_name, o.paths.v[0]) : xasprintf("`%s` call", o.tool_name);
    vec_push(out, o);
}

static bool blank(const char *s) { return !s[strspn(s, " \t\r\n\f\v")]; }

void ttsr_env_outputs(const ttsr_env_t *env, const json_t *assistant, ttsr_outputs_t *out) {
    sb_t text = SB_INIT, thinking = SB_INIT;
    size_t ntext = 0, nthinking = 0;
    const json_t *b;
    json_arr_foreach(json_get_arr(assistant, "content"), i, b) {
        const char *type = json_get_str(b, "type");
        if (str_eq(type, "text")) sb_appendf(&text, "%s%s", ntext++ ? "\n\n" : "", json_get_str(b, "text") ? json_get_str(b, "text") : "");
        else if (str_eq(type, "thinking"))
            sb_appendf(&thinking, "%s%s", nthinking++ ? "\n\n" : "", json_get_str(b, "thinking") ? json_get_str(b, "thinking") : "");
        else if (str_eq(type, "toolCall")) {
            bool source;
            call_outputs(env, json_get_str(b, "name"), json_get(b, "arguments"), out, &source);
        }
    }
    sb_t *bufs[] = {&text, &thinking};
    for (int k = 0; k < 2; k++) {
        if (!blank(sb_cstr(bufs[k])))
            vec_push(out, ((ttsr_output_t){.source = k ? TTSR_THINKING : TTSR_TEXT, .content = xstrdup(sb_cstr(bufs[k])),
                                           .subject = xstrdup(k ? "reasoning" : "reply")}));
        sb_free(bufs[k]);
    }
}

/* ---------- matching ---------- */

/* matchesRulePathGlob: the whole path or its base name */
static bool path_glob_hit(const char *glob, const strvec_t *paths) {
    for (size_t i = 0; i < paths->n; i++) {
        const char *p = paths->v[i], *slash = strrchr(p, '/');
        if (glob_match(glob, p, GLOB_PATHNAME) || (slash && glob_match(glob, slash + 1, GLOB_PATHNAME))) return true;
    }
    return false;
}

static bool globs_admit(const rule_t *r, const strvec_t *paths) {
    bool any = false;
    for (size_t i = 0; i < r->globs.n; i++) {
        char *g = str_trim(r->globs.v[i]);
        bool hit = *g && path_glob_hit(g, paths);
        any |= *g != 0;
        free(g);
        if (hit) return true;
    }
    return !any;
}

/* an apply_patch-mode edit is announced as `apply_patch`: it is the edit tool to a scope */
static bool scope_names_tool(const tool_scope_t *s, const char *tool) {
    return !s->tool || !strcasecmp(s->tool, tool ? tool : "") || (is_edit(s->tool) && is_edit(tool));
}

/* #matchesScope and #matchesGlobalPaths */
static bool reaches(const trule_t *r, ttsr_source_t source, const char *tool, const strvec_t *paths) {
    bool in = source == TTSR_TEXT ? r->text : source == TTSR_THINKING ? r->thinking : r->any_tool;
    for (size_t i = 0; !in && source == TTSR_TOOL && i < r->tools.n; i++)
        in = scope_names_tool(&r->tools.v[i], tool) && (!r->tools.v[i].glob || path_glob_hit(r->tools.v[i].glob, paths));
    return in && globs_admit(&r->rule, paths);
}

bool ttsr_rule_covers_file(const rule_t *rule, const strvec_t *paths) {
    trule_t r = {.rule = *rule};
    build_scope(&r);
    bool hit = reaches(&r, TTSR_TOOL, "edit", paths) || reaches(&r, TTSR_TOOL, "write", paths);
    for (size_t i = 0; i < r.tools.n; i++) free(r.tools.v[i].tool), free(r.tools.v[i].glob);
    vec_free(&r.tools);
    return hit;
}

const char *ttsr_path_lang(const strvec_t *paths) {
    for (size_t i = 0; i < paths->n; i++) {
        const char *ext = path_ext(paths->v[i]);
        if (*ext == '.') ext++;
        if (*ext) return ext;
    }
    return "";
}

static bool conds_match(const trule_t *r, const char *text, size_t len, size_t from) {
    for (size_t i = 0; i < r->conds.n; i++)
        if (cond_test(r->conds.v[i], text, len, from)) return true;
    return false;
}

static bool asts_match(const trule_t *r, const char *text, const strvec_t *paths) {
    const char *lang = r->asts.n ? ttsr_path_lang(paths) : "";
    for (size_t i = 0; *lang && i < r->asts.n; i++)
        if (astpat_matches(r->asts.v[i], text, strlen(text), lang)) return true;
    return false;
}

static bool output_hits(const trule_t *r, const ttsr_output_t *o) {
    return reaches(r, o->source, o->tool_name, &o->paths) &&
           (conds_match(r, o->content, strlen(o->content), 0) || (o->source == TTSR_TOOL && asts_match(r, o->content, &o->paths)));
}

bool ttsr_rule_matches(ttsr_t *t, size_t i, const ttsr_output_t *o) { return !t->rules.v[i]->rule.question && output_hits(t->rules.v[i], o); }

bool ttsr_matches(ttsr_t *t, const ttsr_output_t *o) {
    for (size_t i = 0; i < t->rules.n; i++)
        if (can_trigger(t, t->rules.v[i]) && ttsr_rule_matches(t, i, o)) return true;
    return false;
}

bool ttsr_has_questions(ttsr_t *t) {
    bool any = false;
    pthread_mutex_lock(&t->mu);
    for (size_t i = 0; enabled(t) && i < t->rules.n; i++) any |= t->rules.v[i]->rule.question != NULL;
    pthread_mutex_unlock(&t->mu);
    return any;
}

json_t *ttsr_judged_candidates(ttsr_t *t, const ttsr_output_t *o) {
    json_t *found = NULL;
    pthread_mutex_lock(&t->mu);
    for (size_t i = 0; enabled(t) && i < t->rules.n; i++) {
        const trule_t *r = t->rules.v[i];
        if (!r->rule.question || !can_trigger(t, r)) continue;
        bool prefilter = r->conds.n || r->asts.n;
        if (prefilter ? !output_hits(r, o) : !reaches(r, o->source, o->tool_name, &o->paths)) continue;
        if (!found) found = json_obj();
        json_set_str(found, r->rule.name, r->rule.question);
    }
    pthread_mutex_unlock(&t->mu);
    return found;
}

bool ttsr_question_reaches(ttsr_t *t, const ttsr_output_t *o) {
    json_t *found = ttsr_judged_candidates(t, o);
    json_free(found);
    return found != NULL;
}

/* matchExcerpt: one bounded line around the first match, whitespace runs collapsed (owned); NULL for an empty match */
static char *excerpt(const trule_t *r, const char *text, size_t len) {
    enum { CONTEXT = 60, MATCH_MAX = 120 };
    for (size_t i = 0; i < r->conds.n; i++) {
        size_t s = 0, e = 0;
        const ttsr_cond_t *c = r->conds.v[i];
        if (c->rx) {
            if (!rx_find(c->rx, text, len, 0, &s, &e)) continue;
        } else {
            ptrdiff_t caps[2] = {-1, -1};
            if (!rxbt_search(c->bt, text, len, 0, caps, 2) || caps[0] < 0) continue;
            s = (size_t)caps[0], e = (size_t)caps[1];
        }
        if (e <= s) continue;
        size_t from = s, to = MIN(e, s + MATCH_MAX);
        from = from > CONTEXT ? from - CONTEXT : 0;
        to = MIN(len, to + CONTEXT);
        while (from > 0 && ((unsigned char)text[from] & 0xC0) == 0x80) from--;
        while (to < len && ((unsigned char)text[to] & 0xC0) == 0x80) to++;
        sb_t b = SB_INIT;
        if (from > 0) sb_append(&b, "\xe2\x80\xa6");
        bool space = false, any = false;
        for (size_t k = from; k < to; k++) {
            if (isspace((unsigned char)text[k])) {
                space = true;
                continue;
            }
            if (space && any) sb_putc(&b, ' ');
            space = false;
            any = true;
            sb_putc(&b, text[k]);
        }
        if (to < len) sb_append(&b, "\xe2\x80\xa6");
        return sb_detach(&b);
    }
    return NULL;
}

/* ---------- what a match does (TtsrCoordinator #handleMatches) ---------- */

static bool in_list(const trules_t *v, const trule_t *r) {
    for (size_t i = 0; i < v->n; i++)
        if (v->v[i] == r) return true;
    return false;
}

/* a tool call's bucket holds the rule (TtsrCoordinator #perToolInjections) */
static bool bucketed(const ttsr_t *t, const trule_t *r) {
    const char *k;
    json_t *list, *x;
    json_obj_foreach(t->tool_reminders, i, k, list) json_arr_foreach(list, j, x) if (str_eq(json_sv(x), r->rule.name)) return true;
    return false;
}

static void unbucket(ttsr_t *t, const trule_t *r) {
    const char *k;
    json_t *list;
    json_obj_foreach(t->tool_reminders, i, k, list) {
        for (size_t j = json_len(list); j-- > 0;)
            if (str_eq(json_sv(json_at(list, j)), r->rule.name)) json_free(json_arr_remove(list, j));
    }
}

static void set_strs(json_t *o, const char *key, const strvec_t *v) {
    if (!v->n) return;
    json_t *a = json_arr();
    for (size_t i = 0; i < v->n; i++) json_push_str(a, v->v[i]);
    json_set(o, key, a);
}

/* the Rule object ttsr_triggered carries */
static json_t *rule_json(const rule_t *r) {
    json_t *o = json_obj(), *src = json_obj();
    json_set_str(o, "name", r->name);
    json_set_str(o, "path", r->path);
    json_set_str(o, "content", r->content);
    set_strs(o, "globs", &r->globs);
    json_set_bool(o, "alwaysApply", r->always);
    if (r->description && *r->description) json_set_str(o, "description", r->description);
    set_strs(o, "condition", &r->condition);
    set_strs(o, "astCondition", &r->ast_condition);
    if (r->question) json_set_str(o, "question", r->question);
    set_strs(o, "scope", &r->scope);
    set_strs(o, "agents", &r->agents);
    if (r->interrupt_mode) json_set_str(o, "interruptMode", r->interrupt_mode);
    if (r->repeat_mode) json_set_str(o, "repeatMode", r->repeat_mode);
    json_set_str(src, "provider", r->provider ? r->provider : "native");
    json_set_str(src, "path", r->path);
    json_set_str(src, "level", r->user_level ? "user" : "project");
    json_set(o, "_source", src);
    return o;
}

/* #emitTriggerOnce: a stream announces a rule once, however often its text is checked */
static void announce(ttsr_t *t, const char *key, const trules_t *hits, json_t **triggered) {
    json_t *seen = json_get(t->announced, key);
    bool fresh = false;
    for (size_t i = 0; i < hits->n; i++) fresh |= !json_get(seen, hits->v[i]->rule.name);
    if (!fresh) return;
    if (!seen) json_set(t->announced, key, seen = json_obj());
    if (!*triggered) *triggered = json_arr();
    for (size_t i = 0; i < hits->n; i++) {
        bool listed = false;
        json_t *x;
        json_arr_foreach(*triggered, k, x) listed |= str_eq(json_get_str(x, "name"), hits->v[i]->rule.name);
        if (!listed) json_push(*triggered, rule_json(&hits->v[i]->rule));
        json_set_bool(seen, hits->v[i]->rule.name, true);
    }
}

/* #handleMatches: an interrupting match takes the output's other matches along. A quiet one on a tool call waits in that
 * call's bucket: one call per rule, and repeat memory is committed only when the reminder is delivered, so a turn that
 * ends aborted can deliver it on its retry (omp 33fa29a1cb, 7df0fe7a30). One on prose is reported after the message,
 * and takes the rule out of the buckets, which depend on the loop running the call (omp 21cc93ea30). */
static bool handle_matches(ttsr_t *t, const trules_t *hits, ttsr_source_t source, const char *tool_id, const char *text, size_t len,
                           json_t **triggered) {
    if (!hits->n) return false;
    bool interrupt = false;
    for (size_t i = 0; i < hits->n; i++) interrupt |= interrupts(t, hits->v[i], source);
    if (source == TTSR_TOOL && !interrupt) {
        for (size_t i = 0; tool_id && i < hits->n; i++) {
            if (bucketed(t, hits->v[i]) || in_list(&t->pending, hits->v[i])) continue;
            json_t *list = json_get_arr(t->tool_reminders, tool_id);
            if (!list) json_set(t->tool_reminders, tool_id, list = json_arr());
            json_push_str(list, hits->v[i]->rule.name);
        }
        if (tool_id) announce(t, tool_id, hits, triggered);
        return false;
    }
    for (size_t i = 0; i < hits->n; i++) {
        unbucket(t, hits->v[i]);
        if (in_list(&t->pending, hits->v[i])) continue;
        hits->v[i]->excerpt = excerpt(hits->v[i], text, len);
        vec_push(&t->pending, hits->v[i]);
    }
    if (interrupt) announce(t, tool_id ? tool_id : source == TTSR_TEXT ? "text" : "thinking", hits, triggered);
    return interrupt;
}

/* ---------- streams ---------- */

/* PARTIAL_TOOL_CHECK_INTERVAL_MS: a check re-derives the call's whole arguments, so not every delta gets one */
#define PARTIAL_TOOL_CHECK_INTERVAL_MS 250
/* a buffer or an unfinished line past this length is scanned again only once it grew by a quarter */
#define RESCAN_ALWAYS_BELOW 4096

typedef enum { CHECK_PARTIAL, CHECK_FINAL, CHECK_SETTLE } check_t;

/* the condition rules that match text[from..]: a partial check asks only rules that interrupt, and the others when one
 * does, because the interrupt discards the output; a settling check asks only the others */
static void match_conditions(ttsr_t *t, ttsr_source_t source, const char *tool, const strvec_t *paths, const char *text, size_t len,
                             size_t from, check_t check, trules_t *hits) {
    for (int quiet = 0; quiet < 2; quiet++) {
        if (quiet && check == CHECK_PARTIAL && !hits->n) break;
        for (size_t i = 0; i < t->rules.n; i++) {
            trule_t *r = t->rules.v[i];
            if (r->rule.question || !r->conds.n || !can_trigger(t, r) || in_list(hits, r)) continue;
            if (interrupts(t, r, source) ? quiet || check == CHECK_SETTLE : !quiet) continue;
            if (reaches(r, source, tool, paths) && conds_match(r, text, len, quiet ? 0 : from)) vec_push(hits, r);
        }
    }
}

static stream_t *stream_for(ttsr_t *t, ttsr_source_t source, int index) {
    for (size_t i = 0; i < t->streams.n; i++)
        if (t->streams.v[i].source == source && t->streams.v[i].index == index) return &t->streams.v[i];
    vec_push(&t->streams, ((stream_t){.index = index, .source = source}));
    return &t->streams.v[t->streams.n - 1];
}

static bool prose_check(ttsr_t *t, stream_t *s, check_t check, json_t **triggered) {
    const char *text = sb_cstr(&s->buf);
    size_t len = s->buf.len, from = 0;
    static const strvec_t none = {0};
    if (check == CHECK_PARTIAL) {
        /* the line the last scan ended in is read again: enough for a match within a line. The whole buffer is scanned
         * while it is short, then each time it grew by a quarter, for matches across lines. */
        if (len > RESCAN_ALWAYS_BELOW && len - s->full < s->full / 4) {
            from = s->line;
            if (len - from > RESCAN_ALWAYS_BELOW && len - s->scanned < (s->scanned - from) / 4) return false;
        } else {
            s->full = len;
        }
        s->scanned = len;
        for (s->line = len; s->line > 0 && text[s->line - 1] != '\n';) s->line--;
    }
    trules_t hits = {0};
    match_conditions(t, s->source, NULL, &none, text, len, from, check, &hits);
    bool interrupt = handle_matches(t, &hits, s->source, NULL, text, len, triggered);
    vec_free(&hits);
    return interrupt;
}

/* some condition rule can interrupt a call of `tool` (interruptsToolStream): only then its partial arguments matter */
static bool interrupts_tool(const ttsr_t *t, const char *tool) {
    for (size_t i = 0; i < t->rules.n; i++) {
        const trule_t *r = t->rules.v[i];
        if (r->rule.question || !r->conds.n || !can_trigger(t, r) || !interrupts(t, r, TTSR_TOOL)) continue;
        if (r->any_tool) return true;
        for (size_t k = 0; k < r->tools.n; k++)
            if (scope_names_tool(&r->tools.v[k], tool)) return true;
    }
    return false;
}

/* a call's conditions, per file it writes; `raw`: the argument text streamed so far, which a call that writes no source is
 * matched against */
static bool call_check(ttsr_t *t, const ttsr_env_t *env, const json_t *call, const json_t *args, const char *raw, check_t check,
                       json_t **triggered) {
    ttsr_outputs_t outs = {0};
    bool source, interrupt = false;
    call_outputs(env, json_get_str(call, "name"), args, &outs, &source);
    const char *id = json_get_str(call, "id");
    for (size_t i = 0; i < outs.n && !interrupt; i++) {
        const ttsr_output_t *o = &outs.v[i];
        const char *text = raw && !source ? raw : o->content;
        trules_t hits = {0};
        match_conditions(t, TTSR_TOOL, o->tool_name, &o->paths, text, strlen(text), 0, check, &hits);
        interrupt = handle_matches(t, &hits, TTSR_TOOL, id, text, strlen(text), triggered);
        vec_free(&hits);
    }
    ttsr_outputs_free(&outs);
    return interrupt;
}

bool ttsr_on_event(ttsr_t *t, const ttsr_env_t *env, const ai_event_t *ev, json_t **triggered) {
    if (!t || !t->rules.n || !enabled(t)) return false;
    bool tool = ev->type == AI_EV_TOOLCALL_DELTA || ev->type == AI_EV_TOOLCALL_END;
    bool end = ev->type == AI_EV_TOOLCALL_END || ev->type == AI_EV_TEXT_END || ev->type == AI_EV_THINKING_END;
    ttsr_source_t source = tool ? TTSR_TOOL : ev->type == AI_EV_THINKING_DELTA || ev->type == AI_EV_THINKING_END ? TTSR_THINKING : TTSR_TEXT;
    if (!end && ev->type != AI_EV_TEXT_DELTA && ev->type != AI_EV_THINKING_DELTA && !tool) return false;
    if (!end && !ev->delta) return false;
    bool interrupt = false;
    pthread_mutex_lock(&t->mu);
    const json_t *call = tool ? json_at(json_get(ev->partial, "content"), (size_t)ev->content_index) : NULL;
    if (tool && end && ev->block) call = ev->block;
    /* a call no interrupting rule is scoped to is read once, at its end */
    if (tool && !end && !interrupts_tool(t, json_get_str(call, "name"))) {
        pthread_mutex_unlock(&t->mu);
        return false;
    }
    stream_t *s = stream_for(t, source, tool ? ev->content_index : -1);
    if (!end) sb_appendn(&s->buf, ev->delta, ev->delta_len);
    if (!tool) {
        if (!end || s->buf.len) interrupt = prose_check(t, s, end ? CHECK_FINAL : CHECK_PARTIAL, triggered);
    } else if (end) {
        s->ended = true;
        interrupt = call_check(t, env, call, json_get(call, "arguments"), NULL, CHECK_FINAL, triggered);
    } else {
        /* #paceToolDelta: the first delta is checked at once; later ones wait for a completed line (raw or JSON-escaped
         * newline) and the interval */
        int64_t now = mono_ms();
        s->line_done |= memchr(ev->delta, '\n', ev->delta_len) || memmem(ev->delta, ev->delta_len, "\\n", 2);
        if (!s->checked || (s->line_done && now - s->checked_at >= PARTIAL_TOOL_CHECK_INTERVAL_MS)) {
            s->checked = true;
            s->line_done = false;
            s->checked_at = now;
            json_t *args = json_parse_partial(s->buf.s, s->buf.len);
            interrupt = call_check(t, env, call, args, sb_cstr(&s->buf), CHECK_PARTIAL, triggered);
            json_free(args);
        }
    }
    pthread_mutex_unlock(&t->mu);
    return interrupt;
}

/* checkAstSnapshot over the source a call writes */
static bool call_ast_check(ttsr_t *t, const ttsr_env_t *env, const json_t *call, json_t **triggered) {
    bool any = false, source, interrupt = false;
    for (size_t i = 0; i < t->rules.n; i++) any |= t->rules.v[i]->asts.n && !t->rules.v[i]->rule.question && can_trigger(t, t->rules.v[i]);
    if (!any) return false;
    ttsr_outputs_t outs = {0};
    call_outputs(env, json_get_str(call, "name"), json_get(call, "arguments"), &outs, &source);
    for (size_t i = 0; source && i < outs.n && !interrupt; i++) {
        const ttsr_output_t *o = &outs.v[i];
        trules_t hits = {0};
        for (size_t k = 0; k < t->rules.n; k++) {
            trule_t *r = t->rules.v[k];
            if (!r->asts.n || r->rule.question || !can_trigger(t, r)) continue;
            if (reaches(r, TTSR_TOOL, o->tool_name, &o->paths) && asts_match(r, o->content, &o->paths)) vec_push(&hits, r);
        }
        interrupt = handle_matches(t, &hits, TTSR_TOOL, json_get_str(call, "id"), o->content, strlen(o->content), triggered);
        vec_free(&hits);
    }
    ttsr_outputs_free(&outs);
    return interrupt;
}

bool ttsr_check_message(ttsr_t *t, const ttsr_env_t *env, const json_t *assistant, json_t **triggered) {
    if (!t || !t->rules.n || !enabled(t)) return false;
    bool interrupt = false;
    const json_t *b;
    bool cut = str_eq(json_get_str(assistant, "stopReason"), "length"); /* its calls never run */
    pthread_mutex_lock(&t->mu);
    for (size_t i = 0; i < t->streams.n; i++)
        if (t->streams.v[i].source != TTSR_TOOL) prose_check(t, &t->streams.v[i], CHECK_SETTLE, triggered);
    json_arr_foreach(json_get_arr(assistant, "content"), i, b) {
        if (interrupt || !str_eq(json_get_str(b, "type"), "toolCall")) continue;
        if (!stream_for(t, TTSR_TOOL, (int)i)->ended) call_check(t, env, b, json_get(b, "arguments"), NULL, CHECK_SETTLE, triggered);
        if (!cut) interrupt = call_ast_check(t, env, b, triggered);
    }
    pthread_mutex_unlock(&t->mu);
    return interrupt;
}

/* ---------- the texts ---------- */

/* prompt_render of `tpl` for each rule, a blank line apart, appended to `b` */
static void render_rule(sb_t *b, const char *tpl, const ttsr_env_t *env, const trule_t *r, const char *subject) {
    json_t *ctx = json_obj();
    json_set_str(ctx, "name", r->rule.name);
    char *path = path_is_absolute(r->rule.path) ? path_display(r->rule.path, env && env->cwd ? env->cwd : ".") : xstrdup(r->rule.path);
    json_set_str(ctx, "path", path);
    free(path);
    json_set_str(ctx, "content", r->rule.content);
    json_set_bool(ctx, "builtin", r->rule.builtin);
    if (subject) json_set_str(ctx, "subject", subject);
    if (r->excerpt) {
        char *q = json_quote(r->excerpt), *safe = job_escape_harness_tags(q);
        json_set_str(ctx, "matched", safe);
        free(safe);
        free(q);
    }
    char *txt = prompt_render(tpl, ctx);
    if (b->len) sb_append(b, "\n\n");
    sb_append(b, txt);
    free(txt);
    json_free(ctx);
}

#define TPL(name) "coding-agent/prompts/system/" name ".md"

/* #getInjectionContent */
static char *take_pending(ttsr_t *t, const char *tpl, const ttsr_env_t *env, json_t **details) {
    if (!t->pending.n) return NULL;
    sb_t b = SB_INIT;
    json_t *names = json_arr(), *matched = json_obj();
    for (size_t i = 0; i < t->pending.n; i++) {
        const trule_t *r = t->pending.v[i];
        render_rule(&b, tpl, env, r, NULL);
        json_push_str(names, r->rule.name);
        if (r->excerpt) json_set_str(matched, r->rule.name, r->excerpt);
    }
    *details = json_obj();
    json_set(*details, "rules", names);
    json_set(*details, "matched", matched);
    return sb_detach(&b);
}

char *ttsr_take_interrupt(ttsr_t *t, const ttsr_env_t *env, json_t **details) {
    pthread_mutex_lock(&t->mu);
    char *out = take_pending(t, TPL("ttsr-interrupt"), env, details);
    /* the aborted turn has not ended: its reminder lands in the retry, one turn later */
    for (size_t i = 0; i < t->pending.n; i++) mark_injected(t, t->pending.v[i], t->message_count + 1);
    drop_pending(t);
    drop_buckets(t);
    drop_streams(t);
    pthread_mutex_unlock(&t->mu);
    return out;
}

char *ttsr_take_deferred(ttsr_t *t, const ttsr_env_t *env, json_t **details) {
    if (!t) return NULL;
    pthread_mutex_lock(&t->mu);
    /* the rules matched output they did not interrupt: the notice must claim neither an interruption nor a completed
     * output (omp 3e3ca57a34) */
    char *out = take_pending(t, TPL("ttsr-prose-notice"), env, details);
    for (size_t i = 0; i < t->pending.n; i++) t->pending.v[i]->reserved = true;
    drop_pending(t);
    pthread_mutex_unlock(&t->mu);
    return out;
}

/* #formatAbortReason */
static char *abort_reason(const trules_t *rules) {
    sb_t b = SB_INIT;
    sb_append(&b, rules->n == 1 ? "TTSR matched rule: " : "TTSR matched rules: ");
    for (size_t i = 0; i < rules->n; i++) sb_appendf(&b, "%s%s", i ? ", " : "", rules->v[i]->rule.name);
    return sb_detach(&b);
}

char *ttsr_abort_reason(ttsr_t *t) {
    pthread_mutex_lock(&t->mu);
    char *r = abort_reason(&t->pending);
    pthread_mutex_unlock(&t->mu);
    return r;
}

static json_t *names_of(const trules_t *rules) {
    json_t *names = json_arr();
    for (size_t i = 0; i < rules->n; i++) json_push_str(names, rules->v[i]->rule.name);
    return names;
}

char *ttsr_take_tool_reminder(ttsr_t *t, const ttsr_env_t *env, const char *id, json_t **names) {
    if (!t || !id) return NULL;
    pthread_mutex_lock(&t->mu);
    json_t *list = json_take(t->tool_reminders, id), *x;
    sb_t b = SB_INIT;
    trules_t rs = {0};
    json_arr_foreach(list, i, x) {
        trule_t *r = find_rule(t, json_sv(x));
        if (!r) continue;
        render_rule(&b, TPL("ttsr-tool-reminder"), env, r, NULL);
        mark_injected(t, r, t->message_count); /* a tool reminder lands in the triggering turn */
        vec_push(&rs, r);
    }
    json_free(list);
    if (rs.n) *names = names_of(&rs);
    vec_free(&rs);
    pthread_mutex_unlock(&t->mu);
    if (b.len) return sb_detach(&b);
    sb_free(&b);
    return NULL;
}

bool ttsr_check_call(ttsr_t *t, const ttsr_env_t *env, const json_t *call, char **reason, json_t **triggered, json_t **injected) {
    if (!t || !t->rules.n || !enabled(t)) return false;
    pthread_mutex_lock(&t->mu);
    /* the call runs while a response may be pending of its own: only what this call adds is taken */
    trules_t before = t->pending;
    t->pending = (trules_t){0};
    bool refuse = call_check(t, env, call, json_get(call, "arguments"), NULL, CHECK_FINAL, triggered);
    refuse |= call_ast_check(t, env, call, triggered);
    if (refuse) {
        sb_t b = SB_INIT;
        for (size_t i = 0; i < t->pending.n; i++) {
            render_rule(&b, TPL("ttsr-interrupt"), env, t->pending.v[i], NULL);
            mark_injected(t, t->pending.v[i], t->message_count);
        }
        char *why = abort_reason(&t->pending);
        *reason = xasprintf("%s\n%s", why, sb_cstr(&b));
        *injected = names_of(&t->pending);
        free(why);
        sb_free(&b);
    }
    drop_pending(t);
    vec_free(&t->pending);
    t->pending = before;
    pthread_mutex_unlock(&t->mu);
    return refuse;
}

char *ttsr_claim_warning(ttsr_t *t, const ttsr_env_t *env, const json_t *flagged, const char *subject, json_t **names, json_t **triggered) {
    const json_t *x;
    trules_t rs = {0};
    sb_t b = SB_INIT;
    pthread_mutex_lock(&t->mu);
    json_arr_foreach(flagged, i, x) {
        trule_t *r = find_rule(t, json_sv(x));
        if (!r || !can_trigger(t, r)) continue;
        render_rule(&b, TPL("ttsr-warning"), env, r, subject);
        mark_injected(t, r, t->message_count);
        vec_push(&rs, r);
    }
    if (rs.n) {
        *names = names_of(&rs);
        *triggered = json_arr();
        for (size_t i = 0; i < rs.n; i++) json_push(*triggered, rule_json(&rs.v[i]->rule));
    }
    vec_free(&rs);
    pthread_mutex_unlock(&t->mu);
    if (b.len) return sb_detach(&b);
    sb_free(&b);
    return NULL;
}
