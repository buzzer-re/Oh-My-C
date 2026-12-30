/* agents.h - process-wide agent registry (port of omp's AgentRegistry + IrcBus subset): the top-level session
 * ("Main") and every subagent the task tool spawned, their published outputs (agent://), transcripts
 * (history://), background task jobs, and peer messaging (`write agent://<id>`). Subagents stay alive and idle
 * after their run so they can be messaged; an idle agent wakes for a message and its answer reaches the sender. */
#ifndef OMC_AGENTS_H
#define OMC_AGENTS_H

#include "core/json.h"
#include "tools/tools.h"

#define MAIN_AGENT_ID "Main"

struct app;

void agents_register_main(struct app *a); /* top-level session */
/* session teardown: stops routing to `a`; after its jobs are joined call agents_release_children(a) */
void agents_unregister(struct app *a);
void agents_release_children(struct app *a); /* frees idle subagent sessions `a` spawned */
const char *agents_id_of(const struct app *a); /* registry id (borrowed) or NULL */

/* ---------- task cards ---------- */
/* Live omp TaskToolDetails snapshot of one task call ({results, progress[], async:{state,jobId,type}, ...}):
 * its async spawns update their progress rows (status, current tool, tool/request counts, context) and every
 * change is pushed to env->ui.tool_frame for the call's transcript card; the last frame is the settled one
 * (async.state completed/failed). Refcounted: the task tool and each spawn hold a reference. */
typedef struct task_card task_card_t;
/* args: the call's arguments (cloned), carried by the post-return tool_execution_update frames */
task_card_t *task_card_new(tool_env_t *env, const char *tool_call_id, const json_t *args, json_t *details /* owned */);
void task_card_release(task_card_t *c);
json_t *task_card_snapshot(task_card_t *c); /* owned clone */
void task_card_set_id(task_card_t *c, int index, const char *agent_id, bool primary); /* allocated agent id */
void task_card_settle(task_card_t *c, int index, const char *status); /* a spawn ended (or failed to start) */

/* ---------- task spawns ---------- */
typedef struct {
    const char *agent;          /* definition name */
    const char *name;           /* requested id (CamelCase) or NULL */
    const char *task;
    const char *context;
    const json_t *model;        /* string or [string] model override (internal callers) */
    const json_t *steps;        /* task.steps: the rendered step prompts (array of strings), or NULL */
    bool verbatim;              /* a lone step: `task` goes out as written, without the assignment wrapper */
    task_card_t *card;          /* progress card this spawn reports into (NULL: none) */
    int card_index;
    const char *wave;           /* the call's `wake: "all"` wave key its background job joins (NULL: none) */
} spawn_spec_t;

/* async spawn: registers the agent and starts a "task" job in env->jobs; returns 0 and the owned agent/job ids */
int agents_spawn(tool_env_t *env, const spawn_spec_t *spec, char **agent_id, char **job_id, char **err);
/* blocking spawn (async disabled): runs to completion, returns the rendered task result (owned) */
char *agents_run_blocking(tool_env_t *env, const spawn_spec_t *spec, volatile sig_atomic_t *cancel, bool *failed);

/* ---------- IRC ---------- */
const char *agents_id_of_env(tool_env_t *env); /* registry id of the agent owning env (borrowed) or NULL */
/* irc/messaging.ts isIrcEnabled for a session at task depth `depth`: subagents unless task.peerMessaging is off, a
 * top-level session while it can spawn (task.maxRecursionDepth) */
bool agents_irc_enabled(int depth);
/* `write agent://<to>[?progress]` from the agent owning env: returns the receipt text (owned), sets *is_error and
 * *details (owned: the write result's {message: {op, from, to, receipts}}; NULL for a write refused before any send) */
char *agents_send(tool_env_t *env, const char *to, const char *body, bool progress, bool *is_error, json_t **details);
/* A message the host's IRC bridge brings to session `a` from `from` (an address of the host's, never an id of this
 * registry): delivered like a peer's (a busy session reads it at its next step, a waiting `wait` takes it, an idle
 * one wakes). Returns the outcome ("injected" | "woken", static) or NULL with *err (owned). */
