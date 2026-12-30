/* tc_edit.c - `edit` and `apply_patch`: a file change as its diff (omp ui/tools/edit.tsx, ui/styles/tools/edit.ts). The call
 * reads its target from whatever the payload grammar gives first. Not ported: previews computed while the args stream, and a
 * card per file in a terminal, which shows the changes of several files as one diff. */
#include "ui/tools/tc_files.h"

#include <ctype.h>

#include "core/fs.h"
#include "tui/ansi.h"
#include "tui/diff.h"
#include "tui/lang.h"
#include "tui/term/painters.h"

/* ---------- payload ---------- */

/* one file of a call's payload */
typedef struct {
    char *path, *rename;
    const char *op;
    sb_t change; /* a magic payload's described changes */
} entry_t;
typedef VEC(entry_t) entries_t;

static void entry_add(entries_t *out, const char *raw, const char *op) {
    char *path = str_trim(raw);
    if (*path) vec_push(out, ((entry_t){.path = path, .op = op}));
    else free(path);
}

static void entries_free(entries_t *e) {
    for (size_t i = 0; i < e->n; i++) {
        free(e->v[i].path);
        free(e->v[i].rename);
        sb_free(&e->v[i].change);
    }
    vec_free(e);
}

/* `[path#TAG]`: the path, without the hashline tag and quotes; the closing bracket may still be streaming */
static void hashline_header(entries_t *out, const char *line, size_t n) {
    const char *end = line + n;
    if (n && end[-1] == ']') end--;
    const char *hash = NULL;
    for (const char *p = line + 1; p < end; p++)
        if (*p == '#') hash = p;
    if (hash && end - hash <= 5) end = hash;
    if (end - line > 2 && (line[1] == '"' || line[1] == '\'') && end[-1] == line[1]) line++, end--;
    char *path = xstrndup(line + 1, (size_t)(end - line - 1));
    entry_add(out, path, NULL);
    free(path);
}

/* the files an `input` payload names, whichever grammar it is in: sloppy, apply_patch, magic (`# path`, then the changes in
 * words) or hashline */
typedef enum { PAYLOAD_NONE, PAYLOAD_HASHLINE, PAYLOAD_SLOPPY, PAYLOAD_PATCH, PAYLOAD_MAGIC } payload_t;
static payload_t payload_entries(const char *input, entries_t *out) {
    static const struct {
        const char *head, *op;
    } PATCH[] = {{"*** Update File: ", NULL}, {"*** Add File: ", "create"}, {"*** Delete File: ", "delete"}};
    const char *first = input + strspn(input, " \t\r\n");
    payload_t kind = str_starts(first, "*** Begin Patch") ? PAYLOAD_PATCH
                     : str_starts(first, "@@:open ")     ? PAYLOAD_SLOPPY
                     : str_starts(first, "# ")           ? PAYLOAD_MAGIC
                                                         : PAYLOAD_HASHLINE;
    bool fenced = false;
    strvec_t lines = {0};
    tc_split_lines(input, &lines);
    for (size_t i = 0; i < lines.n; i++) {
        const char *l = lines.v[i], *t = l + strspn(l, " \t");
        size_t n = strlen(l);
        while (n && isspace((unsigned char)l[n - 1])) n--;
        entry_t *cur = out->n ? &vec_last(out) : NULL;
        if (kind == PAYLOAD_SLOPPY) {
            if (str_starts(l, "@@:open ")) entry_add(out, l + 8, NULL);
        } else if (kind == PAYLOAD_PATCH) {
            for (size_t k = 0; k < ARRAY_LEN(PATCH); k++)
                if (str_starts(l, PATCH[k].head)) entry_add(out, l + strlen(PATCH[k].head), PATCH[k].op);
            if (cur && !cur->rename && str_starts(l, "*** Move to: ")) cur->rename = str_trim(l + 13);
        } else if (kind == PAYLOAD_MAGIC) {
            if (!fenced && str_starts(l, "# ") && n > 2) {
                entry_add(out, l + 2, NULL);
                continue;
            }
            if (str_starts(t, "```")) fenced = !fenced;
            if (cur) sb_appendf(&cur->change, "%s\n", l);
        } else if (*l == '[') {
            hashline_header(out, l, n);
        } else if (cur && str_eq(t, "REM")) {
            cur->op = "delete";
        } else if (cur && !cur->rename && str_starts(t, "MV ")) {
            cur->rename = str_trim(t + 3);
        }
    }
    strvec_free(&lines);
    return kind;
}

