/* toast.c - `toast`: a one-row notice: the text, its `sub` muted after a dot, and the action's button (`[ Undo ]`) at the end; a
 * click on it sends the action. Timing (`ttl`) is the program's (port of omp packages/tui/src/term/painters/toast.ts). */
#include "tui/term/kinds.h"

#include <ctype.h>

/* `undo` -> `Undo`, `open-file` -> `Open file` */
static const char *action_label(tui_paint_t *cx, const char *action) {
    sb_t b = SB_INIT;
    for (const char *p = action; *p;) {
        size_t sep = strspn(p, "-_");
        if (!sep) sb_putc(&b, *p++);
        else sb_putc(&b, ' '), p += sep;
    }
    char *words = str_trim(sb_cstr(&b));
    sb_free(&b);
    *words = (char)toupper((unsigned char)*words);
    return pt_keep(cx, words);
}

static void paint_toast(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    if (width <= 0) return;
    const char *line = pt_str(n, "text"), *sub = pt_str(n, "sub"), *action = pt_str(n, "action"), *label = pt_str(n, "label");
    if (!line) line = "";
    const char *dot = tui_sym("sep.dot");
    if (sub && *sub) line = pt_fmt(cx, "%s%s", line, pt_fg(cx, TUI_TC_MUTED, pt_fmt(cx, " %s %s", *dot ? dot : "\xc2\xb7", sub)));
    const char *button = "";
    if (action && *action)
        button = pt_style(cx, "strong", pt_fg(cx, TUI_TC_ACCENT, pt_fmt(cx, "[ %s ]", label ? label : action_label(cx, action))));
    int button_width = tui_visible_width(button);
    if (!*button || button_width + 2 > width) {
        pt_row(out, pt_cut(cx, line, width, NULL));
        return;
    }
    const char *text = pt_cut(cx, line, width - button_width - 2, NULL);
    pt_row(out, pt_fmt(cx, "%s  %s", text, button));
    tui_block_hit(out, 0, tui_visible_width(text) + 2, button_width, 1, n, NULL, action);
}

void pt_toast_init(void) { tui_painter_define("toast", paint_toast); }
