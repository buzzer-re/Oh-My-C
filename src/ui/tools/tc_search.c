/* tc_search.c - grep and glob (port of omp ui/tools/{grep,glob}.tsx and ui/styles/tools/{grep,glob}.ts). */
#include "ui/tools/tc_files.h"

#include <ctype.h>
#include <unistd.h>

#include "core/fs.h"
#include "tools/tools.h"
#include "tui/ansi.h"
#include "tui/markdown.h"

static char *search_icon(void) { return tc_fg(TUI_TC_TOOL_TITLE, tc_sym("icon.search")); }

static void meta_push(strvec_t *m, char *s) { strvec_push_own(m, s); }

/* path arg(s) joined: "a, b" */
char *tc_paths_of(const json_t *args) {
    const json_t *p = json_get(args, "path");
    if (!p) p = json_get(args, "paths");
    if (json_is_str(p)) return *json_sv(p) ? xstrdup(json_sv(p)) : NULL;
    if (json_is_arr(p) && json_len(p)) {
        strvec_t v = {0};
        json_t *e;
        json_arr_foreach(p, i, e) if (json_is_str(e)) strvec_push(&v, json_sv(e));
        char *r = v.n ? strvec_join(&v, ", ") : NULL;
        strvec_free(&v);
        return r;
    }
    return NULL;
}

/* formatScopedSubject: `pattern in scope`, with `in` dim so the pattern and the scope read as one subject */
char *tc_scoped_subject(const char *subject, const char *scope) {
    if (!scope || !*scope) return subject ? xstrdup(subject) : NULL;
    char *kw = tc_fg(TUI_TC_DIM, "in");
    char *r = subject ? xasprintf("%s %s %s", subject, kw, scope) : xasprintf("%s %s", kw, scope);
    free(kw);
    return r;
}

/* fileHyperlink: `text` as an OSC 8 link to a local path (resolved against the cwd, percent-encoded) */
char *tc_file_hyperlink(const char *path, const char *text) {
    char cwd[4096];
    sb_t uri = SB_INIT;
    sb_append(&uri, "file://");
    if (path[0] != '/' && getcwd(cwd, sizeof cwd)) {
        sb_append(&uri, cwd);
        sb_putc(&uri, '/');
    }
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        if (isalnum(*p) || strchr("/-_.~", *p)) sb_putc(&uri, (char)*p);
        else sb_appendf(&uri, "%%%02X", *p);
    }
    char *r = tui_md_hyperlinks_supported() ? xasprintf("\x1b]8;;%s\a%s" TUI_LINK_CLOSE, sb_cstr(&uri), text) : xstrdup(text);
    sb_free(&uri);
    return r;
}

/* ---------- grep ---------- */

#define GREP_COLLAPSED_FILES 2

typedef struct {
    bool marked;
} grep_ctx_t;

static char *grep_style(tc_grouped_t *g, size_t i, void *ud) {
    UNUSED(ud);
    if (g->rows[i].kind == TC_GROW_FILE) return tc_grouped_file_row(&g->rows[i]);
    char *f = tc_grouped_code_frame(g, i);
    return f ? f : tc_fg(TUI_TC_TOOL_OUTPUT, g->lines.v[i]);
}

/* isGroupedHeader over every row: `^#+\s+` (a `#` directory or file header) */
static bool grouped_has_header(const char *text) {
    for (const char *p = text; p && *p;) {
        size_t h = strspn(p, "#");
        if (h && (p[h] == ' ' || p[h] == '\t' || p[h] == '\v' || p[h] == '\f' || p[h] == '\r')) return true;
        p = strchr(p, '\n');
        if (p) p++;
    }
    return false;
}

/* paintGrep's fit (omp 71766ba49a, cba8c9d3d7, 0dcb003ebc): whole groups (a file row and its source rows; collapsed
 * with marks, its matches only) while they fit with room for the summary. Only the first group of an expanded preview
 * may be cut, and then it starts two rows above its first match when that match lies past the cut. The summary counts
 * the matches not shown, else (expanded, groups left) the source lines not shown; file rows are not source lines. */
