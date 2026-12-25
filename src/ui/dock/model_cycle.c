/* model_cycle.c - the Ctrl+P role track (port of omp ui/dock/model-cycle.tsx and ui/styles/dock/track.ts): the cycled roles in a
 * row, each in its position's color, the active one a chip. It goes four seconds after the last cycle. */
#include "ui/dock/dock.h"

#include "coding/app.h"

#define CLEAR_MS 4000

static void clear(void *ud) {
    ui_t *u = ud;
    u->dock.track_timer = 0;
    strvec_free(&u->dock.track);
    tui_request_render(u->tui);
}

void ui_show_model_cycle_track(ui_t *u, int active) {
    ui_dock_t *d = &u->dock;
    strvec_free(&d->track);
    d->track = app_cycle_order();
    d->track_active = active;
    if (d->track_timer) tui_remove_timer(u->tui, d->track_timer);
    d->track_timer = tui_add_timer(u->tui, CLEAR_MS, false, clear, u);
    tui_request_render(u->tui);
}

static tui_node_t *track_describe(tui_component_t *c) {
    const ui_dock_t *d = &((ui_t *)c->user)->dock;
    dock_looks_init();
    if (!d->track.n) return tui_describe_nothing();
    int colors[12];
    size_t ncolors = ui_segment_palette(d->track.n, colors);
    if (!ncolors) colors[ncolors++] = TUI_TC_ACCENT;
    tui_node_t *n = msg_node(NULL, "row", NULL, "omp.track");
    tui_node_set_str(n, "gap", "sm");
    tui_node_set_str(n, "align", "center");
    for (size_t i = 0; i < d->track.n; i++) {
        char key[24];
        snprintf(key, sizeof key, "%zu", i);
        json_t *spans = msg_span(NULL, d->track.v[i], tui_theme_slot_name((tui_tc_t)colors[i % ncolors]));
        tui_node_t *t = msg_spans(n, key, (int)i == d->track_active ? "omp.track.active" : "omp.track.item", spans);
        tui_node_set_str(t, "wrap", "none");
    }
    return n;
}

static const tui_component_vt TRACK_VT = {"model-cycle", NULL, NULL, NULL, NULL};

tui_component_t *dock_model_cycle_new(ui_t *u) {
    tui_component_t *c = xcalloc(1, sizeof *c);
    tui_component_init(c, &TRACK_VT);
    c->describe = track_describe;
    c->user = u;
    return c;
}

static void paint_track(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    size_t count = tui_node_count(n);
    const char **labels = xcalloc(count + 1, sizeof *labels);
    int active = -1;
    for (size_t i = 0; i < count; i++) {
        labels[i] = json_get_str(json_at(pt_prop(tui_node_at(n, i), "spans"), 0), "t");
        if (str_eq(tui_node_role(tui_node_at(n, i)), "omp.track.active")) active = (int)i;
    }
    char *track = ui_segment_track(labels, count, active);
    free(labels);
    pt_row(out, "");
    tui_text_t *t = tui_text_new(track, 1, 0);
    tui_component_render(&t->base, tui_paint_width(cx), &out->rows);
    tui_component_destroy(&t->base);
    free(track);
}

void dock_model_cycle_look(void) { tui_painter_define_role("row", "omp.track", false, paint_track); }
