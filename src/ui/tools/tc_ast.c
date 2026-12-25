/* tc_ast.c - ast_grep and ast_edit (port of omp ui/tools/{ast-grep,ast-edit}.tsx and ui/styles/tools/{ast-grep,ast-edit}.ts). */
#include "ui/tools/tc_files.h"

#include <ctype.h>

#include "tui/ansi.h"
#include "tui/term/painters.h"

static bool blank(const char *s) { return strspn(s, " \t") == strlen(s); }

static void push_parse_errors(strvec_t *out, const json_t *errs, int64_t total) {
    size_t n = json_len(errs), cap = MIN(n, (size_t)TC_PARSE_ERRORS_MAX);
    for (size_t i = 0; i < cap; i++) {
        char *t = xasprintf("  - %s", json_sv(json_at(errs, i)) ? json_sv(json_at(errs, i)) : "");
        strvec_push_own(out, tc_fg(TUI_TC_WARNING, t));
        free(t);
    }
    int64_t full = total > 0 ? total : (int64_t)n;
    if (full > (int64_t)cap) {
        char *t = xasprintf("  \xe2\x80\xa6 %lld more", (long long)(full - (int64_t)cap));
        strvec_push_own(out, tc_fg(TUI_TC_DIM, t));
        free(t);
    }
}

static bool drop_group(const tc_grouped_t *g, const tc_ggroup_t *gr, const char *a, const char *b) {
    const char *first = g->lines.v[gr->v[0]];
    return str_starts(first, a) || str_starts(first, b);
}

static bool match_unit(const tc_grouped_t *g, size_t i, void *ud) {
    UNUSED(ud);
    return tc_grouped_is_match(g->lines.v[i]);
}

static char *ast_grep_style(tc_grouped_t *g, size_t i, void *ud) {
    UNUSED(ud);
    if (g->rows[i].kind == TC_GROW_FILE) return tc_grouped_file_row(&g->rows[i]);
    char *f = tc_grouped_code_frame(g, i);
    if (f) return f;
    const char *l = g->lines.v[i];
    return tc_fg(str_starts(l, "  meta:") ? TUI_TC_DIM : TUI_TC_TOOL_OUTPUT, l);
}

/* astGrepSubject / astEditSubject: the result's display scope, or the call's requested paths */
static char *scoped(const char *label, const json_t *args, const json_t *d) {
    const char *scope = json_get_str(d, "scopePath");
    if (scope && *scope) return tc_scoped_subject(label, scope);
    char *ps = tc_paths_of(args);
    char *r = tc_scoped_subject(label, ps);
    free(ps);
    return r;
}

/* the limit's advice; results recorded before `nextSkip` existed get the generic form */
static char *limit_advice(const json_t *d) {
    return json_is_num(json_get(d, "nextSkip"))
               ? xasprintf("limit reached; narrow path or use skip=%lld for the next page", (long long)json_get_int(d, "nextSkip", 0))
               : xstrdup("limit reached; narrow path or use skip");
}

static void label_fact(json_t *spans, const char *text, const char *style) {
    json_push(spans, tc_span(" ", NULL));
    json_push(spans, tc_span(text, style));
}

/* `in <scope>`: the result's own scope, else the call's paths; NULL: none */
static char *in_scope(const json_t *args, const json_t *d) {
    const char *scope = json_get_str(d, "scopePath");
    if (scope && *scope) return xasprintf("in %s", scope);
    strvec_t paths = {0};
    tc_path_list(json_get(args, "path") ? json_get(args, "path") : json_get(args, "paths"), &paths);
    char *all = strvec_join(&paths, ", "), *in = *all ? xasprintf("in %s", all) : NULL;
    strvec_free(&paths);
    free(all);
    return in;
}

/* what a result's look reads as `text`: the display output, or the message of a failure */
static char *shown_text(const tc_call_t *c, tc_view_t *v) {
    const char *shown = c->is_error ? NULL : json_get_str(c->details, "displayContent");
    char *text = shown ? xstrdup(shown) : tc_text_of(c->content);
    json_set_str(tc_view_term(v), "text", text);
    return text;
}