static const char *title_of(const char *op) { return str_eq(op, "create") ? "Create" : str_eq(op, "delete") ? "Delete" : "Edit"; }

static void diff_counts(const char *diff, int *added, int *removed, int *hunks);

/* ---------- presenter ---------- */

/* what the head says of a change */
typedef struct {
    const char *op, *path, *rename;
    const strvec_t *files; /* of a call that changes several */
    int64_t line;
    char *href;
    int added, removed;
    int64_t diagnostics;
    bool errored;
} head_t;

static char *shown_path(const char *path, const char *cwd) {
    char *plain = pt_sanitize(path), *shown = tc_display_path(plain, cwd);
    free(plain);
    return shown;
}

/* `Edit path:line  +8 −1  → new/path` for one file, `Edit a.ts, b.ts  +21 −4` for several; frees h->href */
static void edit_head(const tc_call_t *c, tc_view_t *v, const head_t *h) {
    bool multi = h->files && h->files->n > 1, moved = h->rename && !h->added && !h->removed && !str_eq(h->op, "delete");
    json_set_str(tc_view_head(v), "title", multi ? "Edit" : moved ? "Move" : title_of(h->op));
    if (multi) {
        strvec_t shown = {0};
        for (size_t i = 0; i < h->files->n; i++) strvec_push_own(&shown, shown_path(h->files->v[i], c->cwd));
        char *names = tc_file_names(&shown);
        tc_head_str(v, "target", names);
        free(names);
        strvec_free(&shown);
    } else if (h->path && *h->path) {
        char *shown = shown_path(h->path, c->cwd), *t = h->line ? xasprintf("%s:%lld", shown, (long long)h->line) : xstrdup(shown);
        tc_head_str(v, "target", t);
        free(t);
        free(shown);
    }
    json_set_str(v->head, "targetKind", multi ? "text" : "path");
    if (h->href && !multi) json_set_str(v->head, "href", h->href);
    if (h->added || h->removed) {
        char plus[24] = "", minus[24] = "";
        if (h->added) snprintf(plus, sizeof plus, "+%d", h->added);
        if (h->removed) snprintf(minus, sizeof minus, "\xe2\x88\x92%d", h->removed);
        char *t = xasprintf("%s%s%s", plus, h->added && h->removed ? " " : "", minus);
        tc_head_meta(v, t);
        free(t);
    }
    if (!multi && h->rename) {
        char *shown = shown_path(h->rename, c->cwd), *t = xasprintf("\xe2\x86\x92 %s", shown);
        tc_head_meta(v, t);
        free(t);
        free(shown);
    }
    if (h->diagnostics) {
        json_t *badges = json_arr(), *b = json_obj();
        json_set(b, "text", json_str_own(tc_count_text(h->diagnostics, "diagnostic")));
        json_set_str(b, "tone", h->errored ? "error" : "warning");
        json_push(badges, b);
        json_set(v->head, "badges", badges);
    }
    free(h->href);
}

static tui_node_t *diff_node(const char *diff, const char *path, bool stream) {
    tui_node_t *n = tui_node_new("diff");
    char *plain = pt_sanitize(diff);
    tui_node_set(n, "hunks", tui_diff_parse_compact(plain));
    if (path && *path) tui_node_set(n, "path", json_str_own(pt_sanitize(path)));
    if (stream) tui_node_set_bool(n, "stream", true);
    free(plain);
    return n;
}

