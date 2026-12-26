/* fleetthreads.c - agents and jobs unfolded in the transcript as threads (port of omp modes/fleet-threads.ts, and of AgentThreadNodes and
 * jobThreadButtons in ui/fleet/thread.tsx): `tray.thread` unfolds an agent at its row in the task card that spawned it, a background
 * job at its own card, with their live last steps and their actions; `agent.fold` folds them again. Tern only. */
#include "modes/interactive.h"
#include "modes/tray.h"
#include "tools/jobs.h"
#include "tools/outsink.h"
#include "ui/dock/dock.h"

#include "coding/agents.h"

#include <ctype.h>

#define OUT_LINES 4 /* THREAD_OUT_LINES */

typedef struct {
    char *ref;
    bool job;
    int64_t reveal; /* moves each time it is asked for: the terminal scrolls it into view */
} thread_t;

static VEC(thread_t) g_open;

static thread_t *find(const char *ref) {
    for (size_t i = 0; i < g_open.n; i++)
        if (str_eq(g_open.v[i].ref, ref)) return &g_open.v[i];
    return NULL;
}

/* ---------- the cards ---------- */

static bool lists_agent(const json_t *details, const char *id) {
    static const char *const LISTS[] = {"results", "progress"};
    const json_t *a;
    for (size_t i = 0; i < ARRAY_LEN(LISTS); i++)
        json_arr_foreach(json_get_arr(details, LISTS[i]), k, a) if (str_eq(json_get_str(a, "id"), id)) return true;
    return false;
}

/* The card `ref` unfolds at in the shown transcript: an agent's task card (its call's, else the last that lists it), or the first card
 * whose result started that job; NULL: none. */
static msgview_t *card_of(ui_t *u, const char *ref, bool job) {
    json_t *agent = job ? NULL : agents_get(ref);
    const char *call = json_get_str(agent, "parentToolCallId");
    msgview_t *found = NULL;
    for (size_t i = 0; i < tui_container_count(u->chat); i++) {
        msgview_t *v = toolcard_of(u->chat->children.v[i]);
        if (!v) continue;
        const json_t *details = toolcard_details(v);
        if (job) {
            if (!str_eq(json_get_str(json_get_obj(details, "async"), "jobId"), ref)) continue;
            found = v;
            break;
        }
        if (!str_eq(v->tool_name, "task")) continue;
        if (call && str_eq(v->tool_id, call)) {
            found = v;
            break;
        }
        if (lists_agent(details, ref)) found = v;
    }
    json_free(agent);
    return found;
}

static void redraw(ui_t *u, const thread_t *t) {
    msgview_t *v = card_of(u, t->ref, t->job);
    if (v) v->dirty = true;
    tui_request_render(u->tui);
}

bool fleet_thread_open(ui_t *u, const char *ref) {
    json_t *job = jobs_get(u->app->env->jobs, ref);
    const char *agent = job ? json_get_str(job, "agentId") : ref;
    msgview_t *v = card_of(u, agent ? agent : ref, !agent);
    if (v) {
        thread_t *t = find(agent ? agent : ref);
        if (!t) {
            vec_push(&g_open, ((thread_t){xstrdup(agent ? agent : ref), !agent, 0}));
            t = &vec_last(&g_open);
        }
        t->reveal++;
        toolcard_fold(v, false);
        redraw(u, t);
    }
    json_free(job);
    return v != NULL;
}

void fleet_thread_fold(ui_t *u, const char *ref) {
    thread_t *t = find(ref);
    if (!t) return;
    thread_t gone = *t;
    *t = vec_pop(&g_open);
    msgview_t *v = gone.job ? card_of(u, gone.ref, true) : NULL;
    if (v) toolcard_fold(v, true);
    redraw(u, &gone);
    free(gone.ref);
}

void fleet_threads_changed(ui_t *u) {
    for (size_t i = 0; i < g_open.n; i++) redraw(u, &g_open.v[i]);
}

void fleet_threads_free(void) {
    for (size_t i = 0; i < g_open.n; i++) free(g_open.v[i].ref);
    vec_free(&g_open);
}

/* ---------- the nodes ---------- */

static tui_node_t *acts_row(tui_node_t *parent, const char *role) {
    tui_node_t *acts = msg_node(parent, "row", role, role);
    tui_node_set_str(acts, "gap", "xs");
    tui_node_set_str(acts, "align", "center");
    return acts;
}

static void button(tui_node_t *acts, const char *key, const char *text, const char *act, const char *ref, const char *variant) {
    tui_node_t *b = msg_node(acts, "button", key, NULL);
    char *click = xasprintf("%s=%s", act, ref);
    tui_node_set_str(b, "text", text);
    tui_node_set_str(b, "size", "sm");
    if (variant) tui_node_set_str(b, "variant", variant);
    msg_click(b, click);
    if (!strcmp(key, "fold")) {
        json_t *keys = json_arr();
        json_push_str(keys, "escape");
        tui_node_set(b, "keys", keys);
    }
    free(click);
}

