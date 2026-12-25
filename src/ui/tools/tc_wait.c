/* tc_wait.c - wait (port of omp ui/tools/wait.tsx, the tiles of ui/tools/jobs/widget.tsx, the run box of ui/tools/run.tsx and
 * ui/styles/tools/wait.ts): the jobs as one wrapping row of tiles and a row per agent outside job control; a click on a settled
 * job's tile shows its output under them, a click on a task or an agent opens its chat. The look draws a completion log while
 * collapsed and a tree of every job when expanded, from the snapshot in `term.wait`. Live job widgets are not ported. */
#include "tools/jobtext.h"
#include "tui/ansi.h"
#include "ui/tools/tc_common.h"

/* tiles a card shows before it counts the rest; lines of a job's output before its "N more lines" button */
#define TILES_SHOWN 9
#define CONSOLE_PREVIEW_LINES 10
#define STAGE_WIDTH 120 /* cells of a stage a tile shows */

static tc_status_t status_icon(const char *st) {
    return str_eq(st, "completed") ? TC_ST_SUCCESS : str_eq(st, "failed") ? TC_ST_ERROR : str_eq(st, "cancelled") ? TC_ST_ABORTED : TC_ST_RUNNING;
}

static tui_tc_t status_color(const char *st) {
    return str_eq(st, "completed") ? TUI_TC_SUCCESS : str_eq(st, "failed") ? TUI_TC_ERROR : str_eq(st, "cancelled") ? TUI_TC_WARNING
                                                                                                                 : TUI_TC_ACCENT;
}

static int status_order(const char *st) {
    return str_eq(st, "running") ? 0 : str_eq(st, "failed") ? 1 : str_eq(st, "cancelled") ? 2 : 3;
}

static int cmp_job(const void *a, const void *b) {
    const json_t *x = *(const json_t *const *)a, *y = *(const json_t *const *)b;
    int d = status_order(json_get_str(x, "status")) - status_order(json_get_str(y, "status"));
    if (d) return d;
    double dx = json_get_num(x, "durationMs", 0), dy = json_get_num(y, "durationMs", 0);
    return dx < dy ? 1 : dx > dy ? -1 : 0;
}

/* running first, then failed, cancelled, done; longest first within each (owned array) */
static const json_t **sorted_jobs(const json_t *jobs) {
    size_t n = json_len(jobs);
    const json_t **v = xcalloc(n + 1, sizeof *v);
    for (size_t i = 0; i < n; i++) v[i] = json_at(jobs, i);
    xqsort(v, n, sizeof *v, cmp_job);
    return v;
}

static char *one_line(const char *s) {
    char *t = tc_replace_tabs(s ? s : "");
    for (char *p = t; *p; p++)
        if (*p == '\n' || *p == '\r' || *p == ' ' || *p == '\t') *p = ' ';
    char *f = str_trim(t);
    free(t);
    /* collapse runs */
    sb_t b = SB_INIT;
    bool sp = false;
    for (char *p = f; *p; p++) {
        if (*p == ' ') {
            if (!sp) sb_putc(&b, ' ');
            sp = true;
        } else sb_putc(&b, *p), sp = false;
    }
    free(f);
    return sb_detach(&b);
}

static char *first_line_of(const char *s) {
    const char *p = s ? s : "";
    size_t n = strcspn(p, "\r\n");
    char *l = xstrndup(p, n);
    char *t = tc_replace_tabs(l);
    free(l);
    char *r = str_trim(t);
    free(t);
    return r;
}

/* stripTaskResultEnvelope: the <output>/<preview> body of a <task-result> */
static char *strip_envelope(const char *text) {
    if (!str_starts(text, "<task-result")) return xstrdup(text);
    static const char *const TAGS[] = {"output", "preview"};
    for (size_t k = 0; k < 2; k++) {
        char open[16], close[16];
        snprintf(open, sizeof open, "<%s", TAGS[k]);
        snprintf(close, sizeof close, "</%s>", TAGS[k]);
        const char *o = strstr(text, open);
        if (!o) continue;
        const char *gt = strchr(o, '>');
        const char *c = gt ? strstr(gt, close) : NULL;
        if (!c) continue;
        const char *s = gt + 1;
        if (*s == '\n') s++;
        size_t n = (size_t)(c - s);
        if (n && s[n - 1] == '\n') n--;
        char *body = xstrndup(s, n);
        char *t = str_trim(body);
        free(body);
        if (*t) return t;
        free(t);
    }
    return xstrdup(text);
}

static char *job_label(const json_t *j) {
    const char *st = json_get_str(j, "stage");
    if (str_eq(json_get_str(j, "type"), "task") && str_eq(json_get_str(j, "status"), "running") && st) {
        char *t = str_trim(st);
        if (*t) return t;
        free(t);
    }
    return job_display_label(json_get_str(j, "intent"), json_get_str(j, "label"));
}

/* notifySourceLabel */
static const char *notify_source_label(const json_t *report) {
    return str_eq(json_get_str(report, "type"), "service") ? "Supervised process output" : "Background job output";
}

