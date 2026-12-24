/* agent.c - `agent`: one subagent as a row: status glyph (the spinner while it runs), name, `⟦type⟧` and badges, its task, then
 * the running tool or its stats (`3 req · 9.0s`), with its children indented under it unless it is folded. A retry adds a
 * warning row (port of omp packages/tui/src/term/painters/agent.ts). */
#include "tui/term/kinds.h"

static const char *glyph(tui_node_t *n, tui_paint_t *cx) {
    static const struct {
        const char *status, *symbol;
        tui_tc_t color;
    } LOOKS[] = {{"pending", "status.pending", TUI_TC_MUTED}, {"running", "status.running", TUI_TC_ACCENT},
                 {"done", "status.success", TUI_TC_SUCCESS},  {"failed", "status.error", TUI_TC_ERROR},
                 {"aborted", "status.aborted", TUI_TC_WARNING}, {"idle", "status.success", TUI_TC_MUTED},
                 {"parked", "status.pending", TUI_TC_DIM}};
    const char *status = pt_str(n, "status");
    if (str_eq(status, "running") && tui_paint_spinner_interval(cx) > 0) return pt_fg(cx, TUI_TC_ACCENT, pt_spinner_frame(cx, NULL));
    size_t at = 0;
    for (size_t i = 0; i < ARRAY_LEN(LOOKS); i++)
        if (str_eq(status, LOOKS[i].status)) at = i;
    return pt_fg(cx, LOOKS[at].color, tui_sym(LOOKS[at].symbol));
}

/* the running tool, else requests, tokens and time */
static const char *facts(tui_node_t *n, tui_paint_t *cx) {
    const json_t *tool = pt_prop(n, "tool"), *stats = pt_prop(n, "stats");
    if (json_is_obj(tool)) {
        const json_t *intent = json_get(tool, "intent");
        const char *name = json_get_str(tool, "name");
        return pt_fmt(cx, "%s%s%s", name ? name : "", intent ? ": " : "", pt_plain(cx, intent));
    }
    const char *out = "";
    double requests = json_get_num(stats, "requests", 0), tokens = json_get_num(stats, "tokens", 0);
    if (requests) out = pt_fmt(cx, "%.0f req", requests);
    if (tokens) {
        const char *count = tokens >= 1000 ? pt_fmt(cx, "%sk", pt_keep(cx, js_to_fixed(tokens / 1000, 1))) : pt_fmt(cx, "%.0f", tokens);
        out = pt_fmt(cx, "%s%s%s tok", out, *out ? " \xc2\xb7 " : "", count);
    }
    const json_t *ms = json_get(stats, "took");
    if (!json_is_num(ms)) ms = json_get(stats, "age");
    if (json_is_num(ms)) out = pt_fmt(cx, "%s%s%s", out, *out ? " \xc2\xb7 " : "", pt_elapsed_text(cx, ms->u.num.d, NULL));
    return out;
}

/* fg by a tone or theme color name */
static const char *tinted(tui_paint_t *cx, const char *tone, const char *s) { return pt_style(cx, tone ? tone : "muted", s); }

static void paint_agent(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    if (width <= 0) return;
    const char *name = pt_str(n, "name"), *type = pt_str(n, "agent");
    const char *head = pt_fmt(cx, "%s %s", glyph(n, cx), pt_style(cx, "strong", name ? name : ""));
    if (type && *type) head = pt_fmt(cx, "%s %s", head, pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "\xe2\x9f\xa6%s\xe2\x9f\xa7", type)));
    const json_t *badge, *task = pt_prop(n, "task"), *retry = pt_prop(n, "retry");
    json_arr_foreach(pt_prop(n, "badges"), i, badge) {
        const char *text = json_get_str(badge, "text");
        head = pt_fmt(cx, "%s %s", head, tinted(cx, json_get_str(badge, "tone"), pt_fmt(cx, "[%s]", text ? text : "")));
    }
    if (task) head = pt_fmt(cx, "%s %s", head, pt_fg(cx, TUI_TC_MUTED, pt_text(cx, task)));
    const char *meta = facts(n, cx);
    if (*meta) head = pt_fmt(cx, "%s %s", head, pt_fg(cx, TUI_TC_DIM, meta));
    pt_row(out, pt_cut(cx, head, width, NULL));
    if (json_is_obj(retry)) {
        const char *error = json_get_str(retry, "error");
        pt_wrap(pt_fg(cx, TUI_TC_WARNING, pt_fmt(cx, "  retry %lld/%lld%s%s", (long long)json_get_int(retry, "attempt", 0),
                                                (long long)json_get_int(retry, "max", 0), error && *error ? " \xc2\xb7 " : "", error ? error : "")),
                width, &out->rows);
    }
    if (pt_flag(n, "collapsed")) return;
    strvec_t body = {0};
    pt_body_rows(n, cx, width - 2, &body);
    for (size_t i = 0; i < body.n; i++) pt_row(out, pt_fmt(cx, "  %s", body.v[i]));
    strvec_free(&body);
}

void pt_agent_init(void) { tui_painter_define("agent", paint_agent); }
