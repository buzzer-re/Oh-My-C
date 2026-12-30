/* agents.c - agent registry, task spawns, peer messaging, agent:// and history:// (see agents.h). */
#include "tui/agentcolor.h"
#include "agents.h"

#include "app.h"
#include "config/settings.h"
#include "core/fs.h"
#include "prompt/template.h"
#include "session/session.h"
#include "tools/artifacts.h"
#include "tools/jobs.h"
#include "tools/tools.h"
#include "coding/jobcaption.h"
#include "coding/transcript_view.h"
#include "coding/reqtrace.h"
#include "coding/agentcalls.h"
#include "coding/prewalk.h"

#include <ctype.h>
#include <pthread.h>
#include <strings.h>

typedef struct {
    char *to;
    bool promised;   /* progress arrived: only an explicit message answers now */
    int64_t sent_at; /* mono_ms */
    bool external;   /* sent through the host's IRC bridge: the host delivers the answer (agents_deliver_external) */
} owed_t;

typedef struct aref {
    char *id, *agent, *parent_id;
    app_t *app;     /* live session (owned for subagents, borrowed for Main) */
    app_t *spawner; /* session that spawned it (its jobs receive the results) */
    bool owned, running, aborted, gone, is_main;
    /* the session is routable but its owner has not prompted the assignment yet: an IRC message must not wake a turn
     * without it. The parent's ride the assignment's turn; a peer's keep a wake turn of their own after the run. */
    bool awaiting_assignment;
    strvec_t early_asides; /* rendered IRC texts */
    strvec_t early_peers;  /* from, body pairs */
    char *output;
    bool has_output;
    int64_t started_at, published_at, run_started;
    json_t *transcript; /* retained messages after the session is released */
    json_t *inbox;      /* IrcMessage rows queued for the wait tool */
    strvec_t pending;   /* rendered IRC texts for an idle top-level session */
    VEC(owed_t) owed;   /* agents this one messaged directly and that have not answered (IrcBus.unansweredSends) */
    strvec_t sent_run;  /* agents this one sent anything this run, progress included (IrcBus.sentSince) */
    int waiting;
    strvec_t wait_asked;   /* with `waiting`: agents whose broadcast answers the wait */
    strvec_t wait_watched; /* with `waiting`: the interruptible awaits hold of a wait only these agents' results end */
    int64_t wait_since;
    int user_waits;        /* open dialogs waiting on the user (USER_AWAIT_ID hold) */
    char *activity;
    char *job_id;
    volatile sig_atomic_t *cancel; /* running job's cancel flag */
    task_card_t *card;             /* progress card of the spawning task call (first run only) */
    int card_idx;
    /* Agent Hub / RPC observability (omp AgentRef + observer AgentProgress) */
    json_t *progress;      /* AgentProgress of the latest executor run (owned) */
    char *description;     /* spawn description (NULL = none) */
    char *parent_call;     /* spawning task call id */
    char *sys_append;      /* system prompt append the session was built with (revive) */
    char *model;           /* resolved "provider/id" */
    char *recent_tail;     /* streamed text tail behind progress.recentOutput */
    int index;             /* spawn index within its task call */
    int64_t last_activity; /* ms */
    int64_t active_ms;     /* executor run time of finished runs */
    bool killed;           /* released as an `aborted` tombstone (hub x / cancel_subagent) */
    char *abort_reason;    /* why the latest run ended aborted (abortReason), NULL when it did not */
    bool executor_run;     /* the current run is an executor run (task spawn / IRC wake): progress tracks it */
    bool lifecycle_open;   /* a `started` lifecycle frame went out without its terminal one */
    char *gist;            /* hub activity: latest intent or `running <tool>` of the current run */
    char *session_file;    /* persisted transcript `<artifacts>/<id>.jsonl` (NULL: in memory only) */
    char *output_path;     /* published output artifact `<artifacts>/<id>.md` (NULL: none written yet) */
    bool read_only;        /* its definition is read-only (hub "Read-only · 0 LoC") */
    json_t *model_override; /* progress.modelOverride: the spawn's model patterns (agent definition or request) */
    int pins;              /* a UI view holds `app` (session focus): never freed underneath it */
    json_t *handed_off;    /* bash jobs the current run passed to its spawner (task.pendingJobs: handoff), or NULL */
    agent_calls_t calls;   /* what the latest executor run is doing, for the tray; kept once agents_fleet() was asked */
    char *run_model, *run_level; /* the model and thinking level that run resolved */
    char *run_error;       /* why it failed, NULL when it did not */
    volatile sig_atomic_t stop_wait; /* the user stopped the run: it waits for its background jobs no longer */
    int64_t accepted_at;   /* lifecycle.acceptedAt: the last executor run handed its result over (ms; 0 = never) */
} aref_t;

/* ---------- task cards ---------- */

struct task_card {
    pthread_mutex_t mu;
    int refs;
    tool_env_t *env;
    char *call_id;
    json_t *args;
    json_t *details;
    int64_t started_at;
    int nspawn, settled, failed;
};

task_card_t *task_card_new(tool_env_t *env, const char *tool_call_id, const json_t *args, json_t *details) {
    task_card_t *c = xcalloc(1, sizeof *c);
    pthread_mutex_init(&c->mu, NULL);
    c->refs = 1;
    c->env = env;
    c->call_id = xstrdup(tool_call_id ? tool_call_id : "");
    c->args = args ? json_clone(args) : json_obj();
    c->details = details;
    c->started_at = now_ms();
    c->nspawn = (int)json_len(json_get_arr(details, "progress"));
    return c;
}

static task_card_t *card_retain(task_card_t *c) {
    if (!c) return NULL;
    pthread_mutex_lock(&c->mu);
    c->refs++;
    pthread_mutex_unlock(&c->mu);
    return c;
}

void task_card_release(task_card_t *c) {
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    bool last = --c->refs == 0;
    pthread_mutex_unlock(&c->mu);
    if (!last) return;
    pthread_mutex_destroy(&c->mu);
    json_free(c->details);
    json_free(c->args);
    free(c->call_id);
    free(c);
}

json_t *task_card_snapshot(task_card_t *c) {
    pthread_mutex_lock(&c->mu);
    json_t *d = json_clone(c->details);
    pthread_mutex_unlock(&c->mu);
    return d;
}

/* push the current snapshot with its progress text (omp reportProgress / onProgress) to the UI or the RPC
 * stream (called without c->mu held) */
static void card_emit(task_card_t *c, const char *text) {
    tool_env_t *env = c->env;
    if (!env || !env->ui.tool_frame) return;
    env->ui.tool_frame(env->ui.ud, c->call_id, "task", c->args, text, task_card_snapshot(c));
}

static json_t *card_row_locked(task_card_t *c, int idx) { return json_at(json_get_arr(c->details, "progress"), (size_t)idx); }

void task_card_set_id(task_card_t *c, int index, const char *agent_id, bool primary) {
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    json_t *row = card_row_locked(c, index);
    if (row) json_set_str(row, "id", agent_id);
    if (primary) json_set_str(json_get_obj(c->details, "async"), "jobId", agent_id);
    pthread_mutex_unlock(&c->mu);
}

void task_card_settle(task_card_t *c, int index, const char *status) {
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    json_t *row = card_row_locked(c, index);
    if (row) {
        json_set_str(row, "status", status);
        json_del(row, "currentTool");
        json_del(row, "currentToolArgs");
        json_del(row, "currentToolIntent");
        json_del(row, "currentToolStartMs");
    }
    c->settled++;
    if (!str_eq(status, "completed")) c->failed++;
    json_set_int(c->details, "totalDurationMs", now_ms() - c->started_at);
    if (c->settled >= c->nspawn)
        json_set_str(json_get_obj(c->details, "async"), "state", c->failed ? "failed" : "completed");
    pthread_mutex_unlock(&c->mu);
}

/* one subagent event folded into an AgentProgress row (task card row or the registry's copy); true when it changed */
static bool row_on_event(json_t *row, int64_t started, const agent_event_t *ev, int64_t context_window) {
    bool changed = false;
    {
        if (ev->type == AGENT_EV_TOOL_START && ev->tool_name) {
            json_set_str(row, "currentTool", ev->tool_name);
            static const char *const KEYS[] = {"path", "command", "pattern", "query", "url", "file", "op"};
            const char *argv = NULL;
            for (size_t k = 0; k < ARRAY_LEN(KEYS) && !argv; k++) argv = json_get_str(ev->args, KEYS[k]);
            if (argv) json_set_str(row, "currentToolArgs", argv);
            else json_del(row, "currentToolArgs");
            if (ev->intent) json_set_str(row, "currentToolIntent", ev->intent);
            else json_del(row, "currentToolIntent");
            if (ev->intent) json_set_str(row, "lastIntent", ev->intent);
            json_set_int(row, "currentToolStartMs", now_ms());
            json_set_int(row, "toolCount", json_get_int(row, "toolCount", 0) + 1);
            changed = true;
        } else if (ev->type == AGENT_EV_TOOL_END && ev->tool_name) {
            json_t *recent = json_get_arr(row, "recentTools");
            json_t *e = json_obj();
            json_set_str(e, "tool", ev->tool_name);
            if (json_get_str(row, "currentToolArgs")) json_set_str(e, "args", json_get_str(row, "currentToolArgs"));
            if (json_get_str(row, "currentToolIntent")) json_set_str(e, "intent", json_get_str(row, "currentToolIntent"));
            if (ev->is_error) json_set_bool(e, "isError", true);
            json_set_int(e, "endMs", now_ms());
            json_t *nr = json_arr();
            json_push(nr, e);
            json_t *x;
            json_arr_foreach(recent, i, x) if (i < 4) json_push(nr, json_clone(x));
            json_set(row, "recentTools", nr);
            json_del(row, "currentTool");
            json_del(row, "currentToolArgs");
            json_del(row, "currentToolIntent");
            json_del(row, "currentToolStartMs");
            changed = true;
        } else if (ev->type == AGENT_EV_MESSAGE_END && str_eq(json_get_str(ev->message, "role"), "assistant")) {
            const json_t *u = json_get_obj(ev->message, "usage");
            json_set_int(row, "requests", json_get_int(row, "requests", 0) + 1);
            int64_t tot = json_get_int(u, "totalTokens", 0);
            if (!tot)
                tot = json_get_int(u, "input", 0) + json_get_int(u, "output", 0) + json_get_int(u, "cacheRead", 0) +
                      json_get_int(u, "cacheWrite", 0);
            /* getUsageTokens: input + output + cacheWrite (cache reads re-read context every turn), else the total */
            int64_t billed = json_get_int(u, "input", 0) + json_get_int(u, "output", 0) + json_get_int(u, "cacheWrite", 0);
            json_set_int(row, "tokens", json_get_int(row, "tokens", 0) + (billed > 0 ? billed : json_get_int(u, "totalTokens", 0)));
            /* usageContextTokens (omp c7588c9257, 7162cde3a8): the occupied context, as compaction counts it: a
             * reported contextTokens, else the billable total minus provider-side orchestration */
            int64_t occupied;
            if (json_get(u, "contextTokens")) occupied = MAX(0, json_get_int(u, "contextTokens", 0));
            else {
                const json_t *orc = json_get_obj(u, "orchestration");
                int64_t ot = orc ? json_get_int(orc, "input", 0) + json_get_int(orc, "output", 0) + json_get_int(orc, "cacheRead", 0) : 0;
                occupied = MAX(0, tot - ot);
            }
            if (occupied > 0) json_set_int(row, "contextTokens", occupied);
            if (context_window > 0) json_set_int(row, "contextWindow", context_window);
            double cost = json_get_num(json_get_obj(u, "cost"), "total", 0);
            json_set_num(row, "cost", json_get_num(row, "cost", 0) + cost);
            changed = true;
        }
        if (changed && started) json_set_int(row, "durationMs", now_ms() - started);
    }
    return changed;
}

static bool card_on_event(task_card_t *c, int idx, int64_t started, const agent_event_t *ev, int64_t context_window) {
    pthread_mutex_lock(&c->mu);
    json_t *row = card_row_locked(c, idx);
    bool changed = row && row_on_event(row, started, ev, context_window);
    pthread_mutex_unlock(&c->mu);
    return changed;
}

/* a spawn runs: its row names the model and thinking level it resolved */
static void card_start(task_card_t *c, int idx, const app_t *child) {
    pthread_mutex_lock(&c->mu);
    json_t *row = card_row_locked(c, idx);
    if (row) {
        json_set_str(row, "status", "running");
        if (child->model) json_set(row, "resolvedModelIdentity", json_str_own(xasprintf("%s/%s", child->model->provider, child->model->id)));
        if (child->model && child->model->reasoning) json_set_str(row, "resolvedThinkingLevel", child->auto_thinking ? "auto" : effort_name(child->thinking));
    }
    pthread_mutex_unlock(&c->mu);
}

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static VEC(aref_t *) g_refs;
static uint64_t g_msg_seq;
static int g_permits_used;

/* ---------- change listeners (Agent Hub, status badge) and observers (RPC subagent frames) ---------- */

typedef struct {
    agents_change_fn fn;
    void *ud;
} listener_t;
typedef struct {
    agents_observe_fn fn;
    void *ud;
    bool events;
} observer_t;
static volatile bool g_fleet_asked; /* a tray shows the agents: follow what each is doing */
static pthread_mutex_t g_lmu = PTHREAD_MUTEX_INITIALIZER; /* guards the two lists; never held with g_mu */
static VEC(listener_t) g_listeners;
static VEC(observer_t) g_observers;
static volatile int g_event_observers;

void agents_listen(agents_change_fn fn, void *ud) {
    pthread_mutex_lock(&g_lmu);
    vec_push(&g_listeners, ((listener_t){fn, ud}));
    pthread_mutex_unlock(&g_lmu);
}

void agents_unlisten(agents_change_fn fn, void *ud) {
    pthread_mutex_lock(&g_lmu);
    for (size_t i = 0; i < g_listeners.n; i++)
        if (g_listeners.v[i].fn == fn && g_listeners.v[i].ud == ud) {
            g_listeners.v[i] = g_listeners.v[--g_listeners.n];
            break;
        }
    pthread_mutex_unlock(&g_lmu);
}

void agents_observe(agents_observe_fn fn, void *ud, bool events) {
    pthread_mutex_lock(&g_lmu);
    for (size_t i = 0; i < g_observers.n; i++)
        if (g_observers.v[i].fn == fn && g_observers.v[i].ud == ud) {
            if (g_observers.v[i].events != events) g_event_observers += events ? 1 : -1;
            g_observers.v[i].events = events;
            pthread_mutex_unlock(&g_lmu);
            return;
        }
    vec_push(&g_observers, ((observer_t){fn, ud, events}));
    if (events) g_event_observers++;
    pthread_mutex_unlock(&g_lmu);
}

void agents_unobserve(agents_observe_fn fn, void *ud) {
    pthread_mutex_lock(&g_lmu);
    for (size_t i = 0; i < g_observers.n; i++)
        if (g_observers.v[i].fn == fn && g_observers.v[i].ud == ud) {
            if (g_observers.v[i].events) g_event_observers--;
            g_observers.v[i] = g_observers.v[--g_observers.n];
            break;
        }
    pthread_mutex_unlock(&g_lmu);
}

/* called without g_mu held */
static void notify_change(void) {
    pthread_mutex_lock(&g_lmu);
    size_t n = g_listeners.n;
    listener_t *copy = n ? xmalloc(n * sizeof *copy) : NULL;
    if (n) memcpy(copy, g_listeners.v, n * sizeof *copy);
    pthread_mutex_unlock(&g_lmu);
    for (size_t i = 0; i < n; i++) copy[i].fn(copy[i].ud);
    free(copy);
}

/* hand `payload` (owned) to every observer of `channel` ("lifecycle", "progress", "event"); without g_mu */
static void emit_obs(const char *channel, json_t *payload) {
    if (!payload) return;
    bool ev = str_eq(channel, "event");
    pthread_mutex_lock(&g_lmu);
    size_t n = g_observers.n;
    observer_t *copy = n ? xmalloc(n * sizeof *copy) : NULL;
    if (n) memcpy(copy, g_observers.v, n * sizeof *copy);
    pthread_mutex_unlock(&g_lmu);
    for (size_t i = 0; i < n; i++)
        if (!ev || copy[i].events) copy[i].fn(copy[i].ud, channel, payload);
    free(copy);
    json_free(payload);
}

static bool has_observers(void) {
    pthread_mutex_lock(&g_lmu);
    bool any = g_observers.n > 0;
    pthread_mutex_unlock(&g_lmu);
    return any;
}

static const char *agent_source_of(const aref_t *r) {
    const char *s = json_get_str(r->progress, "agentSource");
    return s ? s : "bundled";
}

/* SubagentLifecyclePayload */
static json_t *lifecycle_payload_locked(const aref_t *r, const char *status) {
    json_t *p = json_obj();
    json_set_str(p, "id", r->id); /* omp executor key order */
    json_set_str(p, "agent", r->agent);
    if (r->parent_call) json_set_str(p, "parentToolCallId", r->parent_call);
    json_set_bool(p, "detached", true);
    json_set_str(p, "agentSource", agent_source_of(r));
    if (r->description) json_set_str(p, "description", r->description);
    json_set_str(p, "status", status);
    if (r->session_file) json_set_str(p, "sessionFile", r->session_file);
    json_set_int(p, "index", r->index);
    return p;
}

/* SubagentProgressPayload */
static json_t *progress_payload_locked(const aref_t *r) {
    json_t *p = json_obj();
    json_set_int(p, "index", r->index);
    json_set_str(p, "agent", r->agent);
    json_set_str(p, "agentSource", agent_source_of(r));
    json_set_str(p, "task", json_get_str(r->progress, "task") ? json_get_str(r->progress, "task") : "");
    if (r->parent_call) json_set_str(p, "parentToolCallId", r->parent_call);
    json_set_bool(p, "detached", true);
    if (json_get_str(r->progress, "assignment")) json_set_str(p, "assignment", json_get_str(r->progress, "assignment"));
    json_set(p, "progress", json_clone(r->progress));
    if (r->session_file) json_set_str(p, "sessionFile", r->session_file);
    return p;
}