/* runRows: a wait run's job output, per job or service a head over its latest lines (all of them expanded) */
static void run_rows(const json_t *run, bool expanded, int width, strvec_t *out) {
    const json_t *r;
    json_arr_foreach(json_get_arr(run, "reports"), i, r) {
        const json_t *lines = json_get_arr(r, "lines");
        size_t nl = json_len(lines), total = nl + (size_t)json_get_int(r, "omitted", 0);
        char *icon = tc_status_icon(TC_ST_INFO, -1);
        char *src = xasprintf("%s %s", notify_source_label(r), json_get_str(r, "id") ? json_get_str(r, "id") : "");
        char *cnt = tc_format_count("line", (int64_t)total), *tally = xasprintf("(%s)", cnt);
        char *a = tc_fg(TUI_TC_ACCENT, src), *d = tc_fg(TUI_TC_DIM, tally);
        char *head = xasprintf("%s %s %s", icon, a, d);
        strvec_push_own(out, tui_truncate_to_width(head, width, NULL));
        size_t from = expanded || nl <= 10 ? 0 : nl - 10; /* PREVIEW_LIMITS.OUTPUT_EXPANDED */
        if (total > nl - from) {
            char *more = tc_format_count("more line", (int64_t)(total - (nl - from)));
            char *m = xasprintf("\xe2\x80\xa6 %s", more), *mm = tc_fg(TUI_TC_DIM, m), *row = xasprintf("   %s", mm);
            strvec_push_own(out, tui_truncate_to_width(row, width, NULL));
            free(row), free(mm), free(m), free(more);
        }
        for (size_t k = from; k < nl; k++) {
            char *t = tc_replace_tabs(json_sv(json_at(lines, k)) ? json_sv(json_at(lines, k)) : "");
            char *dt = tc_fg(TUI_TC_DIM, t), *row = xasprintf("   %s", dt);
            strvec_push_own(out, tui_truncate_to_width(row, width, NULL));
            free(row), free(dt), free(t);
        }
        if (json_get_bool(r, "stopped", false)) {
            char *w = tc_fg(TUI_TC_WARNING, "Matched too often: notify is off for it"), *row = xasprintf("   %s", w);
            strvec_push_own(out, tui_truncate_to_width(row, width, NULL));
            free(row), free(w);
        }
        free(head), free(d), free(a), free(tally), free(cnt), free(src), free(icon);
    }
}

/* `waiting on 2 of 5 jobs`, `5 jobs settled`, `2 running agents — no jobs` */
static char *wait_title(size_t jobs, size_t running, size_t agents) {
    const char *noun = jobs == 1 ? "job" : "jobs";
    if (!jobs) return xasprintf("%zu running agent%s \xe2\x80\x94 no jobs", agents, agents == 1 ? "" : "s");
    if (!running) return xasprintf("%zu %s settled", jobs, noun);
    return running == jobs ? xasprintf("waiting on %zu %s", jobs, noun) : xasprintf("waiting on %zu of %zu %s", running, jobs, noun);
}

/* ---------- the presenter ---------- */

static bool job_is(const json_t *job, const char *status) { return str_eq(json_get_str(job, "status"), status); }
static bool is_task(const json_t *job) { return str_eq(json_get_str(job, "type"), "task"); }

/* text on one plain line */
static char *plain_line(const char *s) {
    char *t = pt_sanitize(s ? s : ""), *l = one_line(t);
    free(t);
    return l;
}

/* tileTitle: a task's name; any other job's label, its first line, else its id */
static char *tile_title(const json_t *job) {
    if (!is_task(job)) {
        char *label = job_display_label(json_get_str(job, "intent"), json_get_str(job, "label"));
        label[strcspn(label, "\r\n")] = 0;
        char *t = plain_line(label);
        free(label);
        if (*t) return t;
        free(t);
    }
    return plain_line(json_get_str(job, "id"));
}

static tui_node_t *one_row(const char *role, json_t *spans) {
    tui_node_t *n = tc_spans_role(role, spans, "none");
    tui_node_set_str(n, "truncate", "end");
    return n;
}

/* a clock that runs on, or stands still at `ms` */
static tui_node_t *clock_node(int64_t ms, bool live) {
    tui_node_t *n = tui_node_new("elapsed");
    tui_node_set_int(n, "age", ms);
    if (!live) tui_node_set_int(n, "stopped", ms);
    tui_node_set_str(n, "format", "short");
    return n;
}

/* `act` on a click, and what it does */
static void set_click(tui_node_t *n, char *act, const char *title) {
    json_t *actions = json_obj();
    json_set(actions, "click", json_str_own(act));
    tui_node_set(n, "actions", actions);
    tui_node_set_str(n, "title", title);
}

/* A job as its tile: status dot, name, id and clock, then what it is doing. A task's opens its chat, a settled job's shows its
 * output (a running one's is not known here, so its tile takes no click). */
