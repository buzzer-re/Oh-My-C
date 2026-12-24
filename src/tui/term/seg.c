/* seg.c - `seg`: one status-bar segment on one row: its icon (tinted by its tone), a space, then its spans. Cut at the end with an
 * ellipsis, or at the start when `term.truncate` is "start" (paths) (port of omp packages/tui/src/term/painters/seg.ts). */
#include "tui/term/kinds.h"

static void paint_seg(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *body = pt_text(cx, pt_prop(n, "spans")), *icon = pt_str(n, "icon"), *glyph = icon ? tui_sym_icon(icon) : "";
    if (*glyph) {
        glyph = pt_style(cx, pt_str(n, "tone"), glyph);
        body = *body ? pt_fmt(cx, "%s %s", glyph, body) : glyph;
    }
    if (!*body) return;
    int width = tui_paint_width(cx);
    pt_row(out, str_eq(json_sv(pt_term(n, "truncate")), "start") ? pt_cut_start(cx, body, width) : pt_cut(cx, body, width, NULL));
}

void pt_seg_init(void) { tui_painter_define("seg", paint_seg); }
