/* tc_default.c - `default`: the generic card of tools without a presenter (omp ui/tools/default.tsx, args.ts and
 * ui/styles/tools/default.ts). */
#include "ui/tools/tc_view.h"

#include "img/img.h"
#include "tui/ansi.h"
#include "tui/term/painters.h"
#include "tui/termcaps.h"

#define SUMMARY_CHARS 160 /* the head's args summary */
#define VALUE_CHARS 24    /* one string value in it */

/* ---------- presenter ---------- */

/* argsSummaryChars: `query="retry", limit=10, nested={2 keys}` within `max` characters; later pairs give way to `…` */
static char *args_summary_chars(const json_t *args, size_t max) {
    sb_t b = SB_INIT;
    const char *key;
    json_t *val;
    size_t len = 0;
    json_obj_foreach(args, i, key, val) {
        if (str_eq(key, tc_meta_keys[0]) || str_eq(key, tc_meta_keys[1])) continue;
        char *v = tc_format_scalar(val, VALUE_CHARS), *pair = xasprintf("%s%s=%s", b.len ? ", " : "", key, v);
        size_t n = (size_t)pt_utf16_at(pair, strlen(pair));
        bool full = b.len && len + n > max;
        sb_append(&b, full ? ", " PT_ELLIPSIS : pair);
        len += n;
        free(pair);
        free(v);
        if (full) break;
    }
    return sb_detach(&b);
}

/* `text` with `[Image: [mime] WxH]` per image the transcript does not draw (withImagesAsText) */
static char *with_image_labels(char *text, const json_t *content) {
    const json_t *blk;
    json_arr_foreach(content, i, blk) {
        if (!str_eq(json_get_str(blk, "type"), "image")) continue;
        const char *mime = json_get_str(blk, "mimeType") ? json_get_str(blk, "mimeType") : "", *data = json_get_str(blk, "data");
        int w = 0, h = 0;
        if (data) {
            size_t n = 0;
            uint8_t *bytes = base64_decode(data, strlen(data), &n);
            img_meta_t m;
            if (bytes && img_sniff(bytes, n, &m) && img_fmt_from_mime(mime) == m.fmt) w = m.w, h = m.h;
            free(bytes);
        }
        char *label = tui_image_fallback(mime, w, h, NULL);
        char *joined = *text ? xasprintf("%s\n%s", text, label) : xstrdup(label);
        free(text);
        free(label);
        text = joined;
    }
    return text;
}

bool tc_default_present(const tc_call_t *c, tc_view_t *v) {
    json_t *term = tc_view_term(v);
    json_set_str(term, "look", "default");
    char *summary = json_is_obj(c->args) ? args_summary_chars(c->args, SUMMARY_CHARS) : xstrdup("");
    if (*summary) tc_head_str(v, "target", summary);
    free(summary);
    json_set_str(tc_view_head(v), "targetKind", "text");
    if (c->args) json_set(term, "args", json_clone(c->args));
    if (c->nested) json_set_str(term, "icon", tc_op_icon(c->name));
    if (!c->has_result) return true;
    char *all = tc_result_text(c->content), *first = tc_text_of(c->content);
    if (!c->show_images) {
        all = with_image_labels(all, c->content);
        first = with_image_labels(first, c->content);
    }
    char *text = tc_trim_end(all), *shown = tc_trim_end(first);
    if (*text) {
        tc_view_add(v, tc_text_node("ansi", text));
        /* the card shows the first text block only */
        if (strcmp(text, shown) != 0) json_set_str(term, "shown", shown);
    } else if (!c->nested) {
        json_t *spans = json_arr();
        json_push(spans, tc_span("(no output)", "muted"));
        tc_view_add(v, tc_spans_node(spans, "word"));
    }
    free(shown);
    free(text);
    free(first);
    free(all);
    if (c->is_error) v->tone = "error";
    return true;
}

/* ---------- look ---------- */

/* the title row: wrapped, or one cut row carrying the args summary inside a shell run */
static void title_row(tui_node_t *n, tui_paint_t *cx, int cw, strvec_t *rows) {
    const char *title = pt_plain(cx, tc_look_prop(n, "title"));
    const json_t *args = tc_look_term(n, "args");
    const char *icon = json_sv(tc_look_term(n, "icon"));
    tc_status_t st = tc_look_status(n);
    int spinner = tc_look_spinner(n, cx);
    char *glyph = !icon                 ? NULL
                  : tc_look_failed(n) ? tc_status_icon(TC_ST_ERROR, -1)
                                      : tc_fg(TUI_TC_MUTED, tc_tool_icon(icon));
    tc_status_line_t sl = {.icon = st == TC_ST_PENDING && spinner >= 0 ? TC_ST_RUNNING : st, .icon_override = glyph,
                           .spinner = spinner, .title = title, .title_slot = -1};
    char *head = tc_status_line(&sl);
    free(glyph);
    if (tc_look_nested(n) && !tc_look_expanded(n) && json_len(args)) {
        char *pv = tc_json_inline(args, MAX(20, cw - tui_visible_width(head) - 1));
        if (*pv) {
            char *row = xasprintf("%s %s", head, pt_fg(cx, TUI_TC_DIM, pv));
            free(head);
            head = tui_truncate_to_width(row, cw, NULL);
            free(row);
        }
        free(pv);
    }
    strvec_push_own(rows, head);
}

