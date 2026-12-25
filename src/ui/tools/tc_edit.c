/* tc_files.c - read (grouped), write and edit cards (port of omp chat/read-tool-group.ts,
 * tools/write.ts and tools/edit.ts). */
#include "ui/tools/tc.h"

#include "core/fs.h"
#include "tui/components.h"
#include "tools/readsel.h"
#include "tools/outsink.h"

#include <ctype.h>

#include "tui/ansi.h"
#include "tui/diff.h"
#include "tui/markdown.h"

/* ---------- edit ---------- */

static void diff_stats(const char *diff, int *added, int *removed, int *hunks) {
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
    diff_stats(diff, &a, &r, &h);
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

/* displayPath: an absolute path inside the working directory reads relative to it, anything else home-shortened */
static char *edit_display_path(const char *p, const char *cwd) {
    if (p && cwd && *cwd && path_is_absolute(p)) {
        char *rel = path_relative(cwd, p);
        bool inside = rel && *rel && strncmp(rel, "..", 2) && !path_is_absolute(rel);
        if (inside) return rel;
        free(rel);
    }
    return tc_shorten_path(p ? p : "");
}

static char *edit_header(int width, const char *cwd, const char *title, tc_status_t icon, const char *icon_override,
                         const char *raw_path, const char *rename, const char *suffix) {
    const char *lang = tui_lang_from_path(raw_path);
    char *ic = tc_fg(TUI_TC_MUTED, tc_lang_icon(lang ? lang : "text"));
    char *res = NULL;
    /* build; on overflow rebuild with the path middle-truncated to fit (renderEditHeader, headPath) */
    char *shown = edit_display_path(raw_path, cwd);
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
            char *rs = edit_display_path(rename, cwd);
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
    diff_stats(diff, &a, &r, &hunks);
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

void tc_edit(const tc_call_t *c, int width, strvec_t *out) {
    const json_t *d = c->details;
    const char *detail_path = json_get_str(d, "path");
    const char *raw_path = json_get_str(d, "sourcePath");
    if (!raw_path) raw_path = json_get_str(c->args, "path");
    if (!raw_path) raw_path = json_get_str(c->args, "file_path");
    char *hl_path = NULL;
    if (!raw_path && detail_path) raw_path = detail_path;
    if (!raw_path) {
        /* the first `@@:open path` header of sloppy input, else the first `[PATH#TAG]` header of hashline input */
        const char *in = json_get_str(c->args, "input");
        while (in && (*in == ' ' || *in == '\t' || *in == '\r' || *in == '\n')) in++;
        if (in && str_starts(in, "@@:open ")) {
            const char *p = in + 8, *e = p + strcspn(p, "\r\n");
            while (p < e && (*p == ' ' || *p == '\t')) p++;
            while (e > p && (e[-1] == ' ' || e[-1] == '\t')) e--;
            hl_path = xstrndup(p, (size_t)(e - p));
        } else {
            const char *lb = in ? strchr(in, '[') : NULL;
            const char *hash = lb ? strpbrk(lb, "#]") : NULL;
            if (lb && hash) hl_path = xstrndup(lb + 1, (size_t)(hash - lb - 1));
        }
        raw_path = hl_path ? hl_path : "";
    }
    const char *op = json_get_str(c->args, "op");
    if (!op) op = json_get_str(d, "op");
    const char *rename = json_get_str(c->args, "rename");
    if (!rename) rename = json_get_str(d, "move");
    const char *title = str_eq(op, "create") ? "Create" : str_eq(op, "delete") ? "Delete" : "Edit";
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
        free(hl_path);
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
        free(hl_path);
        return;
    }
    char *suffix = diff ? stats_suffix(diff) : xstrdup("");
    char *ov = !c->is_error && !c->partial ? tc_styled_sym("tool.edit", TUI_TC_ACCENT) : NULL;
    char *header = edit_header(width, c->cwd, title, c->is_error ? TC_ST_ERROR : TC_ST_SUCCESS, ov, raw_path, rename, suffix);
    int inner = MAX(1, width - 2);
    strvec_t body = {0};
    if (failed) {
        const char *et = json_get_str(d, "displayErrorText");
        char *t = et ? xstrdup(et) : json_get_str(d, "errorText") ? xstrdup(json_get_str(d, "errorText")) : tc_text_of(c->content);
        if (*t) {
            char *rt = tc_replace_tabs(t);
            strvec_t el = {0};
            tc_split_lines(rt, &el);
            for (size_t i = 0; i < el.n; i++) strvec_push_own(&body, tc_fg(TUI_TC_ERROR, el.v[i]));
            strvec_free(&el);
            free(rt);
        }
        free(t);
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
        char *p = edit_display_path(detail_path ? detail_path : raw_path, c->cwd);
        char *t = *p ? xasprintf("No changes were made to %s.", p) : xstrdup("No changes were made.");
        strvec_push_own(&body, tc_fg(TUI_TC_DIM, t));
        free(t);
        free(p);
    }
    size_t diff_rows = diff ? body.n : 0;
    if (rejected) {
        char *rt = tc_replace_tabs(rejected);
        strvec_t el = {0};
        tc_split_lines(rt, &el);
        for (size_t i = 0; i < el.n; i++) strvec_push_own(&body, tc_fg(TUI_TC_ERROR, el.v[i]));
        strvec_free(&el);
        free(rt);
    }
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
    free(hl_path);
}
