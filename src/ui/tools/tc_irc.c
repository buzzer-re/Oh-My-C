/* tc_irc.c - messages between agents (port of omp ui/tools/irc.tsx and ui/styles/tools/irc.ts): `IRC ⟵ Anna` with the message's
 * age, then its Markdown. The card is a note on the work around it: Tern folds it into the work run before it. */
#include "tui/ansi.h"
#include "ui/tools/tc_common.h"

/* body lines a collapsed card shows, those of a message listed by an old `wait`, and the longest row in cells */
#define CARD_LINES 3
#define LISTED_LINES 2
#define LINE_WIDTH 100

/* the quote-bordered preview of a received message, clipped to the card; expanded (Ctrl+O) the whole message
 * soft-wraps to the card width. A dim counter (or `…` for a clipped row) marks what the collapsed view leaves out */
static void body_rows(const char *body, bool expanded, size_t collapsed, int width, strvec_t *out) {
    char *quote = tc_fg(TUI_TC_DIM, tc_sym("md.quoteBorder"));
    char *prefix = xasprintf("  %s ", quote);
    int content_width = MAX(1, width - tui_visible_width(prefix));
    int cap = MIN(LINE_WIDTH, content_width);
    size_t shown = 0, hidden = 0;
    bool cut = false;
    for (const char *p = body ? body : ""; *p;) {
        size_t n = strcspn(p, "\n");
        char *l = xstrndup(p, n);
        char *t = str_trim(l);
        free(l);
        if (*t) {
            if (expanded || shown < collapsed) {
                char *text = tc_replace_tabs(t);
                if (expanded) {
                    strvec_t rows = {0};
                    tui_wrap_text_with_ansi(text, content_width, &rows);
                    for (size_t k = 0; k < rows.n; k++) {
                        char *fg = tc_fg(TUI_TC_TOOL_OUTPUT, rows.v[k]);
                        strvec_push_own(out, xasprintf("%s%s", prefix, fg));
                        free(fg);
                    }
                    strvec_free(&rows);
                } else {
                    cut |= tui_visible_width(text) > cap;
                    char *c = tui_truncate_to_width(text, cap, NULL);
                    char *fg = tc_fg(TUI_TC_TOOL_OUTPUT, c);
                    strvec_push_own(out, xasprintf("%s%s", prefix, fg));
                    free(fg);
                    free(c);
                }
                free(text);
                shown++;
            } else hidden++;
        }
        free(t);
        p += n;
        if (*p) p++;
    }
    if (hidden || cut) {
        char *hint = expanded ? xstrdup("") : tc_expand_hint();
        char *m = hidden ? xasprintf("\xE2\x80\xA6 +%zu more %s", hidden, hidden == 1 ? "line" : "lines") : xstrdup("\xE2\x80\xA6");
        char *mh = *hint ? xasprintf("%s %s", m, hint) : xstrdup(m);
        char *fg = tc_fg(TUI_TC_DIM, mh);
        strvec_push_own(out, xasprintf("%s%s", prefix, fg));
        free(fg), free(mh), free(m), free(hint);
    }
    free(prefix);
    free(quote);
}

static char *irc_title(const char *from) {
    char *f = str_trim(from ? from : ""), *c = tc_clean_text(*f ? f : "?"), *t = xasprintf("IRC %s %s", tc_sym("nav.back"), c);
    free(c), free(f);
    return t;
}

/* the head row and the message under it, cut to the width */
static void message_rows(const char *title, const char *age, bool reply, const char *body, size_t lines, bool expanded, int width, strvec_t *out) {
    strvec_t rows = {0};
    const char *meta[2];
    size_t n = 0;
    char *icon = tc_styled_sym("tool.irc", TUI_TC_ACCENT);
    if (age && *age) meta[n++] = age;
    if (reply) meta[n++] = "reply";
    tc_status_line_t sl = {.icon_override = icon, .spinner = -1, .title = title, .title_slot = -1, .meta = meta, .nmeta = n};
    strvec_push_own(&rows, tc_status_line(&sl));
    body_rows(body, expanded, lines, width, &rows);
    for (size_t i = 0; i < rows.n; i++) strvec_push_own(out, tui_truncate_to_width(rows.v[i], width, NULL));
    strvec_free(&rows);
    free(icon);
}

void tc_irc_rows(const json_t *messages, bool expanded, int width, strvec_t *out) {
    const json_t *m;
    json_arr_foreach(messages, i, m) {
        int64_t ts = json_get_int(m, "ts", 0), secs = (now_ms() - ts + 500) / 1000;
        char *title = irc_title(json_get_str(m, "from")), *age = ts ? tc_format_age(MAX(1, secs)) : NULL;
        message_rows(title, age, json_get_str(m, "replyTo") != NULL, json_get_str(m, "body"), LISTED_LINES, expanded, width, out);
        free(age), free(title);
    }
}

tui_node_t *tc_irc_card(const char *from, const char *body, int64_t ts, bool reply, const char *age, bool expanded) {
    tc_presenter_for(NULL); /* registers the look */
    tui_node_t *n = tui_node_new("card");
    json_t *term = json_obj();
    char *title = irc_title(from);
    json_t *head = tc_spans(title, "toolTitle strong");
    bool has_body = body && body[strspn(body, " \t\r\n")];
    if (reply) json_push(head, tc_span(" reply", "muted"));
    tui_node_set_str(n, "role", "omp.irc.incoming");
    tui_node_set_str(n, "chatPart", "note");
    tui_node_set_str(n, "tone", "info");
    tui_node_set(n, "head", head);
    tui_node_set_bool(n, "collapsible", has_body);
    tui_node_set(n, "preview", tc_preview_lines(CARD_LINES));
    tc_set_str(term, "age", age);
    json_set_bool(term, "expanded", expanded);
    tui_node_set(n, "term", term);
    if (ts) {
        tui_node_t *row = tui_node_new("row"), *clock = tui_node_new("elapsed");
        tui_node_set_str(row, "gap", "xs");
        tui_node_set_int(clock, "age", MAX(0, now_ms() - ts));
        tui_node_set_str(clock, "format", "short");
        tui_node_add(row, clock);
        tui_node_add(row, tc_spans_node(tc_spans("ago", "dim"), NULL));
        tui_node_add(n, row);
    }
    if (has_body) tui_node_add(n, tc_text_node("md", body));
    free(title);
    return n;
}

static void paint_irc(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const json_t *head = pt_prop(n, "head");
    size_t count = tui_node_count(n);
    const tui_node_t *last = count ? tui_node_at(n, count - 1) : NULL;
    const char *body = last && str_eq(tui_node_kind(last), "md") ? pt_str(last, "text") : "", *age = json_sv(pt_term(n, "age"));
    message_rows(tc_span_at(head, 0), age, json_len(head) > 1, body, CARD_LINES, json_truthy(pt_term(n, "expanded")), tui_paint_width(cx), &out->rows);
}

void tc_irc_init(void) { tui_painter_define_role("card", "omp.irc", true, paint_irc); }
