/* tc_read.c - `read`: a file, directory, image, URL or internal resource read (omp ui/tools/read.tsx,
 * ui/transcript/read-group.tsx and their looks). Consecutive reads of files share one block. Not ported: the cards of
 * `proc://`, `cfg://` and http(s) reads (proc-read.tsx, read-url.tsx), and the group's content previews. */
#include "ui/tools/tc_files.h"

#include <ctype.h>

#include "core/fs.h"
#include "img/img.h"
#include "tools/jobtext.h"
#include "tools/outsink.h"
#include "tools/readsel.h"
#include "tui/ansi.h"
#include "tui/components.h"
#include "tui/lang.h"
#include "tui/markdown.h"
#include "tui/native/backend.h"
#include "tui/term/painters.h"

#define CARD_ROWS 12       /* rows of a collapsed content cell */
#define ERROR_GIST_CHARS 120 /* of an error's first line, in the head */
#define PEEK_FILE_LIMIT (16 * 1024 * 1024) /* larger files are not loaded for a preview */

/* ---------- targets ---------- */

/* splitPathAndSel for filesystem paths (list colons folded: `a:20:40,85:100` shows `a` + `20-40,85-100`); an
 * internal URL keeps the simplified split: trailing `:sel` where sel is a line list / raw */
static void split_path_sel(const char *raw, char **path, char **sel) {
    if (!strstr(raw, "://")) {
        read_split_path_sel(raw, path, sel);
        return;
    }
    *path = xstrdup(raw);
    *sel = NULL;
}

bool tc_read_groupable(const json_t *args) {
    const char *p = json_get_str(args, "path");
    if (!p) p = json_get_str(args, "file_path");
    if (!p) return false;
    /* internal URL schemes render full cards in omp, unless their spec is compactTranscript (help://); filesystem /
     * external targets collapse */
    static const char *internal[] = {"skill://", "rule://", "agent://", "local://", "memory://", "omp://",
                                     "proc://", "cfg://", "mcp://", "pr://", "issue://", "jobs://"};
    for (size_t i = 0; i < ARRAY_LEN(internal); i++)
        if (str_starts(p, internal[i])) return false;
    return true;
}

/* splitReadQuery: `data.json?q=.items` -> `?q=.items` (the query's start, NULL when none). URLs own their query
 * string and stay whole, as does a `?` inside a file name; READ_QUERY_RE: `?` + word chars + `=`. */
static const char *read_query_start(const char *p) {
    if (tc_is_url_like(p)) return NULL;
    bool long_path = str_starts(p, "\\\\");
    for (const char *q = strchr(p, '?'); q; q = strchr(q + 1, '?')) {
        if (q == p || (long_path && q == p + 2)) continue;
        const char *w = q + 1;
        while (isalnum((unsigned char)*w) || *w == '_') w++;
        if (w > q + 1 && *w == '=') return q;
    }
    return NULL;
}

/* displayInt: an integer sent as a number or a numeric string */
static bool display_int(const json_t *v, long long *out) {
    if (json_is_num(v)) {
        if (!v->is_int) return false;
        *out = (long long)v->u.num.i;
        return true;
    }
    const char *s = json_sv(v);
    if (!s) return false;
    char *e;
    while (isspace((unsigned char)*s)) s++;
    if (!isdigit((unsigned char)s[*s == '-'])) return false;
    *out = strtoll(s, &e, 10);
    while (isspace((unsigned char)*e)) e++;
    return !*e;
}

static const json_t *first_present(const json_t *o, const char *const *keys, size_t n) {
    for (size_t i = 0; i < n; i++) {
        const json_t *v = json_get(o, keys[i]);
        if (!json_is_null(v)) return v;
    }
    return NULL;
}

/* `:start` with `-end` (none: open) */
static char *span_suffix(long long start, bool has_end, long long end) {
    return has_end ? xasprintf(":%lld-%lld", start, end) : xasprintf(":%lld-", start);
}

/* legacyRange: the `:start-end` the foreign range arguments read translates names ("" without them, or when the
 * path's selector already holds a range) */
static char *legacy_range(const json_t *args, const char *sel) {
    if (sel) {
        strvec_t toks = str_split(sel, ":");
        bool ranged = false;
        for (size_t i = 0; i < toks.n && !ranged; i++) {
            const char *t = toks.v[i];
            ranged = isdigit((unsigned char)t[t[0] == 'L' || t[0] == '-']);
        }
        strvec_free(&toks);
        if (ranged) return xstrdup("");
    }
    static const char *const tuple_keys[] = {"view_range", "viewRange", "line_range", "lineRange", "range", "lines"};
    const json_t *rr = first_present(args, tuple_keys, ARRAY_LEN(tuple_keys));
    long long s, e, l;
    if (json_is_str(rr)) {
        char *t = str_trim(json_sv(rr));
        if (*t) {
            char *r = xasprintf(":%s", t + (*t == ':'));
            free(t);
            return r;
        }
        free(t);
    }
    if (json_is_arr(rr) && json_len(rr) >= 1 && display_int(json_at(rr, 0), &s) && s > 0) {
        bool he = json_len(rr) >= 2 ? display_int(json_at(rr, 1), &e) : (e = s, true);
        return span_suffix(s, he && e > 0, e);
    }
    if (json_is_obj(rr)) {
        static const char *const sk[] = {"start", "start_line", "startLine", "from", "offset"};
        static const char *const ek[] = {"end", "end_line", "endLine", "to"};
        bool hs = display_int(first_present(rr, sk, ARRAY_LEN(sk)), &s);
        bool he = display_int(first_present(rr, ek, ARRAY_LEN(ek)), &e);
        bool hl = !he && display_int(json_get(rr, "limit"), &l);
        if (hs || he || hl) {
            if (!hs) s = 1;
            if (he) return span_suffix(s, e != -1, e);
            return span_suffix(s, hl && l > 0, s + l - 1);
        }
    }
    static const char *const sk[] = {"start_line", "startLine", "from"};
    static const char *const ek[] = {"end_line", "endLine", "to"};
    bool hs = display_int(first_present(args, sk, ARRAY_LEN(sk)), &s);
    bool he = display_int(first_present(args, ek, ARRAY_LEN(ek)), &e);
    if (hs || he) {
        if (!hs) s = 1;
        if (he) return span_suffix(s, e != -1, e);
        bool hl = display_int(json_get(args, "limit"), &l);
        return span_suffix(s, hl && l > 0, s + l - 1);
    }
    long long o;
    bool ho = display_int(json_get(args, "offset"), &o);
    bool hl = display_int(json_get(args, "limit"), &l);
    if (!ho && !hl) return xstrdup("");
    if (ho && o < 0 && !hl) return xasprintf(":%lld", o);
    if (!ho) o = 1;
    return hl && l > 0 ? xasprintf(":%lld-%lld", o, o + l - 1) : xasprintf(":%lld", o);
}

