/* overlays.c - selectors and panels opened from the main screen (ports of omp overlays):
 * the editor-slot selector host (SelectorController.showSelector), the thinking-level selector.
 * The Models hub (/model, alt+m) lives in modelhub.c. */
#include "ui/overlays.h"
#include "ui/modelbrowser.h"
#include "ui/overlays/select_sheet.h"
#include "ui/ui.h"

#include "config/settings.h"
#include "tui/markdown.h"

#include <math.h>


/* ---------- selector host: the selector replaces the composer (editor + its status rows) ---------- */

static tui_component_t *g_sel;
static bool g_editor_hidden, g_status_hidden;
/* a selector parked under a nested one (SelectorController.showSelector restores its previous children) */
static tui_component_t *g_under, *g_under_focus;
static tui_component_t *g_sel_focus; /* what took input when g_sel opened */

bool ui_selector_open(const ui_t *u) { return g_sel != NULL; }

/* focusActiveEditorArea: return input to the current editor-slot owner after a fullscreen overlay closes */
void ui_focus_editor_area(ui_t *u) {
    tui_set_focus(u->tui, g_sel ? (g_sel_focus ? g_sel_focus : g_sel) : &u->editor->base);
}

static size_t root_index(ui_t *u, tui_component_t *c) {
    tui_container_t *root = tui_root(u->tui);
    for (size_t i = 0; i < root->children.n; i++)
        if (root->children.v[i] == c) return i;
    return root->children.n;
}

void ui_close_selector(ui_t *u) {
    if (!g_sel) return;
    tui_component_t *c = g_sel;
    g_sel = NULL;
    g_sel_focus = NULL;
    tui_container_remove(tui_root(u->tui), c);
    tui_component_destroy(c);
    if (g_under) { /* a nested selector closes back to the one it covered */
        g_sel = g_under;
        g_under = NULL;
        g_sel->hidden = false;
        g_sel_focus = g_under_focus;
        tui_set_focus(u->tui, g_under_focus);
        g_under_focus = NULL;
        tui_request_render(u->tui);
        return;
    }
    u->editor->base.hidden = g_editor_hidden;
    if (u->status) u->status->hidden = g_status_hidden;
    tui_set_focus(u->tui, &u->editor->base);
    tui_request_render(u->tui);
}

void ui_close_nested_selector(ui_t *u) {
    if (g_under) ui_close_selector(u);
}

tui_component_t *ui_selector_top(const ui_t *u) { return g_sel; }

void ui_show_selector_over(ui_t *u, tui_component_t *comp, tui_component_t *focus) {
    if (!g_sel || g_under) {
        ui_show_selector(u, comp, focus);
        return;
    }
    g_under = g_sel;
    /* under a fullscreen page the keys sit with the page: the covered selector's own focus is what returns */
    g_under_focus = tui_overlay_visible(u->tui) ? (g_sel_focus ? g_sel_focus : g_sel) : tui_focus(u->tui);
    g_under->hidden = true;
    g_sel = comp;
    g_sel_focus = focus ? focus : comp;
    tui_container_insert(tui_root(u->tui), root_index(u, g_under) + 1, comp);
    tui_attach(u->tui, comp);
    tui_set_focus(u->tui, focus ? focus : comp);
    tui_request_render(u->tui);
}

void ui_show_selector(ui_t *u, tui_component_t *comp, tui_component_t *focus) {
    ui_close_nested_selector(u);
    ui_close_selector(u);
    g_sel = comp;
    g_sel_focus = focus ? focus : comp;
    g_editor_hidden = u->editor->base.hidden;
    g_status_hidden = u->status ? u->status->hidden : false;
    tui_container_insert(tui_root(u->tui), root_index(u, &u->editor->base) + 1, comp);
    u->editor->base.hidden = true;
    if (u->status) u->status->hidden = true;
    tui_attach(u->tui, comp);
    tui_set_focus(u->tui, focus ? focus : comp);
    tui_request_render(u->tui);
}

/* ---------- thinking selector (overlays/thinking-selector.ts) ---------- */

static const struct {
    const char *value, *label, *desc;
} THINKING_META[] = {
    {"off", "off", "No reasoning"},
    {"auto", "auto", "Auto-detect per prompt"},
    {"minimal", "min", "Very brief reasoning (~1k tokens)"},
    {"low", "low", "Light reasoning (~2k tokens)"},
    {"medium", "medium", "Moderate reasoning (~8k tokens)"},
    {"high", "high", "Deep reasoning (~16k tokens)"},
    {"xhigh", "xhigh", "Extended reasoning (~32k tokens)"},
    {"max", "max", "Maximum reasoning the model supports"},
    {"persistent", "persistent", "Sustained reasoning for long-running tasks"},
};