static tui_node_t *job_tile(const json_t *job, bool live, bool open) {
    static const char *const LOOK[][3] = {{"running", "accent", "\xe2\x97\x8f"}, {"completed", "success", "\xe2\x9c\x93"},
                                          {"failed", "error", "\xe2\x9c\x95"}, {"cancelled", "warning", "\xe2\x96\xa0"}};
    size_t k = 0;
    for (size_t i = 0; i < ARRAY_LEN(LOOK); i++)
        if (job_is(job, LOOK[i][0])) k = i;
    bool running = k == 0, pulse = live && running;
    char *title = tile_title(job), *id = plain_line(json_get_str(job, "id")), *stage = plain_line(json_get_str(job, "stage"));
    int64_t exit = json_get_int(job, "exitCode", 0);
    tui_node_t *tile = tui_node_new("col"), *head = tui_node_new("row"), *name = one_row("omp.job.tile.title", tc_spans(title, NULL));
    json_t *dot = tc_spans(LOOK[k][2], LOOK[k][1]);
    tui_node_set_key(tile, json_get_str(job, "id"));
    tui_node_set_str(tile, "role", "omp.job.tile");
    tui_node_set_str(tile, "tone", LOOK[k][1]);
    tui_node_set_str(tile, "gap", "xs");
    if (is_task(job)) set_click(tile, xasprintf("fleet.open=%s", json_get_str(job, "id")), "Open its chat");
    else if (!running) set_click(tile, xasprintf("job.output=%s", json_get_str(job, "id")), open ? "Hide its output" : "Show its output");
    if (open) tui_node_set_str(tile, "mark", "pick");
    if (pulse) json_set_str(json_at(dot, 0), "fx", "pulse");
    tui_node_set_key(head, "head");
    tui_node_set_str(head, "role", "omp.job.tile.head");
    tui_node_set_str(head, "gap", "xs");
    tui_node_set_str(head, "align", "center");
    tui_node_set_int(name, "grow", 1);
    tui_node_add(head, tc_spans_role("omp.job.tile.dot", dot, "none"));
    tui_node_add(head, name);
    if (!str_eq(id, title)) tui_node_add(head, tc_spans_role("omp.job.tile.id", tc_spans(id, "dim"), "none"));
    tui_node_t *clock = clock_node(MAX(0, json_get_int(job, "durationMs", 0)), pulse);
    tui_node_set_key(clock, "clock");
    tui_node_add(head, clock);
    tui_node_add(tile, head);
    if (*stage || exit) {
        json_t *spans = json_arr();
        char *code = xasprintf("exit %lld", (long long)exit), *shown = tui_truncate_to_width(stage, STAGE_WIDTH, NULL);
        if (exit) json_push(spans, tc_span(code, "error"));
        if (exit && *stage) json_push(spans, tc_span(" \xc2\xb7 ", "dim"));
        if (*stage) json_push(spans, tc_span(shown, NULL));
        tui_node_t *lead = tc_spans_role("omp.job.tile.lead", spans, "word");
        tui_node_set_key(lead, "note-0");
        tui_node_add(tile, lead);
        free(shown), free(code);
    }
    free(stage), free(id), free(title);
    return tile;
}

/* a run's output: it follows its tail, folded to the last lines */
static tui_node_t *run_output(const char *text) {
    tui_node_t *n = tc_text_node("ansi", text);
    tui_node_set_key(n, "output");
    tui_node_set_str(n, "role", "omp.wait.output");
    tui_node_set_bool(n, "follow", true);
    tui_node_set(n, "preview", tc_preview_lines(CONSOLE_PREVIEW_LINES));
    return n;
}

static tui_node_t *run_box(char *key, const char *tone) {
    tui_node_t *box = tui_node_new("col");
    tui_node_set_key(box, key);
    tui_node_set_str(box, "role", "omp.run");
    tui_node_set_str(box, "gap", "none");
    if (tone) tui_node_set_str(box, "tone", tone);
    free(key);
    return box;
}

/* a run's foot: its state, the time it took and the job's id */
static tui_node_t *run_foot(const json_t *job, bool cancelled) {
    int64_t exit = json_get_int(job, "exitCode", 0);
    bool failed = job_is(job, "failed");
    char *code = xasprintf("exit %lld", (long long)exit);
    tui_node_t *foot = tui_node_new("row"), *clock = clock_node(MAX(0, json_get_int(job, "durationMs", 0)), false);
    tui_node_t *state = tc_spans_role("omp.run.state", tc_spans(failed ? exit ? code : "Failed" : cancelled ? "Cancelled" : "Done", NULL), NULL);
    tui_node_t *facts = tc_spans_role("omp.run.facts", tc_spans(json_get_str(job, "id"), "muted"), "word");
    tui_node_set_key(foot, "foot");
    tui_node_set_str(foot, "role", "omp.run.foot");
    tui_node_set_str(foot, "gap", "sm");
    tui_node_set_str(foot, "align", "center");
    tui_node_set_key(state, "state");
    tui_node_set_str(state, "tone", failed ? "error" : cancelled ? "muted" : "success");
    tui_node_set_key(clock, "time");
    tui_node_set_str(clock, "role", "omp.run.time");
    tui_node_set_key(facts, "facts");
    tui_node_add(foot, state);
    tui_node_add(foot, clock);
    tui_node_add(foot, facts);
    free(code);
    return foot;
}

