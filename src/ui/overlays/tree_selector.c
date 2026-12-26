/* tree_selector.c - the session tree in a Tern terminal (the native half of omp ui/overlays/pickers/tree-selector.tsx): a `tree`
 * picker of the entries with the filters as tabs, whose preview is the graph of the branches over the selected entry, or over the
 * field for its label. State and acts are tree.c's. */
#include "ui/tree.h"

#include "ui/copysel.h"
#include "ui/overlays/select_sheet.h"

#include <ctype.h>

static const char *const TAB_LABELS[F__N] = {"Branches", "Default", "No tools", "User only", "Labeled", "All"};

/* rowText: plain, on one line, tabs as blanks */
static char *plain(const char *s) {
    char *row = tree_row_text(s), *out = tui_replace_tabs(row);
    free(row);
    return out;
}

/* ---------- the rows ---------- */

/* the kind of dot an entry has, and the tool whose icon it is */
static const char *node_kind(const json_t *e, const char **tool) {
    const json_t *m = str_eq(json_get_str(e, "type"), "message") ? json_get(e, "message") : NULL;
    const char *role = json_get_str(m, "role");
    *tool = NULL;
    if (ui_tx_is_user_request(e)) return "user";
    if (str_eq(role, "assistant")) return "assistant";
    if (str_eq(role, "toolResult")) *tool = json_get_str(m, "toolName");
    else if (str_eq(role, "bashExecution")) *tool = "bash";
    else if (str_eq(role, "pythonExecution")) *tool = "eval";
    return *tool ? "tool" : "marker";
}

static json_t *add_row(json_t *items, const tnode_t *nd, json_t *label, int depth, const char *kind, bool open) {
    json_t *it = json_obj();
    json_set_str(it, "id", nd->id);
    json_set(it, "label", label);
    json_set_int(it, "depth", depth);
    json_set_str(it, "node", kind);
    if (open) json_set_bool(it, "open", true);
    if (nd->label) {
        json_t *badges = json_arr(), *b = json_obj();
        char *text = plain(nd->label);
        json_set(b, "text", msg_str(text));
        json_set_str(b, "tone", "warning");
        json_push(badges, b);
        json_set(it, "badges", badges);
        free(text);
    }
    if (nd->active) json_set_str(it, "dot", "accent");
    json_push(items, it);
    return it;
}

static json_t *branch_items(const tree_sel_t *t) {
    json_t *items = json_arr();
    for (size_t b = 0; b < t->branches.n; b++) {
        const ct_row_t *r = &t->branches.v[b];
        char *name = plain(r->label), *more = r->detail ? xasprintf(" \xc2\xb7 %s", r->detail) : NULL, *detail = more ? plain(more) : NULL;
        json_t *label = msg_span(NULL, name, r->split ? "muted" : "strong");
        if (detail) msg_span(label, detail, "dim");
        add_row(items, &t->nodes.v[t->branch_node[b]], label, r->shape.depth, r->split ? "marker" : "user", r->shape.parent);
        free(name), free(more), free(detail);
    }
    return items;
}

static json_t *entry_items(tree_sel_t *t) {
    json_t *items = json_arr();
    int *depth = xmalloc((t->nodes.n ? t->nodes.n : 1) * sizeof *depth);
    memcpy(depth, t->full_depth, t->nodes.n * sizeof *depth);
    for (size_t i = 0; i < t->vis.n; i++) depth[t->rows.v[t->vis.v[i]].node] = t->rows.v[t->vis.v[i]].depth;
    for (size_t i = 0; i < t->total; i++) {
        const tnode_t *nd = &t->nodes.v[t->full[i]];
        parts_t parts = {0};
        json_t *label = json_arr();
        const char *tool, *kind = node_kind(nd->e, &tool);
        tree_entry_parts(t, nd, &parts);
        for (size_t k = 0; k < parts.n; k++) {
            char *text = plain(parts.v[k].t), style[48];
            const char *slot = parts.v[k].s < 0 ? "" : tui_theme_slot_name((tui_tc_t)parts.v[k].s);
            snprintf(style, sizeof style, "%s%s%s", slot, *slot && parts.v[k].strong ? " " : "", parts.v[k].strong ? "strong" : "");
            msg_span(label, text, *style ? style : NULL);
            free(text);
        }
        tree_parts_free(&parts);
        json_t *it = add_row(items, nd, label, depth[t->full[i]], kind, t->fork[t->full[i]]);
        if (tool) json_set(it, "role", json_str_own(xasprintf("omp.tool.%s", tool)));
    }
    free(depth);
    return items;
}

