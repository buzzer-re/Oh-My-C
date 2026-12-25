/* tc_lsp.c - lsp (port of omp ui/tools/lsp.tsx and ui/styles/tools/lsp.ts): the action as the title, the file (and line) as the
 * target. The look draws one head line
 * `💡 LSP: <action> <file:line> (<symbol>)` with the rename's `new:<name>` and the answer's counts, over a per-answer body:
 * diagnostics as a branch tree (`🟦 src/a.ts:1:1 [error] message`), `Found N <noun>(s):` locations grouped by file with
 * their line's text, a hover's highlighted signature with its docs, any other answer as a tree of its lines. */
#include "tui/ansi.h"
#include "tui/lang.h"
#include "ui/tools/tc_common.h"

#include <ctype.h>

/* rows a Tern terminal keeps of a folded body */
#define DIAGNOSTICS_PREVIEW 8
#define TEXT_PREVIEW 4

/* Diagnostics and answer lines listed while collapsed */
#define COLLAPSED_DIAGNOSTICS 3
#define COLLAPSED_LINES 4
/* Location files, and locations per file, listed while collapsed */
#define COLLAPSED_FILES 3
#define COLLAPSED_LOCATIONS 2

/* countText: `1 error`, `2 errors`, `3 matches` */
static char *count_text(int64_t n, const char *noun) {
    size_t l = strlen(noun);
    if (n == 1) return xasprintf("%lld %s", (long long)n, noun);
    return xasprintf("%lld %s%s", (long long)n, noun, l && noun[l - 1] == 'h' ? "es" : "s");
}

/* String(value) of a JSON number or string arg (NULL for undefined / null) */
static char *arg_text(const json_t *v) {
    if (!v || json_is_null(v)) return NULL;
    return json_is_str(v) ? xstrdup(json_sv(v)) : json_dump_js(v);
}

/* lspTerm's description: `${action}${ file:line}${ (symbol)}`; the symbol drops out when a rename names the new one */
static char *lsp_description(const json_t *a, char **new_name) {
    const char *action = json_get_str(a, "action");
    if (!action || !*action) action = "lsp";
    *new_name = arg_text(json_get(a, "new_name"));
    sb_t b = SB_INIT;
    sb_append(&b, action);
    const char *file = json_get_str(a, "file");
    if (file && *file) {
        sb_appendf(&b, " %s", file);
        char *ln = arg_text(json_get(a, "line"));
        if (ln) sb_appendf(&b, ":%s", ln);
        free(ln);
    }
    const char *sym = json_get_str(a, "symbol");
    if (sym && *sym && !*new_name) sb_appendf(&b, " (%s)", sym);
    return sb_detach(&b);
}

/* treeRows: `├─ ` / `└─ ` before each item's first row, `│  ` / `   ` before the rest, every row cut to the width */
static void tree_rows(strvec_t *items, size_t n, int width, const char *ellipsis, strvec_t *out) {
    for (size_t i = 0; i < n; i++) {
        bool last = i == n - 1;
        char *branch = tc_fg(TUI_TC_DIM, tc_sym(last ? "tree.last" : "tree.branch"));
        char *vert = tc_fg(TUI_TC_DIM, tc_sym("tree.vertical"));
        char *trunk = last ? xstrdup("   ") : xasprintf("%s  ", vert);
        for (size_t r = 0; r < items[i].n; r++) {
            char *row = r == 0 ? xasprintf("%s %s", branch, items[i].v[r]) : xasprintf("%s%s", trunk, items[i].v[r]);
            strvec_push_own(out, tui_truncate_to_width(row, width, ellipsis));
            free(row);
        }
        free(trunk);
        free(vert);
        free(branch);
    }
}

/* moreItem: `… N more <noun>` muted */
static void more_item(strvec_t *item, int64_t n, const char *noun) {
    char *t = xasprintf("%s %lld more %s", "\xe2\x80\xa6", (long long)n, noun);
    strvec_push_own(item, tc_fg(TUI_TC_MUTED, t));
    free(t);
}