/* a job's output in a run box; opened from a tile it also names how the job ended */
static tui_node_t *job_console(const json_t *job, bool live, bool tiled) {
    const char *text = json_get_str(job, "resultText") ? json_get_str(job, "resultText") : json_get_str(job, "errorText");
    char *output = tc_trim_end(text ? text : "");
    bool running = job_is(job, "running");
    tui_node_t *box = run_box(xasprintf("console:%s", json_get_str(job, "id")), job_is(job, "failed") ? "error" : NULL);
    tui_node_add(box, *output ? run_output(output) : tc_spans_node(tc_spans(running ? "No output yet" : "(no output)", "muted"), "word"));
    if (tiled) tui_node_add(box, run_foot(job, job_is(job, "cancelled") || (running && !live)));
    free(output);
    return box;
}

static tui_node_t *agent_line(const json_t *agent, bool live) {
    const char *id = json_get_str(agent, "id"), *activity = json_get_str(agent, "activity"), *parent = json_get_str(agent, "parentId");
    bool turning = json_get_bool(agent, "live", false);
    tui_node_t *row = tui_node_new("row"), *badge = tui_node_new("badge");
    json_t *spans = tc_spans(id, "muted");
    if (activity && *activity) {
        char *a = tc_clean_text(activity), *t = xasprintf(" %s", a);
        json_push(spans, tc_span(t, "toolOutput"));
        free(t), free(a);
    }
    if (parent && *parent) {
        char *t = xasprintf(" \xe2\x86\x90 %s", parent);
        json_push(spans, tc_span(t, "dim"));
        free(t);
    }
    char *key = xasprintf("agent:%s", id ? id : "");
    tui_node_t *text = tc_spans_node(spans, NULL);
    tui_node_set_key(row, key);
    tui_node_set_str(row, "role", "omp.wait.agent");
    tui_node_set_str(row, "gap", "sm");
    set_click(row, xasprintf("fleet.open=%s", id ? id : ""), "Open its chat");
    tui_node_set_str(badge, "text", turning ? "agent" : "agent \xc2\xb7 no turn");
    tui_node_set_str(badge, "tone", turning ? "accent" : "warning");
    tui_node_set_str(text, "truncate", "end");
    tui_node_set_int(text, "grow", 1);
    tui_node_add(row, badge);
    tui_node_add(row, text);
    tui_node_add(row, clock_node(MAX(0, json_get_int(agent, "ageMs", 0)), turning && live));
    free(key);
    return row;
}

static void jobs_view(const tc_call_t *c, const json_t *jobs, const json_t *agents, tc_view_t *v) {
    size_t nj = json_len(jobs), na = json_len(agents), counts[4] = {0};
    bool live = c->partial && !c->sealed;
    const json_t *x;
    json_arr_foreach(jobs, i, x) counts[status_order(json_get_str(x, "status"))]++;
    size_t running = counts[0], failed = counts[1], cancelled = counts[2], done = counts[3];
    v->tone = failed ? "warning" : running || na ? "info" : "success";
    v->inline_ = 0;
    v->folded = live; /* the jobs lines already show these jobs live */
    if (nj == 1 && !na && !is_task(json_at(jobs, 0))) {
        /* a lone command lends its name to the card and its output to the body */
        v->label = json_str_own(tile_title(json_at(jobs, 0)));
        v->preview = json_str("none");
        tc_view_add(v, job_console(json_at(jobs, 0), live, false));
        return;
    }
    static const char *const WORDS[][2] = {{"done", "success"}, {"failed", "error"}, {"cancelled", "warning"}};
    const size_t tally[] = {done, failed, cancelled};
    char *title = wait_title(nj, running, na);
    v->label = tc_spans(title, "toolTitle strong");
    free(title);
    for (size_t i = 0; i < 3; i++) {
        if (!tally[i]) continue;
        char *t = xasprintf(" %zu %s", tally[i], WORDS[i][0]);
        json_push(v->label, tc_span(t, WORDS[i][1]));
        free(t);
    }
    v->preview = json_str("children"); /* the tiles are what a wait shows: a clamp by lines would cut them */
    const json_t **sorted = sorted_jobs(jobs), *open = NULL;
    if (nj) {
        tui_node_t *tiles = tui_node_new("row");
        tui_node_set_key(tiles, "tiles");
        tui_node_set_str(tiles, "role", "omp.job.tiles");
        tui_node_set_str(tiles, "gap", "none");
        tui_node_set_bool(tiles, "wrap", true);
        for (size_t i = 0; i < nj && i < TILES_SHOWN; i++) {
            bool picked = c->open_job && str_eq(json_get_str(sorted[i], "id"), c->open_job) && !is_task(sorted[i]);
            if (picked) open = sorted[i];
            tui_node_add(tiles, job_tile(sorted[i], live, picked));
        }
        tc_view_add(v, tiles);
    }
    free(sorted);
    if (open) tc_view_add(v, job_console(open, live, true));
    if (nj > TILES_SHOWN) {
        size_t rest = nj - TILES_SHOWN;
        char *t = xasprintf("+%zu more %s \xc2\xb7 /jobs", rest, rest == 1 ? "job" : "jobs");
        tc_view_add(v, tc_spans_role("omp.wait.more", tc_spans(t, "dim"), NULL));
        free(t);
    }
    json_arr_foreach(agents, i, x) tc_view_add(v, agent_line(x, live));
}

