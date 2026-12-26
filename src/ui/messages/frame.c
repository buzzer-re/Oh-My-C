/* frame.c - messages of extensions, hooks and omc's own subsystems: a card headed by the message's type with its text as
 * Markdown (port of ui/transcript/messages/frame.tsx and ui/styles/messages/frame.ts), a request a /btw answer passed to the
 * agent (ui/transcript/btw-aside.tsx BtwToMain). */
#include "ui/messages/messages.h"

#include "coding/btw.h"
#include "core/embed.h"
#include "ui/tools/tc.h"

#define HOOK_COLLAPSED_LINES 5

/* the message's text blocks, one per line (messageText) */
static char *message_text(const json_t *msg) {
    const json_t *c = json_get(msg, "content"), *part;
    if (json_is_str(c)) return xstrdup(json_sv(c));
    sb_t b = SB_INIT;
    bool first = true;
    json_arr_foreach(c, i, part) {
        if (!str_eq(json_get_str(part, "type"), "text")) continue;
        if (!first) sb_putc(&b, '\n');
        sb_append(&b, json_get_str(part, "text") ? json_get_str(part, "text") : "");
        first = false;
    }
    return sb_detach(&b);
}

static tui_node_t *btw_to_main(msgview_t *v) {
    char *raw = ai_message_text(v->msg), *text = btw_sanitize_display(raw);
    tui_node_t *col = msg_node(NULL, "col", NULL, "omp.btw.aside");
    tui_node_set_str(col, "tone", "success");
    tui_node_set_str(col, "gap", "sm");
    msg_spans(col, "head", "omp.btw.aside.question", msg_span(NULL, "btw \xe2\x86\x92 main", "accent"));
    tui_node_set_str(msg_md(col, "body", text), "role", "omp.btw.aside.answer");
    free(text);
    free(raw);
    return col;
}

tui_node_t *msg_custom(msgview_t *v) {
    const char *type = json_get_str(v->msg, "customType");
    if (str_eq(type, "btw-inject")) return btw_to_main(v);
    tui_node_t *fleet = msg_fleet_row(v);
    if (fleet) return fleet;
    bool hook = str_eq(json_get_str(v->msg, "role"), "hookMessage");
    if (!type) type = "custom-message";
    tui_node_t *card = msg_node(NULL, "card", NULL, hook ? "omp.hook" : "omp.custom");
    char *text = message_text(v->msg);
    json_t *term = json_obj();
    json_set_str(term, "icon", hook ? "icon.extensionHook" : "icon.package");
    json_set_str(term, "tag", type);
    if (hook && !v->done) json_set_int(term, "fold", HOOK_COLLAPSED_LINES);
    tui_node_set(card, "term", term);
    tui_node_set(card, "head", msg_span(NULL, type, "customMessageLabel strong"));
    tui_node_set_bool(card, "collapsible", hook);
    if (hook) {
        json_t *preview = json_obj();
        json_set_int(preview, "lines", HOOK_COLLAPSED_LINES);
        tui_node_set(card, "preview", preview);
        tui_node_set_bool(card, "collapsed", !mv_expanded(v));
        tui_node_set_handlers(card, &(tui_handlers_t){.on_event = msg_on_fold, .ud = v});
    }
    msg_md(card, NULL, text);
    free(text);
    return card;
}

/* ---------- the looks ---------- */

/* a round border in borderMuted around a customMessageBg fill with one row and one cell of padding */
static void outlined(tui_paint_t *cx, tui_block_t *out, const strvec_t *body, int width) {
    int inner = width - 2;
    const char *h = pt_repeat(cx, tui_sym("boxRound.horizontal"), inner), *side = pt_fg(cx, TUI_TC_BORDER_MUTED, tui_sym("boxRound.vertical"));
    pt_row(out, pt_fg(cx, TUI_TC_BORDER_MUTED, pt_fmt(cx, "%s%s%s", tui_sym("boxRound.topLeft"), h, tui_sym("boxRound.topRight"))));
    for (size_t i = 0; i < body->n + 2; i++) {
        const char *row = pt_fmt(cx, " %s", i == 0 || i > body->n ? "" : body->v[i - 1]);
        const char *fill = pt_fmt(cx, "%s%s", row, pt_spaces(cx, inner - tui_visible_width(row)));
        pt_row(out, pt_fmt(cx, "%s%s%s", side, pt_bg(cx, TUI_TC_CUSTOM_MESSAGE_BG, fill), side));
    }
    pt_row(out, pt_fg(cx, TUI_TC_BORDER_MUTED, pt_fmt(cx, "%s%s%s", tui_sym("boxRound.bottomLeft"), h, tui_sym("boxRound.bottomRight"))));
}

static void paint_frame(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx), inner = MAX(1, width - 4);
    if (width < 5) return;
    strvec_t body = {0};
    char *tag = tui_bold(pt_fmt(cx, "%s %s", tui_sym(json_sv(pt_term(n, "icon"))), json_sv(pt_term(n, "tag"))));
    tui_wrap_text_with_ansi(pt_fg(cx, TUI_TC_CUSTOM_MESSAGE_LABEL, tag), inner, &body);
    free(tag);
    strvec_push(&body, "");
    const char *text = pt_str(tui_node_at(n, 0), "text");
    int fold = (int)json_get_int(pt_prop(n, "term"), "fold", 0);
    const char *cut = fold ? text : NULL;
    for (int k = 0; k < fold && cut; k++)
        if ((cut = strchr(cut, '\n')) && k + 1 < fold) cut++;
    if (cut) text = pt_fmt(cx, "%.*s\n" PT_ELLIPSIS, (int)(cut - text), text);
    tui_md_opts_t mo;
    tui_md_opts_default(&mo);
    mo.text_slot = TUI_TC_CUSTOM_MESSAGE_TEXT;
    tui_md_render(text, inner, &mo, &body);
    outlined(cx, out, &body, width);
    strvec_free(&body);
}

/* a `btw → main` head over the text behind the success `btw.rail` */
static void paint_aside(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *glyph = pt_fmt(cx, "%s ", tui_sym("btw.rail")), *rail = pt_fg(cx, TUI_TC_SUCCESS, glyph);
    int inner = MAX(1, tui_paint_width(cx) - tui_visible_width(glyph));
    strvec_t rows = {0};
    tui_wrap_text_with_ansi(pt_fg(cx, TUI_TC_ACCENT, pt_plain(cx, pt_prop(tui_node_at(n, 0), "spans"))), inner, &rows);
    tui_md_opts_t mo;
    tui_md_opts_default(&mo);
    tui_md_render(pt_str(tui_node_at(n, 1), "text"), inner, &mo, &rows);
    for (size_t i = 0; i < rows.n; i++) pt_row(out, pt_fmt(cx, "%s%s", rail, rows.v[i]));
    strvec_free(&rows);
}

void msg_frame_look(void) {
    tui_painter_define_role("card", "omp.custom", false, paint_frame);
    tui_painter_define_role("card", "omp.hook", false, paint_frame);
    tui_painter_define_role("col", "omp.btw.aside", false, paint_aside);
}

/* btw-aside.css, sent to every surface when the terminal takes stylesheets */
void ui_native_stylesheets(void) {
    tui_native_stylesheet("omp-btw-aside", embed_get("assets/tui/btw-aside.css", NULL));
}
