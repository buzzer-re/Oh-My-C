/* rate.c - `rate`: a throughput (`42.3 tok/s`) (port of omp packages/tui/src/term/painters/rate.ts). */
#include "tui/term/kinds.h"

#include <math.h>

static void paint_rate(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *unit = pt_str(n, "unit"), *tone = pt_str(n, "tone"), *value = "\xe2\x80\x93";
    const json_t *v = pt_prop(n, "value");
    if (json_is_num(v) && isfinite(v->u.num.d)) {
        /* at most one decimal, none from 100 up */
        double d = v->u.num.d, r = fabs(d) >= 100 ? floor(d + 0.5) : floor(d * 10 + 0.5) / 10;
        value = pt_fmt(cx, r == floor(r) ? "%.0f" : "%.1f", r);
    }
    const char *text = unit && *unit ? pt_fmt(cx, "%s %s/s", value, unit) : pt_fmt(cx, "%s/s", value);
    pt_line(cx, out, pt_style(cx, tone ? tone : "muted", text));
}

void pt_rate_init(void) { tui_painter_define("rate", paint_rate); }