static void free_items(strvec_t *items, size_t n) {
    for (size_t i = 0; i < n; i++) strvec_free(&items[i]);
    free(items);
}

/* ---------- diagnostics ---------- */

/* /^(.+?:\d+:\d+)\s+\[(\w+)\]\s+(.*)$/ on a trimmed line, as `{location, severity, message}`; NULL: no diagnostic */
static json_t *parse_diag(const char *t) {
    size_t n = strlen(t);
    for (size_t i = 1; i < n; i++) {
        if (t[i] != ':' || !isdigit((unsigned char)t[i + 1])) continue;
        size_t j = i + 1;
        while (isdigit((unsigned char)t[j])) j++;
        if (t[j] != ':' || !isdigit((unsigned char)t[j + 1])) continue;
        size_t k = j + 1;
        while (isdigit((unsigned char)t[k])) k++;
        if (!isspace((unsigned char)t[k])) continue;
        size_t s = k;
        while (isspace((unsigned char)t[s])) s++;
        if (t[s] != '[') continue;
        size_t w = s + 1;
        while (isalnum((unsigned char)t[w]) || t[w] == '_') w++;
        if (w == s + 1 || t[w] != ']' || !isspace((unsigned char)t[w + 1])) continue;
        size_t m = w + 1;
        while (isspace((unsigned char)t[m])) m++;
        char *severity = xstrndup(t + s + 1, w - s - 1);
        for (char *p = severity; *p; p++) *p = (char)tolower((unsigned char)*p);
        json_t *d = json_obj();
        json_set(d, "location", json_strn(t, k));
        json_set(d, "severity", json_str_own(severity));
        json_set_str(d, "message", t + m);
        return d;
    }
    return NULL;
}

static tui_tc_t severity_color(const char *s) {
    if (str_eq(s, "error")) return TUI_TC_ERROR;
    if (str_eq(s, "warning")) return TUI_TC_WARNING;
    if (str_eq(s, "info")) return TUI_TC_ACCENT;
    return TUI_TC_MUTED;
}

/* diagnosticItem: `<icon> <path>:<line:col> [severity] message` (expanded: the message on its own row) */
static void diag_item(tui_paint_t *cx, const json_t *d, bool expanded, strvec_t *item) {
    const char *loc = json_get_str(d, "location"), *severity = json_get_str(d, "severity");
    size_t cut = strlen(loc);
    /* /^(.*?)((?::\d+){1,2})$/: the trailing `:N` / `:N:N` */
    for (int k = 0; k < 2; k++) {
        size_t e = cut;
        while (e && isdigit((unsigned char)loc[e - 1])) e--;
        if (e == cut || !e || loc[e - 1] != ':') break;
        cut = e - 1;
    }
    const char *file = pt_fmt(cx, "%.*s", (int)cut, loc), *path = pt_keep(cx, tc_styled_path(file));
    const char *head = pt_fmt(cx, "%s %s%s %s", pt_fg(cx, TUI_TC_MUTED, tc_lang_icon(tui_lang_from_path(file))), path,
                              pt_fg(cx, TUI_TC_MUTED, loc + cut), pt_fg(cx, severity_color(severity), pt_fmt(cx, "[%s]", severity)));
    const char *msg = pt_fg(cx, TUI_TC_MUTED, pt_tabs(cx, json_get_str(d, "message")));
    if (expanded) {
        strvec_push(item, head);
        strvec_push(item, msg);
    } else strvec_push(item, pt_fmt(cx, "%s %s", head, msg));
}

/* ---------- locations ---------- */

static bool all_digits(const char *s, size_t n) {
    if (!n) return false;
    for (size_t i = 0; i < n; i++)
        if (!isdigit((unsigned char)s[i])) return false;
    return true;
}

/* locationFiles: `  path:line:col` rows by file in answer order, as `{path, locations: [{line, column, text}]}`; a
 * `    N: text` context row gives the location's text when N is its line */