/* the registry's progress copy: durationMs is the executor's active time; the activity gist follows */
static void progress_touch_locked(aref_t *r) {
    if (!r->progress) return;
    int64_t now = now_ms();
    json_set_int(r->progress, "durationMs", r->active_ms + (r->executor_run && r->running ? now - r->run_started : 0));
    r->last_activity = now;
    const char *li = json_get_str(r->progress, "lastIntent"), *ct = json_get_str(r->progress, "currentTool");
    if (li || ct) {
        free(r->gist);
        r->gist = li ? xstrdup(li) : xasprintf("running %s", ct);
    }
}

static void owed_clear(aref_t *r) {
    for (size_t i = 0; i < r->owed.n; i++) free(r->owed.v[i].to);
    r->owed.n = 0;
}

/* IrcBus.recordReply: a settled job of `agent` owned by `owner` delivers its outcome, so it answers what `owner` asked
 * it; after progress only an explicit message does. Without g_mu. */
static void owed_job_reply(const char *agent, const char *owner);

static aref_t *find_locked(const char *id) {
    for (size_t i = 0; i < g_refs.n; i++)
        if (!g_refs.v[i]->gone && str_eq(g_refs.v[i]->id, id)) return g_refs.v[i];
    return NULL;
}

static aref_t *find_any_locked(const char *id) {
    for (size_t i = g_refs.n; i > 0; i--)
        if (str_eq(g_refs.v[i - 1]->id, id)) return g_refs.v[i - 1];
    return NULL;
}

static aref_t *find_app_locked(const app_t *a) {
    for (size_t i = 0; i < g_refs.n; i++)
        if (!g_refs.v[i]->gone && g_refs.v[i]->app == a) return g_refs.v[i];
    return NULL;
}

__attribute__((unused)) static void ref_free(aref_t *r) {
    agent_calls_free(&r->calls);
    free(r->run_model), free(r->run_level), free(r->run_error);
    task_card_release(r->card);
    json_free(r->progress);
    free(r->description);
    free(r->parent_call);
    free(r->sys_append);
    free(r->model);
    free(r->recent_tail);
    free(r->gist);
    free(r->abort_reason);
    free(r->session_file);
    free(r->output_path);
    json_free(r->model_override);
    json_free(r->handed_off);
    free(r->id);
    free(r->agent);
    free(r->parent_id);
    free(r->output);
    json_free(r->transcript);
    json_free(r->inbox);
    strvec_free(&r->pending);
    owed_clear(r);
    vec_free(&r->owed);
    strvec_free(&r->sent_run);
    strvec_free(&r->wait_asked);
    strvec_free(&r->wait_watched);
    free(r->activity);
    free(r->job_id);
    free(r);
}

const char *agents_id_of(const app_t *a) {
    pthread_mutex_lock(&g_mu);
    aref_t *r = find_app_locked(a);
    const char *id = r ? r->id : NULL;
    pthread_mutex_unlock(&g_mu);
    return id;
}

static const char *env_id(tool_env_t *env) { return env && env->session ? agents_id_of(env->session) : NULL; }

void agents_register_main(app_t *a) {
    pthread_mutex_lock(&g_mu);
    aref_t *r = xcalloc(1, sizeof *r);
    r->id = find_locked(MAIN_AGENT_ID) ? xasprintf("%s-%zu", MAIN_AGENT_ID, g_refs.n + 1) : xstrdup(MAIN_AGENT_ID);
    r->agent = xstrdup("main");
    r->app = a;
    r->is_main = true;
    r->started_at = now_ms();
    vec_push(&g_refs, r);
    pthread_mutex_unlock(&g_mu);
}

void agents_unregister(app_t *a) {
    pthread_mutex_lock(&g_mu);
    aref_t *r = find_app_locked(a);
    if (r) {
        if (r->is_main) {
            r->gone = true;
            r->app = NULL;
        } else {
            /* a subagent session is being freed: keep its transcript readable */
            if (!r->transcript && a->agent) r->transcript = json_clone(a->agent->messages);
            r->app = NULL;
        }
    }
    pthread_mutex_unlock(&g_mu);
}

void agents_release_children(app_t *a) {
    VEC(app_t *) kill = {0};
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_refs.n; i++) {
        aref_t *r = g_refs.v[i];
        if (r->spawner != a) continue;
        r->spawner = NULL;
        if (r->app && r->owned && !r->running && !r->pins) {
            if (!r->transcript) r->transcript = json_clone(r->app->agent->messages);
            vec_push(&kill, r->app);
            r->app = NULL;
        }
        r->gone = r->gone || !r->app || r->pins; /* a viewed session goes once its view lets go */
    }
    pthread_mutex_unlock(&g_mu);
    for (size_t i = 0; i < kill.n; i++) app_free(kill.v[i]);
    vec_free(&kill);
    notify_change();
}

/* ---------- names ---------- */

static char *gen_name(void) {
    static const char *adj[] = {"Swift", "Quiet", "Bright", "Keen", "Bold", "Calm", "Clever", "Eager", "Lucky", "Nimble",
                                "Brave", "Sharp", "Steady", "Witty", "Gentle", "Rapid", "Silent", "Sunny", "Vivid", "Wise"};
    static const char *noun[] = {"Falcon", "Otter", "Badger", "Heron", "Lynx", "Panda", "Raven", "Tiger", "Wolf", "Fox",
                                 "Marten", "Puffin", "Bison", "Gecko", "Koala", "Lemur", "Moose", "Orca", "Quail", "Yak"};
    uint32_t r[2];
    rand_bytes(r, sizeof r);
    return xasprintf("%s%s", adj[r[0] % ARRAY_LEN(adj)], noun[r[1] % ARRAY_LEN(noun)]);
}

/* sanitizeAgentId: trimmed, cut to A-Za-z0-9_- and 48 characters; a name that cleans to nothing gets a generated one */
static char *clean_name(const char *n) {
    char *t = str_trim(n ? n : "");
    sb_t b = SB_INIT;
    for (const char *p = t; *p; p++)
        if (isalnum((unsigned char)*p) || *p == '_' || *p == '-') sb_putc(&b, *p);
    free(t);
    if (b.len > 48) b.len = 48, b.s[48] = 0;
    if (!b.len) {
        sb_free(&b);
        return gen_name();
    }
    return sb_detach(&b);
}

/* the fixed entries of a session's artifacts folder (session/artifacts-dir-entries.ts RESERVED_AGENT_IDS) */
static const char *const RESERVED_AGENT_IDS[] = {"local", "btw-history", "annotation-drafts", "blobs", "changes", "mcp", "url-search"};

/* isWindowsReservedBasename: CON PRN AUX NUL COM0-9 LPT0-9, any letter case, also with an extension */
static bool windows_reserved_basename(const char *n) {
    size_t len = strcspn(n, ".");
    if (len == 3) return !strncasecmp(n, "CON", 3) || !strncasecmp(n, "PRN", 3) || !strncasecmp(n, "AUX", 3) || !strncasecmp(n, "NUL", 3);
    return len == 4 && (!strncasecmp(n, "COM", 3) || !strncasecmp(n, "LPT", 3)) && isdigit((unsigned char)n[3]);
}

/* AgentOutputManager's taken set, compared without regard to letter case: every id this process handed out under the
 * same parent, `__advisor`, and the stems of `<id>.jsonl` / `<id>.md` already in the artifacts folder (a resumed
 * session never reuses a prior subagent's name). An id without a parent prefix also avoids the folder's fixed entries
 * and Windows device names. Under g_mu. */
static bool id_taken_locked(const char *prefix, const char *cand, const dirlist_t *dl) {
    if (str_ieq(cand, "__advisor")) return true;
    if (!prefix) {
        for (size_t i = 0; i < ARRAY_LEN(RESERVED_AGENT_IDS); i++)
            if (str_ieq(cand, RESERVED_AGENT_IDS[i])) return true;
        if (windows_reserved_basename(cand)) return true;
        if (str_eq(cand, "all") || str_eq(cand, MAIN_AGENT_ID)) return true; /* agent:// addresses */
    }
    size_t pl = prefix ? strlen(prefix) : 0, cl = strlen(cand);
    for (size_t i = 0; i < g_refs.n; i++) {
        const char *id = g_refs.v[i]->id;
        if (pl && (strncasecmp(id, prefix, pl) || id[pl] != '.')) continue;
        const char *rest = pl ? id + pl + 1 : id;
        if (strlen(rest) >= cl && !strncasecmp(rest, cand, cl) && (rest[cl] == 0 || rest[cl] == '.')) return true;
    }
    for (size_t i = 0; dl && i < dl->n; i++) {
        const char *f = dl->v[i].name;
        size_t fl = strlen(f);
        size_t stem = str_ends(f, ".jsonl") ? fl - 6 : str_ends(f, ".md") ? fl - 3 : 0;
        if (!stem) continue;
        if (pl && (stem <= pl || strncasecmp(f, prefix, pl) || f[pl] != '.')) continue;
        const char *rest = pl ? f + pl + 1 : f;
        size_t rl = stem - (size_t)(rest - f);
        size_t seg = strcspn(rest, ".");
        if (seg > rl) seg = rl;
        if (seg == cl && !strncasecmp(rest, cand, cl)) return true;
    }
    return false;
}

/* ---------- permits (task.maxConcurrency) ---------- */

static bool permit_acquire(volatile sig_atomic_t *cancel) {
    pthread_mutex_lock(&g_mu);
    for (;;) {
        int64_t maxc = settings_int("task.maxConcurrency", 32);
        if (maxc <= 0 || g_permits_used < maxc) {
            g_permits_used++;
            pthread_mutex_unlock(&g_mu);
            return true;
        }
        if (cancel && *cancel) {
            pthread_mutex_unlock(&g_mu);
            return false;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&g_cv, &g_mu, &ts);
    }
}

