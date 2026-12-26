/* jobs_panel.c - the background jobs sheet of a Tern terminal (port of omp coding-agent/src/ui/overlays/pickers/jobs-panel.tsx): one
 * tab per job, then the selected one's facts, command and output. Until the user picks a source the output follows where the command
 * writes now: `make > build.log` shows the file while the run's own output stays quiet. A selected job the session no longer lists
 * stays until the selection moves.
 *
 * omc traces no shell steps and has no job widgets, so the command is its text and the sheet ends with the output. */
#include "ui/overlays/jobs.h"

#include "coding/agents.h"
#include "tools/jobs.h"
#include "tools/outsink.h"

#define REFRESH_MS 250      /* JOBS_SHEET_REFRESH_MS */
#define FLOW_WINDOW_MS 1500 /* output newer than this flows */
#define SOURCE_ACT "source:"
#define OWN_OUTPUT "out"

typedef struct {
    tui_component_t base;
    ui_t *u;
    dock_clock_t clock;
    json_t *tree;     /* agents_job_tree() */
    job_rows_t rows;  /* of it, with `held` */
    char *selected;   /* NULL: nothing is listed */
    json_t *held;     /* the selected job as last listed */
    json_t *detail;   /* of the selected job; NULL once it is gone */
    char *pin;        /* the source the user picked, NULL: the live one */
    int64_t at;       /* when all this was read */
    uint32_t rev;
} jobs_panel_t;

static bool is(const json_t *job, const char *status) { return str_eq(json_get_str(job, "status"), status); }

/* ---------- reading the session ---------- */

static const json_t *find(const jobs_panel_t *p, const char *id) {
    for (size_t i = 0; id && i < p->rows.n; i++)
        if (p->rows.v[i].job && str_eq(json_get_str(p->rows.v[i].job, "id"), id)) return p->rows.v[i].job;
    return NULL;
}

static bool lists(const json_t *arr, const char *id) {
    const json_t *x;
    json_arr_foreach(arr, i, x) if (str_eq(json_get_str(x, "id"), id)) return true;
    return false;
}

static void inspect(jobs_panel_t *p) {
    json_free(p->detail);
    const json_t *job = find(p, p->selected);
    p->detail = job ? agents_inspect_job(p->u->app, json_get_str(job, "ownerId"), p->selected) : NULL;
}

static void load(jobs_panel_t *p) {
    p->at = now_ms();
    p->rev++;
    vec_free(&p->rows);
    json_free(p->tree);
    p->tree = agents_job_tree(p->u->app, 10);
    json_t *recent = json_get(p->tree, "recent");
    if (p->held && !lists(json_get(p->tree, "running"), p->selected) && !lists(recent, p->selected)) json_push(recent, json_clone(p->held));
    p->rows = job_tree(p->tree);
    if (!find(p, p->selected)) {
        free(p->selected);
        p->selected = NULL;
        for (size_t i = 0; i < p->rows.n && !p->selected; i++)
            if (p->rows.v[i].job) p->selected = xstrdup(json_get_str(p->rows.v[i].job, "id"));
    }
    json_free(p->held);
    p->held = p->selected ? json_clone(find(p, p->selected)) : NULL;
    inspect(p);
}

static void changed(jobs_panel_t *p) {
    p->rev++;
    tui_component_request_render(&p->base);
}

static void select_job(jobs_panel_t *p, const char *id) {
    if (!id || str_eq(id, p->selected) || !find(p, id)) return;
    char *next = xstrdup(id);
    free(p->selected);
    p->selected = next;
    free(p->pin);
    p->pin = NULL;
    json_free(p->held);
    p->held = NULL;
    load(p);
    changed(p);
}

static void move(jobs_panel_t *p, int by) {
    const char *before = NULL;
    bool take = false;
    for (size_t i = 0; i < p->rows.n; i++) {
        const char *id = json_get_str(p->rows.v[i].job, "id");
        if (!id) continue;
        if (take || (by < 0 && before && str_eq(id, p->selected))) {
            select_job(p, take ? id : before);
            return;
        }
        take = by > 0 && str_eq(id, p->selected);
        before = id;
    }
}