static json_t *location_files(const strvec_t *lines, size_t from) {
    json_t *files = json_arr(), *cur = NULL;
    for (size_t i = from; i < lines->n; i++) {
        const char *raw = lines->v[i];
        size_t n = strlen(raw);
        /* LOCATION /^ {2}(.+):(\d+):(\d+)$/ */
        if (n > 2 && raw[0] == ' ' && raw[1] == ' ') {
            size_t e = n;
            while (e && isdigit((unsigned char)raw[e - 1])) e--;
            size_t c1 = e;
            if (c1 < n && e && raw[e - 1] == ':') {
                size_t e2 = e - 1;
                while (e2 && isdigit((unsigned char)raw[e2 - 1])) e2--;
                if (e2 < e - 1 && e2 > 3 && raw[e2 - 1] == ':') {
                    char *path = xstrndup(raw + 2, e2 - 1 - 2);
                    json_t *f = NULL, *x;
                    json_arr_foreach(files, k, x) if (!f && str_eq(json_get_str(x, "path"), path)) f = x;
                    if (!f) {
                        f = json_obj();
                        json_set_str(f, "path", path);
                        json_set(f, "locations", json_arr());
                        json_push(files, f);
                    }
                    free(path);
                    cur = json_obj();
                    json_set_int(cur, "line", strtoll(raw + e2, NULL, 10));
                    json_set_int(cur, "column", strtoll(raw + c1, NULL, 10));
                    json_set_str(cur, "text", "");
                    json_push(json_get(f, "locations"), cur);
                    continue;
                }
            }
        }
        /* CONTEXT /^ {4}(\d+): ?(.*)$/ */
        if (n > 4 && !strncmp(raw, "    ", 4)) {
            size_t d = 4;
            while (isdigit((unsigned char)raw[d])) d++;
            if (all_digits(raw + 4, d - 4) && raw[d] == ':' && cur && strtoll(raw + 4, NULL, 10) == json_get_int(cur, "line", 0))
                json_set_str(cur, "text", raw + d + 1 + (raw[d + 1] == ' '));
        }
    }
    return files;
}

/* `Found N definition(s):` / type definition / implementation / reference */
static bool parse_locations_head(const char *t, int64_t *count, const char **noun) {
    if (!str_starts(t, "Found ")) return false;
    const char *p = t + 6;
    if (!isdigit((unsigned char)*p)) return false;
    char *end;
    *count = strtoll(p, &end, 10);
    if (*end != ' ') return false;
    static const char *const NOUNS[] = {"definition", "type definition", "implementation", "reference"};
    for (size_t i = 0; i < ARRAY_LEN(NOUNS); i++) {
        size_t l = strlen(NOUNS[i]);
        if (!strncmp(end + 1, NOUNS[i], l) && str_eq(end + 1 + l, "(s):")) {
            *noun = NOUNS[i];
            return true;
        }
    }
    return false;
}

