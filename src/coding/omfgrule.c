/* omfgrule.c - see omfgrule.h */
#include "coding/omfgrule.h"

#include "core/fs.h"
#include "tools/fuzzy.h"
#include "tui/term/painters.h"

#include <ctype.h>
#include <pthread.h>
#include <strings.h>

/* most recent in-scope outputs a `question` rule is judged against */
#define MAX_JUDGED 8
#define EXCERPT 260
#define ELLIPSIS "\xe2\x80\xa6"

void omfg_rule_free(omfg_rule_t *r) {
    rule_clear(&r->rule);
    free(r->file);
    *r = (omfg_rule_t){0};
}

/* ---------- small helpers ---------- */

static char *quoted(const char *s) { /* JSON.stringify */
    json_t *j = json_str(s);
    char *r = json_dump_js(j);
    json_free(j);
    return r;
}

static char *quoted_list(const strvec_t *v) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < v->n; i++) {
        char *q = quoted(v->v[i]);
        sb_appendf(&b, "%s%s", i ? ", " : "", q);
        free(q);
    }
    return sb_detach(&b);
}

static char *rule_list(const strvec_t *v) { return v->n ? quoted_list(v) : xstrdup("<default>"); }

static void push_unique(strvec_t *v, char *s) {
    if (*s && !strvec_contains(v, s)) strvec_push_own(v, s);
    else free(s);
}

/* ---------- the reply ---------- */

static char *balanced_object(const char *text) {
    const char *start = strchr(text, '{');
    int depth = 0;
    bool quote = false;
    for (const char *p = start; p && *p; p++) {
        if (quote) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') quote = false;
        } else if (*p == '"') quote = true;
        else if (*p == '{') depth++;
        else if (*p == '}' && --depth == 0) return xstrndup(start, (size_t)(p + 1 - start));
    }
    return NULL;
}

char *omfg_rule_json(const char *reply) {
    const char *open = strstr(reply, "```"), *close;
    char *json = NULL;
    if (open) {
        open += 3;
        if (!strncasecmp(open, "json", 4)) open += 4;
        if ((close = strstr(open, "```"))) {
            char *fenced = xstrndup(open, (size_t)(close - open));
            json = balanced_object(fenced);
            free(fenced);
        }
    }
    return json ? json : balanced_object(reply);
}

char *omfg_rule_name(const char *raw) {
    char *t = str_trim(raw);
    sb_t b = SB_INIT;
    for (const char *p = t; *p; p++) {
        if (strchr("\"'`", *p)) continue;
        char c = *p >= 'A' && *p <= 'Z' ? (char)(*p + 32) : *p;
        bool keep = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        if (keep) sb_putc(&b, c);
        else if (!b.len || b.s[b.len - 1] != '-') sb_putc(&b, '-');
    }
    while (b.len && strchr("-_", b.s[b.len - 1])) sb_truncate(&b, b.len - 1);
    char *r = xstrdup(sb_cstr(&b) + strspn(sb_cstr(&b), "-_"));
    sb_free(&b);
    free(t);
    return r;
}

/* the fields of the reply's object; what is missing is NULL or empty */
typedef struct {
    char *name, *description, *question, *body;
    strvec_t condition, ast_condition, scope;
} fields_t;

static void fields_free(fields_t *f) {
    free(f->name), free(f->description), free(f->question), free(f->body);
    strvec_free(&f->condition), strvec_free(&f->ast_condition), strvec_free(&f->scope);
}

static char *string_field(const json_t *o, const char *key) {
    const char *v = json_get_str(o, key);
    char *t = v ? str_trim(v) : NULL;
    if (t && *t) return t;
    free(t);
    return NULL;
}

/* a string or a list of them, trimmed, without blanks and repeats */
static void list_field(const json_t *o, const char *key, strvec_t *out) {
    const json_t *v = json_get(o, key), *x;
    if (json_is_str(v)) push_unique(out, str_trim(json_sv(v)));
    else if (json_is_arr(v)) json_arr_foreach(v, i, x) if (json_is_str(x)) push_unique(out, str_trim(json_sv(x)));
}