static const char *raw_path(const json_t *args) {
    const char *p = json_get_str(args, "path");
    if (!p) p = json_get_str(args, "file_path");
    return p ? p : "";
}

/* firstSelectorLine: where a selector's first range starts; 0: it names none */
static int64_t first_line(const char *sel) {
    if (!sel) return 0;
    if (!strncasecmp(sel, "raw", 3) && (!sel[3] || sel[3] == ':')) sel += sel[3] ? 4 : 3;
    if (*sel == 'L' || *sel == 'l') sel++;
    return isdigit((unsigned char)*sel) ? strtoll(sel, NULL, 10) : 0;
}

/* readLinkPath: the file a read resolved to */
static const char *link_path(const json_t *d) {
    const char *p = json_get_str(d, "resolvedPath");
    const json_t *source = json_get(json_get_obj(d, "meta"), "source");
    if (!p) p = json_get_str(d, "displayTarget");
    return p ? p : str_eq(json_get_str(source, "type"), "path") ? json_get_str(source, "value") : NULL;
}

static const char *status_of(const tc_call_t *c) {
    if (!c->has_result || c->partial) return "pending";
    if (c->is_error) return "error";
    return json_get_obj(c->details, "suffixResolution") ? "warning" : "success";
}

/* one read's row for the looks: `{status, path, url, sel, from, conflicts}` */
static json_t *row_facts(const tc_call_t *c) {
    const json_t *sr = json_get_obj(c->details, "suffixResolution");
    json_t *row = json_obj();
    char *path, *sel;
    split_path_sel(raw_path(c->args), &path, &sel);
    if (json_get_str(sr, "to")) {
        free(path);
        path = xstrdup(json_get_str(sr, "to"));
    }
    /* `?q=…` queries read like selectors, after the path */
    const char *query = read_query_start(path);
    char *legacy = legacy_range(c->args, sel), *file = query ? xstrndup(path, (size_t)(query - path)) : xstrdup(path);
    char *selectors = xasprintf("%s%s%s%s", query ? query : "", sel ? ":" : "", sel ? sel : "", legacy);
    json_set_str(row, "status", status_of(c));
    if (tc_is_url_like(file)) json_set_str(row, "url", file);
    json_set(row, "path", json_str_own(tc_shorten_path(file)));
    if (*selectors) json_set_str(row, "sel", selectors);
    if (json_get_str(sr, "from")) json_set(row, "from", json_str_own(tc_shorten_path(json_get_str(sr, "from"))));
    if (json_get_int(c->details, "conflictCount", 0) > 0) json_set_int(row, "conflicts", json_get_int(c->details, "conflictCount", 0));
    free(selectors);
    free(file);
    free(legacy);
    free(path);
    free(sel);
    return row;
}

static char *conflicts_text(int64_t n) { return xasprintf("%lld conflict%s", (long long)n, n == 1 ? "" : "s"); }

static json_t *conflicts_badge(int64_t n) {
    json_t *badges = json_arr(), *b = json_obj();
    json_set(b, "text", json_str_own(conflicts_text(n)));
    json_set_str(b, "tone", "warning");
    json_push(badges, b);
    return badges;
}

/* `— <first line>` of a failure, as head meta; *more: the message says more than that */
static json_t *error_gist(const char *message, bool *more) {
    char *first = xstrndup(message, strcspn(message, "\n")), *line = str_trim(first), *gist = job_truncate(line, ERROR_GIST_CHARS);
    char *shown = xasprintf("\xe2\x80\x94 %s", gist);
    json_t *spans = json_arr();
    json_push(spans, tc_span(shown, "muted"));
    *more = strcmp(gist, message) != 0;
    free(shown);
    free(gist);
    free(line);
    free(first);
    return spans;
}

/* a failed read's message without its `Error:` */
static char *error_text(const json_t *content, const char *fallback) {
    char *raw = tc_result_text(content), *plain = pt_sanitize(str_starts(raw, "Error:") ? raw + 6 : raw), *t = str_trim(plain);
    free(plain);
    free(raw);
    if (*t) return t;
    free(t);
    return xstrdup(fallback);
}

/* ---------- one read ---------- */

/* isMarkdown: Markdown content, unless the call reads `raw` (the arg, or a `:raw` chunk of a filesystem path's selector;
 * splitTarget keeps an internal URL's selector inside its path, so `skill://x:raw` still draws as Markdown) */
static bool read_result_is_markdown(const tc_call_t *c, const char *raw) {
    if (!str_eq(json_get_str(c->details, "contentType"), "text/markdown") || json_get_bool(c->args, "raw", false)) return false;
    char *path = NULL, *sel = NULL;
    split_path_sel(raw, &path, &sel);
    free(path);
    if (!sel) return true;
    strvec_t chunks = str_split(sel, ":");
    free(sel);
    bool rawsel = false;
    for (size_t i = 0; i < chunks.n; i++)
        if (!strcasecmp(chunks.v[i], "raw")) rawsel = true;
    strvec_free(&chunks);
    return !rawsel;
}