static void args_rows(tui_node_t *n, tui_paint_t *cx, int cw, strvec_t *rows) {
    const json_t *args = tc_look_term(n, "args");
    if (!args) return;
    if (tc_look_expanded(n)) {
        strvec_push(rows, "");
        strvec_push(rows, pt_fg(cx, TUI_TC_DIM, "Args"));
        bool cut = false;
        strvec_t tree = {0}; /* tree rows are cut to the width (omp fa91f73125) */
        tui_json_rows(args, &TC_EXPANDED_JSON, tc_meta_keys, &tree, &cut);
        for (size_t i = 0; i < tree.n; i++) strvec_push(rows, pt_cut(cx, tree.v[i], cw, NULL));
        strvec_free(&tree);
        if (cut) strvec_push(rows, pt_fg(cx, TUI_TC_DIM, PT_ELLIPSIS));
        strvec_push(rows, "");
    } else if (!tc_look_nested(n) && json_is_obj(args) && json_len(args)) {
        const char *branch = tc_sym("tree.last");
        char *pv = tc_json_inline(args, MAX(20, cw - tui_visible_width(branch) - 2));
        if (*pv) strvec_push(rows, pt_fmt(cx, " %s %s", pt_fg(cx, TUI_TC_DIM, branch), pt_fg(cx, TUI_TC_DIM, pv)));
        free(pv);
    }
}

/* a JSON document as its tree; false: draw the text */
static bool json_output(const char *text, bool expanded, strvec_t *rows) {
    if ((text[0] != '{' && text[0] != '[') || strlen(text) > 64 * 1024) return false;
    json_t *j = json_parse_str(text);
    if (!j) return false;
    strvec_t tree = {0};
    bool cut = false;
    tui_json_rows(j, expanded ? &TC_EXPANDED_JSON : &TC_COLLAPSED_JSON, NULL, &tree, &cut);
    json_free(j);
    bool drawn = tree.n && !(expanded && cut);
    if (drawn) {
        for (size_t i = 0; i < tree.n; i++) strvec_push(rows, tree.v[i]);
        if (!expanded) strvec_push_own(rows, tc_expand_hint());
    }
    strvec_free(&tree);
    return drawn;
}

static void output_rows(tui_paint_t *cx, const char *text, bool expanded, int cw, strvec_t *rows) {
    if (json_output(text, expanded, rows)) return;
    strvec_t lines = {0}, styled = {0};
    tc_split_lines(text, &lines);
    for (size_t i = 0; i < lines.n; i++) {
        const char *l = pt_tabs(cx, lines.v[i]), *s = strstr(l, "\x1b[") ? l : pt_fg(cx, TUI_TC_TOOL_OUTPUT, l);
        strvec_push(&styled, expanded ? s : pt_cut(cx, s, cw, NULL));
    }
    tc_pane_t pane = {.lines = &styled, .expanded = expanded, .collapsed_max = 4, .style_plain = true, .hint_when_uncapped = true};
    tc_output_pane(&pane, rows);
    strvec_free(&styled);
    strvec_free(&lines);
}

static void card_rows(tui_node_t *n, tui_paint_t *cx, int cw, strvec_t *rows) {
    title_row(n, cx, cw, rows);
    args_rows(n, cx, cw, rows);
    const char *shown = json_sv(tc_look_term(n, "shown"));
    for (size_t i = 0; i < tc_look_count(n); i++) {
        const tui_node_t *c = tc_look_at(n, i);
        const char *kind = tui_node_kind(c);
        if (!strcmp(kind, "text") || (shown && !*shown)) strvec_push(rows, pt_fg(cx, TUI_TC_DIM, "(no output)"));
        else if (!strcmp(kind, "ansi")) output_rows(cx, shown ? shown : pt_str(c, "text"), tc_look_expanded(n), cw, rows);
        else continue;
        break;
    }
}

static void paint_default(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    if (tc_look_nested(n)) { /* inside the shell frame the card is bare: no tint or pad; collapsed, one row */
        card_rows(n, cx, MAX(1, width), &out->rows);
        return;
    }
    strvec_t rows = {0};
    card_rows(n, cx, MAX(1, width - 2), &rows);
    tc_status_t st = tc_look_status(n);
    tc_tinted_box(&rows, width,
                  st == TC_ST_PENDING ? TUI_TC_TOOL_PENDING_BG : st == TC_ST_ERROR ? TUI_TC_TOOL_ERROR_BG : TUI_TC_TOOL_SUCCESS_BG,
                  &out->rows);
    strvec_free(&rows);
}

void tc_default_init(void) {
    static const tc_presenter_t PRESENTER = {.present = tc_default_present};
    static const tc_look_t LOOK = {.paint = paint_default, .margin = true, .animated = true};
    tc_presenter_define("default", &PRESENTER);
    tc_look_define("default", &LOOK);
}