#define GREP_MATCH_LEAD_ROWS 2
static void grep_fit(const tc_grouped_t *g, const grep_ctx_t *x, bool expanded, int budget, int64_t total, tc_ggroup_t **shown,
                     size_t *nshown, char **summary) {
    tc_ggroup_t *sv = xcalloc(g->ngroups + 1, sizeof *sv);
    *shown = sv;
    *nshown = 0;
    *summary = NULL;
    int64_t used = 0, shown_matches = 0, shown_lines = 0, all_lines = 0;
    /* parseGrepOutput drops a group with no source rows */
    size_t *idx = xcalloc(g->ngroups + 1, sizeof *idx), ng = 0;
    for (size_t k = 0; k < g->ngroups; k++) {
        const tc_ggroup_t *gr = &g->groups[k];
        int64_t nl = (int64_t)gr->n - (gr->n && g->rows[gr->v[0]].kind == TC_GROW_FILE ? 1 : 0);
        if (nl <= 0) continue;
        all_lines += nl;
        idx[ng++] = k;
    }
    size_t i = 0;
    for (; i < ng; i++) {
        const tc_ggroup_t *gr = &g->groups[idx[i]];
        bool has_path = g->rows[gr->v[0]].kind == TC_GROW_FILE;
        const size_t *lines = gr->v + (has_path ? 1 : 0);
        size_t nlines = gr->n - (has_path ? 1 : 0);
        int64_t matches = 0;
        long first_match = -1;
        for (size_t j = 0; j < nlines; j++) {
            bool m = tc_grouped_is_match(g->lines.v[lines[j]]);
            if (m && first_match < 0) first_match = (long)j;
            if (m) matches++;
        }
        if (!x->marked) matches = (int64_t)nlines;
        bool compact = !expanded && x->marked;
        int64_t count = compact ? matches : (int64_t)nlines;
        bool more = i + 1 < ng || shown_matches + matches < total;
        int64_t room = budget - used - (has_path ? 1 : 0);
        int64_t take = count, start = 0;
        if (count + (more ? 1 : 0) > room) {
            if (!expanded || *nshown || room <= 1) break;
            take = room - 1;
            /* long leading context must not crowd the first match out of the preview */
            if (first_match >= take) {
                int64_t lead = MIN(GREP_MATCH_LEAD_ROWS, take - 1);
                start = MAX(0, MIN(first_match - lead, count - take));
            }
        }
        size_t *v = xcalloc(gr->n + 1, sizeof *v);
        size_t n = 0;
        if (has_path) v[n++] = gr->v[0];
        int64_t took = 0;
        for (size_t j = (size_t)start; j < nlines && took < take; j++) {
            bool m = tc_grouped_is_match(g->lines.v[lines[j]]);
            if (compact && !m) continue;
            v[n++] = lines[j];
            took++;
            if (!x->marked || m) shown_matches++;
        }
        shown_lines += took;
        sv[*nshown].v = v;
        sv[*nshown].n = n;
        (*nshown)++;
        used += (int64_t)n;
        if (take < count) break;
    }
    if (shown_matches < total) *summary = tc_more_items(total - shown_matches, "match");
    else if (expanded && i < ng) *summary = tc_more_items(all_lines - shown_lines, "line");
    free(idx);
}

/* the pattern syntax-colored with the bundled regex grammar (also incomplete, still-streaming patterns); NULL when
 * there is none */
static char *grep_pattern(const char *pattern) {
    if (!pattern || !*pattern) return NULL;
    char *t = tc_replace_tabs(pattern);
    strvec_t lines = {0};
    tui_highlight_code(t, "Regular Expression", NULL, &lines);
    char *r = strvec_join(&lines, "\n");
    strvec_free(&lines);
    free(t);
    return r;
}

/* the grep look's head: ` in <scope>` names the searched paths from the args (GrepTerm.scope, omp's pi-tui rebuild); a
 * result's one searched path links to the tool's search path (resultLinks scopeLink) */
static char *grep_subject(const char *pattern, const json_t *args, const json_t *d) {
    char *sc = tc_paths_of(args);
    const json_t *p = json_get(args, "paths");
    if (!p) p = json_get(args, "path");
    bool one = json_is_str(p) || (json_is_arr(p) && json_len(p) == 1);
    const char *scope = json_get_str(d, "scopePath"), *sp = json_get_str(d, "searchPath");
    if (sc && one && scope && *scope && sp) {
        char *l = tc_file_hyperlink(sp, sc);
        free(sc);
        sc = l;
    }
    char *r = tc_scoped_subject(pattern && *pattern ? pattern : NULL, sc);
    free(sc);
    return r;
}

/* toPathList: one path, a list, or a list a model sent JSON-encoded */
void tc_path_list(const json_t *v, strvec_t *out) {
    json_t *enc = NULL;
    const json_t *e;
    if (json_is_str(v)) {
        char *t = str_trim(json_sv(v));
        size_t n = strlen(t);
        enc = *t == '[' && t[n - 1] == ']' ? json_parse_str(t) : NULL;
        free(t);
        bool all = json_is_arr(enc);
        json_arr_foreach(enc, i, e) all = all && json_is_str(e);
        if (!all) {
            strvec_push(out, json_sv(v));
            json_free(enc);
            return;
        }
        v = enc;
    }
    json_arr_foreach(json_is_arr(v) ? v : NULL, i, e) if (json_is_str(e)) strvec_push(out, json_sv(e));
    json_free(enc);
}

/* a head's `target` from spans: plain text when nothing is styled, "" becoming `none`; frees `spans` */
static void head_target(tc_view_t *v, json_t *spans, const char *none) {
    const json_t *only = json_len(spans) == 1 && !json_get(json_at(spans, 0), "s") ? json_at(spans, 0) : NULL;
    if (!json_len(spans)) tc_head_str(v, "target", none);
    else if (only) json_set_str(tc_view_head(v), "target", json_get_str(only, "t"));
    else json_set(tc_view_head(v), "target", spans), spans = NULL;
    json_free(spans);
    tc_head_str(v, "targetKind", "pattern");
}