static void read_head(const tc_call_t *c, tc_view_t *v) {
    const json_t *d = c->details, *sr = json_get_obj(d, "suffixResolution"), *summary = json_get_obj(d, "summary");
    char *path, *sel;
    split_path_sel(raw_path(c->args), &path, &sel);
    char *shown = tc_shorten_path(json_get_str(sr, "to") ? json_get_str(sr, "to") : path), *legacy = legacy_range(c->args, sel);
    char *target = xasprintf("%s%s%s%s", shown, sel ? ":" : "", sel ? sel : "", legacy), *href = tc_file_href(link_path(d));
    json_set_str(tc_view_head(v), "title", "Read");
    tc_head_str(v, "target", *target ? target : PT_ELLIPSIS);
    json_set_str(v->head, "targetKind", "path");
    json_set(v->head, "meta", json_arr());
    if (href) json_set_str(v->head, "href", href);
    if (json_get_str(sr, "from")) {
        char *from = tc_shorten_path(json_get_str(sr, "from")), *t = xasprintf("corrected from %s", from);
        tc_head_meta(v, t);
        free(t);
        free(from);
    }
    if (summary) {
        int64_t n = json_get_int(summary, "elidedSpans", 0);
        char *t = xasprintf("summary: %lld elided span%s", (long long)n, n == 1 ? "" : "s");
        tc_head_meta(v, t);
        free(t);
    }
    int64_t conflicts = json_get_int(d, "conflictCount", 0);
    if (conflicts > 0) json_set(v->head, "badges", conflicts_badge(conflicts));
    free(href);
    free(target);
    free(legacy);
    free(shown);
    free(path);
    free(sel);
}

/* what the read returned: details.displayContent, else the text without its output notice and the in-body
 * `[N more lines in … to continue]` continuation */
static char *content_of(const tc_call_t *c) {
    const char *shown = json_get_str(json_get_obj(c->details, "displayContent"), "text");
    if (shown) return xstrdup(shown);
    char *all = tc_text_of(c->content), *text = out_strip_notice(all, json_get_obj(c->details, "meta")), *nt = NULL;
    free(all);
    for (char *p = strstr(text, "\n["); p; p = strstr(p + 2, "\n[")) nt = p;
    if (nt && strstr(nt, " more lines in ") && str_ends(nt, " to continue]")) {
        *nt = 0;
        size_t l = strlen(text);
        while (l && text[l - 1] == '\n') text[--l] = 0;
    }
    return text;
}

static void present_error(const tc_call_t *c, tc_view_t *v) {
    char *message = error_text(c->content, "failed"), *first = tc_text_of(c->content);
    bool more;
    json_push(json_get_arr(v->head, "meta"), error_gist(message, &more));
    if (more) tc_view_add(v, tc_error_node(message));
    v->tone = "error";
    json_set_str(v->term, "text", first);
    free(first);
    free(message);
}

static bool read_present(const tc_call_t *c, tc_view_t *v) {
    const char *raw = raw_path(c->args);
    json_t *term = tc_view_term(v);
    read_head(c, v);
    json_set_str(term, "look", "read");
    json_set(term, "row", row_facts(c));
    if (!c->has_result || c->partial) return true;
    /* files draw as a row whatever they return; only an internal URL's content, and any Markdown, gets a card */
    const json_t *d = c->details, *dc = json_get_obj(d, "displayContent");
    bool md = read_result_is_markdown(c, raw), own = str_starts(raw, "proc://") || !strncasecmp(raw, "cfg:/", 5);
    if (!own && tc_path_arg(c->args) && (!tc_read_groupable(c->args) || (md && !c->is_error))) {
        json_set_str(term, "card", c->is_error ? "error" : md ? "markdown" : "code");
        json_set_str(term, "raw", raw);
    }
    if (c->is_error) {
        present_error(c, v);
        return true;
    }
    char *path, *sel, *text = content_of(c);
    split_path_sel(raw, &path, &sel);
    if (md) {
        tc_view_add(v, tc_keyed(tc_text_node("md", text), "content", NULL));
    } else {
        static const char *const START[] = {"offset", "start_line", "startLine", "from"};
        const json_t *nums = json_get_arr(dc, "lineNumbers"), *arg = first_present(c->args, START, ARRAY_LEN(START));
        long long start = json_get_int(dc, "startLine", 0);
        if (!start) start = first_line(sel);
        if (!start && !display_int(arg, &start)) start = 1;
        tui_node_t *code = tc_numbered_code(text, start, nums, path);
        if (code && tui_native_rendering()) tui_node_set_bool(code, "wrap", true);
        if (code) tc_text_source(code, text);
        else json_set_str(term, "text", text);
        tc_view_add(v, code);
        if (nums) json_set(term, "nums", json_clone(nums));
        else if (json_get_int(dc, "startLine", 0)) json_set_int(term, "start", json_get_int(dc, "startLine", 0));
    }
    const char *resolved = json_get_str(d, "resolvedPath");
    const json_t *meta = json_get_obj(d, "meta");
    strvec_t notes = {0};
    if (resolved) {
        char *p = tc_shorten_path(resolved);
        json_set_str(term, "resolved", p);
        /* omc's details name the file of every read; the foot tells only what the asked path does not */
        char *asked = path_abs(path, c->cwd);
        if (json_get_bool(d, "isDirectory", false) || !str_eq(asked, resolved)) strvec_push_own(&notes, xasprintf("resolved %s", p));
        free(asked);
        free(p);
    }
    char *warning = json_get_obj(meta, "truncation") ? out_format_warning(meta) : NULL;
    if (warning) json_set(term, "warning", json_str_own(warning));
    tc_view_add(v, tc_notes_foot(&notes, meta));
    if (json_get_obj(d, "suffixResolution")) v->tone = "warning";
    free(text);
    free(path);
    free(sel);
    return true;
}

/* ---------- a run of reads ---------- */

/* one displayed target of a read: a path with at most one selector */
typedef struct {
    size_t call;
    char *base, *sel, *link; /* sel, link: NULL for none */
} target_t;
/* one row: a target, or a file's targets merged */
typedef struct {
    char *path, *sel, *link; /* as shown */
    const char *status, *from;
    int64_t conflicts;
    size_t failed; /* the call of its error */
    const json_t *peek;
} read_row_t;
typedef VEC(target_t) targets_t;
typedef VEC(read_row_t) read_rows_t;

static bool range_list(const char *s) {
    bool digits = false;
    for (; *s; s++) {
        if (isdigit((unsigned char)*s)) digits = true;
        else if (!strchr("-+, ", *s)) return false;
    }
    return digits;
}