#define AST_PREVIEW_ROWS 6

static bool ast_grep_present(const tc_call_t *c, tc_view_t *v) {
    static const char *const ARGS[] = {"pat", "path", "paths", "skip", "lang", NULL};
    static const char *const DETAILS[] = {"matchCount", "fileCount", "filesSearched", "limitReached", "nextSkip", "parseErrors",
                                          "parseErrorsTotal", "scopePath", "searchPath", NULL};
    const json_t *d = c->has_result ? c->details : NULL;
    const char *pat = json_get_str(c->args, "pat");
    tc_term_call(v, c, ARGS, DETAILS);
    json_t *label = v->label = json_arr();
    json_push(label, tc_span("AST Grep", "toolTitle strong"));
    if (!pat || *pat) label_fact(label, pat ? pat : "?", "code");
    char *in = in_scope(c->args, d);
    if (in && (!c->has_result || c->is_error || json_get_str(d, "scopePath"))) label_fact(label, in, "muted");
    free(in);
    if (!c->has_result) {
        if (json_get_int(c->args, "skip", 0) > 0) {
            char *skip = xasprintf("skip:%lld", (long long)json_get_int(c->args, "skip", 0));
            label_fact(label, skip, "muted");
            free(skip);
        }
        return true;
    }
    char *text = shown_text(c, v);
    if (c->is_error) {
        v->tone = "error";
        tc_view_add(v, tc_error_node(*text ? text : "Unknown error"));
        free(text);
        return true;
    }
    int64_t matches = json_get_int(d, "matchCount", 0), searched = json_get_int(d, "filesSearched", 0);
    char *facts[] = {tc_count_text(matches, "match"), matches ? tc_count_text(json_get_int(d, "fileCount", 0), "file") : NULL,
                     matches || searched > 0 ? xasprintf("searched %lld", (long long)searched) : NULL};
    for (size_t i = 0; i < ARRAY_LEN(facts); i++) {
        if (facts[i]) label_fact(label, facts[i], "muted");
        free(facts[i]);
    }
    if (!matches) {
        v->tone = "warning";
        if (json_len(json_get_arr(d, "parseErrors")))
            tc_view_add(v, tc_note_node("Query may be mis-scoped; narrow `path` before concluding absence", "warning"));
    } else {
        bool limit = json_get_bool(d, "limitReached", false);
        char *kept = tc_grouped_kept(text, "Result limit reached", "Parse issues:", true);
        if (limit) json_push(label, tc_span(" limit reached", "warning"));
        tc_grouped_nodes(v, kept, 0, NULL);
        free(kept);
        if (limit) {
            char *advice = limit_advice(d);
            tc_view_add(v, tc_note_node(advice, "warning"));
            free(advice);
        }
        v->preview = tc_preview_lines(AST_PREVIEW_ROWS);
    }
    tc_parse_issues(v, d);
    free(text);
    return true;
}

