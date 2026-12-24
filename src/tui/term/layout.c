/* layout.c - `col`, `row`, `spacer`, `rule`, `text`, `canvas` and `rows` (port of omp packages/tui/src/term/painters/
 * layout.ts). Generic looks for the structural vocabulary; a screen that needs another look defines a role. */
#include "tui/term/kinds.h"

#include <math.h>

/* ---------- col ---------- */

void pt_stack(tui_block_t *out, const tui_block_t *const *blocks, size_t n, int gap) {
    bool open = true;
    int stable = 0;
    for (size_t i = 0; i < n; i++) {
        const tui_block_t *b = blocks[i];
        if (b->rows.n == 0) continue;
        if (out->rows.n)
            for (int g = 0; g < gap; g++) pt_row(out, "");
        int top = (int)out->rows.n;
        tui_block_append(out, b, 0);
        if (open) {
            int head = MIN(b->stable, (int)b->rows.n);
            if (head > 0) stable = top + head;
            open = head == (int)b->rows.n;
        }
    }
    out->stable = stable;
}

static void paint_col(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    size_t count = tui_node_count(n);
    const tui_block_t **blocks = xmalloc((count + 1) * sizeof *blocks);
    for (size_t i = 0; i < count; i++) blocks[i] = tui_paint_child(cx, tui_node_at(n, i), tui_paint_width(cx), -1);
    pt_stack(out, blocks, count, pt_space_rows(pt_str(n, "gap")));
    free(blocks);
}

/* ---------- row ---------- */

static double num_prop(const tui_node_t *n, const char *key, double def) { return json_get_num(tui_node_props(n), key, def); }

/* Horizontal flex: children get their natural width (`basis` or content), spare cells go to `grow`, overflow is taken from
 * `shrink`. Rows align at the top and are padded to their column's width. */
static void paint_row(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int count = (int)tui_node_count(n);
    if (count == 0) return;
    int width = tui_paint_width(cx), gap = pt_space_rows(pt_str(n, "gap"));
    int available = MAX(0, width - gap * (count - 1));
    int *widths = xcalloc((size_t)count, sizeof *widths), total = 0;
    for (int i = 0; i < count; i++) {
        tui_node_t *c = tui_node_at(n, (size_t)i);
        const json_t *basis = pt_prop(c, "basis");
        if (json_is_num(basis)) {
            widths[i] = (int)json_d2i(basis->u.num.d);
        } else {
            const tui_block_t *b = tui_paint_child(cx, c, available, -1);
            for (size_t r = 0; r < b->rows.n; r++) widths[i] = MAX(widths[i], tui_visible_width(b->rows.v[r]));
        }
        total += widths[i];
    }
    if (total < available) {
        double grow_total = 0;
        for (int i = 0; i < count; i++) grow_total += num_prop(tui_node_at(n, (size_t)i), "grow", 0);
        if (grow_total > 0) {
            int free_cells = available - total, spare = free_cells;
            for (int i = 0; i < count && spare > 0; i++) {
                double grow = num_prop(tui_node_at(n, (size_t)i), "grow", 0);
                int share = i == count - 1 ? spare : MIN(spare, (int)floor(free_cells * grow / grow_total));
                widths[i] += share;
                spare -= share;
            }
            total = available;
        }
    } else if (total > available) {
        int excess = total - available;
        for (int i = count - 1; i >= 0 && excess > 0; i--) {
            if (num_prop(tui_node_at(n, (size_t)i), "shrink", 1) == 0) continue;
            int take = MIN(excess, widths[i]);
            widths[i] -= take;
            excess -= take;
        }
        total = available;
    }
    static const tui_block_t EMPTY = {.cursor_row = -1};
    const tui_block_t **blocks = xmalloc((size_t)count * sizeof *blocks);
    size_t height = 0;
    for (int i = 0; i < count; i++) {
        blocks[i] = widths[i] > 0 ? tui_paint_child(cx, tui_node_at(n, (size_t)i), widths[i], -1) : &EMPTY;
        height = MAX(height, blocks[i]->rows.n);
    }
    int lead = 0, between = gap, slack = MAX(0, width - total - gap * (count - 1));
    const char *justify = pt_str(n, "justify");
    if (str_eq(justify, "end")) lead = slack;
    else if (str_eq(justify, "between") && count > 1) between = gap + slack / (count - 1);
    for (size_t r = 0; r < height; r++) {
        sb_t line = SB_INIT;
        bool blank = true;
        tui_sb_spaces(&line, lead);
        for (int i = 0; i < count; i++) {
            if (i > 0) tui_sb_spaces(&line, between);
            const char *cell = r < blocks[i]->rows.n ? blocks[i]->rows.v[r] : "";
            blank = blank && !cell[strspn(cell, " \t")];
            sb_append(&line, i == count - 1 ? cell : pt_pad(cx, cell, widths[i]));
        }
        if (blank) sb_clear(&line);
        strvec_push_own(&out->rows, sb_detach(&line));
    }
    int col = lead;
    for (int i = 0; i < count; i++) {
        if (out->cursor_row < 0 && blocks[i]->cursor_row >= 0) {
            out->cursor_row = blocks[i]->cursor_row;
            out->cursor_col = blocks[i]->cursor_col + col;
        }
        tui_block_hits(out, blocks[i], 0, col);
        col += widths[i] + between;
    }
    free(blocks);
    free(widths);
}

