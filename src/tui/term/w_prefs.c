/* w_prefs.c - `prefs` input: what a Tern terminal's settings window does with keys and the pointer, as the events it sends (port of
 * omp packages/tui/src/term/widgets/prefs.ts). The program owns every value; the widget only reports intent.
 *
 * ↑/↓ (PgUp/PgDn by section) move the row focus: `select` row. ⏎/␣ change the focused row: a switch flips and a plain choice
 * cycles (`change`), menus, text and multi rows open (`activate`), action rows run (`action` with the row as `value`). ←/→ switch
 * pages (`action page`). ⎋ closes the window (`action close`) or the open editor (the same with the row). In an open menu ↑/↓
 * highlight (`select` `row=option`), ⏎ picks (`change`); in a multi-select ␣/⏎ toggle, ←/→ and 1-9 reorder ordered lists. The
 * pointer clicks pages, rows, options and sidebar sections, the wheel moves the focus. Text drafts, search typing and section focus
 * are the program's: it sees keys first. A node with a `role` has input of its own. */
#include "tui/term/prefs.h"

static void emit_change(tui_node_t *n, const json_t *row, json_t *value) {
    pt_emit(n, (tui_event_t){.type = TUI_EV_CHANGE, .item = json_get_str(row, "id"), .json = value});
    json_free(value);
}

static void emit_action(tui_node_t *n, const char *act, const char *value) {
    pt_emit(n, (tui_event_t){.type = TUI_EV_ACTION, .act = act, .value = value});
}

static void emit_select(tui_node_t *n, const char *item) { pt_emit(n, (tui_event_t){.type = TUI_EV_SELECT, .item = item}); }

/* ---------- rows ---------- */

/* moves the row focus by `delta` rows */
static void move_row(tui_node_t *n, int delta, bool wrap) {
    prefs_items_t items = {0};
    prefs_items(n, NULL, &items);
    const char *selected = prefs_selected(n, &items), *target = NULL;
    int count = 0, at = -1;
    for (size_t i = 0; i < items.n; i++) { /* the rows alone */
        if (!items.v[i].row) continue;
        if (at < 0 && str_eq(items.v[i].id, selected)) at = count;
        items.v[count++] = items.v[i];
    }
    if (count) {
        int next = wrap ? (at + delta + count) % count : MAX(0, MIN(count - 1, at + delta));
        if (next != at) target = items.v[next].id;
    }
    vec_free(&items);
    if (target) emit_select(n, target);
}

/* the first row of the next or previous section; a page of rows when there is one section */
static void jump_section(tui_node_t *n, int delta, int page_rows) {
    prefs_items_t items = {0};
    prefs_runs_t runs = {0};
    prefs_items(n, NULL, &items);
    if (!prefs_searching(n)) prefs_runs(&items, &runs);
    int count = (int)items.n, selected = MAX(0, prefs_index_of(&items, prefs_selected(n, &items))), target;
    if (runs.n < 2) target = MAX(0, MIN(selected + delta * page_rows, count - 1));
    else target = runs.v[(prefs_run_at(&runs, selected) + delta + (int)runs.n) % (int)runs.n].first;
    const char *id = count ? items.v[target].id : NULL; /* a heading has none */
    vec_free(&items);
    vec_free(&runs);
    if (id) emit_select(n, id);
}

/* ⏎/␣ on a row, and a click on the focused one */
static void activate_row(tui_node_t *n, const json_t *row) {
    const json_t *control = json_get(row, "control");
    const char *k = json_get_str(control, "k");
    if (str_eq(k, "switch")) {
        emit_change(n, row, json_bool(!json_get_bool(control, "on", false)));
    } else if (str_eq(k, "choice") && !json_get(control, "style")) { /* a plain choice cycles in place */
        prefs_options_t options = {0};
        prefs_options(control, &options);
        size_t next = 0;
        for (size_t i = options.n; i-- > 0;)
            if (str_eq(options.v[i].value, json_get_str(control, "value"))) next = (i + 1) % options.n;
        const char *value = options.n ? options.v[next].value : NULL;
        vec_free(&options);
        if (value) emit_change(n, row, json_str(value));
    } else if (str_eq(k, "action")) {
        emit_action(n, json_get_str(control, "act"), json_get_str(row, "id"));
    } else {
        pt_emit(n, (tui_event_t){.type = TUI_EV_ACTIVATE, .item = json_get_str(row, "id")});
    }
}