const char *agents_deliver_external(struct app *a, const char *from, const char *body, bool progress, bool broadcast, char **err);
/* `write agent://<id>/model` / `/effort` (omp 074ad89ee4): a session-only switch of the caller or one of its live direct
 * children to a permitted task agent kind's model (`kind[:effort]`) or to an effort level. Returns the reply text
 * (owned); *is_error on refusal. */
char *agents_model_control(tool_env_t *env, const char *named, const char *field, const char *value, bool *is_error);
/* wait.ts handOffMail: hand the mail a wait consumed to the caller's session as user turns; true when a message
 * that ends the wait now waits for the caller (handed over, or a direct one already queued) */
bool agents_wait_hand_off(tool_env_t *env);
/* while waiting, direct messages (and a broadcast from an agent in `asked`) queue for the wait tool. `watched`: agents
 * only whose results can end this wait (the awaits hold their reply waits read), or NULL. */
void agents_wait_enter(tool_env_t *env, const strvec_t *asked, const strvec_t *watched);
void agents_wait_leave(tool_env_t *env);
/* a dialog of this agent's waits on the user (`ask`, a tool approval): AgentSession.waitForUser */
void agents_user_wait(tool_env_t *env, bool on);
/* AgentAwaits.#waiters: whether only `target` can unblock `agent`, given every open wait (the agents each one's end depends
 * on). An agent counts as blocked while everyone it awaits is `target` or blocked too, so agents that wait on each other in
 * a ring are no way out for one another. */
typedef struct {
    const char *id;
    const strvec_t *awaited;
} agents_hold_t;
bool agents_awaits_blocked(const agents_hold_t *holds, size_t n, const char *agent, const char *target);
/* pendingReplies (tools/wait.ts): agents messaged this run that have not answered, by whether a reply can still come */
typedef struct {
    strvec_t from;    /* can still answer */
    strvec_t blocked; /* cannot before the caller finishes */
    strvec_t on_user; /* cannot before the user answers */
    strvec_t stopped; /* finished their turn without answering, or gone */
} agents_replies_t;
void agents_pending_replies(tool_env_t *env, agents_replies_t *out);
void agents_replies_free(agents_replies_t *r);
/* messages queued for a session that was idle without a wake hook (print mode); owned rendered text or NULL */
char *agents_take_pending_for(struct app *a);
bool agents_has_pending(struct app *a);

/* ---------- reads ---------- */
char *agents_read_output(const char *id_and_path, char **err); /* agent://<id>[/json/path] */
/* AgentProtocolHandler.locate: the published `<id>.md` output file of `id` (owned), NULL for `all`, a JSON-path
 * suffix, an unknown id, no file, or an output superseded by a running turn (its banner comes from the handler) */
char *agents_locate_output(const char *id);
/* history://[<id>]; `reader_drops_thinking`: the reading model's classifier refuses reasoning (no thinking quoted) */
char *agents_history(const char *id, bool reader_drops_thinking, char **err);
/* running subagents for proc:// listings: [{id, agent, ageMs, activity}] (owned) */
json_t *agents_running(void);
bool agents_kill_child(const char *id); /* proc://<id>/kill: the parent kills agent `id`; false when it does not run */

/* ---------- Agent Hub, session focus, status badge, RPC subagent frames ---------- */
/* Roster in registration order (Main and agents released with their session left out), each an omp AgentRecordLike:
 * {id, displayName, kind:"sub", parentId?, status: running|idle|parked|aborted, createdAt, lastActivity, activity?,
 *  agent, model?, thinking?, reasoning?, contextWindow?, live, parentToolCallId?, jobId?, progress?: AgentProgress}.
 * Owned. */
