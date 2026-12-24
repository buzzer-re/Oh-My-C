/* elapsed.c - `elapsed`: a running duration. `age` is what had elapsed when the node was written; the terminal counts on from
 * the clock time it first saw that age until `stopped` (port of omp packages/tui/src/term/painters/elapsed.ts). */
#include "tui/term/kinds.h"

#include <math.h>

const char *pt_elapsed_text(tui_paint_t *cx, double ms, const char *format) {
    ms = isfinite(ms) ? MAX(0.0, ms) : 0;
    int64_t total = (int64_t)(ms / 1000), h = total / 3600, m = total % 3600 / 60, s = total % 60;
    if (str_eq(format, "clock"))
        return h > 0 ? pt_fmt(cx, "%lld:%02lld:%02lld", (long long)h, (long long)m, (long long)s)
                     : pt_fmt(cx, "%lld:%02lld", (long long)m, (long long)s);
    if (ms < 1000) return pt_fmt(cx, "%.0fms", floor(ms + 0.5));
    if (ms < 60000) return pt_fmt(cx, "%ss", pt_keep(cx, js_to_fixed(ms / 1000, 1)));
    return h > 0 ? pt_fmt(cx, "%lldh %lldm", (long long)h, (long long)m) : pt_fmt(cx, "%lldm %llds", (long long)m, (long long)s);
}

/* clock time a node's current `age` was first painted at */
typedef struct {
    double age;
    int64_t at;
} anchor_t;

static const char g_anchor;

static double elapsed_at(tui_node_t *n, double age, int64_t now) {
    anchor_t *a = tui_node_slot(n, &g_anchor);
    if (!a) {
        a = xmalloc(sizeof *a);
        *a = (anchor_t){age, now};
        tui_node_set_slot(n, &g_anchor, a, free);
    } else if (a->age != age) {
        *a = (anchor_t){age, now};
    }
    return a->age + (double)MAX(0, now - a->at);
}

static void paint_elapsed(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const json_t *stopped = pt_prop(n, "stopped");
    const char *tone = pt_str(n, "tone");
    double ms = json_is_num(stopped) ? stopped->u.num.d
                                     : elapsed_at(n, json_get_num(tui_node_props(n), "age", 0), tui_paint_now(cx, false));
    pt_line(cx, out, pt_style(cx, tone ? tone : "muted", pt_elapsed_text(cx, ms, pt_str(n, "format"))));
}

void pt_elapsed_init(void) { tui_painter_define("elapsed", paint_elapsed); }