static char *read_fields(const char *json, fields_t *f) {
    char *perr = NULL, *err = NULL;
    json_t *o = json_parse(json, strlen(json), &perr);
    if (!o) err = xasprintf("Generated rule JSON is invalid: JSON Parse error: %s", perr ? perr : "Unexpected EOF");
    free(perr);
    if (err) return err;
    if (!(f->name = string_field(o, "name"))) {
        err = xstrdup("Generated rule JSON must include a non-empty name");
        goto out;
    }
    if (!(f->description = string_field(o, "description"))) f->description = string_field(o, "desc");
    if (!f->description) {
        err = xstrdup("Generated rule JSON must include a non-empty description");
        goto out;
    }
    list_field(o, "condition", &f->condition);
    if (!f->condition.n) list_field(o, "cond", &f->condition);
    list_field(o, "astCondition", &f->ast_condition);
    f->question = string_field(o, "question");
    list_field(o, "scope", &f->scope);
    f->body = string_field(o, "body");
    if (!f->condition.n && !f->ast_condition.n && !f->question)
        err = xstrdup("Generated rule JSON must include a `condition`, `astCondition`, or `question`");
    else if (!f->scope.n) err = xstrdup("Generated rule JSON must include at least one scope");
    else if (!f->body) err = xstrdup("Generated rule JSON must include a non-empty body");
out:
    json_free(o);
    return err;
}

/* ---------- the rule file ---------- */

static void front_list(sb_t *b, const char *key, const strvec_t *v) {
    if (!v->n) return;
    char *q = quoted_list(v);
    sb_appendf(b, v->n == 1 ? "%s: %s\n" : "%s: [%s]\n", key, q);
    free(q);
}

static void front_string(sb_t *b, const char *key, const char *v) {
    if (!v) return;
    char *q = quoted(v);
    sb_appendf(b, "%s: %s\n", key, q);
    free(q);
}

/* assembleRuleMarkdown */
static char *rule_file(const char *name, const char *description, const strvec_t *condition, const strvec_t *ast_condition,
                       const char *question, const strvec_t *scope, const char *body) {
    sb_t b = SB_INIT;
    sb_appendf(&b, "---\nname: %s\n", name);
    front_string(&b, "description", description);
    front_list(&b, "condition", condition);
    front_list(&b, "astCondition", ast_condition);
    front_string(&b, "question", question);
    front_list(&b, "scope", scope);
    sb_append(&b, "---\n\n");
    char *t = str_trim(body);
    for (const char *p = t; *p; p++) {
        if (*p == '\r') {
            sb_putc(&b, '\n');
            if (p[1] == '\n') p++;
        } else sb_putc(&b, *p);
    }
    free(t);
    return sb_detach(&b);
}

static bool compiles(const char *condition, char **err) {
    ttsr_cond_t *c = ttsr_cond_new(condition, err);
    ttsr_cond_free(c);
    return c != NULL;
}

/* unescapeRegexConditionOnce */
static char *unescaped(const char *condition) { return str_replace(condition, "\\\\", "\\"); }

bool omfg_rule_parse(const char *reply, omfg_rule_t *out, char **err) {
    *out = (omfg_rule_t){0};
    *err = NULL;
    char *json = omfg_rule_json(reply), *name = NULL;
    if (!json) {
        *err = xstrdup("Missing generated rule JSON object");
        return false;
    }
    fields_t f = {0};
    strvec_t condition = {0};
    if ((*err = read_fields(json, &f))) goto out;
    name = omfg_rule_name(f.name);
    if (!*name) {
        *err = xstrdup("Rule name must contain at least one letter or digit");
        goto out;
    }
    /* a regex as it is, or unescaped once when only that compiles */
    for (size_t i = 0; i < f.condition.n; i++) {
        char *why = NULL, *c = xstrdup(f.condition.v[i]);
        if (!compiles(c, &why)) {
            char *once = unescaped(c), *again = NULL;
            bool good = compiles(once, &again);
            free(again);
            if (!good) {
                char *q = quoted(c);
                *err = xasprintf("Invalid condition regex %s: %s", q, why);
                free(q), free(once), free(c), free(why);
                goto out;
            }
            free(c);
            c = once;
        }
        free(why);
        push_unique(&condition, c);
    }
    out->file = rule_file(name, f.description, &condition, &f.ast_condition, f.question, &f.scope, f.body);
    char *path = xasprintf("%s.md", name);
    rule_from_markdown(name, out->file, path, &out->rule);
    free(path);
    ttsr_t *t = ttsr_new(NULL);
    char *why = NULL;
    if (!ttsr_add_rule(t, &out->rule, &why)) *err = xstrdup("Rule has no valid trigger or reachable scope");
    free(why);
    ttsr_free(t);
out:
    if (*err) omfg_rule_free(out);
    fields_free(&f);
    strvec_free(&condition);
    free(name);
    free(json);
    return !*err;
}

