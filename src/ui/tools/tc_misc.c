/* tc_misc.c - the tinted box of the custom and generic tools, and which calls spin while they run. */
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

bool tc_wants_tick(const char *name) {
    static const char *quiet[] = {"read", "write", "edit", "grep", "glob", "todo", "web_search", "ask", "goal", "find", "ast_grep", "ast_edit", "task", "wait"};
    for (size_t i = 0; i < ARRAY_LEN(quiet); i++)
        if (str_eq(name, quiet[i])) return false;
    return true;
}
