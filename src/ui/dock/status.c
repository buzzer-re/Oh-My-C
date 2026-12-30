/* status.c - the `status` slot: the activity line (port of omp ui/dock/status.tsx, ui/styles/dock/status.ts and the state of
 * modes/interactive/working.ts).
 *
 * One row at most: a turn's or a maintenance run's working row, a compaction in the background while nothing else runs, or the
 * idle `F5 to retry`. Natively the todo's pill follows it in one node that stays while the row comes and goes. In a text
 * terminal the idle row keeps the trailer (tok/s, the band's title), and under 18 rows the todo folds into it. */
#include "modes/tray.h"
#include "ui/dock/dock.h"

#include "config/settings.h"
#include "tui/motion.h"
#include "ui/tools/tc.h"

typedef struct {
    tui_component_t base;
    ui_t *u;
    dock_clock_t clock;
    dock_age_t age;
    int frame, came; /* the maintenance spinner's frame, and the tick the row came up at: until the next one it stands still */
} status_t;

/* ---------- what holds the row ---------- */

bool ui_working_shown(const ui_t *u) { return u->dock.row == UI_ROW_TURN && !dock_background_row(u); }
bool ui_working_busy(const ui_t *u) { return u->dock.row == UI_ROW_RETRY || u->dock.row == UI_ROW_COMPACTION || dock_background_row(u); }

/* cells give the row to the background run as soon as no turn works, also while a turn waits on its jobs */
bool dock_background_row(const ui_t *u) {
    if (!u->dock.background.label) return false;
    if (tui_native_rendering()) return u->dock.row == UI_ROW_NONE && !u->view;
    return !u->worker_running && (u->dock.row == UI_ROW_NONE || u->dock.row == UI_ROW_TURN);
}

bool dock_background_beside(const ui_t *u) {
    if (!u->dock.background.label) return false;
    return tui_native_rendering() ? u->dock.row != UI_ROW_NONE && !u->view : u->worker_running;
}

static void take_row(ui_t *u, ui_row_t row, int64_t started) {
    u->dock.row = row;
    u->dock.started = started;
    u->dock.retry_hint = false;
    tui_request_render(u->tui);
}

void ui_working_start(ui_t *u) {
    const app_t *a = ui_view_app(u);
    const agent_t *ag = a ? a->agent : NULL;
    /* the clock is the run's: a row that comes back after a compaction or into a wait goes on counting */
    bool runs = ag && ag->run_started_mono && (u->async_wait || agent_is_running((agent_t *)ag));
    take_row(u, UI_ROW_TURN, runs ? ag->run_started_mono : u->dock.row == UI_ROW_TURN ? u->dock.started : mono_ms());
}

void ui_working_stop(ui_t *u) {
    /* clearWorking -> restoreAsyncWait: a run that yielded into a wait on background work keeps its wait row when
     * another row (an error, a maintenance step, a settled prompt) comes down (omp d5b9795cca, a1b62c30dd) */
    if (u->async_wait && !u->worker_running) {
        ui_working_start(u);
        ix_async_wait_restore(u);
        return;
    }
    u->dock.row = UI_ROW_NONE;
    tui_request_render(u->tui);
}

void ui_working_set_message(ui_t *u, const char *message) {
    free(u->dock.message);
    u->dock.message = message && *message ? xstrdup(message) : NULL;
    tui_request_render(u->tui); /* also for the same label: a wait on jobs moves their clocks with it */
}

/* compactionLabel(method, "running"): `<glyph> Server compacting` (owned) */
static char *compaction_running(const char *method) {
    static const char *const RUNNING[][2] = {/* COMPACTION_LABELS (session/compaction/labels.ts) */
                                             {"remote", "Server compacting"},   {"snapcompact", "Snapcompacting"}, {"handoff", "Handing off"},
                                             {"soft", "Soft compacting"},       {"spotlight", "Spotlighting"},     {"shake", "Shaking"},
                                             {"smolscan", "Smolscanning"}};
    const char *name = "generic", *verb = "Compacting";
    for (size_t i = 0; i < ARRAY_LEN(RUNNING); i++)
        if (str_eq(method, RUNNING[i][0])) name = method, verb = RUNNING[i][1];
    char *key = xasprintf("icon.compact.%s", name);
    const char *glyph = tui_sym(key);
    char *r = xasprintf("%s%s%s", glyph, *glyph ? " " : "", verb);
    free(key);
    return r;
}