static void permit_release(void) {
    pthread_mutex_lock(&g_mu);
    if (g_permits_used > 0) g_permits_used--;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

/* ---------- running a subagent ---------- */

/* recentOutput: the last 8 non-empty lines of the run's latest assistant text, newest first */
static void recent_output_locked(aref_t *r) {
    json_t *out = json_arr();
    strvec_t lines = str_split(r->recent_tail ? r->recent_tail : "", "\n");
    for (size_t i = lines.n; i > 0 && json_len(out) < 8; i--) {
        char *t = str_trim(lines.v[i - 1]);
        if (*t) json_push_str(out, lines.v[i - 1]);
        free(t);
    }
    strvec_free(&lines);
    json_set(r->progress, "recentOutput", out);
}

static void on_child_event(void *ud, const agent_event_t *ev) {
    aref_t *r = ud;
    bool progress = false;
    json_t *pp = NULL, *evp = NULL;
    if (ev->type == AGENT_EV_TOOL_START || ev->type == AGENT_EV_TOOL_END || ev->type == AGENT_EV_MESSAGE_END) {
        pthread_mutex_lock(&g_mu);
        task_card_t *card = card_retain(r->card);
        int idx = r->card_idx;
        int64_t started = r->run_started;
        int64_t win = r->app && r->app->model ? r->app->model->context_window : 0;
        if (r->progress && r->executor_run && row_on_event(r->progress, 0, ev, win)) progress = true;
        pthread_mutex_unlock(&g_mu);
        if (card) {
            if (card_on_event(card, idx, started, ev, win)) {
                char *t = xasprintf("Running agent %s...", r->id);
                card_emit(card, t);
                free(t);
            }
            task_card_release(card);
        }
    }
    pthread_mutex_lock(&g_mu);
    bool doing = g_fleet_asked && r->executor_run && agent_calls_event(&r->calls, ev, r->app && r->app->env ? r->app->env->edit_mode : NULL);
    if (r->progress && r->executor_run && ev->message && str_eq(json_get_str(ev->message, "role"), "assistant") &&
        (ev->type == AGENT_EV_MESSAGE_START || ev->type == AGENT_EV_MESSAGE_END)) {
        /* replaceRecentOutputFromContent / resetRecentOutput */
        free(r->recent_tail);
        r->recent_tail = ev->type == AGENT_EV_MESSAGE_END ? ai_message_text(ev->message) : NULL;
        recent_output_locked(r);
        progress = true;
    }
    if (r->progress && r->executor_run && ev->type == AGENT_EV_TURN_START) progress = true;
    if (ev->type == AGENT_EV_TOOL_START || ev->type == AGENT_EV_TURN_START) {
        free(r->activity);
        r->activity = ev->type == AGENT_EV_TOOL_START && ev->tool_name ? xasprintf("running %s", ev->tool_name) : xstrdup("thinking");
    }
    r->last_activity = now_ms();
    if (progress) progress_touch_locked(r);
    bool observed = has_observers();
    if (progress && observed) pp = progress_payload_locked(r);
    if (g_event_observers > 0) {
        evp = json_obj();
        json_set_str(evp, "id", r->id);
        json_set(evp, "event", agent_event_to_json(ev));
    }
    pthread_mutex_unlock(&g_mu);
    if (pp) emit_obs("progress", pp);
    if (evp) emit_obs("event", evp);
    if (progress || doing || ev->type == AGENT_EV_TOOL_START || ev->type == AGENT_EV_TURN_START) notify_change();
}

typedef struct {
    volatile sig_atomic_t *flag;
    agent_t *ag;
    volatile int done;
} watch_t;

static void *cancel_watch(void *p) {
    watch_t *w = p;
    while (!__atomic_load_n(&w->done, __ATOMIC_ACQUIRE)) {
        /* a cancelled task job: the parent's kill (AGENT_KILL_LABEL), kept up until the turn ends, since a run that
         * starts after the cancel clears the agent's abort (a parent finishing before its child's turn began) */
        if (__atomic_load_n(w->flag, __ATOMIC_RELAXED)) agent_abort_kill(w->ag);
        sleep_ms(50);
    }
    return NULL;
}

/* a fresh AgentProgress for an executor run of `r` (task = the prompt the run was given) */
static json_t *progress_new_locked(const aref_t *r, const char *task, const char *assignment) {
    json_t *p = json_obj();
    json_set_int(p, "index", r->index);
    json_set_str(p, "id", r->id);
    json_set_str(p, "agent", r->agent);
    json_set_str(p, "agentSource", agent_source_of(r));
    json_set_str(p, "status", "running");
    json_set_str(p, "task", task ? task : "");
    if (assignment) json_set_str(p, "assignment", assignment);
    if (r->description) json_set_str(p, "description", r->description);
    json_set(p, "recentTools", json_arr());
    json_set(p, "recentOutput", json_arr());
    json_set_int(p, "toolCount", 0);
    json_set_int(p, "requests", 0);
    json_set_int(p, "tokens", 0);
    json_set_int(p, "cost", 0);
    json_set_int(p, "durationMs", 0);
    return p;
}

/* task/executor.ts quiescence barrier: a subagent's run completes only after the background jobs it owns settle.
 * Each settled batch is folded into the run as an async-result follow-up turn (the session's own delivery), so the
 * run's answer is the last turn after every result; a turn that ends stopped (abort) or the caller's cancel ends
 * the wait (teardown reaps the jobs).
 * task.pendingJobs (omp b21bae3d38): `block` answers every turn end (bar a failed one) with a reminder while a job
 * runs; `handoff` (default) passes the run's background bash jobs in a process of their own, and the processes its bash
 * calls left running (shell children), to its spawner, named in the result, so the run returns now; those processes
 * outlive the session's teardown. Jobs that cannot outlive the session (one in its persistent shell, a child agent)
 * still hold it, and a run without a spawner to take them waits as before. */
static void settle_owned_jobs(aref_t *r, app_t *child, volatile sig_atomic_t *cancel) {
    jobs_t *jobs = child->env ? child->env->jobs : NULL;
    if (!jobs) return;
    bool block = str_eq(settings_str("task.pendingJobs", "handoff"), "block");
    for (;;) {
        if ((cancel && *cancel) || r->stop_wait) return;
        const char *stop = json_get_str(last_assistant(child->agent->messages), "stopReason");
        if (str_eq(stop, "aborted")) return;
        if (block && !str_eq(stop, "error") && jobs_running(jobs) > 0) {
            json_t *snap = jobs_snapshot(jobs), *j;
            sb_t list = SB_INIT;
            size_t n = 0;
            json_arr_foreach(snap, i, j) {
                if (!str_eq(json_get_str(j, "status"), "running")) continue;
                const char *label = json_get_str(j, "label");
                sb_appendf(&list, "%s%s", n++ ? ", " : "", json_get_str(j, "id"));
                if (label && *label) sb_appendf(&list, " (%s)", label);
            }
            json_free(snap);
            json_t *c = json_obj();
            json_set_int(c, "count", (int64_t)n);
            json_set_bool(c, "multiple", n > 1);
            json_set_str(c, "jobs", sb_cstr(&list));
            json_set_bool(c, "structured", false);
            json_set_bool(c, "yielded", false);
            json_set_bool(c, "workPool", false);
            sb_free(&list);
            char *t = prompt_render("coding-agent/prompts/system/subagent-jobs-block.md", c);
            json_free(c);
            if (n && t) {
                int rc = app_prompt_notice(child, t);
                free(t);
                if (rc == APP_PROMPT_REFUSED) return;
                continue;
            }
            free(t);
        }
        if (!block) {
            pthread_mutex_lock(&g_mu);
            app_t *spawner = r->spawner;
            pthread_mutex_unlock(&g_mu);
            if (spawner && spawner->env && spawner->env->jobs) {
                json_t *moved = jobs_handoff_bash(jobs, spawner->env->jobs), *x;
                if (json_len(moved)) {
                    pthread_mutex_lock(&g_mu);
                    if (!r->handed_off) r->handed_off = json_arr();
                    json_arr_foreach(moved, i, x) json_push(r->handed_off, json_clone(x));
                    pthread_mutex_unlock(&g_mu);
                }
                json_free(moved);
            }
        }
        if (jobs_undelivered(jobs) > 0 || jobs_has_notices(jobs)) {
            char *t = app_job_results_text(child);
            if (t) {
                app_prompt_hidden(child, t, "async-result");
                free(t);
            }
            continue;
        }
        if (!jobs_running(jobs)) return;
        jobs_wait_any(jobs, cancel, 500);
    }
}

#define UNANSWERED_TOOL_RESULT "Subagent ended after a tool result without answering or yielding"

/* SubagentRunMonitor.hasUnansweredToolResult: the run's latest tool result was never followed by a reply that answers
 * (a completed assistant message with text and no further tool call). The run starts at its last prompt. */
static bool unanswered_tool_result(const json_t *msgs) {
    for (size_t i = json_len(msgs); i > 0; i--) {
        const json_t *m = json_at(msgs, i - 1);
        const char *role = json_get_str(m, "role");
        if (str_eq(role, "toolResult")) return true;
        if (str_eq(role, "user")) return false;
        if (!str_eq(role, "assistant")) continue;
        const char *stop = json_get_str(m, "stopReason");
        if (str_eq(stop, "error") || str_eq(stop, "aborted")) continue;
        bool work = false, text = false;
        const json_t *b;
        json_arr_foreach(json_get_arr(m, "content"), k, b) {
            const char *t = json_get_str(b, "type");
            if (str_eq(t, "toolCall")) work = true;
            else if (str_eq(t, "text") && json_get_str(b, "text")) {
                char *tt = str_trim(json_get_str(b, "text"));
                text |= *tt != 0;
                free(tt);
            }
        }
        if (work) return false; /* calls that never got a result: not this case */
        if (text) return false;
    }
    return false;
}

/* run one prompt on a child session; returns the last assistant text (owned). `executor`: a task spawn or IRC wake
 * run (lifecycle + progress are reported); a user chat turn from the hub (agents_prompt) is not. */
static void deliver_step_report(aref_t *r, const char *report);
static char *attributed_error(const char *message, const json_t *turn);

/* run one prompt on a child session; `steps` (task.steps): the step prompts after `prompt`, each sent once the child
 * delivered the previous one (a clean final message), its report going to the spawner as a progress note */
static char *run_turn_steps(aref_t *r, app_t *child, const char *prompt, volatile sig_atomic_t *cancel, bool *aborted,
                            char **error, bool executor, const char *assignment, const json_t *steps, const json_t *attachments);

static char *run_turn_ex(aref_t *r, app_t *child, const char *prompt, volatile sig_atomic_t *cancel, bool *aborted, char **error,
                         bool executor, const char *assignment) {
    return run_turn_steps(r, child, prompt, cancel, aborted, error, executor, assignment, NULL, NULL);
}

static char *run_turn_steps(aref_t *r, app_t *child, const char *prompt, volatile sig_atomic_t *cancel, bool *aborted,
                            char **error, bool executor, const char *assignment, const json_t *steps, const json_t *attachments) {
    *aborted = false;
    *error = NULL;
    json_t *lc = NULL;
    pthread_mutex_lock(&g_mu);
    r->running = true;
    r->run_started = now_ms();
    r->last_activity = r->run_started;
    r->stop_wait = 0;
    r->cancel = cancel;
    r->executor_run = executor;
    if (executor) {
        if (!r->model && child->model) r->model = xasprintf("%s/%s", child->model->provider, child->model->id);
        json_t *old = r->progress;
        const char *keep_assign = assignment ? assignment : NULL;
        r->progress = progress_new_locked(r, prompt, keep_assign);
        if (old && json_get_str(old, "agentSource")) json_set_str(r->progress, "agentSource", json_get_str(old, "agentSource"));
        json_free(old);
        /* the model the run resolved: its identity and context window (omp sets them before the first request) */
        if (r->model_override) json_set(r->progress, "modelOverride", json_clone(r->model_override));
        if (child->model && child->model->context_window > 0)
            json_set_int(r->progress, "contextWindow", child->model->context_window);
        if (r->model) json_set_str(r->progress, "resolvedModelIdentity", r->model);
        if (r->model) json_set_str(r->progress, "resolvedModel", r->model);
        free(r->recent_tail);
        r->recent_tail = NULL;
        agent_calls_free(&r->calls);
        free(r->run_model), free(r->run_level), free(r->run_error);
        r->run_model = child->model ? xstrdup(child->model->id) : NULL;
        r->run_level = child->model && child->model->reasoning ? xstrdup(child->auto_thinking ? "auto" : effort_name(child->thinking)) : NULL;
        r->run_error = NULL;
        r->active_ms = 0; /* progress (and its active time) is per executor run */
        r->lifecycle_open = true;
        if (has_observers()) lc = lifecycle_payload_locked(r, "started");
    }
    owed_clear(r);
    json_free(r->handed_off); /* each run names the jobs it handed off */
    r->handed_off = NULL;
    strvec_free(&r->sent_run);
    pthread_mutex_unlock(&g_mu);
    if (lc) emit_obs("lifecycle", lc);
    notify_change();
    pthread_t wt;
    watch_t w = {cancel, child->agent, 0};
    bool watching = cancel && pthread_create(&wt, NULL, cancel_watch, &w) == 0;
    agent_subscribe(child->agent, on_child_event, r);
    free(child->cost_refusal);
    child->cost_refusal = NULL;
    /* executor.ts: a stepped run records the prompts it sent (task-steps entries), for --restore */
    if (json_len(steps) && child->session) {
        json_t *d = json_obj();
        json_set(d, "prompts", json_clone(steps));
        json_set_int(d, "sent", 1);
        session_append_custom(child->session, "task-steps", d);
    }
    bool refused = (json_len(attachments) ? app_prompt_attachments(child, prompt, json_clone(attachments)) : app_prompt(child, prompt, NULL)) ==
                   APP_PROMPT_REFUSED;
    settle_owned_jobs(r, child, cancel);
    /* a focused view's empty Enter forced the queue into the continuation */
    while (agent_take_forced_delivery(child->agent) && agent_run_queued(child->agent) == 0) settle_owned_jobs(r, child, cancel);
    for (size_t next = 1; !refused && next < json_len(steps); next++) {
        /* delivered: a clean final message; a failed, aborted or refused step ends the chain with its result */
        const json_t *prev = last_assistant(child->agent->messages);
        if (!str_eq(json_get_str(prev, "stopReason"), "stop") || unanswered_tool_result(child->agent->messages) ||
            (cancel && *cancel) || child->cost_refusal)
            break;
        char *report = prev ? ai_message_text(prev) : NULL;
        char *rt = report ? str_trim(report) : NULL;
        if (rt && *rt) deliver_step_report(r, report);
        free(rt);
        free(report);
        if (child->session) {
            json_t *d = json_obj();
            json_set_int(d, "sent", (int64_t)next + 1);
            session_append_custom(child->session, "task-steps", d);
        }
        refused = app_prompt(child, json_sv(json_at(steps, next)), NULL) == APP_PROMPT_REFUSED;
        settle_owned_jobs(r, child, cancel);
        while (agent_take_forced_delivery(child->agent) && agent_run_queued(child->agent) == 0) settle_owned_jobs(r, child, cancel);
    }
    agent_unsubscribe(child->agent, on_child_event, r);
    __atomic_store_n(&w.done, 1, __ATOMIC_RELEASE);
    if (watching) pthread_join(wt, NULL);
    const json_t *last = last_assistant(child->agent->messages);
    char *text = last ? ai_message_text(last) : xstrdup("");
    const char *stop = json_get_str(last, "stopReason");
    *aborted = str_eq(stop, "aborted") || (cancel && *cancel) || r->stop_wait;
    if (refused) *error = xstrdup(child->prompt_refusal ? child->prompt_refusal : "error");
    else if (str_eq(stop, "error") && json_get_str(last, "errorMessage")) *error = attributed_error(json_get_str(last, "errorMessage"), last);
    /* executor.ts: the cap refused a request mid-run (the loop stops before the model call without throwing): its
     * message is why the run produced no result */
    else if (child->cost_refusal && !*aborted) *error = xstrdup(child->cost_refusal);
    /* executor.ts hasUnansweredToolResult: a turn that stopped after a tool result without answering fails */
    else if (!*aborted && unanswered_tool_result(child->agent->messages)) *error = xstrdup(UNANSWERED_TOOL_RESULT);
    json_t *pp = NULL;
    lc = NULL;
    pthread_mutex_lock(&g_mu);
    int64_t now = now_ms();
    if (executor) {
        r->active_ms += now - r->run_started;
        agent_calls_end(&r->calls);
        if (*error) r->run_error = xstrdup(*error);
        const char *st = *aborted || r->killed ? "aborted" : *error ? "failed" : "completed";
        if (r->progress) {
            json_set_str(r->progress, "status", st);
            json_del(r->progress, "currentTool");
            json_del(r->progress, "currentToolArgs");
            json_del(r->progress, "currentToolIntent");
            json_del(r->progress, "currentToolStartMs");
            json_set_int(r->progress, "durationMs", r->active_ms);
        }
        if (has_observers()) {
            pp = progress_payload_locked(r);
            lc = lifecycle_payload_locked(r, st);
        }
        r->lifecycle_open = false;
        if (!*aborted && !r->killed && !*error) r->accepted_at = now; /* markResultAccepted */
    }
    r->running = false;
    r->executor_run = false;
    r->last_activity = now;
    free(r->gist);
    r->gist = NULL;
    r->cancel = NULL;
    r->aborted = *aborted;
    /* abortReason: the caller's cancel; an internal turn abort names the assistant message's own errorMessage, else no
     * cause, never blaming the caller (omp 52d9707ad2) */
    free(r->abort_reason);
    r->abort_reason = NULL;
    if (*aborted) {
        char *em = str_trim(json_get_str(last, "errorMessage"));
        r->abort_reason = cancel && *cancel ? xstrdup("Cancelled") : *em ? xstrdup(em) : xstrdup("Aborted with no reported cause");
        free(em);
    }
    free(r->activity);
    r->activity = NULL;
    char *trim = str_trim(text);
    if (*trim) {
        free(r->output);
        r->output = xstrdup(trim);
        r->has_output = true;
        r->published_at = now_ms();
    }
    free(trim);
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    if (pp) emit_obs("progress", pp);
    if (lc) emit_obs("lifecycle", lc);
    notify_change();
    return text;
}

static char *run_turn(aref_t *r, app_t *child, const char *prompt, volatile sig_atomic_t *cancel, bool *aborted, char **error) {
    return run_turn_ex(r, child, prompt, cancel, aborted, error, true, NULL);
}

/* task/executor.ts finalize: the run's output lands in `<artifactsDir>/<id>.md` next to its transcript — always for
 * the spawn's own run, for a follow-up turn only when it is a successful, non-empty reply the user or the spawner
 * asked for (publishMessageResult) */
static void publish_output(aref_t *r, const char *text, bool initial, bool ok) {
    if (!initial && (!ok || !text || !*text)) return;
    pthread_mutex_lock(&g_mu);
    char *path = r->session_file && str_ends(r->session_file, ".jsonl")
                     ? xasprintf("%.*s.md", (int)(strlen(r->session_file) - 6), r->session_file)
                     : NULL;
    pthread_mutex_unlock(&g_mu);
    if (!path) return;
    const char *t = text ? text : "";
    if (fs_write(path, t, strlen(t)) != 0) {
        free(path);
        return;
    }
    pthread_mutex_lock(&g_mu);
    free(r->output_path);
    r->output_path = path;
    pthread_mutex_unlock(&g_mu);
}

static char *run_duration(int64_t ms) {
    if (ms < 1000) return xasprintf("%lldms", (long long)ms);
    int64_t s = ms / 1000;
    if (s < 60) return xasprintf("%.1fs", (double)ms / 1000.0);
    if (s < 3600) return xasprintf("%lldm %llds", (long long)(s / 60), (long long)(s % 60));
    return xasprintf("%lldh %lldm", (long long)(s / 3600), (long long)((s % 3600) / 60));
}

/* attributeSubagentError: which provider and model a failed turn ran on, unless the message names the provider */
static char *attributed_error(const char *message, const json_t *turn) {
    char *text = str_trim(message);
    const char *provider = json_get_str(turn, "provider"), *model = json_get_str(turn, "model");
    bool named = provider && *provider;
    for (const char *p = text; named && *p; p++)
        if (!strncasecmp(p, provider, strlen(provider))) named = false;
    char *r = named && model && *model ? xasprintf("[%s/%s] %s", provider, model, message) : xstrdup(message);
    free(text);
    return r;
}

#define INLINE_OUTPUT_CHARS 7500
#define PREVIEW_CHARS 5000

/* the model that served the run (`model`, `fallback` when a retry fallback took over from the configured one: omp
 * 2f908adfab) */
static char *render_summary_ex(const char *id, const char *agent, const char *status, int64_t dur_ms, const char *output,
                               const char *error, const char *abort_reason, const char *model, bool fallback,
                               const json_t *handed, int64_t requests) {
    json_t *c = json_obj();
    json_set_str(c, "id", id);
    json_set_str(c, "agentName", agent);
    json_set_str(c, "status", str_eq(status, "failed") ? "failed (exit 1)" : str_eq(status, "aborted") ? "cancelled" : status);
    if (model && *model) json_set_str(c, "model", model);
    json_set_bool(c, "fallback", fallback);
    char *d = run_duration(dur_ms);
    json_set_str(c, "duration", d);
    free(d);
    char *out = str_trim(output ? output : "");
    if (!*out) { /* formatResultOutputFallback: without output the error is what there is to read */
        free(out);
        out = error && *error ? xstrdup(error) : requests ? xasprintf("(no output) after %lld req", (long long)requests) : xstrdup("(no output)");
        error = NULL;
    }
    size_t olen = utf8_strlen(out);
    bool truncated = olen > INLINE_OUTPUT_CHARS;
    if (truncated) {
        size_t i = 0, cps = 0;
        while (out[i] && cps < PREVIEW_CHARS) {
            uint32_t cp;
            i += (size_t)utf8_decode(out + i, strlen(out + i), &cp);
            cps++;
        }
        json_set_str(c, "preview", "");
        char *head = xstrndup(out, i);
        json_set_str(c, "preview", head);
        free(head);
        json_t *meta = json_obj();
        json_set_int(meta, "lineCount", (int64_t)str_count(out, "\n") + 1);
        char *sz = xasprintf("%.1fKB", (double)strlen(out) / 1024.0);
        json_set_str(meta, "charSize", sz);
        free(sz);
        json_set(c, "meta", meta);
    } else {
        json_set_str(c, "preview", out);
    }
    json_set_bool(c, "truncated", truncated);
    if (error) json_set_str(c, "error", error);
    if (abort_reason) json_set_str(c, "abortReason", abort_reason);
    json_set_bool(c, "resumable", abort_reason != NULL);
    if (json_len(handed)) { /* result-summary.ts handedOffJobs: labels escaped, deadlines as ISO timestamps */
        json_t *hj = json_arr(), *x;
        json_arr_foreach(handed, i, x) {
            json_t *o = json_obj();
            json_set_str(o, "id", json_get_str(x, "id"));
            json_set(o, "label", json_str_own(job_escape_harness_tags(json_get_str(x, "label") ? json_get_str(x, "label") : "")));
            json_set_bool(o, "observeOnly", json_get_bool(x, "observeOnly", false));
            if (json_get(x, "deadlineAt")) json_set(o, "deadline", json_str_own(iso8601_from_ms(json_get_int(x, "deadlineAt", 0))));
            json_push(hj, o);
        }
        json_set(c, "handedOffJobs", hj);
    }
    char *s = prompt_render("coding-agent/prompts/tools/task-summary.md", c);
    json_free(c);
    free(out);
    char *t = str_trim(s);
    free(s);
    return t;
}

static char *render_summary(const char *id, const char *agent, const char *status, int64_t dur_ms, const char *output,
                            const char *error) {
    return render_summary_ex(id, agent, status, dur_ms, output, error, NULL, NULL, false, NULL, 0);
}

/* the serving model of a finished run: the child's current model, a fallback when it is not the one the run began on */
static char *serving_model(const aref_t *r, const app_t *child, bool *fallback) {
    char *m = child && child->model ? xasprintf("%s/%s", child->model->provider, child->model->id) : r->model ? xstrdup(r->model) : NULL;
    *fallback = m && r->model && strcmp(m, r->model) != 0;
    return m;
}

/* the depth of the session that spawned agent `id`: one per parent prefix (`Main` children have none) */
static int spawner_depth(const char *id) {
    int n = 0;
    for (const char *p = id; p && *p; p++) n += *p == '.';
    return n;
}

/* ircEnabled: the spawner's isSessionIrcEnabled */
static char *follow_up_hint(const char *id, bool aborted) {
    json_t *c = json_obj();
    json_set_str(c, "agentId", id);
    json_set_bool(c, "aborted", aborted);
    json_set_bool(c, "isolated", false);
    json_set_bool(c, "ircEnabled", agents_irc_enabled(spawner_depth(id)));
    json_set_bool(c, "resumable", aborted);
    json_set_bool(c, "transcriptAvailable", true);
    char *s = prompt_render("coding-agent/prompts/tools/task-follow-up.md", c);
    json_free(c);
    char *t = str_trim(s);
    free(s);
    return t;
}

typedef struct {
    tool_env_t *env;
    app_t *parent;
    aref_t *ref;
    char *agent, *task, *context, *model;
    json_t *steps; /* task.steps prompts (owned), NULL without steps */
    bool verbatim; /* a lone step: sent as written */
} spawn_t;

static void spawn_free(void *p) {
    spawn_t *s = p;
    free(s->agent);
    free(s->task);
    free(s->context);
    free(s->model);
    json_free(s->steps);
    free(s);
}

/* a ref's registry status: the main session is `running` while its agent loop runs (syncSessionStatus) */
static bool ref_live_running(const aref_t *r) { return r->is_main ? r->app && agent_is_running(r->app->agent) : r->running; }

/* the subagent system prompt (executor.ts buildSubagentSessionOptions): `cwd` is where the child's file tools resolve
 * relative paths; `irc` (peer messaging for the child) renders the Peers roster */
static char *peer_roster_prompt(aref_t *self, const char *agent_body, const char *context, const char *cwd, bool irc) {
    json_t *c = json_obj();
    json_set_str(c, "agent", agent_body ? agent_body : "");
    if (context && *context) json_set_str(c, "context", context);
    if (cwd && *cwd) json_set_str(c, "cwd", cwd);
    json_set_bool(c, "structured", false);
    /* task.pendingJobs as the run applies it: a subagent always has a spawner to hand jobs to */
    json_set_str(c, "pendingJobs", str_eq(settings_str("task.pendingJobs", "handoff"), "block") ? "block" : "handoff");
    if (!irc) {
        char *s = prompt_render("coding-agent/prompts/system/subagent-system-prompt.md", c);
        json_free(c);
        return s;
    }
    json_set_str(c, "ircSelfId", self->id);
    json_t *peers = json_arr();
    /* collectIrcPeerRoster: live refs, running before idle, then newest activity first; at most 20 named */
    pthread_mutex_lock(&g_mu);
    VEC(aref_t *) live = {0};
    for (size_t i = 0; i < g_refs.n; i++) {
        aref_t *r = g_refs.v[i];
        if (r == self || r->gone || !r->app) continue;
        vec_push(&live, r);
    }
    for (size_t i = 1; i < live.n; i++) /* stable insertion sort (tiny lists) */
        for (size_t k = i; k > 0; k--) {
            aref_t *x = live.v[k - 1], *y = live.v[k];
            int ox = ref_live_running(x) ? 0 : 1, oy = ref_live_running(y) ? 0 : 1;
            if (ox < oy || (ox == oy && x->last_activity >= y->last_activity)) break;
            live.v[k - 1] = y;
            live.v[k] = x;
        }
    size_t shown = 0, omitted = 0;
    for (size_t i = 0; i < live.n; i++) {
        aref_t *r = live.v[i];
        if (shown >= 20) {
            omitted++;
            continue;
        }
        json_t *p = json_obj();
        json_set_str(p, "id", r->id);
        /* sdk.ts registers `displayName: agentDisplayName ?? agentKind` ("main" / the agent type), kind main|sub */
        json_set_str(p, "displayName", r->is_main ? "main" : r->agent);
        json_set_str(p, "kind", r->is_main ? "main" : "sub");
        json_set_str(p, "status", ref_live_running(r) ? "running" : "idle");
        if (r->gist) json_set_str(p, "activity", r->gist); /* AgentRegistry.setActivity: the progress gist */
        json_push(peers, p);
        shown++;
    }
    vec_free(&live);
    pthread_mutex_unlock(&g_mu);
    json_set(c, "ircPeers", peers);
    if (omitted) json_set_int(c, "ircOmittedCount", (int64_t)omitted);
    char *s = prompt_render("coding-agent/prompts/system/subagent-system-prompt.md", c);
    json_free(c);
    return s;
}

/* validateAgentCacheRetentionOverrides and the exact-name entry of task.agentCacheRetentionOverrides (omp a6d59f7a2d):
 * *out the agent's value (owned) or NULL; a malformed map or value fails the spawn with omp's message. A `null` entry
 * clears one a lower config layer set. */
static bool cache_retention_override(const char *agent, char **out, char **err) {
    static const char *const VALUES[] = {"auto", "short", "long", "none"};
    *out = NULL;
    json_t *map = settings_get("task.agentCacheRetentionOverrides"), *v;
    if (!map || json_is_null(map)) return true;
    if (!json_is_obj(map)) {
        *err = xasprintf("Invalid task.agentCacheRetentionOverrides: expected a map of agent name to cache retention, got %s.",
                         json_is_arr(map) ? "an array" : json_is_str(map) ? "a string" : json_is_num(map) ? "a number" : "a boolean");
        return false;
    }
    const char *k;
    json_obj_foreach(map, i, k, v) {
        if (json_is_null(v)) continue;
        bool ok = false;
        for (size_t j = 0; j < ARRAY_LEN(VALUES) && !ok; j++) ok = json_is_str(v) && str_eq(json_sv(v), VALUES[j]);
        if (!ok) {
            char *s = json_is_str(v) ? xstrdup(json_sv(v)) : json_dump(v, 0);
            *err = xasprintf("Invalid cache retention for task.agentCacheRetentionOverrides.%s: %s. Expected one of: auto, short, long, none.", k, s);
            free(s);
            return false;
        }
    }
    const char *mine = json_get_str(map, agent);
    if (mine) *out = xstrdup(mine);
    return true;
}

/* builds the child session (on the job thread); NULL + *err on failure */
static app_t *make_child(spawn_t *sp, char **err) {
    json_t *defs = agent_defs_load(sp->env->cwd);
    json_t *def = json_get(defs, sp->agent);
    json_t *msgs = NULL;
    char *model = sp->model ? xstrdup(sp->model) : NULL;
    {
        const char *pat = model ? model : json_get_str(def, "model");
        json_t *mo = NULL;
        if (pat && *pat) { /* role aliases (`@task`) expand to their configured patterns */
            strvec_t parts = mr_configured_patterns(pat);
            if (parts.n) {
                mo = json_arr();
                for (size_t i = 0; i < parts.n; i++) json_push_str(mo, parts.v[i]);
            }
            strvec_free(&parts);
        }
        pthread_mutex_lock(&g_mu);
        json_free(sp->ref->model_override);
        sp->ref->model_override = mo;
        pthread_mutex_unlock(&g_mu);
    }
    /* inbound steering works without messaging; outbound peer coordination needs `write` (executor.ts ircEnabled) */
    bool irc = agents_irc_enabled(spawner_depth(sp->ref->id) + 1);
    json_t *tl = json_get_arr(def, "tools");
    if (irc && json_len(tl)) {
        bool has_write = false;
        json_t *t;
        json_arr_foreach(tl, i, t) if (str_eq(json_sv(t), "write")) has_write = true;
        irc = has_write;
    }
    char *append = peer_roster_prompt(sp->ref, json_get_str(def, "body"), sp->context, sp->env->cwd, irc);
    bool ro = agent_def_read_only(def);
    /* the transcript persists next to the parent's artifacts (omp `<artifactsDir>/<id>.jsonl`) */
    const char *adir = sp->parent && sp->parent->env ? artifacts_dir(sp->parent->env->artifacts) : NULL;
    char *sfile = adir ? xasprintf("%s/%s.jsonl", adir, sp->ref->id) : NULL;
    char *retention = NULL;
    app_t *child = cache_retention_override(sp->agent, &retention, err)
                       ? app_subagent_new_at(sp->parent, sp->agent, model, append, sfile, err)
                       : NULL;
    if (child) child->cache_retention_setting = retention;
    else free(retention);
    pthread_mutex_lock(&g_mu);
    free(sp->ref->session_file);
    sp->ref->session_file = child ? sfile : NULL;
    if (!child) free(sfile);
    free(sp->ref->sys_append);
    sp->ref->sys_append = append;
    sp->ref->read_only = ro;
    free(sp->ref->model);
    sp->ref->model = child && child->model ? xasprintf("%s/%s", child->model->provider, child->model->id) : NULL;
    /* a role alias with no configured patterns (`@task` on the default role) reports the model it resolved to */
    if (child && sp->ref->model && !sp->ref->model_override && (model || json_get_str(def, "model"))) {
        sp->ref->model_override = json_arr();
        json_push_str(sp->ref->model_override, sp->ref->model);
    }
    pthread_mutex_unlock(&g_mu);
    free(model);
    json_free(defs);
    if (child && msgs) {
        json_t *m;
        json_arr_foreach(msgs, i, m) agent_append_message(child->agent, json_clone(m));
    }
    json_free(msgs);
    return child;
}

typedef struct {
    bool broadcast, progress, wake_relay;
} irc_flags_t;
static void deliver(const char *from, const char *to, const char *body, irc_flags_t fl, const char **outcome, char **err);

/* AgentLifecycleManager#enforceIdleCap (task.maxIdleAgents, omp 3308f53110): past the cap, the finished subagents idle
 * longest are parked at once (session released, transcript kept; a message or the hub revives them). Running agents,
 * a session a view holds, one with queued input, running jobs or live children of its own neither count nor park. */
static void enforce_idle_cap(void) {
    int64_t cap = settings_int("task.maxIdleAgents", 16);
    if (cap <= 0) return;
    VEC(aref_t *) idle = {0};
    VEC(app_t *) kill = {0};
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_refs.n; i++) {
        aref_t *r = g_refs.v[i];
        if (r->is_main || !r->owned || !r->app || r->running || r->gone || r->killed || r->pins) continue;
        if (agent_is_running(r->app->agent) || agent_steering_count(r->app->agent) > 0) continue;
        if (r->app->env && r->app->env->jobs && jobs_running(r->app->env->jobs) > 0) continue;
        bool parent = false;
        for (size_t k = 0; k < g_refs.n && !parent; k++) parent = g_refs.v[k]->spawner == r->app && g_refs.v[k]->app;
        if (!parent) vec_push(&idle, r);
    }
    for (size_t i = 1; i < idle.n; i++) /* longest idle first */
        for (size_t j = i; j > 0 && idle.v[j - 1]->last_activity > idle.v[j]->last_activity; j--) {
            aref_t *t = idle.v[j];
            idle.v[j] = idle.v[j - 1];
            idle.v[j - 1] = t;
        }
    for (size_t i = 0; i + (size_t)cap < idle.n; i++) {
        aref_t *r = idle.v[i];
        if (!r->transcript) r->transcript = json_clone(r->app->agent->messages);
        vec_push(&kill, r->app);
        r->app = NULL;
    }
    pthread_mutex_unlock(&g_mu);
    for (size_t i = 0; i < kill.n; i++) app_free(kill.v[i]);
    if (kill.n) notify_change();
    vec_free(&idle);
    vec_free(&kill);
}