static void step_page(tui_node_t *n, int delta) {
    const json_t *pages = pt_prop(n, "pages"), *page;
    int count = json_is_arr(pages) ? (int)json_len(pages) : 0, at = 0;
    json_arr_foreach(pages, i, page)
        if (str_eq(json_get_str(page, "id"), pt_str(n, "page"))) {
            at = (int)i;
            break;
        }
    for (int i = 0; i < count; i++) {
        at = (at + delta + count) % count;
        if (json_truthy(json_get(json_at(pages, (size_t)at), "disabled"))) continue;
        emit_action(n, "page", json_get_str(json_at(pages, (size_t)at), "id"));
        return;
    }
}

/* ---------- the open editor ---------- */

/* `values` without `without` */
static json_t *values_but(const json_t *control, const char *without) {
    const json_t *value;
    json_t *out = json_arr();
    json_arr_foreach(json_get(control, "values"), i, value)
        if (!str_eq(json_sv(value), without)) json_push(out, json_clone(value));
    return out;
}

/* the index of `value` in a multi's list, -1 */
static int value_index(const json_t *control, const char *value) {
    const json_t *item;
    json_arr_foreach(json_get(control, "values"), i, item)
        if (str_eq(json_sv(item), value)) return (int)i;
    return -1;
}

static void place(tui_node_t *n, const json_t *row, const char *value, size_t at) {
    json_t *rest = values_but(json_get(row, "control"), value), *out = json_arr(), *item;
    at = MIN(at, json_len(rest));
    for (size_t i = 0; i <= json_len(rest); i++) {
        if (i == at) json_push(out, json_str(value));
        if ((item = json_at(rest, i))) json_push(out, json_clone(item));
    }
    json_free(rest);
    emit_change(n, row, out);
}

static void toggle(tui_node_t *n, const json_t *row, const char *value) {
    const json_t *control = json_get(row, "control");
    json_t *out = values_but(control, value);
    if (value_index(control, value) < 0) json_push(out, json_str(value));
    emit_change(n, row, out);
}

static void highlight(tui_node_t *n, const json_t *row, const char *value) {
    if (str_eq(value, json_get_str(pt_prop(n, "editing"), "option"))) return;
    char *item = xasprintf("%s=%s", json_get_str(row, "id"), value);
    emit_select(n, item);
    free(item);
}

/* the value a pick sends: a number's step as a number */
static void pick(tui_node_t *n, const json_t *row, const char *value) {
    bool number = str_eq(json_get_str(json_get(row, "control"), "k"), "number");
    emit_change(n, row, number ? json_num(strtod(value, NULL)) : json_str(value));
}

static int option_index(const prefs_options_t *options, const char *value) {
    for (size_t i = 0; i < options->n; i++)
        if (str_eq(options->v[i].value, value)) return (int)i;
    return -1;
}