static void paint_ast_grep(tui_node_t *n, tui_paint_t *cx, tui_block_t *block) {
    tc_call_t call = tc_look_call(n, cx), *c = &call;
    int width = tui_paint_width(cx);
    strvec_t *out = &block->rows;
    const json_t *d = c->details;
    const char *text = c->text ? c->text : "";
    const char *pat = json_get_str(c->args, "pat");
    if (!c->has_result) {
        strvec_t meta = {0};
        char *subj = scoped(pat && *pat ? pat : "?", c->args, NULL);
        if (json_get_int(c->args, "skip", 0) > 0) strvec_push_own(&meta, xasprintf("skip:%lld", (long long)json_get_int(c->args, "skip", 0)));
        tc_status_line_t sl = {.icon = TC_ST_PENDING, .spinner = -1, .title = "AST Grep", .title_slot = -1,
                               .description = subj, .meta = (const char *const *)meta.v, .nmeta = meta.n};
        char *h = tc_status_line(&sl);
        tc_push_wrapped(out, h, width);
        free(h);
        free(subj);
        strvec_free(&meta);
        return;
    }
    char *subject = scoped(pat && *pat ? pat : NULL, c->args, d);
    if (c->is_error) {
        tc_status_line_t sl = {.icon = TC_ST_ERROR, .spinner = -1, .title = "AST Grep", .title_slot = -1, .description = subject};
        char *h = tc_status_line(&sl);
        char *e = tc_error_detail(*text ? text : "Unknown error");
        char *j = xasprintf("%s\n%s", h, e);
        tc_push_wrapped(out, j, width);
        free(j);
        free(e);
        free(h);
        free(subject);
        return;
    }
    int64_t matches = json_get_int(d, "matchCount", 0), files = json_get_int(d, "fileCount", 0);
    int64_t searched = json_get_int(d, "filesSearched", 0);
    bool limit = json_get_bool(d, "limitReached", false);
    const json_t *perrs = json_get_arr(d, "parseErrors");
    if (matches == 0) {
        strvec_t meta = {0};
        strvec_push_own(&meta, tc_fg(TUI_TC_WARNING, "0 matches"));
        if (searched > 0) strvec_push_own(&meta, xasprintf("searched %lld", (long long)searched));
        tc_status_line_t sl = {.icon = TC_ST_WARNING, .spinner = -1, .title = "AST Grep", .title_slot = -1, .description = subject,
                               .meta = (const char *const *)meta.v, .nmeta = meta.n};
        strvec_t lines = {0};
        strvec_push_own(&lines, tc_status_line(&sl));
        if (json_len(perrs)) {
            strvec_push_own(&lines, tc_fg(TUI_TC_WARNING, "Query may be mis-scoped; narrow `path` before concluding absence"));
            push_parse_errors(&lines, perrs, json_get_int(d, "parseErrorsTotal", 0));
        }
        char *j = strvec_join(&lines, "\n");
        tc_push_wrapped(out, j, width);
        free(j);
        strvec_free(&lines);
        strvec_free(&meta);
        free(subject);
        return;
    }
    strvec_t meta = {0};
    strvec_push_own(&meta, tc_format_count("match", matches));
    strvec_push_own(&meta, tc_format_count("file", files));
    strvec_push_own(&meta, xasprintf("searched %lld", (long long)searched));
    if (limit) strvec_push_own(&meta, tc_fg(TUI_TC_WARNING, "limit reached"));
    char *ic = limit ? NULL : tc_fg(TUI_TC_ACCENT, tc_sym("icon.search"));
    tc_status_line_t sl = {.icon = TC_ST_WARNING, .icon_override = ic, .spinner = -1, .title = "AST Grep", .title_slot = -1,
                           .description = subject, .meta = (const char *const *)meta.v, .nmeta = meta.n};
    char *header = tc_status_line(&sl);
    /* classify the whole output so nested directory headers resolve across blank-line groups */
    tc_grouped_t g;
    tc_grouped_parse(&g, text, json_get_str(d, "searchPath"), json_get_str(c->args, "lang"));
    tc_ggroup_t *kept = xcalloc(g.ngroups + 1, sizeof *kept);
    size_t nkept = 0;
    for (size_t i = 0; i < g.ngroups; i++)
        if (!drop_group(&g, &g.groups[i], "Result limit reached", "Parse issues:")) kept[nkept++] = g.groups[i];
    /* collapsed previews drop the per-match `meta:` capture rows; a match keeps all its other rows */
    tc_ggroup_t *compact = xcalloc(nkept + 1, sizeof *compact);
    for (size_t i = 0; i < nkept; i++) {
        compact[i].v = xcalloc(kept[i].n + 1, sizeof(size_t));
        for (size_t k = 0; k < kept[i].n; k++)
            if (!str_starts(g.lines.v[kept[i].v[k]], "  meta:")) compact[i].v[compact[i].n++] = kept[i].v[k];
    }
    tc_ggroup_t *shown;
    size_t nshown;
    char *summary;
    tc_grouped_fit(&g, c->expanded ? kept : compact, nkept, c->expanded ? -1 : 6, match_unit, NULL, "match", matches, 0, &shown, &nshown,
                   &summary);
    strvec_t rows = {0};
    tc_grouped_tree(&g, shown, nshown, summary, ast_grep_style, NULL, &rows);
    if (limit) {
        char *adv = limit_advice(d);
        strvec_push_own(&rows, tc_fg(TUI_TC_WARNING, adv));
        free(adv);
    }
    if (json_len(perrs)) {
        char *lab = tc_parse_issues_label(d);
        strvec_push_own(&rows, tc_fg(TUI_TC_WARNING, lab));
        free(lab);
    }
    tc_fit_headered(header, &rows, width, out);
    strvec_free(&rows);
    free(summary);
    free(shown);
    for (size_t i = 0; i < nkept; i++) free(compact[i].v);
    free(compact);
    free(kept);
    tc_grouped_free(&g);
    free(header);
    free(ic);
    strvec_free(&meta);
    free(subject);
}