static void locations_body(tui_paint_t *cx, const json_t *files, bool expanded, int width, bool *hidden, strvec_t *out) {
    size_t nfiles = json_len(files), shown = expanded ? nfiles : MIN(nfiles, (size_t)COLLAPSED_FILES);
    *hidden = nfiles > shown;
    int label_w = 0;
    const char *dim_vert = pt_fg(cx, TUI_TC_DIM, tc_sym("tree.vertical"));
#define SHOWN_OF(locs) (expanded ? json_len(locs) : MIN(json_len(locs), (size_t)COLLAPSED_LOCATIONS))
#define LABEL(l) pt_fmt(cx, "%lld:%lld", (long long)json_get_int(l, "line", 0), (long long)json_get_int(l, "column", 0))
    for (size_t i = 0; i < shown; i++) {
        const json_t *locs = json_get(json_at(files, i), "locations");
        size_t nl = SHOWN_OF(locs);
        if (nl < json_len(locs)) *hidden = true;
        for (size_t k = 0; k < nl; k++) label_w = MAX(label_w, (int)strlen(LABEL(json_at(locs, k))));
    }
    size_t nitems = shown + (shown < nfiles);
    strvec_t *items = xcalloc(nitems + 1, sizeof *items);
    for (size_t i = 0; i < shown; i++) {
        const json_t *f = json_at(files, i), *locs = json_get(f, "locations");
        const char *path = json_get_str(f, "path"), *lang = tui_lang_from_path(path);
        size_t nl = SHOWN_OF(locs);
        strvec_push(&items[i], pt_fmt(cx, "%s %s", pt_keep(cx, tc_styled_path(path)), pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "(%zu)", json_len(locs)))));
        for (size_t k = 0; k < nl; k++) {
            const json_t *l = json_at(locs, k);
            bool last = k == nl - 1;
            const char *branch = pt_fg(cx, TUI_TC_DIM, tc_sym(last ? "tree.last" : "tree.branch")), *trunk = last ? "   " : pt_fmt(cx, "%s  ", dim_vert);
            const char *label = pt_fg(cx, TUI_TC_MUTED, pt_fmt(cx, "%*s\xe2\x94\x82", label_w, LABEL(l)));
            const char *code = pt_tabs(cx, pt_keep(cx, str_trim(json_get_str(l, "text")))), *text;
            strvec_t hl = {0};
            if (lang) {
                tc_highlight(code, lang, &hl);
                text = hl.n ? hl.v[0] : "";
            } else text = pt_fg(cx, TUI_TC_MUTED, code);
            const char *row = pt_fmt(cx, "%s %s", label, text);
            strvec_free(&hl);
            strvec_t parts = {0};
            if (expanded) tui_wrap_text_with_ansi(row, MAX(1, width - 6), &parts);
            else strvec_push(&parts, row);
            for (size_t q = 0; q < parts.n; q++)
                strvec_push_own(&items[i], q == 0 ? xasprintf("%s %s", branch, parts.v[q]) : xasprintf("%s%s", trunk, parts.v[q]));
            strvec_free(&parts);
        }
    }
#undef LABEL
#undef SHOWN_OF
    if (shown < nfiles) more_item(&items[shown], (int64_t)(nfiles - shown), nfiles - shown == 1 ? "file" : "files");
    tree_rows(items, nitems, width, PT_ELLIPSIS, out);
    free_items(items, nitems);
}

/* ---------- hover ---------- */

/* hoverRows: docs muted, the fenced (/```(\w*)\n([\s\S]*?)```/) signature highlighted; `first` is the code's first row */
static void hover_rows(const char *md, strvec_t *rows, char **first) {
    const char *f = NULL, *lang = NULL, *code = NULL, *close = NULL;
    size_t lang_n = 0;
    for (const char *s = strstr(md, "```"); s && !f; s = strstr(s + 1, "```")) {
        const char *p = s + 3;
        while (isalnum((unsigned char)*p) || *p == '_') p++;
        if (*p != '\n') continue;
        const char *c = strstr(p + 1, "```");
        if (!c) break;
        f = s, lang = s + 3, lang_n = (size_t)(p - s - 3), code = p + 1, close = c;
    }
    strvec_t before = {0}, after = {0};
    if (!f) {
        char *t = str_trim(md);
        if (*t) tc_split_lines(t, &before);
        free(t);
        for (size_t i = 0; i < before.n; i++) {
            char *r = tc_replace_tabs(before.v[i]);
            strvec_push_own(rows, tc_fg(TUI_TC_MUTED, r));
            free(r);
        }
        *first = xstrdup(rows->n ? rows->v[0] : "");
        strvec_free(&before);
        return;
    }
    char *c0 = xstrndup(code, (size_t)(close - code));
    char *ct = str_trim(c0);
    char *cr = tc_replace_tabs(ct);
    char *lg = xstrndup(lang, lang_n);
    strvec_t hl = {0};
    tc_highlight(cr, *lg ? lg : NULL, &hl);
    char *b0 = xstrndup(md, (size_t)(f - md));
    char *bt = str_trim(b0), *at = str_trim(close + 3);
    if (*bt) tc_split_lines(bt, &before);
    if (*at) tc_split_lines(at, &after);
    for (size_t i = 0; i < before.n; i++) {
        char *r = tc_replace_tabs(before.v[i]);
        strvec_push_own(rows, tc_fg(TUI_TC_MUTED, r));
        free(r);
    }
    for (size_t i = 0; i < hl.n; i++) strvec_push(rows, hl.v[i]);
    for (size_t i = 0; i < after.n; i++) {
        char *r = tc_replace_tabs(after.v[i]);
        strvec_push_own(rows, tc_fg(TUI_TC_MUTED, r));
        free(r);
    }
    *first = xstrdup(hl.n ? hl.v[0] : rows->n ? rows->v[0] : "");
    strvec_free(&before);
    strvec_free(&after);
    strvec_free(&hl);
    free(at);
    free(bt);
    free(b0);
    free(lg);
    free(cr);
    free(ct);
    free(c0);
}