/* a job of the session itself that runs; a subagent's is not ours to stop */
static bool can_cancel(const jobs_panel_t *p, const json_t *job) {
    const char *owner = json_get_str(job, "ownerId");
    return is(job, "running") && (!owner || str_eq(owner, json_get_str(p->tree, "rootId"))) && lists(json_get(p->tree, "running"), json_get_str(job, "id"));
}

static void cancel(jobs_panel_t *p, const char *id) {
    const json_t *job = find(p, id);
    if (!job || !can_cancel(p, job)) return;
    char *own = xstrdup(id);
    jobs_cancel(p->u->app->env->jobs, own);
    free(own);
    load(p);
    changed(p);
}

/* ---------- the sheet ---------- */

static char *line(const char *s) {
    char *clean = out_sanitize(s ? s : "", strlen(s ? s : ""), NULL), *r = dock_status_text(clean);
    free(clean);
    return r;
}

static const char *title_of(const json_t *job) { return json_get_str(job, json_get(job, "intent") ? "intent" : "label"); }

static json_t *tab(const jobs_panel_t *p, const json_t *job) {
    static const char *const STATUS[][3] = {{"running", "Running", "pending"}, {"completed", "Done", "success"}, {"failed", "Failed", "error"}, {"cancelled", "Cancelled", "muted"}};
    size_t s = 0;
    while (s < 3 && !is(job, STATUS[s][0])) s++;
    const char *id = json_get_str(job, "id"), *type = json_get_str(job, "type"), *owner = json_get_str(job, "ownerId"), *caption = json_get_str(job, "caption");
    int64_t end = is(job, "running") ? p->at : json_get_int(job, "endedAt", p->at);
    char *age = fmt_duration((double)MAX(0, end - json_get_int(job, "startedAt", end))), *title = line(title_of(job)), *label;
    if (owner && !str_eq(owner, json_get_str(p->tree, "rootId"))) {
        char *who = line(owner);
        label = xasprintf("%s: %s", who, title);
        free(who);
    } else {
        label = xstrdup(title);
    }
    json_t *t = json_obj();
    json_set_str(t, "id", id);
    json_set_str(t, "icon", str_eq(type, "bash") ? "bash" : str_eq(type, "task") ? "agent" : "jobs");
    json_set_str(t, "label", label);
    json_set_str(t, "badge", age);
    json_set_str(t, "tone", STATUS[s][2]);
    json_set(t, "aria", json_str_own(xasprintf("%s, %s, %s", label, STATUS[s][1], age)));
    json_set(t, "title", json_str_own(xasprintf("%s%s%s\n%s \xc2\xb7 %s \xc2\xb7 %s", label, caption ? "\n" : "", caption ? caption : "", STATUS[s][1], type, id)));
    if (can_cancel(p, job)) json_set(t, "close", json_str_own(xasprintf("Cancel job: %s", title)));
    free(age), free(title), free(label);
    return t;
}

static void fact(json_t *items, const char *key, const char *value, const char *token) {
    json_t *it = json_obj();
    json_set_str(it, "k", key);
    json_set(it, "v", msg_span(NULL, value, token));
    json_push(items, it);
}

static void facts(tui_node_t *col, const json_t *job, const json_t *detail) {
    json_t *items = json_arr(), *pid;
    if (json_get_str(job, "agentId")) fact(items, "Agent", json_get_str(job, "agentId"), "mono");
    if (json_get_str(detail, "cwd")) fact(items, "Directory", json_get_str(detail, "cwd"), "path");
    sb_t b = SB_INIT;
    json_arr_foreach(json_get(detail, "pids"), i, pid) sb_appendf(&b, "%s%lld", i ? ", " : "", (long long)pid->u.num.i);
    if (b.len) fact(items, "PIDs", sb_cstr(&b), "num");
    sb_free(&b);
    if (json_get(detail, "exitCode")) {
        int64_t code = json_get_int(detail, "exitCode", 0);
        char t[24];
        snprintf(t, sizeof t, "%lld", (long long)code);
        fact(items, "Exit code", t, code ? "error" : "success");
    }
    if (!json_len(items)) {
        json_free(items);
        return;
    }
    tui_node_t *kv = msg_node(col, "kv", NULL, "omp.jobs.facts");
    tui_node_set_str(kv, "layout", "inline");
    tui_node_set(kv, "items", items);
}

