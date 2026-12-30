/* trayfeed.c - feeds the dock's tray and carries out its acts (port of TrayFeed in omp modes/tray.ts and of what modes/interactive-mode.ts
 * gives it): the cards are built again soon after the agents or the jobs changed, while a Tern terminal that draws a tray has the UI. */
#include "modes/interactive.h"
#include "modes/tray.h"
#include "tui/native/backend.h"
#include "ui/composer/composer.h"
#include "ui/dock/dock.h"
#include "ui/overlays.h"
#include "ui/overlays/jobs.h"

#include "coding/agents.h"
#include "config/settings.h"
#include "tools/jobs.h"

#define COALESCE_MS 100 /* SUBAGENT_OBSERVER_UI_COALESCE_MS */
#define TAPE_MS 1000    /* TAPE_TICK_MS */
#define ELAPSED_MS 5000 /* TRAY_CALL_ELAPSED_MIN_MS */

struct tray_feed {
    ui_t *u;
    tray_model_t model;
    tray_memory_t *memory;
    tray_main_t main;
    json_t *fleet; /* of the last build */
    bool hosted;
    int timer, peek_timer, tape_timer;
    strvec_t running; /* agents of the main session whose job runs: each leaves a receipt once it settles */
};

bool tray_shown(void) { return tui_native_rendering() && tui_native_feature("tray"); }

static tray_feed_t *feed(ui_t *u) {
    if (u->tray) return u->tray;
    tray_feed_t *f = u->tray = xcalloc(1, sizeof *f);
    f->u = u;
    f->memory = tray_memory_new();
    f->model.quiet = true;
    f->model.rev = 1;
    return f;
}

const tray_model_t *tray_model(ui_t *u) { return &feed(u)->model; }

static void changed(tray_feed_t *f) {
    f->model.rev++;
    tui_request_render(f->u->tui);
}

static void stop_timer(tray_feed_t *f, int *timer) {
    if (*timer) tui_remove_timer(f->u->tui, *timer);
    *timer = 0;
}

static bool shows_agents(void) { return !str_eq(settings_str("display.pinnedAgents", "collapsed"), "off"); }

static const json_t *row_of(const json_t *fleet, const char *id) {
    const json_t *a;
    json_arr_foreach(fleet, i, a) if (str_eq(json_get_str(a, "id"), id)) return a;
    return NULL;
}

static const json_t *card_of(const tray_feed_t *f, const char *ref) {
    for (size_t i = 0; ref && *ref && i < f->model.cards.n; i++)
        if (str_eq(json_get_str(f->model.cards.v[i].face, "ref"), ref)) return f->model.cards.v[i].face;
    return NULL;
}

/* ---------- building ---------- */

/* a card whose face is the same keeps it, and with it its clocks; false: nothing changed */
static bool keep_faces(tray_feed_t *f, json_t *items, int64_t now) {
    tray_model_t *m = &f->model;
    size_t n = json_len(items);
    bool same = n == m->cards.n;
    tray_card_t *next = xcalloc(n + 1, sizeof *next);
    for (size_t i = 0; i < n; i++) {
        json_t *face = json_at(items, i);
        next[i] = (tray_card_t){NULL, now};
        for (size_t k = 0; k < m->cards.n && !next[i].face; k++)
            if (json_equal(m->cards.v[k].face, face)) {
                next[i] = (tray_card_t){json_ref(m->cards.v[k].face), m->cards.v[k].at};
                same &= k == i;
            }
        if (!next[i].face) {
            next[i].face = json_ref(face);
            same = false;
        }
    }
    for (size_t i = 0; i < m->cards.n; i++) json_free(m->cards.v[i].face);
    m->cards.n = 0;
    for (size_t i = 0; i < n; i++) vec_push(&m->cards, next[i]);
    free(next);
    json_free(items);
    return !same;
}

static bool sync_main(tray_feed_t *f) {
    const char *main = f->model.cards.n ? tray_main_state(&f->main, f->fleet) : NULL;
    if (str_eq(main, f->model.main)) return false;
    f->model.main = main;
    return true;
}

/* `3 agents in the background`; a quiet tray gets none, so settled cards stand beside a failure */
static char *caption(const tray_model_t *m) {
    size_t live = 0, settled = 0;
    if (m->quiet || !m->cards.n) return NULL;
    for (size_t i = 0; i < m->cards.n; i++) {
        if (!str_eq(json_get_str(m->cards.v[i].face, "item"), "agent")) continue;
        if (tray_active(json_get_str(m->cards.v[i].face, "status"))) live++;
        else settled++;
    }
    size_t n = live ? live : settled;
    return xasprintf("%zu agent%s %s", n, n == 1 ? "" : "s", live ? "in the background" : "finished");
}

