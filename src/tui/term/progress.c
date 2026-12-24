/* progress.c - `progress`: a bar with its percentage and label (`████░░░░ 42% label`); indeterminate progress (`value: null`)
 * slides a block along the track on the terminal clock (port of omp packages/tui/src/term/painters/progress.ts). */
#include "tui/term/kinds.h"

#include <math.h>

#define MAX_TRACK 24
#define FILL "\xe2\x96\x88"
#define EMPTY "\xe2\x96\x91"
#define SLIDE_MS 100
#define SLIDER 3

static void paint_progress(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const json_t *v = pt_prop(n, "value");
    const char *tone = pt_str(n, "tone"), *label = pt_text(cx, pt_prop(n, "label"));
    if (!tone) tone = "accent";
    int cells = MAX(4, MIN(MAX_TRACK, tui_paint_width(cx) / 3));
    sb_t b = SB_INIT;
    if (json_is_num(v)) {
        double value = MIN(1.0, MAX(0.0, v->u.num.d));
        int filled = (int)floor(value * cells + 0.5);
        sb_append(&b, pt_style(cx, tone, pt_repeat(cx, FILL, filled)));
        sb_append(&b, pt_style(cx, "dim", pt_repeat(cx, EMPTY, cells - filled)));
        sb_appendf(&b, " %s", pt_style(cx, "muted", pt_fmt(cx, "%.0f%%", floor(value * 100 + 0.5))));
    } else {
        int at = tui_paint_reduce_motion(cx) ? 0 : (int)(tui_paint_now(cx, false) / SLIDE_MS % (cells + SLIDER)) - SLIDER;
        const char *fill = pt_style(cx, tone, FILL), *empty = pt_style(cx, "dim", EMPTY);
        for (int i = 0; i < cells; i++) sb_append(&b, i >= at && i < at + SLIDER ? fill : empty);
    }
    if (*label) sb_appendf(&b, " %s", label);
    pt_line(cx, out, pt_keep(cx, sb_detach(&b)));
}

void pt_progress_init(void) { tui_painter_define("progress", paint_progress); }