/* FileSection: one file of several, its path and `+a −r` over its change */
static tui_node_t *file_section(const tc_call_t *c, const char *path, int added, int removed, bool error) {
    tui_node_t *n = tc_keyed(tui_node_new("section"), path, "omp.tool.edit.file");
    json_t *head = json_arr();
    char *shown = shown_path(path, c->cwd), num[24];
    json_push(head, tc_span(shown, "path"));
    if (added) snprintf(num, sizeof num, " +%d", added), json_push(head, tc_span(num, "ins"));
    if (removed) snprintf(num, sizeof num, " \xe2\x88\x92%d", removed), json_push(head, tc_span(num, "del"));
    tui_node_set(n, "head", head);
    if (error) tui_node_set_str(n, "tone", "error");
    free(shown);
    return n;
}

/* DiagnosticsSection: the messages, five of them, then `+N more` */
static tui_node_t *diagnostics_section(const json_t *diagnostics) {
    const json_t *messages = json_get_arr(diagnostics, "messages"), *m;
    if (!json_len(messages)) return NULL;
    tui_node_t *n = tc_keyed(tui_node_new("section"), "diagnostics", "omp.tool.diagnostics");
    json_t *head = json_arr();
    json_push(head, tc_span("Diagnostics", NULL));
    tui_node_set(n, "head", head);
    tui_node_set_str(n, "tone", json_get_bool(diagnostics, "errored", false) ? "error" : "warning");
    json_arr_foreach(messages, i, m) {
        char key[32], *clean = tc_clean_text(json_sv(m) ? json_sv(m) : ""), *t = i < 5 ? str_trim(clean) : xasprintf("+%zu more", json_len(messages) - 5);
        json_t *spans = json_arr();
        json_push(spans, tc_span(t, i < 5 ? NULL : "muted"));
        snprintf(key, sizeof key, i < 5 ? "u%zu" : "more", i);
        tui_node_t *row = tc_keyed(tc_spans_node(spans, i < 5 ? "word" : NULL), NULL, i < 5 ? "omp.tool.diagnostic" : "omp.tool.stats");
        tui_node_set_str(row, "key", key);
        tui_node_add(n, row);
        free(t);
        free(clean);
        if (i == 5) break;
    }
    return n;
}

/* the change `d` made to one file, below `parent` (NULL: the card itself) */
/* shownError: home paths as `~`; the model still gets them whole */
static tui_node_t *shown_error(const char *text) {
    char *shown = tc_shorten_embedded_paths(text);
    tui_node_t *n = tc_error_node(shown);
    free(shown);
    return n;
}

static void add_change(const tc_call_t *c, tc_view_t *v, tui_node_t *parent, const json_t *d, const head_t *h, bool failed, const char *error) {
    VEC(tui_node_t *) body = {0};
    const char *path = json_get_str(d, "path") ? json_get_str(d, "path") : h->path, *diff = json_get_str(d, "diff");
    const char *rejected = json_get_str(d, "rejected"), *notice = json_get_str(d, "checkoutNotice");
    if (notice) vec_push(&body, tc_note_node(notice, "muted"));
    if (failed) {
        if (error && *error) vec_push(&body, shown_error(error));
    } else if (diff && *diff) {
        vec_push(&body, diff_node(diff, path, false));
    } else if (d && !str_eq(h->op, "delete") && !str_eq(h->op, "create") && !h->rename) {
        char *shown = shown_path(path, c->cwd), *t = xasprintf("No changes were made%s%s.", *shown ? " to " : "", shown);
        vec_push(&body, tc_note_node(t, "muted"));
        free(t);
        free(shown);
    }
    if (rejected) vec_push(&body, shown_error(rejected));
    tui_node_t *diagnostics = diagnostics_section(json_get_obj(d, "diagnostics"));
    if (diagnostics) vec_push(&body, diagnostics);
    for (size_t i = 0; i < body.n; i++) {
        if (parent) tui_node_add(parent, body.v[i]);
        else tc_view_add(v, body.v[i]);
    }
    vec_free(&body);
}

static void count_diagnostics(const json_t *d, head_t *h) {
    const json_t *diagnostics = json_get_obj(d, "diagnostics");
    h->diagnostics += (int64_t)json_len(json_get_arr(diagnostics, "messages"));
    h->errored |= json_get_bool(diagnostics, "errored", false);
}

