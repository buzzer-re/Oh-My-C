/* transcript_view.c - budgeted transcript views (see transcript_view.h). Lengths follow JS strings (UTF-16 units). */
#include "coding/transcript_view.h"

#include "coding/autothink.h"
#include "tui/ansi.h"

#include <ctype.h>
#include <math.h>
#include <time.h>

static const char *const KIND_NAMES[TV_KINDS] = {"user", "assistant", "thinking", "call", "result"};
static const char *const LEVEL_NAMES[] = {"omit", "brief", "normal", "full"};

/* AUTO_LADDER: everything whole; text cut to 1,000 characters, calls by main argument, results to one line; results
 * down to outcome and size, thinking to one line; replies to one line, calls folded into runs of names; prompts to
 * one line, thinking gone */
static const int AUTO_LADDER[][TV_KINDS] = {
    {TV_FULL, TV_FULL, TV_FULL, TV_FULL, TV_FULL},
    {TV_NORMAL, TV_NORMAL, TV_NORMAL, TV_NORMAL, TV_BRIEF},
    {TV_NORMAL, TV_NORMAL, TV_BRIEF, TV_NORMAL, TV_OMIT},
    {TV_NORMAL, TV_BRIEF, TV_BRIEF, TV_BRIEF, TV_OMIT},
    {TV_BRIEF, TV_BRIEF, TV_OMIT, TV_BRIEF, TV_OMIT},
};
#define LADDER_N (sizeof AUTO_LADDER / sizeof AUTO_LADDER[0])

#define BRIEF_CHARS 200
#define NORMAL_CHARS 1000
#define LOOKUP_TERM_CHARS 60
#define PROMPT_KEEP_BIAS 0.25
#define PRIMARY_ARG_MAX 120
#define SKILL_PROMPT_ARGS_MAX 500
#define MIN_BUDGET 500

/* ---------- strings ---------- */

/* JS String.length: UTF-16 code units */
static size_t js_len(const char *s) {
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if ((*p & 0xC0) == 0x80) continue;
        n += *p >= 0xF0 ? 2 : 1;
    }
    return n;
}

/* byte offset after `units` UTF-16 units */
static size_t js_offset(const char *s, size_t units) {
    size_t n = 0, i = 0;
    while (s[i] && n < units) {
        unsigned char c = (unsigned char)s[i];
        n += c >= 0xF0 ? 2 : 1;
        i++;
        while (s[i] && ((unsigned char)s[i] & 0xC0) == 0x80) i++;
    }
    return i;
}

/* /\s+/g -> " ", trimmed (flattenLine; oneLine's collapse) */
static char *flatten(const char *s) {
    sb_t b = SB_INIT;
    bool sp = false;
    for (const char *p = s ? s : ""; *p; p++) {
        if (isspace((unsigned char)*p)) {
            sp = b.len > 0;
            continue;
        }
        if (sp) sb_putc(&b, ' ');
        sp = false;
        sb_putc(&b, *p);
    }
    return sb_detach(&b);
}

/* session-history-format previewLine without a transform (oneLine): collapsed, cut to max-1 + "…" */
static char *one_line(const char *s, size_t max) {
    char *f = flatten(s);
    if (js_len(f) <= max) return f;
    char *r = xasprintf("%.*s\xe2\x80\xa6", (int)js_offset(f, max - 1), f);
    free(f);
    return r;
}

static char *indent(const char *s) { return str_replace(s ? s : "", "\n", "\n  "); }

static char *cut(const char *text, int level) {
    char *t = tiny_truncate(text ? text : "", level == TV_BRIEF ? BRIEF_CHARS : NORMAL_CHARS);
    char *r = level == TV_BRIEF ? flatten(t) : indent(t);
    free(t);
    return r;
}

static void sb_count(sb_t *b, const char *label, int64_t n) {
    sb_appendf(b, "%lld %s%s", (long long)n, label, n == 1 ? "" : "s");
}

/* formatNumber for non-negative integers */
static char *fmt_number(double n) {
    if (n < 1000) return xasprintf("%lld", (long long)n);
    const char *unit = "K";
    double d = 1e3;
    if (n >= 1e9) unit = "B", d = 1e9;
    else if (n >= 1e6) unit = "M", d = 1e6;
    double v = n / d;
    if (v < 10) {
        char buf[32];
        snprintf(buf, sizeof buf, "%.1f", v);
        size_t l = strlen(buf);
        if (l > 2 && !strcmp(buf + l - 2, ".0")) buf[l - 2] = 0;
        return xasprintf("%s%s", buf, unit);
    }
    return xasprintf("%lld%s", (long long)llround(v), unit);
}