static void head_badge(tc_view_t *v, const char *text) {
    json_t *b = json_obj(), *badges = json_arr();
    json_set_str(b, "text", text);
    json_set_str(b, "tone", "warning");
    json_push(badges, b);
    json_set(tc_view_head(v), "badges", badges);
}

static void missing_note(const json_t *d, strvec_t *notes) {
    strvec_t missing = {0};
    const json_t *e;
    json_arr_foreach(json_get_arr(d, "missingPaths"), i, e) if (json_is_str(e)) strvec_push(&missing, json_sv(e));
    if (missing.n) {
        char *j = strvec_join(&missing, ", ");
        strvec_push_own(notes, xasprintf("skipped missing: %s", j));
        free(j);
    }
    strvec_free(&missing);
}

/* skipped paths, and files skipped as binary although their content matches */
static void grep_notes(const json_t *d, strvec_t *notes) {
    missing_note(d, notes);
    size_t binary = json_len(json_get_arr(d, "binaryMatches"));
    if (binary) {
        char *n = tc_count_text((int64_t)binary, "file");
        strvec_push_own(notes, xasprintf("binary matches: %s", n));
        free(n);
    }
}

static bool grep_truncated(const json_t *d) {
    const json_t *mt = json_get_obj(d, "meta");
    return json_get_bool(d, "truncated", false) || json_get_obj(d, "truncation") || json_get_obj(mt, "truncation") ||
           json_get_bool(json_get_obj(mt, "limits"), "columnTruncated", false);
}

static bool grep_detailed(const json_t *d) { return json_get(d, "matchCount") || json_get(d, "fileCount"); }

static bool grep_present(const tc_call_t *c, tc_view_t *v) {
    static const char *const ARGS[] = {"pattern", "path", "paths", NULL};
    static const char *const DETAILS[] = {"error", "matchCount", "fileCount", "missingPaths", "binaryMatches", "truncated",
                                          "truncation", "meta", "scopePath", "searchPath", NULL};
    const json_t *d = c->has_result ? c->details : NULL, *a = c->args;
    const char *pattern = json_get_str(a, "pattern"), *failed = json_get_str(d, "error");
    tc_term_call(v, c, ARGS, DETAILS);
    tc_head_str(v, "title", "Grep");
    head_target(v, pattern && *pattern ? tui_highlight_spans(pattern, "Regular Expression") : NULL, "?");
    if (failed && !*failed) failed = NULL;
    if (!c->has_result || c->is_error || failed) {
        strvec_t paths = {0};
        tc_path_list(json_get(a, "paths") ? json_get(a, "paths") : json_get(a, "path"), &paths);
        for (size_t i = paths.n; i-- > 0;)
            if (!*paths.v[i]) {
                free(paths.v[i]);
                memmove(paths.v + i, paths.v + i + 1, (--paths.n - i) * sizeof *paths.v);
            }
        if (paths.n) {
            char *j = strvec_join(&paths, ", "), *in = xasprintf("in %s", j);
            tc_head_meta(v, in);
            free(in);
            free(j);
        }
        strvec_free(&paths);
        if (!json_get_bool(a, "case", true)) tc_head_meta(v, "case:insensitive");
        if (!json_get_bool(a, "gitignore", true)) tc_head_meta(v, "gitignore:false");
        if (json_get_num(a, "skip", 0) > 0) {
            char *skip = xasprintf("skip:%lld", (long long)json_get_int(a, "skip", 0));
            tc_head_meta(v, skip);
            free(skip);
        }
        if (!c->has_result) return true;
        char *text = failed ? xstrdup(failed) : tc_text_of(c->content);
        json_set_str(tc_view_term(v), "text", text);
        tc_inline_error(v, *text ? text : "Unknown error");
        free(text);
        return true;
    }
    const char *shown = json_get_str(d, "displayContent"), *scope = json_get_str(d, "scopePath");
    char *text = shown ? xstrdup(shown) : tc_text_of(c->content);
    bool detailed = grep_detailed(d);
    int64_t matches = json_get_int(d, "matchCount", 0), files = json_get_int(d, "fileCount", 0);
    strvec_t notes = {0};
    json_set_str(tc_view_term(v), "text", text);
    if (scope && *scope) {
        char *in = xasprintf("in %s", scope);
        tc_head_meta(v, in);
        free(in);
    }
    if (detailed ? !matches : !*text || !strcmp(text, "No matches found")) {
        tc_head_meta(v, "0 matches");
        v->tone = "warning";
        grep_notes(d, &notes);
        tc_view_add(v, tc_notes_foot(&notes, NULL));
        free(text);
        return true;
    }
    const json_t *listed = json_get_arr(d, "files");
    /* a scoped search of one reported file prints no `#` headers */
    const char *owner = json_len(listed) == 1 && !grouped_has_header(text) ? json_sv(json_at(listed, 0)) : NULL;
    if (owner) json_set_bool(tc_view_term(v), "headerless", true);
    if (detailed) {
        char *m = tc_count_text(matches, "match"), *f = tc_count_text(files, "file");
        char *counts = scope && *scope && owner ? xstrdup(m) : xasprintf("%s \xc2\xb7 %s", m, f);
        tc_head_meta(v, counts);
        free(counts);
        free(f);
        free(m);
    }
    if (grep_truncated(d)) head_badge(v, "truncated");
    v->preview = tc_preview_lines(12);
    tc_grouped_nodes(v, text, c->expanded ? 0 : GREP_COLLAPSED_FILES, owner);
    if (!c->expanded && files > GREP_COLLAPSED_FILES)
        strvec_push_own(&notes, xasprintf("%lld more file%s", (long long)files - GREP_COLLAPSED_FILES, files == GREP_COLLAPSED_FILES + 1 ? "" : "s"));
    grep_notes(d, &notes);
    tc_view_add(v, tc_notes_foot(&notes, json_get_obj(d, "meta")));
    free(text);
    return true;
}