/* selectorParts: a range list split into one selector each, `raw` kept on every part */
static void add_target(targets_t *out, size_t call, const char *spec, const char *link) {
    char *path, *sel;
    split_path_sel(spec, &path, &sel);
    char *colon = sel ? strchr(sel, ':') : NULL;
    const char *list = sel, *raw = NULL;
    bool raw_first = false;
    if (colon && !strchr(colon + 1, ':')) {
        *colon = 0;
        if (range_list(sel)) raw = colon + 1;
        else if (range_list(colon + 1)) raw = sel, list = colon + 1, raw_first = true;
        else *colon = ':';
    }
    if (!link && path_is_absolute(path)) link = path;
    if (sel && range_list(list) && strchr(list, ',')) {
        strvec_t parts = str_split(list, ",");
        for (size_t i = 0; i < parts.n; i++) {
            char *p = str_trim(parts.v[i]);
            if (*p) {
                char *one = !raw ? xstrdup(p) : raw_first ? xasprintf("%s:%s", raw, p) : xasprintf("%s:%s", p, raw);
                vec_push(out, ((target_t){call, xstrdup(path), one, link ? xstrdup(link) : NULL}));
            }
            free(p);
        }
        strvec_free(&parts);
    } else {
        if (raw) *colon = ':';
        vec_push(out, ((target_t){call, xstrdup(path), sel ? xstrdup(sel) : NULL, link ? xstrdup(link) : NULL}));
    }
    free(path);
    free(sel);
}

/* pathSpecs: the paths a multi-target read names (`a.ts:1-5,b.ts:3`), only when every part has a selector */
static void path_specs(const char *raw, strvec_t *out) {
    char *text = str_trim(raw);
    int depth = 0;
    size_t start = 0, n = strlen(text);
    for (size_t i = 0; i < n && !tc_is_url_like(text); i++) {
        char ch = text[i];
        if (ch == '\\') i++;
        else if (ch == '{') depth++;
        else if (ch == '}') depth = MAX(0, depth - 1);
        else if (depth == 0 && (ch == ',' || ch == ';')) {
            if (ch == ',') { /* a comma inside the part's line selector continues it */
                size_t next = i + 1 + strcspn(text + i + 1, ",;");
                char *part = xstrndup(text + start, next - start), *path, *sel;
                split_path_sel(part, &path, &sel);
                bool inside = sel && strlen(path) < i - start;
                free(path), free(sel), free(part);
                if (inside) continue;
            }
            strvec_push_own(out, xstrndup(text + start, i - start));
            start = i + 1;
        }
    }
    strvec_push(out, text + start);
    free(text);
    size_t kept = 0;
    bool all = true;
    for (size_t i = 0; i < out->n; i++) {
        char *t = str_trim(out->v[i]), *path, *sel;
        free(out->v[i]);
        if (!*t) {
            free(t);
            continue;
        }
        split_path_sel(t, &path, &sel);
        all = all && sel;
        free(path), free(sel);
        out->v[kept++] = t;
    }
    out->n = kept;
    if (kept > 1 && all) return;
    strvec_free(out);
    strvec_push(out, raw);
}

static void call_targets(const tc_call_t *c, size_t call, targets_t *out) {
    const json_t *d = c->details, *shown = json_get_arr(d, "displayReadTargets"), *t;
    const char *to = json_get_str(json_get_obj(d, "suffixResolution"), "to");
    size_t before = out->n;
    if (!to) json_arr_foreach(shown, i, t) if (json_is_str(t) && *json_sv(t))
        add_target(out, call, json_sv(t), json_sv(json_at(json_get_arr(d, "displayReadTargetLinks"), i)));
    if (out->n > before) return;
    char *path, *sel;
    split_path_sel(raw_path(c->args), &path, &sel);
    char *full = to ? xasprintf("%s%s%s", to, sel ? ":" : "", sel ? sel : "") : xstrdup(raw_path(c->args));
    strvec_t specs = {0};
    path_specs(full, &specs);
    const char *link = specs.n == 1 ? link_path(d) : NULL;
    for (size_t i = 0; i < specs.n; i++) add_target(out, call, specs.v[i], link);
    strvec_free(&specs);
    free(full);
    free(path);
    free(sel);
}

/* `a,b,c`, or `first,second,…,last` past three */
static char *merged_selectors(const strvec_t *sels) {
    return sels->n <= 3 ? strvec_join(sels, ",") : xasprintf("%s,%s," PT_ELLIPSIS ",%s", sels->v[0], sels->v[1], sels->v[sels->n - 1]);
}

static int status_rank(const char *s) { return str_eq(s, "error") ? 3 : str_eq(s, "warning") ? 2 : str_eq(s, "pending") ? 1 : 0; }

/* summaryRows: a row per target, those of one file with selectors sharing one */
static void group_rows(const tc_call_t *calls, size_t n, read_rows_t *rows) {
    targets_t targets = {0};
    for (size_t i = 0; i < n; i++) call_targets(&calls[i], i, &targets);
    for (size_t i = 0; i < targets.n; i++) {
        target_t *t = &targets.v[i];
        if (!t->base) continue; /* in an earlier row */
        strvec_t sels = {0};
        read_row_t row = {.path = tc_shorten_path(t->base), .status = "success"};
        bool merges = t->sel && *t->base;
        for (size_t k = i; k < targets.n; k++) {
            target_t *o = &targets.v[k];
            if (k != i && (!merges || !o->base || !o->sel || strcmp(o->base, t->base) != 0)) continue;
            const tc_call_t *c = &calls[o->call];
            const char *status = status_of(c), *from = json_get_str(json_get_obj(c->details, "suffixResolution"), "from");
            if (status_rank(status) > status_rank(row.status)) row.status = status, row.failed = o->call;
            if (!row.from) row.from = from;
            if (!row.link && o->link) row.link = xstrdup(o->link);
            if (!row.peek && !c->is_error) row.peek = c->peek;
            row.conflicts = MAX(row.conflicts, json_get_int(c->details, "conflictCount", 0));
            if (o->sel) strvec_push(&sels, o->sel);
            if (k != i) {
                free(o->base);
                o->base = NULL;
            }
        }
        if (sels.n) row.sel = merged_selectors(&sels);
        strvec_free(&sels);
        vec_push(rows, row);
        free(t->base);
        t->base = NULL;
    }
    for (size_t i = 0; i < targets.n; i++) {
        free(targets.v[i].sel);
        free(targets.v[i].link);
    }
    vec_free(&targets);
}

