/* tc_grouped.c - matches and changes grouped by file, as grep, ast_grep and ast_edit print them: the rows of the terminal looks
 * (omp ui/styles/tools/grouped.ts) and the nodes of the native view (ui/tools/grouped-output.tsx). */
#include "ui/tools/tc_files.h"

#include <ctype.h>

#include "tui/ansi.h"
#include "tui/markdown.h"

/* ---------- rows ---------- */

bool tc_is_url_like(const char *path) {
    /* URL_LIKE_PATH_RE: /^[a-z][a-z0-9+.-]*:\/\//i */
    const char *p = path ? path : "";
    if (!isalpha((unsigned char)*p)) return false;
    p++;
    while (isalnum((unsigned char)*p) || *p == '+' || *p == '.' || *p == '-') p++;
    return str_starts(p, "://");
}

bool tc_grouped_is_match(const char *l) {
    const char *p = l;
    while (isspace((unsigned char)*p)) p++;
    if (*p != '*') return false;
    p++;
    if (!isdigit((unsigned char)*p)) return false;
    while (isdigit((unsigned char)*p)) p++;
    return str_starts(p, "\xe2\x94\x82") || *p == ':' || *p == '|';
}

/* GROUPED_NUMBERED_LINE_RE: `*12│src`, ` 3:src`. Returns the gutter length (0: not a frame), `num` the line number. */
static size_t frame_gutter(const char *l, long *num) {
    const char *p = l;
    while (isspace((unsigned char)*p)) p++;
    if (*p == '*') p++;
    if (!isdigit((unsigned char)*p)) return 0;
    long n = strtol(p, NULL, 10);
    while (isdigit((unsigned char)*p)) p++;
    size_t g = 0;
    if (str_starts(p, "\xe2\x94\x82")) g = (size_t)(p - l) + 3;
    else if (*p == ':' || *p == '|') g = (size_t)(p - l) + 1;
    if (g && num) *num = n;
    return g;
}

/* HEADER_SUFFIX_RE: the start of a trailing `  (note)`, NULL when none */
static const char *header_suffix(const char *rest) {
    size_t n = strlen(rest);
    while (n && isspace((unsigned char)rest[n - 1])) n--;
    if (!n || rest[n - 1] != ')') return NULL;
    size_t open = n - 1;
    while (open && rest[open - 1] != '(' && rest[open - 1] != ')') open--;
    if (!open || rest[open - 1] != '(') return NULL;
    open--;
    if (!open || !isspace((unsigned char)rest[open - 1])) return NULL;
    while (open && isspace((unsigned char)rest[open - 1])) open--;
    return rest + open;
}

/* HASHLINE_TAG_SUFFIX_RE: a trailing `#TAG` exactly as the hashline store writes it (4 uppercase hex) */
static void strip_hashline_tag(char *name) {
    size_t n = strlen(name);
    if (n < 5 || name[n - 5] != '#') return;
    for (size_t i = n - 4; i < n; i++)
        if (!(isdigit((unsigned char)name[i]) || (name[i] >= 'A' && name[i] <= 'F'))) return;
    name[n - 5] = 0;
}

static bool blank_line(const char *s) {
    for (; *s; s++)
        if (!isspace((unsigned char)*s)) return false;
    return true;
}

/* classifyGroupedLines: a directory stack keyed by header depth, so a file header knows its full display path */
static void classify_rows(tc_grouped_t *g, const char *scope) {
    strvec_t dirs = {0}; /* per depth: the directory's display name with its trailing `/` */
    const char *header_lang = scope && !tc_is_url_like(scope) ? tui_lang_from_path(scope) : NULL;
    for (size_t i = 0; i < g->lines.n; i++) {
        const char *line = g->lines.v[i];
        tc_grow_t *r = &g->rows[i];
        size_t depth = strspn(line, "#");
        if (!depth || !isspace((unsigned char)line[depth])) {
            r->kind = TC_GROW_CONTENT;
            r->lang = g->lang ? g->lang : header_lang;
            continue;
        }
        const char *s = line + depth;
        while (isspace((unsigned char)*s)) s++;
        char *rest = tc_trim_end(s);
        bool url = tc_is_url_like(rest);
        while (dirs.n > depth - 1) free(dirs.v[--dirs.n]);
        while (dirs.n < depth - 1) strvec_push(&dirs, ""); /* a skipped level */
        size_t rl = strlen(rest);
        if (!url && rl && rest[rl - 1] == '/') {
            /* directory headers are always `name/`: a trailing `(…)` is part of the name, not a suffix */
            r->kind = TC_GROW_DIR;
            strvec_push(&dirs, rest);
            header_lang = NULL;
            free(rest);
            continue;
        }
        const char *suf = header_suffix(rest);
        char *target = suf ? xstrndup(rest, (size_t)(suf - rest)) : xstrdup(rest);
        char *name = xstrdup(target);
        strip_hashline_tag(name);
        r->kind = TC_GROW_FILE;
        r->url = url;
        if (suf) r->suffix = str_trim(suf);
        if (url) r->display_path = xstrdup(name);
        else {
            char *chain = strvec_join(&dirs, "");
            r->display_path = xasprintf("%s%s", chain, name);
            free(chain);
        }
        header_lang = tui_lang_from_path(r->display_path);
        free(name);
        free(target);
        free(rest);
    }
    strvec_free(&dirs);
}