static void present_files(const tc_call_t *c, tc_view_t *v, const json_t *files) {
    const json_t *f;
    head_t all = {0};
    strvec_t paths = {0};
    json_arr_foreach(files, i, f) {
        const char *path = json_get_str(f, "sourcePath") ? json_get_str(f, "sourcePath") : json_get_str(f, "path");
        bool error = json_get_bool(f, "isError", false) || json_get_str(f, "rejected"), failed = error && !json_get_str(f, "rejected");
        head_t h = {.op = json_get_str(f, "op"), .path = path ? path : "", .rename = json_get_str(f, "move")};
        int hunks;
        if (!failed) diff_counts(json_get_str(f, "diff") ? json_get_str(f, "diff") : "", &h.added, &h.removed, &hunks);
        tui_node_t *section = file_section(c, h.path, h.added, h.removed, error);
        add_change(c, v, section, f, &h, failed, json_get_str(f, "displayErrorText") ? json_get_str(f, "displayErrorText") : json_get_str(f, "errorText"));
        tc_view_add(v, section);
        all.added += h.added;
        all.removed += h.removed;
        count_diagnostics(f, &all);
        if (error) v->tone = "error";
        strvec_push(&paths, h.path);
    }
    all.files = &paths;
    edit_head(c, v, &all);
    strvec_free(&paths);
}

/* what the args show before a result: a diff, the replacement text or a magic payload's described changes */
static void present_args(const tc_call_t *c, tc_view_t *v, const char *path, const char *op, const entries_t *entries, bool magic, head_t *h) {
    static const char *const TEXTS[] = {"diff", "newText", "new_string", "patch"};
    const char *preview = json_get_str(c->args, "previewDiff"), *diff = json_get_str(c->args, "diff"), *text = NULL;
    bool stream = !c->args_complete;
    for (size_t i = 0; !text && i < ARRAY_LEN(TEXTS); i++) text = json_get_str(c->args, TEXTS[i]);
    if (magic) {
        for (size_t i = 0; i < entries->n; i++) {
            char *change = str_trim(sb_cstr((sb_t *)&entries->v[i].change));
            tui_node_t *md = *change ? tc_keyed(tc_text_node("md", change), NULL, "omp.tool.edit.change") : NULL;
            if (md) tui_node_set_bool(md, "stream", stream && i + 1 == entries->n);
            if (entries->n > 1) {
                tui_node_t *section = file_section(c, entries->v[i].path, 0, 0, false);
                tc_add(section, md);
                md = section;
            }
            tc_view_add(v, md);
            free(change);
        }
    } else if ((preview && *preview) || (diff && *diff && op)) {
        const char *shown = preview && *preview ? preview : diff;
        int hunks;
        diff_counts(shown, &h->added, &h->removed, &hunks);
        tc_view_add(v, diff_node(shown, path, stream));
    } else if (text && *text) {
        tui_node_t *code = tc_text_node("code", text);
        if (*path) tui_node_set(code, "path", json_str_own(pt_sanitize(path)));
        tc_view_add(v, code);
    }
}

static const char *first_of(const json_t *a, const char *k1, const json_t *b, const char *k2) {
    const char *s = json_get_str(a, k1);
    return s ? s : json_get_str(b, k2);
}

/* the file the terminal's card names: a move's source, the path argument, the result's, else the payload's first sloppy or
 * hashline header; it does not know the other grammars (owned) */
static char *card_path(const tc_call_t *c, const char *input) {
    const char *p = json_get_str(c->details, "sourcePath");
    if (!p) p = json_get_str(c->args, "path");
    if (!p) p = first_of(c->args, "file_path", c->details, "path");
    if (p || !input) return xstrdup(p ? p : "");
    input += strspn(input, " \t\r\n");
    if (str_starts(input, "@@:open ")) {
        char *raw = xstrndup(input + 8, strcspn(input + 8, "\r\n")), *path = str_trim(raw);
        free(raw);
        return path;
    }
    const char *open = strchr(input, '['), *end = open ? strpbrk(open, "#]") : NULL;
    return end ? xstrndup(open + 1, (size_t)(end - open - 1)) : xstrdup("");
}