/* localMinute: `YYYY-MM-DD HH:MM` in local time */
static void local_minute(double at, char out[64]) {
    time_t t = (time_t)(at / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(out, 64, "%04d-%02d-%02d %02d:%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
}

/* contentToText: text blocks joined by newlines, images as `[image]` */
static char *content_text(const json_t *c) {
    if (json_is_str(c)) return xstrdup(json_sv(c));
    sb_t b = SB_INIT;
    const json_t *blk;
    bool first = true;
    json_arr_foreach((json_t *)c, i, blk) {
        if (!first) sb_putc(&b, '\n');
        first = false;
        if (str_eq(json_get_str(blk, "type"), "text")) sb_append(&b, json_get_str(blk, "text") ? json_get_str(blk, "text") : "");
        else sb_append(&b, "[image]");
    }
    return sb_detach(&b);
}

/* ---------- primary argument (session-history-format formatToolCallPrimaryArg) ---------- */

static const char *const PRIMARY_ARG_KEYS[] = {"path", "file_path", "filePath", "command",    "cmd", "pattern", "url", "query",
                                               "prompt", "assignment", "note", "message", "op", "name", "id"};

static char *primary_value(const json_t *v) {
    if (json_is_str(v) && *json_sv(v)) return xstrdup(json_sv(v));
    if (json_is_arr(v) && json_len(v)) {
        const json_t *x;
        json_arr_foreach((json_t *)v, i, x) if (!json_is_str(x)) return xstrdup("");
        sb_t b = SB_INIT;
        json_arr_foreach((json_t *)v, k, x) sb_appendf(&b, "%s%s", k ? ", " : "", json_sv(x));
        return sb_detach(&b);
    }
    return xstrdup("");
}

static char *primary_text(const char *name, const json_t *args) {
    if (!json_is_obj(args)) return xstrdup("");
    if (str_eq(name, "advise")) {
        const char *note = json_get_str(args, "note"), *sev = json_get_str(args, "severity");
        if (note && *note && sev && *sev) return xasprintf("%s: %s", sev, note);
        if (note && *note) return xstrdup(note);
        if (sev && *sev) return xstrdup(sev);
    }
    if (str_eq(name, "grep") || str_eq(name, "glob")) {
        char *pattern = str_eq(name, "grep") ? primary_value(json_get(args, "pattern")) : xstrdup("");
        char *paths = primary_value(json_get(args, "path"));
        if (!*paths) {
            free(paths);
            paths = primary_value(json_get(args, "paths"));
        }
        char *r = NULL;
        if (*pattern && *paths) r = xasprintf("%s @ %s", pattern, paths);
        else if (*pattern) r = xstrdup(pattern);
        else if (*paths) r = xstrdup(paths);
        free(pattern);
        free(paths);
        if (r) return r;
    }
    if (str_eq(name, "ast_grep")) {
        char *p = primary_value(json_get(args, "pat"));
        if (*p) return p;
        free(p);
    }
    for (size_t i = 0; i < ARRAY_LEN(PRIMARY_ARG_KEYS); i++) {
        char *v = primary_value(json_get(args, PRIMARY_ARG_KEYS[i]));
        if (*v) return v;
        free(v);
    }
    /* first non-intent string arg, then a compact JSON of the rest */
    json_t *rest = json_obj();
    const char *k;
    json_t *v;
    json_obj_foreach((json_t *)args, i, k, v) {
        if (str_eq(k, "i")) continue;
        if (json_is_str(v) && *json_sv(v)) {
            json_free(rest);
            return xstrdup(json_sv(v));
        }
        json_set(rest, k, json_clone(v));
    }
    char *r = json_len(rest) ? json_dump_js(rest) : xstrdup("{}");
    json_free(rest);
    return r;
}

static char *primary_arg(const char *name, const json_t *args) {
    char *t = primary_text(name, args);
    char *r = one_line(t, PRIMARY_ARG_MAX);
    free(t);
    return r;
}

/* ---------- one-line events (session-history-format formatHistoryEventLine) ---------- */

static size_t line_count(const char *s) {
    if (!s || !*s) return 0;
    size_t n = 1;
    for (; *s; s++) n += *s == '\n';
    return n;
}

static char *execution_line(const char *kind, const char *source, const json_t *m) {
    const json_t *ec = json_get(m, "exitCode");
    char *status = json_get_bool(m, "cancelled", false) ? xstrdup("cancelled")
                   : json_is_num(ec) && json_get_int(m, "exitCode", 0) != 0
                       ? xasprintf("error \xc2\xb7 exit %lld", (long long)json_get_int(m, "exitCode", 0))
                       : xstrdup("ok");
    size_t lines = line_count(json_get_str(m, "output"));
    char *src = one_line(source ? source : "", PRIMARY_ARG_MAX);
    char *r = xasprintf("\xe2\x86\x92 user-%s! %s \xe2\x87\x92 %s \xc2\xb7 %zu %s", kind, src, status, lines, lines == 1 ? "line" : "lines");
    free(src);
    free(status);
    return r;
}

/* customOneLiner for omc's custom messages (user/developer turns carrying a customType) */
static char *custom_line(const json_t *m, const char *ctype) {
    const json_t *d = json_get_obj(m, "details");
    char *text = content_text(json_get(m, "content"));
    char *r;
    if (str_eq(ctype, "irc") || str_eq(ctype, "irc:incoming")) {
        const char *from = json_get_str(d, "from");
        const char *msg = json_get_str(d, "message") ? json_get_str(d, "message") : json_get_str(d, "body");
        char *p = one_line(msg ? msg : "", PRIMARY_ARG_MAX);
        r = xasprintf("[irc] %s \xe2\x86\x92 me: %s", from && *from ? from : "?", p);
        free(p);
    } else if (str_eq(ctype, "irc:relay")) {
        const char *from = json_get_str(d, "from"), *to = json_get_str(d, "to");
        char *p = one_line(json_get_str(d, "body") ? json_get_str(d, "body") : "", PRIMARY_ARG_MAX);
        r = xasprintf("[irc] %s \xe2\x86\x92 %s: %s", from && *from ? from : "?", to && *to ? to : "?", p);
        free(p);
    } else if (str_eq(ctype, "async-result")) {
        const json_t *jobs = json_get_arr(d, "jobs"), *j;
        sb_t b = SB_INIT;
        if (json_len(jobs)) {
            json_arr_foreach((json_t *)jobs, i, j) {
                const char *l = json_get_str(j, "label");
                sb_appendf(&b, "%s%s", i ? ", " : "", l && *l ? l : json_get_str(j, "jobId") ? json_get_str(j, "jobId") : "job");
            }
        } else {
            const char *l = json_get_str(d, "label");
            sb_append(&b, l && *l ? l : json_get_str(d, "jobId") ? json_get_str(d, "jobId") : "job");
        }
        char *p = one_line(sb_cstr(&b), PRIMARY_ARG_MAX);
        r = xasprintf("[async-result] %s", p);
        free(p);
        sb_free(&b);
    } else if (str_eq(ctype, "image-attachment")) {
        const char *path = json_get_str(d, "path");
        if (!path) {
            char *p = one_line(text, PRIMARY_ARG_MAX);
            r = xasprintf("[%s] %s", ctype, p);
            free(p);
        } else if (json_is_num(json_get(d, "index")))
            r = xasprintf("[image-attachment] Image #%lld: %s", (long long)json_get_int(d, "index", 0), path);
        else r = xasprintf("[image-attachment] Image #?: %s", path);
    } else if (str_eq(ctype, "skill-prompt")) {
        char *prompt = str_trim(json_get_str(d, "prompt") ? json_get_str(d, "prompt") : "");
        char *args = str_trim(json_get_str(d, "args") ? json_get_str(d, "args") : "");
        char *user = *prompt ? xstrdup(prompt) : *args ? xasprintf("User: %s", args) : xstrdup("");
        const char *name = json_get_str(d, "name");
        char *label = name && *name ? xasprintf("skill:%s", name) : xstrdup("skill-prompt");
        char *p = *user ? one_line(user, SKILL_PROMPT_ARGS_MAX) : one_line(text, PRIMARY_ARG_MAX);
        r = xasprintf("[%s] %s", label, p);
        free(p);
        free(label);
        free(user);
        free(prompt);
        free(args);
    } else {
        char *p = one_line(text, PRIMARY_ARG_MAX);
        r = xasprintf("[%s] %s", ctype, p);
        free(p);
    }
    free(text);
    return r;
}

/* formatHistoryEventLine; NULL for messages transcripts hide */
static char *event_line(const json_t *m) {
    const char *role = json_get_str(m, "role");
    const char *ctype = json_get_str(m, "customType");
    if (json_get_bool(m, "excludeFromContext", false)) return NULL;
    if (str_eq(role, "bashExecution")) return execution_line("bash", json_get_str(m, "command"), m);
    if (str_eq(role, "pythonExecution")) return execution_line("python", json_get_str(m, "code"), m);
    if (str_eq(role, "branchSummary")) {
        char *p = one_line(json_get_str(m, "summary"), PRIMARY_ARG_MAX);
        char *r = xasprintf("[branch] from %s: %s", json_get_str(m, "fromId") ? json_get_str(m, "fromId") : "", p);
        free(p);
        return r;
    }
    if (str_eq(role, "compactionSummary")) {
        char *p = one_line(json_get_str(m, "summary"), PRIMARY_ARG_MAX);
        char *r = xasprintf("[compaction] %s", p);
        free(p);
        return r;
    }
    if (!ctype) return NULL;
    /* hidden custom messages stay out, bar plan mode's operative constraints and the image context */
    bool hidden = json_get_bool(m, "synthetic", false) && !json_get_bool(m, "display", false);
    if (hidden && !str_eq(ctype, "plan-mode-context") && !str_eq(ctype, "plan-mode-reference") &&
        !str_eq(ctype, "image-attachment-description") && !str_eq(ctype, "image-attachment"))
        return NULL;
    return custom_line(m, ctype);
}

/* ---------- items and turns ---------- */

typedef enum { I_USER, I_ASSISTANT, I_THINKING, I_CALL, I_NOTE } item_kind_t;

typedef struct {
    item_kind_t kind;
    double at;
    char *text, *cleaned;
    /* calls */
    char *tool;
    json_t *args; /* NULL: only the result is in view */
    bool has_result, is_error;
    double result_at;
    char *result;
} item_t;

typedef struct {
    int64_t number;
    VEC(item_t *) items;
} turn_t;

typedef struct {
    VEC(turn_t *) turns;
    VEC(item_t *) calls; /* calls by id, for pairing */
    strvec_t call_ids;
    int64_t prompts;
} builder_t;

static void add_item(builder_t *b, item_t *it) {
    if (!b->turns.n) {
        turn_t *t = xcalloc(1, sizeof *t);
        vec_push(&b->turns, t);
    }
    vec_push(&b->turns.v[b->turns.n - 1]->items, it);
}

static item_t *new_item(item_kind_t k, double at, const char *text) {
    item_t *it = xcalloc(1, sizeof *it);
    it->kind = k;
    it->at = at;
    it->text = text ? xstrdup(text) : NULL;
    return it;
}

static void b_prompt(builder_t *b, double at, const char *text) {
    turn_t *t = xcalloc(1, sizeof *t);
    t->number = ++b->prompts;
    vec_push(&b->turns, t);
    add_item(b, new_item(I_USER, at, text));
}

static void b_call(builder_t *b, double at, const char *tool, const char *id, const json_t *args) {
    item_t *it = new_item(I_CALL, at, NULL);
    it->tool = xstrdup(tool ? tool : "tool");
    it->args = json_is_obj(args) ? json_clone(args) : json_obj();
    if (id && *id) {
        vec_push(&b->calls, it);
        strvec_push(&b->call_ids, id);
    }
    add_item(b, it);
}

static void b_result(builder_t *b, double at, const char *tool, const char *id, const char *text, bool is_error) {
    item_t *call = NULL;
    for (size_t i = 0; id && *id && i < b->call_ids.n; i++)
        if (str_eq(b->call_ids.v[i], id)) call = b->calls.v[i];
    if (!call || call->has_result) {
        call = new_item(I_CALL, at, NULL);
        call->tool = xstrdup(tool ? tool : "tool");
        add_item(b, call);
    }
    call->has_result = true;
    call->result_at = at;
    call->result = xstrdup(text ? text : "");
    call->is_error = is_error;
}

static void builder_free(builder_t *b) {
    for (size_t i = 0; i < b->turns.n; i++) {
        turn_t *t = b->turns.v[i];
        for (size_t k = 0; k < t->items.n; k++) {
            item_t *it = t->items.v[k];
            free(it->text);
            free(it->cleaned);
            free(it->tool);
            json_free(it->args);
            free(it->result);
            free(it);
        }
        vec_free(&t->items);
        free(t);
    }
    vec_free(&b->turns);
    vec_free(&b->calls);
    strvec_free(&b->call_ids);
}

static int item_records(const item_t *it) { return it->kind == I_CALL ? (it->args != NULL) + it->has_result : 1; }

/* ---------- rendering ---------- */

typedef struct {
    char *text;
    int records;
    int64_t prompt; /* turn a user block opens; -1 for agent work */
} block_t;

typedef VEC(block_t) blocks_t;

static void blocks_free(blocks_t *v) {
    for (size_t i = 0; i < v->n; i++) free(v->v[i].text);
    vec_free(v);
}

static bool is_lookup(const char *tool) {
    return str_eq(tool, "read") || str_eq(tool, "glob") || str_eq(tool, "grep") || str_eq(tool, "find");
}

/* outcomeOf: `✓1.2K` / `✗80` for one call, the total with failures counted for several, `…` while none returned */
static char *outcome_of(item_t *const *calls, size_t n) {
    double chars = 0;
    int failed = 0, returned = 0;
    for (size_t i = 0; i < n; i++) {
        if (!calls[i]->has_result) continue;
        returned++;
        chars += (double)js_len(calls[i]->result);
        failed += calls[i]->is_error;
    }
    if (!returned) return xstrdup("\xe2\x80\xa6");
    char *num = fmt_number(chars), *r;
    if (n == 1) r = xasprintf("%s%s", failed ? "\xe2\x9c\x97" : "\xe2\x9c\x93", num);
    else if (failed) r = xasprintf("\xe2\x9c\x93%s (%d failed)", num, failed);
    else r = xasprintf("\xe2\x9c\x93%s", num);
    free(num);
    return r;
}

static char *call_line(item_t *it, int level) {
    char *outcome = outcome_of(&it, 1), *r;
    if (!it->args || level == TV_OMIT || level == TV_BRIEF) r = xasprintf("%s %s", it->tool, outcome);
    else if (level == TV_NORMAL) {
        char *p = primary_arg(it->tool, it->args);
        r = xasprintf("%s: %s \xc2\xb7 %s", it->tool, p, outcome);
        free(p);
    } else {
        char *j = json_dump_js(it->args);
        r = xasprintf("%s %s: %s", it->tool, outcome, j);
        free(j);
    }
    free(outcome);
    return r;
}

static char *text_body(item_t *it, int level) {
    if (level == TV_FULL) return indent(it->text);
    if (!it->cleaned) it->cleaned = tiny_clean(it->text, true);
    return cut(it->cleaned, level);
}

static void push_block(blocks_t *v, char *text, int records, int64_t prompt) {
    block_t b = {text, records, prompt};
    vec_push(v, b);
}

/* ---------- path tree ---------- */

typedef struct pnode {
    char *seg;
    bool leaf;
    VEC(struct pnode *) kids;
} pnode_t;

static pnode_t *pnode_child(pnode_t *n, const char *seg, size_t len) {
    for (size_t i = 0; i < n->kids.n; i++)
        if (strlen(n->kids.v[i]->seg) == len && !strncmp(n->kids.v[i]->seg, seg, len)) return n->kids.v[i];
    pnode_t *c = xcalloc(1, sizeof *c);
    c->seg = xstrndup(seg, len);
    vec_push(&n->kids, c);
    return c;
}

static void pnode_free(pnode_t *n) {
    for (size_t i = 0; i < n->kids.n; i++) pnode_free(n->kids.v[i]);
    vec_free(&n->kids);
    free(n->seg);
    free(n);
}

static void branches_of(const pnode_t *n, strvec_t *out) {
    if (n->leaf) strvec_push(out, ".");
    for (size_t i = 0; i < n->kids.n; i++) {
        const pnode_t *c = n->kids.v[i];
        if (!c->kids.n) {
            strvec_push(out, c->seg);
            continue;
        }
        strvec_t below = {0};
        branches_of(c, &below);
        char *j = strvec_join(&below, ", ");
        strvec_push_own(out, below.n == 1 ? xasprintf("%s/%s", c->seg, below.v[0]) : xasprintf("%s/{%s}", c->seg, j));
        free(j);
        strvec_free(&below);
    }
}

/* `src/a.ts`, `src/b/c.ts`, `test/d.ts` -> `src/{a.ts, b/c.ts}, test/d.ts` */
static char *path_tree(const strvec_t *paths) {
    pnode_t *root = xcalloc(1, sizeof *root);
    root->seg = xstrdup("");
    for (size_t i = 0; i < paths->n; i++) {
        pnode_t *n = root;
        const char *p = paths->v[i];
        for (;;) {
            const char *sl = strchr(p, '/');
            size_t len = sl ? (size_t)(sl - p) : strlen(p);
            n = pnode_child(n, p, len);
            if (!sl) break;
            p = sl + 1;
        }
        n->leaf = true;
    }
    strvec_t br = {0};
    branches_of(root, &br);
    char *r = strvec_join(&br, ", ");
    strvec_free(&br);
    pnode_free(root);
    return r;
}

/* /(?::(?:raw|[-+\d,]+))+$/ removed */
static char *strip_selectors(const char *s) {
    size_t n = strlen(s);
    for (;;) {
        size_t i = n;
        while (i > 0 && (isdigit((unsigned char)s[i - 1]) || s[i - 1] == '-' || s[i - 1] == '+' || s[i - 1] == ',')) i--;
        if (i < n && i > 0 && s[i - 1] == ':') {
            n = i - 1;
            continue;
        }
        if (n >= 4 && !strncmp(s + n - 4, ":raw", 4)) {
            n -= 4;
            continue;
        }
        break;
    }
    return xstrndup(s, n);
}

static char *lookup_targets(const char *tool, item_t *const *calls, size_t n) {
    const char *arg = str_eq(tool, "grep") ? "pattern" : str_eq(tool, "find") ? "query" : "path";
    bool paths = str_eq(tool, "read") || str_eq(tool, "glob");
    strvec_t targets = {0};
    for (size_t i = 0; i < n; i++) {
        if (!calls[i]->args) continue;
        const char *v = json_get_str(calls[i]->args, arg);
        char *target = v && *v ? xstrdup(v) : primary_arg(tool, calls[i]->args);
        if (!paths) {
            char *fl = flatten(target);
            char *pv = tui_truncate_to_width(fl, LOOKUP_TERM_CHARS, "\xe2\x80\xa6");
            char *q = xasprintf("`%s`", pv);
            if (!strvec_contains(&targets, q)) strvec_push(&targets, q);
            free(q);
            free(pv);
            free(fl);
        } else {
            strvec_t parts = str_split(target, ";");
            for (size_t k = 0; k < parts.n; k++) {
                char *t = str_trim(parts.v[k]);
                char *file = strip_selectors(t);
                if (*file && !strvec_contains(&targets, file)) strvec_push(&targets, file);
                free(file);
                free(t);
            }
            strvec_free(&parts);
        }
        free(target);
    }
    char *text = paths ? path_tree(&targets) : strvec_join(&targets, ", ");
    strvec_free(&targets);
    char *tr = tiny_truncate(text, NORMAL_CHARS);
    char *r = flatten(tr);
    free(tr);
    free(text);
    return r;
}

/* the calls of a run grouped by tool, in first-seen order */
typedef struct {
    const char *tool;
    VEC(item_t *) calls;
} group_t;

static size_t group_calls(item_t *const *run, size_t n, group_t **out) {
    group_t *g = NULL;
    size_t gn = 0;
    for (size_t i = 0; i < n; i++) {
        size_t k = 0;
        while (k < gn && !str_eq(g[k].tool, run[i]->tool)) k++;
        if (k == gn) {
            g = xrealloc(g, (gn + 1) * sizeof *g);
            memset(&g[gn], 0, sizeof *g);
            g[gn].tool = run[i]->tool;
            gn++;
        }
        vec_push(&g[k].calls, run[i]);
    }
    *out = g;
    return gn;
}

static void groups_free(group_t *g, size_t n) {
    for (size_t i = 0; i < n; i++) vec_free(&g[i].calls);
    free(g);
}

static int records_of(item_t *const *calls, size_t n) {
    int r = 0;
    for (size_t i = 0; i < n; i++) r += item_records(calls[i]);
    return r;
}

static void lookup_block(blocks_t *v, item_t *const *stretch, size_t n) {
    group_t *g;
    size_t gn = group_calls(stretch, n, &g);
    sb_t b = SB_INIT;
    for (size_t i = 0; i < gn; i++) {
        char *targets = lookup_targets(g[i].tool, g[i].calls.v, g[i].calls.n);
        char *outcome = outcome_of(g[i].calls.v, g[i].calls.n);
        if (i) sb_putc(&b, '\n');
        sb_appendf(&b, "call %s", g[i].tool);
        if (g[i].calls.n > 1) sb_appendf(&b, " \xc3\x97%zu", g[i].calls.n);
        if (*targets) sb_appendf(&b, ": %s", targets);
        sb_appendf(&b, " \xc2\xb7 %s", outcome);
        free(targets);
        free(outcome);
    }
    groups_free(g, gn);
    push_block(v, sb_detach(&b), records_of(stretch, n), -1);
}

static void run_blocks(blocks_t *v, item_t *const *run, size_t n, int level) {
    if (level == TV_BRIEF) {
        group_t *g;
        size_t gn = group_calls(run, n, &g);
        sb_t b = SB_INIT;
        sb_append(&b, "calls: ");
        for (size_t i = 0; i < gn; i++) {
            if (i) sb_append(&b, ", ");
            if (g[i].calls.n == 1) {
                char *l = call_line(g[i].calls.v[0], TV_BRIEF);
                sb_append(&b, l);
                free(l);
            } else {
                char *o = outcome_of(g[i].calls.v, g[i].calls.n);
                sb_appendf(&b, "%s \xc3\x97%zu %s", g[i].tool, g[i].calls.n, o);
                free(o);
            }
        }
        groups_free(g, gn);
        push_block(v, sb_detach(&b), records_of(run, n), -1);
        return;
    }
    /* stretches of back-to-back lookups, and single other calls */
    size_t i = 0;
    while (i < n) {
        size_t j = i;
        if (is_lookup(run[i]->tool))
            while (j < n && is_lookup(run[j]->tool)) j++;
        else j = i + 1;
        if (j - i == 1) {
            char *l = call_line(run[i], TV_NORMAL);
            push_block(v, xasprintf("call %s", l), records_of(run + i, 1), -1);
            free(l);
        } else lookup_block(v, run + i, j - i);
        i = j;
    }
}

static void call_block(blocks_t *v, item_t *it, const int *detail) {
    char *l = call_line(it, detail[TV_CALL]);
    sb_t b = SB_INIT;
    sb_appendf(&b, "call %s", l);
    free(l);
    if (it->has_result && detail[TV_RESULT] != TV_OMIT) {
        char *out;
        if (detail[TV_RESULT] == TV_FULL) out = indent(it->result);
        else {
            char *s = tiny_strip_ansi(it->result);
            out = cut(s, detail[TV_RESULT]);
            free(s);
        }
        sb_appendf(&b, "\nresult: %s", out);
        free(out);
    }
    push_block(v, sb_detach(&b), item_records(it), -1);
}

typedef struct {
    bool one_day;
} clock_t_;

static char *clock_of(const clock_t_ *c, double at) {
    if (at <= 0) return xstrdup("");
    char lm[64];
    local_minute(at, lm);
    return xasprintf(" \xc2\xb7 %s", lm + (c->one_day ? 11 : 5));
}

static void blocks_of(turn_t *const *turns, size_t nt, const int *detail, const clock_t_ *clk, blocks_t *v) {
    bool gather = detail[TV_RESULT] == TV_OMIT && (detail[TV_CALL] == TV_BRIEF || detail[TV_CALL] == TV_NORMAL);
    bool hidden = detail[TV_CALL] == TV_OMIT && detail[TV_RESULT] == TV_OMIT;
    for (size_t t = 0; t < nt; t++) {
        turn_t *turn = turns[t];
        VEC(item_t *) run = {0};
        for (size_t k = 0; k < turn->items.n; k++) {
            item_t *it = turn->items.v[k];
            if (it->kind == I_CALL) {
                if (gather) vec_push(&run, it);
                else if (!hidden) call_block(v, it, detail);
                continue;
            }
            int level = it->kind == I_ASSISTANT ? detail[TV_ASSISTANT] : it->kind == I_THINKING ? detail[TV_THINKING] : -2;
            if (level == TV_OMIT) continue; /* omitted text leaves a run whole */
            if (run.n) {
                run_blocks(v, run.v, run.n, detail[TV_CALL]);
                run.n = 0;
            }
            if (it->kind == I_NOTE) push_block(v, cut(it->text, TV_BRIEF), 1, -1);
            else if (it->kind == I_USER) {
                char *c = clock_of(clk, it->at);
                char *head = xasprintf("#%lld%s", (long long)turn->number, c);
                free(c);
                if (detail[TV_USER] == TV_OMIT) push_block(v, head, 1, turn->number);
                else {
                    char *body = text_body(it, detail[TV_USER]);
                    push_block(v, xasprintf("%s \xc2\xb7 user: %s", head, body), 1, turn->number);
                    free(body);
                    free(head);
                }
            } else {
                char *body = text_body(it, level);
                push_block(v, xasprintf("%s: %s", it->kind == I_ASSISTANT ? "assistant" : "thinking", body), 1, -1);
                free(body);
            }
        }
        if (run.n) run_blocks(v, run.v, run.n, detail[TV_CALL]);
        vec_free(&run);
    }
}

/* renderBlocks: false once they outgrow `room`, so an oversized rung stops early */
static bool render_blocks(turn_t *const *turns, size_t nt, const int *detail, const clock_t_ *clk, double room, blocks_t *out) {
    blocks_of(turns, nt, detail, clk, out);
    double size = 0;
    for (size_t i = 0; i < out->n; i++) {
        size += (double)js_len(out->v[i].text) + 1;
        if (size > room) {
            blocks_free(out);
            return false;
        }
    }
    return true;
}

/* `[… 23 records dropped, turns 4–9]` */
static char *gap_marker(int records, int64_t first, int64_t last) {
    sb_t b = SB_INIT;
    sb_append(&b, "[\xe2\x80\xa6 ");
    sb_count(&b, "record", records);
    sb_append(&b, " dropped");
    if (first >= 0) {
        if (first == last) sb_appendf(&b, ", turn %lld", (long long)first);
        else sb_appendf(&b, ", turns %lld\xe2\x80\x93%lld", (long long)first, (long long)last);
    }
    sb_putc(&b, ']');
    return sb_detach(&b);
}

typedef struct {
    size_t index;
    double distance;
} order_t;

static int cmp_order(const void *x, const void *y) {
    const order_t *a = x, *b = y;
    if (a->distance != b->distance) return a->distance < b->distance ? -1 : 1;
    return a->index < b->index ? -1 : a->index > b->index; /* a stable sort */
}

/* dropToFit: blocks nearest the middle go first, prompts after agent work; each dropped run becomes one marker */
static int drop_to_fit(const blocks_t *blocks, double room, double marker_chars, strvec_t *lines) {
    size_t count = blocks->n;
    double size = 0;
    for (size_t i = 0; i < count; i++) size += (double)js_len(blocks->v[i].text) + 1;
    unsigned char *dropped = xcalloc(count ? count : 1, 1);
    int omitted = 0;
    if (size > room) {
        double middle = ((double)count - 1) / 2;
        order_t *order = xcalloc(count, sizeof *order);
        for (size_t i = 0; i < count; i++)
            order[i] = (order_t){i, fabs((double)i - middle) / (double)count + (blocks->v[i].prompt < 0 ? 0 : PROMPT_KEEP_BIAS)};
        xqsort(order, count, sizeof *order, cmp_order);
        double gaps = 0;
        for (size_t o = 0; o < count; o++) {
            if (size + gaps * marker_chars <= room) break;
            size_t i = order[o].index;
            dropped[i] = 1;
            size -= (double)js_len(blocks->v[i].text) + 1;
            omitted += blocks->v[i].records;
            gaps += 1 - (i > 0 && dropped[i - 1]) - (i + 1 < count && dropped[i + 1]);
        }
        free(order);
    }
    for (size_t i = 0; i < count;) {
        if (!dropped[i]) {
            strvec_push(lines, blocks->v[i].text);
            i++;
            continue;
        }
        int records = 0;
        int64_t first = -1, last = -1;
        for (; i < count && dropped[i]; i++) {
            records += blocks->v[i].records;
            if (blocks->v[i].prompt >= 0) {
                if (first < 0) first = blocks->v[i].prompt;
                last = blocks->v[i].prompt;
            }
        }
        strvec_push_own(lines, gap_marker(records, first, last));
    }
    free(dropped);
    return omitted;
}

static char *caption_of(const int *detail, int omitted, double budget) {
    sb_t b = SB_INIT;
    sb_append(&b, "Detail: ");
    for (int k = 0; k < TV_KINDS; k++) sb_appendf(&b, "%s%s %s", k ? ", " : "", KIND_NAMES[k], LEVEL_NAMES[detail[k]]);
    if (omitted) {
        sb_append(&b, " \xc2\xb7 ");
        sb_count(&b, "record", omitted);
        sb_appendf(&b, " dropped from the middle to fit %.0f chars", budget);
    }
    return sb_detach(&b);
}

static bool span_of(turn_t *const *turns, size_t nt, double *first, double *last) {
    *first = INFINITY;
    *last = 0;
    for (size_t t = 0; t < nt; t++)
        for (size_t k = 0; k < turns[t]->items.n; k++) {
            item_t *it = turns[t]->items.v[k];
            double ats[2] = {it->at, it->kind == I_CALL && it->has_result ? it->result_at : 0};
            for (int j = 0; j < 2; j++) {
                if (ats[j] <= 0) continue;
                if (ats[j] < *first) *first = ats[j];
                if (ats[j] > *last) *last = ats[j];
            }
        }
    return *last > 0;
}

static char *render_turns(builder_t *bld, const tv_opts_t *o) {
    turn_t **all = bld->turns.v;
    size_t total = bld->turns.n;
    int64_t prompts = total ? all[total - 1]->number : 0;
    /* selectTurns */
    int64_t from = 0, to = prompts;
    if (o->has_turns) from = o->turn_from, to = o->turn_to;
    if (from < 0) from = prompts + 1 + from;
    if (to < 0) to = prompts + 1 + to;
    VEC(turn_t *) turns = {0};
    for (size_t i = 0; i < total; i++)
        if (all[i]->number >= from && all[i]->number <= to) vec_push(&turns, all[i]);
    int records = 0;
    for (size_t t = 0; t < turns.n; t++)
        for (size_t k = 0; k < turns.v[t]->items.n; k++) records += item_records(turns.v[t]->items.v[k]);
    /* ladderOf */
    int ladder[LADDER_N][TV_KINDS];
    size_t ln = 0;
    for (size_t r = 0; r < LADDER_N; r++) {
        int d[TV_KINDS];
        for (int k = 0; k < TV_KINDS; k++) d[k] = o->detail[k] >= 0 ? o->detail[k] : AUTO_LADDER[r][k];
        if (ln && !memcmp(ladder[ln - 1], d, sizeof d)) continue;
        memcpy(ladder[ln++], d, sizeof d);
    }
    sb_t b = SB_INIT;
    if (!turns.n) {
        if (!total) sb_appendf(&b, "%s: no messages.", o->title);
        else {
            sb_appendf(&b, "%s: no turn selected of ", o->title);
            sb_count(&b, "turn", prompts);
            sb_putc(&b, '.');
        }
        vec_free(&turns);
        return sb_detach(&b);
    }
    double sf, sl;
    bool has_span = span_of(turns.v, turns.n, &sf, &sl);
    char lf[64] = "", ll[64] = "";
    if (has_span) {
        local_minute(sf, lf);
        local_minute(sl, ll);
    }
    clock_t_ clk = {!has_span || !strncmp(lf, ll, 10)};
    /* headingOf */
    sb_t h = SB_INIT;
    sb_append(&h, o->title);
    sb_append(&h, " \xc2\xb7 ");
    if (turns.n == total) sb_count(&h, "turn", prompts);
    else {
        int64_t first = turns.v[0]->number, last = turns.v[turns.n - 1]->number;
        if (first == last) sb_appendf(&h, "turn %lld of %lld", (long long)first, (long long)prompts);
        else sb_appendf(&h, "turns %lld\xe2\x80\x93%lld of %lld", (long long)first, (long long)last, (long long)prompts);
    }
    if (has_span) {
        if (!strncmp(lf, ll, 10)) sb_appendf(&h, " \xc2\xb7 %s\xe2\x80\x93%s", lf, ll + 11);
        else sb_appendf(&h, " \xc2\xb7 %s \xe2\x80\x93 %s", lf, ll);
    }
    sb_append(&h, " \xc2\xb7 ");
    sb_count(&h, "record", records);
    char *heading = sb_detach(&h);
    char *gm = gap_marker(records, prompts, prompts + 1);
    double marker_chars = (double)js_len(gm) + 1;
    free(gm);
    for (size_t r = 0; r < ln; r++) {
        char *cap0 = caption_of(ladder[r], records, o->budget);
        double room = o->budget - (double)js_len(heading) - (double)js_len(cap0) - 2;
        free(cap0);
        bool final = r == ln - 1;
        blocks_t blocks = {0};
        if (!render_blocks(turns.v, turns.n, ladder[r], &clk, final ? INFINITY : room, &blocks)) continue;
        strvec_t lines = {0};
        int omitted = drop_to_fit(&blocks, room, marker_chars, &lines);
        char *cap = caption_of(ladder[r], omitted, o->budget);
        sb_appendf(&b, "%s\n%s", heading, cap);
        for (size_t i = 0; i < lines.n; i++) sb_appendf(&b, "\n%s", lines.v[i]);
        free(cap);
        strvec_free(&lines);
        blocks_free(&blocks);
        break;
    }
    free(heading);
    vec_free(&turns);
    return sb_detach(&b);
}

char *tv_render_messages(const json_t *messages, const tv_opts_t *o) {
    builder_t b = {0};
    const json_t *m;
    json_arr_foreach((json_t *)messages, i, m) {
        const char *role = json_get_str(m, "role");
        double at = json_get_num(m, "timestamp", 0);
        bool custom = json_get_str(m, "customType") != NULL;
        if ((str_eq(role, "user") || str_eq(role, "developer")) && !custom) {
            char *raw = content_text(json_get(m, "content"));
            char *text = str_trim(raw);
            free(raw);
            if (*text) {
                if (str_eq(role, "user")) b_prompt(&b, at, text);
                else {
                    char *note = xasprintf("[developer] %s", text);
                    add_item(&b, new_item(I_NOTE, at, note));
                    free(note);
                }
            }
            free(text);
        } else if (str_eq(role, "assistant")) {
            /* the scanner's order: thinking, then the reply, then the calls */
            sb_t th = SB_INIT, rep = SB_INIT;
            const json_t *blk;
            int nth = 0, nrep = 0;
            json_arr_foreach(json_get(m, "content"), k, blk) {
                const char *t = json_get_str(blk, "type");
                if (str_eq(t, "thinking")) sb_appendf(&th, "%s%s", nth++ ? "\n\n" : "", json_get_str(blk, "thinking") ? json_get_str(blk, "thinking") : "");
                else if (str_eq(t, "text")) sb_appendf(&rep, "%s%s", nrep++ ? "\n" : "", json_get_str(blk, "text") ? json_get_str(blk, "text") : "");
            }
            char *thought = str_trim(sb_cstr(&th)), *reply = str_trim(sb_cstr(&rep));
            if (*thought) add_item(&b, new_item(I_THINKING, at, thought));
            if (*reply) add_item(&b, new_item(I_ASSISTANT, at, reply));
            free(thought);
            free(reply);
            sb_free(&th);
            sb_free(&rep);
            json_arr_foreach(json_get(m, "content"), k2, blk) {
                if (str_eq(json_get_str(blk, "type"), "toolCall"))
                    b_call(&b, at, json_get_str(blk, "name"), json_get_str(blk, "id"), json_get(blk, "arguments"));
            }
        } else if (str_eq(role, "toolResult")) {
            char *text = content_text(json_get(m, "content"));
            b_result(&b, at, json_get_str(m, "toolName"), json_get_str(m, "toolCallId"), text, json_get_bool(m, "isError", false));
            free(text);
        } else {
            char *line = event_line(m);
            if (line) add_item(&b, new_item(I_NOTE, at, line));
            free(line);
        }
    }
    char *r = render_turns(&b, o);
    builder_free(&b);
    return r;
}

/* ---------- history:// query ---------- */

static const char *const ALL_LEVELS[] = {"auto", "omit", "brief", "normal", "full"};

static int parse_level(const char *s) {
    for (int i = 0; i < 5; i++)
        if (str_eq(s, ALL_LEVELS[i])) return i - 1;
    return -2;
}

/* URLSearchParams.get: the first value of `key`, decoded (`+` is a space); NULL when absent */
static char *query_get(const char *q, const char *key) {
    size_t kl = strlen(key);
    for (const char *p = q; p && *p;) {
        const char *amp = strchr(p, '&');
        size_t len = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', len);
        size_t nl = eq ? (size_t)(eq - p) : len;
        if (nl == kl && !strncmp(p, key, kl)) {
            sb_t b = SB_INIT;
            const char *v = eq ? eq + 1 : p + len, *end = p + len;
            for (; v < end; v++) {
                if (*v == '+') sb_putc(&b, ' ');
                else if (*v == '%' && v + 2 < end && isxdigit((unsigned char)v[1]) && isxdigit((unsigned char)v[2])) {
                    char hx[3] = {v[1], v[2], 0};
                    sb_putc(&b, (char)strtol(hx, NULL, 16));
                    v += 2;
                } else sb_putc(&b, *v);
            }
            return sb_detach(&b);
        }
        p = amp ? amp + 1 : NULL;
    }
    return NULL;
}

static bool all_digits(const char *s, bool sign) {
    if (sign && *s == '-') s++;
    if (!*s) return false;
    for (; *s; s++)
        if (!isdigit((unsigned char)*s)) return false;
    return true;
}

bool tv_history_options(const char *query, const char *title, bool reader_drops_thinking, tv_opts_t *o, char **err) {
    *err = NULL;
    memset(o, 0, sizeof *o);
    o->title = title;
    o->budget = INFINITY;
    char *detail = query ? query_get(query, "detail") : NULL;
    char *budget = query ? query_get(query, "budget") : NULL;
    char *turns = query ? query_get(query, "turns") : NULL;
    bool ok = true;
    /* bare: user and assistant text whole, calls one line each, thinking and results left out; with a budget the
     * visible kinds compact to fit, still without thinking or results (omp 2eafa38324) */
    static const int COMPLETE[TV_KINDS] = {TV_FULL, TV_FULL, TV_OMIT, TV_NORMAL, TV_OMIT};
    static const int COMPACT[TV_KINDS] = {TV_AUTO, TV_AUTO, TV_OMIT, TV_AUTO, TV_OMIT};
    const int *defaults = budget ? COMPACT : COMPLETE;
    for (int k = 0; k < TV_KINDS; k++) o->detail[k] = defaults[k];
    /* the detail is parsed before the budget: its error wins. One global level sets the visible kinds (thinking needs
     * a per-kind request); `kind:level` pairs override it, else the defaults (`brief,user:full`, omp bbd292745c) */
    if (detail) {
        strvec_t parts = str_split(detail, ",");
        bool global = false;
        for (size_t i = 0; i < parts.n && ok; i++) {
            if (strchr(parts.v[i], ':')) continue;
            int all = parse_level(parts.v[i]);
            if (all < -1 || global) ok = false;
            global = true;
            for (int k = 0; k < TV_KINDS && ok; k++) o->detail[k] = all == TV_AUTO ? COMPACT[k] : k == 2 ? TV_OMIT : all;
        }
        for (size_t i = 0; i < parts.n && ok; i++) {
            char *colon = strchr(parts.v[i], ':');
            if (!colon) continue;
            *colon = 0;
            int kind = -1;
            for (int k = 0; k < TV_KINDS; k++)
                if (str_eq(parts.v[i], KIND_NAMES[k])) kind = k;
            /* `split(":")`: a second colon leaves the level short */
            char *rest = colon + 1, *c2 = strchr(rest, ':');
            if (c2) *c2 = 0;
            int level = parse_level(rest);
            if (kind < 0 || level < -1) ok = false;
            else o->detail[kind] = level;
        }
        strvec_free(&parts);
        if (!ok)
            *err = xasprintf("history:// detail takes one level (auto, omit, brief, normal, full), kind:level pairs with kinds "
                             "user, assistant, thinking, call, result, or both, like brief,user:full; got \"%s\"",
                             detail);
    }
    /* a reader whose classifier refuses reasoning never gets thinking quoted */
    if (reader_drops_thinking) o->detail[2] = TV_OMIT;
    if (ok && budget) {
        double v = all_digits(budget, false) ? strtod(budget, NULL) : NAN;
        if (!(v >= MIN_BUDGET)) {
            *err = xasprintf("history:// budget must be a whole number of characters, at least %d; got \"%s\"", MIN_BUDGET, budget);
            ok = false;
        } else o->budget = v;
    }
    if (ok && turns) {
        char *comma = strchr(turns, ',');
        char *a = comma ? xstrndup(turns, (size_t)(comma - turns)) : xstrdup(turns);
        const char *bpart = comma ? comma + 1 : NULL;
        if (!all_digits(a, true) || (bpart && !all_digits(bpart, true))) {
            *err = xasprintf("history:// turns takes a turn or a range like 3,5 or -3,-1; got \"%s\"", turns);
            ok = false;
        } else {
            o->has_turns = true;
            o->turn_from = strtoll(a, NULL, 10);
            o->turn_to = bpart ? strtoll(bpart, NULL, 10) : o->turn_from;
        }
        free(a);
    }
    free(detail);
    free(budget);
    free(turns);
    return ok;
}

/* sessionViewOptions (internal-urls/session-protocol.ts): the history:// parameters with session:// errors; the
 * budget is checked first, then the detail, then the turns */
bool tv_session_options(const char *query, const char *title, tv_opts_t *o, char **err) {
    *err = NULL;
    memset(o, 0, sizeof *o);
    o->title = title;
    o->budget = INFINITY;
    char *detail = query ? query_get(query, "detail") : NULL;
    char *budget = query ? query_get(query, "budget") : NULL;
    char *turns = query ? query_get(query, "turns") : NULL;
    bool ok = true;
    if (budget) {
        double v = all_digits(budget, false) ? strtod(budget, NULL) : NAN;
        if (!(v >= MIN_BUDGET)) {
            *err = xasprintf("Invalid session:// budget \"%s\". Expected a whole number >= %d.", budget, MIN_BUDGET);
            ok = false;
        } else o->budget = v;
    }
    static const int COMPLETE[TV_KINDS] = {TV_FULL, TV_FULL, TV_OMIT, TV_NORMAL, TV_OMIT};
    for (int k = 0; k < TV_KINDS; k++) o->detail[k] = budget ? TV_AUTO : COMPLETE[k];
    if (ok && detail) {
        int all = parse_level(detail);
        if (all >= -1)
            for (int k = 0; k < TV_KINDS; k++) o->detail[k] = all;
        else {
            /* kind:level pairs, or one level the pairs override (`brief,user:full`); a global level does not opt into
             * thinking, only a `thinking:` pair does (omp bbd292745c) */
            int global = -2, pinned[TV_KINDS];
            for (int k = 0; k < TV_KINDS; k++) pinned[k] = -2;
            strvec_t parts = str_split(detail, ",");
            for (size_t i = 0; i < parts.n && ok; i++) {
                char *colon = strchr(parts.v[i], ':');
                if (!colon) {
                    int level = parse_level(parts.v[i]);
                    if (level < -1 || global != -2) ok = false;
                    global = level;
                    continue;
                }
                *colon = 0;
                int kind = -1;
                for (int k = 0; k < TV_KINDS; k++)
                    if (str_eq(parts.v[i], KIND_NAMES[k])) kind = k;
                char *rest = colon + 1, *c2 = strchr(rest, ':');
                if (c2) *c2 = 0;
                int level = parse_level(rest);
                if (kind < 0 || level < -1) ok = false;
                else pinned[kind] = level;
            }
            strvec_free(&parts);
            if (!ok)
                *err = xasprintf("Invalid session:// detail \"%s\". Use one level (auto|omit|brief|normal|full), kind:level pairs "
                                 "with kinds user|assistant|thinking|call|result, or both, like brief,user:full.",
                                 detail);
            for (int k = 0; k < TV_KINDS && ok; k++) {
                int level = pinned[k] != -2 ? pinned[k] : k == 2 ? -2 : global;
                o->detail[k] = level >= 0 ? level : TV_AUTO;
            }
        }
    }
    if (ok && turns) {
        char *t = str_trim(turns);
        char *comma = strchr(t, ',');
        char *a = comma ? xstrndup(t, (size_t)(comma - t)) : xstrdup(t);
        const char *bpart = comma ? comma + 1 : NULL;
        if (!all_digits(a, true) || (bpart && !all_digits(bpart, true))) {
            *err = xasprintf("Invalid session:// turns \"%s\". Expected a turn or range like 3,5 or -3,-1.", turns);
            ok = false;
        } else {
            o->has_turns = true;
            o->turn_from = strtoll(a, NULL, 10);
            o->turn_to = bpart ? strtoll(bpart, NULL, 10) : o->turn_from;
        }
        free(a), free(t);
    }
    free(detail), free(budget), free(turns);
    return ok;
}