/* a task run that never reached its first turn (aborted waiting for a permit, or its session failed to start) settles
 * its pending progress row and stops counting as running (omp 72eaa5c790) */
static void settle_unstarted(aref_t *r, bool aborted, const char *error) {
    json_t *pp = NULL;
    pthread_mutex_lock(&g_mu);
    r->running = false;
    r->aborted = aborted;
    free(r->run_error);
    r->run_error = error ? xstrdup(error) : NULL;
    r->last_activity = now_ms();
    if (r->progress) {
        json_set_str(r->progress, "status", aborted ? "aborted" : "failed");
        progress_touch_locked(r);
        if (has_observers()) pp = progress_payload_locked(r);
    }
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    if (pp) emit_obs("progress", pp);
    notify_change();
}

static char *task_body_run(bgjob_t *job, void *ud, bool *failed) {
    spawn_t *sp = ud;
    aref_t *r = sp->ref;
    volatile sig_atomic_t *cancel = job_cancel_flag(job);
    int64_t t0 = mono_ms();
    job_set_output(job, "queued");
    if (!permit_acquire(cancel)) {
        *failed = true;
        settle_unstarted(r, true, NULL);
        return xasprintf("%s was aborted before it started.", r->id);
    }
    job_set_output(job, "starting");
    char *err = NULL;
    app_t *child = NULL;
    pthread_mutex_lock(&g_mu);
    child = r->app;
    pthread_mutex_unlock(&g_mu);
    if (!child) {
        child = make_child(sp, &err);
        pthread_mutex_lock(&g_mu);
        r->app = child;
        r->owned = child != NULL;
        r->awaiting_assignment = child != NULL;
        pthread_mutex_unlock(&g_mu);
    }
    if (!child) {
        permit_release();
        *failed = true;
        settle_unstarted(r, false, err);
        char *s = render_summary(r->id, sp->agent, "failed", mono_ms() - t0, "", err ? err : "failed to start");
        free(err);
        return s;
    }
    /* a stepped spawn starts on its first step prompt; the rest follow it. A lone step goes out verbatim */
    char *up = sp->verbatim ? xstrdup(sp->task) : tool_subagent_user_prompt(sp->steps ? json_sv(json_at(sp->steps, 0)) : sp->task);
    job_set_output(job, "running");
    pthread_mutex_lock(&g_mu);
    task_card_t *card = card_retain(r->card);
    int cidx = r->card_idx;
    r->run_started = now_ms();
    pthread_mutex_unlock(&g_mu);
    if (card) {
        card_start(card, cidx, child);
        char *t = xasprintf("Running background task %s...", r->id);
        card_emit(card, t);
        free(t);
        task_card_release(card);
    }
    bool aborted;
    char *error = NULL;
    /* this turn carries the assignment: IRC asides parked for it fold in ahead of the message */
    pthread_mutex_lock(&g_mu);
    r->awaiting_assignment = false;
    strvec_t asides = r->early_asides, peers = r->early_peers;
    memset(&r->early_asides, 0, sizeof r->early_asides);
    memset(&r->early_peers, 0, sizeof r->early_peers);
    pthread_mutex_unlock(&g_mu);
    for (size_t i = 0; i < asides.n; i++) {
        json_t *m = msg_user_text(asides.v[i]);
        json_set_bool(m, "synthetic", true);
        json_set_str(m, "customType", "irc");
        agent_append_message(child->agent, m);
    }
    strvec_free(&asides);
    char *text = run_turn_steps(r, child, up, cancel, &aborted, &error, true, sp->task, sp->steps, NULL);
    free(up);
    permit_release();
    publish_output(r, text, true, !aborted && !error);
    owed_job_reply(r->id, r->parent_id);
    for (size_t i = 0; i + 1 < peers.n; i += 2) {
        const char *oc;
        deliver(peers.v[i], r->id, peers.v[i + 1], (irc_flags_t){0}, &oc, NULL);
    }
    strvec_free(&peers);
    const char *status = aborted ? "aborted" : error ? "failed" : "completed";
    *failed = aborted || error;
    bool fb = false;
    char *served = serving_model(r, child, &fb);
    pthread_mutex_lock(&g_mu);
    json_t *handed = r->handed_off ? json_clone(r->handed_off) : NULL;
    char *why = aborted && r->abort_reason ? xstrdup(r->abort_reason) : NULL;
    int64_t requests = json_get_int(r->progress, "requests", 0);
    pthread_mutex_unlock(&g_mu);
    char *sum = render_summary_ex(r->id, sp->agent, status, mono_ms() - t0, text, error, why, served, fb, handed, requests);
    free(why);
    json_free(handed);
    free(served);
    char *hint = follow_up_hint(r->id, aborted);
    char *res = xasprintf("%s\n\n%s", sum, hint);
    free(sum);
    free(hint);
    free(text);
    free(error);
    return res;
}

/* the job body: one subagent run, reported into the spawning task call's card */
static char *task_body(bgjob_t *job, void *ud, bool *failed) {
    spawn_t *sp = ud;
    aref_t *r = sp->ref;
    char *res = task_body_run(job, ud, failed);
    pthread_mutex_lock(&g_mu);
    task_card_t *card = r->card;
    int idx = r->card_idx;
    bool aborted = r->aborted;
    r->card = NULL;
    pthread_mutex_unlock(&g_mu);
    if (card) {
        task_card_settle(card, idx, aborted ? "aborted" : *failed ? "failed" : "completed");
        char *t = xasprintf(*failed ? "Background task %s failed." : "Background task %s complete.", r->id);
        card_emit(card, t);
        free(t);
        task_card_release(card);
    }
    enforce_idle_cap();
    return res;
}

static aref_t *new_ref(tool_env_t *env, const spawn_spec_t *spec, char **err) {
    app_t *parent = env->session;
    const char *pid = parent ? agents_id_of(parent) : NULL;
    char *base = clean_name(spec->name);
    const char *prefix = (!pid || !strcmp(pid, MAIN_AGENT_ID)) ? NULL : pid;
    /* a nested agent's children are written beside it in the shared artifacts folder as `<parent>.<name>` */
    const char *adir = env->artifacts ? artifacts_dir(env->artifacts) : NULL;
    dirlist_t dl = {0};
    bool listed = adir && fs_list_dir(adir, &dl) == 0;
    pthread_mutex_lock(&g_mu);
    char *cand = xstrdup(base);
    for (int n = 2; id_taken_locked(prefix, cand, listed ? &dl : NULL); n++) {
        free(cand);
        cand = xasprintf("%s-%d", base, n);
    }
    char *id = prefix ? xasprintf("%s.%s", prefix, cand) : xstrdup(cand);
    free(cand);
    if (listed) dirlist_free(&dl);
    aref_t *r = xcalloc(1, sizeof *r);
    r->id = id;
    r->agent = xstrdup(spec->agent);
    r->parent_id = pid ? xstrdup(pid) : NULL;
    r->spawner = parent;
    r->running = true;
    r->started_at = now_ms();
    r->card = card_retain(spec->card);
    r->card_idx = spec->card_index;
    r->index = spec->card_index;
    r->last_activity = r->started_at;
    if (spec->card) r->parent_call = xstrdup(spec->card->call_id);
    /* the pending progress row the task call announced (agentSource, task, assignment) */
    if (spec->card) {
        pthread_mutex_lock(&spec->card->mu);
        json_t *row = card_row_locked(spec->card, spec->card_index);
        r->progress = row ? json_clone(row) : NULL;
        pthread_mutex_unlock(&spec->card->mu);
    }
    if (!r->progress) {
        char *up = spec->verbatim ? xstrdup(spec->task ? spec->task : "") : tool_subagent_user_prompt(spec->task);
        r->progress = progress_new_locked(r, up, spec->task);
        json_set_str(r->progress, "status", "pending");
        free(up);
    }
    json_set_str(r->progress, "id", id);
    vec_push(&g_refs, r);
    tui_agent_note_arrival(id, r->started_at); /* name colours follow arrival order (omp 87c9959fe1) */
    if (spec->card) task_card_set_id(spec->card, spec->card_index, id, false);
    pthread_mutex_unlock(&g_mu);
    free(base);
    UNUSED(err);
    notify_change();
    return r;
}

static char *model_of(const json_t *m) {
    if (json_is_str(m)) return xstrdup(json_sv(m));
    if (json_is_arr(m)) {
        json_t *x;
        json_arr_foreach(m, i, x) if (json_is_str(x) && app_resolve_model_pattern(json_sv(x), NULL, NULL)) return xstrdup(json_sv(x));
        if (json_len(m) && json_is_str(json_at(m, 0))) return xstrdup(json_sv(json_at(m, 0)));
    }
    return NULL;
}

static spawn_t *make_spawn(tool_env_t *env, const spawn_spec_t *spec, aref_t *r) {
    spawn_t *sp = xcalloc(1, sizeof *sp);
    sp->env = env;
    sp->parent = env->session;
    sp->ref = r;
    sp->agent = xstrdup(spec->agent);
    sp->task = xstrdup(spec->task ? spec->task : "");
    sp->steps = json_len(spec->steps) ? json_clone(spec->steps) : NULL;
    sp->verbatim = spec->verbatim;
    sp->context = spec->context ? xstrdup(spec->context) : NULL;
    sp->model = model_of(spec->model);
    return sp;
}