/* ---------- the preview ---------- */

static void label_field(tui_node_t *n, const tree_sel_t *t) {
    msg_text(n, NULL, "omp.picker.title", "Label");
    msg_spans(n, NULL, NULL, msg_span(NULL, "Empty to remove", "muted"));
    tui_node_t *in = ov_input(n, NULL, &t->label_in, NULL, false);
    tui_node_set_str(in, "prompt", "> ");
    tui_node_set_bool(in, "sendable", false);
}

static void preview(tui_node_t *n, tree_sel_t *t) {
    if (t->sel == TREE_NONE) return;
    const tnode_t *nd = &t->nodes.v[t->sel];
    const char *type = json_get_str(nd->e, "type");
    parts_t parts = {0};
    sb_t all = SB_INIT;
    tree_entry_parts(t, nd, &parts);
    for (size_t i = 0; i < parts.n; i++) {
        char *text = plain(parts.v[i].t);
        sb_append(&all, text);
        free(text);
    }
    tree_parts_free(&parts);
    bool said = str_eq(type, "message") || str_eq(type, "custom_message");
    char *content = NULL, *what = NULL;
    json_t *entries = NULL;
    if (said) { /* what /copy would take of it */
        size_t first = 0;
        copy_blocks_t blocks = {0};
        entries = json_arr();
        json_push(entries, json_ref((json_t *)nd->e));
        copy_blocks(entries, &first, 1, &blocks);
        copy_turn(entries, &first, 1, &blocks, &content, &what);
        copy_blocks_free(&blocks);
        what[0] = (char)toupper((unsigned char)what[0]);
        if (str_eq(json_get_str(nd->e, "customType"), "handoff")) {
            free(what);
            what = msg_compaction_name("handoff");
        }
    }
    msg_text(n, NULL, "omp.picker.title", said ? what : sb_cstr(&all));
    if (nd->label) {
        char *text = plain(nd->label);
        msg_spans(n, NULL, NULL, msg_span(NULL, text, "warning"));
        free(text);
    }
    if (said) copy_turn_preview(n, nd->e, *content ? content : sb_cstr(&all));
    json_free(entries);
    free(content), free(what);
    sb_free(&all);
}

/* ---------- events ---------- */

static bool shown(tree_sel_t *t, size_t node) {
    tree_ensure(t);
    return node != TREE_NONE && t->vis_of[node] >= 0;
}

static bool tree_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    tree_sel_t *t = ud;
    const char *a = ev->type == TUI_EV_ACTION && ev->act ? ev->act : "";
    bool activate;
    const char *branch = conversation_graph_event(&t->graph, ev, &activate);
    tui_component_request_render(&t->base);
    if (t->labeling) {
        if (!strcmp(a, "label-save")) tree_save_label(t);
        else if (!strcmp(a, "close")) t->labeling = false;
        else return ov_input_event(&t->label_in, ev, false);
        return true;
    }
    if (branch) { /* the row's own entry, even where the filter hides it */
        size_t node = tree_node(t, branch);
        if (node == TREE_NONE) return true;
        t->anchor = node;
        tree_select(t, node);
        t->anchor = node;
        if (activate) tree_go(t, node);
    } else if (ev->type == TUI_EV_SELECT || ev->type == TUI_EV_ACTIVATE) {
        size_t node = tree_node(t, ev->item);
        if (!shown(t, node)) return true;
        tree_select(t, node);
        if (ev->type == TUI_EV_ACTIVATE) tree_confirm(t, false);
    } else if (!strcmp(a, "tab")) {
        for (int i = 0; i < F__N; i++)
            if (str_eq(ev->value, TREE_FILTERS[i]) && i != t->filter) {
                tree_set_filter(t, i);
                break;
            }
    } else if (!strcmp(a, "switch")) tree_confirm(t, false);
    else if (!strcmp(a, "summarize")) tree_confirm(t, true);
    else if (!strcmp(a, "label")) {
        if (!*ui_input_value(&t->search)) tree_edit_label(t);
    } else if (!strcmp(a, "filter")) tree_set_filter(t, (t->filter + 1) % F__N);
    else if (!strcmp(a, "close")) tree_escape(t);
    else if (!strcmp(a, "clear")) {
        ui_input_set(&t->search, "");
        tree_search_changed(t);
    } else return false;
    return true;
}