/* ---------- the presenter ---------- */

/* /^No .* found\.?$/ */
static bool none_found(const char *t) {
    if (!str_starts(t, "No ")) return false;
    size_t n = strlen(t);
    if (n && t[n - 1] == '.') n--;
    return n >= 9 && !strncmp(t + n - 6, " found", 6) && n - 6 >= 3;
}

/* `Type Definition` of `type_definition` */
static char *action_title(const char *action) {
    sb_t b = SB_INIT;
    bool start = true;
    for (const char *p = action && *action ? action : "lsp"; *p; p++) {
        bool gap = *p == '_' || isspace((unsigned char)*p);
        if (gap && start && b.len) continue;
        sb_putc(&b, gap ? ' ' : start ? (char)toupper((unsigned char)*p) : *p);
        start = gap;
    }
    return sb_detach(&b);
}

static void lsp_head(const json_t *a, const char *new_name, tc_view_t *v) {
    char *title = action_title(json_get_str(a, "action"));
    const char *file = json_get_str(a, "file"), *symbol = json_get_str(a, "symbol");
    tc_head_str(v, "title", title);
    if (file && *file) {
        char *line = arg_text(json_get(a, "line")), *target = line ? xasprintf("%s:%s", file, line) : xstrdup(file), *href = tc_abs_href(file);
        tc_head_str(v, "target", target);
        tc_head_str(v, "targetKind", "path");
        tc_head_str(v, "href", href);
        free(href), free(target), free(line);
    }
    if (symbol && *symbol) {
        char *meta = new_name ? xasprintf("%s \xc2\xb7 \xe2\x86\x92 %s", symbol, new_name) : xstrdup(symbol);
        tc_head_meta(v, meta);
        free(meta);
    }
    free(title);
}

static const struct {
    const char *severity, *icon, *tone;
} SEVERITIES[] = {{"error", "x-circle", "error"}, {"warning", "warn", "warning"}, {"info", "info", "info"}, {"hint", "info", "muted"}};

static tui_node_t *diagnostic_row(const json_t *d, size_t index) {
    const char *severity = json_get_str(d, "severity");
    size_t k = 2; /* info stands for a severity the list does not know */
    for (size_t i = 0; i < ARRAY_LEN(SEVERITIES); i++)
        if (str_eq(severity, SEVERITIES[i].severity)) k = i;
    tui_node_t *row = tui_node_new("row"), *icon = tui_node_new("icon"), *msg = tc_spans_node(tc_spans(json_get_str(d, "message"), NULL), "word");
    char *key = xasprintf("d%zu", index);
    tui_node_set_key(row, key);
    tui_node_set_str(row, "role", "omp.tool.diagnostic");
    tui_node_set_str(icon, "name", SEVERITIES[k].icon);
    tui_node_set_str(icon, "tone", SEVERITIES[k].tone);
    tui_node_set_str(icon, "aria", severity);
    tui_node_set_int(msg, "grow", 1);
    tui_node_add(row, icon);
    tui_node_add(row, tc_spans_node(tc_spans(json_get_str(d, "location"), "mono muted"), "none"));
    tui_node_add(row, msg);
    free(key);
    return row;
}