/* ---------- ast_edit ---------- */

/* patternPreview: whitespace runs collapsed */
static char *pattern_preview(const char *pat) {
    if (!pat) return NULL;
    sb_t b = SB_INIT;
    bool ws = false;
    for (const char *p = pat; *p; p++) {
        if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '\f' || *p == '\v') ws = true;
        else {
            if (ws && b.len) sb_putc(&b, ' ');
            ws = false;
            sb_putc(&b, *p);
        }
    }
    if (!b.len) {
        sb_free(&b);
        return NULL;
    }
    return sb_detach(&b);
}

static bool file_unit(const tc_grouped_t *g, size_t i, void *ud) {
    UNUSED(ud);
    return g->rows[i].kind == TC_GROW_FILE;
}

static char *edit_style(tc_grouped_t *g, size_t i) {
    if (g->rows[i].kind == TC_GROW_FILE) return tc_grouped_file_row(&g->rows[i]);
    /* swap the code-frame gutter `│` for a space so it does not nest a second vertical bar inside the frame border */
    const char *line = g->lines.v[i];
    sb_t d = SB_INIT;
    const char *bar = strstr(line, "\xe2\x94\x82");
    if (bar) {
        sb_appendn(&d, line, (size_t)(bar - line));
        sb_putc(&d, ' ');
        sb_append(&d, bar + 3);
    } else sb_append(&d, line);
    char *disp = tc_replace_tabs(sb_cstr(&d));
    sb_free(&d);
    char *r = tc_fg(disp[0] == '+' ? TUI_TC_TOOL_DIFF_ADDED : disp[0] == '-' ? TUI_TC_TOOL_DIFF_REMOVED : TUI_TC_TOOL_OUTPUT, disp);
    free(disp);
    return r;
}

/* rewriteLabel: the single rewrite's pattern preview, or `N rewrites` for several */
static char *rewrite_label(const json_t *args) {
    const json_t *ops = json_get_arr(args, "ops");
    size_t n = json_len(ops);
    return n == 1 ? pattern_preview(json_get_str(json_at(ops, 0), "pat")) : n > 1 ? xasprintf("%zu rewrites", n) : NULL;
}

/* one file's changes as a unified diff */
typedef struct {
    char *path;
    sb_t diff;
    int added, removed;
    long last; /* the last row's line; -1: none yet */
} change_t;
typedef VEC(change_t) changes_t;

/* parseChanges: `+12│text`, `-12│text` and ` 12│text` under file headers */
static void parse_changes(const char *text, changes_t *out) {
    tc_grouped_t g;
    tc_grouped_parse(&g, text, NULL, NULL);
    bool open = false;
    for (size_t i = 0; i < g.lines.n; i++) {
        const char *l = g.lines.v[i], *p = l + 1;
        if (g.rows[i].kind != TC_GROW_CONTENT) {
            open = g.rows[i].kind == TC_GROW_FILE;
            if (open) vec_push(out, ((change_t){.path = xstrdup(g.rows[i].display_path), .diff = SB_INIT, .last = -1}));
            continue;
        }
        if (!open || !*l || !strchr("+- ", *l)) continue;
        while (isspace((unsigned char)*p)) p++;
        if (!isdigit((unsigned char)*p)) continue;
        char *end;
        long num = strtol(p, &end, 10);
        size_t bar = str_starts(end, "\xe2\x94\x82") ? 3 : *end == ':' || *end == '|' ? 1 : 0;
        if (!bar) continue;
        change_t *f = &out->v[out->n - 1];
        if (f->diff.len) sb_putc(&f->diff, '\n');
        if (f->last < 0 || num > f->last + 1 || num < f->last) sb_appendf(&f->diff, "@@ -%ld +%ld @@\n", num, num);
        f->last = num;
        if (*l == '+') f->added++;
        else if (*l == '-') f->removed++;
        sb_putc(&f->diff, *l);
        sb_append(&f->diff, end + bar);
    }
    tc_grouped_free(&g);
    size_t kept = 0;
    for (size_t i = 0; i < out->n; i++) {
        if (out->v[i].diff.len) out->v[kept++] = out->v[i];
        else free(out->v[i].path);
    }
    out->n = kept;
}