/* ---------- the picker ---------- */

static json_t *actions(const tree_sel_t *t) {
    json_t *bar = json_arr();
    json_push(bar, t->labeling ? ov_action("label-save", "Save label", dock_key("tui.select.confirm", "enter"))
                               : ov_action("switch", "Switch", dock_key("tui.select.confirm", "enter")));
    json_set_bool(json_at(bar, 0), "primary", true);
    if (!t->labeling) {
        json_push(bar, ov_action("summarize", "Summarize & switch", "shift+enter"));
        json_push(bar, ov_action("label", "Label", "shift+l"));
        json_push(bar, ov_action("filter", "Filter", "ctrl+o"));
    }
    json_push(bar, ov_close_action(t->labeling ? "Cancel" : NULL));
    return bar;
}

static json_t *empty(const tree_sel_t *t) {
    const char *query = ui_input_value(&t->search), *label = tree_filter_label(t);
    if (!t->total) return msg_span(NULL, "No entries found", "muted");
    char *text = *query ? xasprintf("No entries match search \"%s\". Press ", query)
                        : xasprintf("%zu entries hidden by the current filter %s. Press ", t->total, *label ? label + 1 : "[default]");
    json_t *spans = msg_span(NULL, text, "muted");
    free(text);
    if (*query) return msg_span(msg_span(spans, "backspace", "key"), " to clear the search", "muted");
    spans = msg_span(msg_span(spans, "alt+a", "key"), " to show all, ", "muted");
    return msg_span(msg_span(spans, "alt+d", "key"), " for default", "muted");
}

tui_node_t *tree_describe(tui_component_t *c) {
    tree_sel_t *t = (tree_sel_t *)c;
    if (!tui_native_rendering()) return NULL;
    tree_ensure(t);
    tui_node_t *n, *col = sheet_select(c, tree_event, "Session tree", "entries", actions(t), &n);
    tui_node_set_str(n, "size", "lg");
    tui_node_set_str(n, "layout", "tree");
    tui_node_set_str(n, "preview", "side");
    tui_node_set_str(n, "icon", "git-branch");
    if (t->name) tui_node_set(n, "subtitle", msg_str(t->name));
    ov_input_props(n, "query", &t->search);
    tui_node_set_str(n, "placeholder", "Search entries\xe2\x80\xa6");
    json_t *tabs = json_arr(), *order = json_arr(), *current = json_arr();
    for (int i = 0; i < F__N; i++) {
        json_t *tab = json_obj();
        json_set_str(tab, "id", TREE_FILTERS[i]);
        json_set_str(tab, "label", TAB_LABELS[i]);
        json_push(tabs, tab);
    }
    tui_node_set(n, "tabs", tabs);
    tui_node_set_str(n, "tab", TREE_FILTERS[t->filter]);
    if (!t->items) t->items = t->filter == F_BRANCHES ? branch_items(t) : entry_items(t);
    tui_node_set(n, "items", json_ref(t->items));
    for (size_t i = 0; i < t->vis.n; i++) json_push_str(order, t->nodes.v[tree_row_node(t, i)].id);
    tui_node_set(n, "order", order);
    if (t->sel != TREE_NONE) tui_node_set_str(n, "selected", t->nodes.v[t->sel].id);
    if (t->leaf != TREE_NONE) json_push_str(current, t->nodes.v[t->leaf].id);
    tui_node_set(n, "current", current);
    tui_node_set_int(n, "total", (int64_t)t->total);
    tui_node_set(n, "empty", empty(t));
    tui_node_set_str(n, "focus", t->labeling ? "preview" : "list");
    if (t->branches.n && session_graph_shown()) {
        size_t row = tree_graph_row(t, t->sel);
        conversation_graph(n, &t->graph, row == TREE_NONE ? NULL : t->nodes.v[row].id);
    }
    if (t->labeling) label_field(n, t);
    else preview(n, t);
    return col;
}

/* the picker keeps the keys, also those of the label's field */
tui_node_t *tree_focus(tui_component_t *c) { return tui_node_at(c->node, 0); }