json_t *agents_list(void);
json_t *agents_get(const char *id);                     /* one listed ref (owned) or NULL */
/* lifecycle.acceptedAt: when the agent's last executor run handed its result over (ms), 0 = never */
int64_t agents_accepted_at(const char *id);
void agents_counts(size_t *running, size_t *inspectable); /* running subagents / listed subagents */
/* What a tray shows of each listed agent (omp TrayInput: the registry's ref with its observer session), registration order:
 * {id, status, type, createdAt, lastActivity, parentId?, parentToolCallId?, jobId?, job? and consumed? (jobs_outcome), activity?, live,
 *  openable, unread?, model?, level? (now), runModel?, runLevel? (its run's), calls (agent_calls_json)}, and of its latest run {run: active|completed|failed|aborted,
 *  queued, durationMs, tools, tokens, contextTokens, contextWindow, cost, added? and removed? (lines of its edits), said?: [newest lines first], task?, error?}. Owned. The first
 *  call starts the following of calls. */
json_t *agents_fleet(void);
bool agents_stop_turn(const char *id); /* abort the running turn as the user would; the agent stays. False: none runs */
json_t *agents_messages(const char *id);                /* transcript messages (owned clone) or NULL */
/* `x`: abort a running turn and release the agent as an `aborted` tombstone; false + *err (owned) when unknown */
bool agents_kill(const char *id, char **err);
/* ensureLive: reopen a killed agent, rebuild a parked one from its transcript; false + *err (owned) */
bool agents_revive(const char *id, char **err);
/* prompt(text, steer): revive, then steer a running turn or start a turn of the idle agent (not delivered to its
 * parent); false + *err (owned) */
bool agents_prompt(const char *id, const char *text, char **err);
/* the same with composer attachments [{image, path?}] (borrowed, may be NULL) */
bool agents_prompt_attachments(const char *id, const char *text, const json_t *attachments, char **err);
/* a live subagent session held by a view (session focus) is not freed until agents_unpin; NULL when not live */
struct app *agents_pin(const char *id);
void agents_unpin(struct app *a);
/* reloadSubagents' walk: `fn` on every live subagent session below `root` (by spawner, stopping on a cycle), in
 * registration order, each pinned for the call and run without registry locks; parked ones are skipped */
void agents_each_descendant(struct app *root, void (*fn)(struct app *a, const char *id, void *ud), void *ud);
char *agents_parent_of(const char *id); /* owned parent id or NULL */
/* liveAgents for `/debug request`: every registered agent with a live session (Main first, then subagents at any
 * depth, registration order): its id, display name, kind ("main" | "sub"), status, session (compared only) and its
 * latest provider request (`last`: a reference the callee releases, NULL before the first). Called without locks. */
struct reqtrace;
typedef void (*agents_request_fn)(void *ud, const char *id, const char *display, const char *kind, const char *status,
                                  const struct app *a, struct reqtrace *last);
void agents_each_request(agents_request_fn fn, void *ud);
/* getAsyncJobTree for /jobs: {rootId, running:[job], recent:[job] (newest `recent_limit` settled), agents:[{id,
 * parentId?}]}; jobs are jobs_snapshot rows, those of a subagent's own manager carry its `ownerId`. Owned. */
json_t *agents_job_tree(struct app *root, size_t recent_limit);
/* jobs_inspect() of a job in that tree; `owner`: the subagent it belongs to, NULL: root */
json_t *agents_inspect_job(struct app *root, const char *owner, const char *id);
/* requestJobCaptions: asks for the captions of the running commands in this agent's job tree */
void agents_request_job_captions(struct app *root);
/* registry changes (spawn, status, progress, kill/revive); fn runs on any thread, without registry locks */
typedef void (*agents_change_fn)(void *ud);
void agents_listen(agents_change_fn fn, void *ud);
void agents_unlisten(agents_change_fn fn, void *ud);
void agents_touch(void); /* a job settled: once a tray shows the agents (agents_fleet()), its card may change */
/* RPC subagent channels: "lifecycle" (SubagentLifecyclePayload), "progress" (SubagentProgressPayload) and, when
 * `events`, "event" ({id, event}); payload borrowed for the call. Any thread. */
typedef void (*agents_observe_fn)(void *ud, const char *channel, const json_t *payload);
void agents_observe(agents_observe_fn fn, void *ud, bool events);
void agents_unobserve(agents_observe_fn fn, void *ud);

#endif