static tui_node_t *change_diff(const change_t *f, bool growing) {
    tui_node_t *n = tui_node_new("diff");
    tui_node_set(n, "text", json_str_own(pt_sanitize(f->diff.s)));
    tui_node_set(n, "path", json_str_own(pt_sanitize(f->path)));
    if (growing) tui_node_set_bool(n, "stream", true);
    return n;
}

/* a file of several: its path and `+a −d` over its diff */
static tui_node_t *change_section(const change_t *f, const char *cwd, bool growing) {
    tui_node_t *n = tc_keyed(tui_node_new("section"), f->path, "omp.tool.ast_edit.file");
    char *path = tc_display_path(f->path, cwd), num[24];
    json_t *head = json_arr();
    json_push(head, tc_span(path, "path"));
    if (f->added) snprintf(num, sizeof num, " +%d", f->added), json_push(head, tc_span(num, "ins"));
    if (f->removed) snprintf(num, sizeof num, " \xe2\x88\x92%d", f->removed), json_push(head, tc_span(num, "del"));
    tui_node_set(n, "head", head);
    tui_node_add(n, change_diff(f, growing));
    free(path);
    return n;
}

/* ScopeStats: `in src · searched 12 files · limit reached; narrow path` */
static void scope_stats(tc_view_t *v, const json_t *d) {
    const char *scope = json_get_str(d, "scopePath");
    int64_t searched = json_get_int(d, "filesSearched", 0);
    strvec_t parts = {0};
    if (scope && *scope) strvec_push_own(&parts, xasprintf("in %s", scope));
    if (searched > 0) {
        char *n = tc_count_text(searched, "file");
        strvec_push_own(&parts, xasprintf("searched %s", n));
        free(n);
    }
    if (json_get_bool(d, "limitReached", false)) strvec_push(&parts, "limit reached; narrow path");
    if (parts.n) {
        char *all = strvec_join(&parts, " \xc2\xb7 ");
        tc_view_add(v, tc_keyed(tc_note_node(all, "muted"), NULL, "omp.tool.stats"));
        free(all);
    }
    strvec_free(&parts);
}

static void pattern_target(tc_view_t *v, const json_t *args) {
    char *label = rewrite_label(args);
    if (label) {
        tc_head_str(v, "target", label);
        tc_head_str(v, "targetKind", json_len(json_get_arr(args, "ops")) == 1 ? "pattern" : "text");
    }
    free(label);
}

/* the call's scope as head meta */
static void scope_meta(tc_view_t *v, const tc_call_t *c, const char *scope) {
    char *in = scope && *scope ? xasprintf("in %s", scope) : NULL;
    if (!in) {
        const json_t *paths = json_get_arr(c->args, "paths"), *e;
        strvec_t shown = {0};
        json_arr_foreach(paths, i, e) if (json_is_str(e)) strvec_push_own(&shown, tc_display_path(json_sv(e), c->cwd));
        char *all = strvec_join(&shown, ", ");
        if (shown.n) in = xasprintf("in %s", all);
        free(all);
        strvec_free(&shown);
    }
    if (in) tc_head_meta(v, in);
    free(in);
}