static void paint_grep(tui_node_t *n, tui_paint_t *cx, tui_block_t *block) {
    tc_call_t call = tc_look_call(n, cx), *c = &call;
    int width = tui_paint_width(cx);
    strvec_t *out = &block->rows;
    const json_t *d = c->details;
    const char *text = c->text ? c->text : "";
    const char *pattern = json_get_str(c->args, "pattern");
    if (!c->has_result || c->partial) {
        strvec_t meta = {0};
        char *hp = grep_pattern(pattern);
        char *subj = grep_subject(hp ? hp : "?", c->args, NULL);
        free(hp);
        /* the call row carries no flag facts (paintGrep keeps meta for results only) */
        tc_status_line_t sl = {.icon = TC_ST_PENDING, .spinner = -1, .title = "Grep", .title_slot = TUI_TC_TOOL_TITLE,
                               .description = subj, .meta = (const char *const *)meta.v, .nmeta = meta.n};
        char *h = tc_status_line(&sl);
        tc_push_wrapped(out, h, width);
        free(h);
        free(subj);
        strvec_free(&meta);
        return;
    }
    char *hp = grep_pattern(pattern);
    char *subject = grep_subject(hp, c->args, d);
    free(hp);
    if (c->is_error || json_get_str(d, "error")) {
        tc_status_line_t sl = {.icon = TC_ST_ERROR, .spinner = -1, .title = "Grep", .title_slot = TUI_TC_TOOL_TITLE, .description = subject};
        char *h = tc_status_line(&sl);
        tc_push_wrapped(out, h, width);
        char *e = tc_error_detail(*text ? text : "Unknown error");
        tc_wrap_prefixed("  ", "  ", e + 2, width, out); /* the error hangs under its text (omp fa91f73125) */
        free(e);
        free(h);
        free(subject);
        return;
    }
    bool detailed = grep_detailed(d);
    int64_t matches = json_get_int(d, "matchCount", 0), files = json_get_int(d, "fileCount", 0);
    strvec_t notes = {0};
    grep_notes(d, &notes);
    for (size_t i = 0; i < notes.n; i++) {
        char *t = tc_fg(TUI_TC_WARNING, notes.v[i]);
        free(notes.v[i]);
        notes.v[i] = t;
    }
    if (!detailed) {
        if (!*text || !strcmp(text, "No matches found")) {
            char *e = tc_empty_message("No matches found");
            tc_push_wrapped(out, e, width);
            free(e);
        } else {
            strvec_t items = {0}, all = {0};
            tc_split_lines(text, &all);
            for (size_t i = 0; i < all.n; i++)
                if (strspn(all.v[i], " \t") != strlen(all.v[i])) strvec_push_own(&items, tc_fg(TUI_TC_TOOL_OUTPUT, all.v[i]));
            char *ic = search_icon();
            char *cnt = tc_format_count("item", (int64_t)items.n);
            const char *m[] = {cnt};
            tc_status_line_t sl = {.icon_override = ic, .spinner = -1, .title = "Grep", .title_slot = TUI_TC_TOOL_TITLE,
                                   .description = subject, .meta = m, .nmeta = 1};
            char *h = tc_status_line(&sl);
            strvec_t rows = {0};
            tc_tree_list(&items, c->expanded, 6, "item", &rows);
            tc_fit_headered(h, &rows, width, out);
            strvec_free(&rows);
            free(h);
            free(cnt);
            free(ic);
            strvec_free(&items);
            strvec_free(&all);
        }
        strvec_free(&notes);
        free(subject);
        return;
    }
    if (matches == 0) {
        strvec_t meta = {0};
        strvec_push_own(&meta, tc_fg(TUI_TC_WARNING, "0 matches"));
        tc_status_line_t sl = {.icon = TC_ST_WARNING, .spinner = -1, .title = "Grep", .title_slot = TUI_TC_TOOL_TITLE,
                               .description = subject, .meta = (const char *const *)meta.v, .nmeta = meta.n};
        char *h = tc_status_line(&sl);
        tc_push_wrapped(out, h, width);
        for (size_t i = 0; i < notes.n; i++) tc_push_wrapped(out, notes.v[i], width);
        free(h);
        strvec_free(&meta);
        strvec_free(&notes);
        free(subject);
        return;
    }
    bool truncated = grep_truncated(d);
    strvec_t meta = {0};
    meta_push(&meta, tc_format_count("match", matches));
    /* a scoped search of one reported file prints no `#` headers (headerlessFile): no `1 file` (omp 0875b32c33) */
    const char *scope_path = json_get_str(d, "scopePath");
    bool headerless = tc_look_term(n, "headerless") != NULL;
    if (!(scope_path && *scope_path && headerless)) meta_push(&meta, tc_format_count("file", files));
    if (truncated) meta_push(&meta, tc_fg(TUI_TC_WARNING, "truncated"));
    char *ic = truncated ? NULL : search_icon();
    tc_status_line_t sl = {.icon = truncated ? TC_ST_WARNING : TC_ST_NONE, .icon_override = ic, .spinner = -1, .title = "Grep",
                           .title_slot = TUI_TC_TOOL_TITLE, .description = subject, .meta = (const char *const *)meta.v,
                           .nmeta = meta.n};
    char *header = tc_status_line(&sl);

    /* classify the whole output so nested directory headers resolve across blank-line groups; a single-file
     * search's headerless lines belong to the searched file */
    tc_grouped_t g;
    tc_grouped_parse(&g, text, json_get_str(d, "searchPath"), NULL);
    grep_ctx_t x = {false};
    for (size_t i = 0; i < g.lines.n; i++) x.marked |= tc_grouped_is_match(g.lines.v[i]);
    tc_ggroup_t *shown;
    size_t nshown;
    char *summary;
    grep_fit(&g, &x, c->expanded, MAX((c->expanded ? 24 : 6) - (int)notes.n, 0), matches, &shown, &nshown, &summary);
    strvec_t rows = {0};
    tc_grouped_tree(&g, shown, nshown, summary, grep_style, NULL, &rows);
    for (size_t i = 0; i < notes.n; i++) strvec_push(&rows, notes.v[i]);
    tc_fit_headered(header, &rows, width, out);
    strvec_free(&rows);
    free(summary);
    for (size_t i = 0; i < nshown; i++) free(shown[i].v);
    free(shown);
    tc_grouped_free(&g);
    free(header);
    free(ic);
    strvec_free(&meta);
    strvec_free(&notes);
    free(subject);
}