static void rows_free(read_rows_t *rows) {
    for (size_t i = 0; i < rows->n; i++) {
        free(rows->v[i].path);
        free(rows->v[i].sel);
        free(rows->v[i].link);
    }
    vec_free(rows);
}

static char *row_href(const read_row_t *r) {
    char *href = tc_file_href(r->link);
    if (href) return href;
    if (!strncasecmp(r->path, "www.", 4)) return xasprintf("https://%s", r->path);
    return !strncasecmp(r->path, "http://", 7) || !strncasecmp(r->path, "https://", 8) ? xstrdup(r->path) : NULL;
}

/* a file of several: its icon, path and selectors, then what is wrong with it */
static tui_node_t *file_row(const read_row_t *r, const tc_call_t *calls) {
    char *href = row_href(r), *key = xasprintf("%s%s%s", r->path, r->sel ? ":" : "", r->sel ? r->sel : ""), *error = NULL;
    const char *tone = str_eq(r->status, "success") ? NULL : r->status;
    if (str_eq(r->status, "error")) error = error_text(calls[r->failed].content, "Read failed");
    tui_node_t *row = tc_path_row(key, *r->path ? r->path : PT_ELLIPSIS, href, NULL, NULL);
    tui_node_t *icon = tui_node_at(row, 0), *text = tui_node_at(row, 1);
    if (tone) {
        tui_node_set_str(row, "tone", tone);
        tui_node_set_str(icon, "tone", tone);
    }
    if (error) {
        tui_node_set_str(icon, "name", "x-circle");
        tui_node_set_str(text, "title", error);
    }
    if (r->sel) {
        json_t *spans = json_clone(pt_prop(text, "spans"));
        char *sel = xasprintf(":%s", r->sel);
        json_push(spans, tc_span(sel, "muted"));
        tui_node_set(text, "spans", spans);
        free(sel);
    }
    if (r->peek) tui_node_set(row, "hovercard", json_clone(r->peek));
    if (r->conflicts) {
        tui_node_t *badge = tui_node_new("badge");
        tui_node_set(badge, "text", json_str_own(conflicts_text(r->conflicts)));
        tui_node_add(row, badge);
    }
    json_t *spans = NULL;
    if (error) {
        char *t = xasprintf("\xe2\x80\x94 %.*s", (int)strcspn(error, "\n"), error);
        json_push(spans = json_arr(), tc_span(t, "error"));
        free(t);
    } else if (r->from) {
        char *from = tc_shorten_path(r->from), *t = xasprintf("corrected from %s", from);
        json_push(spans = json_arr(), tc_span(t, "muted"));
        free(t);
        free(from);
    }
    if (spans) {
        tui_node_t *detail = tc_spans_node(spans, NULL);
        tui_node_set_int(detail, "lines", 1);
        tui_node_set_str(detail, "truncate", "end");
        tui_node_set_int(detail, "shrink", 1);
        tui_node_add(row, detail);
    }
    free(error);
    free(key);
    free(href);
    return row;
}

/* the head of one file: its path, its notes and, for a failure, the message */
static void one_file(const read_row_t *r, const tc_call_t *calls, json_t *props, tui_node_t *n) {
    char *target = xasprintf("%s%s%s", r->path, r->sel ? ":" : "", r->sel ? r->sel : ""), *href = row_href(r);
    json_t *meta = json_arr();
    if (*r->path) json_set(props, "target", json_str_own(pt_sanitize(target)));
    if (href) json_set_str(props, "href", href);
    if (r->peek) json_set(props, "hovercard", json_clone(r->peek));
    if (r->from) {
        char *from = tc_shorten_path(r->from);
        json_push(meta, json_str_own(xasprintf("corrected from %s", from)));
        free(from);
    }
    if (r->conflicts) json_set(props, "badges", conflicts_badge(r->conflicts));
    if (str_eq(r->status, "error")) {
        char *message = error_text(calls[r->failed].content, "Read failed");
        bool more;
        json_push(meta, error_gist(message, &more));
        if (more) {
            json_t *spans = json_arr();
            json_push(spans, tc_span(message, "error"));
            tui_node_add(n, tc_keyed(tc_spans_node(spans, "word"), NULL, "omp.tool.error"));
        }
        free(message);
    }
    if (json_len(meta)) json_set(props, "meta", meta);
    else json_free(meta);
    free(href);
    free(target);
}

/* reads as one inline `tool`: `Read path:13-36`, or `Read a.ts, b.rs` over a row per file (groupView) */
static tui_node_t *group_node(const tc_call_t *calls, size_t n) {
    tui_node_t *node = tui_node_new("tool");
    json_t *props = json_obj(), *term = json_obj(), *reads = json_arr();
    read_rows_t rows = {0};
    group_rows(calls, n, &rows);
    int rank = 0;
    bool open = false;
    for (size_t i = 0; i < n; i++) {
        json_push(reads, row_facts(&calls[i]));
        rank = MAX(rank, status_rank(status_of(&calls[i])));
        open |= calls[i].expanded;
    }
    /* a corrected path is no reason to mark the group */
    for (size_t i = 0; rank == 2 && i < n; i++)
        if (str_eq(status_of(&calls[i]), "pending")) rank = 1;
    json_set_str(props, "name", "read");
    json_set_str(props, "title", "Read");
    json_set_str(props, "status", rank == 3 ? "error" : rank == 1 ? "running" : "done");
    json_set_str(props, "frame", "inline");
    json_set_str(props, "role", "omp.tool.read");
    json_set_str(props, "target", PT_ELLIPSIS);
    json_set_str(props, "targetKind", rows.n > 1 ? "text" : "path");
    if (n && calls[0].called_at) json_set_int(props, "at", calls[0].called_at);
    if (rank == 3) json_set_str(props, "tone", "error");
    if (rows.n > 1) {
        strvec_t paths = {0};
        for (size_t i = 0; i < rows.n; i++) {
            strvec_push(&paths, rows.v[i].path);
            tui_node_add(node, file_row(&rows.v[i], calls));
        }
        char *names = tc_file_names(&paths);
        json_set(props, "target", json_str_own(pt_sanitize(names)));
        free(names);
        strvec_free(&paths);
    } else if (rows.n == 1) {
        one_file(&rows.v[0], calls, props, node);
    }
    /* only a failure's whole message folds */
    bool folds = rows.n == 1 && tui_node_count(node) > 0;
    json_set_bool(props, "collapsible", folds);
    if (folds) {
        json_set_bool(props, "collapsed", !open);
        json_set(props, "preview", tc_preview_lines(1000));
    }
    json_set_str(term, "look", "read-group");
    json_set(term, "reads", reads);
    json_set(props, "term", term);
    tui_node_set_props(node, props);
    rows_free(&rows);
    return node;
}

