/* request.c - the connection line (port of ui/transcript/messages/request-line.tsx): what a reply's provider request is doing
 * while the reply shows no progress. A spinner and the phase; expanded, its details, and natively Copy diagnostics and
 * Abort & retry. omp's Open raw stream is not offered: omc keeps no raw events. */
#include "ui/messages/messages.h"

#include "coding/reqtrace.h"
#include "config/settings.h"
#include "tui/motion.h"

/* `orbit` in the terminal: an arc travelling around the cell */
static const char *const ORBIT_FRAMES[] = {"\xe2\x97\x9c", "\xe2\x97\xa0", "\xe2\x97\x9d",
                                           "\xe2\x97\x9e", "\xe2\x97\xa1", "\xe2\x97\x9f"};

/* showsContent: the reply already shows text, thinking or a tool call */
static bool shows_content(const json_t *msg) {
    const json_t *b;
    json_arr_foreach(json_get_arr(msg, "content"), i, b) {
        const char *t = json_get_str(b, "type");
        if (str_eq(t, "toolCall")) return true;
        if (str_eq(t, "text") && msg_visible(json_get_str(b, "text"))) return true;
        if (str_eq(t, "thinking") && msg_visible(json_get_str(b, "thinking"))) return true;
    }
    return false;
}

/* display.requestStatusDelaySeconds: how long a reply may show no progress before its request line explains it */
static int64_t delay_ms(void) {
    return (int64_t)(settings_num("display.requestStatusDelaySeconds", REQTRACE_DEFAULT_DELAY_MS / 1000) * 1000);
}

static json_t *row_spans(const rt_row_t *r) {
    static const char *const TONES[] = {[RT_DIM] = "dim", [RT_MUTED] = "muted", [RT_WARNING] = "warning", [RT_ACCENT] = "accent"};
    json_t *spans = json_arr();
    for (size_t i = 0; i < r->n; i++) msg_span(spans, r->v[i].t, TONES[r->v[i].s]);
    return spans;
}

static bool on_fold(tui_node_t *n, const tui_event_t *ev, void *ud) {
    if (ev->type != TUI_EV_TOGGLE) return false;
    mv_set_expanded(ud, !ev->on);
    return true;
}

void msg_request_line(tui_node_t *parent, msgview_t *v) {
    v->req_shown = false;
    if (!v->trace || !v->streaming) return;
    rt_row_t head = {0};
    rt_rows_t details = {0};
    bool expanded = mv_expanded(v);
    if (reqtrace_line(v->trace, shows_content(v->msg), now_ms(), delay_ms(), &head, expanded ? &details : NULL)) {
        v->req_shown = true;
        bool warn = head.n && head.v[0].s == RT_WARNING; /* the spinner takes the phase's tone (omp b7b95a5d88) */
        tui_node_t *section = msg_node(parent, "section", "request", "omp.assistant.request");
        tui_node_set_bool(section, "collapsible", true);
        tui_node_set_bool(section, "collapsed", !expanded);
        tui_node_set_handlers(section, &(tui_handlers_t){.on_event = on_fold, .ud = v});
        json_t *term = json_obj();
        json_set_int(term, "frame", tui_shared_spinner_frame((int)ARRAY_LEN(ORBIT_FRAMES)));
        tui_node_set(section, "term", term);
        tui_node_t *row = msg_node(section, "row", "head", NULL);
        tui_node_set_str(row, "gap", "sm");
        tui_node_set_str(row, "align", "center");
        tui_node_t *spin = msg_node(row, "spinner", "spin", "omp.assistant.request.spin");
        tui_node_set_str(spin, "style", "orbit");
        if (warn) tui_node_set_str(spin, "tone", "warning");
        msg_spans(row, "text", NULL, row_spans(&head));
        for (size_t i = 0; i < details.n; i++) {
            char key[24];
            snprintf(key, sizeof key, "d%zu", i);
            msg_spans(section, key, NULL, row_spans(&details.v[i]));
        }
        if (tui_native_rendering()) {
            tui_node_t *acts = msg_node(section, "row", "actions", "omp.assistant.request.actions");
            tui_node_set_str(acts, "gap", "xs");
            tui_node_set_str(acts, "align", "center");
            tui_node_t *copy = msg_node(acts, "button", "copy", NULL), *restart = msg_node(acts, "button", "restart", NULL);
            tui_node_set_str(copy, "text", "Copy diagnostics");
            tui_node_set_str(copy, "size", "sm");
            msg_click(copy, "copy-request");
            json_t *keys = json_arr();
            json_push_str(keys, "F5");
            tui_node_set_str(restart, "text", "Abort & retry");
            tui_node_set_str(restart, "size", "sm");
            tui_node_set_str(restart, "variant", "danger");
            tui_node_set(restart, "keys", keys);
            msg_click(restart, "restart-request");
        }
    }
    rt_row_free(&head);
    rt_rows_free(&details);
}

