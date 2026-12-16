/* tc_lsp.c - lsp card (port of omp ui/tools/lsp.tsx lspPresenter + ui/styles/tools/lsp.ts paintLsp): one head line
 * `💡 LSP: <action> <file:line> (<symbol>)` with the rename's `new:<name>` and the answer's counts, over a per-answer body:
 * diagnostics as a branch tree (`🟦 src/a.ts:1:1 [error] message`), `Found N <noun>(s):` locations grouped by file with
 * their line's text, a hover's highlighted signature with its docs, any other answer as a tree of its lines. */
#include "ui/tools/tc.h"

#include <ctype.h>
#include <string.h>

#include "tui/ansi.h"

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

typedef struct {
    char *location, *severity, *message;
} diag_t;

/* /^(.+?:\d+:\d+)\s+\[(\w+)\]\s+(.*)$/ on a trimmed line */
static bool parse_diag(const char *t, diag_t *d) {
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
        d->location = xstrndup(t, k);
        d->severity = xstrndup(t + s + 1, w - s - 1);
        for (char *p = d->severity; *p; p++) *p = (char)tolower((unsigned char)*p);
        d->message = xstrdup(t + m);
        return true;
    }
    return false;
}

static tui_tc_t severity_color(const char *s) {
    if (str_eq(s, "error")) return TUI_TC_ERROR;
    if (str_eq(s, "warning")) return TUI_TC_WARNING;
    if (str_eq(s, "info")) return TUI_TC_ACCENT;
    return TUI_TC_MUTED;
}

/* diagnosticItem: `<icon> <path>:<line:col> [severity] message` (expanded: the message on its own row) */
static void diag_item(const diag_t *d, bool expanded, strvec_t *item) {
    const char *loc = d->location;
    size_t n = strlen(loc), cut = n;
    /* /^(.*?)((?::\d+){1,2})$/: the trailing `:N` / `:N:N` */
    for (int k = 0; k < 2; k++) {
        size_t e = cut;
        while (e && isdigit((unsigned char)loc[e - 1])) e--;
        if (e == cut || !e || loc[e - 1] != ':') break;
        cut = e - 1;
    }
    char *file = xstrndup(loc, cut);
    char *icon = tc_fg(TUI_TC_MUTED, tc_lang_icon(tui_lang_from_path(file)));
    char *path = tc_styled_path(file);
    char *pos = tc_fg(TUI_TC_MUTED, loc + cut);
    char *tag0 = xasprintf("[%s]", d->severity);
    char *tag = tc_fg(severity_color(d->severity), tag0);
    char *head = xasprintf("%s %s%s %s", icon, path, pos, tag);
    char *mt = tc_replace_tabs(d->message);
    char *msg = tc_fg(TUI_TC_MUTED, mt);
    if (expanded) {
        strvec_push(item, head);
        strvec_push(item, msg);
    } else strvec_push_own(item, xasprintf("%s %s", head, msg));
    free(msg);
    free(mt);
    free(head);
    free(tag);
    free(tag0);
    free(pos);
    free(path);
    free(icon);
    free(file);
}

/* ---------- locations ---------- */

typedef struct {
    int64_t line, column;
    char *text;
} loc_t;

typedef struct {
    char *path;
    VEC(loc_t) locs;
} locfile_t;

typedef VEC(locfile_t) locfiles_t;

static bool all_digits(const char *s, size_t n) {
    if (!n) return false;
    for (size_t i = 0; i < n; i++)
        if (!isdigit((unsigned char)s[i])) return false;
    return true;
}

/* locationFiles: `  path:line:col` rows by file in answer order; a `    N: text` context row gives the location's text
 * when N is its line */