/* a read as its recent-activity row (`display.toolActivity: concise`) */
static tui_node_t *concise_node(const tc_call_t *c) {
    tui_node_t *n = group_node(c, 1);
    json_t *props = json_clone(tui_node_props(n)), *term = json_get(props, "term");
    json_set_bool(props, "collapsible", true);
    json_set_bool(props, "collapsed", true);
    json_set_str(props, "preview", "none");
    json_set_str(term, "compact", "concise");
    json_set_str(term, "summary", c->concise);
    json_set_int(term, "at", c->called_at);
    if (c->is_error) json_set_bool(term, "error", true);
    tui_node_set_props(n, props);
    char *key = xasprintf("c%s", c->id ? c->id : "");
    tui_node_set_key(n, key);
    free(key);
    return n;
}

tui_node_t *tc_describe_reads(const tc_call_t *calls, size_t n) {
    tc_presenter_for(NULL); /* registers the look: a group may be the first card there is */
    size_t concise = 0;
    for (size_t i = 0; i < n; i++) concise += calls[i].concise != NULL;
    if (!concise) return group_node(calls, n);
    /* the reads the user unfolded draw as one group, at the first one's place */
    tui_node_t *col = tc_keyed(tui_node_new("col"), NULL, "omp.tool.read");
    if (calls[0].called_at) tui_node_set_int(col, "at", calls[0].called_at);
    tc_call_t *full = xcalloc(n, sizeof *full);
    size_t nfull = 0;
    for (size_t i = 0; i < n; i++)
        if (!calls[i].concise) full[nfull++] = calls[i];
    bool drawn = false;
    for (size_t i = 0; i < n; i++) {
        if (calls[i].concise) tui_node_add(col, concise_node(&calls[i]));
        else if (!drawn) drawn = true, tui_node_add(col, tc_keyed(group_node(full, nfull), "full", NULL));
    }
    free(full);
    return col;
}

/* fileLook: the bytes of an image file; NULL for other files, missing or oversized ones */
static uint8_t *image_file(const char *file, size_t *n, img_meta_t *m) {
    static const char *const TYPES[] = {".png", ".jpg", ".jpeg", ".gif", ".webp"};
    const char *dot = file ? strrchr(file, '.') : NULL;
    bool known = false;
    for (size_t i = 0; dot && i < ARRAY_LEN(TYPES); i++) known |= !strcasecmp(dot, TYPES[i]);
    uint8_t *bytes = known && fs_size(file) <= PEEK_FILE_LIMIT ? (uint8_t *)fs_read(file, n) : NULL;
    if (bytes && img_sniff(bytes, *n, m)) return bytes;
    free(bytes);
    return NULL;
}

/* `{k, p, c}` */
static json_t *prop_node(const char *kind, json_t *props) {
    json_t *n = json_obj();
    json_set_str(n, "k", kind);
    json_set(n, "p", props);
    return n;
}

/* readPeek: the picture a read returned, from the file it read, else its pixels, its path under it */
json_t *tc_read_peek(const json_t *content, const json_t *details) {
    const char *file = json_get_str(details, "mediaPath"), *mime = NULL;
    const json_t *image = NULL, *blk;
    size_t n = 0;
    img_meta_t m = {0};
    uint8_t *bytes = image_file(file, &n, &m);
    if (bytes) {
        mime = img_fmt_mime(m.fmt);
    } else {
        json_arr_foreach(content, i, blk) if (!image && str_eq(json_get_str(blk, "type"), "image") && json_get_str(blk, "data") &&
                                              json_get_str(blk, "mimeType")) image = blk;
        if (!image) return NULL;
        mime = json_get_str(image, "mimeType");
        bytes = base64_decode(json_get_str(image, "data"), strlen(json_get_str(image, "data")), &n);
        if (!bytes) return NULL;
        if (!img_sniff(bytes, n, &m)) m = (img_meta_t){0};
    }
    const char *name = file ? path_basename(file) : "Image";
    char id[65], *path = file ? tc_shorten_path(file) : xstrdup(name);
    tsp_blob_register(bytes, n, mime, id);
    free(bytes);
    json_t *role = json_obj(), *pic = json_obj(), *text = json_obj(), *kids = json_arr();
    json_set_str(role, "role", "omp.reads.peek");
    json_set_str(pic, "blob", id);
    if (m.w > 0 && m.h > 0) {
        json_set_int(pic, "w", m.w);
        json_set_int(pic, "h", m.h);
    }
    json_set(pic, "alt", json_str_own(pt_sanitize(name)));
    json_set(text, "text", json_str_own(pt_sanitize(path)));
    json_set_str(text, "truncate", "middle");
    json_push(kids, prop_node("image", pic));
    json_push(kids, prop_node("text", text));
    json_t *card = prop_node("col", role);
    json_set(card, "c", kids);
    free(path);
    return card;
}

/* ---------- looks ---------- */

static char *status_glyph(const char *status) {
    return tc_status_icon(str_eq(status, "pending")   ? TC_ST_PENDING
                          : str_eq(status, "error")   ? TC_ST_ERROR
                          : str_eq(status, "warning") ? TC_ST_WARNING
                                                      : TC_ST_SUCCESS, -1);
}