/* ---------- glob ---------- */

/* splitUrlScheme: a `scheme://` lead */
static bool glob_url_led(const char *s) {
    if (!isalpha((unsigned char)s[0])) return false;
    const char *q = s + 1;
    while (isalnum((unsigned char)*q) || *q == '+' || *q == '.' || *q == '-') q++;
    return !strncmp(q, "://", 3);
}

/* globSpans: wildcards (`*`, `?`), class brackets with their negation, and `{a,b}` braces and commas as operators in
 * the regex grammar's operator style, the rest plain; a `\` is plain (glob reads it as a separator) and a URL stays
 * plain */
static void glob_spans(json_t *out, const char *g) {
    if (glob_url_led(g)) {
        json_push(out, tc_span(g, NULL));
        return;
    }
    size_t n = strlen(g), plain = 0;
    int depth = 0;
    bool classes_close = true; /* once a `[` finds no `]` after it, no later `[` can */
#define GLOB_SPAN(from, to, style)                                                                                     \
    do {                                                                                                               \
        char *t_ = xstrndup(g + (from), (to) - (from));                                                                \
        json_push(out, tc_span(t_, style));                                                                            \
        free(t_);                                                                                                      \
    } while (0)
#define GLOB_OP(from, to)                                                                                              \
    do {                                                                                                               \
        if (plain < (from)) GLOB_SPAN(plain, from, NULL);                                                              \
        GLOB_SPAN(from, to, "syntaxKeyword");                                                                          \
        plain = (to);                                                                                                  \
    } while (0)
    for (size_t i = 0; i < n; i++) {
        char ch = g[i];
        if (ch == '*' || ch == '?') GLOB_OP(i, i + 1);
        else if (ch == '{') {
            depth++;
            GLOB_OP(i, i + 1);
        } else if ((ch == ',' || ch == '}') && depth > 0) {
            if (ch == '}') depth--;
            GLOB_OP(i, i + 1);
        } else if (ch == '[' && classes_close) {
            size_t first = i + 1;
            if (g[first] == '!' || g[first] == '^') first++;
            if (g[first] == ']') first++;
            const char *close = first <= n ? strchr(g + first, ']') : NULL;
            if (!close) classes_close = false;
            else {
                bool neg = g[i + 1] == '!' || g[i + 1] == '^';
                size_t c = (size_t)(close - g);
                GLOB_OP(i, neg ? i + 2 : i + 1);
                GLOB_OP(c, c + 1);
                i = c;
            }
        }
    }
#undef GLOB_OP
    if (plain < n) GLOB_SPAN(plain, n, NULL);
#undef GLOB_SPAN
}

