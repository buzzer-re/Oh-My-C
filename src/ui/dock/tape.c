/* tape.c - the Tape (port of omp ui/dock/tape.tsx), native only: the fleet over time in a sheet over the session, a lane per agent and per
 * background job with what it did and when. Tern draws the axis, the cursor and the inspector; the tray's feed records the spans
 * (modes/tray.c) and moves the live edge. omc traces no shell steps, so no command is highlighted inside a call. */
#include "modes/tray.h"
#include "ui/dock/dock.h"
#include "ui/overlays/common.h"

typedef struct {
    tui_component_t base;
    ui_t *u;
} tape_t;

static tape_t *g_tape;

static const char *str(const json_t *o, const char *key) { return json_get_str(o, key) ? json_get_str(o, key) : ""; }

static void lane(tui_node_t *tape, const json_t *l) {
    char *id = xasprintf("%s:%s", str(l, "kind"), str(l, "ref")), key[40];
    dock_stable_key(id, key);
    free(id);
    tui_node_t *n = msg_node(tape, "col", key, "omp.tape.lane");
    static const char *const PROPS[] = {"ref", "name", "kind", "status", "meta"};
    for (size_t i = 0; i < ARRAY_LEN(PROPS); i++)
        if (*str(l, PROPS[i]) || strcmp(PROPS[i], "meta") != 0) tui_node_set_str(n, PROPS[i], str(l, PROPS[i]));
    const json_t *s, *v;
    json_arr_foreach(json_get_arr(l, "spans"), i, s) {
        snprintf(key, sizeof key, "%lld:%zu", (long long)json_get_int(s, "t0", 0), i);
        tui_node_t *span = msg_node(n, "row", key, "omp.tape.span");
        const char *prop;
        json_obj_foreach(s, k, prop, v) tui_node_set(span, prop, json_clone(v));
    }
}

static tui_node_t *tape_describe(tui_component_t *c) {
    ui_t *u = ((tape_t *)c)->u;
    const json_t *t = tray_model(u)->tape, *l;
    tui_node_t *sheet = msg_node(NULL, "overlay", NULL, "omp.overlay.tape");
    tui_node_set_str(sheet, "anchor", "center");
    tui_node_set_str(sheet, "size", "full");
    tui_node_set_bool(sheet, "modal", true);
    if (!t) return sheet;
    tui_node_t *tape = msg_node(sheet, "col", NULL, "omp.tape");
    tui_node_set_handlers(tape, &(tui_handlers_t){.on_event = dock_tray_event, .ud = u});
    tui_node_set_int(tape, "start", json_get_int(t, "start", 0));
    tui_node_set_int(tape, "now", json_get_int(t, "now", 0));
    tui_node_set_bool(tape, "follow", true);
    json_arr_foreach(json_get_arr(t, "lanes"), i, l) lane(tape, l);
    return sheet;
}

static bool tape_key(tui_component_t *c, const tui_key_t *k) {
    if (!tui_kb(k, "tui.select.cancel")) return false;
    tray_act(((tape_t *)c)->u, "fleet.tape", "off");
    return true;
}

/* the renderer fell back to cells: there is no Tape there, and the feed takes this down */
static void tape_render(tui_component_t *c, int width, strvec_t *out) { (void)c, (void)width, (void)out; }

static const tui_component_vt TAPE_VT = {"tape", tape_render, tape_key, NULL, NULL};

void ui_tape_sheet(ui_t *u, bool open) {
    if (open == (g_tape != NULL)) return;
    if (!open) {
        tape_t *t = g_tape;
        g_tape = NULL;
        tui_overlay_hide(u->tui, &t->base);
        tui_component_destroy(&t->base);
        tui_set_focus(u->tui, &u->editor->base);
        return;
    }
    tape_t *t = g_tape = xcalloc(1, sizeof *t);
    tui_component_init(&t->base, &TAPE_VT);
    t->base.describe = tape_describe;
    t->u = u;
    tui_overlay_show(u->tui, &t->base, &(tui_overlay_opts_t){TUI_ANCHOR_CENTER, 0, 0, 0, 0});
    tui_set_focus(u->tui, &t->base);
}