/* groupLineIndicesByBlank + groupsByFile: `# dir/` rows dropped, every file row starts a group of its own;
 * rows before a group's first file row (notes, a single-file scope's matches) keep their group */
static void group_rows(tc_grouped_t *g) {
    bool has_sep = false;
    for (size_t i = 0; i < g->lines.n; i++) has_sep |= blank_line(g->lines.v[i]);
    VEC(tc_ggroup_t) out = {0};
    VEC(size_t) cur = {0};
#define FLUSH_GROUP()                                                                  \
    do {                                                                               \
        if (cur.n) {                                                                   \
            tc_ggroup_t ng = {xmalloc(cur.n * sizeof(size_t)), cur.n};                 \
            memcpy(ng.v, cur.v, cur.n * sizeof(size_t));                               \
            vec_push(&out, ng);                                                        \
            cur.n = 0;                                                                 \
        }                                                                              \
    } while (0)
    for (size_t i = 0; i < g->lines.n; i++) {
        if (blank_line(g->lines.v[i])) {
            if (has_sep) FLUSH_GROUP();
            continue;
        }
        if (g->rows[i].kind == TC_GROW_DIR) continue;
        if (g->rows[i].kind == TC_GROW_FILE) FLUSH_GROUP();
        vec_push(&cur, i);
    }
    FLUSH_GROUP();
#undef FLUSH_GROUP
    vec_free(&cur);
    g->groups = out.v;
    g->ngroups = out.n;
}

void tc_grouped_parse(tc_grouped_t *g, const char *text, const char *scope, const char *lang) {
    memset(g, 0, sizeof *g);
    g->lines = str_split(text ? text : "", "\n");
    g->rows = xcalloc(g->lines.n + 1, sizeof *g->rows);
    g->frames = xcalloc(g->lines.n + 1, sizeof *g->frames);
    /* the override only counts when the highlighter knows it */
    g->lang = lang && tui_highlight_supported(lang) ? lang : NULL;
    classify_rows(g, scope);
    group_rows(g);
}

void tc_grouped_free(tc_grouped_t *g) {
    for (size_t i = 0; i < g->lines.n; i++) {
        free(g->rows[i].display_path);
        free(g->rows[i].suffix);
        free(g->frames[i]);
    }
    for (size_t i = 0; i < g->ngroups; i++) free(g->groups[i].v);
    free(g->groups);
    free(g->rows);
    free(g->frames);
    strvec_free(&g->lines);
}

/* Source rows highlighted together: a longer run highlights chunk by chunk as rows are requested */
#define CODE_FRAME_CHUNK_ROWS 64

static bool frame_continues(const tc_grouped_t *g, size_t i) {
    if (!i || g->rows[i].kind != TC_GROW_CONTENT || g->rows[i - 1].kind != TC_GROW_CONTENT) return false;
    const char *a = g->rows[i].lang, *b = g->rows[i - 1].lang;
    if (a != b && !(a && b && !strcmp(a, b))) return false;
    long n = 0, m = 0;
    if (!frame_gutter(g->lines.v[i], &n) || !frame_gutter(g->lines.v[i - 1], &m)) return false;
    return n == m + 1;
}