/* splitTopLevelDelimitedPath(…, "semicolon"): `;` outside braces, a `\` escaping the next character */
static void split_top_semicolons(const char *e, strvec_t *out) {
    int depth = 0;
    const char *start = e;
    for (const char *p = e; *p; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            continue;
        }
        if (*p == '{') depth++;
        else if (*p == '}') {
            if (depth > 0) depth--;
        } else if (depth == 0 && *p == ';') {
            strvec_push_own(out, xstrndup(start, (size_t)(p - start)));
            start = p + 1;
        }
    }
    strvec_push(out, start);
}

/* scopeText: the globs a call searches (its path with a separate `pattern` scoped under it), listed and split as the
 * tool does (a `;` list led by a URL splits only when every part is one), home shortened to `~`, highlighted; NULL
 * when the call names none (omp 8d4714b148, 9707fcf467) */
static json_t *glob_scope_text(const json_t *args) {
    const json_t *raw = json_get(args, "path");
    if (!raw) raw = json_get(args, "paths");
    json_t *a = json_obj();
    if (json_is_arr(raw)) { /* old transcripts' `paths`, a lenient model's `path`: the `;` list it stands for */
        strvec_t parts = {0};
        const json_t *e;
        json_arr_foreach(raw, i, e) if (json_is_str(e) && *json_sv(e)) strvec_push(&parts, json_sv(e));
        if (parts.n) {
            char *j = strvec_join(&parts, ";");
            json_set_str(a, "path", j);
            free(j);
        }
        strvec_free(&parts);
    } else if (json_is_str(raw)) json_set_str(a, "path", json_sv(raw));
    if (json_get_str(args, "pattern")) json_set_str(a, "pattern", json_get_str(args, "pattern"));
    char *searched = glob_search_path(a);
    json_free(a);
    if (!searched || !*searched) {
        free(searched);
        return NULL;
    }
    json_t *one = json_str_own(searched);
    strvec_t list = {0};
    tc_path_list(one, &list);
    json_free(one);
    strvec_t entries = {0};
    for (size_t i = 0; i < list.n; i++) {
        strvec_t parts = {0};
        split_top_semicolons(list.v[i], &parts);
        char *lt = str_trim(list.v[i]);
        bool every = true;
        for (size_t k = 0; k < parts.n && every; k++) {
            char *pt = str_trim(parts.v[k]);
            every = glob_url_led(pt);
            free(pt);
        }
        if (!glob_url_led(lt) || every)
            for (size_t k = 0; k < parts.n; k++) strvec_push(&entries, parts.v[k]);
        else strvec_push(&entries, list.v[i]);
        free(lt);
        strvec_free(&parts);
    }
    json_t *spans = json_arr();
    for (size_t i = 0; i < entries.n; i++) {
        if (i) json_push(spans, tc_span(";", NULL));
        char *sp = tc_shorten_path(entries.v[i]);
        char *t = tc_replace_tabs(sp);
        glob_spans(spans, t);
        free(t);
        free(sp);
    }
    strvec_free(&entries);
    strvec_free(&list);
    return spans;
}

/* spansText: neighbours of one style merged; frees `spans` */
static json_t *merged_spans(json_t *spans) {
    json_t *out = json_arr();
    const json_t *span, *last = NULL;
    json_arr_foreach(spans, i, span) {
        if (last && str_eq(json_get_str(last, "s"), json_get_str(span, "s"))) {
            char *t = xasprintf("%s%s", json_get_str(last, "t"), json_get_str(span, "t"));
            json_set((json_t *)last, "t", json_str_own(t));
            continue;
        }
        json_push(out, json_clone(span));
        last = json_at(out, json_len(out) - 1);
    }
    json_free(spans);
    return out;
}

/* truncationNote, then the skipped missing paths */
static void glob_notes(const json_t *d, strvec_t *notes) {
    const json_t *trn = json_get_obj(d, "truncation");
    int64_t lim = json_get_int(d, "resultLimitReached", 0);
    const char *by = json_get_str(trn, "truncatedBy"), *art = json_get_str(trn, "artifactId");
    strvec_t parts = {0};
    if (lim > 0) strvec_push_own(&parts, xasprintf("limit %lld results", (long long)lim));
    if (by && !strcmp(by, "lines")) strvec_push(&parts, "line limit");
    else if (by && *by) strvec_push_own(&parts, xasprintf("%s limit", by));
    if (art) strvec_push_own(&parts, xasprintf("Read local://%s.log for full output", art));
    if (parts.n) {
        char *j = strvec_join(&parts, ", ");
        strvec_push_own(notes, xasprintf("truncated: %s", j));
        free(j);
    }
    strvec_free(&parts);
    missing_note(d, notes);
}

static bool glob_truncated(const json_t *d) {
    return json_get_int(d, "resultLimitReached", 0) > 0 || json_get_bool(d, "resultLimitReached", false) || json_get_obj(d, "truncation");
}

#define GLOB_LIST_MAX 6