static bool edit_present(const tc_call_t *c, tc_view_t *v) {
    static const char *const DETAILS[] = {"diff", "rejected", "path", NULL}, *const NO_ARGS[] = {NULL};
    const json_t *d = c->details, *edits = json_get(c->args, "edits"), *files = json_get_arr(d, "perFileResults"), *e;
    /* `edits` maps files: anything else is a malformed call (omp a0db9466f9) */
    if (edits && !json_is_null(edits) && !json_is_arr(edits)) return tc_default_present(c, v);
    const char *input = first_of(c->args, "input", c->args, "_input");
    const json_t *first = json_is_arr(edits) ? json_at(edits, 0) : NULL;
    entries_t entries = {0};
    payload_t kind = input ? payload_entries(input, &entries) : PAYLOAD_NONE;
    const entry_t *head = entries.n ? &entries.v[0] : NULL;
    char *card = card_path(c, json_get_str(c->args, "input"));
    const char *op = first_of(c->args, "op", d, "op"), *rename = first_of(c->args, "rename", d, "move");
    tc_term_call(v, c, NO_ARGS, DETAILS);
    json_set_str(v->term, "look", "edit");
    json_set_str(v->term, "path", card);
    if (op) json_set_str(v->term, "op", op);
    if (rename) json_set_str(v->term, "rename", rename);
    /* rejected operations beside applied ones: error-styled, but the diff landed */
    bool failed = c->has_result && c->is_error && !json_get_str(d, "rejected");
    char *error = !failed ? NULL : first_of(d, "displayErrorText", d, "errorText") ? xstrdup(first_of(d, "displayErrorText", d, "errorText"))
                                                                                  : tc_text_of(c->content);
    if (error && *error) json_set(v->term, "text", json_str_own(tc_shorten_embedded_paths(error)));

    const char *path = json_get_str(d, "sourcePath");
    if (!path) path = tc_path_arg(c->args);
    if (!path) path = first_of(first, "path", d, "path");
    if (!path && head && (!c->has_result || kind == PAYLOAD_HASHLINE)) path = head->path; /* a result reads that grammar only */
    if (!path) path = "";
    head_t h = {.op = op ? op : json_get_str(first, "op"), .path = path, .rename = rename};
    if (!h.rename) h.rename = first_of(first, "rename", first, "move");
    if (!c->has_result && head) {
        if (!h.op) h.op = head->op;
        if (!h.rename) h.rename = head->rename;
    }
    if (c->has_result && json_len(files) > 1) {
        present_files(c, v, files);
    } else if (c->has_result) {
        int hunks;
        if (!failed && json_get_str(d, "diff")) diff_counts(json_get_str(d, "diff"), &h.added, &h.removed, &hunks);
        if (!failed) h.line = json_get_int(d, "firstChangedLine", 0);
        h.href = tc_file_href(json_get_str(d, "path"));
        count_diagnostics(d, &h);
        add_change(c, v, NULL, d, &h, failed, error);
        if (c->is_error) v->tone = "error";
        edit_head(c, v, &h);
    } else {
        strvec_t paths = {0};
        json_arr_foreach(edits, i, e) if (json_get_str(e, "path") && !strvec_contains(&paths, json_get_str(e, "path")))
            strvec_push(&paths, json_get_str(e, "path"));
        for (size_t i = 0; !json_is_arr(edits) && i < entries.n; i++)
            if (!strvec_contains(&paths, entries.v[i].path)) strvec_push(&paths, entries.v[i].path);
        present_args(c, v, path, json_get_str(c->args, "op"), &entries, kind == PAYLOAD_MAGIC, &h);
        h.files = &paths;
        edit_head(c, v, &h);
        strvec_free(&paths);
    }
    free(error);
    free(card);
    entries_free(&entries);
    return true;
}

/* ---------- look ---------- */

static void diff_counts(const char *diff, int *added, int *removed, int *hunks) {
    strvec_t l = {0};
    tc_split_lines(diff, &l);
    *added = *removed = *hunks = 0;
    bool in = false;
    for (size_t i = 0; i < l.n; i++) {
        bool a = l.v[i][0] == '+', r = l.v[i][0] == '-';
        if (a) (*added)++;
        if (r) (*removed)++;
        if ((a || r) && !in) {
            (*hunks)++;
            in = true;
        } else if (!(a || r)) in = false;
    }
    strvec_free(&l);
}