/* readPath: the single head and the tree rows paint a read's path alike: dim directory, the name in the file color
 * (a URL whole), muted selectors, then the notes (omp 3f9cb363cf) */
static char *path_text(const json_t *row) {
    const char *path = json_get_str(row, "path"), *url = json_get_str(row, "url"), *sel = json_get_str(row, "sel"), *from = json_get_str(row, "from");
    int64_t conflicts = json_get_int(row, "conflicts", 0);
    sb_t b = SB_INIT;
    if (!*path) {
        tc_fg_sb(&b, TUI_TC_TOOL_OUTPUT, PT_ELLIPSIS);
    } else if (url) { /* a transcript's URL stays clickable */
        char *name = tc_fg(TC_FILE_NAME_COLOR, path), *linked = tc_url_hyperlink_always(url, name);
        sb_append(&b, linked);
        free(linked);
        free(name);
    } else {
        char *styled = tc_styled_path(path);
        sb_append(&b, styled);
        free(styled);
    }
    if (sel) tc_fg_sb(&b, TUI_TC_MUTED, sel);
    if (from) {
        char *t = xasprintf(" (corrected from %s)", from);
        tc_fg_sb(&b, TUI_TC_DIM, t);
        free(t);
    }
    if (conflicts > 0) {
        char *n = conflicts_text(conflicts), *t = xasprintf("(%s %s)", tc_sym("status.warning"), n);
        sb_putc(&b, ' ');
        tc_fg_sb(&b, TUI_TC_WARNING, t);
        free(t);
        free(n);
    }
    return sb_detach(&b);
}

/* `prefix` and the wrapped text hanging under its start (omp fa91f73125) */
static void hanging(const char *prefix, const char *text, int width, strvec_t *out) {
    char *hang = xasprintf("%*s", tui_visible_width(prefix), ""), *t = tc_trim_end(text);
    tc_wrap_prefixed(prefix, hang, t, width, out);
    free(t);
    free(hang);
}

/* ` ✔ Read path` with the standard prose inset (terminalPaddingX: tui.tight drops it) */
static void single_row(tui_paint_t *cx, const json_t *row, strvec_t *out) {
    char *glyph = status_glyph(json_get_str(row, "status")), *path = path_text(row), *bold = tc_bold("Read");
    hanging(pt_fmt(cx, "%*s%s ", tui_padding_x(1), "", glyph), pt_fmt(cx, "%s %s", pt_fg(cx, TUI_TC_TOOL_TITLE, bold), path), tui_paint_width(cx), out);
    free(bold);
    free(path);
    free(glyph);
}

/* ` • Read (N)` over a tree of reads, two cells further in (omp dd7aaca546) */
static void paint_read_group(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const json_t *reads = tc_look_term(n, "reads"), *row;
    size_t count = json_len(reads);
    int width = tui_paint_width(cx), pad = tui_padding_x(1);
    if (count == 1) {
        single_row(cx, json_at(reads, 0), &out->rows);
        return;
    }
    char *bold = tc_bold("Read");
    const char *title = pt_fg(cx, TUI_TC_TOOL_TITLE, bold), *vertical = tc_sym("tree.vertical");
    hanging(pt_fmt(cx, "%*s%s ", pad, "", tc_sym("format.bullet")),
            count ? pt_fmt(cx, "%s%s", title, pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, " (%zu)", count))) : title, width, &out->rows);
    free(bold);
    json_arr_foreach(reads, i, row) {
        bool end = i + 1 == count, ok = str_eq(json_get_str(row, "status"), "success");
        const char *connector = tc_sym(end ? "tree.last" : "tree.branch");
        int cw = tui_visible_width(connector), vw = tui_visible_width(vertical);
        const char *prefix = pt_fmt(cx, "%*s  %s ", pad, "", pt_fg(cx, TUI_TC_DIM, connector));
        const char *cont = end ? pt_fmt(cx, "%*s  %*s ", pad, "", cw, "") : pt_fmt(cx, "%*s  %s%*s ", pad, "", vertical, MAX(0, cw - vw), "");
        char *glyph = ok ? xstrdup("") : status_glyph(json_get_str(row, "status")), *path = path_text(row);
        char *line = tc_trim_end(pt_fmt(cx, "%s%s%s", glyph, ok ? "" : " ", path));
        tc_wrap_prefixed(prefix, cont, line, width, &out->rows);
        free(line);
        free(path);
        free(glyph);
    }
}

/* a dim `… N more lines ⟦Ctrl+O: Expand⟧` */
static const char *more_lines(tui_paint_t *cx, int indent, size_t hidden, bool styled_hint) {
    char *more = tc_more_items((int64_t)hidden, "line"), *hint = tc_expand_hint(), *plain = styled_hint ? xstrdup(hint) : tui_strip_ansi(hint);
    const char *row = pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "%*s%s %s", indent, "", more, plain));
    free(plain);
    free(hint);
    free(more);
    return row;
}

/* renderMarkdownCell: the Markdown wraps at the block's inner width */
static void markdown_rows(tui_paint_t *cx, const char *text, bool expanded, int width, strvec_t *rows) {
    if (!text[strspn(text, " \t\r\n\v\f")]) return;
    tui_md_opts_t mo;
    tui_md_opts_default(&mo);
    strvec_t all = {0};
    tui_md_render(text, MAX(20, width), &mo, &all);
    size_t shown = expanded ? all.n : MIN(all.n, (size_t)CARD_ROWS);
    for (size_t i = 0; i < shown; i++) strvec_push(rows, all.v[i]);
    if (all.n > shown) strvec_push(rows, more_lines(cx, 0, all.n - shown, false));
    strvec_free(&all);
}