/* One output source of a job: its own output, or a stream it writes (OutputSource) */
typedef struct {
    const char *id, *text; /* text NULL: binary data */
    char *label, *detail;
    int64_t modified; /* 0: never written */
    bool empty, open;
} source_t;

/* outputSources: the job's own output first, then its streams, oldest first */
static size_t sources(const json_t *job, const json_t *detail, source_t **out) {
    const json_t *streams = json_get(detail, "streams"), *s;
    source_t *v = xcalloc(json_len(streams) + 1, sizeof *v);
    const char *own = json_get_str(detail, "output");
    v[0] = (source_t){.id = OWN_OUTPUT, .text = own ? own : "", .label = xstrdup("Output"), .open = is(job, "running"), .modified = json_get_int(detail, "outputModified", 0)};
    v[0].empty = !*v[0].text || (!v[0].open && !v[0].modified); /* a settled run's text is only a notice when it wrote none */
    size_t n = 1;
    json_arr_foreach(streams, i, s) {
        bool file = str_eq(json_get_str(s, "kind"), "file");
        const char *from = json_get_str(s, "producer"), *to = json_get_str(s, "consumer");
        v[n++] = (source_t){.id = json_get_str(s, "id"), .text = json_get_str(s, "text"), .label = file ? xstrdup(to) : xasprintf("%s | %s", from, to),
                            .detail = file ? xasprintf("written by %s", from) : xstrdup("pipe"), .modified = json_get_int(s, "modified", 0),
                            .empty = !json_get_int(s, "bytes", 0), .open = json_get_bool(s, "open", false)};
    }
    *out = v;
    return n;
}

/* liveSource: the own output while it flows, else the open stream written last when that is newer; a finished stream with text stands in
 * for an empty output */
static size_t live_source(const source_t *v, size_t n, int64_t now) {
    if (v[0].modified && now - v[0].modified < FLOW_WINDOW_MS) return 0;
    size_t live = 0;
    for (size_t i = 1; i < n; i++) {
        if (!v[i].open && (v[i].empty || !v[0].empty)) continue;
        if (!live || v[i].modified > v[live].modified) live = i;
    }
    return live && !v[0].empty && v[live].modified <= v[0].modified ? 0 : live;
}