static void location_files(const strvec_t *lines, size_t from, locfiles_t *files) {
    loc_t *cur = NULL;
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
                    locfile_t *f = NULL;
                    for (size_t k = 0; k < files->n && !f; k++)
                        if (str_eq(files->v[k].path, path)) f = &files->v[k];
                    if (!f) {
                        vec_push(files, ((locfile_t){.path = path}));
                        f = &files->v[files->n - 1];
                    } else free(path);
                    loc_t l = {.line = strtoll(raw + e2, NULL, 10), .column = strtoll(raw + c1, NULL, 10), .text = xstrdup("")};
                    vec_push(&f->locs, l);
                    cur = &f->locs.v[f->locs.n - 1];
                    continue;
                }
            }
        }
        /* CONTEXT /^ {4}(\d+): ?(.*)$/ */
        if (n > 4 && !strncmp(raw, "    ", 4)) {
            size_t d = 4;
            while (isdigit((unsigned char)raw[d])) d++;
            if (all_digits(raw + 4, d - 4) && raw[d] == ':' && cur && strtoll(raw + 4, NULL, 10) == cur->line) {
                const char *t = raw + d + 1;
                if (*t == ' ') t++;
                free(cur->text);
                cur->text = xstrdup(t);
            }
        }
    }
}

static void location_files_free(locfiles_t *files) {
    for (size_t i = 0; i < files->n; i++) {
        for (size_t k = 0; k < files->v[i].locs.n; k++) free(files->v[i].locs.v[k].text);
        vec_free(&files->v[i].locs);
        free(files->v[i].path);
    }
    vec_free(files);
}

/* `Found N definition(s):` / type definition / implementation / reference */
static bool parse_locations_head(const char *t, int64_t *count, char **noun) {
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
            *noun = xstrdup(NOUNS[i]);
            return true;
        }
    }
    return false;
}