static json_t *wait_facts(tc_view_t *v, const char *kind) {
    json_t *w = json_obj();
    json_set_str(w, "kind", kind);
    json_set(tc_view_term(v), "wait", w);
    return w;
}

static void result_view(const tc_call_t *c, tc_view_t *v) {
    const json_t *d = c->details, *jobs = json_get_arr(d, "jobs"), *agents = json_get_arr(d, "agents"), *messages = json_get_arr(d, "waited"), *m;
    if (json_get_bool(d, "interrupted", false) && !c->is_error) {
        /* the job output that cut the wait short is the card's own: no "interrupted by message" */
        bool reports = json_len(json_get_arr(c->run, "reports")) > 0;
        v->label = tc_spans("Wait", "toolTitle strong");
        v->tone = "info";
        if (!reports) {
            json_push(v->label, tc_span(" ", NULL));
            json_push(v->label, tc_span("interrupted by message", "muted"));
        }
        wait_facts(v, reports ? "run" : "interrupted");
        return;
    }
    if (json_len(messages)) { /* sessions written before messages arrived on their own */
        v->label = tc_spans("Wait", "toolTitle strong");
        v->inline_ = 0;
        json_arr_foreach(messages, i, m)
            tc_view_add(v, tc_irc_card(json_get_str(m, "from"), json_get_str(m, "body"), json_get_int(m, "ts", 0), json_get_str(m, "replyTo") != NULL, NULL, c->expanded));
        tc_set_copy(wait_facts(v, "messages"), "messages", messages);
        return;
    }
    char *text = tc_result_text(c->content), *first = tc_text_of(c->content);
    if (!json_len(jobs) && !json_len(agents)) {
        const char *none = "No jobs to process";
        v->label = tc_spans("Wait", "toolTitle strong");
        if (c->is_error) {
            v->tone = "error";
            v->inline_ = 0;
            tc_view_add(v, tc_error_node(text));
        } else if (json_get_bool(d, "expired", false)) v->expired = true; /* the struck icon says so */
        else {
            v->tone = "warning";
            v->inline_ = 0;
            char *clean = tc_clean_text(*text ? text : none);
            tc_view_add(v, tc_spans_node(tc_spans(clean, "dim"), NULL));
            free(clean);
        }
        json_set_str(wait_facts(v, "empty"), "text", *first ? first : none);
    } else {
        if (c->is_error) {
            v->label = tc_spans("Wait", "toolTitle strong");
            v->tone = "error";
            v->inline_ = 0;
            tc_view_add(v, tc_error_node(text));
        } else jobs_view(c, jobs, agents, v);
        json_t *w = wait_facts(v, "jobs");
        tc_set_copy(w, "jobs", jobs);
        tc_set_copy(w, "agents", agents);
    }
    free(first), free(text);
}

/* one job's or service's output in a wait run: its latest lines over the source and count */
static tui_node_t *run_report(const json_t *report) {
    const char *id = json_get_str(report, "id") ? json_get_str(report, "id") : "";
    const json_t *lines = json_get_arr(report, "lines");
    char *count = tc_format_count("line", (int64_t)json_len(lines) + json_get_int(report, "omitted", 0));
    char *head = xasprintf("%s \xc2\xb7 %s \xc2\xb7 %s", notify_source_label(report), id, count);
    strvec_t all = {0};
    tc_json_lines(lines, &all);
    char *output = strvec_join(&all, "\n");
    tui_node_t *box = run_box(xasprintf("notify:%s:%s", json_get_str(report, "type") ? json_get_str(report, "type") : "", id), NULL);
    tui_node_add(box, tc_spans_role("omp.wait.notify", tc_spans(head, "muted"), NULL));
    tui_node_add(box, run_output(output));
    if (json_get_bool(report, "stopped", false)) tui_node_add(box, tc_spans_node(tc_spans("Matched too often: notify is off for it", "warning"), "word"));
    strvec_free(&all);
    free(output), free(head), free(count);
    return box;
}

