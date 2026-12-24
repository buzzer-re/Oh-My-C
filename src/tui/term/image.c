/* image.c - `image`: its `alt` text in `muted`, cut to the width: what omp draws where the terminal cannot show the picture
 * (port of the fallback of omp packages/tui/src/term/painters/image.ts). Pictures are drawn by omc's own components
 * (tui/termcaps.h) until one is described as a node: the painter then needs the registered blob's bytes. */
#include "tui/term/kinds.h"

static void paint_image(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *alt = pt_str(n, "alt");
    if (tui_paint_height(cx) != 0) pt_row(out, pt_cut(cx, pt_fg(cx, TUI_TC_MUTED, alt ? alt : "[Image]"), tui_paint_width(cx), NULL));
}

void pt_image_init(void) { tui_painter_define("image", paint_image); }
