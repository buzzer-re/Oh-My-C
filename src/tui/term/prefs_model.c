/* prefs_model.c - see prefs.h (port of omp packages/tui/src/term/painters/prefs-model.ts) */
#include "tui/term/prefs.h"

bool prefs_searching(const tui_node_t *n) {
    const char *query = pt_str(n, "query");
    return query && *query;
}

const char *prefs_page_icon(const char *icon) {
    if (!icon || !*icon) return "";
    char key[64];
    snprintf(key, sizeof key, "tab.%s", icon);
    const char *glyph = tui_sym(key);
    return *glyph ? glyph : tui_sym_icon(strcmp(icon, "plugins") ? icon : "package");
}

/* the results in display order, each run of one page under its name */
static void result_items(const tui_node_t *n, tui_paint_t *cx, prefs_items_t *out) {
    const json_t *section, *row, *id, *order = pt_term(n, "order"), *page;
    prefs_items_t rows = {0};
    json_arr_foreach(pt_prop(n, "sections"), i, section)
        json_arr_foreach(json_get(section, "rows"), k, row)
            vec_push(&rows, ((prefs_item_t){json_get_str(row, "id"), json_get_str(row, "label"), json_get_str(section, "page"), row}));
    if (json_is_arr(order)) {
        prefs_items_t sorted = {0};
        json_arr_foreach(order, i, id) {
            int at = prefs_index_of(&rows, json_sv(id));
            if (at >= 0) vec_push(&sorted, rows.v[at]);
        }
        vec_free(&rows);
        rows = sorted;
    }
    for (size_t i = 0; i < rows.n; i++) {
        const char *of = rows.v[i].page;
        if (i == 0 || !str_eq(of, rows.v[i - 1].page)) {
            const char *icon = NULL, *label = of ? of : "";
            json_arr_foreach(pt_prop(n, "pages"), p, page) {
                if (!str_eq(json_get_str(page, "id"), of)) continue;
                icon = json_get_str(page, "icon");
                label = json_get_str(page, "label");
                break;
            }
            vec_push(out, ((prefs_item_t){.label = cx ? pt_fmt(cx, "%s %s", prefs_page_icon(icon), label ? label : "") : ""}));
        }
        vec_push(out, rows.v[i]);
    }
    vec_free(&rows);
}

void prefs_items(const tui_node_t *n, tui_paint_t *cx, prefs_items_t *out) {
    if (prefs_searching(n)) {
        result_items(n, cx, out);
        return;
    }
    const json_t *section, *row, *bare;
    json_arr_foreach(pt_prop(n, "sections"), i, section) {
        const json_t *rows = json_get(section, "rows");
        const char *title = json_get_str(section, "title");
        bool heading = json_len(rows) > 0;
        json_arr_foreach(pt_term(n, "headless"), k, bare) heading &= !str_eq(json_sv(bare), json_get_str(section, "id"));
        if (heading) vec_push(out, ((prefs_item_t){.label = title ? title : ""}));
        json_arr_foreach(rows, k, row) vec_push(out, ((prefs_item_t){json_get_str(row, "id"), json_get_str(row, "label"), NULL, row}));
    }
}

void prefs_runs(const prefs_items_t *items, prefs_runs_t *out) {
    prefs_run_t run = {"", -1, -1};
    for (size_t i = 0; i <= items->n; i++) {
        bool heading = i < items->n && !items->v[i].row;
        if ((heading || i == items->n) && run.first >= 0) vec_push(out, run);
        if (heading) run = (prefs_run_t){items->v[i].label, -1, -1};
        else if (run.first < 0) run.first = (int)i;
        if (!heading) run.last = (int)i;
    }
}

int prefs_run_at(const prefs_runs_t *runs, int index) {
    for (size_t i = runs->n; i-- > 0;)
        if (runs->v[i].first <= index) return (int)i;
    return 0;
}

int prefs_index_of(const prefs_items_t *items, const char *id) {
    for (size_t i = 0; id && i < items->n; i++)
        if (items->v[i].row && str_eq(items->v[i].id, id)) return (int)i;
    return -1;
}

const char *prefs_selected(const tui_node_t *n, const prefs_items_t *items) {
    const char *focus = pt_str(n, "focus");
    if (!json_truthy(pt_term(n, "sectionFocus")) && prefs_index_of(items, focus) >= 0) return focus;
    if (pt_term(n, "selected")) return json_sv(pt_term(n, "selected"));
    const json_t *section;
    json_arr_foreach(pt_prop(n, "sections"), i, section) /* the focus is on a section: its first row */
        if (focus && str_eq(json_get_str(section, "id"), focus) && json_len(json_get(section, "rows")))
            return json_get_str(json_at(json_get(section, "rows"), 0), "id");
    for (size_t i = 0; i < items->n; i++)
        if (items->v[i].row) return items->v[i].id;
    return NULL;
}

const json_t *prefs_row(const tui_node_t *n, const char *id) {
    const json_t *section, *row;
    json_arr_foreach(pt_prop(n, "sections"), i, section)
        json_arr_foreach(json_get(section, "rows"), k, row)
            if (id && str_eq(json_get_str(row, "id"), id)) return row;
    return NULL;
}

const json_t *prefs_editing_row(const tui_node_t *n) { return prefs_row(n, json_get_str(pt_prop(n, "editing"), "row")); }

static int by_number(const void *a, const void *b) {
    double x = strtod(((const prefs_option_t *)a)->value, NULL), y = strtod(((const prefs_option_t *)b)->value, NULL);
    return (x > y) - (x < y);
}

void prefs_options(const json_t *control, prefs_options_t *out) {
    const json_t *option, *label;
    const char *value;
    if (!str_eq(json_get_str(control, "k"), "number")) {
        json_arr_foreach(json_get(control, "options"), i, option)
            vec_push(out, ((prefs_option_t){json_get_str(option, "value"), json_get_str(option, "label"), json_get_str(option, "detail")}));
        return;
    }
    json_obj_foreach(json_get(control, "labels"), i, value, label) vec_push(out, ((prefs_option_t){value, json_sv(label), NULL}));
    if (out->n) xqsort(out->v, out->n, sizeof *out->v, by_number);
}
