/* tc_resolve.c - cards for the staged-action and plan tools run top-level (omp packages/tui/src/tools/resolve.ts,
 * report-tool-issue.ts): `resolve` / `reject` (the accepted or discarded preview as an inverse block), `propose` and
 * `report_issue` (omp 19.4's labelPresenter and `propose` look: `Title: <first line>`, then the result text). */
#include "tc.h"

#include "tui/ansi.h"

/* labelPresenter(title, field) and the `propose` look (ui/tools/propose.tsx, ui/styles/tools/propose.ts): the still
 * mark, the accent title and `: <first line>` muted, wrapped; then the result text (muted, or in the error color).
 * Nested in a bash run (tool-command.tsx) the look paints the command-tool column: its props carry no title or status,
 * so the first row is the success mark alone, then the label row (`Propose <subject>`) and the body. */
static void label_look(const tc_call_t *c, const char *title, const char *field, bool nested, int width, strvec_t *out) {
    const char *v = json_get_str(c->args, field);
    char *line = v ? xstrndup(v, strcspn(v, "\n")) : xstrdup("");
    char *trimmed = str_trim(line), *subject = tc_replace_tabs(trimmed);
    free(line);
    free(trimmed);
    bool done = c->has_result && !c->partial;
    char *mark = nested || (done && !c->is_error) ? tc_styled_sym("status.success", TUI_TC_SUCCESS)
                 : done ? tc_styled_sym("status.error", TUI_TC_ERROR)
                        : tc_styled_sym("status.pending", TUI_TC_MUTED);
    char *muted = *subject ? tc_fg(TUI_TC_MUTED, subject) : NULL;
    char *head;
    if (nested) {
        char *empty = tc_fg(TUI_TC_ACCENT, "");
        head = xasprintf("%s %s", mark, empty);
        tc_push_wrapped(out, head, width);
        free(head);
        free(empty);
        char *b = tc_bold(title), *t = tc_fg(TUI_TC_TOOL_TITLE, b);
        head = muted ? xasprintf("%s %s", t, muted) : xstrdup(t);
        free(b);
        free(t);
    } else {
        char *t = tc_fg(TUI_TC_ACCENT, title);
        head = muted ? xasprintf("%s %s: %s", mark, t, muted) : xasprintf("%s %s", mark, t);
        free(t);
    }
    tc_push_wrapped(out, head, width);
    free(head);
    if (done) {
        /* resultText: the text blocks joined as they are */
        sb_t b = SB_INIT;
        const json_t *blk;
        bool any = false;
        json_arr_foreach(c->content, i, blk) {
            const char *t = str_eq(json_get_str(blk, "type"), "text") ? json_get_str(blk, "text") : NULL;
            if (!t) continue;
            if (any && b.len) sb_putc(&b, '\n');
            sb_append(&b, t);
            any = true;
        }
        if (b.len || c->is_error) {
            char *col = tc_fg(c->is_error ? TUI_TC_ERROR : TUI_TC_MUTED, sb_cstr(&b));
            tc_push_wrapped(out, col, width);
            free(col);
        }
        sb_free(&b);
    }
    free(muted);
    free(mark);
    free(subject);
}

bool tc_propose_nested(const tc_call_t *c, int width, strvec_t *out) {
    const char *n = c->name ? c->name : "";
    if (!strcmp(n, "propose")) label_look(c, "Propose", "title", true, width, out);
    else if (!strcmp(n, "report_issue")) label_look(c, "Report Tool Issue", "report", true, width, out);
    else return false;
    return true;
}

