/* tool.c - the generic `tool` (any tool without a look of its own): a head line (status glyph, title, target, meta, badges,
 * note, exit code) over its body, boxed like a card, or for `frame:"inline"` indented under the head; collapsed, the body keeps
 * its `preview` rows (port of omp packages/tui/src/term/painters/tool.ts). */
#include "tui/term/kinds.h"

/* the spinner while it works, still at a 0 spinner interval */
static const char *status_glyph(tui_paint_t *cx, const char *status, const char *tone) {
    const char *key = "status.success", *color = "success";
    if (str_eq(status, "running") || str_eq(status, "pending")) {
        const char *frame = tui_paint_spinner_interval(cx) > 0 ? pt_spinner_frame(cx, NULL) : "";
        if (*frame) return pt_style(cx, "accent", frame);
        key = "status.pending", color = "muted";
    } else if (str_eq(status, "error")) {
        key = "status.error", color = "error";
    } else if (str_eq(status, "cancelled")) {
        key = "status.aborted", color = "muted";
    } else if (str_eq(tone, "warning")) {
        key = "status.warning", color = "warning";
    }
    return pt_style(cx, color, tui_sym(key));
}

static const char *tool_head(tui_node_t *n, tui_paint_t *cx) {
    sb_t b = SB_INIT;
    const json_t *item;
    sb_appendf(&b, "%s %s", status_glyph(cx, pt_str(n, "status"), pt_str(n, "tone")), pt_style(cx, "accent", pt_text(cx, pt_prop(n, "title"))));
    const char *target = pt_text(cx, pt_prop(n, "target"));
    if (*target) {
        /* a run of line breaks reads as one space */
        sb_t t = SB_INIT;
        for (const char *p = target; *p;) {
            size_t brk = strspn(p, "\r\n");
            if (brk) sb_putc(&t, ' ');
            else sb_putc(&t, *p);
            p += brk ? brk : 1;
        }
        sb_appendf(&b, " %s", pt_style(cx, "muted", pt_keep(cx, sb_detach(&t))));
    }
    sb_t meta = SB_INIT;
    json_arr_foreach(pt_prop(n, "meta"), i, item) {
        const char *s = pt_text(cx, item);
        if (*s) sb_appendf(&meta, "%s%s", meta.len ? tui_sym("sep.dot") : "", s);
    }
    if (meta.len) sb_appendf(&b, " %s", pt_style(cx, "dim", sb_cstr(&meta)));
    sb_free(&meta);
    json_arr_foreach(pt_prop(n, "badges"), i, item) {
        const char *tone = json_get_str(item, "tone"), *text = json_get_str(item, "text");
        sb_appendf(&b, " %s", pt_style(cx, tone ? tone : "muted", pt_fmt(cx, "%s%s%s", tui_sym("format.bracketLeft"), text ? text : "",
                                                                      tui_sym("format.bracketRight"))));
    }
    const char *note = pt_text(cx, pt_prop(n, "note"));
    if (*note) sb_appendf(&b, " %s", pt_style(cx, "dim", note));
    int64_t exit = json_get_int(tui_node_props(n), "exit", 0);
    if (exit) sb_appendf(&b, " %s", pt_style(cx, "error", pt_fmt(cx, "exit %lld", (long long)exit)));
    return pt_keep(cx, sb_detach(&b));
}

static void paint_tool(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    if (width <= 0) return;
    const char *head = tool_head(n, cx);
    bool in_line = str_eq(pt_str(n, "frame"), "inline");
    strvec_t body = {0};
    pt_body_rows(n, cx, width - (in_line ? 2 : 4), &body);
    pt_disclosed(cx, &body, pt_flag(n, "collapsed"), pt_prop(n, "preview"));
    if (in_line) {
        pt_row(out, pt_cut(cx, head, width, NULL));
        for (size_t i = 0; i < body.n; i++) pt_row(out, pt_cut(cx, pt_fmt(cx, "  %s", body.v[i]), width, ""));
    } else {
        pt_box_rows(cx, out, &body, width, head, pt_border_of(pt_str(n, "tone"), pt_str(n, "status")));
    }
    strvec_free(&body);
}

void pt_tool_init(void) { tui_painter_define("tool", paint_tool); }