/* ---------- spacer, rule, text ---------- */

static void paint_spacer(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *size = pt_str(n, "size");
    for (int i = pt_space_rows(size ? size : "sm"); i > 0; i--) pt_row(out, "");
}

static void paint_rule(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx), room = width - 5;
    const char *line = pt_box("horizontal"), *label = pt_text(cx, pt_prop(n, "label"));
    if (!*label || room < 1) {
        pt_row(out, pt_fg(cx, TUI_TC_BORDER, pt_repeat(cx, line, width)));
        return;
    }
    const char *fitted = pt_fmt(cx, " %s ", pt_cut(cx, label, room, NULL));
    int rest = MAX(0, width - 3 - tui_visible_width(fitted));
    pt_row(out, pt_fmt(cx, "%s%s%s", pt_fg(cx, TUI_TC_BORDER, pt_repeat(cx, line, 3)), fitted,
                       pt_fg(cx, TUI_TC_BORDER, pt_repeat(cx, line, rest))));
}

static void paint_text(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    const json_t *spans = pt_prop(n, "spans");
    const char *s = pt_tabs(cx, pt_text(cx, spans ? spans : pt_prop(n, "text")));
    if (!*s) return;
    if (str_eq(pt_str(n, "wrap"), "none") || pt_prop(n, "truncate")) {
        strvec_t lines = str_split(s, "\n");
        for (size_t i = 0; i < lines.n; i++) strvec_push_own(&out->rows, tui_truncate_to_width(lines.v[i], width, NULL));
        strvec_free(&lines);
    } else {
        pt_wrap(s, width, &out->rows);
    }
    const json_t *max = pt_prop(n, "lines");
    if (!json_is_num(max) || (double)out->rows.n <= max->u.num.d) return;
    size_t keep = (size_t)MAX(0, json_d2i(max->u.num.d));
    while (out->rows.n > keep) free(vec_pop(&out->rows));
    if (keep) {
        char *last = vec_pop(&out->rows);
        pt_row(out, pt_cut(cx, pt_fmt(cx, "%s" PT_ELLIPSIS, last), width, NULL));
        free(last);
    }
}

/* ---------- canvas, rows ---------- */

static void paint_canvas(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const tui_canvas_t *c = tui_node_canvas_of(n);
    c->paint(n, tui_paint_width(cx), &out->rows, c->ud);
    if (c->mouse && out->rows.n) tui_block_hit(out, 0, 0, tui_paint_width(cx), (int)out->rows.n, n, NULL, NULL);
}

static bool canvas_mouse(tui_node_t *n, const tui_key_t *k, int row, int col, const tui_hit_t *hit, tui_surface_t *s) {
    const tui_canvas_t *c = tui_node_canvas_of(n);
    return c && c->mouse && c->mouse(n, k, row, col, c->ud);
}

static void paint_rows(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const json_t *line;
    json_arr_foreach(pt_prop(n, "lines"), i, line) pt_row(out, json_is_str(line) ? line->u.str.s : "");
}

void pt_layout_init(void) {
    tui_painter_define("col", paint_col);
    tui_painter_define("row", paint_row);
    tui_painter_define("spacer", paint_spacer);
    tui_painter_define("rule", paint_rule);
    tui_painter_define("text", paint_text);
    tui_painter_define("canvas", paint_canvas);
    tui_painter_define("rows", paint_rows);
    tui_widget_define("canvas", &(tui_widget_t){.mouse = canvas_mouse});
}
