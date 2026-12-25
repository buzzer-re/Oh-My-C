/* progress.c - the `progress` slot, over the working row (port of omp ui/dock/progress.tsx and ui/styles/dock/progress.ts): a
 * compaction in the background while a turn holds the status row, as one right-aligned row with its run time. omp's judgment
 * batches and downloads have none here: omc runs neither. */
#include "ui/dock/dock.h"

#include "tui/native/backend.h"

typedef struct {
    tui_component_t base;
    ui_t *u;
    dock_clock_t clock;
    dock_age_t age;
} progress_t;

/* HudRow with a run time for its tail and a bar without a value */
static tui_node_t *run_row(tui_node_t *parent, const char *label, int64_t started, int64_t age) {
    char *line = dock_status_text(label);
    tui_node_t *row = msg_node(parent, "row", "run", "omp.hud.progress");
    tui_node_set_str(row, "justify", "end");
    tui_node_set_str(row, "gap", "sm");
    tui_node_set_str(row, "align", "center");
    if (tui_native_rendering()) {
        dock_line(msg_spans(row, NULL, NULL, msg_span(NULL, line, "dim")), 0, 1);
        json_t *max = json_obj();
        json_set_str(max, "w", "18ch");
        tui_node_set(msg_node(row, "progress", NULL, NULL), "max", max);
        tui_node_t *time = msg_node(row, "elapsed", NULL, NULL);
        tui_node_set_int(time, "age", age);
        tui_node_set_str(time, "format", "short");
    } else {
        json_t *term = json_obj();
        json_set_str(term, "label", label);
        json_set(term, "took", json_str_own(fmt_duration((double)(mono_ms() - started))));
        tui_node_set(row, "term", term);
    }
    free(line);
    return row;
}

static tui_node_t *progress_describe(tui_component_t *c) {
    progress_t *p = (progress_t *)c;
    const ui_dock_t *d = &p->u->dock;
    dock_looks_init();
    bool on = dock_background_beside(p->u);
    dock_clock(p->u, &p->clock, d->background.label != NULL, 0);
    int64_t age = dock_age(&p->age, on, d->background.started);
    if (!on && !tui_native_rendering()) return tui_describe_nothing();
    tui_node_t *n = msg_node(NULL, "col", NULL, NULL), *run = msg_node(n, "col", NULL, "omp.hud.compaction");
    if (!on) return n;
    char *key = ui_editor_key("app.interrupt");
    char *label = xasprintf("%s (%s to cancel)", tui_native_rendering() ? d->background.native : d->background.label, key);
    run_row(run, label, d->background.started, age);
    free(label);
    free(key);
    return n;
}

static const tui_component_vt PROGRESS_VT = {"progress", NULL, NULL, NULL, NULL};

tui_component_t *dock_progress_new(ui_t *u) {
    progress_t *p = xcalloc(1, sizeof *p);
    tui_component_init(&p->base, &PROGRESS_VT);
    p->base.describe = progress_describe;
    p->u = u;
    return &p->base;
}

/* the dim label and the time, docked right */
static void paint_progress_row(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    if (width <= 0) return;
    const char *took = json_sv(pt_term(n, "took")), *tail = pt_fg(cx, TUI_TC_TEXT, took);
    int remaining = width - tui_visible_width(tail);
    if (remaining > 1) {
        const char *label = pt_cut(cx, json_sv(pt_term(n, "label")), remaining - 1, "");
        if (*label) tail = pt_fmt(cx, "%s %s", pt_fg(cx, TUI_TC_DIM, label), tail);
    }
    if (tui_visible_width(tail) > width) tail = pt_cut(cx, pt_fg(cx, TUI_TC_TEXT, took), width, "");
    pt_row(out, pt_fmt(cx, "%s%s", pt_spaces(cx, width - tui_visible_width(tail)), tail));
}

void dock_progress_look(void) { tui_painter_define_role("row", "omp.hud.progress", false, paint_progress_row); }