static char *stats_suffix(const char *diff) {
    int a, r, h;
    diff_counts(diff, &a, &r, &h);
    if (!a && !r) return xstrdup("");
    sb_t b = SB_INIT;
    sb_putc(&b, ' ');
    tc_fg_sb(&b, TUI_TC_DIM, tc_sym("format.bracketLeft"));
    if (a) {
        char *t = xasprintf("+%d", a);
        tc_fg_sb(&b, TUI_TC_TOOL_DIFF_ADDED, t);
        free(t);
    }
    if (a && r) tc_fg_sb(&b, TUI_TC_DIM, "/");
    if (r) {
        char *t = xasprintf("-%d", r);
        tc_fg_sb(&b, TUI_TC_TOOL_DIFF_REMOVED, t);
        free(t);
    }
    tc_fg_sb(&b, TUI_TC_DIM, tc_sym("format.bracketRight"));
    return sb_detach(&b);
}

/* truncateEditTitlePath: middle ellipsis */
static char *mid_trunc(const char *s, int maxw) {
    int w = tui_visible_width(s);
    if (maxw < 0 || w <= maxw) return xstrdup(s);
    int cw = maxw - 1;
    if (cw <= 0) return xstrdup("\xe2\x80\xa6");
    int head = cw / 2, tail = cw - head;
    char *h = tui_slice_cols(s, 0, head), *t = tui_slice_cols(s, w - tail, tail);
    char *r = xasprintf("%s\xe2\x80\xa6%s", h, t);
    free(h);
    free(t);
    return r;
}

/* a failure's lines, home paths as `~` */
static void error_rows(const char *text, strvec_t *body) {
    char *tabs = tc_replace_tabs(text), *shown = tc_shorten_embedded_paths(tabs);
    strvec_t lines = {0};
    tc_split_lines(shown, &lines);
    for (size_t i = 0; i < lines.n; i++) strvec_push_own(body, tc_fg(TUI_TC_ERROR, lines.v[i]));
    strvec_free(&lines);
    free(tabs), free(shown);
}

static char *edit_header(int width, const char *cwd, const char *title, tc_status_t icon, const char *icon_override,
                         const char *raw_path, const char *rename, const char *suffix) {
    const char *lang = tui_lang_from_path(raw_path);
    char *ic = tc_fg(TUI_TC_MUTED, tc_lang_icon(lang ? lang : "text"));
    char *res = NULL;
    /* build; on overflow rebuild with the path middle-truncated to fit (renderEditHeader, headPath) */
    char *shown = tc_display_path(raw_path, cwd);
    char *tabs = tc_replace_tabs(shown);
    int budget = MAX(0, width - 4 - 1 - 2);
    int pathw = tui_visible_width(tabs);
    for (int attempt = 0; attempt < 2; attempt++) {
        int cap = -1;
        if (attempt == 1) {
            int overflow = tui_visible_width(res) - budget;
            free(res);
            res = NULL;
            int count = MAX(1, (*raw_path ? 1 : 0) + (rename ? 1 : 0));
            cap = MAX(1, (pathw - overflow) / count);
        }
        char *pd = *raw_path ? mid_trunc(tabs, cap) : xstrdup("\xe2\x80\xa6");
        sb_t d = SB_INIT;
        sb_append(&d, ic);
        sb_putc(&d, ' ');
        tc_fg_sb(&d, *raw_path ? TUI_TC_ACCENT : TUI_TC_TOOL_OUTPUT, pd);
        if (rename) {
            char *rs = tc_display_path(rename, cwd);
            char *rt = mid_trunc(rs, cap);
            sb_putc(&d, ' ');
            tc_fg_sb(&d, TUI_TC_DIM, "\xe2\x86\x92");
            sb_putc(&d, ' ');
            tc_fg_sb(&d, TUI_TC_ACCENT, rt);
            free(rt);
            free(rs);
        }
        tc_status_line_t sl = {.icon = icon, .icon_override = icon_override, .spinner = -1, .title = title, .title_slot = -1,
                               .description = sb_cstr(&d)};
        char *line = tc_status_line(&sl);
        res = xasprintf("%s%s", line, suffix ? suffix : "");
        free(line);
        sb_free(&d);
        free(pd);
        if (attempt == 0 && (tui_visible_width(res) - budget <= 0 || pathw <= 1)) break;
    }
    free(tabs);
    free(shown);
    free(ic);
    return res;
}

