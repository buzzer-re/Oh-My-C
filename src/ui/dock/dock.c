/* dock.c - the dock: which slots there are and their order in either renderer (port of omp ui/shell/dock.ts and #mountDock() of
 * modes/interactive/frame.tsx), the gap over the composer (ui/dock/widgets.tsx EditorGap) and what the slots share. */
#include "ui/dock/dock.h"

#include "tui/native/backend.h"

/* ---------- shared ---------- */

int64_t dock_age(dock_age_t *a, int what, int64_t started) {
    if (what && (a->what != what || a->started != started)) a->age = MAX((int64_t)0, mono_ms() - started);
    a->what = what;
    a->started = started;
    return a->age;
}

static void redraw(void *ud) { tui_request_render(((ui_t *)ud)->tui); }

void dock_clock(ui_t *u, dock_clock_t *c, bool on, int native_ms) {
    bool native = tui_native_rendering();
    if (!u->tui) return;
    if (native && !native_ms) on = false;
    if (c->timer && (!on || c->native != native)) {
        tui_remove_timer(u->tui, c->timer);
        c->timer = 0;
    }
    if (!on || c->timer) return;
    c->native = native;
    c->timer = native ? tui_add_timer(u->tui, native_ms, true, redraw, u) : tui_add_clock_timer(u->tui, NULL, redraw, u);
}

const char *dock_key(const char *action, const char *fallback) {
    const strvec_t *keys = tui_keybindings_get(tui_keybindings_global(), action);
    return keys && keys->n ? keys->v[0] : fallback;
}

char *dock_tooltip(const char *what, const char *key) {
    char *k = !strcmp(key, "escape") ? xstrdup("esc") : tui_key_hint_in(key, "unicode", omc_platform_darwin());
    char *r = xasprintf("%s  %s", what, k);
    free(k);
    return r;
}

tui_node_t *dock_kbd(tui_node_t *parent, const char *id, const char *key) {
    json_t *caps = json_arr();
    size_t n = strlen(key);
    bool plus = n && key[n - 1] == '+'; /* the plus key itself */
    char *chord = xstrndup(key, plus ? n - 1 : n);
    strvec_t parts = str_split(chord, "+");
    for (size_t i = 0; i < parts.n; i++)
        if (*parts.v[i]) json_push_str(caps, parts.v[i]);
    if (plus) json_push_str(caps, "+");
    strvec_free(&parts);
    free(chord);
    tui_node_t *kbd = msg_node(parent, "kbd", id, NULL);
    tui_node_set(kbd, "keys", caps);
    return kbd;
}

void dock_line(tui_node_t *text, int grow, int shrink) {
    tui_node_set_str(text, "wrap", "none");
    tui_node_set_str(text, "truncate", "end");
    if (grow) tui_node_set_int(text, "grow", grow);
    if (shrink) tui_node_set_int(text, "shrink", shrink);
}

char *dock_status_text(const char *s) {
    char *plain = tui_strip_ansi(s ? s : "");
    sb_t b = SB_INIT;
    bool gap = false;
    for (const unsigned char *p = (const unsigned char *)plain; *p; p++) {
        if (*p <= 0x20 || *p == 0x7f) {
            gap = b.len > 0;
            continue;
        }
        if (gap) sb_putc(&b, ' ');
        gap = false;
        sb_putc(&b, (char)*p);
    }
    free(plain);
    return sb_detach(&b);
}

bool dock_click(const tui_event_t *ev, const char *act) {
    if (ev->type != TUI_EV_ACTION) return false;
    const char *ref;
    char *name = tui_event_act(ev, &ref);
    bool same = str_eq(name, act);
    free(name);
    return same;
}

/* dockRight (ui/styles/dock/status.ts): `left` and `right` on one row, `right` one cell from the edge, two cells kept
 * between them */
char *ui_dock_right(const char *left, const char *right, int width) {
    int rw = tui_visible_width(right) + 1, lw = tui_visible_width(left);
    sb_t b = SB_INIT;
    if (lw == 0) {
        char *shown = rw <= width ? xstrdup(right) : tui_truncate_to_width(right, MAX(4, width - 1), PT_ELLIPSIS);
        tui_sb_spaces(&b, MAX(0, width - tui_visible_width(shown) - 1));
        sb_appendf(&b, "%s ", shown);
        free(shown);
        return sb_detach(&b);
    }
    if (lw + 2 + rw <= width) {
        sb_append(&b, left);
        tui_sb_spaces(&b, width - lw - rw);
        sb_appendf(&b, "%s ", right);
        return sb_detach(&b);
    }
    char *sr = tui_truncate_to_width(right, MIN(rw, MAX(10, width * 45 / 100)), PT_ELLIPSIS);
    int srw = tui_visible_width(sr) + 1;
    char *sl = tui_truncate_to_width(left, MAX(4, width - srw - 2), PT_ELLIPSIS);
    sb_append(&b, sl);
    tui_sb_spaces(&b, MAX(2, width - tui_visible_width(sl) - srw));
    sb_appendf(&b, "%s ", sr);
    free(sr), free(sl);
    return sb_detach(&b);
}