/* ---------- feedback ---------- */

static void trigger(sb_t *b, const char *what, char *value) {
    sb_appendf(b, "%s%s %s", b->len ? " / " : "", what, value);
    free(value);
}

static char *triggers(const rule_t *r) {
    sb_t b = SB_INIT;
    if (r->condition.n) trigger(&b, "condition", quoted_list(&r->condition));
    if (r->ast_condition.n) trigger(&b, "astCondition", quoted_list(&r->ast_condition));
    if (r->question) trigger(&b, "question", quoted(r->question));
    return sb_detach(&b);
}

/* extractConditionHints: the words of the patterns, lower case */
static void hints_of(const strvec_t *patterns, strvec_t *hints) {
    static const char *const IGNORED[] = {"tool", "text", "any", "true", "false"};
    for (size_t i = 0; i < patterns->n; i++) {
        for (const char *p = patterns->v[i]; *p;) {
            const char *s = p;
            if (!isalpha((unsigned char)*p) && *p != '_') {
                p++;
                continue;
            }
            while (isalnum((unsigned char)*p) || *p == '_') p++;
            if (p - s < 3) continue;
            char *w = xstrndup(s, (size_t)(p - s)), *low = str_lower(w);
            bool skip = false;
            for (size_t k = 0; k < ARRAY_LEN(IGNORED); k++) skip = skip || !strcmp(low, IGNORED[k]);
            if (skip) free(low);
            else push_unique(hints, low);
            free(w);
        }
    }
}

/* excerptForOutput: blanks collapsed, around the earliest hint when it is too long */
static char *excerpt(const char *text, const strvec_t *hints) {
    sb_t b = SB_INIT;
    size_t len = strlen(text);
    bool gap = false;
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        size_t n = (size_t)utf8_decode(text + i, len - i, &cp);
        bool ws = fz_is_js_ws(cp);
        if (!ws) sb_appendn(&b, text + i, n);
        else if (!gap) sb_putc(&b, ' ');
        gap = ws;
        i += n;
    }
    char *s = sb_detach(&b);
    int64_t units = pt_utf16_at(s, strlen(s)), from = 0, to = EXCERPT;
    if (units <= EXCERPT) return s;
    const char *best = NULL;
    for (size_t i = 0; i < hints->n; i++) {
        const char *at = str_istr(s, hints->v[i]);
        if (at && (!best || at < best)) best = at;
    }
    if (best) {
        int64_t at = pt_utf16_at(s, (size_t)(best - s));
        from = MAX((int64_t)0, at - 120);
        to = MIN(units, at + 140);
    }
    size_t a = pt_byte_at(s, from), z = pt_byte_at(s, to);
    char *r = xasprintf("%s%.*s%s", from > 0 ? ELLIPSIS : "", (int)(z - a), s + a, to < units ? ELLIPSIS : "");
    free(s);
    return r;
}