static void locations_body(const locfiles_t *files, bool expanded, int width, bool *hidden, strvec_t *out) {
    size_t shown = expanded ? files->n : MIN(files->n, (size_t)COLLAPSED_FILES);
    *hidden = files->n > shown;
    int label_w = 0;
    for (size_t i = 0; i < shown; i++) {
        size_t nl = expanded ? files->v[i].locs.n : MIN(files->v[i].locs.n, (size_t)COLLAPSED_LOCATIONS);
        if (nl < files->v[i].locs.n) *hidden = true;
        for (size_t k = 0; k < nl; k++) {
            char b[64];
            int w = snprintf(b, sizeof b, "%lld:%lld", (long long)files->v[i].locs.v[k].line, (long long)files->v[i].locs.v[k].column);
            label_w = MAX(label_w, w);
        }
    }
    size_t nitems = shown + (shown < files->n);
    strvec_t *items = xcalloc(nitems + 1, sizeof *items);
    for (size_t i = 0; i < shown; i++) {
        const locfile_t *f = &files->v[i];
        size_t nl = expanded ? f->locs.n : MIN(f->locs.n, (size_t)COLLAPSED_LOCATIONS);
        const char *lang = tui_lang_from_path(f->path);
        char *p = tc_styled_path(f->path);
        char *cnt0 = xasprintf("(%zu)", f->locs.n);
        char *cnt = tc_fg(TUI_TC_DIM, cnt0);
        strvec_push_own(&items[i], xasprintf("%s %s", p, cnt));
        free(cnt);
        free(cnt0);
        free(p);
        for (size_t k = 0; k < nl; k++) {
            bool last = k == nl - 1;
            char *branch = tc_fg(TUI_TC_DIM, tc_sym(last ? "tree.last" : "tree.branch"));
            char *vert = tc_fg(TUI_TC_DIM, tc_sym("tree.vertical"));
            char *trunk = last ? xstrdup("   ") : xasprintf("%s  ", vert);
            char lb[64];
            snprintf(lb, sizeof lb, "%lld:%lld", (long long)f->locs.v[k].line, (long long)f->locs.v[k].column);
            char *lab0 = xasprintf("%*s\xe2\x94\x82", label_w, lb);
            char *label = tc_fg(TUI_TC_MUTED, lab0);
            char *t0 = str_trim(f->locs.v[k].text);
            char *code = tc_replace_tabs(t0);
            char *text;
            strvec_t hl = {0};
            if (lang) {
                tc_highlight(code, lang, &hl);
                text = xstrdup(hl.n ? hl.v[0] : "");
            } else text = tc_fg(TUI_TC_MUTED, code);
            strvec_free(&hl);
            char *row = xasprintf("%s %s", label, text);
            strvec_t parts = {0};
            if (expanded) tui_wrap_text_with_ansi(row, MAX(1, width - 6), &parts);
            else strvec_push(&parts, row);
            for (size_t q = 0; q < parts.n; q++)
                strvec_push_own(&items[i], q == 0 ? xasprintf("%s %s", branch, parts.v[q]) : xasprintf("%s%s", trunk, parts.v[q]));
            strvec_free(&parts);
            free(row);
            free(text);
            free(code);
            free(t0);
            free(label);
            free(lab0);
            free(trunk);
            free(vert);
            free(branch);
        }
    }
    if (shown < files->n) {
        size_t more = files->n - shown;
        more_item(&items[shown], (int64_t)more, more == 1 ? "file" : "files");
    }
    tree_rows(items, nitems, width, "\xe2\x80\xa6", out);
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

/* ---------- paintLsp ---------- */

/* /^No .* found\.?$/ */
static bool none_found(const char *t) {
    if (!str_starts(t, "No ")) return false;
    size_t n = strlen(t);
    if (n && t[n - 1] == '.') n--;
    return n >= 9 && !strncmp(t + n - 6, " found", 6) && n - 6 >= 3;
}

void tc_lsp(const tc_call_t *c, int width, strvec_t *out) {
    char *new_name = NULL;
    char *desc = lsp_description(c->args, &new_name);
    strvec_t facts = {0}, body = {0};
    const char *glyph_key = "status.pending";
    tui_tc_t glyph_slot = TUI_TC_MUTED;
    bool spin = false, hint = false;
    if (c->has_result) {
        glyph_key = "tool.lsp", glyph_slot = TUI_TC_ACCENT;
        spin = c->partial && c->spinner >= 0;
        /* resultText: the text blocks joined by newlines */
        sb_t all = SB_INIT;
        const json_t *tb;
        bool any = false;
        json_arr_foreach(c->content, bi, tb) if (str_eq(json_get_str(tb, "type"), "text") && json_get_str(tb, "text")) {
            if (any) sb_putc(&all, '\n');
            sb_append(&all, json_get_str(tb, "text"));
            any = true;
        }
        const char *text = sb_cstr(&all);
        strvec_t lines = {0};
        tc_split_lines(text, &lines);
        if (c->is_error) {
            glyph_key = "status.error", glyph_slot = TUI_TC_ERROR;
            strvec_t el = {0};
            tc_split_lines(*text ? text : "Unknown error", &el);
            for (size_t i = 0; i < el.n; i++) {
                char *r = tc_replace_tabs(el.v[i]);
                char *e = tc_fg(TUI_TC_ERROR, r);
                tc_wrap_prefixed("  ", "  ", e, width, &body);
                free(e);
                free(r);
            }
            strvec_free(&el);
        } else {
            VEC(diag_t) diags = {0};
            for (size_t i = 0; i < lines.n; i++) {
                char *t = str_trim(lines.v[i]);
                diag_t d;
                if (parse_diag(t, &d)) vec_push(&diags, d);
                free(t);
            }
            char *l0 = lines.n ? str_trim(lines.v[0]) : xstrdup("");
            int64_t lcount = 0;
            char *noun = NULL;
            if (diags.n) {
                static const char *const SEV[] = {"error", "warning", "info", "hint"};
                int64_t counts[4] = {0};
                for (size_t i = 0; i < diags.n; i++)
                    for (int k = 0; k < 4; k++)
                        if (str_eq(diags.v[i].severity, SEV[k])) counts[k]++;
                if (counts[0]) glyph_key = "status.error", glyph_slot = TUI_TC_ERROR;
                else if (counts[1]) glyph_key = "status.warning", glyph_slot = TUI_TC_WARNING;
                for (int k = 0; k < 4; k++)
                    if (counts[k]) strvec_push_own(&facts, count_text(counts[k], SEV[k]));
                size_t shown = c->expanded || diags.n <= COLLAPSED_DIAGNOSTICS ? diags.n : COLLAPSED_DIAGNOSTICS;
                size_t nitems = shown + (shown < diags.n);
                strvec_t *items = xcalloc(nitems + 1, sizeof *items);
                for (size_t i = 0; i < shown; i++) diag_item(&diags.v[i], c->expanded, &items[i]);
                if (shown < diags.n) more_item(&items[shown], (int64_t)(diags.n - shown), "diagnostics");
                tree_rows(items, nitems, width, "", &body);
                free_items(items, nitems);
            } else if (parse_locations_head(l0, &lcount, &noun)) {
                locfiles_t files = {0};
                location_files(&lines, 1, &files);
                strvec_push_own(&facts, count_text(lcount, noun));
                if (files.n) strvec_push_own(&facts, count_text((int64_t)files.n, "file"));
                if (files.n) locations_body(&files, c->expanded, width, &hint, &body);
                location_files_free(&files);
            } else if (strstr(text, "```")) {
                strvec_t rows = {0};
                char *first = NULL;
                hover_rows(text, &rows, &first);
                size_t hidden = rows.n ? rows.n - 1 : 0;
                strvec_t shown = {0};
                if (!c->expanded && hidden > 0) {
                    hint = true;
                    strvec_push(&shown, first);
                    char *m = xasprintf("%s %zu more %s", "\xe2\x80\xa6", hidden, hidden == 1 ? "line" : "lines");
                    strvec_push_own(&shown, tc_fg(TUI_TC_MUTED, m));
                    free(m);
                } else
                    for (size_t i = 0; i < rows.n; i++) strvec_push(&shown, rows.v[i]);
                for (size_t i = 0; i < shown.n; i++) tc_push_wrapped(&body, shown.v[i], width);
                strvec_free(&shown);
                strvec_free(&rows);
                free(first);
            } else {
                strvec_t answer = {0};
                for (size_t i = 0; i < lines.n; i++) {
                    char *t = str_trim(lines.v[i]);
                    if (*t) strvec_push(&answer, lines.v[i]);
                    free(t);
                }
                if (answer.n == 1) {
                    char *t = str_trim(answer.v[0]);
                    if (none_found(t)) glyph_key = "status.warning", glyph_slot = TUI_TC_WARNING;
                    free(t);
                }
                size_t shown = c->expanded || answer.n <= COLLAPSED_LINES ? answer.n : COLLAPSED_LINES;
                size_t nitems = shown + (shown < answer.n);
                strvec_t *items = xcalloc(nitems + 1, sizeof *items);
                for (size_t i = 0; i < shown; i++) {
                    char *r = tc_replace_tabs(answer.v[i]);
                    char *t = tc_fg(TUI_TC_MUTED, r);
                    /* expanded, a long line hang-wraps under its branch; collapsed, the tree cuts it */
                    if (c->expanded) tui_wrap_text_with_ansi(t, MAX(1, width - 3), &items[i]);
                    if (!items[i].n) strvec_push(&items[i], t);
                    free(t);
                    free(r);
                }
                if (shown < answer.n) more_item(&items[shown], (int64_t)(answer.n - shown), "lines");
                tree_rows(items, nitems, width, "", &body);
                free_items(items, nitems);
                strvec_free(&answer);
            }
            free(noun);
            free(l0);
            for (size_t i = 0; i < diags.n; i++) free(diags.v[i].location), free(diags.v[i].severity), free(diags.v[i].message);
            vec_free(&diags);
        }
        strvec_free(&lines);
        sb_free(&all);
    }
    sb_t h = SB_INIT;
    if (spin) sb_append(&h, tc_spinner_frame(c->spinner));
    else {
        char *g = tc_styled_sym(glyph_key, glyph_slot);
        sb_append(&h, g);
        free(g);
    }
    sb_putc(&h, ' ');
    tc_fg_sb(&h, TUI_TC_ACCENT, "LSP");
    sb_append(&h, ": ");
    char *dr = tc_replace_tabs(desc);
    tc_fg_sb(&h, TUI_TC_MUTED, dr);
    free(dr);
    if (new_name) {
        char *nr = tc_replace_tabs(new_name);
        char *nn = xasprintf("new:%s", nr);
        sb_putc(&h, ' ');
        tc_fg_sb(&h, TUI_TC_DIM, nn);
        free(nn);
        free(nr);
    }
    if (facts.n) {
        char *j = strvec_join(&facts, " \xc2\xb7 ");
        sb_putc(&h, ' ');
        tc_fg_sb(&h, TUI_TC_DIM, j);
        free(j);
    }
    if (hint) {
        char *e = tc_expand_hint();
        sb_append(&h, e);
        free(e);
    }
    tc_push_wrapped(out, sb_cstr(&h), width);
    for (size_t i = 0; i < body.n; i++) strvec_push(out, body.v[i]);
    sb_free(&h);
    strvec_free(&body);
    strvec_free(&facts);
    free(desc);
    free(new_name);
}