static void present_diagnostics(json_t *diags, tc_view_t *v) {
    json_t *facts = json_arr(), *counts = json_arr(), *d;
    for (size_t i = 0; i < ARRAY_LEN(SEVERITIES); i++) {
        int64_t n = 0;
        json_arr_foreach(diags, k, d) n += str_eq(json_get_str(d, "severity"), SEVERITIES[i].severity);
        if (!n) continue;
        char *t = count_text(n, SEVERITIES[i].severity);
        if (json_len(counts)) json_push(counts, tc_span(" \xc2\xb7 ", "dim"));
        json_push(counts, tc_span(t, SEVERITIES[i].tone));
        json_push_str(facts, t);
        if (!v->tone && i < 2) v->tone = SEVERITIES[i].tone;
        free(t);
    }
    json_t *meta = json_arr();
    json_push(meta, counts);
    json_set(tc_view_head(v), "meta", meta);
    json_arr_foreach(diags, i, d) tc_view_add(v, diagnostic_row(d, i));
    v->preview = tc_preview_lines(DIAGNOSTICS_PREVIEW);
    json_set(tc_view_term(v), "facts", facts);
    json_set(tc_view_term(v), "diagnostics", diags);
}

/* a file's locations: its row with their count, then their lines, each marked */
static tui_node_t *location_file(const json_t *file, const char *noun) {
    const char *path = json_get_str(file, "path");
    const json_t *locs = json_get(file, "locations"), *l;
    int64_t first = json_get_int(json_at(locs, 0), "line", 0);
    json_t *nums = json_arr(), *marks = json_arr();
    sb_t text = SB_INIT;
    bool contiguous = true;
    json_arr_foreach(locs, i, l) {
        int64_t line = json_get_int(l, "line", 0);
        json_t *mark = json_obj();
        contiguous &= line == first + (int64_t)i;
        json_push(nums, json_int(line));
        json_set_int(mark, "line", line);
        json_set_str(mark, "tone", "accent");
        json_push(marks, mark);
        sb_appendf(&text, "%s%s", i ? "\n" : "", json_get_str(l, "text"));
    }
    char *tally = count_text((int64_t)json_len(locs), noun), *key = xasprintf("c%lld", (long long)first);
    tui_node_t *col = tui_node_new("col"), *code = tc_text_node("code", sb_cstr(&text));
    tui_node_set_key(col, path);
    tui_node_set_str(col, "gap", "xs");
    tui_node_add(col, tc_file_row(path, path, (int64_t)json_len(locs), tally));
    tui_node_set_key(code, key);
    tui_node_set_str(code, "path", path);
    if (contiguous) {
        tui_node_set_int(code, "start", first);
        json_free(nums);
    } else tui_node_set(code, "nums", nums);
    tui_node_set_bool(code, "numbers", true);
    tui_node_set(code, "marks", marks);
    tui_node_add(col, code);
    free(key), free(tally);
    sb_free(&text);
    return col;
}