/* a few files as rows, more as wrapped chips */
static tui_node_t *file_list(const strvec_t *files, const char *cwd) {
    bool rows = files->n <= GLOB_LIST_MAX;
    tui_node_t *list = tc_keyed(tui_node_new(rows ? "col" : "row"), NULL, "omp.tool.files");
    tui_node_set_str(list, "gap", rows ? "none" : "xs");
    if (!rows) tui_node_set_bool(list, "wrap", true);
    for (size_t i = 0; i < files->n; i++) {
        const char *f = files->v[i];
        if (!rows) {
            tui_node_add(list, tc_path_chip(f, NULL));
            continue;
        }
        char *abs = cwd && !str_ends(f, "/") ? path_is_absolute(f) ? xstrdup(f) : path_join(cwd, f) : NULL;
        char *href = tc_file_href(abs);
        tui_node_add(list, tc_path_row(f, f, href, NULL, NULL));
        free(href);
        free(abs);
    }
    return list;
}

static bool glob_present(const tc_call_t *c, tc_view_t *v) {
    static const char *const ARGS[] = {"pattern", "path", "paths", "limit", NULL};
    static const char *const DETAILS[] = {"error", "fileCount", "files", "resultLimitReached", "timedOut", "truncation",
                                          "missingPaths", "scopePath", NULL};
    const json_t *d = c->has_result ? c->details : NULL;
    const char *failed = json_get_str(d, "error");
    tc_term_call(v, c, ARGS, DETAILS);
    tc_head_str(v, "title", "Glob");
    head_target(v, merged_spans(glob_scope_text(c->args)), "*");
    if (failed && !*failed) failed = NULL;
    if (!c->has_result || c->is_error || failed) {
        if (json_get(c->args, "limit")) {
            char *limit = xasprintf("limit:%lld", (long long)json_get_int(c->args, "limit", 0));
            tc_head_meta(v, limit);
            free(limit);
        }
        if (!c->has_result) return true;
        char *text = failed ? xstrdup(failed) : tc_text_of(c->content);
        json_set_str(tc_view_term(v), "text", text);
        tc_inline_error(v, *text ? text : "Unknown error");
        free(text);
        return true;
    }
    strvec_t files = {0}, notes = {0};
    const json_t *e, *listed = json_get_arr(d, "files");
    const char *scope = json_get_str(d, "scopePath");
    bool counted = json_get(d, "fileCount") != NULL;
    if (counted) {
        json_arr_foreach(listed, i, e) if (json_is_str(e)) strvec_push(&files, json_sv(e));
        glob_notes(d, &notes);
    } else {
        char *text = tc_text_of(c->content);
        json_set_str(tc_view_term(v), "text", text);
        if (strcmp(text, "No files found")) tc_split_lines(text, &files);
        size_t kept = 0;
        for (size_t i = 0; i < files.n; i++) {
            if (files.v[i][strspn(files.v[i], " \t\r")]) files.v[kept++] = files.v[i];
            else free(files.v[i]);
        }
        files.n = kept;
        free(text);
    }
    int64_t count = counted ? json_get_int(d, "fileCount", 0) : (int64_t)files.n;
    char *num = tc_count_text(count, "file");
    tc_head_meta(v, num);
    free(num);
    if (counted && scope && *scope) {
        char *in = xasprintf("in %s", scope);
        tc_head_meta(v, in);
        free(in);
    }
    if (counted && json_get_bool(d, "timedOut", false)) tc_head_str(v, "note", "timed out");
    if (counted && glob_truncated(d)) head_badge(v, "truncated");
    if (count) {
        v->preview = tc_preview_lines(8);
        tc_view_add(v, file_list(&files, json_get_str(d, "cwd")));
    } else {
        v->tone = "warning";
    }
    tc_view_add(v, tc_notes_foot(&notes, NULL));
    strvec_free(&files);
    return true;
}

