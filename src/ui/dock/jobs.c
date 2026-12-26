/* jobs.c - the job lines (port of omp ui/dock/jobs.tsx and ui/styles/dock/jobs.ts): the main session's live background jobs, one
 * line each under the working row: the name, the newest output line, how long it has run; two lines, then a `+N more` count.
 *
 * Natively a click opens the jobs sheet on that job, a line's menu also cancels its job; Tern draws the state dots and the tree's branches
 * itself. A text terminal draws the rows one cell in, as a tree while the turn's row stands above. omc has no queued jobs, no
 * job widgets and no minimized consoles. */
#include "ui/dock/dock.h"
#include "ui/overlays/jobs.h"

#include "tools/jobs.h"
#include "tools/outsink.h"
#include "tui/native/backend.h"
#include "ui/tools/tc.h"

#include <ctype.h>

#define SHOWN 2       /* JOB_LINES_SHOWN */
#define MIN_TAIL 8    /* narrowest tail worth showing after a name */
#define CLOCK_GAP 2   /* cells kept between a row's words and its clock */
#define NAME_WIDTH 60 /* TRUNCATE_LENGTHS.TITLE */
#define TAIL_WIDTH 110 /* TRUNCATE_LENGTHS.LINE */
#define NATIVE_MS 100 /* SUBAGENT_OBSERVER_UI_COALESCE_MS: how soon new output shows */

typedef struct {
    tui_component_t base;
    ui_t *u;
    dock_clock_t clock;
    json_t *lines; /* natively: what the clocks were last sent with, and when that was */
    bool hangs;
    int64_t at;
} joblines_t;

/* ---------- the lines ---------- */

/* rowText: one line of job text, sanitised, flattened and cut to `width` */
static char *row_text(const char *value, int width) {
    char *t = tui_replace_tabs(value ? value : ""), *s = out_sanitize(t, strlen(t), NULL), *sh = tc_shorten_embedded_paths(s);
    free(t);
    free(s);
    sb_t f = SB_INIT; /* flattenLine */
    bool sp = false;
    for (const char *p = sh; *p; p++) {
        if (isspace((unsigned char)*p)) {
            if (f.len && !sp) sb_putc(&f, ' ');
            sp = true;
        } else {
            sb_putc(&f, *p);
            sp = false;
        }
    }
    while (f.len && f.s[f.len - 1] == ' ') f.s[--f.len] = 0;
    free(sh);
    char *r = tui_truncate_to_width(sb_cstr(&f), width, NULL);
    sb_free(&f);
    return r;
}

static int by_start(const void *a, const void *b) {
    int64_t x = json_get_int(*(const json_t *const *)a, "start", 0), y = json_get_int(*(const json_t *const *)b, "start", 0);
    return x < y ? -1 : x > y;
}

/* the jobs the turn waits on win, then the newest */
static int by_rank(const void *a, const void *b) {
    int hx = json_get_bool(*(const json_t *const *)a, "holds", false), hy = json_get_bool(*(const json_t *const *)b, "holds", false);
    return hx != hy ? hy - hx : by_start(b, a);
}

/* jobLines and jobLinesLayout: the lines to show, oldest first, as {id, name, label, tail, start}; `*more` are only counted */
static json_t *job_lines(ui_t *u, size_t *more) {
    json_t *out = json_arr();
    *more = 0;
    if (u->view || !u->app || !u->app->env) return out; /* another agent's chat has jobs of its own */
    json_t *all = jobs_lines(u->app->env->jobs);
    size_t n = json_len(all);
    const json_t **rank = xcalloc(n + 1, sizeof *rank);
    for (size_t i = 0; i < n; i++) rank[i] = json_at(all, i);
    qsort(rank, n, sizeof *rank, by_rank);
    size_t shown = MIN(n, (size_t)SHOWN);
    *more = n - shown;
    qsort(rank, shown, sizeof *rank, by_start);
    for (size_t i = 0; i < shown; i++) {
        json_t *l = json_obj();
        json_set_str(l, "id", json_get_str(rank[i], "id"));
        json_set(l, "name", json_str_own(row_text(json_get_str(rank[i], "name"), NAME_WIDTH)));
        json_set(l, "label", json_str_own(tc_clean_text(json_get_str(rank[i], "label"))));
        json_set(l, "tail", json_str_own(row_text(json_get_str(rank[i], "tail"), TAIL_WIDTH)));
        json_set_int(l, "start", json_get_int(rank[i], "start", 0));
        json_push(out, l);
    }
    free(rank);
    json_free(all);
    return out;
}

/* ---------- the nodes ---------- */

typedef struct {
    ui_t *u;
    char *id; /* the job to show, NULL: the first */
} open_t;