static bool ast_edit_present(const tc_call_t *c, tc_view_t *v) {
    static const char *const ARGS[] = {"ops", "paths", NULL};
    static const char *const DETAILS[] = {"totalReplacements", "filesTouched", "filesSearched", "limitReached", "applied",
                                          "parseErrors", "parseErrorsTotal", "scopePath", "searchPath", NULL};
    const json_t *d = c->has_result ? c->details : NULL;
    tc_term_call(v, c, ARGS, DETAILS);
    tc_head_str(v, "title", "AST Edit");
    if (!c->has_result) {
        pattern_target(v, c->args);
        scope_meta(v, c, NULL);
        return true;
    }
    char *text = shown_text(c, v);
    int64_t total = json_get_int(d, "totalReplacements", 0), touched = json_get_int(d, "filesTouched", 0);
    if (c->is_error) {
        pattern_target(v, c->args);
        scope_meta(v, c, json_get_str(d, "scopePath"));
        v->tone = "error";
        tc_view_add(v, tc_error_node(*text ? text : "Unknown error"));
        free(text);
        return true;
    }
    if (!total) {
        pattern_target(v, c->args);
        tc_head_meta(v, "0 replacements");
        v->tone = "warning";
        tc_parse_issues(v, d);
        scope_stats(v, d);
        free(text);
        return true;
    }
    char *kept = tc_grouped_kept(text, "Safety cap reached", "Parse issues:", false);
    changes_t files = {0};
    int added = 0, removed = 0;
    parse_changes(kept, &files);
    for (size_t i = 0; i < files.n; i++) added += files.v[i].added, removed += files.v[i].removed;
    int64_t count = MAX(touched, (int64_t)files.n);
    bool single = count == 1 && files.n == 1, live = c->partial && !c->sealed;
    char *target = single ? tc_display_path(files.v[0].path, c->cwd) : tc_count_text(count, "file");
    tc_head_str(v, "target", target);
    tc_head_str(v, "targetKind", single ? "path" : "text");
    free(target);
    if (added || removed) {
        sb_t stats = SB_INIT;
        if (added) sb_appendf(&stats, "+%d", added);
        if (removed) sb_appendf(&stats, "%s\xe2\x88\x92%d", added ? " " : "", removed);
        tc_head_meta(v, sb_cstr(&stats));
        sb_free(&stats);
    }
    char *replaced = tc_count_text(total, "replacement");
    tc_head_meta(v, replaced);
    free(replaced);
    if (!json_get_bool(d, "applied", false)) {
        json_t *b = json_obj(), *badges = json_arr();
        json_set_str(b, "text", "proposed");
        json_set_str(b, "tone", "warning");
        json_push(badges, b);
        json_set(tc_view_head(v), "badges", badges);
    }
    if (json_get_bool(d, "limitReached", false)) v->tone = "warning";
    char *pattern = json_len(json_get_arr(c->args, "ops")) == 1 ? rewrite_label(c->args) : NULL;
    if (pattern) {
        json_t *spans = json_arr();
        json_push(spans, tc_span(pattern, "code"));
        tui_node_t *n = tc_keyed(tc_spans_node(spans, NULL), NULL, "omp.tool.context");
        tui_node_set_int(n, "lines", 1);
        tui_node_set_str(n, "truncate", "end");
        tc_view_add(v, n);
        free(pattern);
    }
    for (size_t i = 0; i < files.n; i++) { /* a partial result grows only its last file */
        bool growing = live && i + 1 == files.n;
        tc_view_add(v, single ? change_diff(&files.v[i], growing) : change_section(&files.v[i], c->cwd, growing));
    }
    if (!files.n) tc_view_add(v, tc_note_node(kept, "muted"));
    tc_parse_issues(v, d);
    scope_stats(v, d);
    v->preview = tc_preview_lines(AST_PREVIEW_ROWS);
    for (size_t i = 0; i < files.n; i++) {
        free(files.v[i].path);
        sb_free(&files.v[i].diff);
    }
    vec_free(&files);
    free(kept);
    free(text);
    return true;
}