char *tc_grouped_code_frame(tc_grouped_t *g, size_t index) {
    if (g->rows[index].kind != TC_GROW_CONTENT || !frame_gutter(g->lines.v[index], NULL)) return NULL;
    if (g->frames[index]) return xstrdup(g->frames[index]);
    size_t run = index;
    while (frame_continues(g, run)) run--;
    size_t start = run + (index - run) / CODE_FRAME_CHUNK_ROWS * CODE_FRAME_CHUNK_ROWS;
    size_t end = index + 1;
    while (end < start + CODE_FRAME_CHUNK_ROWS && end < g->lines.n && frame_continues(g, end)) end++;
    /* each gutter in toolOutput, the sources highlighted as one run: a multi-line string or comment keeps its colors */
    const char *lang = g->rows[index].lang;
    /* the native highlighter knows Markdown: its plain rows stay uncolored rather than taking the frame's color */
    bool plain = lang && !strcmp(lang, "markdown");
    bool known = lang && tui_highlight_supported(lang);
    strvec_t src = {0}, hl = {0};
    for (size_t r = start; r < end; r++) {
        char *t = tc_replace_tabs(g->lines.v[r] + frame_gutter(g->lines.v[r], NULL));
        strvec_push_own(&src, t);
    }
    if (known) {
        char *joined = strvec_join(&src, "\n");
        tui_highlight_code(joined, lang, NULL, &hl);
        free(joined);
    }
    for (size_t r = start; r < end; r++) {
        size_t k = r - start;
        char *gut = xstrndup(g->lines.v[r], frame_gutter(g->lines.v[r], NULL));
        char *gs = tc_fg(TUI_TC_TOOL_OUTPUT, gut);
        char *ss = plain ? xstrdup(src.v[k]) : known && k < hl.n ? xstrdup(hl.v[k]) : tc_fg(TUI_TC_TOOL_OUTPUT, src.v[k]);
        free(g->frames[r]);
        g->frames[r] = xasprintf("%s%s", gs, ss);
        free(ss);
        free(gs);
        free(gut);
    }
    strvec_free(&hl);
    strvec_free(&src);
    return xstrdup(g->frames[index]);
}

char *tc_grouped_file_row(const tc_grow_t *row) {
    char *name = tc_replace_tabs(row->display_path ? row->display_path : "");
    char *label = row->url ? tc_fg(TC_FILE_NAME_COLOR, name) : tc_styled_path(name);
    char *r;
    if (row->suffix) {
        char *st = tc_replace_tabs(row->suffix);
        char *sd = tc_fg(TUI_TC_DIM, st);
        r = xasprintf("%s %s", label, sd);
        free(sd);
        free(st);
    } else r = xstrdup(label);
    free(label);
    free(name);
    return r;
}

void tc_grouped_fit(const tc_grouped_t *g, const tc_ggroup_t *groups, size_t ngroups, int budget, tc_gunit_fn is_unit, void *ud,
                    const char *unit, int64_t total, int gap, tc_ggroup_t **shown, size_t *nshown, char **summary) {
    tc_ggroup_t *sv = xcalloc(ngroups + 1, sizeof *sv);
    *shown = sv;
    *nshown = 0;
    *summary = NULL;
    int64_t total_lines = (int64_t)(ngroups > 1 ? ngroups - 1 : 0) * gap;
    for (size_t i = 0; i < ngroups; i++) total_lines += (int64_t)groups[i].n;
    if (budget < 0 || total_lines <= budget) {
        for (size_t i = 0; i < ngroups; i++) sv[i] = groups[i];
        *nshown = ngroups;
        return;
    }
    if (budget == 0) return;
    int64_t room = budget - 1, used = 0, shown_units = 0;
    for (size_t i = 0; i < ngroups; i++) {
        int64_t lead = *nshown > 0 ? gap : 0;
        int64_t take = MIN((int64_t)groups[i].n, room - used - lead);
        if (take <= 0 || (take < MIN((int64_t)groups[i].n, 2) && *nshown > 0)) break;
        sv[*nshown].v = groups[i].v;
        sv[*nshown].n = (size_t)take;
        (*nshown)++;
        used += lead + take;
        for (int64_t k = 0; k < take; k++)
            if (is_unit(g, groups[i].v[k], ud)) shown_units++;
        if (take != (int64_t)groups[i].n) break;
    }
    int64_t all_units = total;
    if (!all_units)
        for (size_t i = 0; i < ngroups; i++)
            for (size_t k = 0; k < groups[i].n; k++)
                if (is_unit(g, groups[i].v[k], ud)) all_units++;
    int64_t hidden_units = all_units - shown_units;
    if (hidden_units > 0) {
        *summary = tc_more_items(hidden_units, unit);
        return;
    }
    int64_t hidden_lines = total_lines - used;
    if (hidden_lines > 0) *summary = tc_more_items(hidden_lines, "line");
}