static bool editing_key(tui_node_t *n, const json_t *row, const tui_key_t *k) {
    const json_t *control = json_get(row, "control");
    bool multi = str_eq(json_get_str(control, "k"), "multi"), confirm = tui_kb(k, "tui.select.confirm"), space = tui_key_matches(k, "space");
    if (tui_kb(k, "tui.select.cancel")) {
        emit_action(n, "close", json_get_str(row, "id"));
        return true;
    }
    if (str_eq(json_get_str(control, "k"), "text")) return false;
    prefs_options_t options = {0};
    prefs_options(control, &options);
    if (!options.n) return confirm;
    int count = (int)options.n, at = MAX(0, option_index(&options, json_get_str(pt_prop(n, "editing"), "option"))), page = multi ? 12 : 10, target = -1;
    if (tui_kb(k, "tui.select.up")) target = (at - 1 + count) % count;
    else if (tui_kb(k, "tui.select.down")) target = (at + 1) % count;
    else if (tui_kb(k, "tui.select.pageUp")) target = MAX(0, at - page);
    else if (tui_kb(k, "tui.select.pageDown")) target = MIN(count - 1, at + page);
    else if (tui_key_matches(k, "home")) target = 0;
    else if (tui_key_matches(k, "end")) target = count - 1;
    const char *current = options.v[target >= 0 ? target : at].value, *typed = tui_key_text(k);
    vec_free(&options);
    if (target >= 0) {
        highlight(n, row, current);
    } else if (!multi) {
        if (confirm) pick(n, row, current);
    } else if (space || confirm) {
        toggle(n, row, current);
    } else if (json_truthy(json_get(control, "ordered"))) {
        int from = value_index(control, current), step = tui_key_matches(k, "left") ? -1 : tui_key_matches(k, "right") ? 1 : 0, to = from + step;
        if (step) {
            if (from >= 0 && to >= 0 && to < (int)json_len(json_get(control, "values"))) place(n, row, current, (size_t)to);
        } else if (typed && *typed >= '1' && *typed <= '9' && !typed[1]) {
            place(n, row, current, (size_t)(*typed - '1'));
        }
    }
    return true;
}

/* ---------- widget ---------- */

static bool prefs_key(tui_node_t *n, const tui_key_t *k, tui_surface_t *s, int page_rows) {
    if (pt_str(n, "role")) return false;
    if (json_is_obj(pt_prop(n, "editing"))) {
        const json_t *row = prefs_editing_row(n);
        return row && editing_key(n, row, k);
    }
    if (tui_kb(k, "tui.select.up")) move_row(n, -1, true);
    else if (tui_kb(k, "tui.select.down")) move_row(n, 1, true);
    else if (tui_kb(k, "tui.select.pageUp")) jump_section(n, -1, page_rows);
    else if (tui_kb(k, "tui.select.pageDown")) jump_section(n, 1, page_rows);
    else if (tui_kb(k, "tui.select.cancel")) emit_action(n, "close", NULL);
    else if (tui_kb(k, "tui.select.confirm") || tui_key_matches(k, "space")) {
        prefs_items_t items = {0};
        prefs_items(n, NULL, &items);
        const json_t *row = prefs_row(n, prefs_selected(n, &items));
        vec_free(&items);
        if (row) activate_row(n, row);
    } else if (tui_key_matches(k, "left")) step_page(n, -1);
    else if (tui_key_matches(k, "right")) step_page(n, 1);
    else return false;
    return true;
}