void ui_working_compaction(ui_t *u, const char *label, const char *reason, const char *method) {
    char *running = compaction_running(method);
    free(u->dock.compaction);
    free(u->dock.compaction_native);
    u->dock.compaction = xstrdup(label);
    u->dock.compaction_native = xasprintf("%s%s" PT_ELLIPSIS, reason ? reason : "", running);
    free(running);
    take_row(u, UI_ROW_COMPACTION, mono_ms());
}

void ui_working_retry(ui_t *u, int attempt, int max, int64_t delay_ms, const char *reason, int64_t reset_ms) {
    ui_dock_t *d = &u->dock;
    free(d->retry.reason);
    d->retry.reason = NULL;
    if (reason) { /* previewLine: flattened to one line, at most 80 columns */
        char *line = tc_sanitize_line(reason);
        for (char *q = line; *q; q++)
            if (*q == '\n' || *q == '\r') *q = ' ';
        char *t = str_trim(line);
        if (*t) d->retry.reason = tui_truncate_to_width(t, 80, NULL);
        free(t);
        free(line);
    }
    d->retry.attempt = attempt;
    d->retry.max = max;
    d->retry.delay = delay_ms;
    d->retry.reset = reset_ms;
    take_row(u, UI_ROW_RETRY, mono_ms());
}

void ui_bg_compaction_start(ui_t *u, const char *label, const char *method) {
    char *running = compaction_running(method);
    free(u->dock.background.label);
    free(u->dock.background.native);
    u->dock.background.label = xstrdup(label);
    u->dock.background.native = xasprintf("%s in the background", running);
    free(running);
    u->dock.background.started = mono_ms();
    if (u->dock.row == UI_ROW_NONE) u->dock.retry_hint = false;
    tui_request_render(u->tui);
}

void ui_bg_compaction_stop(ui_t *u) {
    free(u->dock.background.label);
    u->dock.background.label = NULL;
    tui_request_render(u->tui);
}

void ui_sync_retry_hint(ui_t *u) {
    bool show = !u->view && !u->worker_running && app_has_aborted_tool_call_tail(u->app);
    /* never contend with a working row */
    if (!u->dock.retry_hint && (u->dock.row != UI_ROW_NONE || ui_working_busy(u))) return;
    if (show == u->dock.retry_hint) return;
    u->dock.retry_hint = show;
    tui_request_render(u->tui);
}

/* ---------- the trailer of a text terminal ---------- */

/* band composer: the title docks right-aligned, dim italic, on the working row */
static char *title_only(ui_t *u) {
    if (!str_eq(ui_composer_shape(), "band")) return NULL;
    const char *t = ui_session_title(u);
    if (!t || !*t) return NULL;
    char *s = dock_status_text(t);
    const char *pin = session_pin_cached(session_id(u->app->session)) ? tui_sym("icon.pin") : NULL;
    char *styled = xasprintf("\x1b[2;3m%s\x1b[23;22m", s);
    free(s);
    if (!pin || !*pin) return styled;
    char *p = fg(TUI_TC_ACCENT, pin), *r = xasprintf("%s %s", p, styled);
    free(p);
    free(styled);
    return r;
}

/* #tokenRateLabel: `⚡ 12.3 tok/s` (dim), live while streaming, the last reading between turns */
static char *token_rate_label(ui_t *u) {
    if (!settings_bool("composer.tokenRate", false)) return NULL;
    double rate = tokrate_rate(&u->tokrate, (double)now_ms());
    if (rate < 0) return NULL;
    char *t = xasprintf("%s %.1f tok/s", tui_sym("icon.throughput"), rate), *r = fg(TUI_TC_DIM, t);
    free(t);
    return r;
}

/* #workingRowTrailer: the tok/s readout, then the band-mode title */
static char *row_trailer(ui_t *u) {
    char *rate = token_rate_label(u), *title = title_only(u);
    if (!rate || !title) return rate ? rate : title;
    char *r = xasprintf("%s  %s", rate, title);
    free(rate);
    free(title);
    return r;
}

/* ---------- the node ---------- */

static const char *interrupt_key(void) { return dock_key("app.interrupt", "escape"); }