void tc_grouped_tree(tc_grouped_t *g, const tc_ggroup_t *shown, size_t nshown, const char *summary, tc_gstyle_fn style, void *ud, strvec_t *out) {
    for (size_t i = 0; i < nshown; i++) {
        bool last = !summary && i + 1 == nshown;
        char *conn = tc_fg(TUI_TC_DIM, tc_sym(last ? "tree.last" : "tree.branch"));
        /* TreeView treeRowPrefix: the last row continues with bare spaces, others with a dim vertical + spaces */
        char *cp = tc_fg(TUI_TC_DIM, tc_sym("tree.vertical"));
        char *cont = last ? xstrdup("   ") : xasprintf("%s  ", cp);
        for (size_t k = 0; k < shown[i].n; k++) {
            char *st = style(g, shown[i].v[k], ud);
            char *rt = tc_replace_tabs(st);
            if (k == 0) strvec_push_own(out, xasprintf("%s %s", conn, rt));
            else strvec_push_own(out, xasprintf("%s%s", cont, rt));
            free(rt);
            free(st);
        }
        free(cont);
        free(cp);
        free(conn);
    }
    if (summary) {
        char *conn = tc_fg(TUI_TC_DIM, tc_sym("tree.last"));
        char *m = tc_fg(TUI_TC_MUTED, summary);
        strvec_push_own(out, xasprintf("%s %s", conn, m));
        free(m);
        free(conn);
    }
}

/* ---------- nodes ---------- */

char *tc_grouped_kept(const char *text, const char *a, const char *b, bool separate) {
    strvec_t lines = str_split(text ? text : "", "\n");
    sb_t out = SB_INIT;
    bool inside = false, drop = false, gap = false;
    for (size_t i = 0; i < lines.n; i++) {
        if (blank_line(lines.v[i])) {
            inside = false;
            continue;
        }
        if (!inside) {
            inside = true;
            drop = str_starts(lines.v[i], a) || str_starts(lines.v[i], b);
            gap = separate;
        }
        if (drop) continue;
        if (out.len) sb_append(&out, gap ? "\n\n" : "\n");
        gap = false;
        sb_append(&out, lines.v[i]);
    }
    strvec_free(&lines);
    return sb_detach(&out);
}

/* GAP_ROW: `    │...` between context runs that do not meet */
static bool gap_row(const char *l) {
    while (isspace((unsigned char)*l)) l++;
    return !strcmp(l, "\xe2\x94\x82...");
}

typedef struct {
    tc_view_t *view;
    tui_node_t *file; /* the open file's `col`; NULL: rows before any header */
    const char *path, *suffix;
    int64_t marks;    /* its match rows */
    size_t nblocks[2]; /* what is below the open file's path row, and what no file owns */
    sb_t text;        /* the open run of rows, numbered when `nums` has any */
    json_t *nums, *hits;
    bool started;
} walk_t;

static void walk_add(walk_t *w, tui_node_t *n) {
    if (!n) return;
    w->nblocks[!w->file]++;
    if (w->file) tui_node_add(w->file, n);
    else tc_view_add(w->view, n);
}

static void flush_rows(walk_t *w) {
    if (!w->started) return;
    if (w->nums) {
        tui_node_t *n = tc_numbered_code(sb_cstr(&w->text), 0, w->nums, w->path);
        if (n && json_len(w->hits)) tui_node_set(n, "marks", w->hits), w->hits = NULL;
        walk_add(w, n);
    } else {
        char key[24];
        snprintf(key, sizeof key, "p%zu", w->nblocks[!w->file]);
        walk_add(w, tc_keyed(tc_text_node("code", sb_cstr(&w->text)), key, NULL));
    }
    json_free(w->nums);
    json_free(w->hits);
    w->nums = w->hits = NULL;
    w->text.len = 0;
    w->started = false;
}