const char *ui_thinking_label(const char *level) {
    for (size_t k = 0; k < ARRAY_LEN(THINKING_META); k++)
        if (str_eq(THINKING_META[k].value, level)) return THINKING_META[k].label;
    return level;
}

static void thinking_pick(tui_select_list_t *l, const tui_select_item_t *it, void *ud) {
    ui_t *u = ud;
    char *level = xstrdup(it->value);
    ui_close_selector(u); /* frees `it` */
    app_set_thinking_level(u->app, level);
    free(level);
    tui_request_render(u->tui);
}

static void selector_cancel(tui_select_list_t *l, void *ud) { ui_close_selector((ui_t *)ud); }

static bool thinking_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    (void)n;
    return sheet_list_event(((tui_component_t *)ud)->user, ev);
}

/* pickers/thinking-selector.tsx: each level with a meter of its depth */
static tui_node_t *thinking_describe(tui_component_t *c) {
    if (!tui_native_rendering()) return NULL;
    const tui_select_list_t *l = c->user;
    const app_t *a = ((ui_t *)l->ud)->app;
    const tui_select_item_t *sel = tui_select_list_selected(l);
    json_t *items = json_arr(), *current = json_arr(), *columns = json_arr();
    for (size_t i = 0; i < l->items.n; i++) {
        const tui_select_item_t *it = &l->items.v[i];
        json_t *item = sheet_item(items, it->value, it->label, it->description), *facts;
        ai_effort_t e;
        if (str_eq(it->value, "auto") || effort_parse(it->value, &e) != 0 || e == EFFORT_PERSISTENT) continue;
        facts = json_obj();
        json_set_num(facts, "depth", (double)(e - EFFORT_OFF) / (EFFORT_MAX - EFFORT_OFF));
        json_set(item, "facts", facts);
    }
    json_push_str(current, a->auto_thinking ? "auto" : effort_name(a->thinking));
    sheet_column(columns, "depth", NULL, "bar", 0);
    tui_node_t *picker, *col = sheet_select(c, thinking_event, "Thinking level", "levels", NULL, &picker);
    tui_node_set_str(picker, "icon", "brain");
    tui_node_set(picker, "items", items);
    if (sel) tui_node_set_str(picker, "selected", sel->value);
    tui_node_set(picker, "current", current);
    tui_node_set(picker, "columns", columns);
    return col;
}

void ui_overlay_thinking(ui_t *u) {
    app_t *a = u->app;
    if (!a->model || !a->model->reasoning) {
        char *m = a->model ? xasprintf("%s/%s has no adjustable thinking level.", a->model->provider, a->model->id)
                           : xstrdup("The current model has no adjustable thinking level.");
        add_notice(u, "info", m);
        free(m);
        return;
    }
    ui_panel_t *p = ui_panel_new("Thinking Level");
    /* getAvailableEffortSelectors: off (where the model can stop thinking), auto, then the supported efforts */
    strvec_t levels = {0};
    if (model_can_turn_thinking_off(a->model)) strvec_push(&levels, "off");
    strvec_push(&levels, "auto");
    for (int i = EFFORT_MINIMAL; i <= EFFORT_PERSISTENT; i++)
        if (model_supports_effort(a->model, (ai_effort_t)i)) strvec_push(&levels, effort_name((ai_effort_t)i));
    tui_select_list_t *l = tui_select_list_new((int)levels.n);
    for (size_t i = 0; i < levels.n; i++)
        for (size_t k = 0; k < ARRAY_LEN(THINKING_META); k++)
            if (!strcmp(THINKING_META[k].value, levels.v[i]))
                tui_select_list_add(l, levels.v[i], THINKING_META[k].label, THINKING_META[k].desc);
    strvec_free(&levels);
    tui_select_list_select_value(l, a->auto_thinking ? "auto" : effort_name(a->thinking));
    l->on_select = thinking_pick;
    l->on_cancel = selector_cancel;
    l->ud = u;
    tui_container_add(&p->c, &l->base);
    p->c.base.user = l;
    p->c.base.describe = thinking_describe;
    ui_show_selector(u, &p->c.base, &l->base);
}