/* withRun: the card stands for a wait run: its waits counted in the head, the jobs' output leading its body */
static void add_run(const tc_call_t *c, tc_view_t *v) {
    const json_t *reports = json_get_arr(c->run, "reports"), *r;
    int64_t waits = json_get_int(c->run, "waits", 1);
    tc_set_copy(tc_view_term(v), "run", c->run);
    if (waits > 1) {
        char *n = tc_format_count("wait", waits), *t = xasprintf(" \xc2\xb7 %s", n);
        if (json_is_str(v->label)) {
            json_t *spans = tc_spans(json_sv(v->label), NULL);
            json_free(v->label);
            v->label = spans;
        }
        json_push(v->label, tc_span(t, "muted"));
        free(t), free(n);
    }
    if (!json_len(reports)) return;
    if (!json_is_str(v->preview) || !str_eq(json_sv(v->preview), "none")) {
        json_free(v->preview);
        v->preview = json_str("children");
        v->inline_ = 0;
        v->folded = false;
    }
    size_t old = v->body.n;
    json_arr_foreach(reports, i, r) tc_view_add(v, run_report(r));
    /* the reports lead */
    size_t added = v->body.n - old;
    tui_node_t **tmp = xcalloc(old + 1, sizeof *tmp);
    memcpy(tmp, v->body.v, old * sizeof *tmp);
    memmove(v->body.v, v->body.v + old, added * sizeof *tmp);
    memcpy(v->body.v + added, tmp, old * sizeof *tmp);
    free(tmp);
}

static bool wait_present(const tc_call_t *c, tc_view_t *v) {
    json_set_str(tc_view_term(v), "look", "wait");
    if (c->has_result) result_view(c, v);
    else v->label = tc_spans("Wait", "toolTitle strong");
    if (c->run) add_run(c, v);
    return true;
}

/* ---------- the look ---------- */

/* the head row `Wait` with its meta and the run's wait count, then the run's output */
static void wait_head(tc_status_t icon, const char *meta, const json_t *run, int width, strvec_t *out) {
    char *waits = NULL;
    const char *m[2];
    size_t nm = 0;
    if (meta) m[nm++] = meta;
    if (json_get_int(run, "waits", 1) > 1) {
        char *t = tc_format_count("wait", json_get_int(run, "waits", 1));
        waits = tc_fg(TUI_TC_MUTED, t);
        free(t);
        m[nm++] = waits;
    }
    tc_status_line_t sl = {.icon = icon, .spinner = -1, .title = "Wait", .title_slot = -1, .meta = m, .nmeta = nm};
    char *h = tc_status_line(&sl);
    strvec_push_own(out, tui_truncate_to_width(h, width, NULL));
    free(h);
    free(waits);
}