static void open_jobs(void *ud) {
    open_t *o = ud;
    ui_jobs_sheet(o->u, o->id);
    free(o->id);
    free(o);
}

static bool on_jobs(tui_node_t *n, const tui_event_t *ev, void *ud) {
    ui_t *u = ud;
    if (ev->type != TUI_EV_ACTION) return false;
    const char *ref;
    char *act = tui_event_act(ev, &ref);
    bool open = str_eq(act, "jobs.open"), cancel = str_eq(act, "jobs.cancel") && *ref;
    free(act);
    if (open) {
        open_t *o = xmalloc(sizeof *o);
        *o = (open_t){u, *ref ? xstrdup(ref) : NULL};
        tui_post(u->tui, open_jobs, o);
    } else if (cancel) {
        jobs_cancel(u->app->env->jobs, ref);
        tui_request_render(u->tui);
    }
    return open || cancel;
}

static json_t *menu_item(const char *act, const char *id, const char *label, bool danger) {
    json_t *item = json_obj();
    json_set(item, "id", json_str_own(xasprintf("%s=%s", act, id)));
    json_set_str(item, "label", label);
    if (danger) json_set_bool(item, "danger", true);
    return item;
}

void dock_stable_key(const char *id, char out[16]) {
    uint64_t h = hash_wyhash(0, id, strlen(id));
    char digits[16];
    int n = 0;
    do digits[n++] = "0123456789abcdefghijklmnopqrstuvwxyz"[h % 36];
    while (h /= 36);
    for (int i = 0; i < n; i++) out[i] = digits[n - 1 - i];
    out[n] = 0;
}

static void hook(tui_node_t *row) { tui_node_set(msg_node(row, "text", "hook", "omp.hud.job.hook"), "spans", json_arr()); }

static void job_node(tui_node_t *parent, const json_t *l, bool hangs, int64_t age) {
    const char *id = json_get_str(l, "id"), *name = json_get_str(l, "name"), *tail = json_get_str(l, "tail");
    char key[16];
    dock_stable_key(id, key);
    tui_node_t *row = msg_node(parent, "row", key, "omp.hud.job");
    tui_node_set_str(row, "ref", id);
    tui_node_set_str(row, "status", "running");
    tui_node_set_str(row, "gap", "xs");
    tui_node_set_str(row, "align", "center");
    tui_node_set(row, "aria", json_str_own(xasprintf("%s%s%s", name, *name && *tail ? ", " : "", tail)));
    json_t *actions = json_obj(), *menu = json_arr();
    json_set(actions, "click", json_str_own(xasprintf("jobs.open=%s", id)));
    json_push(menu, menu_item("jobs.open", id, "Show job details", false));
    json_push(menu, menu_item("jobs.cancel", id, "Cancel job", true));
    json_set(actions, "menu", menu);
    tui_node_set(row, "actions", actions);
    if (hangs) hook(row);
    tui_node_set(msg_node(row, "text", "dot", "omp.hud.job.dot"), "spans", json_arr());
    tui_node_t *text = msg_text(row, "name", "omp.hud.job.name", name);
    tui_node_set_str(text, "title", json_get_str(l, "label"));
    dock_line(text, 0, 1);
    dock_line(msg_spans(row, "tail", "omp.hud.job.tail", *tail ? msg_span(NULL, tail, "dim") : json_arr()), 1, 1);
    tui_node_t *time = msg_node(row, "elapsed", "time", "omp.hud.job.time");
    tui_node_set_int(time, "age", age);
    tui_node_set_str(time, "format", "short");
}

static tui_node_t *native_jobs(joblines_t *j, json_t *lines, size_t more) {
    const ui_t *u = j->u;
    bool hangs = u->dock.row != UI_ROW_NONE || dock_background_row(u);
    /* the clocks start over with a new description only: one sent again would jump */
    if (!j->lines || hangs != j->hangs || !json_equal(j->lines, lines)) j->at = now_ms();
    json_free(j->lines);
    j->lines = lines;
    j->hangs = hangs;
    tui_node_t *n = msg_node(NULL, "col", NULL, "omp.hud.jobs");
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = on_jobs, .ud = j->u});
    const json_t *l;
    json_arr_foreach(lines, i, l) job_node(n, l, hangs, MAX((int64_t)0, j->at - json_get_int(l, "start", j->at)));
    if (more) {
        char *t = xasprintf("+%zu more", more);
        tui_node_t *row = msg_node(n, "row", "more", "omp.hud.job.more");
        tui_node_set_str(row, "gap", "xs");
        tui_node_set_str(row, "align", "center");
        msg_click(row, "jobs.open");
        if (hangs) hook(row);
        tui_node_set_str(msg_spans(row, NULL, NULL, msg_span(NULL, t, "dim")), "wrap", "none");
        free(t);
    }
    return n;
}