/* the row that shows now, NULL: none */
static tui_node_t *current_row(status_t *s, bool native) {
    ui_t *u = s->u;
    ui_dock_t *d = &u->dock;
    bool background = dock_background_row(u);
    if (!background && d->row == UI_ROW_NONE) {
        dock_age(&s->age, 0, 0);
        return d->retry_hint ? dock_retry_hint() : NULL;
    }
    int64_t started = background ? d->background.started : d->started;
    dock_working_t w = {.kind = background ? UI_ROW_COMPACTION : d->row, .elapsed = mono_ms() - started, .key = interrupt_key()};
    char *label = NULL;
    int what = 1 + (int)d->row + (background ? 8 : 0), tick = tui_spinner_tick();
    if (s->age.what != what || s->age.started != started) s->came = tick;
    if (w.kind != UI_ROW_TURN && tick != s->came) s->frame = tick;
    w.frame = s->frame;
    w.age = dock_age(&s->age, what, started);
    if (background) w.label = label = xasprintf("%s" PT_ELLIPSIS, native ? d->background.native : d->background.label);
    else if (d->row == UI_ROW_COMPACTION) w.label = native ? d->compaction_native : d->compaction;
    else w.label = d->message ? d->message : "Working" PT_ELLIPSIS;
    if (u->focus_id) w.key = NULL; /* Esc returns to main instead */
    w.stoppable = !background; /* the viewed session's own; the background compaction is main's */
    if (w.kind == UI_ROW_TURN && !native) w.trailer = row_trailer(u);
    tui_node_t *row = dock_working_row(u, &w);
    free(w.trailer);
    free(label);
    return row;
}

static tui_node_t *status_describe(tui_component_t *c) {
    status_t *s = (status_t *)c;
    ui_t *u = s->u;
    dock_looks_init();
    bool native = tui_native_rendering(), busy = ui_working_busy(u);
    tui_node_t *row = current_row(s, native), *todo = native ? dock_todo_checklist() : NULL;
    dock_clock(u, &s->clock, busy || u->dock.row == UI_ROW_TURN, u->dock.row == UI_ROW_RETRY ? 500 : 0);
    json_t *term = NULL;
    if (!native) {
        char *line = ui_todo_compact_line(u), *trailer = line || row ? NULL : row_trailer(u);
        u->dock.occupied = row || line || trailer;
        if (!u->dock.occupied) return tui_describe_nothing();
        term = json_obj();
        if (line) json_set_str(term, "todo", line);
        if (line && busy) json_set_bool(term, "apart", true); /* omc never folded it into these rows */
        if (trailer) json_set_str(term, "trailer", trailer);
        free(line);
        free(trailer);
    }
    /* nothing to show is the same row emptied: Tern keeps the element, and what it drew into it (a tray's dots) */
    const tray_model_t *tray = native ? tray_model(u) : NULL;
    tui_node_t *n = msg_node(NULL, "row", NULL, row || todo || term || (tray && tray->cards.n) ? "omp.hud.activity" : NULL);
    tui_node_set_str(n, "align", "center");
    tui_node_set_str(n, "gap", "sm");
    tui_node_set(n, "term", term);
    if (row) tui_node_add(msg_node(n, "col", "status", "omp.hud.status"), row);
    else if (tray && tray->caption) dock_line(msg_text(n, "caption", "omp.tray.caption", tray->caption), 0, 0);
    if (todo) tui_node_add(n, todo);
    return n;
}

static const tui_component_vt STATUS_VT = {"status-row", NULL, NULL, NULL, NULL};

tui_component_t *ui_status_row_new(ui_t *u) {
    status_t *s = xcalloc(1, sizeof *s);
    tui_component_init(&s->base, &STATUS_VT);
    s->base.describe = status_describe;
    s->u = u;
    return &s->base;
}

/* ---------- the look ---------- */

/* the status row's rows; the folded todo docked right on the last of them, or the trailer where there are none */
static void paint_activity(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    const char *todo = json_sv(pt_term(n, "todo")), *trailer = json_sv(pt_term(n, "trailer"));
    if (tui_node_count(n)) tui_block_append(out, tui_paint_child(cx, tui_node_at(n, 0), width, -1), 0);
    if (todo) {
        char *left = out->rows.n && !pt_term(n, "apart") ? vec_pop(&out->rows) : xstrdup("");
        if (!out->rows.n || pt_term(n, "apart")) pt_row(out, "");
        strvec_push_own(&out->rows, ui_dock_right(left, todo, width));
        free(left);
    } else if (trailer) {
        pt_row(out, "");
        pt_row(out, pt_fmt(cx, "%s%s", pt_spaces(cx, MAX(0, width - tui_visible_width(trailer))), trailer));
    }
}

void dock_status_look(void) { tui_painter_define_role("row", "omp.hud.activity", false, paint_activity); }
