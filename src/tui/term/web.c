/* web.c - `web`: a terminal cannot show a live page, so it names it: `▣ <title>`, else the URL, in `dim` (port of omp
 * packages/tui/src/term/painters/web.ts). */
#include "tui/term/kinds.h"

static void paint_web(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *title = pt_str(n, "title"), *url = pt_str(n, "url");
    pt_line(cx, out, pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "\xe2\x96\xa3 %s", title && *title ? title : url ? url : "")));
}

void pt_web_init(void) { tui_painter_define("web", paint_web); }