int agents_spawn(tool_env_t *env, const spawn_spec_t *spec, char **agent_id, char **job_id, char **err) {
    *agent_id = *job_id = NULL;
    *err = NULL;
    if (!env->jobs || !env->session) {
        *err = xstrdup("Subagents are unavailable in this context");
        return -1;
    }
    aref_t *r = new_ref(env, spec, err);
    spawn_t *sp = make_spawn(env, spec, r);
    char *label = xasprintf("%s", r->id);
    char *jid = jobs_start(env->jobs, "task", r->id, label, r->id, false, task_body, sp, spawn_free);
    free(label);
    if (spec->wave) jobs_set_wave(env->jobs, jid, spec->wave);
    pthread_mutex_lock(&g_mu);
    r->job_id = xstrdup(jid);
    *agent_id = xstrdup(r->id);
    pthread_mutex_unlock(&g_mu);
    *job_id = jid;
    return 0;
}

char *agents_run_blocking(tool_env_t *env, const spawn_spec_t *spec, volatile sig_atomic_t *cancel, bool *failed) {
    char *err = NULL;
    aref_t *r = new_ref(env, spec, &err);
    spawn_t *sp = make_spawn(env, spec, r);
    /* reuse the job body on a stack job-less path: drive through a private job manager */
    jobs_t *tmp = jobs_new();
    char *jid = jobs_start(tmp, "task", r->id, r->id, r->id, false, task_body, sp, spawn_free);
    while (!jobs_wait_any(tmp, NULL, 200) && jobs_running(tmp)) {
        if (cancel && *cancel) jobs_cancel(tmp, NULL);
    }
    json_t *done = jobs_take_finished(tmp);
    json_t *j0 = json_at(done, 0);
    char *res = xstrdup(j0 ? json_get_str(j0, "result") : "(no output)");
    *failed = j0 ? json_get_bool(j0, "failed", false) : true;
    json_free(done);
    free(jid);
    jobs_free(tmp);
    return res;
}

/* ---------- IRC ---------- */

static char *render_irc(const char *from, const char *body, const char *reply_to, bool progress, bool interrupting, bool relay) {
    json_t *c = json_obj();
    json_set_str(c, "from", from);
    json_set_str(c, "message", body);
    if (reply_to) json_set_str(c, "replyTo", reply_to);
    json_set_bool(c, "progress", progress);
    json_set_bool(c, "interrupting", interrupting);
    json_set_bool(c, "relayOnStop", relay);
    char *s = prompt_render("coding-agent/prompts/system/irc-incoming.md", c);
    json_free(c);
    char *t = str_trim(s);
    free(s);
    return t;
}

typedef struct {
    app_t *child;
    aref_t *ref;
    char *from, *text;
    bool to_spawner;
    bool relay; /* the turn's output answers `from` (relayOnStop) */
} wake_t;

static void wake_free(void *p) {
    wake_t *w = p;
    free(w->from);
    free(w->text);
    free(w);
}

static char *wake_body(bgjob_t *job, void *ud, bool *failed) {
    wake_t *w = ud;
    bool aborted;
    char *error = NULL;
    int64_t t0 = mono_ms();
    char *text = run_turn(w->ref, w->child, w->text, job_cancel_flag(job), &aborted, &error);
    *failed = aborted || error;
    if (w->to_spawner) publish_output(w->ref, text, false, !aborted && !error);
    if (w->to_spawner) owed_job_reply(w->ref->id, w->from);
    char *res;
    if (w->to_spawner) {
        bool fb = false;
        char *served = serving_model(w->ref, w->child, &fb);
        pthread_mutex_lock(&g_mu);
        json_t *handed = w->ref->handed_off ? json_clone(w->ref->handed_off) : NULL;
        char *why = aborted && w->ref->abort_reason ? xstrdup(w->ref->abort_reason) : NULL;
        int64_t requests = json_get_int(w->ref->progress, "requests", 0);
        pthread_mutex_unlock(&g_mu);
        char *sum = render_summary_ex(w->ref->id, w->ref->agent, aborted ? "aborted" : error ? "failed" : "completed",
                                      mono_ms() - t0, text, error, why, served, fb, handed, requests);
        free(why);
        json_free(handed);
        free(served);
        char *hint = follow_up_hint(w->ref->id, aborted);
        res = xasprintf("%s\n\n%s", sum, hint);
        free(sum);
        free(hint);
    } else {
        /* relayWakeTurnOutput: answer the sender, unless this turn already answered or promised it an answer */
        char *t = str_trim(text);
        pthread_mutex_lock(&g_mu);
        bool sent = strvec_contains(&w->ref->sent_run, w->from);
        pthread_mutex_unlock(&g_mu);
        if (*t && w->relay && !sent) {
            const char *oc;
            deliver(w->ref->id, w->from, t, (irc_flags_t){.wake_relay = true}, &oc, NULL);
        }
        free(t);
        res = xstrdup("");
    }
    free(text);
    free(error);
    enforce_idle_cap();
    return res;
}

static void owed_job_reply(const char *agent, const char *owner) {
    pthread_mutex_lock(&g_mu);
    aref_t *o = owner ? find_locked(owner) : NULL;
    for (size_t i = 0; o && i < o->owed.n; i++)
        if (str_eq(o->owed.v[i].to, agent)) {
            if (!o->owed.v[i].promised) {
                free(o->owed.v[i].to);
                o->owed.v[i] = o->owed.v[--o->owed.n];
            }
            break;
        }
    pthread_mutex_unlock(&g_mu);
}

/* the records agents_take_messages can take back out of a session's queues: a peer's message, never a parent steer */
static bool is_irc_record(const json_t *m) { return str_eq(json_get_str(m, "customType"), "irc") && json_get_obj(m, "details"); }

/* IrcBridge.hasInterrupts: anything queued but a progress note or a peer's broadcast leg. Only the main agent
 * broadcasts and every subagent descends from it, so a queued broadcast leg is always an ancestor's and interrupts
 * (omp fbeb50d3ae). */
static bool irc_record_direct(const json_t *m) {
    const json_t *d = json_get_obj(m, "details");
    return !json_get_bool(d, "progress", false);
}

static json_t *irc_row(const char *id, const char *from, const char *to, const char *body, int64_t ts, irc_flags_t fl) {
    json_t *m = json_obj();
    json_set_str(m, "id", id);
    json_set_str(m, "from", from);
    json_set_str(m, "to", to);
    json_set_str(m, "body", body);
    json_set_int(m, "ts", ts);
    if (fl.wake_relay) json_set_bool(m, "wakeRelay", true);
    if (fl.broadcast) json_set_bool(m, "broadcast", true);
    if (fl.progress) json_set_bool(m, "progress", true);
    return m;
}

/* the sender's id is an ancestor's descendant: msg.from's parents reach msg.to */
static bool from_descendant_locked(const char *from, const char *to) {
    strvec_t seen = {0};
    bool r = false;
    aref_t *x = find_locked(from);
    for (const char *id = x ? x->parent_id : NULL; id && !strvec_contains(&seen, id); id = (x = find_locked(id)) ? x->parent_id : NULL) {
        if (str_eq(id, to)) {
            r = true;
            break;
        }
        strvec_push(&seen, id);
    }
    strvec_free(&seen);
    return r;
}

/* the recipient's ancestor sent it: `to`'s parent, grandparent, and so on reach `from` */
static bool from_ancestor_locked(const char *from, const char *to) {
    strvec_t seen = {0};
    bool r = false;
    aref_t *x = find_locked(to);
    for (const char *id = x ? x->parent_id : NULL; id && !strvec_contains(&seen, id); id = (x = find_locked(id)) ? x->parent_id : NULL) {
        if (str_eq(id, from)) {
            r = true;
            break;
        }
        strvec_push(&seen, id);
    }
    strvec_free(&seen);
    return r;
}

/* deliver one message; caller does not hold g_mu. *outcome NULL on failure, with *err (owned, if asked) the reason. */
static void deliver(const char *from, const char *to, const char *body, irc_flags_t fl, const char **outcome, char **err) {
    int64_t ts = now_ms();
    pthread_mutex_lock(&g_mu);
    /* a progress note, or a broadcast leg from a peer rather than the recipient's ancestor, asks nothing of the
     * recipient: a busy one reads it at its next step boundary. An ancestor's broadcast interrupts (ends a `wait`) but
     * stays a peer message, answered in its own turn, so it never replaces a finished report (omp fbeb50d3ae,
     * 353a54c32c) */
    bool quiet = fl.progress || (fl.broadcast && !from_ancestor_locked(from, to));
    aref_t *r = find_locked(to);
    if (r && !r->app && !r->gone && !r->killed && r->spawner) {
        /* a parked agent (released past task.maxIdleAgents) is revived when messaged */
        pthread_mutex_unlock(&g_mu);
        char *rerr = NULL;
        agents_revive(to, &rerr);
        free(rerr);
        pthread_mutex_lock(&g_mu);
        r = find_locked(to);
    }
    if (!r || !r->app || r->gone || r->killed) {
        bool known = r != NULL;
        pthread_mutex_unlock(&g_mu);
        *outcome = NULL;
        if (err) {
            *err = known ? xasprintf("Agent \"%s\" has no live session.", to)
                         : xasprintf("Unknown agent \"%s\" \xE2\x80\x94 check the subagent roster or read history:// for known peers.", to);
        }
        return;
    }
    /* IrcBus.unansweredSends: a message back answers what `to` asked `from`; progress only promises an answer */
    aref_t *sender = find_locked(from);
    if (sender && !strvec_contains(&sender->sent_run, to)) strvec_push(&sender->sent_run, to);
    /* a broadcast leg interrupts a reply wait but answers nothing (omp 131c4981f8: #lastReply skips broadcasts) */
    for (size_t i = 0; i < r->owed.n && !fl.broadcast; i++)
        if (str_eq(r->owed.v[i].to, from)) {
            if (fl.progress) {
                r->owed.v[i].promised = true;
                break;
            }
            free(r->owed.v[i].to);
            r->owed.v[i] = r->owed.v[--r->owed.n];
            break;
        }
    char *mid = xasprintf("m%llu", (unsigned long long)++g_msg_seq);
    /* ircWaitAccepts: a pending wait consumes direct messages, and a broadcast from an agent it asked */
    if (r->waiting && (!quiet || (!fl.progress && strvec_contains(&r->wait_asked, from)))) {
        if (!r->inbox) r->inbox = json_arr();
        json_push(r->inbox, irc_row(mid, from, to, body, ts, fl));
        free(mid);
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
        *outcome = "injected";
        return;
    }
    if (r->awaiting_assignment) {
        free(mid);
        if (str_eq(from, r->parent_id)) {
            strvec_push_own(&r->early_asides, render_irc(from, body, NULL, fl.progress, false, false));
            *outcome = "injected";
        } else {
            strvec_push(&r->early_peers, from);
            strvec_push(&r->early_peers, body);
            *outcome = "woken";
        }
        pthread_mutex_unlock(&g_mu);
        return;
    }
    app_t *app = r->app;
    bool running = r->running || agent_is_running(app->agent);
    if (running) {
        bool from_parent = r->parent_id && str_eq(from, r->parent_id);
        bool peer = r->parent_id && (fl.broadcast || (!from_parent && !from_descendant_locked(from, to)));
        pthread_mutex_unlock(&g_mu);
        json_t *m;
        if (from_parent && !peer) {
            /* a parent's message steers: the template, not the incoming envelope; not a record a wait can take */
            json_t *c = json_obj();
            json_set_str(c, "from", from);
            json_set_str(c, "message", body);
            char *txt = prompt_render("coding-agent/prompts/steering/parent-irc.md", c);
            json_free(c);
            m = msg_user_text(txt);
            free(txt);
            /* original sender and body, for transcript presentation only (omp db90c0d96e) */
            json_t *pi = json_obj();
            json_set_str(pi, "from", from);
            json_set_str(pi, "body", body);
            json_set(m, "parentIrc", pi);
            json_set_str(m, "attribution", "agent");
        } else {
            /* a broadcast leg or progress note asks nothing: a busy recipient reads it at its next step boundary */
            char *txt = render_irc(from, body, NULL, fl.progress, !quiet, false);
            m = msg_user_text(txt);
            free(txt);
            json_t *d = irc_row(mid, from, to, body, ts, fl);
            json_set(m, "details", d);
        }
        json_set_bool(m, "synthetic", true);
        if (!(from_parent && !peer)) json_set_str(m, "customType", "irc");
        if (quiet) agent_aside(app->agent, m);
        else agent_steer(app->agent, m);
        free(mid);
        *outcome = "injected";
        return;
    }
    free(mid);
    if (r->is_main) {
        char *txt = render_irc(from, body, NULL, fl.progress, false, false);
        strvec_push_own(&r->pending, txt);
        void (*wake)(void *) = app->wake;
        void *wud = app->wake_ud;
        pthread_mutex_unlock(&g_mu);
        if (wake) wake(wud);
        *outcome = "woken";
        return;
    }
    /* idle subagent: wake it with a turn of its own */
    app_t *spawner = r->spawner;
    if (!spawner || !spawner->env || !spawner->env->jobs) {
        pthread_mutex_unlock(&g_mu);
        *outcome = NULL;
        if (err) *err = xasprintf("Agent \"%s\" has no live session.", to);
        return;
    }
    const char *spawner_id = NULL;
    aref_t *sp = find_app_locked(spawner);
    if (sp) spawner_id = sp->id;
    wake_t *w = xcalloc(1, sizeof *w);
    w->child = app;
    w->ref = r;
    w->from = xstrdup(from);
    /* relays, broadcast legs and progress notes draw no automatic answer */
    w->relay = !fl.wake_relay && !fl.broadcast && !fl.progress;
    w->to_spawner = w->relay && str_eq(from, spawner_id);
    w->text = render_irc(from, body, NULL, fl.progress, false, w->relay);
    r->running = true; /* claimed before the job thread starts */
    char *id = xstrdup(r->id);
    pthread_mutex_unlock(&g_mu);
    char *jid = jobs_start(spawner->env->jobs, "task", id, id, id, false, wake_body, w, wake_free);
    if (!w->to_spawner) jobs_set_quiet(spawner->env->jobs, jid);
    free(jid);
    free(id);
    *outcome = "woken";
}

const char *agents_id_of_env(tool_env_t *env) { return env_id(env); }

const char *agents_deliver_external(app_t *a, const char *from, const char *body, bool progress, bool broadcast, char **err) {
    if (err) *err = NULL;
    char *from_t = str_trim(from ? from : "");
    char *body_t = str_trim(body ? body : "");
    const char *oc = NULL;
    pthread_mutex_lock(&g_mu);
    aref_t *me = a ? find_app_locked(a) : NULL;
    char *to = me ? xstrdup(me->id) : NULL;
    /* a name of this registry would let the host speak for one of this process's own agents */
    bool own = *from_t && find_locked(from_t) != NULL;
    pthread_mutex_unlock(&g_mu);
    if (!to) {
        if (err) *err = xstrdup("This session takes no peer messages.");
    } else if (!*from_t || !*body_t) {
        if (err) *err = xstrdup("A sender and a non-empty body are required.");
    } else if (own || str_eq(from_t, "all")) {
        if (err) *err = xasprintf("\"%s\" names an agent of this process; bridged messages need a name of their own.", from_t);
    } else {
        deliver(from_t, to, body, (irc_flags_t){.progress = progress, .broadcast = broadcast}, &oc, err);
    }
    free(to);
    free(from_t);
    free(body_t);
    return oc;
}

/* AgentSession.applyAgentModelChange's reply: the routed model and the configured effort */
static char *model_control_reply(const char *to, app_t *t) {
    const char *effort = t->auto_thinking ? "auto" : t->model && t->model->reasoning ? effort_name(t->thinking) : NULL;
    return xasprintf("%s: %s/%s (effort: %s).", to, t->model->provider, t->model->id, effort ? effort : "default");
}

char *agents_model_control(tool_env_t *env, const char *named, const char *field, const char *value, bool *is_error) {
    *is_error = true;
    const char *self = env_id(env);
    if (!self) return xstrdup("Peer messaging is unavailable in this session.");
    if (env->plan_mode_active && env->plan_mode_active(env)) return xstrdup("Agent model controls are unavailable in plan mode.");
    /* controlTarget: the live caller or one of its own direct children; a reused id never grants ownership */
    pthread_mutex_lock(&g_mu);
    aref_t *me = find_locked(self);
    app_t *caller = me && !me->gone ? me->app : NULL;
    if (!caller || caller != env->session) {
        pthread_mutex_unlock(&g_mu);
        return xstrdup("Agent model controls require a live, registered tool session.");
    }
    aref_t *t = str_eq(named, self) ? me : find_locked(named);
    if (!t || t->gone || t->killed || !t->app) {
        pthread_mutex_unlock(&g_mu);
        return xasprintf("Agent %s does not have a live session.", named);
    }
    if (t->app != caller && !(t->parent_id && str_eq(t->parent_id, self) && t->spawner == caller)) {
        pthread_mutex_unlock(&g_mu);
        return xstrdup("Agent model controls can change only yourself or a direct child you spawned.");
    }
    app_t *target = t->app;
    char *to = xstrdup(t->id);
    pthread_mutex_unlock(&g_mu);
    char *v = str_trim(value ? value : "");
    char *res = NULL;
    if (!*v) res = xasprintf("agent:// writes to /%s require a non-empty value.", field);
    else if (str_eq(field, "effort")) {
        /* parseCliThinkingLevel: off, the efforts, auto */
        ai_effort_t e;
        bool ok = str_eq(v, "auto") || (effort_parse(v, &e) == 0);
        if (!ok) res = xasprintf("Unknown effort \"%s\". Use off, minimal, low, medium, high, xhigh, max, persistent, auto.", v);
        else if (!target->model) res = xstrdup("Agent session has no active model.");
        else if (str_eq(v, "auto")) app_set_thinking_auto(target);
        else { /* setThinkingLevelWithinCeiling, clamped to the model's supported efforts */
            prewalk_release_handoff(target);
            app_set_thinking_within_ceiling(target, e > EFFORT_PERSISTENT ? EFFORT_OFF : e);
        }
    } else {
        /* resolveModelChange: `kind[:effort]`, a permitted task agent kind */
        char *kind = NULL;
        const char *lv = mr_split_level(v, 0, true, &kind);
        int64_t max_depth = settings_int("task.maxRecursionDepth", 1);
        int depth = env->subagent_depth;
        const char *blocked = env_get("PI_BLOCKED_AGENT");
        json_t *dis = settings_get("task.disabledAgents"), *d;
        bool disabled = false;
        json_arr_foreach(dis, i, d) if (str_eq(json_sv(d), kind)) disabled = true;
        json_t *defs = agent_defs_load(env->cwd);
        const json_t *def = json_get(defs, kind);
        if (max_depth >= 0 && depth >= max_depth)
            res = xasprintf("Cannot spawn another agent at task depth %d; maximum depth is %lld.", depth, (long long)max_depth);
        else if (blocked && *blocked && str_eq(blocked, kind))
            res = xasprintf("Cannot spawn %s agent from within itself (recursion prevention). Use a different agent type.", blocked);
        else if (disabled) res = xasprintf("Agent kind \"%s\" is disabled in settings.", kind);
        else if (!def) res = xasprintf("Unknown agent kind \"%s\". Use a permitted task agent kind, optionally with :effort.", kind);
        else {
            /* selectAgentModel: the first configured pattern that resolves over the available models (only the session's
             * provider when offline) */
            strvec_t pats = app_agent_model_patterns(caller, kind, def, NULL);
            mr_pool_t avail = {0}, pool = {0};
            mr_pool_available(&avail, "chat");
            bool offline = settings_bool("models.offline", false);
            for (size_t i = 0; i < avail.n; i++)
                if (!offline || (target->model && str_eq(avail.v[i]->provider, target->model->provider))) mr_pool_push(&pool, avail.v[i]);
            bool done = false;
            for (size_t i = 0; i < pats.n && !done && !res; i++) {
                mr_result_t r;
                if (mr_resolve_value(pats.v[i], &pool, &r) && r.model) {
                    const char *level = lv ? lv : r.explicit_level ? r.level : json_get_str(def, "thinking");
                    char *err = NULL;
                    if (app_set_model_temporary(target, r.model, level, NULL, &err) != 0) res = err ? err : xstrdup("Agent model change failed.");
                    else {
                        free(err);
                        app_enforce_effort_ceiling(target);
                    }
                    done = true;
                }
                mr_result_clear(&r);
            }
            if (!done && !res) res = xasprintf("Agent kind \"%s\" has no available model for this session.", kind);
            mr_pool_free(&avail);
            mr_pool_free(&pool);
            strvec_free(&pats);
        }
        json_free(defs);
        free(kind);
    }
    free(v);
    if (!res) {
        if (!target->model) res = xstrdup("Agent session has no active model.");
        else {
            *is_error = false;
            res = model_control_reply(to, target);
        }
    }
    free(to);
    return res;
}