static void output(tui_node_t *run, const jobs_panel_t *p, const json_t *job) {
    source_t *v;
    size_t n = sources(job, p->detail, &v), at = n;
    for (size_t i = 0; p->pin && i < n; i++)
        if (str_eq(v[i].id, p->pin)) at = i;
    bool pinned = at < n;
    if (!pinned) at = live_source(v, n, p->at);
    const source_t *s = &v[at];
    tui_node_t *out = msg_node(run, "col", "out", "omp.jobs.out"), *row = msg_node(out, "row", "source", "omp.jobs.source"), *t;
    tui_node_set_str(out, "gap", "sm");
    tui_node_set_str(row, "gap", "sm");
    tui_node_set_str(row, "align", "center");
    if (n > 1) {
        json_t *items = json_arr();
        for (size_t i = 0; i < n; i++) {
            json_t *it = json_obj();
            json_set(it, "id", json_str_own(xasprintf(SOURCE_ACT "%s", v[i].id)));
            json_set_str(it, "label", v[i].label);
            if (v[i].detail) json_set_str(it, "detail", v[i].detail);
            json_set_str(it, "radio", "source");
            json_set_bool(it, "checked", i == at);
            json_push(items, it);
        }
        tui_node_t *menu = msg_node(row, "menu", "sources", NULL);
        tui_node_set_str(menu, "title", "Output source");
        tui_node_set_str(menu, "text", s->label);
        tui_node_set_str(menu, "trigger", "quiet");
        tui_node_set_str(menu, "align", "start");
        tui_node_set(menu, "items", items);
    } else {
        msg_text(row, NULL, "omp.jobs.label", s->label);
    }
    if (s->detail) {
        t = msg_spans(row, "stream", "omp.jobs.stream", msg_span(NULL, s->detail, "mono"));
        tui_node_set_str(t, "wrap", "none");
        tui_node_set_str(t, "truncate", "end");
    }
    tui_node_set_int(msg_node(row, "spacer", NULL, NULL), "grow", 1);
    if (pinned) {
        ov_quiet_button(row, "follow", "Follow live", "Show what the command writes now", NULL);
    } else if (s->open || is(job, "running")) {
        t = msg_text(row, "follow", "omp.jobs.follow", "Following");
        tui_node_set_str(t, "title", "Shows what the command writes now");
        tui_node_set_str(t, "wrap", "none");
        if (s->modified && p->at - s->modified < FLOW_WINDOW_MS) tui_node_set_str(t, "tone", "pending");
    }
    if (!s->text || !*s->text) {
        msg_text(out, "empty", "omp.jobs.nooutput", !s->text ? "Binary data" : s->open ? "No output yet" : "No output");
    } else {
        char id[16], key[24];
        dock_stable_key(s->id, id);
        snprintf(key, sizeof key, "text-%s", id);
        tui_node_t *ansi = msg_node(out, "ansi", key, "omp.jobs.output");
        json_t *max = json_obj();
        json_set_str(max, "h", "16lines");
        tui_node_set_str(ansi, "text", s->text);
        tui_node_set_bool(ansi, "follow", s->open);
        tui_node_set(ansi, "max", max);
    }
    for (size_t i = 0; i < n; i++) free(v[i].label), free(v[i].detail);
    free(v);
}

static void job_detail(tui_node_t *root, const jobs_panel_t *p, const json_t *job) {
    char key[16];
    dock_stable_key(p->selected, key);
    tui_node_t *col = msg_node(root, "col", key, "omp.jobs.detail");
    bool task = str_eq(json_get_str(job, "type"), "task");
    facts(col, job, p->detail);
    if (task) {
        const char *title = title_of(job), *caption = json_get_str(job, "caption");
        tui_node_t *about = msg_node(col, "col", "about", "omp.jobs.about"), *t = msg_text(about, NULL, "omp.jobs.title", title);
        tui_node_set_str(about, "gap", "xs");
        tui_node_set_str(t, "title", title);
        tui_node_set_str(t, "wrap", "word");
        if (caption) {
            t = msg_spans(about, NULL, "omp.jobs.caption", msg_span(NULL, caption, "muted"));
            tui_node_set_str(t, "title", caption);
            tui_node_set_str(t, "wrap", "word");
        }
    }
    tui_node_t *run = msg_node(col, "col", "run", "omp.jobs.run");
    const char *command = json_get_str(p->detail, "command");
    if (!command && !task) command = json_get_str(job, "label");
    if (command) {
        tui_node_t *code = msg_node(run, "code", "command", "omp.jobs.command");
        tui_node_set_str(code, "text", command);
        tui_node_set_str(code, "lang", "bash");
        tui_node_set_bool(code, "wrap", true);
    }
    output(run, p, job);
}

static bool on_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    jobs_panel_t *p = ud;
    if (ev->type == TUI_EV_SELECT) {
        select_job(p, ev->item);
        return true;
    }
    if (dock_click(ev, "close-tab")) {
        cancel(p, ev->value);
    } else if (dock_click(ev, "follow") || (ev->type == TUI_EV_ACTION && ev->act && str_starts(ev->act, SOURCE_ACT))) {
        free(p->pin);
        p->pin = str_eq(ev->act, "follow") ? NULL : xstrdup(ev->act + strlen(SOURCE_ACT));
        changed(p);
    } else {
        return false;
    }
    return true;
}

