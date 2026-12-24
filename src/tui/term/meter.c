/* meter.c - `meter`: a value drawn as a bar (with stacked parts and marks), a ring glyph, a block row or a wave, then
 * `label / total`; thresholds turn the fill to warning or error (port of omp packages/tui/src/term/painters/meter.ts). */
#include "tui/term/kinds.h"

#include <math.h>

static const char *const RING[] = {"\xe2\x97\x8b", "\xe2\x97\x94", "\xe2\x97\x91", "\xe2\x97\x95", "\xe2\x97\x8f"};
#define BLOCK_ON "\xe2\x96\xb0"
#define BLOCK_OFF "\xe2\x96\xb1"
#define FILL "\xe2\x96\x88"
#define EMPTY "\xe2\x96\x91"
#define HATCH "\xe2\x96\x92"

static double clamp(double v) { return v > 0 ? MIN(1.0, v) : 0; }
static int js_round(double v) { return (int)floor(v + 0.5); }

static int track_cells(const char *size) { return str_eq(size, "sm") ? 8 : str_eq(size, "lg") ? 24 : 16; }

static const char *fill_tone(const tui_node_t *n) {
    double value = json_get_num(tui_node_props(n), "value", 0);
    const json_t *bad = json_get(pt_prop(n, "thresholds"), "bad"), *warn = json_get(pt_prop(n, "thresholds"), "warn");
    if (json_is_num(bad) && value >= bad->u.num.d) return "error";
    if (json_is_num(warn) && value >= warn->u.num.d) return "warning";
    const char *tone = pt_str(n, "tone");
    return tone ? tone : "accent";
}

/* `peaks` (0 to 1) resampled into one row of eighth blocks */
static const char *wave(tui_paint_t *cx, const json_t *peaks, int cells) {
    static const char *const LEVELS[] = {" ",            "\xe2\x96\x81", "\xe2\x96\x82", "\xe2\x96\x83", "\xe2\x96\x84",
                                         "\xe2\x96\x85", "\xe2\x96\x86", "\xe2\x96\x87", "\xe2\x96\x88"};
    int64_t len = (int64_t)json_len(peaks);
    sb_t b = SB_INIT;
    for (int64_t col = 0; col < cells; col++) {
        int64_t start = col * len / cells, end = MAX(start + 1, (col + 1) * len / cells);
        double peak = 0;
        for (int64_t j = start; j < end && j < len; j++) {
            const json_t *v = json_at(peaks, (size_t)j);
            if (json_is_num(v)) peak = MAX(peak, clamp(v->u.num.d));
        }
        sb_append(&b, LEVELS[MIN(8, MAX(1, js_round(peak * 8)))]);
    }
    return pt_keep(cx, sb_detach(&b));
}

static const char *bar(tui_node_t *n, tui_paint_t *cx, int cells) {
    const char **tokens = xcalloc((size_t)cells, sizeof *tokens), **glyphs = xcalloc((size_t)cells, sizeof *glyphs);
    for (int i = 0; i < cells; i++) glyphs[i] = EMPTY;
    const json_t *parts = pt_prop(n, "parts"), *value = pt_prop(n, "value"), *item;
    if (json_len(parts)) {
        double start = 0;
        json_arr_foreach(parts, i, item) {
            double part = clamp(json_get_num(item, "value", 0));
            const char *token = json_get_str(item, "token");
            int end = MIN(cells, js_round((start + part) * cells));
            for (int c = js_round(start * cells); c < end; c++) {
                glyphs[c] = json_truthy(json_get(item, "hatch")) ? HATCH : FILL;
                tokens[c] = token ? token : "accent";
            }
            start += part;
        }
    } else if (json_is_num(value)) {
        int filled = js_round(clamp(value->u.num.d) * cells);
        for (int i = 0; i < filled; i++) {
            glyphs[i] = FILL;
            tokens[i] = fill_tone(n);
        }
    }
    json_arr_foreach(pt_prop(n, "marks"), i, item) {
        int at = MIN(cells - 1, MAX(0, js_round(clamp(json_get_num(item, "at", 0)) * cells)));
        const char *icon = json_get_str(item, "icon"), *glyph = icon ? tui_sym_icon(icon) : "", *tone = json_get_str(item, "tone");
        glyphs[at] = *glyph ? glyph : "\xe2\x94\x82";
        tokens[at] = tone ? tone : "muted";
    }
    sb_t b = SB_INIT;
    for (int i = 0; i < cells; i++) sb_append(&b, pt_style(cx, tokens[i] && *tokens[i] ? tokens[i] : "dim", glyphs[i]));
    free(tokens);
    free(glyphs);
    return pt_keep(cx, sb_detach(&b));
}

static void paint_meter(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *style = pt_str(n, "style"), *size = pt_str(n, "size"), *gauge;
    const json_t *v = pt_prop(n, "value"), *peaks = pt_prop(n, "peaks");
    double value = json_is_num(v) ? clamp(v->u.num.d) : 0;
    int cells = MAX(1, MIN(track_cells(size), tui_paint_width(cx)));
    if (str_eq(style, "ring")) {
        gauge = pt_style(cx, json_is_num(v) ? fill_tone(n) : "dim", RING[js_round(value * 4)]);
    } else if (str_eq(style, "blocks")) {
        int steps = (int)json_get_int(tui_node_props(n), "steps", size ? track_cells(size) : 8), on = js_round(value * steps);
        gauge = pt_fmt(cx, "%s%s", pt_style(cx, fill_tone(n), pt_repeat(cx, BLOCK_ON, on)),
                       pt_style(cx, "dim", pt_repeat(cx, BLOCK_OFF, steps - on)));
    } else if (str_eq(style, "wave") && json_len(peaks)) {
        gauge = pt_style(cx, fill_tone(n), wave(cx, peaks, cells));
    } else {
        gauge = bar(n, cx, cells);
    }
    const char *label = pt_text(cx, pt_prop(n, "label")), *total = pt_text(cx, pt_prop(n, "total"));
    const char *text = *label && *total ? pt_fmt(cx, "%s%s%s", label, pt_style(cx, "dim", "/"), total) : *label ? label : total;
    pt_line(cx, out, *text ? pt_fmt(cx, "%s %s", gauge, text) : gauge);
}

void pt_meter_init(void) { tui_painter_define("meter", paint_meter); }
