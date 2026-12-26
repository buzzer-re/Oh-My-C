/* hook_selector.c - see hook_selector.h */
#include "ui/overlays/hook_selector.h"

static json_t *span1(const char *text, const char *style) { return msg_span(NULL, text, style); }

static void options_list(tui_node_t *card, const hook_card_t *v, int lines) {
    tui_node_t *list = msg_node(card, "list", "list", "omp.hook-select.options");
    json_t *max = json_obj();
    json_set_int(max, "lines", lines);
    tui_node_set(list, "max", max);
    tui_node_set_str(list, "empty", "No matching options");
    char *filter = v->query ? str_trim(v->query) : NULL;
    if (filter && *filter) tui_node_set(list, "filter", msg_str(filter));
    free(filter);
    for (size_t i = 0; i < v->nshown; i++) {
        int o = v->shown ? v->shown[i] : (int)i;
        char key[16];
        snprintf(key, sizeof key, "%d", o);
        tui_node_t *item = msg_node(list, "item", key, NULL);
        if (v->icons && v->icons[o] && *v->icons[o]) tui_node_set_str(item, "icon", v->icons[o]);
        tui_node_set(item, "label", span1(v->labels[o], NULL));
        if (v->descs && v->descs[o] && *v->descs[o]) tui_node_set(item, "detail", span1(v->descs[o], "muted"));
        if ((int)i == v->sel) tui_node_set_str(list, "selected", key);
    }
}

/* the options of a question, the first (its default) rightmost, the highlighted one primary */
static void option_buttons(tui_node_t *row, const hook_card_t *v) {
    for (size_t i = v->n; i-- > 0;) {
        char act[32];
        snprintf(act, sizeof act, "pick:%zu", i);
        bool on = (int)i == v->sel;
        char *title = on ? dock_tooltip(v->labels[i], dock_key("tui.select.confirm", "enter")) : NULL;
        ov_button(row, act, v->labels[i], &(ov_button_t){.title = title, .tone = on ? "accent" : NULL});
        free(title);
    }
}

bool hook_card_focus(ui_t *u, const tui_event_t *ev) {
    if (ev->type != TUI_EV_FOCUS) return false;
    ui_focus_editor_area(u);
    return true;
}

tui_node_t *hook_card(ui_t *u, const hook_card_t *v, tui_component_t *c, bool (*on_event)(tui_node_t *n, const tui_event_t *ev, void *ud)) {
    tui_node_t *card = msg_node(NULL, "col", NULL, v->confirm ? "omp.overlay.hook-confirm" : "omp.overlay.hook-select");
    ov_handle(card, c, on_event);
    tui_node_t *head = msg_node(card, "col", "head", "omp.hook-select.head"), *line = msg_node(head, "row", "line", NULL);
    tui_node_set_str(head, "gap", "xs");
    tui_node_set_str(line, "align", "baseline");
    tui_node_set_str(line, "gap", "md");
    tui_node_t *title = msg_spans(line, "title", "omp.hook-select.title", span1(v->title, NULL));
    tui_node_set_int(title, "grow", 1);
    tui_node_set_str(title, "wrap", "word");
    if (v->detail && *v->detail) tui_node_set_str(msg_spans(head, "detail", "omp.hook-select.detail", span1(v->detail, NULL)), "wrap", "word");
    if (!v->confirm) options_list(card, v, v->lines ? v->lines : MAX(4, MIN(15, tui_term(u->tui)->rows - 12)));
    if (v->query && *v->query) tui_node_set_str(msg_spans(card, "search", NULL, msg_span(span1("Search: ", "dim"), v->query, NULL)), "wrap", "none");
    if (!v->confirm && !v->help) return card;
    tui_node_t *row = msg_node(card, "row", "actions", "omp.actions");
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(row, "gap", "sm");
    if (v->help) {
        tui_node_t *help = msg_spans(row, "help", NULL, span1(v->help, "muted"));
        tui_node_set_str(help, "truncate", "end");
        tui_node_set_int(help, "lines", 1);
    }
    tui_node_set_int(msg_node(row, "spacer", NULL, NULL), "grow", 1);
    if (v->confirm) option_buttons(row, v);
    return card;
}

hook_did_t hook_card_event(const tui_event_t *ev, int *option) {
    const char *item = ev->type == TUI_EV_SELECT || ev->type == TUI_EV_ACTIVATE ? ev->item : NULL;
    if (ev->type == TUI_EV_ACTION && ev->act) {
        if (!strcmp(ev->act, "close") || !strcmp(ev->act, "cancel")) return HOOK_CANCEL;
        if (!strcmp(ev->act, "confirm")) return HOOK_CONFIRM;
        if (str_starts(ev->act, "pick:")) item = ev->act + strlen("pick:");
    }
    if (!item || !*item || item[strspn(item, "0123456789")]) return HOOK_IGNORED;
    *option = atoi(item);
    return HOOK_PICK;
}

bool hook_confirm_key(const tui_key_t *k, int *sel, int n) {
    bool left = tui_key_matches(k, "left");
    if ((!left && !tui_key_matches(k, "right")) || n < 1) return false;
    *sel = (*sel + (left ? 1 : n - 1)) % n;
    return true;
}