static char *no_match_feedback(const rule_t *r, const ttsr_outputs_t *outputs) {
    sb_t b = SB_INIT;
    char *what = triggers(r), *scope = rule_list(&r->scope);
    if (r->question) sb_appendf(&b, "No assistant output within scope %s passed %s; the question was never asked.", scope, what);
    else sb_appendf(&b, "No assistant output matched %s within scope %s.", what, scope);
    free(what), free(scope);
    if (!outputs->n) {
        sb_append(&b, "\nNo assistant replies, reasoning, or tool calls were available to check.");
        return sb_detach(&b);
    }
    strvec_t hints = {0};
    hints_of(&r->condition, &hints);
    hints_of(&r->ast_condition, &hints);
    sb_append(&b, "\nChecked outputs:");
    size_t shown = MIN(outputs->n, (size_t)5);
    for (size_t i = 0; i < shown; i++) {
        char *e = excerpt(outputs->v[i].content, &hints), *q = quoted(e);
        sb_appendf(&b, "\n- %s: %s", outputs->v[i].subject, q);
        free(q), free(e);
    }
    strvec_free(&hints);
    if (outputs->n > shown) sb_appendf(&b, "\n- ... %zu more output(s)", outputs->n - shown);
    sb_append(&b, "\nedit/write calls are checked as the written source text; other tool calls as serialized JSON arguments, where quotes appear "
                  "escaped (\\\").\nIf the trigger looks right, fix the scope so it reaches the offending tool and file glob.");
    return sb_detach(&b);
}

/* extensionGlob: `*.rb` of the first path with an extension (owned), NULL: none */
static char *extension_glob(const strvec_t *paths) {
    for (size_t i = 0; i < paths->n; i++) {
        const char *ext = path_ext(paths->v[i]);
        if (strlen(ext) < 2) continue;
        char *low = str_lower(ext), *r = xasprintf("*%s", low);
        free(low);
        return r;
    }
    return NULL;
}

/* buildScopeFeedback: the trigger matched a call on a file, but the scope is broader than it (a bare tool, or text); NULL: it is not */
static char *scope_feedback(const rule_t *r, const ttsr_outputs_t *outputs, const bool *hit) {
    const ttsr_output_t *call = NULL;
    char *glob = NULL;
    for (size_t i = 0; i < outputs->n && !glob; i++) {
        const ttsr_output_t *o = &outputs->v[i];
        if (hit[i] && o->source == TTSR_TOOL && o->tool_name && (glob = extension_glob(&o->paths))) call = o;
    }
    if (!glob) return NULL;
    bool bare = !r->scope.n, text = false;
    for (size_t i = 0; i < r->scope.n; i++) {
        char *t = str_trim(r->scope.v[i]);
        bare = bare || str_ieq(t, "tool") || str_ieq(t, "toolcall");
        text = text || str_ieq(t, "text");
        free(t);
    }
    char *out = NULL;
    if (bare || text) {
        char *scope = rule_list(&r->scope), *narrow = xasprintf("tool:%s(%s)", call->tool_name, glob), *q = quoted(narrow);
        sb_t b = SB_INIT;
        sb_appendf(&b, "The trigger matched the %s, but ", call->subject);
        if (bare) sb_appendf(&b, "scope %s is broader than the matching file-specific tool call", scope);
        if (text) sb_appendf(&b, "%sscope includes `text`, but the offending content was confirmed in tool arguments", bare ? "; " : "");
        sb_appendf(&b, ". Use a narrow scope such as %s and do not repeat the failed scope %s.", q, scope);
        out = sb_detach(&b);
        free(q), free(narrow), free(scope);
    }
    free(glob);
    return out;
}

/* ---------- the check ---------- */

typedef struct {
    omfg_ask_t ask;
    void *ud;
    const char *question;
    const ttsr_output_t *output;
    int answer;
    char *err;
} judged_t;

static void *judge_one(void *p) {
    judged_t *j = p;
    j->answer = j->ask(j->ud, j->question, j->output, &j->err);
    return NULL;
}