static void paint_ast_edit(tui_node_t *n, tui_paint_t *cx, tui_block_t *block) {
    tc_call_t call = tc_look_call(n, cx), *c = &call;
    int width = tui_paint_width(cx);
    strvec_t *out = &block->rows;
    const json_t *d = c->details;
    const char *text = c->text ? c->text : "";
    char *pv = rewrite_label(c->args);
    /* pathsOf: args replay as the model sent them, and a non-array `paths` (a JSON-encoded string) holds none
     * (omp 92544bd30d) */
    const json_t *sargs = json_is_arr(json_get(c->args, "paths")) ? c->args : NULL;
    if (!c->has_result) {
        char *subj = scoped(pv ? pv : "?", sargs, NULL);
        tc_status_line_t sl = {.icon = TC_ST_PENDING, .spinner = -1, .title = "AST Edit", .title_slot = -1, .description = subj};
        char *h = tc_status_line(&sl);
        tc_push_wrapped(out, h, width);
        free(h);
        free(subj);
        free(pv);
        return;
    }
    char *subject = scoped(pv, sargs, d);
    free(pv);
    if (c->is_error) {
        tc_status_line_t sl = {.icon = TC_ST_ERROR, .spinner = -1, .title = "AST Edit", .title_slot = -1, .description = subject};
        char *h = tc_status_line(&sl);
        char *e = tc_error_detail(*text ? text : "Unknown error");
        tc_section_t sec = {0};
        tc_split_lines(e, &sec.lines);
        tc_block_t blk = {.header = h, .state = TC_STATE_ERROR, .sections = &sec, .nsections = 1, .width = width,
                          .pad_left = -1, .pad_right = -1, .border_slot = TUI_TC_ERROR};
        tc_output_block(&blk, out);
        strvec_free(&sec.lines);
        free(e);
        free(h);
        free(subject);
        return;
    }
    int64_t total = json_get_int(d, "totalReplacements", 0), touched = json_get_int(d, "filesTouched", 0);
    int64_t searched = json_get_int(d, "filesSearched", 0);
    bool limit = json_get_bool(d, "limitReached", false);
    const json_t *perrs = json_get_arr(d, "parseErrors");
    if (total == 0) {
        strvec_t meta = {0};
        strvec_push(&meta, "0 replacements");
        if (searched > 0) strvec_push_own(&meta, xasprintf("searched %lld", (long long)searched));
        /* only parse errors are worth a body; a framed card carries the counts in its bottom border */
        tc_section_t sec = {0};
        push_parse_errors(&sec.lines, perrs, json_get_int(d, "parseErrorsTotal", 0));
        if (!sec.lines.n) {
            tc_status_line_t sl = {.icon = TC_ST_WARNING, .spinner = -1, .title = "AST Edit", .title_slot = -1, .description = subject,
                                   .meta = (const char *const *)meta.v, .nmeta = meta.n};
            char *h = tc_status_line(&sl);
            tc_push_wrapped(out, h, width);
            free(h);
        } else {
            tc_status_line_t sl = {.icon = TC_ST_WARNING, .spinner = -1, .title = "AST Edit", .title_slot = -1, .description = subject};
            char *h = tc_status_line(&sl);
            char *joined = strvec_join(&meta, tc_sym("sep.dot"));
            char *fm = tc_fg(TUI_TC_DIM, joined);
            tc_block_t blk = {.header = h, .footer_meta = fm, .state = TC_STATE_WARNING, .sections = &sec, .nsections = 1, .width = width,
                              .pad_left = -1, .pad_right = -1, .border_slot = TUI_TC_BORDER_MUTED};
            tc_output_block(&blk, out);
            free(fm);
            free(joined);
            free(h);
        }
        strvec_free(&sec.lines);
        strvec_free(&meta);
        free(subject);
        return;
    }
    tc_status_line_t sl = {.icon = limit ? TC_ST_WARNING : TC_ST_SUCCESS, .spinner = -1, .title = "AST Edit", .title_slot = -1,
                           .description = subject};
    char *header = tc_status_line(&sl);
    /* an unapplied result is a staged proposal; the bottom rail leads with that state */
    char *f_rep = tc_format_count("replacement", total), *f_file = tc_format_count("file", touched);
    char *f_searched = xasprintf("searched %lld", (long long)searched);
    char *dim_rep = tc_fg(TUI_TC_DIM, f_rep), *dim_file = tc_fg(TUI_TC_DIM, f_file), *dim_searched = tc_fg(TUI_TC_DIM, f_searched);
    char *dim_sep = tc_fg(TUI_TC_DIM, tc_sym("sep.dot"));
    sb_t foot = SB_INIT;
    if (!json_get_bool(d, "applied", false)) {
        tc_fg_sb(&foot, TUI_TC_WARNING, "proposed");
        sb_append(&foot, dim_sep);
    }
    sb_appendf(&foot, "%s%s%s%s%s", dim_rep, dim_sep, dim_file, dim_sep, dim_searched);
    free(f_rep);
    free(f_file);
    free(f_searched);
    free(dim_rep);
    free(dim_file);
    free(dim_searched);
    free(dim_sep);
    /* per-file change groups, minus the safety-cap / parse trailers */
    tc_grouped_t g;
    tc_grouped_parse(&g, text, json_get_str(d, "searchPath"), NULL);
    tc_ggroup_t *kept = xcalloc(g.ngroups + 1, sizeof *kept);
    size_t nkept = 0;
    for (size_t i = 0; i < g.ngroups; i++)
        if (!drop_group(&g, &g.groups[i], "Safety cap reached", "Parse issues:")) kept[nkept++] = g.groups[i];
    /* buildChangeBody: files apart by a blank line and without tree guides (the frame border is the container),
     * fit to the budget with the rest summarized as `… N more files` */
    tc_ggroup_t *shown;
    size_t nshown;
    char *summary;
    tc_grouped_fit(&g, kept, nkept, c->expanded ? -1 : 6, file_unit, NULL, "file", 0, 1, &shown, &nshown, &summary);
    strvec_t body = {0};
    for (size_t gi = 0; gi < nshown; gi++) {
        if (body.n) strvec_push(&body, "");
        for (size_t k = 0; k < shown[gi].n; k++) strvec_push_own(&body, edit_style(&g, shown[gi].v[k]));
    }
    if (summary) strvec_push_own(&body, tc_fg(TUI_TC_MUTED, summary));
    if (limit) strvec_push_own(&body, tc_fg(TUI_TC_WARNING, "limit reached; narrow path"));
    if (json_len(perrs)) {
        char *lab = tc_parse_issues_label(d);
        strvec_push_own(&body, tc_fg(TUI_TC_WARNING, lab));
        free(lab);
    }
    int cw = tc_block_content_width(width, -1, -1);
    tc_section_t sec = {0};
    for (size_t i = 0; i < body.n; i++) {
        if (!sec.lines.n && blank(body.v[i])) continue;
        strvec_push_own(&sec.lines, tui_truncate_to_width(body.v[i], cw, ""));
    }
    tc_block_t blk = {.header = header, .footer_meta = sb_cstr(&foot), .state = c->partial ? TC_STATE_PENDING : TC_STATE_SUCCESS, .sections = &sec,
                      .nsections = sec.lines.n ? 1 : 0, .width = width, .pad_left = -1, .pad_right = -1,
                      .border_slot = TUI_TC_BORDER_MUTED};
    tc_output_block(&blk, out);
    strvec_free(&sec.lines);
    strvec_free(&body);
    free(summary);
    free(shown);
    free(kept);
    tc_grouped_free(&g);
    free(header);
    sb_free(&foot);
    free(subject);
}

void tc_ast_init(void) {
    static const tc_presenter_t GREP = {.present = ast_grep_present}, EDIT = {.present = ast_edit_present};
    static const tc_look_t GREP_LOOK = {.paint = paint_ast_grep, .inset = true}, EDIT_LOOK = {.paint = paint_ast_edit, .margin = true};
    tc_presenter_define("ast_grep", &GREP);
    tc_presenter_define("ast_edit", &EDIT);
    tc_look_define("ast_grep", &GREP_LOOK);
    tc_look_define("ast_edit", &EDIT_LOOK);
}
