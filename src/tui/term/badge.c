/* badge.c - `badge`: a short tone-colored chip (`[truncated]`, `[3]`) (port of omp packages/tui/src/term/painters/badge.ts). */
#include "tui/term/kinds.h"

static void paint_badge(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *text = pt_str(n, "text"), *tone = pt_str(n, "tone");
    if (text && *text) pt_line(cx, out, pt_style(cx, tone ? tone : "muted", pt_fmt(cx, "[%s]", text)));
}

void pt_badge_init(void) { tui_painter_define("badge", paint_badge); }