static void check_question(const rule_t *r, ttsr_t *t, const ttsr_outputs_t *outputs, omfg_ask_t ask, void *ud, omfg_check_t *out) {
    VEC(const ttsr_output_t *) reach = {0};
    for (size_t i = 0; i < outputs->n; i++)
        if (ttsr_question_reaches(t, &outputs->v[i])) vec_push(&reach, &outputs->v[i]);
    if (!reach.n) {
        out->feedback = no_match_feedback(r, outputs);
        return;
    }
    judged_t js[MAX_JUDGED];
    pthread_t th[MAX_JUDGED];
    bool live[MAX_JUDGED];
    size_t n = MIN(reach.n, (size_t)MAX_JUDGED);
    for (size_t i = 0; i < n; i++) {
        js[i] = (judged_t){ask, ud, r->question, reach.v[reach.n - n + i], -1, NULL};
        live[i] = pthread_create(&th[i], NULL, judge_one, &js[i]) == 0;
        if (!live[i]) judge_one(&js[i]);
    }
    sb_t subjects = SB_INIT;
    char *why = NULL;
    for (size_t i = 0; i < n; i++) {
        if (live[i]) pthread_join(th[i], NULL);
        if (js[i].answer < 0) out->unjudged = true;
        else if (js[i].answer > 0) out->matched = true;
        if (!why) why = js[i].err;
        else free(js[i].err);
        sb_appendf(&subjects, "%s%s", i ? ", " : "", js[i].output->subject);
    }
    if (out->unjudged) {
        out->matched = false;
        out->feedback = why ? xasprintf("The judge failed: %s", why)
                            : xstrdup("No judge model is available (see `ttsr.judge`), so the question could not be confirmed.");
    } else if (!out->matched) {
        char *q = quoted(r->question);
        out->feedback = xasprintf("The judge answered no to question %s for every in-scope output checked (%s). Rephrase the question so the "
                                  "offending output clearly answers yes, or prefer a `condition`/`astCondition` if the offending output has a "
                                  "literal or structural signature.",
                                  q, sb_cstr(&subjects));
        free(q);
    }
    sb_free(&subjects);
    free(why);
    vec_free(&reach);
}

/* validateRuleAgainstAssistantHistory */
static void check(const rule_t *r, const ttsr_outputs_t *outputs, omfg_ask_t ask, void *ud, omfg_check_t *out) {
    *out = (omfg_check_t){0};
    ttsr_t *t = ttsr_new(NULL);
    char *err = NULL;
    if (!ttsr_add_rule(t, r, &err)) {
        out->feedback = xstrdup("TTSR rejected the rule: it has no valid trigger or its scope cannot reach any stream.");
    } else if (r->question) {
        check_question(r, t, outputs, ask, ud, out);
    } else {
        bool *hit = xcalloc(outputs->n + 1, sizeof *hit), any = false;
        for (size_t i = 0; i < outputs->n; i++) {
            hit[i] = *outputs->v[i].content && ttsr_matches(t, &outputs->v[i]);
            any = any || hit[i];
        }
        out->feedback = any ? scope_feedback(r, outputs, hit) : no_match_feedback(r, outputs);
        out->matched = !out->feedback;
        free(hit);
    }
    free(err);
    ttsr_free(t);
}

/* repairEscapedConditions: the rule with its conditions unescaped once; false: that changes nothing */
static bool repaired(const omfg_rule_t *r, omfg_rule_t *out) {
    const rule_t *o = &r->rule;
    if (!o->condition.n || !o->scope.n) return false;
    strvec_t condition = {0};
    bool changed = false;
    for (size_t i = 0; i < o->condition.n; i++) {
        strvec_push_own(&condition, unescaped(o->condition.v[i]));
        changed = changed || strcmp(condition.v[i], o->condition.v[i]);
    }
    *out = (omfg_rule_t){0};
    if (changed) {
        out->file = rule_file(o->name, o->description, &condition, &o->ast_condition, o->question, &o->scope, o->content);
        rule_from_markdown(o->name, out->file, o->path, &out->rule);
    }
    strvec_free(&condition);
    return changed;
}

bool omfg_rule_check(omfg_rule_t *r, const ttsr_outputs_t *outputs, omfg_ask_t ask, void *ud, omfg_check_t *out) {
    omfg_rule_t other;
    omfg_check_t again;
    check(&r->rule, outputs, ask, ud, out);
    if (out->matched || !repaired(r, &other)) return false;
    check(&other.rule, outputs, ask, ud, &again);
    if (!again.matched) {
        free(again.feedback);
        omfg_rule_free(&other);
        return false;
    }
    free(out->feedback);
    *out = again;
    omfg_rule_free(r);
    *r = other;
    return true;
}