/* truncateDiffByHunk (head mode) */
static char *truncate_diff(const char *diff, int max_hunks, int max_lines, int *hidden_hunks, int *hidden_lines) {
    strvec_t l = {0};
    tc_split_lines(diff, &l);
    int a, r, hunks;
    diff_counts(diff, &a, &r, &hunks);
    *hidden_hunks = *hidden_lines = 0;
    if ((int)l.n <= max_lines && hunks <= max_hunks) {
        strvec_free(&l);
        return xstrdup(diff);
    }
    /* keep whole segments until budget; change segments count toward hunks */
    strvec_t kept = {0};
    int kept_hunks = 0;
    size_t i = 0;
    while (i < l.n && (int)kept.n < max_lines) {
        bool ch = l.v[i][0] == '+' || l.v[i][0] == '-';
        size_t j = i;
        while (j < l.n && ((l.v[j][0] == '+' || l.v[j][0] == '-') == ch)) j++;
        if (ch) {
            if (kept_hunks >= max_hunks) break;
            kept_hunks++;
        }
        for (size_t k = i; k < j && (int)kept.n < max_lines; k++) strvec_push(&kept, l.v[k]);
        i = j;
    }
    *hidden_hunks = MAX(0, hunks - kept_hunks);
    *hidden_lines = MAX(0, (int)l.n - (int)kept.n);
    char *res = strvec_join(&kept, "\n");
    strvec_free(&kept);
    strvec_free(&l);
    return res;
}