static bool lsp_present(const tc_call_t *c, tc_view_t *v) {
    char *new_name = NULL, *desc = lsp_description(c->args, &new_name);
    json_t *term = tc_view_term(v);
    lsp_head(c->args, new_name, v);
    json_set_str(term, "look", "lsp");
    json_set_str(term, "description", desc);
    tc_set_str(term, "newName", new_name);
    free(desc), free(new_name);
    if (!c->has_result) return true;
    json_set_bool(term, "result", true);
    char *text = tc_result_text(c->content);
    if (c->is_error) {
        const char *message = *text ? text : "Unknown error";
        char *first = xasprintf("\xe2\x80\x94 %.*s", (int)strcspn(message, "\n"), message);
        json_t *head = tc_view_head(v), *meta = json_get_arr(head, "meta");
        if (!meta) json_set(head, "meta", meta = json_arr());
        json_push(meta, tc_spans(first, "muted"));
        if (strchr(message, '\n')) tc_view_add(v, tc_spans_role("omp.tool.error", tc_spans(message, "error"), "word"));
        v->tone = "error";
        json_set_str(term, "message", message);
        free(first), free(text);
        return true;
    }
    strvec_t lines = {0};
    json_t *diags = json_arr();
    tc_split_lines(text, &lines);
    for (size_t i = 0; i < lines.n; i++) {
        char *t = str_trim(lines.v[i]);
        json_t *d = parse_diag(t);
        if (d) json_push(diags, d);
        free(t);
    }
    char *head = str_trim(lines.n ? lines.v[0] : "");
    int64_t count = 0;
    const char *noun = NULL;
    if (json_len(diags)) {
        present_diagnostics(diags, v);
        diags = NULL;
    } else if (parse_locations_head(head, &count, &noun)) {
        json_t *files = location_files(&lines, 1), *facts = json_arr(), *f;
        char *tally = count_text(count, noun), *nfiles = count_text((int64_t)json_len(files), "file");
        tc_head_meta(v, tally);
        json_push_str(facts, tally);
        if (json_len(files)) json_push_str(facts, nfiles);
        json_arr_foreach(files, i, f) tc_view_add(v, location_file(f, noun));
        v->preview = tc_preview_lines(DIAGNOSTICS_PREVIEW);
        json_set(term, "facts", facts);
        json_set(term, "locations", files);
        free(nfiles), free(tally);
    } else {
        size_t answers = 0, last = 0;
        for (size_t i = 0; i < lines.n; i++)
            if (lines.v[i][strspn(lines.v[i], " \t\r\n\v\f")]) answers++, last = i;
        if (answers == 1) {
            char *t = str_trim(lines.v[last]);
            if (none_found(t)) json_set_bool(term, "empty", true);
            free(t);
        }
        v->preview = tc_preview_lines(TEXT_PREVIEW);
        if (*text) tc_view_add(v, tc_text_node(strstr(text, "```") ? "md" : "ansi", text));
    }
    json_free(diags);
    free(head), free(text);
    strvec_free(&lines);
    return true;
}

/* ---------- the look ---------- */

static void diagnostics_body(const tc_facts_t *p, const json_t *diags, strvec_t *out) {
    size_t n = json_len(diags), shown = p->expanded || n <= COLLAPSED_DIAGNOSTICS ? n : COLLAPSED_DIAGNOSTICS, nitems = shown + (shown < n);
    strvec_t *items = xcalloc(nitems + 1, sizeof *items);
    for (size_t i = 0; i < shown; i++) diag_item(p->cx, json_at(diags, i), p->expanded, &items[i]);
    if (shown < n) more_item(&items[shown], (int64_t)(n - shown), "diagnostics");
    tree_rows(items, nitems, p->width, "", out);
    free_items(items, nitems);
}

/* collapsed: the first row and how many more there are; true when some are hidden */
static bool hover_body(const tc_facts_t *p, const char *md, strvec_t *out) {
    strvec_t rows = {0};
    char *first = NULL;
    hover_rows(md, &rows, &first);
    size_t hidden = rows.n && !p->expanded ? rows.n - 1 : 0;
    if (hidden) {
        tc_push_wrapped(out, first, p->width);
        tc_push_wrapped(out, pt_fg(p->cx, TUI_TC_MUTED, pt_fmt(p->cx, PT_ELLIPSIS " %zu more %s", hidden, hidden == 1 ? "line" : "lines")), p->width);
    } else
        for (size_t i = 0; i < rows.n; i++) tc_push_wrapped(out, rows.v[i], p->width);
    strvec_free(&rows);
    free(first);
    return hidden > 0;
}