/* renderCodeCell: highlighted by the path's language, a dim `N ` gutter when the read reported line numbers */
static void code_rows(tui_node_t *n, tui_paint_t *cx, const char *text, bool expanded, int width, strvec_t *rows) {
    char *path, *sel, *norm = tc_replace_tabs(text);
    /* an internal URL keeps its `:sel` inside the path, so `skill://x/run.py:2-3` has no language */
    split_path_sel(json_sv(tc_look_term(n, "raw")), &path, &sel);
    const json_t *nums = tc_look_term(n, "nums"), *from = tc_look_term(n, "start");
    int64_t start = json_is_num(from) ? json_d2i(from->u.num.d) : 0, top = 0;
    strvec_t lines = {0}, hl = {0};
    tc_split_lines(norm, &lines);
    size_t shown = expanded ? lines.n : MIN(lines.n, (size_t)CARD_ROWS);
    strvec_t head = {.v = lines.v, .n = shown};
    char *visible = strvec_join(&head, "\n");
    tc_highlight(visible, tui_lang_from_path(path), &hl);
#define LINE_NO(i) (nums ? (json_is_num(json_at(nums, i)) ? json_d2i(json_at(nums, i)->u.num.d) : 0) : start ? start + (int64_t)(i) : 0)
    for (size_t i = 0; i < shown; i++) top = MAX(top, LINE_NO(i));
    int digits = top > 0 ? MAX(2, snprintf(NULL, 0, "%lld", (long long)top)) : 0, gutter = digits ? digits + 1 : 0;
    for (size_t i = 0; i < hl.n; i++) {
        if (!gutter) {
            strvec_push(rows, hl.v[i]);
            continue;
        }
        int64_t no = LINE_NO(i);
        const char *mark = pt_fg(cx, TUI_TC_DIM, no > 0 ? pt_fmt(cx, "%*lld ", digits, (long long)no) : pt_fmt(cx, "%*s ", digits, ""));
        size_t before = rows->n;
        tc_wrap_prefixed(mark, pt_spaces(cx, gutter), hl.v[i], width, rows);
        if (rows->n == before) strvec_push(rows, mark);
    }
#undef LINE_NO
    if (lines.n > shown) strvec_push(rows, more_lines(cx, gutter, lines.n - shown, true));
    free(visible);
    strvec_free(&hl);
    strvec_free(&lines);
    free(norm);
    free(path);
    free(sel);
}

static void paint_read_error(tui_node_t *n, tui_paint_t *cx, const char *title, tui_block_t *out) {
    const char *m = json_sv(tc_look_term(n, "text"));
    if (!m || !*m) m = "Unknown error";
    if (str_starts(m, "Error:")) m += 6 + strspn(m + 6, " \t");
    tc_status_line_t sl = {.icon = TC_ST_ERROR, .spinner = -1, .title = title, .title_slot = -1};
    char *header = tc_status_line(&sl);
    tc_section_t sec = {0};
    strvec_t lines = {0};
    tc_split_lines(m, &lines);
    for (size_t i = 0; i < lines.n; i++) {
        char *l = tc_sanitize_line(lines.v[i]);
        strvec_push(&sec.lines, pt_fg(cx, TUI_TC_ERROR, l));
        free(l);
    }
    tc_block_t blk = {.header = header, .state = TC_STATE_ERROR, .sections = &sec, .nsections = 1, .width = tui_paint_width(cx),
                      .pad_left = -1, .pad_right = -1, .border_slot = -1};
    tc_output_block(&blk, &out->rows);
    strvec_free(&lines);
    strvec_free(&sec.lines);
    free(header);
}

/* A file is a row; an internal URL's content, and Markdown, a framed cell with the resolved path and the truncation
 * warning in its Output section. */
static void paint_read(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *card = json_sv(tc_look_term(n, "card"));
    if (!card) {
        single_row(cx, tc_look_term(n, "row"), &out->rows);
        return;
    }
    char *shown = tc_shorten_path(json_sv(tc_look_term(n, "raw")));
    const char *title = pt_fmt(cx, "Read %s", shown);
    free(shown);
    if (!strcmp(card, "error")) {
        paint_read_error(n, cx, title, out);
        return;
    }
    int width = tui_paint_width(cx), inner = tc_block_content_width(width, -1, -1);
    bool md = !strcmp(card, "markdown"), expanded = tc_look_expanded(n);
    const tui_node_t *body = tc_look_count(n) ? tc_look_at(n, 0) : NULL;
    const char *none = json_sv(tc_look_term(n, "text")), *text = none ? none : body ? tc_look_text(body) : "";
    tc_section_t secs[2] = {0};
    if (md) markdown_rows(cx, text, expanded, inner, &secs[0].lines);
    else code_rows(n, cx, text, expanded, inner, &secs[0].lines);
    const char *left = tc_sym("format.bracketLeft"), *right = tc_sym("format.bracketRight");
    const char *resolved = json_sv(tc_look_term(n, "resolved")), *warning = json_sv(tc_look_term(n, "warning"));
    if (resolved) strvec_push(&secs[1].lines, pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "%sResolved path: %s%s", left, resolved, right)));
    if (warning) strvec_push(&secs[1].lines, pt_fg(cx, TUI_TC_WARNING, pt_fmt(cx, "%s%s%s", left, warning, right)));
    secs[1].label = pt_fg(cx, TUI_TC_TOOL_TITLE, "Output");
    char *icon = tc_status_icon(TC_ST_SUCCESS, -1);
    tc_block_t blk = {.header = pt_fmt(cx, "%s %s", icon, pt_fg(cx, TUI_TC_TOOL_TITLE, title)), .state = TC_STATE_SUCCESS, .sections = secs,
                      .nsections = secs[1].lines.n ? 2 : 1, .width = width, .pad_left = -1, .pad_right = -1, .border_slot = -1};
    tc_output_block(&blk, &out->rows);
    free(icon);
    strvec_free(&secs[0].lines);
    strvec_free(&secs[1].lines);
}

void tc_render_read_group(const tc_call_t *calls, size_t n, int width, strvec_t *out) {
    tc_node_rows(tc_describe_reads(calls, n), 0, 0, width, out);
}

void tc_read_init(void) {
    static const tc_presenter_t PRESENTER = {.present = read_present, .inline_ = true};
    static const tc_look_t LOOK = {.paint = paint_read}, GROUP = {.paint = paint_read_group};
    tc_presenter_define("read", &PRESENTER);
    tc_look_define("read", &LOOK);
    tc_look_define("read-group", &GROUP);
}