/* only the option rows take the pointer while an editor is open */
static void editor_mouse(tui_node_t *n, const json_t *row, pt_mouse_t m, const char *id) {
    const json_t *control = json_get(row, "control"), *editing = pt_prop(n, "editing");
    pt_state_t *st = pt_state(n);
    bool multi = str_eq(json_get_str(control, "k"), "multi"), ordered = json_truthy(json_get(control, "ordered"));
    prefs_options_t options = {0};
    prefs_options(control, &options);
    int index = option_index(&options, id), count = (int)options.n;
    if (m.kind == PT_WHEEL_UP || m.kind == PT_WHEEL_DOWN) {
        int at = MAX(0, option_index(&options, json_get_str(editing, "option"))), step = m.kind == PT_WHEEL_UP ? count - 1 : 1;
        const char *next = count ? options.v[(at + step) % count].value : NULL;
        vec_free(&options);
        if (next) highlight(n, row, next);
        return;
    }
    vec_free(&options);
    if (m.kind == PT_MOVE || m.kind == PT_DRAG) {
        pt_state_set_int(n, &st->option_hover, index);
        if (multi && ordered && st->drag_from && index >= 0 && !str_eq(id, st->drag_from) && value_index(control, id) >= 0)
            pt_state_set(n, &st->drag_to, id);
        return;
    }
    if (!multi) {
        if (m.kind == PT_PRESS && m.button == 0 && index >= 0) pick(n, row, id);
        return;
    }
    /* a press highlights; the release toggles, or (ordered) drops the pressed member before the one under it */
    if (m.kind == PT_PRESS) {
        if (m.button != 0 || index < 0) return;
        pt_state_set(n, &st->drag_from, id);
        pt_state_set(n, &st->drag_to, id);
        highlight(n, row, id);
        return;
    }
    char *from = st->drag_from, *to = st->drag_to;
    st->drag_from = st->drag_to = NULL;
    if (from && ordered && !str_eq(from, to)) {
        json_t *rest = values_but(control, from), *item;
        size_t at = json_len(rest);
        json_arr_foreach(rest, i, item)
            if (str_eq(json_sv(item), to)) at = i;
        if (at < json_len(rest)) place(n, row, from, at);
        json_free(rest);
    } else if (from) {
        toggle(n, row, from);
    }
    free(from);
    free(to);
}

static bool prefs_mouse(tui_node_t *n, const tui_key_t *k, int row, int col, const tui_hit_t *hit, tui_surface_t *s) {
    if (pt_str(n, "role")) return false;
    pt_mouse_t m = pt_mouse(k);
    const char *item = hit->item ? hit->item : "", *colon = strchr(item, ':'), *id = colon ? colon + 1 : "";
    pt_state_t *st = pt_state(n);
#define ON(kind_) (colon ? (size_t)(colon - item) == strlen(kind_) && !strncmp(item, kind_, strlen(kind_)) : !strcmp(item, kind_))
    if (json_is_obj(pt_prop(n, "editing"))) {
        const json_t *open = prefs_editing_row(n);
        if (open && ON("opt") && !str_eq(json_get_str(json_get(open, "control"), "k"), "text")) editor_mouse(n, open, m, id);
        return true;
    }
    const char *page = pt_str(n, "page");
    if (m.kind == PT_WHEEL_UP || m.kind == PT_WHEEL_DOWN) {
        if (ON("row") || ON("content")) move_row(n, m.kind == PT_WHEEL_UP ? -1 : 1, false);
    } else if (m.kind == PT_MOVE || m.kind == PT_DRAG) {
        pt_state_set(n, &st->tab_hover, ON("tab") && !str_eq(id, page) ? id : NULL);
        pt_state_set(n, &st->hover, ON("row") ? id : NULL);
    } else if (m.kind != PT_PRESS || m.button != 0) {
    } else if (ON("tab")) {
        if (prefs_searching(n)) { /* a page click jumps to that page's first result, the search stays open */
            char *path = tui_node_keypath(n), *key = xasprintf("%s%stabs", path, *path ? "/" : "");
            pt_emit(n, (tui_event_t){.type = TUI_EV_SELECT, .key = key, .item = id});
            free(path);
            free(key);
        } else if (!str_eq(id, page)) {
            emit_action(n, "page", id);
        }
    } else if (ON("row") || ON("jump")) {
        prefs_items_t items = {0};
        prefs_items(n, NULL, &items);
        bool was = str_eq(prefs_selected(n, &items), id);
        vec_free(&items);
        const json_t *target = prefs_row(n, id);
        if (!was) emit_select(n, id);
        else if (ON("row") && target) activate_row(n, target);
    }
#undef ON
    return true;
}

void pt_prefs_widget_init(void) { tui_widget_define("prefs", &(tui_widget_t){.key = prefs_key, .mouse = prefs_mouse}); }
