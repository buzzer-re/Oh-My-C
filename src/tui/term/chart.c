/* chart.c - `chart`: series drawn with block glyphs (port of omp packages/tui/src/term/painters/chart.ts).
 *
 * `spark`: one row of eighth blocks, one cell per value. `bars`: a column per value, `size` rows tall (`sm` 3, `md` 5, `lg` 8),
 * filled in eighths; `marks` draw a dashed line where a bar leaves room. `heatmap`: one shaded cell per intensity, row labels on
 * the left and column labels above. `scatter` is not drawn in cells. Values run from `min` (default 0) to `max` (default the
 * largest value or mark); a value's `tone` colors its cell, else the chart's `token`. A `summary` follows as a muted line. */
#include "tui/term/kinds.h"

#include <math.h>

static const char *const LEVELS[] = {"\xe2\x96\x81", "\xe2\x96\x82", "\xe2\x96\x83", "\xe2\x96\x84",
                                     "\xe2\x96\x85", "\xe2\x96\x86", "\xe2\x96\x87", "\xe2\x96\x88"};
static const char *const SHADES[] = {"\xe2\x96\x91", "\xe2\x96\x92", "\xe2\x96\x93", "\xe2\x96\x88"};

typedef struct {
    bool present; /* a missing value draws a gap */
    double value;
    const char *tone;
} point_t;

/* the series squeezed into `width` cells, each the largest of its share */
static point_t *fit_series(const json_t *series, int width, size_t *count) {
    size_t n = json_is_arr(series) ? json_len(series) : 0, cells = MIN(n, (size_t)width);
    point_t *out = xcalloc(cells + 1, sizeof *out);
    for (size_t c = 0; c < cells; c++) {
        size_t start = c * n / cells, end = MAX(start + 1, (c + 1) * n / cells);
        for (size_t i = start; i < end; i++) {
            const json_t *item = json_at(series, i), *v = json_get(item, "value");
            if (json_is_num(v) && isfinite(v->u.num.d) && (!out[c].present || v->u.num.d > out[c].value))
                out[c] = (point_t){true, v->u.num.d, json_get_str(item, "tone")};
        }
    }
    *count = cells;
    return out;
}

static double fraction(double value, double min, double max) {
    return max > min ? MIN(1.0, MAX(0.0, (value - min) / (max - min))) : 0;
}

static const char *colorize(tui_node_t *n, tui_paint_t *cx, const char *tone, const char *s) {
    return pt_style(cx, tone ? tone : pt_str(n, "token"), s);
}

static void domain(tui_node_t *n, const point_t *points, size_t count, double *min, double *max) {
    const json_t *top = pt_prop(n, "max"), *mark;
    *min = json_get_num(tui_node_props(n), "min", 0);
    *max = *min;
    if (json_is_num(top)) {
        *max = top->u.num.d;
        return;
    }
    for (size_t i = 0; i < count; i++)
        if (points[i].present) *max = MAX(*max, points[i].value);
    json_arr_foreach(pt_prop(n, "marks"), i, mark) *max = MAX(*max, json_get_num(mark, "value", *min));
}

static void spark(tui_node_t *n, tui_paint_t *cx, tui_block_t *out, int width) {
    size_t count;
    double min, max;
    point_t *p = fit_series(pt_prop(n, "series"), width, &count);
    domain(n, p, count, &min, &max);
    sb_t row = SB_INIT;
    for (size_t i = 0; i < count; i++) {
        int level = MIN(7, (int)floor(fraction(p[i].value, min, max) * 8));
        sb_append(&row, colorize(n, cx, p[i].tone, p[i].present ? LEVELS[level] : " "));
    }
    strvec_push_own(&out->rows, sb_detach(&row));
    free(p);
}

static void bars(tui_node_t *n, tui_paint_t *cx, tui_block_t *out, int width) {
    const char *size = pt_str(n, "size"), *dash = pt_fg(cx, TUI_TC_MUTED, "\xe2\x94\x84");
    int height = str_eq(size, "sm") ? 3 : str_eq(size, "lg") ? 8 : 5;
    size_t count;
    double min, max;
    point_t *p = fit_series(pt_prop(n, "series"), width, &count);
    domain(n, p, count, &min, &max);
    bool marked[8] = {0};
    const json_t *mark;
    json_arr_foreach(pt_prop(n, "marks"), i, mark)
        marked[height - 1 - MIN(height - 1, (int)floor(fraction(json_get_num(mark, "value", 0), min, max) * height))] = true;
    for (int r = 0; r < height && count; r++) {
        sb_t row = SB_INIT;
        for (size_t i = 0; i < count; i++) {
            int eighths = p[i].present ? (int)floor(fraction(p[i].value, min, max) * height * 8 + 0.5) : 0;
            int fill = MIN(8, MAX(0, eighths - (height - 1 - r) * 8));
            sb_append(&row, fill ? colorize(n, cx, p[i].tone, LEVELS[fill - 1]) : marked[r] ? dash : " ");
        }
        strvec_push_own(&out->rows, sb_detach(&row));
    }
    free(p);
}

static void heatmap(tui_node_t *n, tui_paint_t *cx, tui_block_t *out, int width) {
    const json_t *labels = pt_prop(n, "rows"), *cols = pt_prop(n, "cols"), *item, *v;
    int label_width = 0;
    json_arr_foreach(labels, i, item) label_width = MAX(label_width, tui_visible_width(json_is_str(item) ? json_sv(item) : ""));
    int lead = label_width ? label_width + 1 : 0, columns = MAX(0, width - lead);
    if (json_len(cols)) {
        const char *head = "";
        json_arr_foreach(cols, i, item) {
            int at = (int)json_get_int(item, "at", 0);
            const char *label = json_get_str(item, "label");
            if (at < tui_visible_width(head) || at >= columns) continue;
            head = pt_fmt(cx, "%s%s", pt_pad(cx, head, at), label ? label : "");
        }
        pt_row(out, pt_fg(cx, TUI_TC_MUTED, pt_fmt(cx, "%*s%s", lead, "", pt_cut(cx, head, columns, NULL))));
    }
    json_arr_foreach(pt_prop(n, "cells"), r, item) {
        sb_t row = SB_INIT;
        const json_t *label = json_at(labels, r);
        if (label_width) sb_appendf(&row, "%s ", pt_fg(cx, TUI_TC_MUTED, pt_pad(cx, json_is_str(label) ? json_sv(label) : "", label_width)));
        json_arr_foreach(item, c, v) {
            if ((int)c >= columns) break;
            if (!json_is_num(v) || !isfinite(v->u.num.d)) sb_putc(&row, ' ');
            else sb_append(&row, colorize(n, cx, NULL, SHADES[MIN(3, (int)floor(MIN(1.0, MAX(0.0, v->u.num.d)) * 4))]));
        }
        strvec_push_own(&out->rows, sb_detach(&row));
    }
}

static void paint_chart(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = MAX(1, tui_paint_width(cx));
    const char *kind = pt_str(n, "kind");
    if (str_eq(kind, "spark")) spark(n, cx, out, width);
    else if (str_eq(kind, "bars")) bars(n, cx, out, width);
    else if (!str_eq(kind, "scatter")) heatmap(n, cx, out, width);
    if (pt_prop(n, "summary")) pt_row(out, pt_cut(cx, pt_fg(cx, TUI_TC_MUTED, pt_text(cx, pt_prop(n, "summary"))), width, NULL));
}

void pt_chart_init(void) { tui_painter_define("chart", paint_chart); }
