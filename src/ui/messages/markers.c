/* markers.c - turn markers (port of ui/transcript/messages/markers.tsx and ui/styles/messages/divider.ts): an icon and a
 * one-line label natively, a short rule and the label between blank rows in a text terminal. */
#include "ui/messages/messages.h"

/* The divider line: a short dim rule and the glyph and label. A label that leaves no room for the rule is cut at the width
 * (`truncate`) or runs on. */
static char *divider_line(const char *glyph, const char *label, int width, bool truncate) {
    char *text = glyph && *glyph ? xasprintf("%s %s", glyph, label) : xstrdup(label);
    width = MAX(1, width);
    int rule_w = MIN(10, width - tui_visible_width(text) - 1);
    char *painted = fg(TUI_TC_MUTED, text);
    free(text);
    if (rule_w < 1) {
        if (!truncate) return painted;
        char *cut = tui_truncate_to_width(painted, width, NULL);
        free(painted);
        return cut;
    }
    sb_t r = SB_INIT;
    sb_repeat(&r, tui_sym("tree.horizontal"), rule_w);
    char *rule = fg(TUI_TC_DIM, sb_cstr(&r)), *line = xasprintf("%s %s", rule, painted);
    sb_free(&r);
    free(rule);
    free(painted);
    return line;
}

static char *cache_miss_label(int64_t tokens, const char *lead) {
    if (tokens <= 0) return xstrdup(lead);
    char *num = fmt_number((double)tokens, -1), *dot = msg_trim(tui_sym("sep.dot"));
    char *label = xasprintf("%s %s %s tokens", lead, dot, num);
    free(dot);
    free(num);
    return label;
}

/* `────────── ⊘ cache miss · 50.9K tokens` */
char *ui_cache_miss_divider(int64_t tokens, int width) {
    char *label = cache_miss_label(tokens, "cache miss"), *line = divider_line(tui_sym("icon.cacheMiss"), label, width, false);
    free(label);
    return line;
}

static tui_node_t *marker(tui_node_t *parent, const char *role, const char *icon, const char *label, json_t *term) {
    tui_node_t *row = msg_node(parent, "row", NULL, role);
    tui_node_set_str(row, "gap", "sm");
    tui_node_set(row, "term", term);
    if (!tui_native_rendering()) return row;
    msg_icon(row, NULL, NULL, icon);
    tui_node_set_str(msg_spans(row, NULL, NULL, msg_span(NULL, label, "muted")), "truncate", "end");
    return row;
}

void msg_cache_miss(tui_node_t *parent, int64_t tokens) {
    char *label = cache_miss_label(tokens, "Cache miss");
    json_t *term = json_obj();
    json_set_int(term, "tokens", tokens);
    marker(parent, "omp.marker.cache-miss", "database", label, term);
    free(label);
}

void msg_request_note(tui_node_t *parent, const char *note) {
    json_t *term = json_obj();
    json_set_str(term, "glyph", "status.warning");
    json_set_str(term, "label", note);
    marker(parent, "omp.marker.request", "warn", note, term);
}

static void paint_marker(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *glyph = json_sv(pt_term(n, "glyph")), *label = json_sv(pt_term(n, "label"));
    const json_t *tokens = pt_term(n, "tokens");
    pt_row(out, "");
    strvec_push_own(&out->rows, tokens ? ui_cache_miss_divider(json_d2i(tokens->u.num.d), tui_paint_width(cx))
                                       : divider_line(glyph ? tui_sym(glyph) : NULL, label, tui_paint_width(cx), true));
    pt_row(out, "");
}

void msg_marker_look(void) { tui_painter_define_role("row", "omp.marker", true, paint_marker); }
