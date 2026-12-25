/* error_banner.c - a turn's error pinned over the composer until the next message (port of omp ui/overlays/panels/
 * error-banner.tsx and ui/styles/panels/error-banner.ts). Natively its first line with Details and Dismiss; in a text terminal
 * a red-ruled block of at most four rows. */
#include "ui/dock/dock.h"

#define HEADLINE_MAX 80 /* longer ones offer Details even on one line */
#define MAX_ROWS 4

void ui_error_banner_show(ui_t *u, const char *message) {
    char *plain = tui_strip_ansi(message ? message : "");
    free(u->dock.error);
    u->dock.error = msg_trim(plain);
    u->dock.error_open = false;
    free(plain);
    tui_request_render(u->tui);
}

void ui_error_banner_clear(ui_t *u) {
    if (!u->dock.error) return;
    free(u->dock.error);
    u->dock.error = NULL;
    tui_request_render(u->tui);
}

static bool on_banner(tui_node_t *n, const tui_event_t *ev, void *ud) {
    ui_t *u = ud;
    if (dock_click(ev, "dismiss")) {
        ui_error_banner_clear(u);
        return true;
    }
    if (!dock_click(ev, "details")) return false;
    u->dock.error_open = !u->dock.error_open;
    tui_request_render(u->tui);
    return true;
}

/* ActionButton */
static void button(tui_node_t *row, const char *id, const char *label) {
    tui_node_t *b = msg_node(row, "button", id, "omp.btn");
    tui_node_set_str(b, "text", label);
    tui_node_set_str(b, "title", label);
    msg_click(b, id);
}

static void native_banner(tui_node_t *n, const ui_dock_t *d) {
    char *text = tui_replace_tabs(d->error), *head = xstrndup(text, strcspn(text, "\n"));
    if (!*head) free(head), head = xstrdup("Error");
    bool more = strcmp(text, head) != 0 || pt_utf16_at(head, strlen(head)) > HEADLINE_MAX;
    if (d->error_open) {
        tui_node_t *t = msg_spans(n, NULL, NULL, msg_span(NULL, text, "error"));
        tui_node_set_int(t, "grow", 1);
        tui_node_set_str(t, "wrap", "word");
    } else {
        tui_node_t *t = msg_spans(n, NULL, NULL, msg_span(NULL, head, "error"));
        tui_node_set_int(t, "grow", 1);
        tui_node_set_int(t, "lines", 1);
        tui_node_set_str(t, "truncate", "end");
        tui_node_set(t, "title", msg_str(text));
    }
    if (more) button(n, "details", d->error_open ? "Less" : "Details");
    button(n, "dismiss", "Dismiss");
    free(head);
    free(text);
}

static tui_node_t *banner_describe(tui_component_t *c) {
    ui_t *u = c->user;
    dock_looks_init();
    if (!u->dock.error) return tui_describe_nothing();
    tui_node_t *n = msg_node(NULL, "row", NULL, "omp.errorBanner");
    tui_node_set_str(n, "tone", "error");
    tui_node_set_str(n, "gap", "sm");
    tui_node_set_str(n, "align", u->dock.error_open ? "start" : "center");
    if (tui_native_rendering()) {
        tui_node_set_handlers(n, &(tui_handlers_t){.on_event = on_banner, .ud = u});
        native_banner(n, &u->dock);
    } else {
        json_t *term = json_obj();
        json_set_str(term, "message", u->dock.error);
        tui_node_set(n, "term", term);
    }
    return n;
}

static const tui_component_vt BANNER_VT = {"error-banner", NULL, NULL, NULL, NULL};

tui_component_t *dock_error_banner_new(ui_t *u) {
    tui_component_t *c = xcalloc(1, sizeof *c);
    tui_component_init(c, &BANNER_VT);
    c->describe = banner_describe;
    c->user = u;
    return c;
}

static void paint_banner(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    const char *rule = pt_fg(cx, TUI_TC_ERROR, pt_repeat(cx, tui_sym("boxRound.horizontal"), MAX(1, width)));
    pt_row(out, "");
    pt_row(out, rule);
    msg_error_rows(&out->rows, json_sv(pt_term(n, "message")), width, MAX_ROWS, true);
    msg_text_rows(&out->rows, pt_fg(cx, TUI_TC_DIM, "Dismissed when you send your next message."), width);
    pt_row(out, rule);
}

void dock_error_banner_look(void) { tui_painter_define_role("row", "omp.errorBanner", false, paint_banner); }