/* a running call's age counts only as shown or not: the terminal counts it on */
static bool same_detail(const json_t *a, const json_t *b) {
    if (!a || !b) return a == b;
    const json_t *x = json_get_arr(a, "tail"), *y = json_get_arr(b, "tail"), *e;
    if (!str_eq(json_get_str(a, "task"), json_get_str(b, "task")) || json_len(x) != json_len(y)) return false;
    json_arr_foreach(x, i, e) {
        const json_t *o = json_at(y, i);
        if (!str_eq(json_get_str(e, "tool"), json_get_str(o, "tool")) || !str_eq(json_get_str(e, "text"), json_get_str(o, "text")) ||
            !str_eq(json_get_str(e, "state"), json_get_str(o, "state")) || !json_get(e, "age") != !json_get(o, "age"))
            return false;
    }
    return true;
}

static json_t *tape_jobs(ui_t *u) {
    json_t *jobs = jobs_snapshot(u->app->env->jobs), *j;
    json_arr_foreach(jobs, i, j) {
        bool consumed = false;
        char *error = NULL;
        jobs_outcome(u->app->env->jobs, json_get_str(j, "id"), &consumed, &error);
        json_set_bool(j, "consumed", consumed);
        if (error) json_set(j, "error", json_str_own(error));
    }
    return jobs;
}

static json_t *build_tape(tray_feed_t *f, int64_t now) {
    json_t *items = json_arr(), *jobs = tape_jobs(f->u);
    for (size_t i = 0; i < f->model.cards.n; i++) json_push(items, json_ref(f->model.cards.v[i].face));
    json_t *t = tray_tape(f->memory, f->fleet, jobs, items, now);
    json_free(items);
    json_free(jobs);
    return t;
}

static void refresh(tray_feed_t *f);

static void peek_due(void *ud) {
    tray_feed_t *f = ud;
    f->peek_timer = 0;
    refresh(f);
}

/* the peeked agent's running call shows how long it runs once it has run for a while */
static void arm_peek(tray_feed_t *f, const json_t *agent, int64_t now) {
    stop_timer(f, &f->peek_timer);
    const json_t *tail = json_get_arr(f->model.detail, "tail"), *last = json_len(tail) ? json_at(tail, json_len(tail) - 1) : NULL;
    int64_t started = json_get_int(json_get_obj(json_get_obj(agent, "calls"), "current"), "startMs", 0);
    if (!started || !str_eq(json_get_str(last, "state"), "run") || json_get(last, "age")) return;
    f->peek_timer = tui_add_timer(f->u->tui, (int)MAX((int64_t)1, started + ELAPSED_MS + 1 - now), false, peek_due, f);
}

static void refresh(tray_feed_t *f) {
    tray_model_t *m = &f->model;
    int64_t now = now_ms();
    json_free(f->fleet);
    f->fleet = agents_fleet();
    bool quiet, moved = keep_faces(f, tray_items(f->memory, f->fleet, shows_agents(), now, &quiet), now);
    moved |= m->quiet != quiet;
    m->quiet = quiet;
    const json_t *peeked = m->peek ? card_of(f, m->peek) : NULL;
    if (m->peek && !json_get_bool(peeked, "look", false)) { /* the closer look goes with its card */
        free(m->peek);
        m->peek = NULL;
        peeked = NULL;
        moved = true;
    }
    const json_t *agent = str_eq(json_get_str(peeked, "item"), "agent") ? row_of(f->fleet, m->peek) : NULL;
    json_t *detail = agent ? tray_agent_detail(agent, now) : NULL;
    if (same_detail(m->detail, detail)) json_free(detail);
    else {
        json_free(m->detail);
        m->detail = detail;
        m->detail_at = now;
        moved = true;
    }
    arm_peek(f, agent, now);
    char *says = caption(m);
    moved |= !str_eq(says, m->caption);
    free(m->caption);
    m->caption = says;
    if (m->tape) {
        json_free(m->tape);
        m->tape = build_tape(f, now);
        moved = true;
    }
    moved |= sync_main(f);
    if (moved) changed(f);
    fleet_threads_changed(f->u);
}

static void due(void *ud) {
    tray_feed_t *f = ud;
    f->timer = 0;
    if (f->hosted) refresh(f);
}