static void wait_paint(tui_node_t *node, tui_paint_t *cx, tui_block_t *block) {
    tc_facts_t look = tc_facts(node, cx);
    const json_t *wait = tc_look_term(node, "wait"), *run = tc_look_term(node, "run");
    const char *kind = json_get_str(wait, "kind");
    strvec_t *out = &block->rows;
    int width = look.width;
    if (str_eq(kind, "messages")) {
        tc_irc_rows(json_get(wait, "messages"), look.expanded, width, out);
        return;
    }
    if (!str_eq(kind, "jobs")) {
        bool interrupted = str_eq(kind, "interrupted");
        wait_head(!kind ? TC_ST_PENDING : interrupted || str_eq(kind, "run") ? TC_ST_INFO : TC_ST_WARNING, interrupted ? "interrupted by message" : NULL,
                  run, width, out);
        if (!interrupted) run_rows(run, look.expanded, width, out);
        if (str_eq(kind, "empty")) {
            char *e = tc_empty_message(json_get_str(wait, "text"));
            strvec_push(out, pt_cut(cx, e, width, NULL));
            free(e);
        }
        return;
    }
    const json_t *jobs = json_get(wait, "jobs"), *agents = json_get(wait, "agents");
    size_t nj = json_len(jobs), na = json_len(agents);
    size_t done = 0, failed = 0, cancelled = 0, running = 0;
    for (size_t i = 0; i < nj; i++) {
        const char *s = json_get_str(json_at(jobs, i), "status");
        if (str_eq(s, "completed")) done++;
        else if (str_eq(s, "failed")) failed++;
        else if (str_eq(s, "cancelled")) cancelled++;
        else running++;
    }
    strvec_t meta = {0};
    char buf[64];
    if (done) snprintf(buf, sizeof buf, "%zu done", done), strvec_push_own(&meta, tc_fg(TUI_TC_SUCCESS, buf));
    if (failed) snprintf(buf, sizeof buf, "%zu failed", failed), strvec_push_own(&meta, tc_fg(TUI_TC_ERROR, buf));
    if (cancelled) snprintf(buf, sizeof buf, "%zu cancelled", cancelled), strvec_push_own(&meta, tc_fg(TUI_TC_WARNING, buf));
    if (na && nj) snprintf(buf, sizeof buf, "%zu agent%s", na, na == 1 ? "" : "s"), strvec_push_own(&meta, tc_fg(TUI_TC_ACCENT, buf));
    if (json_get_int(run, "waits", 1) > 1) {
        char *t = tc_format_count("wait", json_get_int(run, "waits", 1));
        strvec_push_own(&meta, tc_fg(TUI_TC_MUTED, t));
        free(t);
    }
    char *desc = wait_title(nj, running, na);
    tc_status_line_t sl = {.icon = failed ? TC_ST_WARNING : (running || na) ? TC_ST_INFO : TC_ST_SUCCESS, .spinner = -1,
                           .title = desc, .title_slot = -1, .meta = (const char *const *)meta.v, .nmeta = meta.n};
    char *header = tc_status_line(&sl);
    const json_t **sorted = sorted_jobs(jobs);
    strvec_t all = {0};
    const char *dot = tc_sym("sep.dot");
    bool compact = !look.expanded && nj > 0;
    if (compact) {
        size_t nsettled = 0;
        for (size_t i = 0; i < nj; i++)
            if (!str_eq(json_get_str(sorted[i], "status"), "running")) nsettled++;
        if (!nsettled) strvec_push(&all, header);
        char *dic = tc_status_icon(TC_ST_SUCCESS, -1);
        int indent_w = tui_visible_width(dic) + 1;
        free(dic);
        size_t shown = 0;
        for (size_t i = 0; i < nj && shown < 8; i++) {
            const json_t *j = sorted[i];
            const char *st = json_get_str(j, "status");
            if (str_eq(st, "running")) continue;
            shown++;
            char *icon = tc_status_icon(status_icon(st), -1);
            const char *word = str_eq(st, "completed") ? "done" : st;
            sb_t oc = SB_INIT;
            char *w = tc_fg(status_color(st), word);
            sb_appendf(&oc, " %s", w);
            free(w);
            if (json_get(j, "exitCode") && json_get_int(j, "exitCode", 0) != 0) {
                char e[32];
                snprintf(e, sizeof e, "exit %lld", (long long)json_get_int(j, "exitCode", 0));
                char *ec = tc_fg(TUI_TC_ERROR, e);
                sb_appendf(&oc, "%s%s", dot, ec);
                free(ec);
            }
            char *du = fmt_duration(json_get_int(j, "durationMs", 0));
            char *dd = tc_fg(TUI_TC_DIM, du);
            sb_appendf(&oc, "%s%s", dot, dd);
            char *pre = xasprintf("%s ", icon);
            char *idf = one_line(json_get_str(j, "id"));
            char *id = tui_truncate_to_width(idf, MAX(1, width - tui_visible_width(pre) - tui_visible_width(sb_cstr(&oc))), NULL);
            char *ida = tc_fg(TUI_TC_ACCENT, id);
            sb_t line = SB_INIT;
            sb_appendf(&line, "%s%s%s", pre, ida, sb_cstr(&oc));
            char *lab0 = job_label(j);
            char *lab = first_line_of(lab0);
            int budget = width - tui_visible_width(sb_cstr(&line)) - 2;
            if (*lab && !str_eq(lab, json_get_str(j, "id")) && budget >= 8) {
                char *lt = tui_truncate_to_width(lab, budget, NULL);
                char *lm = tc_fg(TUI_TC_MUTED, lt);
                sb_appendf(&line, "  %s", lm);
                free(lm);
                free(lt);
            }
            strvec_push_own(&all, sb_detach(&line));
            if (str_eq(st, "failed")) {
                const char *et = json_get_str(j, "errorText");
                const char *p = et ? et : "";
                char *reason = NULL;
                while (*p && !reason) {
                    size_t n = strcspn(p, "\r\n");
                    char *l = xstrndup(p, n);
                    char *t = str_trim(l);
                    free(l);
                    if (*t) reason = t;
                    else free(t);
                    p += n;
                    while (*p == '\r' || *p == '\n') p++;
                }
                if (reason) {
                    char *rt = tc_replace_tabs(reason);
                    char *rr = tui_truncate_to_width(rt, MAX(1, width - indent_w), NULL);
                    char *re = tc_fg(TUI_TC_ERROR, rr);
                    strvec_push_own(&all, xasprintf("%*s%s", indent_w, "", re));
                    free(re);
                    free(rr);
                    free(rt);
                    free(reason);
                }
            }
            free(lab);
            free(lab0);
            free(ida);
            free(id);
            free(idf);
            free(pre);
            free(dd);
            free(du);
            sb_free(&oc);
            free(icon);
        }
        if (nsettled > 8) {
            char t[64];
            snprintf(t, sizeof t, "\xe2\x80\xa6 %zu more settled", nsettled - 8);
            char *dm = tc_fg(TUI_TC_DIM, t);
            strvec_push_own(&all, xasprintf("%*s%s", indent_w, "", dm));
            free(dm);
        }
        if (running && nsettled) {
            char t[64];
            snprintf(t, sizeof t, "%zu still running", running);
            char *dm = tc_fg(TUI_TC_DIM, t);
            strvec_push_own(&all, xasprintf("%*s%s", indent_w, "", dm));
            free(dm);
        }
    } else {
        strvec_push(&all, header);
        strvec_t items = {0};
        int row_w = MAX(0, width - 3);
        for (size_t i = 0; i < nj; i++) {
            const json_t *j = sorted[i];
            const char *st = json_get_str(j, "status");
            char *ic = tc_status_icon(status_icon(st), -1);
            sb_t icon = SB_INIT;
            sb_append(&icon, ic);
            free(ic);
            if (json_get(j, "exitCode")) {
                int64_t ex = json_get_int(j, "exitCode", 0);
                char e[32];
                snprintf(e, sizeof e, "exit %lld", (long long)ex);
                char *ec = tc_fg(ex == 0 ? TUI_TC_MUTED : TUI_TC_ERROR, e);
                sb_appendf(&icon, "%s%s", dot, ec);
                free(ec);
            }
            char *tb0 = xasprintf("%s%s%s", tc_sym("format.bracketLeft"), json_get_str(j, "type") ? json_get_str(j, "type") : "job",
                                  tc_sym("format.bracketRight"));
            char *tb = tc_fg(status_color(st), tb0);
            char *du = fmt_duration(json_get_int(j, "durationMs", 0));
            char *dd = tc_fg(TUI_TC_DIM, du);
            char *suffix = xasprintf("%s%s", dot, dd);
            char *probe = xasprintf("%s %s %s", sb_cstr(&icon), tb, suffix);
            char *idf = one_line(json_get_str(j, "id"));
            char *id = tui_truncate_to_width(idf, MAX(0, row_w - tui_visible_width(probe)), NULL);
            char *lab0 = job_label(j);
            char *lab1 = first_line_of(*lab0 ? lab0 : "(no label)");
            char *lab = tui_truncate_to_width(lab1, 60, NULL);
            char *ho = tc_fg(TUI_TC_TOOL_OUTPUT, id);
            sb_t row = SB_INIT;
            sb_appendf(&row, "%s %s %s", sb_cstr(&icon), tb, ho);
            bool distinct = !str_eq(lab0, json_get_str(j, "id"));
            char *lo = tc_fg(TUI_TC_TOOL_OUTPUT, lab);
            char *probe2 = xasprintf("%s %s%s", sb_cstr(&row), lab, suffix);
            bool inl = distinct && tui_visible_width(probe2) <= row_w;
            if (inl) sb_appendf(&row, " %s", lo);
            sb_append(&row, suffix);
            sb_t item = SB_INIT;
            char *rt = tui_truncate_to_width(sb_cstr(&row), row_w, "");
            sb_append(&item, rt);
            free(rt);
            if (distinct && !inl) sb_appendf(&item, "\n  %s", lo);
            /* output preview: first lines of the result/error */
            const char *src = json_get_str(j, "errorText") && *json_get_str(j, "errorText") ? json_get_str(j, "errorText")
                                                                                              : json_get_str(j, "resultText");
            if (src && *src) {
                char *tr = str_trim(src);
                char *body = strip_envelope(tr);
                strvec_t pl = {0};
                tc_split_lines(body, &pl);
                int cw = MIN(80, MAX(0, row_w - 2));
                size_t lim = MIN(pl.n, (size_t)4);
                tui_tc_t tone = json_get_str(j, "errorText") ? TUI_TC_ERROR : TUI_TC_DIM;
                for (size_t k = 0; k < lim; k++) {
                    char *t1 = tc_replace_tabs(pl.v[k]);
                    char *t2 = tui_truncate_to_width(t1, cw, NULL);
                    char *t3 = tc_fg(tone, t2);
                    sb_appendf(&item, "\n  %s", t3);
                    free(t3);
                    free(t2);
                    free(t1);
                }
                strvec_free(&pl);
                free(body);
                free(tr);
            }
            strvec_push_own(&items, sb_detach(&item));
            sb_free(&row);
            free(probe2);
            free(lo);
            free(ho);
            free(lab);
            free(lab1);
            free(lab0);
            free(id);
            free(idf);
            free(probe);
            free(suffix);
            free(dd);
            free(du);
            free(tb);
            free(tb0);
            sb_free(&icon);
        }
        tc_tree_list(&items, look.expanded, 8, "job", &all);
        strvec_free(&items);
    }
    for (size_t i = 0; i < all.n; i++) {
        strvec_push_own(out, tui_truncate_to_width(all.v[i], width, NULL));
        if (i == 0) run_rows(run, look.expanded, width, out); /* the run's output under the head row */
    }
    strvec_free(&all);
    free(sorted);
    free(header);
    free(desc);
    strvec_free(&meta);
}

void tc_wait_init(void) {
    static const tc_presenter_t WAIT = {.present = wait_present, .inline_ = true};
    static const tc_look_t LOOK = {.paint = wait_paint, .margin = true};
    tc_presenter_define("wait", &WAIT);
    tc_look_define("wait", &LOOK);
}
