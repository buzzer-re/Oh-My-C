/* tc_resolve.c - the staged-action and plan tools (port of omp ui/tools/{resolve,propose}.tsx and ui/styles/tools/{resolve,
 * propose}.ts): `resolve` / `reject` (the accepted or discarded preview as an inverse banner), `propose` and `report_issue`
 * (`Title: <first line>`, then the result text). */
#include "tui/ansi.h"
#include "ui/tools/tc_common.h"

/* characters of the reason a call's row shows */
#define REASON_CHARS 72

/* the still status mark of an inline head: pending while working, else the outcome */
static char *still_mark(const tc_facts_t *p) {
    return tc_status_icon(p->active ? TC_ST_PENDING : p->failed ? TC_ST_ERROR : TC_ST_SUCCESS, -1);
}

/* ---------- propose, report_issue ---------- */

/* labelPresenter(title, field) */
static bool label_present(const tc_call_t *c, tc_view_t *v, const char *title, const char *field) {
    const char *s = json_get_str(c->args, field);
    char *line = xstrndup(s ? s : "", strcspn(s ? s : "", "\n")), *trimmed = str_trim(line), *subject = tc_replace_tabs(trimmed);
    v->label = tc_spans(title, "toolTitle strong");
    if (*subject) {
        json_push(v->label, tc_span(" ", NULL));
        json_push(v->label, tc_span(subject, "muted"));
    }
    free(subject), free(trimmed), free(line);
    json_set_str(tc_view_term(v), "look", "propose");
    if (!c->has_result || c->partial) return true;
    char *text = tc_result_text(c->content);
    if (c->is_error) v->tone = "error";
    if (c->is_error || *text) tc_view_add(v, tc_spans_node(tc_spans(text, c->is_error ? "error" : "muted"), "word"));
    free(text);
    return true;
}

static bool propose_present(const tc_call_t *c, tc_view_t *v) { return label_present(c, v, "Propose", "title"); }
static bool report_present(const tc_call_t *c, tc_view_t *v) { return label_present(c, v, "Report Tool Issue", "report"); }

/* Inside a bash run the look paints the command's column, which carries neither title nor status: the first row is the
 * success mark alone, then the label row and the body. */
static void propose_paint(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    tc_facts_t p = tc_facts(n, cx);
    const json_t *title = tc_look_prop(n, "title");
    const char *subject = json_len(title) > 2 ? pt_fg(cx, TUI_TC_MUTED, tc_span_at(title, 2)) : NULL;
    if (tc_look_nested(n)) {
        char *mark = tc_status_icon(TC_ST_SUCCESS, -1);
        const char *head = pt_fg(cx, TUI_TC_TOOL_TITLE, pt_keep(cx, tc_bold(tc_span_at(title, 0))));
        tc_push_wrapped(&out->rows, pt_fmt(cx, "%s %s", mark, pt_fg(cx, TUI_TC_ACCENT, "")), p.width);
        tc_push_wrapped(&out->rows, subject ? pt_fmt(cx, "%s %s", head, subject) : head, p.width);
        free(mark);
    } else {
        char *mark = still_mark(&p);
        const char *head = pt_fmt(cx, "%s %s", mark, pt_fg(cx, TUI_TC_ACCENT, tc_span_at(title, 0)));
        tc_push_wrapped(&out->rows, subject ? pt_fmt(cx, "%s: %s", head, subject) : head, p.width);
        free(mark);
    }
    for (size_t i = 0; i < tc_look_count(n); i++)
        tc_push_wrapped(&out->rows, pt_text(cx, pt_prop(tc_look_at(n, i), "spans")), p.width);
}

/* ---------- resolve, reject ---------- */

static char *clean_reason(const char *s) {
    char *t = tc_replace_tabs(s ? s : ""), *r = str_trim(t);
    free(t);
    return r;
}

static void resolve_call(const tc_call_t *c, tc_view_t *v, const char *default_action) {
    const char *action = json_get_str(c->args, "action");
    if (!action) action = default_action;
    bool apply = str_eq(action, "apply");
    v->label = tc_spans("Resolve", "toolTitle strong");
    json_push(v->label, tc_span(" ", NULL));
    json_push(v->label, tc_span(action, "muted"));
    json_push(v->label, tc_span(" ", NULL));
    json_push(v->label, tc_span(apply ? "proposed \xe2\x86\x92 resolved" : "proposed \xe2\x86\x92 rejected", apply ? "success" : "warning"));
    char *reason = clean_reason(json_get_str(c->args, "reason"));
    if (*reason) {
        tui_node_t *t = tc_spans_node(tc_spans(reason, "muted"), "word");
        tui_node_set_int(t, "lines", 1);
        tc_view_add(v, t);
    }
    free(reason);
}