/* irc/messaging.ts isIrcEnabled: subagents message unless task.peerMessaging is off; a top-level session while it can
 * spawn peers (task.maxRecursionDepth) */
bool agents_irc_enabled(int depth) {
    if (depth > 0) return settings_bool("task.peerMessaging", true);
    int64_t max = settings_int("task.maxRecursionDepth", 1);
    return max < 0 || depth < max;
}

/* the write result's details for a send: {message: {op: "send", from, to}} (receipts added by the caller) */
static json_t *send_details(const char *from, const char *to) {
    json_t *m = json_obj(), *d = json_obj();
    json_set_str(m, "op", "send");
    json_set_str(m, "from", from);
    json_set_str(m, "to", to);
    json_set(d, "message", m);
    return d;
}

/* IrcBus receipt {to, outcome, error?}: outcome NULL is a failed delivery */
static void push_receipt(json_t *receipts, const char *to, const char *outcome, const char *err) {
    json_t *r = json_obj();
    json_set_str(r, "to", to);
    json_set_str(r, "outcome", outcome ? outcome : "failed");
    if (!outcome && err) json_set_str(r, "error", err);
    json_push(receipts, r);
}

char *agents_send(tool_env_t *env, const char *to, const char *body, bool progress, bool *is_error, json_t **details) {
    *is_error = true;
    *details = NULL;
    const char *self = env_id(env);
    if (!self || !agents_irc_enabled(env->subagent_depth)) return xstrdup("Peer messaging is unavailable in this session.");
    char *from = xstrdup(self);
    char *dest = str_trim(to ? to : "");
    char *trimmed = str_trim(body ? body : "");
    char *res = NULL;
    if (!*dest) res = xstrdup("A recipient is required.");
    else if (progress && str_eq(dest, "all")) res = xstrdup("agent://all broadcasts cannot be ?progress updates.");
    else if (!*trimmed) res = xstrdup("agent:// messages require non-empty content.");
    else if (str_eq(dest, from)) res = xstrdup("Cannot send a message to yourself."), *details = send_details(from, dest);
    free(trimmed);
    bool all = str_eq(dest, "all");
    if (!res && all) {
        /* a subagent's broadcast wakes every live peer for news that is almost never theirs */
        pthread_mutex_lock(&g_mu);
        aref_t *me = find_locked(from);
        bool is_main = me && me->is_main;
        pthread_mutex_unlock(&g_mu);
        if (!is_main) {
            res = xstrdup("Only the main agent can broadcast. Message the one agent that can answer via `agent://<id>`.");
            *details = send_details(from, dest);
        }
    }
    if (res) {
        free(from);
        free(dest);
        return res;
    }
    if (all) {
        strvec_t targets = {0};
        pthread_mutex_lock(&g_mu);
        for (size_t i = 0; i < g_refs.n; i++)
            if (!g_refs.v[i]->gone && g_refs.v[i]->app && !str_eq(g_refs.v[i]->id, from)) strvec_push(&targets, g_refs.v[i]->id);
        pthread_mutex_unlock(&g_mu);
        sb_t b = SB_INIT;
        size_t ok = 0;
        sb_t rows = SB_INIT;
        *details = send_details(from, dest);
        json_t *receipts = json_arr();
        json_set(json_get(*details, "message"), "receipts", receipts);
        for (size_t i = 0; i < targets.n; i++) {
            const char *oc;
            char *err = NULL;
            deliver(from, targets.v[i], body, (irc_flags_t){.broadcast = true}, &oc, &err);
            push_receipt(receipts, targets.v[i], oc, err ? err : "not running");
            if (oc) ok++;
            if (oc) sb_appendf(&rows, "\n- %s: %s", targets.v[i], oc);
            else sb_appendf(&rows, "\n- %s: failed \xE2\x80\x94 %s", targets.v[i], err ? err : "not running");
            free(err);
        }
        if (!targets.n) sb_append(&b, "No live peers to broadcast to.");
        else sb_appendf(&b, "Broadcast delivered to %zu of %zu peer(s).", ok, targets.n);
        sb_append(&b, sb_cstr(&rows));
        sb_free(&rows);
        *is_error = targets.n > 0 && ok == 0;
        strvec_free(&targets);
        free(from);
        free(dest);
        return sb_detach(&b);
    }
    /* an address this registry does not know (a `#room`, or a session the embedder names itself) goes to the host
     * when it bridges IRC; a direct message there is owed an answer like any other, a room post is not */
    app_t *self_app = env->session;
    bool (*irc_out)(void *, const char *, const char *, const char *, bool, char **) =
        self_app ? __atomic_load_n(&self_app->irc_out, __ATOMIC_ACQUIRE) : NULL;
    pthread_mutex_lock(&g_mu);
    bool bridged = irc_out && (dest[0] == '#' || !find_locked(dest));
    pthread_mutex_unlock(&g_mu);
    /* the send's mark is taken before delivery: a reply sent while this is delivered still answers it */
    if (!progress && !(bridged && dest[0] == '#')) {
        pthread_mutex_lock(&g_mu);
        aref_t *me = find_locked(from);
        if (me) {
            size_t i = 0;
            while (i < me->owed.n && !str_eq(me->owed.v[i].to, dest)) i++;
            if (i == me->owed.n) vec_push(&me->owed, ((owed_t){.to = xstrdup(dest)}));
            me->owed.v[i].promised = false;
            me->owed.v[i].sent_at = mono_ms();
            me->owed.v[i].external = bridged;
        }
        pthread_mutex_unlock(&g_mu);
    }
    if (bridged) {
        char *text = NULL;
        const bool ok = irc_out(self_app->irc_out_ud, from, dest, body, progress, &text);
        if (!ok) {
            pthread_mutex_lock(&g_mu);
            aref_t *me = find_locked(from);
            for (size_t i = 0; me && i < me->owed.n; i++)
                if (str_eq(me->owed.v[i].to, dest)) {
                    free(me->owed.v[i].to);
                    me->owed.v[i] = me->owed.v[--me->owed.n];
                    break;
                }
            pthread_mutex_unlock(&g_mu);
        }
        *is_error = !ok;
        *details = send_details(from, dest);
        json_t *receipts = json_arr();
        push_receipt(receipts, dest, ok ? "delivered" : NULL, text);
        json_set(json_get(*details, "message"), "receipts", receipts);
        res = text ? text : ok ? xasprintf("Delivered to %s.", dest) : xasprintf("Failed: %s could not be reached.", dest);
        free(from);
        free(dest);
        return res;
    }
    const char *oc;
    char *err = NULL;
    deliver(from, dest, body, (irc_flags_t){.progress = progress}, &oc, &err);
    *details = send_details(from, dest);
    json_t *receipts = json_arr();
    push_receipt(receipts, dest, oc, err);
    json_set(json_get(*details, "message"), "receipts", receipts);
    if (oc) {
        *is_error = false;
        res = xasprintf("Delivered to %s.", dest);
    } else {
        pthread_mutex_lock(&g_mu);
        aref_t *me = find_locked(from);
        for (size_t i = 0; me && i < me->owed.n; i++)
            if (str_eq(me->owed.v[i].to, dest)) {
                free(me->owed.v[i].to);
                me->owed.v[i] = me->owed.v[--me->owed.n];
                break;
            }
        pthread_mutex_unlock(&g_mu);
        res = xasprintf("Failed: %s is not running. %s", dest, err ? err : "");
        char *t = str_trim(res); /* trimEnd */
        free(res);
        res = t;
    }
    free(err);
    free(from);
    free(dest);
    return res;
}

static int cmp_irc_ts(const void *a, const void *b) {
    const json_t *x = *(const json_t *const *)a, *y = *(const json_t *const *)b;
    int64_t tx = json_get_int(x, "ts", 0), ty = json_get_int(y, "ts", 0);
    if (tx != ty) return tx < ty ? -1 : 1;
    /* mN ids number sends within one millisecond */
    const char *ix = json_get_str(x, "id"), *iy = json_get_str(y, "id");
    size_t lx = ix ? strlen(ix) : 0, ly = iy ? strlen(iy) : 0;
    if (lx != ly) return lx < ly ? -1 : 1;
    return strcmp(ix ? ix : "", iy ? iy : "");
}

/* the mail a wait's bus waiter took (oldest first), NULL when none */
static json_t *agents_take_inbox(tool_env_t *env) {
    const char *self = env_id(env);
    if (!self) return NULL;
    pthread_mutex_lock(&g_mu);
    aref_t *r = find_locked(self);
    json_t *rows = r && r->inbox && json_len(r->inbox) ? r->inbox : NULL;
    if (rows) r->inbox = NULL;
    pthread_mutex_unlock(&g_mu);
    if (!rows) return NULL;
    /* oldest first */
    size_t n = json_len(rows);
    json_t **v = xcalloc(n, sizeof *v);
    for (size_t i = 0; i < n; i++) v[i] = json_clone(json_at(rows, i));
    xqsort(v, n, sizeof *v, cmp_irc_ts);
    json_free(rows);
    rows = json_arr();
    for (size_t i = 0; i < n; i++) json_push(rows, v[i]);
    free(v);
    return rows;
}

/* wait.ts handOffMail (omp 7b42b1be60): the messages a wait consumed become user turns of the caller's own session,
 * injected right after the wait returns (IrcBridge.deliverIrcMessage while streaming: a parent's message steers through
 * the parent template, any other one is an agent-attributed irc-incoming record; broadcast legs and progress notes
 * join as asides). True when a message that ends a wait now waits for the caller: mail handed over here, or a direct
 * message already queued in its session (IrcBridge.hasInterrupts). */
bool agents_wait_hand_off(tool_env_t *env) {
    json_t *rows = agents_take_inbox(env);
    const char *self = env_id(env);
    pthread_mutex_lock(&g_mu);
    aref_t *r = self ? find_locked(self) : NULL;
    app_t *app = r ? r->app : NULL;
    char *parent = r && r->parent_id ? xstrdup(r->parent_id) : NULL;
    pthread_mutex_unlock(&g_mu);
    if (!app || !app->agent) {
        free(parent);
        bool any = json_len(rows) > 0;
        json_free(rows);
        return any;
    }
    const json_t *row;
    json_arr_foreach(rows, i, row) {
        const char *from = json_get_str(row, "from"), *body = json_get_str(row, "body");
        irc_flags_t fl = {.wake_relay = json_get_bool(row, "wakeRelay", false),
                          .broadcast = json_get_bool(row, "broadcast", false),
                          .progress = json_get_bool(row, "progress", false)};
        pthread_mutex_lock(&g_mu);
        bool quiet = fl.progress || (fl.broadcast && !from_ancestor_locked(from, self));
        bool from_parent = parent && str_eq(from, parent);
        bool peer = parent && (fl.broadcast || (!from_parent && !from_descendant_locked(from, self)));
        pthread_mutex_unlock(&g_mu);
        json_t *m;
        if (from_parent && !peer) {
            json_t *c = json_obj();
            json_set_str(c, "from", from);
            json_set_str(c, "message", body);
            char *txt = prompt_render("coding-agent/prompts/steering/parent-irc.md", c);
            json_free(c);
            m = msg_user_text(txt);
            free(txt);
            json_t *pi = json_obj();
            json_set_str(pi, "from", from);
            json_set_str(pi, "body", body);
            json_set(m, "parentIrc", pi);
        } else {
            char *txt = render_irc(from, body, json_get_str(row, "replyTo"), fl.progress, !quiet, false);
            m = msg_user_text(txt);
            free(txt);
            json_set(m, "details", json_clone(row));
            json_set_str(m, "customType", "irc");
        }
        json_set_str(m, "attribution", "agent");
        json_set_bool(m, "synthetic", true);
        if (quiet) agent_aside(app->agent, m);
        else agent_steer(app->agent, m);
    }
    free(parent);
    bool handed = json_len(rows) > 0;
    json_free(rows);
    if (handed) return true;
    json_t *direct = agent_peek_records(app->agent, is_irc_record, irc_record_direct);
    bool queued = json_len(direct) > 0;
    json_free(direct);
    return queued;
}

void agents_wait_enter(tool_env_t *env, const strvec_t *asked, const strvec_t *watched) {
    const char *self = env_id(env);
    if (!self) return;
    pthread_mutex_lock(&g_mu);
    aref_t *r = find_locked(self);
    if (r) {
        r->waiting++;
        strvec_free(&r->wait_asked);
        strvec_free(&r->wait_watched);
        for (size_t i = 0; asked && i < asked->n; i++) strvec_push(&r->wait_asked, asked->v[i]);
        for (size_t i = 0; watched && i < watched->n; i++) strvec_push(&r->wait_watched, watched->v[i]);
        r->wait_since = mono_ms();
    }
    pthread_mutex_unlock(&g_mu);
}

void agents_wait_leave(tool_env_t *env) {
    const char *self = env_id(env);
    if (!self) return;
    pthread_mutex_lock(&g_mu);
    aref_t *r = find_locked(self);
    if (r && r->waiting > 0) r->waiting--;
    if (r && !r->waiting) {
        strvec_free(&r->wait_asked);
        strvec_free(&r->wait_watched);
    }
    pthread_mutex_unlock(&g_mu);
}

void agents_user_wait(tool_env_t *env, bool on) {
    const char *self = env_id(env);
    if (!self) return;
    pthread_mutex_lock(&g_mu);
    aref_t *r = find_locked(self);
    if (r) r->user_waits = on ? r->user_waits + 1 : MAX(0, r->user_waits - 1);
    pthread_mutex_unlock(&g_mu);
}

bool agents_awaits_blocked(const agents_hold_t *holds, size_t n, const char *agent, const char *target) {
    VEC(const agents_hold_t *) blocked = {0};
    for (size_t i = 0; i < n; i++)
        if (!str_eq(holds[i].id, target)) vec_push(&blocked, &holds[i]);
    /* drop the agents with a way out; each one dropped may be another's way out */
    for (bool dropped = true; dropped;) {
        dropped = false;
        for (size_t i = blocked.n; i-- > 0;) {
            bool stuck = true;
            for (size_t k = 0; k < blocked.v[i]->awaited->n && stuck; k++) {
                const char *id = blocked.v[i]->awaited->v[k];
                stuck = str_eq(id, target);
                for (size_t m = 0; m < blocked.n && !stuck; m++) stuck = str_eq(blocked.v[m]->id, id);
            }
            if (stuck) continue;
            blocked.v[i] = blocked.v[--blocked.n];
            dropped = true;
        }
    }
    /* walk outward from `target`: agents it never reaches block only each other, it cannot free them */
    strvec_t reached = {0};
    strvec_push(&reached, target);
    bool found = false;
    for (size_t i = 0; i < reached.n && !found; i++)
        for (size_t k = blocked.n; k-- > 0;) {
            if (!strvec_contains(blocked.v[k]->awaited, reached.v[i])) continue;
            found |= str_eq(blocked.v[k]->id, agent);
            strvec_push(&reached, blocked.v[k]->id);
            blocked.v[k] = blocked.v[--blocked.n];
        }
    strvec_free(&reached);
    vec_free(&blocked);
    return found;
}

/* AgentAwaits.blocksOn: `agent` cannot act on a message `target` sent at `sent_at` until `target` finishes; a wait it entered
 * before the message is interrupted by it */
static bool await_blocks_locked(const aref_t *agent, const char *target, int64_t sent_at) {
    VEC(agents_hold_t) holds = {0};
    for (size_t i = 0; i < g_refs.n; i++) {
        const aref_t *r = g_refs.v[i];
        if (r->gone || !r->waiting || !r->wait_watched.n || (r == agent && r->wait_since < sent_at)) continue;
        vec_push(&holds, ((agents_hold_t){r->id, &r->wait_watched}));
    }
    bool blocked = agents_awaits_blocked(holds.v, holds.n, agent->id, target);
    vec_free(&holds);
    return blocked;
}