char *msg_request_diagnostics(const msgview_t *v) {
    if (!v->trace) return NULL;
    rt_rows_t rows = {0};
    reqtrace_report_rows(v->trace, now_ms(), &rows);
    sb_t b = SB_INIT;
    for (size_t i = 0; i < rows.n; i++) {
        char *row = rt_row_text(&rows.v[i]);
        if (i) sb_putc(&b, '\n');
        sb_append(&b, row);
        free(row);
    }
    rt_rows_free(&rows);
    return sb_detach(&b);
}

char *msg_request_facts(const json_t *msg) {
    strvec_t facts = {0};
    const json_t *ttft = json_get(msg, "ttft"), *took = json_get(msg, "duration");
    const char *id = json_get_str(msg, "requestId");
    if (json_is_num(ttft)) {
        char *d = fmt_duration(ttft->u.num.d);
        strvec_push_own(&facts, xasprintf("first token %s", d));
        free(d);
    }
    if (json_is_num(took)) {
        char *d = fmt_duration(took->u.num.d);
        strvec_push_own(&facts, xasprintf("request %s", d));
        free(d);
    }
    if (id && *id) strvec_push(&facts, id);
    char *r = facts.n ? strvec_join(&facts, " \xc2\xb7 ") : NULL;
    strvec_free(&facts);
    return r;
}

/* spans that each name one theme color */
static const char *paint_row(tui_paint_t *cx, const tui_node_t *text) {
    const json_t *span;
    const char *row = "";
    json_arr_foreach(pt_prop(text, "spans"), i, span)
        row = pt_fmt(cx, "%s%s", row, pt_fg(cx, (tui_tc_t)tui_theme_slot_from_name(json_get_str(span, "s")), json_get_str(span, "t")));
    return row;
}

void msg_request_rows(const tui_node_t *section, tui_paint_t *cx, tui_block_t *out) {
    int frame = (int)json_get_int(pt_prop(section, "term"), "frame", 0);
    if (out->rows.n) pt_row(out, "");
    for (size_t i = 0; i < tui_node_count(section); i++) {
        tui_node_t *c = tui_node_at(section, i);
        if (!strcmp(tui_node_kind(c), "text")) {
            msg_text_rows(&out->rows, paint_row(cx, c), tui_paint_width(cx));
        } else if (str_eq(tui_node_key(c), "head")) {
            const char *tone = pt_str(tui_node_at(c, 0), "tone");
            const char *spin = pt_fg(cx, tone ? TUI_TC_WARNING : TUI_TC_ACCENT, ORBIT_FRAMES[(size_t)frame % ARRAY_LEN(ORBIT_FRAMES)]);
            msg_text_rows(&out->rows, pt_fmt(cx, "%s %s", spin, paint_row(cx, tui_node_at(c, 1))), tui_paint_width(cx));
        }
    }
}

/* ---------- its clock ---------- */

static int g_timer;

/* the line re-reads its request on its own clock: each spinner frame while shown, and as it appears or leaves */
static void request_tick(void *ud) {
    ui_t *u = ud;
    msgview_t *v = u->cur_assistant;
    if (!v || !v->trace || !v->streaming || reqtrace_ended(v->trace)) {
        tui_remove_timer(u->tui, g_timer);
        g_timer = 0;
        if (v && v->req_shown) {
            v->dirty = true;
            tui_request_render(u->tui);
        }
        return;
    }
    bool shown = reqtrace_line(v->trace, shows_content(v->msg), now_ms(), delay_ms(), NULL, NULL);
    if (shown || shown != v->req_shown) {
        v->dirty = true;
        tui_request_render(u->tui);
    }
}

void ui_request_present(ui_t *u, reqtrace_t *t) {
    if (!t || reqtrace_ended(t)) return;
    msgview_t *v = u->cur_assistant;
    if (!v) { /* #presentPendingReply: the reply's view mounts as the request goes out */
        v = mv_new(MV_ASSISTANT);
        v->msg = json_obj();
        json_set_str(v->msg, "role", "assistant");
        json_set(v->msg, "content", json_arr());
        v->streaming = true;
        add_view(u, v);
        u->cur_assistant = v;
        toolcard_stream_begin();
    }
    reqtrace_unref(v->trace);
    v->trace = reqtrace_ref(t);
    if (!g_timer && u->tui) /* a Tern terminal turns the spinner itself: only the seconds move */
        g_timer = tui_spinner_animated() && !tui_native_rendering() ? tui_add_clock_timer(u->tui, NULL, request_tick, u)
                                                                    : tui_add_timer(u->tui, 1000, true, request_tick, u);
}

void ui_request_restore(ui_t *u) {
    app_t *a = ui_view_app(u);
    reqtrace_t *t = a && a->requests ? reqmon_live(a->requests) : NULL;
    if (t) ui_request_present(u, t);
    reqtrace_unref(t);
}

void ui_request_settled(msgview_t *v) {
    reqtrace_unref(v->trace);
    v->trace = NULL;
    v->dirty = true;
}