void tray_schedule(ui_t *u) {
    tray_feed_t *f = feed(u);
    if (f->hosted && !f->timer) f->timer = tui_add_timer(u->tui, COALESCE_MS, false, due, f);
}

static void set_tape(tray_feed_t *f, bool open);

/* the terminal stopped drawing the tray: nothing is built until it does again; dismissed cards and the history stay */
static void release(tray_feed_t *f) {
    tray_model_t *m = &f->model;
    set_tape(f, false);
    stop_timer(f, &f->timer);
    stop_timer(f, &f->peek_timer);
    for (size_t i = 0; i < m->cards.n; i++) json_free(m->cards.v[i].face);
    m->cards.n = 0;
    json_free(m->detail);
    free(m->caption);
    m->detail = NULL;
    m->caption = NULL;
    m->main = NULL;
    m->quiet = true;
    changed(f);
}

static void host_sync(void *ud) {
    tray_feed_t *f = ((ui_t *)ud)->tray;
    if (!f) return;
    bool shown = tray_shown();
    if (shown == f->hosted) return;
    f->hosted = shown;
    if (shown) refresh(f);
    else release(f);
}

void tray_host_changed(ui_t *u) {
    if (tray_shown() != feed(u)->hosted) tui_post(u->tui, host_sync, u);
}

void tray_follow_main(ui_t *u, agent_event_type_t type, const char *id, const char *tool) {
    tray_feed_t *f = feed(u);
    if (!tray_main_event(&f->main, type, id, tool, f->fleet) || !f->hosted) return;
    if (sync_main(f)) changed(f);
    tray_schedule(u); /* a result a call took leaves its card */
}

bool tray_focus(ui_t *u) {
    tray_feed_t *f = feed(u);
    if (!f->model.cards.n) return false;
    f->model.focus++;
    changed(f);
    return true;
}

void tray_free(ui_t *u) { /* the TUI, and its timers, may be gone */
    tray_feed_t *f = u->tray;
    if (!f) return;
    u->tray = NULL;
    fleet_threads_free();
    for (size_t i = 0; i < f->model.cards.n; i++) json_free(f->model.cards.v[i].face);
    vec_free(&f->model.cards);
    free(f->model.peek);
    free(f->model.caption);
    json_free(f->model.detail);
    json_free(f->model.tape);
    json_free(f->fleet);
    tray_memory_free(f->memory);
    strvec_free(&f->main.ids);
    strvec_free(&f->main.tools);
    strvec_free(&f->running);
    free(f);
}

/* ---------- receipts ---------- */

/* #syncJobs: a background agent of the main session that settles after it was seen running leaves a receipt */
void tray_receipts(ui_t *u) {
    tray_feed_t *f = feed(u);
    if (!f->hosted) return;
    json_t *fleet = agents_fleet(), *a;
    json_arr_foreach(fleet, i, a) {
        const char *id = json_get_str(a, "id"), *job = json_get_str(a, "job"), *parent = json_get_str(a, "parentId");
        if (!job || (parent && strcmp(parent, MAIN_AGENT_ID) != 0)) continue;
        size_t at = 0;
        while (at < f->running.n && strcmp(f->running.v[at], id)) at++;
        if (str_eq(job, "running")) {
            if (at == f->running.n) strvec_push(&f->running, id);
        } else if (at < f->running.n) {
            free(f->running.v[at]);
            f->running.v[at] = f->running.v[--f->running.n];
            ui_fleet_receipt(u, a);
        }
    }
    json_free(fleet);
}

/* ---------- the acts ---------- */

static void failed(ui_t *u, char *err) {
    if (err) add_notice(u, "error", err);
    free(err);
}

static void close_peek(tray_feed_t *f) {
    if (!f->model.peek) return;
    stop_timer(f, &f->peek_timer);
    free(f->model.peek);
    json_free(f->model.detail);
    f->model.peek = NULL;
    f->model.detail = NULL;
    changed(f);
}

static void open_agent(tray_feed_t *f, const char *id) {
    char *err = NULL;
    close_peek(f);
    if (!ui_focus_agent(f->u, id, &err)) failed(f->u, err);
}

static void peek(tray_feed_t *f, const char *ref) {
    free(f->model.peek);
    f->model.peek = xstrdup(ref);
    changed(f);
    refresh(f);
}

/* stopAgentRun: its registration first, so that no queued message starts it again, then the job that runs it */
static void kill_agent(ui_t *u, const char *id, const json_t *agent) {
    char *err = NULL;
    if (!agents_kill(id, &err)) failed(u, err);
    if (json_get_str(agent, "jobId")) jobs_cancel(u->app->env->jobs, json_get_str(agent, "jobId"));
}

