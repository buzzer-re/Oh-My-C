/* card.c - `card`: its children in a rounded box with the head in the top edge (`variant:"bare"` drops the box); collapsed, a
 * card with a `preview` keeps that many body rows under a `… N more lines` row, without one it shows its head only. Also the
 * disclosure pieces `section` and the generic `tool` share (port of omp packages/tui/src/term/painters/card.ts). */
#include "tui/term/kinds.h"

void pt_body_rows(tui_node_t *n, tui_paint_t *cx, int width, strvec_t *out) {
    for (size_t i = 0; i < tui_node_count(n); i++) {
        const tui_block_t *b = tui_paint_child(cx, tui_node_at(n, i), MAX(1, width), -1);
        for (size_t r = 0; r < b->rows.n; r++) strvec_push(out, b->rows.v[r]);
    }
}

void pt_disclosed(tui_paint_t *cx, strvec_t *rows, bool collapsed, const json_t *preview) {
    if (!collapsed) return;
    size_t keep = json_is_obj(preview) ? (size_t)MAX(0, json_get_int(preview, "lines", 0)) : 0;
    if (rows->n <= keep) return;
    size_t hidden = rows->n - keep;
    while (rows->n > keep) free(vec_pop(rows));
    if (json_is_obj(preview))
        strvec_push(rows, pt_style(cx, "dim", pt_fmt(cx, PT_ELLIPSIS " %zu more line%s", hidden, hidden == 1 ? "" : "s")));
}

const char *pt_marker(tui_paint_t *cx, const tui_node_t *n) {
    if (!pt_flag(n, "collapsible")) return "";
    return pt_fmt(cx, "%s ", pt_style(cx, "dim", tui_sym(pt_flag(n, "collapsed") ? "nav.expand" : "nav.collapse")));
}

void pt_box_rows(tui_paint_t *cx, tui_block_t *out, const strvec_t *rows, int width, const char *head, const char *border) {
    if (width < 4) {
        for (size_t i = 0; i < rows->n; i++) pt_row(out, pt_cut(cx, rows->v[i], width, NULL));
        return;
    }
    int inner = width - 4;
    const char *line = pt_box("horizontal"), *label = *head ? pt_fmt(cx, " %s ", pt_cut(cx, head, MAX(0, width - 6), NULL)) : "";
    int fill = MAX(0, width - 3 - tui_visible_width(label));
    pt_row(out, pt_fmt(cx, "%s%s%s", pt_style(cx, border, pt_fmt(cx, "%s%s", pt_box("topLeft"), line)), label,
                       pt_style(cx, border, pt_fmt(cx, "%s%s", pt_repeat(cx, line, fill), pt_box("topRight")))));
    const char *side = pt_style(cx, border, pt_box("vertical"));
    for (size_t i = 0; i < rows->n; i++) pt_row(out, pt_fmt(cx, "%s %s %s", side, pt_pad(cx, rows->v[i], inner), side));
    pt_row(out, pt_style(cx, border, pt_fmt(cx, "%s%s%s", pt_box("bottomLeft"), pt_repeat(cx, line, width - 2), pt_box("bottomRight"))));
}

const char *pt_border_of(const char *tone, const char *status) {
    if (str_eq(tone, "error") || str_eq(status, "error")) return "error";
    if (str_eq(tone, "warning")) return "warning";
    if (str_eq(tone, "success")) return "success";
    if (str_eq(tone, "info") || str_eq(tone, "pending") || str_eq(status, "running") || str_eq(status, "pending")) return "accent";
    return "dim";
}

static void paint_card(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    if (width <= 0) return;
    const char *head = pt_fmt(cx, "%s%s", pt_marker(cx, n), pt_text(cx, pt_prop(n, "head")));
    bool bare = str_eq(pt_str(n, "variant"), "bare");
    strvec_t body = {0};
    pt_body_rows(n, cx, bare ? width : width - 4, &body);
    pt_disclosed(cx, &body, pt_flag(n, "collapsed"), pt_prop(n, "preview"));
    if (bare) {
        pt_line(cx, out, head);
        for (size_t i = 0; i < body.n; i++) pt_row(out, pt_cut(cx, body.v[i], width, ""));
    } else {
        pt_box_rows(cx, out, &body, width, head, pt_border_of(pt_str(n, "tone"), pt_str(n, "status")));
    }
    strvec_free(&body);
}

void pt_card_init(void) { tui_painter_define("card", paint_card); }