void agents_pending_replies(tool_env_t *env, agents_replies_t *out) {
    memset(out, 0, sizeof *out);
    const char *self = env_id(env);
    if (!self) return;
    pthread_mutex_lock(&g_mu);
    aref_t *me = find_locked(self);
    int64_t since = me && me->app && me->app->agent ? me->app->agent->run_started_mono : 0;
    for (size_t i = 0; me && i < me->owed.n; i++) {
        const owed_t *o = &me->owed.v[i];
        if (o->sent_at < since) continue;
        /* the host answers for an address it bridged: the sender waits for it like for a running peer */
        if (o->external) {
            strvec_push(&out->from, o->to);
            continue;
        }
        aref_t *p = find_locked(o->to);
        bool session = p && p->app && !p->gone && !p->killed;
        if (session && await_blocks_locked(p, self, o->sent_at)) strvec_push(&out->blocked, o->to);
        else if (session && p->user_waits) strvec_push(&out->on_user, o->to);
        else if (session && (o->promised || ref_live_running(p))) strvec_push(&out->from, o->to);
        else strvec_push(&out->stopped, o->to);
    }
    pthread_mutex_unlock(&g_mu);
}

void agents_replies_free(agents_replies_t *r) {
    strvec_free(&r->from);
    strvec_free(&r->blocked);
    strvec_free(&r->on_user);
    strvec_free(&r->stopped);
}

char *agents_take_pending_for(app_t *a) {
    char *r = NULL;
    pthread_mutex_lock(&g_mu);
    aref_t *ref = find_app_locked(a);
    if (ref && ref->pending.n) {
        r = strvec_join(&ref->pending, "\n\n");
        strvec_free(&ref->pending);
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

bool agents_has_pending(app_t *a) {
    pthread_mutex_lock(&g_mu);
    aref_t *ref = find_app_locked(a);
    bool r = ref && ref->pending.n;
    pthread_mutex_unlock(&g_mu);
    return r;
}

/* ---------- reads ---------- */

static char *json_path_extract(const char *raw, const char *path, char **err) {
    json_t *j = json_parse_str(raw);
    if (!j) {
        *err = xstrdup("output is not valid JSON");
        return NULL;
    }
    strvec_t segs = str_split(path, "/");
    const json_t *cur = j;
    for (size_t i = 0; i < segs.n && cur; i++) {
        if (!*segs.v[i]) continue;
        if (json_is_arr(cur)) {
            char *end;
            long k = strtol(segs.v[i], &end, 10);
            cur = *end || k < 0 ? NULL : json_at(cur, (size_t)k);
        } else if (json_is_obj(cur)) {
            cur = json_get(cur, segs.v[i]);
        } else {
            cur = NULL;
        }
    }
    strvec_free(&segs);
    char *r = !cur ? xstrdup("null") : json_is_str(cur) ? xstrdup(json_sv(cur)) : json_dump(cur, 2);
    json_free(j);
    return r;
}

static const json_t *ref_messages(aref_t *r) { return r->app ? r->app->agent->messages : r->transcript; }

/* a context that starts at a compaction summary: its earlier turns live only in the session file */
static bool compacted_context(const json_t *msgs) {
    const json_t *m;
    json_arr_foreach(msgs, i, m) if (json_get_bool(m, "historyRewrite", false)) return true;
    return false;
}

/* the ref's whole transcript for history:// (omp bbd292745c): its messages, or, once its context was compacted, the
 * session branch's display transcript with every compacted turn (live: the bound session; parked: its session file
 * read-only). *owned is set when the result is a fresh array. */
static const json_t *ref_transcript(aref_t *r, json_t **owned) {
    *owned = NULL;
    const json_t *msgs = ref_messages(r);
    if (!compacted_context(msgs)) return msgs;
    if (r->app && r->app->session) *owned = session_transcript(r->app->session);
    else if (!r->app && r->session_file) {
        char *err = NULL;
        session_t *ss = session_open(r->session_file, &err);
        free(err);
        if (ss) {
            *owned = session_transcript(ss);
            session_free(ss);
        }
    }
    return *owned && json_len(*owned) ? *owned : msgs;
}

static char *last_text_of(const json_t *msgs) {
    for (size_t i = json_len(msgs); i > 0; i--) {
        const json_t *m = json_at(msgs, i - 1);
        if (!str_eq(json_get_str(m, "role"), "assistant")) continue;
        char *t = ai_message_text(m);
        char *tt = str_trim(t);
        free(t);
        if (*tt) return tt;
        free(tt);
    }
    return NULL;
}

char *agents_locate_output(const char *id) {
    size_t n = strlen(id);
    if (n && id[n - 1] == '/') n--; /* agent://<id>/ has no path extraction */
    if (!n || memchr(id, '/', n) || strpbrk(id, "?#")) return NULL;
    char *want = xstrndup(id, n);
    char *res = NULL;
    if (strcmp(want, "all") != 0) {
        pthread_mutex_lock(&g_mu);
        aref_t *r = find_any_locked(want);
        if (r && !r->is_main && !r->running && r->output_path && fs_is_file(r->output_path)) res = xstrdup(r->output_path);
        pthread_mutex_unlock(&g_mu);
    }
    free(want);
    return res;
}
/* `!rawContent.trim()` */
static bool blank_text(const char *s) {
    for (; s && *s; s++)
        if (!isspace((unsigned char)*s)) return false;
    return true;
}


char *agents_read_output(const char *id_and_path, char **err) {
    *err = NULL;
    const char *slash = strchr(id_and_path, '/');
    char *id = slash ? xstrndup(id_and_path, (size_t)(slash - id_and_path)) : xstrdup(id_and_path);
    const char *path = slash && slash[1] ? slash + 1 : NULL;
    char *res = NULL;
    if (!*id) *err = xstrdup("agent:// URL requires an output ID: agent://<id>");
    else if (str_eq(id, "all")) *err = xstrdup("agent://all is write-only; use it to broadcast a message.");
    if (*err) {
        free(id);
        return NULL;
    }
    pthread_mutex_lock(&g_mu);
    aref_t *r = find_any_locked(id);
    if (!r || (r->is_main && r->gone)) {
        sb_t b = SB_INIT;
        size_t k = 0;
        for (size_t i = 0; i < g_refs.n && k < 5; i++)
            if (!g_refs.v[i]->is_main) sb_appendf(&b, "%s%s", k++ ? ", " : "", g_refs.v[i]->id);
        *err = b.len ? xasprintf("Not found: %s\nDid you mean: %s", id, sb_cstr(&b)) : xasprintf("Not found: %s\nList agents with history://", id);
        sb_free(&b);
    } else if (r->is_main && path) { /* a main agent never publishes an output (omp 8ae2a28308) */
        *err = xasprintf("%s is a main agent; it publishes no output. Read agent://%s for its progress.", r->id, r->id);
    } else if (!r->is_main && r->has_output && !(r->running && !path) && (path || !blank_text(r->output))) {
        res = path ? json_path_extract(r->output, path, err) : xstrdup(r->output);
    } else if (!r->is_main && r->has_output && r->running) {
        /* agent-url-superseded.md: the file is the previous run's result; unmarked, a reader takes it as current */
        char *age = run_duration(now_ms() - r->published_at);
        json_t *c = json_obj();
        json_set_str(c, "id", r->id);
        json_set_str(c, "age", age);
        json_set_bool(c, "transcript", true);
        char *note = prompt_render("coding-agent/prompts/tools/agent-url-superseded.md", c);
        json_free(c);
        res = xasprintf("%s%s%s", note ? note : "", note && *note && !str_ends(note, "\n") ? "\n" : "", r->output);
        free(note);
        free(age);
    } else if (path) {
        *err = xasprintf("Output %s is not published yet (status: %s); read agent://%s for its progress.", r->id,
                         r->running ? "running" : "idle", r->id);
    } else {
        /* a run that failed or was cancelled can publish an empty output: a blank read would pass for success, so it
         * shows what the agent did instead */
        json_t *c = json_obj();
        json_set_str(c, "id", r->id);
        json_set_str(c, "status", ref_live_running(r) ? "running" : r->aborted ? "aborted" : "idle");
        json_set_bool(c, "publishedEmpty", !r->is_main && r->has_output && !r->running);
        json_set_bool(c, "main", r->is_main);
        json_set_bool(c, "transcript", true); /* history:// reads this instance's agents, all local here */
        json_set(c, "sections", json_arr());
        char *lt = last_text_of(ref_messages(r));
        if (lt) json_set_str(c, "lastText", lt);
        json_set_bool(c, "empty", !lt);
        free(lt);
        char *s = prompt_render("coding-agent/prompts/tools/agent-url-progress.md", c);
        json_free(c);
        res = s;
    }
    pthread_mutex_unlock(&g_mu);
    free(id);
    return res;
}

static const char *ref_status_locked(const aref_t *r);

char *agents_history(const char *id, bool reader_drops_thinking, char **err) {
    *err = NULL;
    char *res = NULL;
    pthread_mutex_lock(&g_mu);
    if (!id || !*id) {
        sb_t b = SB_INIT;
        for (size_t i = 0; i < g_refs.n; i++) {
            aref_t *r = g_refs.v[i];
            if (r->is_main) continue;
            const char *st = r->running ? "running" : r->aborted ? "aborted" : r->app ? "idle" : "parked";
            sb_appendf(&b, "%shistory://%s — %s (%s)%s%s", b.len ? "\n" : "", r->id, r->agent, st,
                       r->parent_id ? " — spawned by " : "", r->parent_id ? r->parent_id : "");
        }
        res = b.len ? sb_detach(&b) : (sb_free(&b), xstrdup("No registered agents."));
    } else {
        /* history://<id>?detail=&budget=&turns= (history-protocol.ts historyViewOptions) */
        const char *q = strchr(id, '?');
        char *name = q ? xstrndup(id, (size_t)(q - id)) : xstrdup(id);
        aref_t *r = find_any_locked(name);
        if (!r || r->is_main) {
            sb_t known = SB_INIT;
            for (size_t i = 0; i < g_refs.n; i++)
                if (!g_refs.v[i]->is_main && !g_refs.v[i]->gone) sb_appendf(&known, "%s%s", known.len ? ", " : "", g_refs.v[i]->id);
            *err = xasprintf("Unknown agent: %s\nKnown agents: %s\nList all with history://", name, known.len ? known.s : "none");
            sb_free(&known);
        } else {
            char *title = xasprintf("# %s (%s)", r->id, ref_status_locked(r));
            tv_opts_t o;
            if (tv_history_options(q ? q + 1 : NULL, title, reader_drops_thinking, &o, err)) {
                json_t *owned;
                res = tv_render_messages(ref_transcript(r, &owned), &o);
                json_free(owned);
            }
            free(title);
        }
        free(name);
    }
    pthread_mutex_unlock(&g_mu);
    return res;
}

json_t *agents_running(void) {
    json_t *arr = json_arr();
    pthread_mutex_lock(&g_mu);
    int64_t now = now_ms();
    for (size_t i = 0; i < g_refs.n; i++) {
        aref_t *r = g_refs.v[i];
        if (r->is_main || r->gone || !r->running) continue;
        json_t *o = json_obj();
        json_set_str(o, "id", r->id);
        json_set_str(o, "agent", r->agent);
        json_set_int(o, "ageMs", now - r->run_started);
        if (r->activity) json_set_str(o, "activity", r->activity);
        if (r->job_id) json_set_str(o, "jobId", r->job_id);
        json_push(arr, o);
    }
    pthread_mutex_unlock(&g_mu);
    return arr;
}

bool agents_cancel(const char *id) {
    bool ok = false;
    pthread_mutex_lock(&g_mu);
    aref_t *r = find_locked(id);
    if (r && !r->is_main && r->running && r->cancel) {
        *r->cancel = 1;
        ok = true;
    } else if (r && !r->is_main && r->running && r->app) {
        agent_abort_kill(r->app->agent);
        ok = true;
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}

/* ---------- Agent Hub / session focus / RPC (omp AgentRegistry + AgentLifecycleManager subset) ---------- */

static const char *ref_status_locked(const aref_t *r) {
    if (r->killed) return "aborted";
    if (r->running) return "running";
    if (!r->app) return "parked";
    return "idle";
}

/* listed refs: every subagent of the live roster (Main and refs released with their session excluded) */
static bool listed_locked(const aref_t *r) { return !r->is_main && !r->gone; }

static json_t *ref_json_locked(const aref_t *r) {
    json_t *o = json_obj();
    json_set_str(o, "id", r->id);
    json_set_str(o, "displayName", r->agent);
    json_set_str(o, "kind", "sub");
    if (r->parent_id) json_set_str(o, "parentId", r->parent_id);
    json_set_str(o, "status", ref_status_locked(r));
    json_set_int(o, "createdAt", r->started_at);
    json_set_int(o, "lastActivity", r->last_activity ? r->last_activity : r->started_at);
    if (r->gist && r->running) json_set_str(o, "activity", r->gist);
    json_set_str(o, "agent", r->agent);
    if (r->model) json_set_str(o, "model", r->model);
    if (r->app) {
        json_set_str(o, "thinking", effort_name(r->app->thinking));
        if (r->app->model) {
            json_set_bool(o, "reasoning", r->app->model->reasoning);
            json_set_int(o, "contextWindow", r->app->model->context_window);
        }
    }
    json_set_bool(o, "live", r->app != NULL);
    if (r->session_file) json_set_str(o, "sessionFile", r->session_file);
    if (r->output_path) json_set_str(o, "outputPath", r->output_path);
    if (r->read_only) json_set_bool(o, "readOnly", true);
    if (r->parent_call) json_set_str(o, "parentToolCallId", r->parent_call);
    if (r->job_id) json_set_str(o, "jobId", r->job_id);
    if (r->progress) {
        json_t *p = json_clone(r->progress);
        /* a running executor's active time as of now (omp reports it as of its last coalesced progress tick) */
        if (r->executor_run && r->running) json_set_int(p, "durationMs", r->active_ms + now_ms() - r->run_started);
        json_set(o, "progress", p);
    }
    return o;
}

json_t *agents_list(void) {
    json_t *arr = json_arr();
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_refs.n; i++)
        if (listed_locked(g_refs.v[i])) json_push(arr, ref_json_locked(g_refs.v[i]));
    pthread_mutex_unlock(&g_mu);
    return arr;
}

json_t *agents_fleet(void) {
    json_t *arr = json_arr();
    pthread_mutex_lock(&g_mu);
    g_fleet_asked = true;
    for (size_t i = 0; i < g_refs.n; i++) {
        const aref_t *r = g_refs.v[i];
        if (!listed_locked(r)) continue;
        json_t *o = json_obj();
        const json_t *p = r->progress;
        const char *status = ref_status_locked(r), *run = json_get_str(p, "status"), *text;
        bool active = str_eq(run, "running") || str_eq(run, "pending");
        json_set_str(o, "id", r->id);
        json_set_str(o, "status", status);
        json_set_str(o, "type", r->agent);
        json_set_int(o, "createdAt", r->started_at);
        json_set_int(o, "lastActivity", r->last_activity ? r->last_activity : r->started_at);
        if (r->parent_id) json_set_str(o, "parentId", r->parent_id);
        if (r->parent_call) json_set_str(o, "parentToolCallId", r->parent_call);
        if (r->job_id) json_set_str(o, "jobId", r->job_id);
        if (r->gist && r->running) json_set_str(o, "activity", r->gist);
        json_set_bool(o, "live", r->app != NULL);
        json_set_bool(o, "openable", r->app || r->session_file || r->transcript);
        bool consumed;
        char *why = NULL;
        const char *job = r->job_id && r->spawner && r->spawner->env ? jobs_outcome(r->spawner->env->jobs, r->job_id, &consumed, &why) : NULL;
        if (job) {
            json_set_str(o, "job", job);
            json_set_bool(o, "consumed", consumed);
        }
        if (why || r->run_error) json_set_str(o, "error", why ? why : r->run_error);
        free(why);
        size_t unread = json_len(r->inbox) + r->pending.n + r->early_asides.n + r->early_peers.n / 2;
        if (unread) json_set_int(o, "unread", (int64_t)unread);
        if (r->app && r->app->model) {
            json_set_str(o, "model", r->app->model->id);
            if (r->app->model->reasoning) json_set_str(o, "level", effort_name(r->app->thinking));
        }
        if (r->run_model) json_set_str(o, "runModel", r->run_model);
        if (r->run_level) json_set_str(o, "runLevel", r->run_level);
        if (run) {
            json_set_str(o, "run", active ? "active" : run);
            json_set_bool(o, "queued", str_eq(run, "pending"));
            json_set_int(o, "durationMs", r->executor_run && r->running ? r->active_ms + now_ms() - r->run_started : json_get_int(p, "durationMs", 0));
            json_set_int(o, "tools", json_get_int(p, "toolCount", 0));
            json_set_int(o, "tokens", json_get_int(p, "tokens", 0));
            json_set_int(o, "contextTokens", json_get_int(p, "contextTokens", 0));
            json_set_int(o, "contextWindow", json_get_int(p, "contextWindow", 0));
            json_set_num(o, "cost", json_get_num(p, "cost", 0));
            if (json_len(json_get_arr(p, "recentOutput"))) json_set(o, "said", json_clone(json_get_arr(p, "recentOutput")));
            text = r->description ? r->description : json_get_str(p, "assignment") ? json_get_str(p, "assignment") : json_get_str(p, "task");
            if (text) json_set_str(o, "task", text);
        }
        if (r->calls.added || r->calls.removed) {
            json_set_int(o, "added", r->calls.added);
            json_set_int(o, "removed", r->calls.removed);
        }
        json_set(o, "calls", agent_calls_json(&r->calls));
        json_push(arr, o);
    }
    pthread_mutex_unlock(&g_mu);
    return arr;
}

void agents_touch(void) {
    if (g_fleet_asked) notify_change();
}

bool agents_stop_turn(const char *id) {
    pthread_mutex_lock(&g_mu);
    aref_t *r = id ? find_locked(id) : NULL;
    bool running = r && !r->is_main && r->app && r->running;
    if (running) {
        r->stop_wait = 1;
        agent_abort_user(r->app->agent);
    }
    pthread_mutex_unlock(&g_mu);
    return running;
}

void agents_each_request(agents_request_fn fn, void *ud) {
    typedef struct {
        char *id, *display;
        const char *kind, *status;
        const app_t *app;
        reqtrace_t *last;
    } live_t;
    VEC(live_t) live = {0};
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_refs.n; i++) {
        aref_t *r = g_refs.v[i];
        if (!r->app || r->gone) continue;
        /* the interactive main session's ref reads running for the session's life */
        const char *status = r->is_main ? "running" : ref_status_locked(r);
        vec_push(&live, ((live_t){xstrdup(r->id), xstrdup(r->agent ? r->agent : r->id), r->is_main ? "main" : "sub",
                                  status, r->app, r->app->requests ? reqmon_last(r->app->requests) : NULL}));
    }
    pthread_mutex_unlock(&g_mu);
    for (size_t i = 0; i < live.n; i++) {
        fn(ud, live.v[i].id, live.v[i].display, live.v[i].kind, live.v[i].status, live.v[i].app, live.v[i].last);
        free(live.v[i].id);
        free(live.v[i].display);
    }
    vec_free(&live);
}

json_t *agents_get(const char *id) {
    pthread_mutex_lock(&g_mu);
    aref_t *r = id ? find_locked(id) : NULL;
    json_t *o = r && listed_locked(r) ? ref_json_locked(r) : NULL;
    pthread_mutex_unlock(&g_mu);
    return o;
}

int64_t agents_accepted_at(const char *id) {
    pthread_mutex_lock(&g_mu);
    aref_t *r = id ? find_locked(id) : NULL;
    int64_t at = r ? r->accepted_at : 0;
    pthread_mutex_unlock(&g_mu);
    return at;
}

void agents_counts(size_t *running, size_t *inspectable) {
    size_t run = 0, all = 0;
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_refs.n; i++) {
        aref_t *r = g_refs.v[i];
        if (!listed_locked(r)) continue;
        all++;
        if (str_eq(ref_status_locked(r), "running")) run++;
    }
    pthread_mutex_unlock(&g_mu);
    if (running) *running = run;
    if (inspectable) *inspectable = all;
}