static void retry_agent(ui_t *u, const char *id, const char *why) {
    char *err = NULL, *text = xasprintf("Your last run failed%s%s. Run your assignment again from the start.", *why ? ": " : "", why);
    if (!agents_prompt(id, text, &err)) failed(u, err);
    free(text);
}

/* the main agent runs it again, so the new job is its own, approved and watched as any of its calls */
static void retry_job(ui_t *u, const char *id, const char *command) {
    if (!command || !*command) {
        char *m = xasprintf("Job %s has no command to run again.", id);
        add_notice(u, "warning", m);
        free(m);
        return;
    }
    size_t longest = 0;
    for (const char *p = command; *p; p++) {
        size_t n = strspn(p, "`");
        longest = MAX(longest, n);
        if (n) p += n - 1;
    }
    char *fence = xmalloc(MAX(longest + 1, (size_t)3) + 1);
    memset(fence, '`', MAX(longest + 1, (size_t)3));
    fence[MAX(longest + 1, (size_t)3)] = 0;
    char *text = xasprintf("Re-run background job %s in the background, unchanged (it failed):\n%ssh\n%s\n%s", id, fence, command, fence);
    if (u->worker_running) {
        agent_follow_up(u->app->agent, msg_user_text(text));
        ui_queue_refresh(u);
    } else ix_start_prompt(u, text);
    free(text);
    free(fence);
}

/* a job of the main session that runs no agent; owned, NULL: none */
static json_t *job_of(ui_t *u, const char *ref) {
    json_t *j = ref && *ref ? jobs_get(u->app->env->jobs, ref) : NULL;
    if (!json_get(j, "agentId")) return j;
    json_free(j);
    return NULL;
}

static void tape_due(void *ud) { refresh(ud); }

static void set_tape(tray_feed_t *f, bool open) {
    if (open == (f->model.tape != NULL)) return;
    stop_timer(f, &f->tape_timer);
    json_free(f->model.tape);
    f->model.tape = NULL;
    if (open) {
        f->model.tape = build_tape(f, now_ms());
        f->tape_timer = tui_add_timer(f->u->tui, TAPE_MS, true, tape_due, f);
    }
    ui_tape_sheet(f->u, open);
    changed(f);
}

bool tray_open_tape(ui_t *u) {
    tray_feed_t *f = feed(u);
    if (!f->hosted) return false;
    refresh(f);
    set_tape(f, true);
    return true;
}

/* the cards a menu named are looked up again: only what is still under way takes the act */
static void batch(tray_feed_t *f, const char *act, const char *value) {
    json_t *refs = json_parse_str(value), *r;
    strvec_t ids = {0};
    bool valid = json_is_arr(refs), switches = true;
    json_arr_foreach(refs, i, r) {
        const char *id = json_sv(r);
        const json_t *card = card_of(f, id);
        valid &= id != NULL;
        if (!card || strvec_contains(&ids, id) || !str_eq(json_get_str(card, "item"), "agent") || !tray_active(json_get_str(card, "status"))) continue;
        strvec_push(&ids, id);
        switches &= json_get_bool(card, "switchModel", false);
    }
    if (valid && ids.n) {
        if (!strcmp(act, "steer")) ui_composer_address(f->u, &ids);
        else if (!strcmp(act, "model") && switches) ui_agent_model_picker(f->u, &ids);
        else
            for (size_t i = 0; i < ids.n; i++) {
                if (!strcmp(act, "stop")) ui_stop_agent(f->u, ids.v[i]);
                else if (!strcmp(act, "kill")) kill_agent(f->u, ids.v[i], row_of(f->fleet, ids.v[i]));
            }
    }
    strvec_free(&ids);
    json_free(refs);
}

static void dismiss(tray_feed_t *f, const json_t *card) {
    if (str_eq(json_get_str(card, "item"), "agent") && !tray_active(json_get_str(card, "status"))) tray_memory_dismiss(f->memory, json_get_str(card, "ref"));
}

/* `tray.thread`: unfolded in the transcript, else the closer look, else the agent's chat, else the jobs sheet where it lists the job.
 * `fleet.open`, a wait card's: the chat first. */