static tui_node_t *describe(tui_component_t *c) {
    jobs_panel_t *p = (jobs_panel_t *)c;
    tui_node_t *sheet = ov_sheet("omp.overlay.jobs", NULL), *root = msg_node(sheet, "col", NULL, NULL);
    tui_node_set_str(sheet, "size", "lg");
    tui_node_set_str(sheet, "aria", "Background jobs");
    ov_handle(sheet, c, on_event);
    if (!p->selected) {
        tui_node_t *empty = msg_node(root, "col", "empty", "omp.jobs.empty");
        tui_node_set_str(empty, "align", "center");
        tui_node_set_str(msg_node(empty, "icon", NULL, NULL), "name", "jobs");
        msg_text(empty, NULL, "omp.jobs.empty.title", "No background jobs");
        tui_node_t *note = msg_text(empty, NULL, "omp.jobs.empty.note", "Commands and subagent tasks started in the background show up here while they run.");
        tui_node_set_str(note, "wrap", "word");
        return sheet;
    }
    tui_node_t *bar = msg_node(root, "row", "bar", "omp.jobs.bar"), *icon = msg_node(bar, "icon", NULL, "omp.jobs.prefix"), *tabs = msg_node(bar, "tabs", "tabs", "omp.jobs.tabs");
    tui_node_set_str(bar, "align", "center");
    tui_node_set_str(icon, "name", "jobs");
    tui_node_set_str(icon, "title", "Background jobs");
    json_t *items = json_arr();
    for (size_t i = 0; i < p->rows.n; i++)
        if (p->rows.v[i].job) json_push(items, tab(p, p->rows.v[i].job));
    tui_node_set_str(tabs, "aria", "Jobs");
    tui_node_set_str(tabs, "active", p->selected);
    tui_node_set(tabs, "items", items);
    job_detail(root, p, find(p, p->selected));
    return sheet;
}

/* the clock draws again: output and process ids change without an event */
static uint64_t version(tui_component_t *c, int width) {
    UNUSED(width);
    jobs_panel_t *p = (jobs_panel_t *)c;
    dock_clock(p->u, &p->clock, true, REFRESH_MS);
    if (now_ms() - p->at >= REFRESH_MS) load(p);
    return p->rev;
}

static bool on_key(tui_component_t *c, const tui_key_t *k) {
    jobs_panel_t *p = (jobs_panel_t *)c;
    if (tui_kb(k, "tui.select.cancel")) ui_close_sheet(p->u); /* destroys p */
    else if (tui_key_matches(k, "left") || tui_kb(k, "tui.select.up")) move(p, -1);
    else if (tui_key_matches(k, "right") || tui_kb(k, "tui.select.down")) move(p, 1);
    else if (tui_key_matches(k, "x")) cancel(p, p->selected);
    return true;
}

static void destroy(tui_component_t *c) {
    jobs_panel_t *p = (jobs_panel_t *)c;
    dock_clock(p->u, &p->clock, false, 0);
    vec_free(&p->rows);
    json_free(p->tree), json_free(p->held), json_free(p->detail);
    free(p->selected), free(p->pin);
    free(p);
}

static void render(tui_component_t *c, int width, strvec_t *out) { UNUSED(c), UNUSED(width), UNUSED(out); }

static const tui_component_vt VT = {"jobs-panel", render, on_key, NULL, destroy};

void ui_jobs_sheet(ui_t *u, const char *selected) {
    if (!u->app->env || !u->app->env->jobs) {
        add_notice(u, "warning", "Async background jobs are unavailable in this session.");
        return;
    }
    jobs_panel_t *p = xcalloc(1, sizeof *p);
    tui_component_init(&p->base, &VT);
    p->base.describe = describe;
    p->base.version = version;
    p->u = u;
    p->selected = selected ? xstrdup(selected) : NULL;
    load(p);
    ui_show_sheet(u, &p->base);
}