static void resolve_result(const tc_call_t *c, tc_view_t *v) {
    const json_t *d = c->details;
    const char *action = json_get_str(d, "action") ? json_get_str(d, "action") : "apply";
    bool apply = str_eq(action, "apply");
    v->tone = c->is_error ? "error" : apply ? "success" : "warning";
    /* a failed discard still reads as a discard; only a failed apply is "Failed" */
    const char *verb = !apply ? "Discard:" : c->is_error ? "Failed:" : "Accept:";
    char *label = tc_replace_tabs(json_get_str(d, "label") ? json_get_str(d, "label") : "pending action");
    char *cut = strstr(label, ": ");
    if (cut == label) cut = NULL;
    char *strong = xasprintf("strong %s", v->tone), *summary = str_trim(cut ? cut + 2 : label);
    v->label = tc_spans(verb, strong);
    json_push(v->label, tc_span(" ", NULL));
    json_push(v->label, tc_span(summary, NULL));
    if (cut) {
        *cut = 0;
        char *tool = str_trim(label), *tag = xasprintf("[%s]", tool);
        json_push(v->label, tc_span(" ", NULL));
        json_push(v->label, tc_span(tag, "strong muted"));
        free(tag), free(tool);
    }
    char *reason = clean_reason(json_get_str(d, "reason"));
    tc_view_add(v, tc_spans_node(tc_spans(*reason ? reason : "No reason provided", "muted"), "word"));
    free(reason), free(summary), free(strong), free(label);
}

static bool resolution_present(const tc_call_t *c, tc_view_t *v, const char *default_action) {
    json_set_str(tc_view_term(v), "look", "resolve");
    if (c->has_result && !c->partial) resolve_result(c, v);
    else resolve_call(c, v, default_action);
    return true;
}

static bool resolve_present(const tc_call_t *c, tc_view_t *v) { return resolution_present(c, v, "apply"); }
static bool reject_present(const tc_call_t *c, tc_view_t *v) { return resolution_present(c, v, "discard"); }

static void resolve_paint(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    tc_facts_t p = tc_facts(n, cx);
    const json_t *title = tc_look_prop(n, "title");
    const char *tone = tc_look_str(n, "tone");
    char *body = tc_look_count(n) ? tc_node_plain(tc_look_at(n, 0)) : NULL;
    if (p.active || !tone) {
        bool apply = str_ends(tc_span_at(title, 4), "resolved");
        char *reason = body ? tui_truncate_to_width(body, REASON_CHARS, "") : NULL;
        const char *meta[1] = {reason ? pt_fg(cx, TUI_TC_MUTED, reason) : NULL};
        tc_status_line_t sl = {.icon = TC_ST_PENDING, .spinner = -1, .title = tc_span_at(title, 0), .title_slot = -1,
                               .description = tc_span_at(title, 2), .badge = apply ? "proposed -> resolved" : "proposed -> rejected",
                               .badge_slot = apply ? TUI_TC_SUCCESS : TUI_TC_WARNING, .meta = meta, .nmeta = reason ? 1 : 0};
        strvec_push_own(&out->rows, tc_status_line(&sl));
        free(reason);
        free(body);
        return;
    }
    /* a blank-framed banner in reverse video of the outcome's color */
    tui_tc_t color = str_eq(tone, "error") ? TUI_TC_ERROR : str_eq(tone, "warning") ? TUI_TC_WARNING : TUI_TC_SUCCESS;
    sb_t head = SB_INIT;
    char *verb = tc_bold(tc_span_at(title, 0));
    sb_appendf(&head, "%s %s %s", tc_sym(color == TUI_TC_SUCCESS ? "tool.resolve" : "status.error"), verb, tc_span_at(title, 2));
    free(verb);
    const char *tool = tc_span_at(title, 4);
    if (strlen(tool) > 2) {
        char *b = xasprintf("%s%.*s%s", tc_sym("format.bracketLeft"), (int)strlen(tool) - 2, tool + 1, tc_sym("format.bracketRight")),
             *bb = tc_bold(b);
        sb_appendf(&head, " %s", bb);
        free(bb), free(b);
    }
    char *reason = tc_italic(body ? body : "");
    const char *lines[] = {"", sb_cstr(&head), "", reason, ""};
    int lw = MAX(3, p.width), inner = MAX(1, lw - 2);
    for (size_t i = 0; i < ARRAY_LEN(lines); i++) {
        char *cut = tui_truncate_to_width(lines[i], inner, "");
        const char *row = pt_pad(cx, pt_fmt(cx, " %s ", pt_pad(cx, cut, inner)), lw);
        strvec_push_own(&out->rows, tui_inverse(pt_fg(cx, color, row)));
        free(cut);
    }
    free(reason);
    sb_free(&head);
    free(body);
}

void tc_resolve_init(void) {
    static const tc_presenter_t PROPOSE = {.present = propose_present, .inline_ = true}, REPORT = {.present = report_present, .inline_ = true},
                                RESOLVE = {.present = resolve_present, .inline_ = true}, REJECT = {.present = reject_present, .inline_ = true};
    static const tc_look_t PROPOSE_LOOK = {.paint = propose_paint}, RESOLVE_LOOK = {.paint = resolve_paint, .margin = true};
    tc_presenter_define("propose", &PROPOSE);
    tc_presenter_define("report_issue", &REPORT);
    tc_presenter_define("resolve", &RESOLVE);
    tc_presenter_define("reject", &REJECT);
    tc_look_define("propose", &PROPOSE_LOOK);
    tc_look_define("resolve", &RESOLVE_LOOK);
}