static void thread(tray_feed_t *f, const char *ref, const json_t *card, const json_t *agent, bool chat) {
    bool openable = card || agent ? json_get_bool(card ? card : agent, "openable", false) : false;
    if (chat && openable) open_agent(f, ref);
    else if (fleet_thread_open(f->u, ref)) close_peek(f);
    else if (json_get_bool(card, "look", false)) peek(f, ref);
    else if (openable) open_agent(f, ref);
    else if (!agent) {
        json_t *job = job_of(f->u, ref);
        close_peek(f);
        if (job) ui_jobs_sheet(f->u, ref);
        json_free(job);
    }
}

void tray_act(ui_t *u, const char *act, const char *value) {
    tray_feed_t *f = feed(u);
    char *ref = xstrdup(value ? value : ""), *name = xstrdup(act); /* what they point into may go with the event */
    json_t *card = json_ref((json_t *)card_of(f, ref)), *fleet = agents_fleet(), *job = NULL;
    const json_t *agent = *ref ? row_of(fleet, ref) : NULL;
    bool is_agent = str_eq(json_get_str(card, "item"), "agent"), done = card && !is_agent;
    /* an agent without a card routes by what the registry says of it */
    const char *run = json_get_str(agent, "run"), *status = is_agent ? json_get_str(card, "status")
                      : str_eq(json_get_str(agent, "status"), "running") || str_eq(run, "active") ? "running" : str_eq(run, "failed") ? "failed" : NULL;
    if (!agent && !done && (str_eq(name, "tray.retry") || str_eq(name, "tray.kill") || str_eq(name, "tray.stop") || str_eq(name, "tray.open"))) job = job_of(u, ref);
    bool job_runs = str_eq(json_get_str(job, "status"), "running");
    if (str_eq(name, "tray.retry")) {
        if (agent && str_eq(status, "failed")) {
            char *why = card ? xstrdup(json_get_str(card, "why")) : str_trim(json_get_str(agent, "error") ? json_get_str(agent, "error") : "");
            why[strcspn(why, "\n")] = 0;
            retry_agent(u, ref, why);
            free(why);
        } else if (str_eq(json_get_str(job, "status"), "failed")) retry_job(u, ref, json_get_str(job, "command"));
    } else if (str_eq(name, "tray.kill") || str_eq(name, "tray.stop")) {
        if (agent && str_eq(name, "tray.kill")) kill_agent(u, ref, agent);
        else if (agent && tray_active(status)) ui_stop_agent(u, ref);
        else if (job_runs) jobs_cancel(u->app->env->jobs, ref);
        tray_schedule(u);
    } else if (str_eq(name, "tray.open")) {
        if (agent && json_get_bool(agent, "openable", false)) open_agent(f, ref);
        else if (job) {
            close_peek(f);
            ui_jobs_sheet(u, ref);
        }
    } else if (str_eq(name, "tray.thread") || str_eq(name, "fleet.open")) {
        if (*ref && !done) thread(f, ref, card, agent, str_eq(name, "fleet.open"));
    } else if (str_eq(name, "agent.fold")) {
        fleet_thread_fold(u, ref);
    } else if (str_eq(name, "tray.peek")) {
        if (!card) close_peek(f);
        else if (json_get_bool(card, "look", false)) peek(f, ref);
    } else if (str_eq(name, "agent.steer") || str_eq(name, "tray.model")) {
        strvec_t ids = {0};
        strvec_push(&ids, ref);
        if (str_eq(name, "agent.steer") ? is_agent && tray_active(status) : is_agent && json_get_bool(card, "switchModel", false))
            (str_eq(name, "agent.steer") ? ui_composer_address : ui_agent_model_picker)(u, &ids);
        strvec_free(&ids);
    } else if (str_starts(name, "tray.batch.")) {
        batch(f, name + strlen("tray.batch."), ref);
    } else if (str_eq(name, "tray.dismiss") || str_eq(name, "tray.dismiss_all")) {
        dismiss(f, card);
        for (size_t i = 0; str_eq(name, "tray.dismiss_all") && i < f->model.cards.n; i++) dismiss(f, f->model.cards.v[i].face);
        if (f->hosted) refresh(f);
    } else if (str_eq(name, "fleet.tape")) {
        if (f->hosted) set_tape(f, strcmp(ref, "off") != 0);
    } else if (str_eq(name, "jobs.open")) {
        ui_jobs_sheet(u, NULL);
    } else if (str_eq(name, "agents.open")) {
        ui_agent_hub_open(u, false, false, false);
    }
    json_free(job);
    json_free(card);
    json_free(fleet);
    free(ref);
    free(name);
    tui_request_render(u->tui);
}
