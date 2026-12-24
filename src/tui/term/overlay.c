/* overlay.c - `overlay`: a floating sheet: a rounded frame with `head` set into its top border and its children stacked inside,
 * one column of inset each side. The backend sizes and places it; a fixed height is filled (port of omp
 * packages/tui/src/term/painters/overlay.ts). */
#include "tui/term/kinds.h"

static void paint_overlay(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx), height = tui_paint_height(cx), inner = width - 4;
    if (width < 4 || height == 0) return;
    const char *line = pt_box("horizontal"), *head = pt_text(cx, pt_prop(n, "head"));
    if (*head) {
        const char *shown = pt_cut(cx, pt_fmt(cx, " %s ", head), inner, NULL);
        pt_row(out, pt_fmt(cx, "%s%s%s", pt_fg(cx, TUI_TC_BORDER, pt_fmt(cx, "%s%s", pt_box("topLeft"), line)),
                           pt_style(cx, "strong", pt_fg(cx, TUI_TC_ACCENT, shown)),
                           pt_fg(cx, TUI_TC_BORDER, pt_fmt(cx, "%s%s", pt_repeat(cx, line, width - 3 - tui_visible_width(shown)), pt_box("topRight")))));
    } else {
        pt_row(out, pt_fg(cx, TUI_TC_BORDER, pt_fmt(cx, "%s%s%s", pt_box("topLeft"), pt_repeat(cx, line, width - 2), pt_box("topRight"))));
    }
    const char *side = pt_fg(cx, TUI_TC_BORDER, pt_box("vertical"));
    for (size_t i = 0; i < tui_node_count(n); i++) {
        const tui_block_t *b = tui_paint_child(cx, tui_node_at(n, i), inner, -1);
        int at = (int)out->rows.n;
        if (b->cursor_row >= 0) {
            out->cursor_row = b->cursor_row + at;
            out->cursor_col = b->cursor_col + 2;
        }
        tui_block_hits(out, b, at, 2);
        for (size_t r = 0; r < b->rows.n; r++) pt_row(out, pt_fmt(cx, "%s %s %s", side, pt_pad(cx, b->rows.v[r], inner), side));
    }
    while ((int)out->rows.n < height - 1) pt_row(out, pt_fmt(cx, "%s %*s %s", side, inner, "", side));
    pt_row(out, pt_fg(cx, TUI_TC_BORDER, pt_fmt(cx, "%s%s%s", pt_box("bottomLeft"), pt_repeat(cx, line, width - 2), pt_box("bottomRight"))));
}

void pt_overlay_init(void) { tui_painter_define("overlay", paint_overlay); }