static void paint_edit(tui_node_t *n, tui_paint_t *cx, tui_block_t *block) {
    tc_call_t call = tc_look_call(n, cx), *c = &call;
    int width = tui_paint_width(cx);
    strvec_t *out = &block->rows;
    const json_t *d = c->details;
    const char *raw_path = json_sv(tc_look_term(n, "path")), *op = json_sv(tc_look_term(n, "op")), *rename = json_sv(tc_look_term(n, "rename"));
    const char *detail_path = json_get_str(d, "path"), *title = title_of(op);
    /* rejected operations beside applied ones: error-styled, but the diff landed */
    const char *rejected = json_get_str(d, "rejected");
    bool failed = c->is_error && !rejected;
    const char *diff = failed ? NULL : json_get_str(d, "diff");
    if (diff && !*diff) diff = NULL;

    if (c->has_result && !c->partial && !c->is_error && !diff && (str_eq(op, "delete") || rename)) {
        bool del = str_eq(op, "delete");
        char *ov = tc_styled_sym(del ? "tool.delete" : "tool.move", TUI_TC_ACCENT);
        char *h = edit_header(width, c->cwd, del ? "Delete" : "Move", TC_ST_NONE, ov, raw_path, rename, NULL);
        tc_push_wrapped(out, h, width);
        free(h);
        free(ov);
        return;
    }
    if (!c->has_result) {
        /* pending call: only a live spinner fills the icon slot (a pending hourglass after it stops would read
         * as a step backwards while the edit executes); no body (omc has no streamed diff preview) */
        char *sp = c->spinner >= 0 ? xstrdup(tc_spinner_frame(c->spinner)) : NULL;
        char *h = edit_header(width, c->cwd, title, TC_ST_NONE, sp, raw_path, rename, NULL);
        free(sp);
        tc_block_t blk = {.header = h, .state = TC_STATE_PENDING, .width = width, .pad_left = 0, .pad_right = -1,
                          .border_slot = TUI_TC_BORDER_MUTED};
        tc_output_block(&blk, out);
        free(h);
        return;
    }
    char *suffix = diff ? stats_suffix(diff) : xstrdup("");
    char *ov = !c->is_error && !c->partial ? tc_styled_sym("tool.edit", TUI_TC_ACCENT) : NULL;
    char *header = edit_header(width, c->cwd, title, c->is_error ? TC_ST_ERROR : TC_ST_SUCCESS, ov, raw_path, rename, suffix);
    int inner = MAX(1, width - 2);
    strvec_t body = {0};
    if (failed) {
        if (c->text) error_rows(c->text, &body);
    } else if (diff) {
        int hh = 0, hl = 0;
        char *shown = c->expanded ? xstrdup(diff) : truncate_diff(diff, 8, 40, &hh, &hl);
        strvec_t rd = {0};
        tui_diff_rows(shown, raw_path, NULL, &rd);
        strvec_t rows = {0};
        size_t complete = 0;
        for (size_t i = 0; i < rd.n; i++) {
            strvec_t w = {0};
            tui_diff_wrap_row(rd.v[i], inner, &w);
            if (c->expanded || rows.n + w.n <= 40) {
                for (size_t k = 0; k < w.n; k++) strvec_push(&rows, w.v[k]);
                complete++;
                strvec_free(&w);
                continue;
            }
            for (size_t k = 0; rows.n < 40 && k < w.n; k++) strvec_push(&rows, w.v[k]);
            strvec_free(&w);
            break;
        }
        if (!c->expanded) hl += (int)(rd.n - complete);
        for (size_t i = 0; i < rows.n; i++) strvec_push(&body, rows.v[i]);
        if (!c->expanded && (hh > 0 || hl > 0)) {
            sb_t r = SB_INIT;
            if (hh > 0) sb_appendf(&r, "%d more hunks", hh);
            if (hl > 0) sb_appendf(&r, "%s%d more lines", hh > 0 ? ", " : "", hl);
            char *t = xasprintf("\xe2\x80\xa6 (%s) ", sb_cstr(&r));
            char *hint = tc_expand_hint();
            char *tt = xasprintf("%s%s", t, hint);
            strvec_push_own(&body, tc_fg(TUI_TC_TOOL_OUTPUT, tt));
            free(tt);
            free(hint);
            free(t);
            sb_free(&r);
        }
        strvec_free(&rows);
        strvec_free(&rd);
        free(shown);
    } else if (d && !str_eq(op, "delete") && !str_eq(op, "create") && !rename) {
        char *p = tc_display_path(detail_path ? detail_path : raw_path, c->cwd);
        char *t = *p ? xasprintf("No changes were made to %s.", p) : xstrdup("No changes were made.");
        strvec_push_own(&body, tc_fg(TUI_TC_DIM, t));
        free(t);
        free(p);
    }
    size_t diff_rows = diff ? body.n : 0;
    if (rejected) error_rows(rejected, &body);
    /* diff rows self-wrap; error/no-change rows wrap generically */
    strvec_t wrapped = {0};
    for (size_t i = 0; i < body.n; i++) {
        if (i < diff_rows) strvec_push(&wrapped, body.v[i]);
        else tui_wrap_text_with_ansi(body.v[i], inner, &wrapped);
    }
    while (wrapped.n && !*wrapped.v[0]) {
        free(wrapped.v[0]);
        memmove(wrapped.v, wrapped.v + 1, (wrapped.n - 1) * sizeof(char *));
        wrapped.n--;
    }
    tc_section_t sec = {.lines = wrapped};
    tc_block_t blk = {.header = header, .state = c->is_error ? TC_STATE_ERROR : c->partial ? TC_STATE_PENDING : TC_STATE_SUCCESS,
                      .sections = &sec, .nsections = wrapped.n ? 1 : 0, .width = width, .pad_left = 0, .pad_right = -1,
                      .border_slot = c->is_error ? TUI_TC_ERROR : TUI_TC_BORDER_MUTED};
    tc_output_block(&blk, out);
    strvec_free(&wrapped);
    strvec_free(&body);
    free(header);
    free(ov);
    free(suffix);
}

void tc_edit_init(void) {
    static const tc_presenter_t PRESENTER = {.present = edit_present, .streams_body = true};
    static const tc_look_t LOOK = {.paint = paint_edit, .margin = true, .animated = true};
    tc_presenter_define("edit", &PRESENTER);
    tc_presenter_define("apply_patch", &PRESENTER);
    tc_look_define("edit", &LOOK);
}