/* any other answer: a tree of its lines, blank ones left out */
static void answer_body(const tc_facts_t *p, const char *text, strvec_t *out) {
    strvec_t lines = {0};
    VEC(const char *) answer = {0};
    tc_split_lines(text, &lines);
    for (size_t i = 0; i < lines.n; i++)
        if (lines.v[i][strspn(lines.v[i], " \t\r\n\v\f")]) vec_push(&answer, lines.v[i]);
    size_t shown = p->expanded || answer.n <= COLLAPSED_LINES ? answer.n : COLLAPSED_LINES, nitems = shown + (shown < answer.n);
    strvec_t *items = xcalloc(nitems + 1, sizeof *items);
    for (size_t i = 0; i < shown; i++) {
        const char *t = pt_fg(p->cx, TUI_TC_MUTED, pt_tabs(p->cx, answer.v[i]));
        /* expanded, a long line hang-wraps under its branch; collapsed, the tree cuts it */
        if (p->expanded) tui_wrap_text_with_ansi(t, MAX(1, p->width - 3), &items[i]);
        if (!items[i].n) strvec_push(&items[i], t);
    }
    if (shown < answer.n) more_item(&items[shown], (int64_t)(answer.n - shown), "lines");
    tree_rows(items, nitems, p->width, "", out);
    free_items(items, nitems);
    vec_free(&answer);
    strvec_free(&lines);
}

static void lsp_paint(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    tc_facts_t p = tc_facts(n, cx);
    const char *error = tc_term_str(&p, "message"), *desc = tc_term_str(&p, "description"), *new_name = tc_term_str(&p, "newName"),
               *tone = tc_look_str(n, "tone"), *glyph;
    const json_t *diags = tc_look_term(n, "diagnostics"), *files = tc_look_term(n, "locations");
    tui_node_t *answer = tc_look_count(n) && !error && !diags && !files ? tc_look_at(n, 0) : NULL;
    strvec_t body = {0}, facts = {0};
    bool hint = false;
    if (error) {
        strvec_t el = {0};
        tc_split_lines(error, &el);
        for (size_t i = 0; i < el.n; i++) tc_wrap_prefixed("  ", "  ", pt_fg(cx, TUI_TC_ERROR, pt_tabs(cx, el.v[i])), p.width, &body);
        strvec_free(&el);
    } else if (diags) diagnostics_body(&p, diags, &body);
    else if (json_len(files)) locations_body(cx, files, p.expanded, p.width, &hint, &body);
    else if (answer && str_eq(tui_node_kind(answer), "md")) hint = hover_body(&p, pt_str(answer, "text"), &body);
    else if (answer) answer_body(&p, pt_str(answer, "text"), &body);
    if (!tc_term_flag(&p, "result")) glyph = pt_fg(cx, TUI_TC_MUTED, tc_sym("status.pending"));
    else if (p.spinner >= 0) glyph = tc_spinner_frame(p.spinner);
    else if (str_eq(tone, "error")) glyph = pt_fg(cx, TUI_TC_ERROR, tc_sym("status.error"));
    else if (str_eq(tone, "warning") || tc_term_flag(&p, "empty")) glyph = pt_fg(cx, TUI_TC_WARNING, tc_sym("status.warning"));
    else glyph = pt_fg(cx, TUI_TC_ACCENT, tc_sym("tool.lsp"));
    const char *head = pt_fmt(cx, "%s %s: %s", glyph, pt_fg(cx, TUI_TC_ACCENT, "LSP"), pt_fg(cx, TUI_TC_MUTED, pt_tabs(cx, desc ? desc : "")));
    if (new_name) head = pt_fmt(cx, "%s %s", head, pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "new:%s", pt_tabs(cx, new_name))));
    tc_json_lines(tc_look_term(n, "facts"), &facts);
    if (facts.n) head = pt_fmt(cx, "%s %s", head, pt_fg(cx, TUI_TC_DIM, pt_keep(cx, strvec_join(&facts, " \xc2\xb7 "))));
    if (hint) head = pt_fmt(cx, "%s%s", head, pt_keep(cx, tc_expand_hint()));
    tc_push_wrapped(&out->rows, head, p.width);
    for (size_t i = 0; i < body.n; i++) strvec_push(&out->rows, body.v[i]);
    strvec_free(&facts);
    strvec_free(&body);
}

void tc_lsp_init(void) {
    static const tc_presenter_t LSP = {.present = lsp_present, .inline_ = true};
    static const tc_look_t LOOK = {.paint = lsp_paint, .margin = true, .animated = true};
    tc_presenter_define("lsp", &LSP);
    tc_look_define("lsp", &LOOK);
}
