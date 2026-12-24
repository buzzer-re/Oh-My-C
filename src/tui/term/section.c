/* section.c - `section`: its head (`▸`/`▾` before it when collapsible, its run time after), then its children indented two
 * cells; a collapsed section shows its head only (port of omp packages/tui/src/term/painters/section.ts). */
#include "tui/term/kinds.h"

static void paint_section(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    if (width <= 0) return;
    const char *head = pt_text(cx, pt_prop(n, "head")), *tone = pt_str(n, "tone");
    if (*head || pt_flag(n, "collapsible")) {
        const char *line = pt_fmt(cx, "%s%s", pt_marker(cx, n), pt_style(cx, tone ? tone : "strong", head));
        const json_t *took = pt_prop(n, "took");
        if (json_is_num(took))
            line = pt_fmt(cx, "%s%s", line, pt_style(cx, "dim", pt_fmt(cx, " %s", pt_keep(cx, fmt_duration(took->u.num.d)))));
        pt_row(out, pt_cut(cx, line, width, NULL));
    }
    if (pt_flag(n, "collapsed")) return;
    int indent = *head ? 2 : 0;
    strvec_t body = {0};
    pt_body_rows(n, cx, width - indent, &body);
    for (size_t i = 0; i < body.n; i++) pt_row(out, pt_cut(cx, pt_fmt(cx, "%*s%s", indent, "", body.v[i]), width, ""));
    strvec_free(&body);
}

void pt_section_init(void) { tui_painter_define("section", paint_section); }