/* resolutionRenderer(defaultAction).renderCall */
static void resolution_call(const tc_call_t *c, const char *default_action, strvec_t *out) {
    const char *action = json_get_str(c->args, "action");
    if (!action) action = default_action;
    bool apply = str_eq(action, "apply");
    const char *reason_raw = json_get_str(c->args, "reason");
    char *reason_trim = reason_raw ? str_trim(reason_raw) : xstrdup("");
    char *reason = *reason_trim ? tui_truncate_to_width(reason_trim, 72, "") : NULL;
    char *meta = reason ? tc_fg(TUI_TC_MUTED, reason) : NULL;
    const char *metas[1] = {meta};
    tc_status_line_t sl = {.icon = TC_ST_PENDING,
                           .spinner = -1,
                           .title = "Resolve",
                           .title_slot = -1,
                           .description = action,
                           .badge = apply ? "proposed -> resolved" : "proposed -> rejected",
                           .badge_slot = apply ? TUI_TC_SUCCESS : TUI_TC_WARNING,
                           .meta = meta ? metas : NULL,
                           .nmeta = meta ? 1 : 0};
    strvec_push_own(out, tc_status_line(&sl));
    free(meta);
    free(reason);
    free(reason_trim);
}

/* resolutionRenderer.renderResult: a blank-framed inverse block in the outcome colour */
static void resolution_result(const tc_call_t *c, int width, strvec_t *out) {
    const json_t *d = c->details;
    char *label = tc_replace_tabs(json_get_str(d, "label") ? json_get_str(d, "label") : "pending action");
    char *rtrim = json_get_str(d, "reason") ? str_trim(json_get_str(d, "reason")) : xstrdup("");
    char *reason = tc_replace_tabs(*rtrim ? rtrim : "No reason provided");
    const char *action = json_get_str(d, "action") ? json_get_str(d, "action") : "apply";
    bool is_apply = str_eq(action, "apply") && !c->is_error, failed_apply = str_eq(action, "apply") && c->is_error;
    tui_tc_t bg = c->is_error ? TUI_TC_ERROR : is_apply ? TUI_TC_SUCCESS : TUI_TC_WARNING;
    const char *icon = tc_sym(is_apply ? "tool.resolve" : "status.error");
    const char *verb = is_apply ? "Accept" : failed_apply ? "Failed" : "Discard";
    const char *sep = strstr(label, ": ");
    char *source = NULL, *summary;
    if (sep && sep > label) {
        char *s = xstrndup(label, (size_t)(sep - label));
        source = str_trim(s);
        free(s);
        summary = str_trim(sep + 2);
    } else {
        summary = xstrdup(label);
    }
    char *vb = xasprintf("%s:", verb), *bverb = tc_bold(vb);
    char *badge = NULL;
    if (source && *source) {
        char *br = xasprintf("%s%s%s", tc_sym("format.bracketLeft"), source, tc_sym("format.bracketRight"));
        badge = tc_bold(br);
        free(br);
    }
    char *header = xasprintf("%s %s %s%s%s", icon, bverb, summary, badge ? " " : "", badge ? badge : "");
    char *ital = tc_italic(reason);
    const char *lines[] = {"", header, "", ital, ""};
    int lw = MAX(3, width), inner = MAX(1, lw - 2);
    for (size_t i = 0; i < ARRAY_LEN(lines); i++) {
        char *tr = tui_truncate_to_width(lines[i], inner, "");
        char *pt = tui_pad_to_width(tr, inner);
        char *framed = xasprintf(" %s ", pt);
        char *padded = tui_pad_to_width(framed, lw);
        char *col = tc_fg(bg, padded);
        strvec_push_own(out, tui_inverse(col));
        free(col);
        free(padded);
        free(framed);
        free(pt);
        free(tr);
    }
    free(ital);
    free(header);
    free(badge);
    free(bverb);
    free(vb);
    free(summary);
    free(source);
    free(reason);
    free(rtrim);
    free(label);
}

bool tc_resolve_tools(const tc_call_t *c, int width, strvec_t *out) {
    const char *n = c->name ? c->name : "";
    if (!strcmp(n, "propose")) label_look(c, "Propose", "title", false, width, out);
    else if (!strcmp(n, "report_issue")) label_look(c, "Report Tool Issue", "report", false, width, out);
    else if (!strcmp(n, "resolve") || !strcmp(n, "reject")) {
        if (c->has_result && !c->partial) resolution_result(c, width, out);
        else resolution_call(c, !strcmp(n, "reject") ? "discard" : "apply", out);
    } else {
        return false;
    }
    return true;
}