static tui_node_t *jobs_describe(tui_component_t *c) {
    joblines_t *j = (joblines_t *)c;
    ui_t *u = j->u;
    dock_looks_init();
    size_t more;
    json_t *lines = job_lines(u, &more);
    bool native = tui_native_rendering(), any = json_len(lines) > 0;
    dock_clock(u, &j->clock, any, NATIVE_MS);
    u->dock.jobs_shown = any;
    if (!any || (native && !tui_native_feature("jobs"))) { /* a Tern that cannot draw the lines counts the jobs in a pill */
        json_free(lines);
        json_free(j->lines);
        j->lines = NULL;
        return tui_describe_nothing();
    }
    if (native) return native_jobs(j, lines, more);
    json_t *term = json_obj();
    json_set_str(term, "above", ui_working_shown(u) ? "working" : u->dock.occupied ? "other" : "none");
    json_set_int(term, "more", (int64_t)more);
    json_set_int(term, "now", now_ms());
    json_set(term, "lines", lines);
    tui_node_t *n = msg_node(NULL, "col", NULL, "omp.hud.jobs");
    tui_node_set(n, "term", term);
    return n;
}

static void jobs_destroy(tui_component_t *c) {
    json_free(((joblines_t *)c)->lines);
    free(c);
}

static const tui_component_vt JOBS_VT = {"job-lines", NULL, NULL, NULL, jobs_destroy};

tui_component_t *ui_job_lines_new(ui_t *u) {
    joblines_t *j = xcalloc(1, sizeof *j);
    tui_component_init(&j->base, &JOBS_VT);
    j->base.describe = jobs_describe;
    j->u = u;
    return &j->base;
}

/* ---------- the look ---------- */

/* jobRow: the mark and the name, the tail while it fits, the clock docked right */
static const char *job_row(tui_paint_t *cx, const json_t *l, const char *lead, int width, int64_t now) {
    char *took = fmt_duration((double)MAX((int64_t)0, now - json_get_int(l, "start", now)));
    const char *clock = pt_fg(cx, TUI_TC_DIM, took), *tail = json_get_str(l, "tail");
    free(took);
    int room = MAX(0, width - tui_visible_width(clock) - CLOCK_GAP);
    const char *words = pt_cut(cx, pt_fmt(cx, "%s%s %s", lead, pt_fg(cx, TUI_TC_ACCENT, tui_sym("status.running")), json_get_str(l, "name")), room, NULL);
    int tail_room = room - tui_visible_width(words) - 3; /* the tail's arrow and the spaces around it */
    if (*tail && tail_room >= MIN_TAIL)
        words = pt_fmt(cx, "%s %s", words, pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "%s %s", tui_sym("nav.expand"), pt_cut(cx, tail, tail_room, NULL))));
    int gap = width - tui_visible_width(words) - tui_visible_width(clock);
    return gap >= CLOCK_GAP ? pt_fmt(cx, "%s%s%s", words, pt_spaces(cx, gap), clock) : words;
}

static void paint_jobs(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const json_t *term = pt_prop(n, "term"), *lines = json_get(term, "lines"), *l;
    const char *above = json_get_str(term, "above");
    int64_t more = json_get_int(term, "more", 0), now = json_get_int(term, "now", 0);
    int pad_x = tui_padding_x(1), content = MAX(0, tui_paint_width(cx) - 2 * pad_x - 1);
    const char *pad = pt_spaces(cx, pad_x + 1); /* the tree stands under the working row's key */
    bool tree = str_eq(above, "working");
    const char *last = tree ? pt_fmt(cx, "%s ", pt_fg(cx, TUI_TC_DIM, tui_sym("tree.last"))) : "";
    const char *branch = tree ? pt_fmt(cx, "%s ", pt_fg(cx, TUI_TC_DIM, tui_sym("tree.branch"))) : "";
    if (str_eq(above, "none")) pt_row(out, "");
    json_arr_foreach(lines, i, l)
        pt_row(out, pt_fmt(cx, "%s%s", pad, job_row(cx, l, more || i + 1 < json_len(lines) ? branch : last, content, now)));
    if (more)
        pt_row(out, pt_fmt(cx, "%s%s", pad, pt_cut(cx, pt_fmt(cx, "%s%s", last, pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "+%lld more", (long long)more))), content, NULL)));
}

void dock_jobs_look(void) { tui_painter_define_role("col", "omp.hud.jobs", false, paint_jobs); }
