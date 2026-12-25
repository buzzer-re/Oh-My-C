/* tc_misc.c - the tinted box of the custom and generic tools, and the dispatch of the tools that have no presenter yet. */
#include "ui/tools/tc.h"
#include "tui/ansi.h"
#include "tui/components.h"

/* WidthAwareText(…, paddingX 1, paddingY 1) with the state tint: the custom/generic tool box */
void tc_tinted_box(const strvec_t *body_in, int width, tui_tc_t bgs, strvec_t *out) {
    const strvec_t body = *body_in;
    int cw = MAX(1, width - 2);
    const char *bg = tui_bg_seq(NULL, bgs);
    strvec_t wrapped = {0};
    for (size_t i = 0; i < body.n; i++) tui_wrap_text_with_ansi(body.v[i], cw, &wrapped);
    sb_t blank = SB_INIT;
    tui_sb_spaces(&blank, width);
    strvec_t rows = {0};
    strvec_push(&rows, sb_cstr(&blank));
    for (size_t i = 0; i < wrapped.n; i++) {
        sb_t r = SB_INIT;
        sb_putc(&r, ' ');
        sb_append(&r, wrapped.v[i]);
        sb_putc(&r, ' ');
        tui_sb_spaces(&r, MAX(0, width - tui_visible_width(sb_cstr(&r))));
        strvec_push_own(&rows, sb_detach(&r));
    }
    strvec_push(&rows, sb_cstr(&blank));
    for (size_t i = 0; i < rows.n; i++) {
        sb_t r = SB_INIT;
        sb_append(&r, bg);
        for (const char *q = rows.v[i]; *q;) {
            if (str_starts(q, "\x1b[0m") || str_starts(q, "\x1b[49m")) {
                size_t n = q[2] == '0' ? 4 : 5;
                sb_appendn(&r, q, n);
                sb_append(&r, bg);
                q += n;
            } else sb_putc(&r, *q++);
        }
        sb_append(&r, "\x1b[49m");
        strvec_push_own(out, sb_detach(&r));
    }
    strvec_free(&rows);
    sb_free(&blank);
    strvec_free(&wrapped);
}

/* ---------- dispatch ---------- */

bool tc_wants_tick(const char *name) {
    /* bash: live elapsed clock; generic cards animate a spinner while running */
    static const char *quiet[] = {"read", "write", "edit", "grep", "glob", "todo", "web_search", "ask", "goal", "find", "ast_grep", "ast_edit", "task", "wait"};
    for (size_t i = 0; i < ARRAY_LEN(quiet); i++)
        if (str_eq(name, quiet[i])) return false;
    return true;
}

bool tc_unconverted(const tc_call_t *c) {
    static const char *const NAMES[] = {"bash", "powershell", "read", "write", "edit", "grep", "glob", "find", "ast_grep",
                                        "ast_edit", "ask", "task", "eval", "wait"};
    const char *n = c->name ? c->name : "";
    /* a presenter that throws on wrong-typed args paints the generic card (omp a0db9466f9): edit's maps `edits` */
    const json_t *edits = !strcmp(n, "edit") ? json_get(c->args, "edits") : NULL;
    if (edits && !json_is_null(edits) && !json_is_arr(edits)) return false;
    for (size_t i = 0; i < ARRAY_LEN(NAMES); i++)
        if (!strcmp(n, NAMES[i])) return true;
    return false;
}

void tc_render_unconverted(const tc_call_t *c, int width, strvec_t *out) {
    const char *n = c->name ? c->name : "";
    if (!strcmp(n, "bash") || !strcmp(n, "powershell")) { /* the Windows powershell tool draws as a command card */
        tc_bash(c, width, out);
        return;
    }
    if (!strcmp(n, "read")) tc_read(c, width, out);
    else if (!strcmp(n, "write")) tc_write(c, width, out);
    else if (!strcmp(n, "edit")) tc_edit(c, width, out);
    else if (!strcmp(n, "grep") || !strcmp(n, "glob") || !strcmp(n, "find") || !strcmp(n, "ast_grep")) {
        /* frameless search looks take the standard terminal inset, like prose and the read row (omp d03e362b39,
         * dd7aaca546: tui.tight drops it) */
        int pad = tui_padding_x(1);
        strvec_t rows = {0};
        int w = MAX(1, width - pad);
        if (!strcmp(n, "grep")) tc_grep(c, w, &rows);
        else if (!strcmp(n, "glob")) tc_glob(c, w, &rows);
        else if (!strcmp(n, "find")) tc_find(c, w, &rows);
        else tc_ast_grep(c, w, &rows);
        for (size_t i = 0; i < rows.n; i++) strvec_push_own(out, *rows.v[i] ? xasprintf("%*s%s", pad, "", rows.v[i]) : xstrdup(""));
        strvec_free(&rows);
    }
    else if (!strcmp(n, "ask")) tc_ask(c, width, out);
    else if (!strcmp(n, "ast_edit")) tc_ast_edit(c, width, out);
    else if (!strcmp(n, "task")) tc_task(c, width, out);
    else if (!strcmp(n, "eval")) tc_eval(c, width, out);
    else if (!strcmp(n, "wait")) tc_wait(c, width, out);
}