static void push_row(walk_t *w, const char *text, bool numbered, long num, bool mark) {
    if (w->started && numbered != (w->nums != NULL)) flush_rows(w);
    if (w->started) sb_putc(&w->text, '\n');
    w->started = true;
    sb_append(&w->text, text);
    if (!numbered) return;
    if (!w->nums) w->nums = json_arr(), w->hits = json_arr();
    json_push(w->nums, num < 0 ? json_null() : json_int(num));
    if (!mark) return;
    json_t *m = json_obj();
    json_set_int(m, "line", num);
    json_set_str(m, "tone", "accent");
    json_push(w->hits, m);
    if (w->file) w->marks++;
}

static void open_file(walk_t *w, const char *path, const char *suffix) {
    char *key = xasprintf("f:%s", path);
    w->file = tc_keyed(tui_node_new("col"), key, "omp.tool.search.file");
    free(key);
    tui_node_set_str(w->file, "gap", "xs");
    w->path = path;
    w->suffix = suffix;
    w->marks = 0;
    w->nblocks[0] = 0;
}

static void close_file(walk_t *w) {
    flush_rows(w);
    if (!w->file) return;
    char *badge = NULL, *title = NULL;
    if (w->suffix) {
        size_t n = strlen(w->suffix), lead = *w->suffix == '(', tail = n > lead && w->suffix[n - 1] == ')';
        badge = xstrndup(w->suffix + lead, n - lead - tail);
    } else if (w->marks) {
        badge = xasprintf("%lld", (long long)w->marks);
        title = tc_count_text(w->marks, "match");
    }
    tui_node_insert(w->file, 0, tc_path_row("file", w->path, NULL, badge, title));
    tc_view_add(w->view, w->file);
    free(title);
    free(badge);
    w->file = NULL;
    w->path = w->suffix = NULL;
}

void tc_grouped_nodes(tc_view_t *v, const char *text, int max_files, const char *owner) {
    tc_grouped_t g;
    tc_grouped_parse(&g, text, NULL, NULL);
    walk_t w = {.view = v};
    int files = 0;
    for (size_t i = 0; i < g.lines.n; i++) {
        const char *line = g.lines.v[i];
        const tc_grow_t *r = &g.rows[i];
        if (r->kind != TC_GROW_CONTENT) {
            owner = NULL;
            if (w.file) files++;
            close_file(&w);
            if (max_files > 0 && files >= max_files) break;
            if (r->kind == TC_GROW_FILE) open_file(&w, r->display_path, r->suffix);
            continue;
        }
        if (blank_line(line)) continue;
        if (owner) open_file(&w, owner, NULL), owner = NULL;
        long num = -1;
        size_t gutter = frame_gutter(line, &num);
        if (gap_row(line)) push_row(&w, "", true, -1, false);
        else if (gutter) push_row(&w, line + gutter, true, num, tc_grouped_is_match(line));
        else push_row(&w, line, false, 0, false);
    }
    close_file(&w);
    sb_free(&w.text);
    tc_grouped_free(&g);
}

char *tc_parse_issues_label(const json_t *details) {
    int64_t all = json_get_int(details, "parseErrorsTotal", 0);
    if (all <= 0) all = (int64_t)json_len(json_get_arr(details, "parseErrors"));
    return all > TC_PARSE_ERRORS_MAX ? xasprintf("%d / %lld parse issues", TC_PARSE_ERRORS_MAX, (long long)all)
                                     : xasprintf("%lld parse issue%s", (long long)all, all != 1 ? "s" : "");
}

void tc_parse_issues(tc_view_t *v, const json_t *details) {
    const json_t *errors = json_get_arr(details, "parseErrors"), *e;
    if (!json_len(errors)) return;
    strvec_t lines = {0};
    json_arr_foreach(errors, i, e) if (json_is_str(e)) strvec_push(&lines, json_sv(e));
    char *all = strvec_join(&lines, "\n"), *label = tc_parse_issues_label(details);
    json_t *head = json_arr();
    json_push(head, tc_span(label, "warning"));
    tui_node_t *n = tc_keyed(tui_node_new("section"), "parse-errors", NULL);
    tui_node_set(n, "head", head);
    tui_node_set_bool(n, "collapsible", true);
    tui_node_set_bool(n, "collapsed", true);
    tui_node_add(n, tc_text_node("code", all));
    tc_view_add(v, n);
    free(label);
    free(all);
    strvec_free(&lines);
}
