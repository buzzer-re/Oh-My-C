/* icon.c - `icon`: a named glyph of the symbol preset, tinted by its tone (port of omp
 * packages/tui/src/term/painters/icon.ts). */
#include "tui/term/kinds.h"

static void paint_icon(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *name = pt_str(n, "name");
    pt_line(cx, out, pt_style(cx, pt_str(n, "tone"), name ? tui_sym_icon(name) : ""));
}

void pt_icon_init(void) { tui_painter_define("icon", paint_icon); }
