/* table.c - `table`: a header row, a rule, then one row per record. Columns take their natural width; when the row is too narrow
 * the lowest-priority columns hide first, then the widest shrink (cells cut per their `truncate`). Spare cells go to `grow`
 * columns (port of omp packages/tui/src/term/painters/table.ts). */
#include "tui/term/kinds.h"

#include <math.h>

#define GAP 2
#define MIN_COLUMN 3 /* narrowest a shrinking column gets */

typedef struct {
    const json_t *col;
    const char *id, *head;
    int natural, width;
    double grow;
} column_t;

static const char *fit(tui_paint_t *cx, const char *text, const column_t *c) {
    const char *side = json_get_str(c->col, "truncate"), *align = json_get_str(c->col, "align");
    if (tui_visible_width(text) > c->width)
        text = str_eq(side, "start")    ? pt_cut_start(cx, text, c->width)
               : str_eq(side, "middle") ? pt_cut_middle(cx, text, c->width)
                                        : pt_cut(cx, text, c->width, NULL);
    int free_cells = MAX(0, c->width - tui_visible_width(text));
    int left = str_eq(align, "end") ? free_cells : str_eq(align, "center") ? free_cells / 2 : 0;
    return pt_fmt(cx, "%*s%s%*s", left, "", text, free_cells - left, "");
}

static const char *cell(tui_paint_t *cx, const json_t *record, const column_t *c) {
    return record ? pt_text(cx, json_get(json_get(record, "cells"), c->id)) : c->head;
}

/* one record, or the heads for NULL */
static void line(tui_paint_t *cx, tui_block_t *out, const column_t *cols, size_t n, const json_t *record) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < n; i++) {
        if (i) tui_sb_spaces(&b, GAP);
        sb_append(&b, fit(cx, cell(cx, record, &cols[i]), &cols[i]));
    }
    while (b.len && b.s[b.len - 1] == ' ') sb_truncate(&b, b.len - 1);
    strvec_push_own(&out->rows, tui_truncate_to_width(sb_cstr(&b), tui_paint_width(cx), ""));
    sb_free(&b);
}

static void paint_table(tui_node_t *node, tui_paint_t *cx, tui_block_t *out) {
    const json_t *defs = pt_prop(node, "cols"), *records = pt_prop(node, "rows"), *item;
    int width = tui_paint_width(cx);
    size_t n = json_is_arr(defs) ? json_len(defs) : 0;
    if (n == 0 || width <= 0) return;
    column_t *cols = xcalloc(n, sizeof *cols);
    json_arr_foreach(defs, i, item) {
        column_t *c = &cols[i];
        c->col = item;
        c->id = json_get_str(item, "id");
        c->head = pt_style(cx, "muted strong", pt_text(cx, json_get(item, "head")));
        c->grow = json_get_num(item, "grow", 0);
        c->natural = tui_visible_width(c->head);
        const json_t *record;
        json_arr_foreach(records, r, record) c->natural = MAX(c->natural, tui_visible_width(cell(cx, record, c)));
    }
    /* hide the lowest priorities while even their minimum widths overflow */
    for (;;) {
        int minimum = GAP * (int)(n - 1);
        for (size_t i = 0; i < n; i++) minimum += MIN(MIN_COLUMN, cols[i].natural);
        if (n <= 1 || minimum <= width) break;
        size_t drop = n - 1;
        for (size_t i = n; i-- > 0;)
            if (json_get_num(cols[i].col, "priority", 0) < json_get_num(cols[drop].col, "priority", 0)) drop = i;
        memmove(cols + drop, cols + drop + 1, (n - drop - 1) * sizeof *cols);
        n--;
    }
    int excess = GAP * (int)(n - 1) - width;
    for (size_t i = 0; i < n; i++) excess += cols[i].width = cols[i].natural;
    for (; excess > 0; excess--) {
        column_t *widest = NULL;
        for (size_t i = 0; i < n; i++)
            if (cols[i].width > MIN_COLUMN && (!widest || cols[i].width > widest->width)) widest = &cols[i];
        if (!widest) break;
        widest->width--;
    }
    if (excess < 0) {
        double total = 0;
        column_t *last = NULL;
        for (size_t i = 0; i < n; i++)
            if (cols[i].grow > 0) total += cols[i].grow, last = &cols[i];
        int spare = -excess;
        for (size_t i = 0; i < n && last; i++) {
            if (cols[i].grow <= 0) continue;
            int share = &cols[i] == last ? spare : (int)floor(-excess * cols[i].grow / total);
            cols[i].width += share;
            spare -= share;
        }
    }
    int rule = GAP * (int)(n - 1);
    for (size_t i = 0; i < n; i++) rule += cols[i].width;
    line(cx, out, cols, n, NULL);
    pt_row(out, pt_fg(cx, TUI_TC_BORDER, pt_repeat(cx, pt_box("horizontal"), MIN(width, rule))));
    json_arr_foreach(records, r, item) line(cx, out, cols, n, item);
    free(cols);
}

void pt_table_init(void) { tui_painter_define("table", paint_table); }