void dock_looks_init(void) {
    static bool done;
    if (done) return;
    done = true;
    dock_working_look();
    dock_status_look();
    dock_jobs_look();
    dock_queue_look();
    dock_error_banner_look();
    dock_model_cycle_look();
    dock_progress_look();
}

/* ---------- the editor gap ---------- */

static void gap_render(tui_component_t *c, int width, strvec_t *out) {
    const ui_t *u = c->user;
    if (!str_eq(ui_composer_shape(), "band") || !(u->dock.occupied || u->dock.jobs_shown)) strvec_push(out, "");
}

static const tui_component_vt GAP_VT = {"editor-top-gap", gap_render, NULL, NULL, NULL};

tui_component_t *ui_editor_gap_new(ui_t *u) {
    tui_component_t *c = xcalloc(1, sizeof *c);
    tui_component_init(c, &GAP_VT);
    c->user = u;
    return c;
}

/* ---------- the order ---------- */

/* a text terminal's list of agents: Tern has the tray, or the pills count them */
static tui_node_t *subagents_describe(tui_component_t *c) {
    (void)c;
    return tui_native_rendering() ? tui_describe_nothing() : NULL;
}

void ui_dock_mount(ui_t *u) {
    u->pending_shell = (tui_container_t *)dock_pending_shell_new(u);
    tui_component_t *shell = &u->pending_shell->base, *todo = ui_todo_hud_new(u), *agents = ui_subagent_hud_new(u);
    tui_component_t *btw = ui_btw_container_new(u), *report = ui_report_slot_new(u), *queue = ui_queue_band_new(u);
    tui_component_t *omfg = ui_omfg_slot_new(u);
    tui_component_t *error = dock_error_banner_new(u), *cycle = dock_model_cycle_new(u), *progress = dock_progress_new(u);
    tui_component_t *ask = ui_ask_slot_new(u), *chips = ui_attach_band_new(u), *status = ui_status_row_new(u);
    tui_component_t *jobs = ui_job_lines_new(u), *gap = ui_editor_gap_new(u), *pills = dock_pills_new(u);
    tui_component_t *tray = dock_tray_new(u);
    u->status = ui_status_new(u);
    agents->describe = subagents_describe;
    /* TERMINAL_DOCK; the attachment chips go above the status row, so the working row stays put as cards come and go (omp
     * d9940e8351) */
    tui_component_t *const cells[] = {shell, todo, agents, btw,    report, omfg, queue,            error,     cycle, progress,
                                      ask,   chips, status, jobs, gap,    &u->editor->base, u->status, pills, tray};
    tui_container_t *root = tui_root(u->tui);
    for (size_t i = 0; i < ARRAY_LEN(cells); i++) tui_container_add(root, cells[i]);
    /* NATIVE_DOCK and NATIVE_TAIL. A report has no place in omp's: it is a sheet there. */
    const tui_slot_t native[] = {
        {pills, TUI_SLOT_DOCK},     {btw, TUI_SLOT_DOCK},      {report, TUI_SLOT_DOCK}, {omfg, TUI_SLOT_DOCK},
        {error, TUI_SLOT_DOCK},
        {cycle, TUI_SLOT_DOCK},     {queue, TUI_SLOT_DOCK},    {progress, TUI_SLOT_DOCK}, {status, TUI_SLOT_DOCK},
        {jobs, TUI_SLOT_DOCK},      {tray, TUI_SLOT_DOCK},     {&u->editor->base, TUI_SLOT_COMPOSER},
        {shell, TUI_SLOT_TAIL}, /* an ask rises over the composer (tui_component_t.box) */
        {todo, TUI_SLOT_NONE},      /* in the status row */
        {agents, TUI_SLOT_NONE},    /* the tray's or the pills' */
        {chips, TUI_SLOT_NONE},     /* the composer's own */
        {gap, TUI_SLOT_NONE},       {u->status, TUI_SLOT_NONE}, /* the composer's bar has its facts */
    };
    tui_set_native_slots(u->tui, native, ARRAY_LEN(native));
}

void ui_dock_free(ui_t *u) {
    ui_dock_t *d = &u->dock;
    free(d->message), free(d->compaction), free(d->compaction_native);
    free(d->retry.reason), free(d->background.label), free(d->background.native), free(d->error);
    strvec_free(&d->track);
    *d = (ui_dock_t){0};
}