json_t *agents_messages(const char *id) {
    json_t *out = NULL;
    pthread_mutex_lock(&g_mu);
    aref_t *r = id ? find_any_locked(id) : NULL;
    if (r && !r->is_main) {
        if (r->app) {
            pthread_mutex_lock(&r->app->agent->mu);
            out = json_clone(r->app->agent->messages);
            pthread_mutex_unlock(&r->app->agent->mu);
        } else if (r->transcript) {
            out = json_clone(r->transcript);
        }
    }
    pthread_mutex_unlock(&g_mu);
    return out;
}

static char *unknown_agent(const char *id) {
    return xasprintf("Unknown agent \"%s\" — it was never registered or has been released. If a transcript exists, read "
                     "history://%s.",
                     id ? id : "", id ? id : "");
}

bool agents_kill(const char *id, char **err) {
    *err = NULL;
    pthread_mutex_lock(&g_mu);
    aref_t *r = id ? find_locked(id) : NULL;
    if (!r || r->is_main) {
        pthread_mutex_unlock(&g_mu);
        *err = unknown_agent(id);
        return false;
    }
    bool was = r->killed;
    r->killed = true;
    r->last_activity = now_ms();
    if (r->running) { /* a person's stop (the hub, RPC cancel_subagent): USER_INTERRUPT_LABEL, not the parent's kill */
        if (r->app) agent_abort_user(r->app->agent);
        if (r->cancel) *r->cancel = 1;
    }
    app_t *app = r->app;
    if (app) r->pins++;
    pthread_mutex_unlock(&g_mu);
    if (app) { /* what it left running in the background ends with it, the agents it spawned too (omp disposes its session) */
        if (app->env && app->env->jobs) jobs_cancel(app->env->jobs, NULL);
        agents_unpin(app);
    }
    if (!was) notify_change();
    return true;
}

/* ensureLive: a killed agent reopens, a parked one (session released) is rebuilt from its transcript */
bool agents_revive(const char *id, char **err) {
    *err = NULL;
    pthread_mutex_lock(&g_mu);
    aref_t *r = id ? find_locked(id) : NULL;
    if (!r || r->is_main) {
        pthread_mutex_unlock(&g_mu);
        *err = unknown_agent(id);
        return false;
    }
    if (r->killed && r->running) {
        pthread_mutex_unlock(&g_mu);
        *err = xasprintf("Agent \"%s\" is still shutting down after its kill; retry once it has stopped.", r->id);
        return false;
    }
    if (r->app) {
        bool changed = r->killed;
        r->killed = false;
        if (changed) r->last_activity = now_ms();
        pthread_mutex_unlock(&g_mu);
        if (changed) notify_change();
        return true;
    }
    app_t *spawner = r->spawner;
    char *agent = xstrdup(r->agent), *append = r->sys_append ? xstrdup(r->sys_append) : NULL;
    char *model = r->model ? xstrdup(r->model) : NULL;
    json_t *msgs = r->transcript ? json_clone(r->transcript) : NULL;
    pthread_mutex_unlock(&g_mu);
    if (!spawner) {
        *err = xasprintf("Agent \"%s\" was killed and cannot be revived (no reviver registered). Read history://%s for what it did.",
                         id, id);
        free(agent), free(append), free(model), json_free(msgs);
        return false;
    }
    char *retention = NULL; /* the entry covers its cold revive too */
    app_t *child = cache_retention_override(agent, &retention, err) ? app_subagent_new(spawner, agent, model, append, err) : NULL;
    if (child) child->cache_retention_setting = retention;
    else free(retention);
    if (child && msgs) {
        json_t *m;
        json_arr_foreach(msgs, i, m) agent_append_message(child->agent, json_clone(m));
    }
    free(agent), free(append), free(model), json_free(msgs);
    if (!child) return false;
    pthread_mutex_lock(&g_mu);
    r = find_locked(id);
    if (!r || r->app) {
        pthread_mutex_unlock(&g_mu);
        app_free(child);
        if (!r) *err = xasprintf("Agent \"%s\" changed before its persisted session could attach.", id);
        return r != NULL;
    }
    r->app = child;
    r->owned = true;
    r->killed = false;
    r->last_activity = now_ms();
    json_free(r->transcript);
    r->transcript = NULL;
    pthread_mutex_unlock(&g_mu);
    notify_change();
    return true;
}

typedef struct {
    aref_t *ref;
    app_t *child;
    char *text;
    json_t *attachments;
} chat_t;

static void chat_free(void *p) {
    chat_t *c = p;
    free(c->text);
    json_free(c->attachments);
    free(c);
}

static char *chat_body(bgjob_t *job, void *ud, bool *failed) {
    chat_t *c = ud;
    bool aborted;
    char *error = NULL;
    char *text = run_turn_steps(c->ref, c->child, c->text, job_cancel_flag(job), &aborted, &error, true, NULL, NULL, c->attachments);
    *failed = aborted || error;
    publish_output(c->ref, text, false, !aborted && !error);
    free(text);
    free(error);
    enforce_idle_cap();
    return xstrdup("");
}

/* session.prompt(text, {streamingBehavior: "steer"}) on a subagent: revive it, then steer a running turn or start an
 * idle one (the user's own message: the reply stays in the agent's transcript, nothing is delivered to its parent) */
bool agents_prompt(const char *id, const char *text, char **err) { return agents_prompt_attachments(id, text, NULL, err); }

bool agents_prompt_attachments(const char *id, const char *text, const json_t *attachments, char **err) {
    *err = NULL;
    if (!agents_revive(id, err)) return false;
    pthread_mutex_lock(&g_mu);
    aref_t *r = find_locked(id);
    if (!r || !r->app) {
        pthread_mutex_unlock(&g_mu);
        *err = xasprintf("Subagent not running: %s", id);
        return false;
    }
    app_t *app = r->app;
    if (r->running || agent_is_running(app->agent)) {
        pthread_mutex_unlock(&g_mu);
        if (json_len(attachments)) app_steer_attachments(app, text, json_clone(attachments));
        else agent_steer(app->agent, msg_user_text(text));
        return true;
    }
    app_t *spawner = r->spawner;
    if (!spawner || !spawner->env || !spawner->env->jobs) {
        pthread_mutex_unlock(&g_mu);
        *err = xasprintf("Subagent not running: %s", id);
        return false;
    }
    chat_t *c = xcalloc(1, sizeof *c);
    c->ref = r;
    c->child = app;
    c->text = xstrdup(text);
    c->attachments = json_clone(attachments);
    r->running = true; /* claimed before the job thread starts */
    char *rid = xstrdup(r->id);
    pthread_mutex_unlock(&g_mu);
    /* the user's own turn on the agent: no background job of its parent (hidden, never delivered) */
    char *jid = jobs_start(spawner->env->jobs, "task", rid, rid, rid, true, chat_body, c, chat_free);
    jobs_set_quiet(spawner->env->jobs, jid);
    free(jid);
    free(rid);
    notify_change();
    return true;
}

app_t *agents_pin(const char *id) {
    pthread_mutex_lock(&g_mu);
    aref_t *r = id ? find_locked(id) : NULL;
    app_t *a = r && !r->is_main && r->app ? r->app : NULL;
    if (a) r->pins++;
    pthread_mutex_unlock(&g_mu);
    return a;
}

void agents_each_descendant(app_t *root, void (*fn)(app_t *a, const char *id, void *ud), void *ud) {
    VEC(app_t *) apps = {0};
    strvec_t ids = {0};
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_refs.n; i++) {
        aref_t *r = g_refs.v[i];
        if (r->is_main || r->gone || !r->app) continue;
        bool below = false;
        /* the registry does not enforce a tree: a walk longer than the registry is a cycle */
        app_t *p = r->spawner;
        for (size_t steps = 0; p && steps <= g_refs.n && !below; steps++) {
            if (p == root) below = true;
            else {
                aref_t *pr = find_app_locked(p);
                p = pr && !pr->is_main ? pr->spawner : NULL;
            }
        }
        if (!below) continue;
        r->pins++;
        vec_push(&apps, r->app);
        strvec_push(&ids, r->id);
    }
    pthread_mutex_unlock(&g_mu);
    for (size_t i = 0; i < apps.n; i++) {
        fn(apps.v[i], ids.v[i], ud);
        agents_unpin(apps.v[i]);
    }
    vec_free(&apps);
    strvec_free(&ids);
}

void agents_unpin(app_t *a) {
    if (!a) return;
    app_t *kill = NULL;
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_refs.n; i++) {
        aref_t *r = g_refs.v[i];
        if (r->app != a || r->pins <= 0) continue;
        r->pins--;
        /* its spawner released it while a view held it: finish the release now */
        if (!r->pins && !r->spawner && r->owned && !r->running) {
            if (!r->transcript) r->transcript = json_clone(a->agent->messages);
            r->app = NULL;
            r->gone = true;
            kill = a;
        }
        break;
    }
    pthread_mutex_unlock(&g_mu);
    if (kill) {
        app_free(kill);
        notify_change();
    }
}

char *agents_parent_of(const char *id) {
    char *res = NULL;
    pthread_mutex_lock(&g_mu);
    aref_t *r = id ? find_locked(id) : NULL;
    if (r && r->parent_id) res = xstrdup(r->parent_id);
    pthread_mutex_unlock(&g_mu);
    return res;
}

/* getAsyncJobTree: jobs of `root` and of every live subagent below it (each subagent session keeps its own job
 * manager here, so a job's owner is the agent whose manager holds it); running ones plus the `recent_limit` newest
 * settled ones, with the owning agents and the ancestors linking them to `root`. Owned. */
static int job_newest_first(const void *a, const void *b) {
    int64_t x = json_get_int(*(const json_t *const *)a, "startedAt", 0), y = json_get_int(*(const json_t *const *)b, "startedAt", 0);
    return x > y ? -1 : x < y;
}

void agents_request_job_captions(app_t *root) {
    const char *root_id = agents_id_of(root);
    VEC(aref_t *) refs = {0};
    json_t *parents = json_obj();
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_refs.n; i++) {
        aref_t *r = g_refs.v[i];
        if (!r->is_main && r->parent_id) json_set_str(parents, r->id, r->parent_id);
    }
    for (size_t i = 0; i < g_refs.n; i++) {
        aref_t *r = g_refs.v[i];
        if (r->is_main || r->gone || !r->app || !r->app->env || !r->app->env->jobs) continue;
        bool below = false;
        const char *p = r->parent_id;
        for (int guard = 0; p && guard < 64 && !below; guard++) {
            if (root_id && str_eq(p, root_id)) below = true;
            else p = json_get_str(parents, p);
        }
        if (!below) continue;
        r->pins++; /* held while its jobs are read */
        vec_push(&refs, r);
    }
    pthread_mutex_unlock(&g_mu);
    job_captions_request(root);
    for (size_t i = 0; i < refs.n; i++) job_captions_request(refs.v[i]->app);
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < refs.n; i++) refs.v[i]->pins--;
    pthread_mutex_unlock(&g_mu);
    vec_free(&refs);
    json_free(parents);
}

json_t *agents_inspect_job(app_t *root, const char *owner, const char *id) {
    if (!owner) return root && root->env ? jobs_inspect(root->env->jobs, id) : NULL;
    app_t *a = NULL;
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_refs.n && !a; i++) {
        aref_t *r = g_refs.v[i];
        if (r->gone || !r->app || !r->app->env || !r->app->env->jobs || !str_eq(r->id, owner)) continue;
        r->pins++; /* held while its job is read */
        a = r->app;
    }
    pthread_mutex_unlock(&g_mu);
    json_t *o = a ? jobs_inspect(a->env->jobs, id) : NULL;
    if (a) agents_unpin(a);
    return o;
}

json_t *agents_job_tree(app_t *root, size_t recent_limit) {
    json_t *out = json_obj(), *running = json_arr(), *recent_all = json_arr(), *agents = json_arr();
    const char *root_id = agents_id_of(root);
    json_set_str(out, "rootId", root_id ? root_id : MAIN_AGENT_ID);
    /* the managers in the tree: root's, then each live subagent whose lineage reaches root */
    VEC(app_t *) apps = {0};
    strvec_t owners = {0};
    json_t *parents = json_obj();
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_refs.n; i++) {
        aref_t *r = g_refs.v[i];
        if (!r->is_main && r->parent_id) json_set_str(parents, r->id, r->parent_id);
    }
    for (size_t i = 0; i < g_refs.n; i++) {
        aref_t *r = g_refs.v[i];
        if (r->is_main || r->gone || !r->app || !r->app->env || !r->app->env->jobs) continue;
        bool below = false;
        const char *p = r->parent_id;
        for (int guard = 0; p && guard < 64 && !below; guard++) {
            if (root_id && str_eq(p, root_id)) below = true;
            else p = json_get_str(parents, p);
        }
        if (!below) continue;
        r->pins++; /* held while its jobs are read */
        vec_push(&apps, r->app);
        strvec_push(&owners, r->id);
    }
    pthread_mutex_unlock(&g_mu);
    for (size_t k = 0; k <= apps.n; k++) {
        app_t *a = k == 0 ? root : apps.v[k - 1];
        if (!a || !a->env || !a->env->jobs) continue;
        json_t *snap = jobs_snapshot(a->env->jobs), *j;
        json_arr_foreach(snap, i, j) {
            json_t *c = json_clone(j);
            if (k > 0) json_set_str(c, "ownerId", owners.v[k - 1]);
            json_push(str_eq(json_get_str(j, "status"), "running") ? running : recent_all, c);
        }
        json_free(snap);
    }
    for (size_t k = 0; k < apps.n; k++) agents_unpin(apps.v[k]);
    vec_free(&apps);
    strvec_free(&owners);
    /* newest settled first, capped */
    size_t n = json_len(recent_all);
    json_t **v = xcalloc(n + 1, sizeof *v);
    for (size_t i = 0; i < n; i++) v[i] = json_at(recent_all, i);
    xqsort(v, n, sizeof *v, job_newest_first);
    json_t *recent = json_arr();
    for (size_t i = 0; i < n && i < recent_limit; i++) json_push(recent, json_clone(v[i]));
    free(v);
    json_free(recent_all);
    /* agents: every owner and its ancestors below root; a task job's agent links to its owner when unregistered */
    json_t *seen = json_obj(), *j;
    for (int pass = 0; pass < 2; pass++) {
        json_arr_foreach(pass ? recent : running, i, j) {
            const char *aid = json_get_str(j, "agentId");
            if (aid && !json_get(parents, aid)) json_set_str(parents, aid, json_get_str(j, "ownerId") ? json_get_str(j, "ownerId") : (root_id ? root_id : MAIN_AGENT_ID));
        }
    }
    for (int pass = 0; pass < 2; pass++) {
        json_arr_foreach(pass ? recent : running, i, j) {
            const char *id = json_get_str(j, "ownerId");
            for (int guard = 0; id && guard < 64 && !(root_id && str_eq(id, root_id)) && !json_get(seen, id); guard++) {
                json_set_bool(seen, id, true);
                json_t *ag = json_obj();
                json_set_str(ag, "id", id);
                const char *p = json_get_str(parents, id);
                if (p) json_set_str(ag, "parentId", p);
                json_push(agents, ag);
                id = p;
            }
        }
    }
    json_free(seen);
    json_free(parents);
    json_set(out, "running", running);
    json_set(out, "recent", recent);
    json_set(out, "agents", agents);
    return out;
}

/* settingsAwareStreamFn (omp 8b9b1ad22f): with models.offline a model call to any provider other than the active
 * session's is refused (owned message), NULL when allowed */
char *agents_offline_call_error(const char *provider) {
    if (!settings_bool("models.offline", false)) return NULL;
    char *active = NULL;
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < g_refs.n && !active; i++)
        if (g_refs.v[i]->is_main && g_refs.v[i]->app && g_refs.v[i]->app->model) active = xstrdup(g_refs.v[i]->app->model->provider);
    pthread_mutex_unlock(&g_mu);
    bool ok = active && provider && !strcmp(active, provider);
    free(active);
    return ok ? NULL : xstrdup("Offline mode restricts model calls to the active session provider.");
}

/* sendStepReport: what the child delivered for a prompt before the last reaches its spawner as an IRC progress note */
static void deliver_step_report(aref_t *r, const char *report) {
    pthread_mutex_lock(&g_mu);
    char *from = xstrdup(r->id), *to = r->parent_id ? xstrdup(r->parent_id) : NULL;
    pthread_mutex_unlock(&g_mu);
    if (to) {
        json_t *c = json_obj();
        json_set_str(c, "report", report);
        char *body = prompt_render("coding-agent/prompts/system/subagent-step-report.md", c);
        json_free(c);
        const char *oc = NULL;
        char *err = NULL;
        deliver(from, to, body ? body : report, (irc_flags_t){.progress = true}, &oc, &err);
        if (!oc) LOGW("Step report not delivered (%s -> %s): %s", from, to, err ? err : "?");
        free(err);
        free(body);
    }
    free(from);
    free(to);
}