/* the last lines it printed, without blank ones */
static void out_rows(tui_node_t *row, const json_t *said) {
    strvec_t lines = {0};
    const json_t *chunk;
    json_arr_foreach(said, i, chunk) {
        char *clean = out_sanitize(json_sv(chunk), strlen(json_sv(chunk)), NULL);
        strvec_t part = str_split(clean, "\n");
        for (size_t k = 0; k < part.n; k++) {
            size_t n = strlen(part.v[k]);
            while (n && isspace((unsigned char)part.v[k][n - 1])) part.v[k][--n] = 0;
            if (n) strvec_push(&lines, part.v[k]);
        }
        strvec_free(&part);
        free(clean);
    }
    tui_node_t *out = lines.n ? msg_node(row, "col", "thread-out", "omp.agent.out") : NULL;
    for (size_t i = lines.n > OUT_LINES ? lines.n - OUT_LINES : 0, k = 0; i < lines.n; i++, k++) {
        char key[24];
        snprintf(key, sizeof key, "%zu", k);
        dock_line(msg_text(out, key, NULL, lines.v[i]), 0, 0);
    }
    strvec_free(&lines);
}

static void agent_thread(tui_node_t *row, const thread_t *t) {
    json_t *fleet = agents_fleet(), *a = NULL, *x;
    json_arr_foreach(fleet, i, x) if (str_eq(json_get_str(x, "id"), t->ref)) a = x;
    json_t *detail = a ? tray_agent_detail(a, now_ms()) : NULL;
    const json_t *tail = json_get_arr(detail, "tail"), *e;
    tui_node_set_bool(row, "collapsed", false);
    tui_node_set_bool(row, "open", true);
    tui_node_set_int(row, "reveal", t->reveal);
    tui_node_t *list = json_len(tail) ? msg_node(row, "col", "thread-tail", "omp.agent.tail") : NULL;
    json_arr_foreach(tail, i, e) {
        char key[24];
        snprintf(key, sizeof key, "%zu", i);
        tui_node_t *ev = msg_node(list, "row", key, "omp.agent.ev");
        tui_node_set_str(ev, "state", json_get_str(e, "state"));
        tui_node_set_str(ev, "gap", "xs");
        tui_node_set_str(ev, "align", "center");
        tui_node_set_str(msg_text(ev, "tool", NULL, json_get_str(e, "tool")), "wrap", "none");
        dock_line(msg_text(ev, "text", NULL, json_get_str(e, "text")), 1, 1);
        if (!json_get(e, "age")) continue;
        tui_node_t *age = msg_node(ev, "elapsed", "age", NULL);
        tui_node_set_int(age, "age", json_get_int(e, "age", 0));
        tui_node_set_str(age, "format", "short");
    }
    out_rows(row, json_get_arr(a, "said"));
    tui_node_t *acts = acts_row(row, "omp.agent.acts");
    button(acts, "view", "View", "tray.open", t->ref, "primary");
    if (str_eq(json_get_str(a, "status"), "running") || str_eq(json_get_str(a, "run"), "active")) button(acts, "stop", "Stop turn", "tray.stop", t->ref, NULL);
    button(acts, "kill", "Kill", "tray.kill", t->ref, NULL);
    button(acts, "fold", "Fold", "agent.fold", t->ref, "quiet");
    json_free(detail);
    json_free(fleet);
}

void fleet_thread_describe(ui_t *u, msgview_t *v, tui_node_t *card) {
    if (!g_open.n || !tui_native_rendering()) return;
    for (size_t i = 0; i < tui_node_count(card); i++) {
        tui_node_t *row = tui_node_at(card, i);
        const thread_t *t = !strcmp(tui_node_kind(row), "agent") ? find(tui_node_key(row)) : NULL;
        if (t && !t->job && card_of(u, t->ref, false) == v) agent_thread(row, t);
    }
    const char *id = json_get_str(json_get_obj(toolcard_details(v), "async"), "jobId");
    const thread_t *t = id ? find(id) : NULL;
    if (!t || !t->job) return;
    json_t *job = jobs_get(u->app->env->jobs, id);
    bool live = str_eq(json_get_str(job, "status"), "running");
    tui_node_set_reveal(card, (tui_reveal_t){TUI_REVEAL_NEAREST, t->reveal});
    tui_node_t *acts = acts_row(card, "omp.job.acts");
    if (live) button(acts, "stop", "Cancel", "tray.stop", id, NULL);
    else button(acts, "retry", "Re-run", "tray.retry", id, "primary");
    button(acts, "fold", "Fold", "agent.fold", id, "quiet");
    json_free(job);
}