static void paint_glob(tui_node_t *n, tui_paint_t *cx, tui_block_t *block) {
    tc_call_t call = tc_look_call(n, cx), *c = &call;
    int width = tui_paint_width(cx);
    strvec_t *out = &block->rows;
    const json_t *d = c->details, *span;
    const char *text = c->text ? c->text : "";
    json_t *spans = glob_scope_text(c->args);
    sb_t scope = SB_INIT;
    json_arr_foreach(spans, i, span) tc_fg_sb(&scope, json_get(span, "s") ? TUI_TC_SYNTAX_KEYWORD : TUI_TC_MUTED, json_get_str(span, "t"));
    json_free(spans);
    char *desc = scope.len ? sb_detach(&scope) : NULL;
    if (!c->has_result || c->partial) {
        strvec_t meta = {0};
        if (json_get(c->args, "limit")) meta_push(&meta, xasprintf("limit:%lld", (long long)json_get_int(c->args, "limit", 0)));
        tc_status_line_t sl = {.icon = TC_ST_PENDING, .spinner = -1, .title = "Glob", .title_slot = TUI_TC_TOOL_TITLE,
                               .description = desc ? desc : "*", .meta = (const char *const *)meta.v, .nmeta = meta.n};
        char *h = tc_status_line(&sl);
        tc_push_wrapped(out, h, width);
        free(h);
        strvec_free(&meta);
        free(desc);
        return;
    }
    if (c->is_error || json_get_str(d, "error")) {
        char *e = tc_error_message(*text ? text : "Unknown error");
        tc_push_wrapped(out, e, width);
        free(e);
        free(desc);
        return;
    }
    if (!json_get(d, "fileCount")) {
        char *tr = str_trim(text);
        if (!*tr || strstr(text, "No files matching") || strstr(text, "No files found")) {
            char *e = tc_empty_message("No files found");
            tc_push_wrapped(out, e, width);
            free(e);
        } else {
            strvec_t all = {0}, items = {0};
            tc_split_lines(text, &all);
            for (size_t i = 0; i < all.n; i++)
                if (strspn(all.v[i], " \t") != strlen(all.v[i])) strvec_push_own(&items, tc_styled_path(all.v[i]));
            char *ic = search_icon();
            char *cnt = tc_format_count("file", (int64_t)items.n);
            const char *m[] = {cnt};
            tc_status_line_t sl = {.icon_override = ic, .spinner = -1, .title = "Glob", .title_slot = TUI_TC_TOOL_TITLE,
                                   .description = desc, .meta = m, .nmeta = 1};
            char *h = tc_status_line(&sl);
            strvec_t rows = {0};
            tc_tree_list(&items, c->expanded, 8, "file", &rows);
            tc_fit_headered(h, &rows, width, out);
            strvec_free(&rows);
            free(h);
            free(cnt);
            free(ic);
            strvec_free(&items);
            strvec_free(&all);
        }
        free(tr);
        free(desc);
        return;
    }
    int64_t count = json_get_int(d, "fileCount", 0);
    bool truncated = glob_truncated(d);
    bool timed_out = json_get_bool(d, "timedOut", false);
    strvec_t notes = {0};
    glob_notes(d, &notes);
    for (size_t i = 0; i < notes.n; i++) {
        char *t = tc_fg(TUI_TC_WARNING, notes.v[i]);
        free(notes.v[i]);
        notes.v[i] = t;
    }
    /* the head: `N files · in <scope>`, the `timed out` note and the truncated badge in the warning color; the target
     * only when the call names paths */
    strvec_t meta = {0};
    meta_push(&meta, tc_format_count("file", count));
    if (json_get_str(d, "scopePath")) meta_push(&meta, xasprintf("in %s", json_get_str(d, "scopePath")));
    if (timed_out) meta_push(&meta, tc_fg(TUI_TC_WARNING, "timed out"));
    if (truncated) meta_push(&meta, tc_fg(TUI_TC_WARNING, "truncated"));
    bool warn = count == 0 || truncated;
    char *ic = warn ? NULL : search_icon();
    tc_status_line_t sl = {.icon = warn ? TC_ST_WARNING : TC_ST_NONE, .icon_override = ic, .spinner = -1, .title = "Glob",
                           .title_slot = TUI_TC_TOOL_TITLE, .description = desc, .meta = (const char *const *)meta.v,
                           .nmeta = meta.n};
    char *h = tc_status_line(&sl);
    if (count == 0) {
        tc_push_wrapped(out, h, width);
        char *e = tc_empty_message(timed_out ? "No matches before timeout (scan incomplete)" : "No files found");
        tc_push_wrapped(out, e, width);
        free(e);
        for (size_t i = 0; i < notes.n; i++) strvec_push_own(out, tui_truncate_to_width(notes.v[i], width, ""));
    } else {
        strvec_t items = {0};
        json_t *e;
        json_arr_foreach(json_get_arr(d, "files"), i, e) {
            if (!json_is_str(e)) continue;
            const char *f = json_sv(e);
            bool dir = str_ends(f, "/");
            /* type icons stay muted beside the dim directory and colored file name */
            char *icon = tc_fg(TUI_TC_MUTED, dir ? tc_sym("icon.folder") : tc_lang_icon(tui_lang_from_path(f)));
            char *ps = tc_styled_path(f);
            strvec_push_own(&items, xasprintf("%s %s", icon, ps));
            free(ps);
            free(icon);
        }
        strvec_t rows = {0};
        tc_tree_list(&items, c->expanded, 8, "file", &rows);
        for (size_t i = 0; i < notes.n; i++) strvec_push(&rows, notes.v[i]);
        tc_fit_headered(h, &rows, width, out);
        strvec_free(&rows);
        strvec_free(&items);
    }
    free(h);
    free(ic);
    strvec_free(&meta);
    strvec_free(&notes);
    free(desc);
}

void tc_search_init(void) {
    static const tc_presenter_t GREP = {.present = grep_present, .inline_ = true}, GLOB = {.present = glob_present, .inline_ = true};
    static const tc_look_t GREP_LOOK = {.paint = paint_grep, .inset = true}, GLOB_LOOK = {.paint = paint_glob, .inset = true};
    tc_presenter_define("grep", &GREP);
    tc_presenter_define("glob", &GLOB);
    tc_look_define("grep", &GREP_LOOK);
    tc_look_define("glob", &GLOB_LOOK);
}
