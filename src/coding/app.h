/* app.h - coding-agent session runtime (port of AgentSession): model, tools, persistence, retry, compaction. */
#ifndef OMC_APP_H
#define OMC_APP_H

#include "agent/agent.h"
#include "ai/anthropic_slow.h"
#include "config/model_resolver.h"
#include "coding/commands.h"
#include "coding/discovery.h"
#include "core/proc.h"
#include "session/session.h"
#include "tools/tools.h"

typedef struct {
    const char *cwd;
    const char *model;          /* --model pattern (may include :effort) */
    const char *provider;       /* --provider */
    const char *api_key;        /* --api-key */
    const char *api_key_provider; /* ACP: the provider the --api-key is bound to (launch model or launch scope) */
    const char *thinking;       /* --thinking */
    const char *scope_thinking; /* main.ts startScoped: the --models entry the session starts on has an explicit level and
                                 * neither --thinking nor the --model selector names one; seeds the session's thinking,
                                 * never the --model default role */
    const char *session_dir;
    const char *session_id;     /* --session-id: a new, forked or in-memory session starts under this lowercase UUID */
    const char *resume;         /* --resume <id|path> */
    const char *fork;           /* --fork <id|path> */
    bool continue_recent;       /* -c */
    bool no_session;
    const char *session_file;   /* persist the session at this path (subagent transcripts); wins over no_session */
    const char *system_prompt;          /* text, or a file read as it (resolvePromptInput) */
    const char *append_system_prompt;
    /* promptFiles: absolute CLI prompt files re-read on every rebuild (--system-prompt / --append-system-prompt naming
     * a file at launch, --system-prompt-template); each keeps its last good read */
    const char *system_prompt_file, *append_system_prompt_file, *system_prompt_template_file;
    const strvec_t *tools;      /* --tools; NULL => defaults */
    bool no_tools;
    bool no_context_files, no_skills, no_rules;
    const strvec_t *skill_paths; /* --skill: skill files / directories loaded besides discovery (copied) */
    bool subagent;
    const char *agent_name; /* the agent definition a subagent runs, which rules' `agents` scope reads (NULL: "sub") */
    bool no_memory; /* agent frontmatter `memory: false`: no memory recall or instructions, memory tools or autolearn */
    const char *mcp_seed_scope; /* the spawner's view of the shared MCP manager (borrowed; NULL: the owner) */
    const json_t *mcp_servers;  /* servers the subagent may see (borrowed array; NULL: every server) */
    int subagent_depth;
    int max_turns;
    struct mcp_manager *mcp; /* borrowed shared MCP connections (subagents); NULL => discover */
    struct lsp_manager *lsp; /* borrowed shared LSP manager (subagents) */
    bool no_mcp;
    bool allow_no_model; /* interactive: start without a model (pick one with /model or /login) */
    bool has_ui;                /* interactive UI can answer questions (enables `ask`) */
    bool rpc_ui;                /* `--mode rpc-ui`: tool UI (ask) over the RPC protocol */
    bool interactive_prompts;   /* ACP client with form elicitation: `ask` only, no other UI behavior */
    bool auto_approve;          /* --auto-approve / --yolo: every approval resolves in yolo mode */
    const char *service_tier;   /* --service-tier (an OpenAI tier setting value; "none" omits); NULL = not given */
    const ai_service_tiers_t *service_tiers; /* subagents: the resolved per-family map (tier.subagent) */
    const strvec_t *add_dirs;   /* extra workspace roots (--add-dir + workspace.additionalDirectories; a subagent
                                 * gets its parent's); NULL => workspace.additionalDirectories */
    int prewalk;                /* --prewalk / --prewalk-into (1), --no-prewalk (-1), else prewalk.enabled (0) */
    const char *prewalk_into;   /* --prewalk-into */
    bool print_mode;            /* `-p` / `--mode json`: the reply is read as plain text (sdk.ts printMode) */
} app_opts_t;

typedef struct app app_t;
typedef void (*app_notice_fn)(void *ud, const char *level, const char *text);

struct app {
    agent_t *agent;
    struct reqmon *requests; /* the main loop's provider request in flight (reqtrace.h RequestMonitor) */
    session_t *session;
    char *fork_key, *fork_key_session, *fork_key_shape; /* app_fork_cache_key; under mu */
    tool_env_t *env;
    discovery_t disc;
    /* the skills the committed head lists: only a fold moves it, so a skill written or rediscovered while the head is
     * held reaches the model as a skill notice (autolearn.c) */
    discovery_t prompt_skills;
    int64_t next_unknown_skill_rediscovery; /* earliest ms a skill:// miss may rediscover again */
    struct skill_graveyard *skill_graveyard; /* replaced skill lists (autolearn.c) */
    strvec_t skill_paths; /* --skill paths, re-added on every skill discovery (owned) */
    json_t *side_usage;                      /* pending model_usage records of side requests (under mu) */
    bool power_held;                         /* this run holds a sleep-prevention reference (power.c) */
    char *fixed_dead_end_session;            /* session the fixed-context compaction dead end was announced for */
    file_cmds_t file_cmds;     /* `commands/<name>.md` slash commands + bundled /init (commands.c) */
    prompt_tpls_t prompt_tpls; /* prompts/<name>.md templates */
    const ai_model_t *model;
    ai_effort_t thinking;
    char *cwd;
    app_opts_t opts;
    char *sys_custom, *sys_append;
    json_t *prompt_files; /* CLI prompt file path -> its last good read (readPromptFile) */
    /* the host's reloadPlugins also republishes the task agents (TUI and ACP; refreshAgentDiscovery) */
    bool reload_task_agents;
    /* subscribeCommandMetadataChanged: skills or file commands were reloaded (RPC/ACP re-advertise the palette) */
    void (*commands_changed)(void *ud);
    void *commands_changed_ud;
    double total_cost;
    double subagent_cost; /* the live subagent tree's spend merged into total_cost (blocking and background children) */
    int64_t last_context_tokens;
    bool compacting;
    struct cmp_spec *cmp_spec; /* background speculative compaction run (compaction.c), NULL when idle */
    /* #failedSpeculations: methods (CMP_FAILED_* bits) whose background request failed for good, and the
     * "<session>/<provider>/<id>" they failed on; kept until a compaction commits */
    char *failed_spec_key;
    unsigned failed_spec_methods;
    /* #failedCompactionKey: what the last threshold pass that left the context over the ceiling measured against (owned) */
    char *failed_compaction_key;
    unsigned compaction_epoch;
    struct cmp_bg *cmp_bg;     /* background (handoff) compaction in flight (compaction.c), NULL when idle */
    bool title_done;
    int retry_count;
    int retry_offset;
    char *refusal_retried_model; /* turn-recovery.ts #reasoningRefusalRetriedModel: `provider/id` that already retried a
                                  * reasoning_extraction refusal in this saga (owned) */
    const ai_model_t *first_effort_model; /* firstRequestEffort: the next request to this model runs at first_effort */
    ai_effort_t first_effort;
    /* turn-recovery.ts #refusalWalkTried: the models (provider/id, no thinking level) a classifier refusal already moved
     * off in this retry saga; a refusal walk visits each one at most once */
    strvec_t refusal_walk;
    /* turn-recovery.ts #fallbackWalkTried: request shapes (provider/id:level, see fallback_walk_key) a fallback hop of
     * this retry saga already left; no later hop of the saga returns to one */
    strvec_t fallback_walk;
    /* turn-recovery.ts #demotedReasoningOmittedFor: the session id whose requests to classifier-cot-extraction models
     * leave other models' reasoning out (set by a reasoning_extraction refusal of a request that replayed some) */
    char *demoted_omitted_for;
    char *demoted_restored_for; /* the session whose branch was checked for a recorded refusal (omp 0feb36a40d) */
    strvec_t demoted_refused_models; /* provider/id of models that refused it in that session (omp b23952aaf3) */
    int retry_saga; /* attempt of the last auto_retry_start (0: no retry saga open) */
    volatile sig_atomic_t retry_waiting; /* a retry is waiting out its delay (not in flight): Esc cancels it unasked */
    strvec_t fit_rejections; /* fallbacks the context-fit guard skipped for the current retry decision (provider/id) */
    char *prompt_refusal; /* why the last APP_PROMPT_REFUSED prompt was refused (owned) */
    char *expand_error;   /* app_expand_input: the TemplateError that failed the last expansion, NULL if none (owned) */
    char *cost_refusal;   /* a subagent's cost-cap refusal of a mid-run model request (owned; costgate.c) */
    /* the subagent's task.agentCacheRetentionOverrides entry (auto|short|long|none; owned), standing in for
     * providers.cacheRetention in its requests, cache warming and revive; NULL: the setting. Never inherited. */
    char *cache_retention_setting;
    int stall_continues; /* committed-text stream-stall continuations this prompt (turn_recovery.h) */
    int malformed_retries; /* malformed-call / schema-enforcement continuations this prompt (turn_recovery.h) */
    int text_sink;       /* text_sink_t (turn_recovery.h, omp setTextOutput): committed, buffered (subagents,
                          * print-mode text) or discardable (`--mode json`) */
    strvec_t retry_notes;
    strvec_t leftover_reported; /* `pid:startedAt` of leftover processes a reminder already listed (leftovers.c) */
    char *model_role; /* role of the last model change made through a role (Ctrl+P cycle), NULL otherwise */ /* recovery notes of this run's retried attempts, applied when a turn succeeds */ /* agent retry attempts spent before the latest fallback switch (fresh budget) */
    /* active retry fallback (turn-recovery.ts ActiveRetryFallbackState) */
    struct {
        bool active, pinned, served;
        char *role;     /* chain key that produced it */
        char *original; /* selector "provider/id[:level]" of the primary */
        ai_effort_t original_thinking, last_thinking;
    } fallback;
    char *rule_agent;                  /* whom rules' `agents` scope admits: "main", the agent definition's name, "sub" */
    struct ttsr *ttsr;                 /* the stream rules (ttsr.h) */
    struct ttsr_session *ttsr_session; /* their judgments and deliveries under way (ttsr_session.c) */
    struct mcp_manager *mcp;
    bool owns_mcp;
    struct lsp_manager *lsp;
    bool owns_lsp;
    struct dap_manager *dap;
    bool plan_mode;
    unsigned plan_epoch;        /* bumped whenever plan mode ends: an answer applies only to the plan mode it was asked in */
    int64_t checkpoint_index;   /* agent message count at checkpoint (0 = none) */
    char *checkpoint_entry;     /* session entry id of the checkpoint tool result */
    char *pending_rewind;       /* report waiting for turn end */
    json_t *rewind_graveyard;   /* messages a rewind cut during TURN_END; freed at the next turn/run start
                                 * (the event and later listeners still point at the turn's assistant) */
    bool checkpoint_pending;    /* checkpoint tool ran; boundary captured at its message_end */
    char *plan_file; /* plan-mode state planFilePath (local://PLAN.md or the agent's local://<slug>-plan.md) */
    bool plan_has_entered, plan_reentry;
    bool plan_review_ui;        /* `propose` opens a review (TUI) instead of approving automatically */
    char *plan_reference_path;  /* approved plan re-injected (plan-mode-reference.md) after history rewrites */
    bool plan_reference_sent;
    bool plan_reference_approved; /* only an approved plan becomes an execution reference (omp 5fd26783af) */
    /* #planModePreviousModelState: the model and configured thinking level before the `plan` role took over, restored
     * on exit and journaled on the plan mode_change (prePlanModelIdentity / prePlanThinkingLevel) so a resumed plan
     * restores them too (omp 05aca3f69c). The model is NULL when a resumed identity names no available model */
    const ai_model_t *plan_prev_model;
    char *plan_prev_identity; /* `provider/id` (owned), kept when unresolvable */
    ai_effort_t plan_prev_thinking;
    bool plan_prev_auto;      /* the configured level was `auto` */
    bool plan_prev_has_level; /* a level was recorded (a resumed entry can lack one) */
    bool plan_prev_set;
    const ai_model_t *plan_yolo_target; /* --plan-yolo: hand-off model once the plan is proposed */
    ai_effort_t plan_yolo_thinking;
    bool plan_yolo_has_thinking, plan_yolo_armed, plan_yolo_done;
    int plan_reminder_count;    /* plan-mode decision reminders since the last ask/propose or user turn */
    bool plan_reminder_awaiting, plan_force_tool_choice;
    bool plan_await_user; /* awaitUserBeforePlanDecision: a refused plan's turn ends without ask/propose until the user writes */
    /* RPC plan mode (rpc-plan.ts RpcPlanController): plan mode `/plan` entered through the host, whose `propose` asks the
     * host with an approval select naming the plan file (plan_host_select: the picked option, owned, or NULL when
     * dismissed, aborted or `review_cancel` was raised). Leaving plan mode raises plan_review_cancel. */
    bool plan_host_owned;
    char *(*plan_host_select)(void *ud, const char *title, const char *plan_file, volatile sig_atomic_t *cancel,
                              volatile sig_atomic_t *review_cancel);
    void *plan_host_ud;
    volatile sig_atomic_t plan_review_cancel;
    /* slash runtime setPlanMode: the host's plan mode switch (RPC, ACP); NULL where the host has none */
    void (*set_plan_mode)(void *ud, bool on);
    void *set_plan_mode_ud;
    /* hosts that run `/goal`, `/guided-goal` and `/loop` themselves (RPC: rpc-goal.ts, rpc-loop.ts); NULL elsewhere,
     * where the builtins report they are not available and are not listed. Each returns the prompt a command starts
     * (owned or NULL), *message a status line, *err a refusal (owned) */
    char *(*run_goal)(void *ud, const char *args, char **message, char **err);
    char *(*start_guided_goal)(void *ud, const char *initial, char **err);
    char *(*run_loop)(void *ud, const char *args, char **message, char **err);
    void *mode_hooks_ud;
    volatile bool goal_held; /* another driver (an RPC loop) owns the next turn: goal continuation waits */
    char *oauth_pin;         /* `/session pin`: "<provider>\n<session id>" of the account pinned for this session */
    /* /force (setForcedToolChoice): the user-force sequence [named choice, "none"] served one per model request
     * (extracmds.c); forced_step 0 idle, 1 the named choice next, 2 "none" next */
    json_t *forced_choice;
    int forced_step;
    bool think_force; /* externalThinking: the next request forces the `think` scratchpad (once per user turn) */
    void (*plan_mode_changed)(void *ud); /* plan mode left by an automatic approval (ACP mode update) */
    /* ACP confirms a proposed plan with its client (#requestAcpPlanApprovalChoice): true approves, false keeps
     * planning (refine; a client without form elicitation always refuses, plan_approval_no_form). NULL approves
     * automatically. Uses plan_mode_changed_ud. */
    bool (*plan_approval_choice)(void *ud, const char *title, const char *content);
    bool plan_approval_no_form;
    void *plan_mode_changed_ud;
    struct goal *goal; /* goal mode state (goal.c) */
    struct prewalk *prewalk; /* one-shot model handoff (prewalk.c); top-level sessions only */
    struct title_state *title; /* automatic session title (title.c) */
    /* date/cwd reminder injected per request into user turns (never persisted) */
    struct dcr *dcr;      /* the main loop's date/cwd reminder injector, journaled in the session */
    struct dcr *dcr_side; /* the injector of another agent on the main transform (unjournaled) */
    struct persist *persist; /* Persistent-mode controls the main turns send (persistent.h) */
    int64_t run_started_ms;  /* when the running agent run began (#runStartedAt), 0 while idle */
    struct advisor *advisor; /* shadow reviewer (advisor.c), NULL when off or no advisor model */
    bool advisor_enabled;    /* the session's advisor setting (active only with a model for the 'advisor' role) */
    struct evalhost *evalhost; /* eval helpers' host state: completion handles, judge batches (evalhost.c) */
    struct memory_rt *memory;  /* memory backend runtime: prompt snapshot + startup pipeline (memory.c) */
    struct autolearn *autolearn; /* auto-learn controller + private capture runs (autolearn.c) */
    struct xdnotice *xdnotice;   /* tool-command mount-delta notices (xdnotice.c) */
    int64_t output_tokens;     /* cumulative assistant output tokens (atomic; eval `budget`) */
    /* `+Nk` / `+Nk!` per-turn budget directive of the latest user prompt (0 = none) */
    int64_t turn_budget_total;
    bool turn_budget_hard;
    int64_t turn_output_baseline;
    /* wake an idle session when a background job settles (modes set this; called from the job thread) */
    void (*wake)(void *ud);
    void *wake_ud;
    /* IRC bridge (RPC set_irc_bridge): a message to an address this process's agent registry does not know (an
     * `agent://#room`, or a name the embedder gave another session of its own) goes to the host, which answers with
     * the receipt (true) or why it failed (false); `*text` owned. NULL: such addresses fail as unknown agents.
     * Called on the sending tool's thread; the host's answer may block it (bounded by the RPC side). */
    bool (*irc_out)(void *ud, const char *from, const char *to, const char *body, bool progress, char **text);
    void *irc_out_ud;
    json_t *job_batch; /* jobs app_job_results_text took; details of the next async-result prompt */
    volatile bool ttsr_interrupting;
    app_notice_fn notice;
    void *notice_ud;
    /* structured session events beyond the agent's own (omp AgentSessionEvent: model_changed,
     * thinking_level_changed, goal_updated, queue_update, auto/manual_compaction_*, auto_retry_*); RPC sets it.
     * Called from any thread with a borrowed event. */
    void (*session_event)(void *ud, const json_t *ev);
    void *session_event_ud;
    /* sees every app_emit event before session_event, without taking it (fallback notices still fire); ACP forwards
     * auto_retry_* through it. Called from any thread with a borrowed event. */
    void (*event_observer)(void *ud, const json_t *ev);
    void *event_observer_ud;
    json_t *queue_snapshot; /* last queue_update {steering, followUp} sent (coalescing) */
    /* `auto` thinking (autothink.c): per-turn classification; `thinking` holds the provisional/resolved effort */
    bool auto_thinking;
    int auto_resolved;      /* last classified effort, -1 before the first turn */
    int effort_ceiling;     /* a subagent's cap: its spawner's effective effort (omp parentThinkingLevel); -1 none */
    json_t *skill_allow;    /* a subagent's `skills` allowlist, applied again on a reload (owned; NULL: every skill) */
    int abort_gen;          /* bumped by app_abort: a prompt superseded during auto-thinking setup is dropped */
    struct guards *guards;  /* loop guard, todo reminders, stop recovery (guards.c) */
    /* outermost permission gate (ACP client permission, omp #wrapToolForAcpPermission), run before the approval
     * gate: TOOL_BLOCK with *reason, or TOOL_ALLOW with *client_approved when the client approved this call */
    tool_gate_t (*permission_gate)(void *ud, app_t *a, const json_t *call, const json_t *args, bool *client_approved,
                                   char **reason);
    void *permission_gate_ud;
    /* service tiers, fast/slow mode (modelctl.c) */
    ai_service_tiers_t tiers;      /* live per-family map (guarded by tier_mu) */
    pthread_mutex_t tier_mu;
    /* what the newest main-loop request left out ({model key: {image key: true}}), until its reply is saved; NULL: nothing (images_mu) */
    json_t *image_evictions;
    pthread_mutex_t images_mu;
    json_t *fast_disabled;         /* Anthropic endpoint+model keys whose fast mode was rejected (tier_mu) */
    json_t *tier_refused;          /* "provider\x1ftier\x1fmodel" -> ms the credential's tier refusal lasts (tier_mu) */
    unsigned tier_withheld;        /* families whose latest turn ran without its tier (bits: openai 1, anthropic 2, google 4) */
    char *slow_lane;               /* account lane of the latest Anthropic subscription request (tier_mu) */
    int64_t wrap_up_hinted;        /* wrap-up window already steered (-1 none) */
    anthropic_slow_hooks_t slow_hooks;
    struct cache_warmer *warmer;   /* prompt cache warmer (cachewarm.c), NULL for subagents */
    strvec_t provider_states; /* provider session-state keys requests created since the last /fresh (under mu) */
    /* the embedding program's tool result filter (omc_set_result_filter): every text block of every result */
    char *(*result_filter)(void *ud, const char *tool_name, const char *text);
    void (*result_filter_release)(void *ud, char *text);
    void *result_filter_ud;
    /* exit diagnostics (restore.c, omp AgentSession #recordSessionExit): one `session_exit` record per app; a turn the
     * process shutdown cut off (a running subagent) records a process exit; `spawner` is the app that created this
     * subagent (borrowed, cleared when that app goes; postmortem.c's live list) */
    bool exit_recorded, exit_cutoff;
    /* the MCP server instructions and mounted-route guidance the committed head renders (omp PromptSurface
     * mcpInstructions / mcpRoutes); a held change rides the mcp-instructions notice */
    json_t *mcp_committed;
    char *mcp_routes_committed;
    strvec_t mcp_routed_committed;
    struct heads *heads; /* committed request heads per model (head.c) */
    const ai_model_t *compact_reader; /* a compact-first switch's target (the reader of the manual pass), else NULL */
    struct app *spawner;
    bool print_wait_expired; /* print mode's async.printWake wait reached --max-time with jobs still running */
    char *resume_warning; /* main.ts describePendingToolCalls on a -c / -r / --fork launch (owned; the mode shows it) */
    pthread_mutex_t mu;
};

/* app notices beyond info/warning/error: "retry_fallback_applied" (from\x1fto\x1frole\x1freason),
 * "retry_fallback_succeeded" (model\x1frole), "retry-recovered" (notes, one per line), "title" */
char *app_fallback_notice_text(const char *fields); /* "Fallback: from -> to\nreason" (owned) */
/* parseRetryAfterMsFromError: a retry-after hint in an error text ("retry-after-ms=N", "retry after 12s", ...) or -1 */
int64_t app_retry_after_ms(const char *err);
/* the turn-recovery transient-error classification (a retry may succeed) */
/* hand a structured session event (owned) to app->session_event; true when a listener took it (the caller then
 * skips the plain-text notice the TUI renders for the same transition) */
bool app_emit(app_t *a, json_t *ev);
/* commitTodoPhases: replace the list from outside the `todo` tool (`/todo`, RPC `set_todos`): the session's list, a
 * `user_todo_edit` entry so reloads keep it, and a live `todo_updated` {phases} event (borrowed phases) */
void app_commit_todos(app_t *a, const json_t *phases);
/* thinkingLevel as omp reports it: NULL (undefined) without a reasoning model, else the clamped effort name */
const char *app_wire_thinking(app_t *a);
/* providers.cacheRetention as this session reads it: a subagent's task.agentCacheRetentionOverrides entry first */
const char *app_cache_retention_setting(const app_t *a);
/* model_changed / thinking_level_changed after a model mutation (prev_thinking = app_wire_thinking before) */
void app_model_state_changed(app_t *a, const struct ai_model *prev_model, const char *prev_thinking);
/* select an exact catalog model like an explicit /model pick (session entry, thinking re-clamp, events) */
void app_use_model(app_t *a, const struct ai_model *m);
/* setModel(model, role): app_use_model whose model_change records `role` */
void app_use_model_role(app_t *a, const struct ai_model *m, const char *role);
void app_apply_model(app_t *a, const struct ai_model *m, bool has_effort, ai_effort_t effort);
/* queue_update when the displayable steering / follow-up queue differs from the last one sent */
void app_queue_changed(app_t *a);
/* AgentSession.getQueuedMessages(): owned {steering: [text], followUp: [text], liveSteered: 0} */
json_t *app_queued_messages(app_t *a);

/* getImageAttachments (imgattach.c): the newest user/developer message (or `ask` result) with images as
 * [{label "Image #N", uri "attachment://N", mimeType, sourcePath}] (owned); app_bind_image_attachments wires it
 * into the tools' env for attachment:// */
json_t *app_image_attachments(app_t *a);
void app_bind_image_attachments(app_t *a);

/* returns NULL and sets *err on failure */
app_t *app_create(const app_opts_t *o, char **err);
void app_free(app_t *a);

/* run a prompt to completion (blocking). images: array of image blocks or NULL. */
/* a prompt refused before it reached the agent (no model credential and no fallback); the error was reported */
#define APP_PROMPT_REFUSED (-3)
int app_prompt(app_t *a, const char *text, json_t *images);
/* app_prompt plus hidden notices (owned array of messages, may be NULL) placed before the user message */
int app_prompt_ex(app_t *a, const char *text, json_t *images, json_t *notices);
/* composer attachments [{image, path?}] (owned): images normalized for the model, a hidden
 * image-attachment notice naming each source file (omp renderAttachmentSourceNotice) */
int app_prompt_attachments(app_t *a, const char *text, json_t *attachments);
/* steer a running agent with a composer submission and its attachments (owned) */
void app_steer_attachments(app_t *a, const char *text, json_t *attachments);
/* ---------- non-builtin slash commands (AgentSession.prompt expansion, skill commands) ---------- */
/* #tryExecuteCustomCommand (MCP prompt commands `<server>:<prompt> key=value`), expandSlashCommand (file
 * commands), expandPromptTemplate. Returns the text to send (owned; a copy of `text` when nothing matched),
 * or NULL when a command consumed the input (an MCP prompt that produced no text). `mcp` false skips MCP
 * prompt commands (UI-thread previews). */
char *app_expand_input(app_t *a, const char *text, bool mcp);
/* steer()/followUp(): only prompt templates expand (owned) */
char *app_expand_templates(app_t *a, const char *text);
/* the MCP prompt command named by "/<name> ..." exists */
bool app_is_mcp_prompt_command(app_t *a, const char *text);
/* ["skill:<name>" ...] are runnable (skills.enableSkillCommands) and `text` invokes a loaded skill: the skill
 * (borrowed) and the parsed invocation (owned, free with skill_invocation_free); NULL otherwise */
const skill_t *app_skill_command(app_t *a, const char *text, skill_invocation_t *inv);
/* the user-invoked `skill-prompt` custom message for `text` (owned; images appended to its content), or
 * NULL with *err ("Failed to load skill" cause) */
json_t *app_skill_message(app_t *a, const char *text, json_t *images, char **err);
/* the same with `context` (CLI stdin / @file text before the positional `/skill:` prompt) joined onto the args */
json_t *app_skill_message_ctx(app_t *a, const char *text, const char *context, json_t *images, char **err);
/* promptCustomMessage for a skill message (owned): runs the turn (blocking) */
int app_prompt_skill(app_t *a, json_t *msg);
/* run a hidden prompt (not shown in transcripts), e.g. goal continuations; custom_type tags the session entry */
int app_prompt_hidden(app_t *a, const char *text, const char *custom_type);
/* a synthetic agent-attributed user notice turn (dispatchPrompt(text, {attribution: "agent", synthetic: true})) */
int app_prompt_notice(app_t *a, const char *text);
int app_resume(app_t *a, char **err); /* the `.`/`c` continue shortcut; -1 + *err "Nothing to resume" */
bool app_has_unanswered_prompt(app_t *a); /* the history ends in a prompt the model has not answered (omp unansweredPrompt) */
int app_set_model(app_t *a, const char *pattern, char **err);
/* setThinkingLevel: an explicit choice of the user, which a subagent's effort ceiling does not limit */
void app_set_thinking(app_t *a, ai_effort_t e);
/* setThinkingLevelWithinCeiling: an automatic or agent-originated change (agent:// writes, prewalk, retry fallback) */
void app_set_thinking_within_ceiling(app_t *a, ai_effort_t e);
/* bring the level a model change just carried over back under the ceiling (an agent-originated one) */
void app_enforce_effort_ceiling(app_t *a);
/* clampThinkingLevelToCeiling at a->effort_ceiling on model m: level and ceiling go through m's effort aliases first (the
 * ceiling never below m's lowest effort) */
ai_effort_t app_cap_effort(const app_t *a, const ai_model_t *m, ai_effort_t e);
/* `auto`: classify each user turn (provisional level until the first); persists configured "auto" */
void app_set_thinking_auto(app_t *a);
/* cycleThinkingLevel: off (where the model can stop thinking) -> auto -> the supported efforts -> back to the first */
void app_cycle_thinking(app_t *a);
/* parse "auto" or an effort name and apply it; false for an unknown level */
bool app_set_thinking_level(app_t *a, const char *level);
/* ---------- plan mode (planmode.c) ---------- */
/* enter/leave read-only plan mode (mode_change entries, system prompt rebuild) */
void app_set_plan_mode(app_t *a, bool on);
/* plan_file NULL: the reference path / local://PLAN.md; apply_model: drive the session from modelRoles.plan first
 * (#applyPlanModeModel: interactive entry), the mode_change then records the pre-plan model */
void app_enter_plan_mode(app_t *a, const char *plan_file, bool apply_model);
void app_exit_plan_mode(app_t *a, bool approval); /* approval: the plan executes (the entered flag stays) */
void app_plan_apply_model(app_t *a); /* switch to modelRoles.plan (interactive plan entry) */
/* ACP: change the mode without touching the model; app_plan_sync_model then switches to the plan role on entry or
 * restores the pre-plan model after an exit (acp-agent.ts #syncPlanModel / #applyPlanModel) */
void app_set_plan_mode_keep_model(app_t *a, bool on);
void app_plan_sync_model(app_t *a);
bool app_plan_model_tracked(const app_t *a); /* a plan role is configured or a pre-plan model waits to come back */
void app_set_plan_file(app_t *a, const char *plan_file);   /* promote a reviewed plan into plan-mode state */
void app_set_plan_review_ui(app_t *a, bool on);
/* restore plan mode from the session's last mode_change (resume / switch): 1 plan, 0 none (plan_paused reads as none) */
int app_plan_restore_from_session(app_t *a);
/* ACP reopens a session in Default mode: one whose branch was left in plan mode gets the journaled pre-plan model and
 * thinking level back and its plan exit journaled (omp 672e93fb11). True when it was in plan mode. */
bool app_plan_restore_on_reopen(app_t *a);
void app_plan_record_approval(app_t *a, const char *path); /* mode_change none {approvedPlanFilePath} */
void app_exit_plan_mode_silently(app_t *a);
/* a `/new` boundary: plan mode ends unjournaled and the pre-plan model returns */
void app_plan_clear_transient(app_t *a);
bool app_plan_should_start(app_t *a); /* plan.defaultOnStartup applies to this (fresh) session */
void app_set_plan_reference(app_t *a, const char *path);
json_t *app_plan_reference_message(app_t *a); /* hidden plan-mode-reference prompt once per rewrite, or NULL */
json_t *app_plan_mode_message(app_t *a);      /* hidden plan-mode-context rules while plan mode is on, or NULL */
char *app_plan_path(app_t *a, const char *url);  /* on-disk path (owned) */
char *app_plan_read(app_t *a, const char *url);  /* owned content or NULL */
int app_plan_write(app_t *a, const char *url, const char *content);
strvec_t app_plan_list(app_t *a);                 /* local:// plan files (name ends in plan.md), newest first */
int app_plan_resolve(app_t *a, const char *supplied, char **path, char **content, char **title, char **err);
char *app_plan_normalize_title(const char *title, char **err);
char *app_plan_resolve_title(const char *supplied, const char *content, const char *path);
char *app_plan_humanize_title(const char *title);
char *app_plan_save_file_name(const char *title);
char *app_plan_autosave(app_t *a, const char *title, const char *content, char **err); /* path, NULL if off */
char *app_plan_approved_prompt(app_t *a, const char *path, const char *content, bool preserved);
int app_prompt_synthetic(app_t *a, const char *text); /* hidden agent-attributed developer prompt (blocking) */
/* plan-mode decision enforcement (#enforcePlanModeDecisionAtSettle): after a run that ended in plain text,
 * append the decision reminder and continue with tool_choice "required" (at most 3 times) */
int app_plan_settle(app_t *a, int rc);
void app_plan_yolo_arm(app_t *a); /* --plan-yolo: enter the plan phase before the first prompt */
void app_plan_note_tool_end(app_t *a, const char *tool, const tool_result_t *res, bool is_error);
void app_plan_note_user_turn(app_t *a);
bool app_plan_yolo_configured(const app_t *a); /* planYoloConfigured: the session runs --plan-yolo */
/* RpcPlanController.setEnabled: enter plan mode on local://PLAN.md keeping the model, or leave the plan mode it
 * entered (journaled); a request for the current state changes nothing */
void app_plan_host_set_enabled(app_t *a, bool on);
/* the RPC session-switch reconciler: leaves the plan mode the host entered (unjournaled), then journals the exit of a
 * transcript whose branch ends in plan mode (#leaveJournaledPlanMode, also run once at startup) */
void app_plan_host_session_changed(app_t *a);
void app_plan_leave_journaled(app_t *a);
typedef struct {
    char *role;
    const ai_model_t *model;
    ai_effort_t thinking;
    bool explicit_thinking;
} app_role_model_t;
/* configured role models in cycleOrder (smol, default, slow); *current = the active one's index */
size_t app_role_model_cycle(app_t *a, app_role_model_t **out, int *current);
void app_role_model_cycle_free(app_role_model_t *v, size_t n);
void app_apply_role_model(app_t *a, const app_role_model_t *e);
/* live prompt inputs or tools changed (proposeHeadRefresh / #applyActiveToolsByName): the committed head folds now
 * when allowed, else the change is held for a warm cache and rides notices (head.c) */
void app_rebuild_system_prompt(app_t *a);
/* the base system prompt rendered over live state, with the notice baselines it declares (head.c folds it) */
typedef struct {
    json_t *blocks;         /* system prompt blocks */
    json_t *mcp;            /* MCP server instructions shown */
    char *routes;           /* mounted MCP route guidance shown */
    strvec_t routed;
    bool catalog_delivered; /* block 0 carries the tool-command catalog */
} app_render_t;
void app_render_base(app_t *a, app_render_t *r);
void app_render_commit(app_t *a, const app_render_t *r);
void app_render_free(app_render_t *r);
/* takeMcpInstructionsNotice: the hidden notice of server instructions the model has not seen (added, changed or
 * withdrawn since the base prompt and the notices still in context), or NULL; owned message */
json_t *app_take_mcp_instructions_notice(app_t *a);
/* token count at which context maintenance triggers for a window (omp compaction.threshold* semantics) */
int64_t app_compaction_threshold(const ai_model_t *m, int64_t window); /* with compaction.modelThresholds */
int app_compact(app_t *a, const char *instructions, char **err);
/* CompactionResult of the latest compaction entry on the current path (owned; {} when none) */
json_t *app_compaction_result(app_t *a);
/* manual /compact with a mode (NULL, "soft", "remote", "snapcompact": compact-modes.ts) */
int app_compact_mode(app_t *a, const char *mode, const char *instructions, char **err);
/* `/handoff --local` (local-handoff.ts): a reviewable brief of the branch's task and recorded tool activity saved as a
 * session artifact, without a model call; the text to show (owned) */
char *app_local_handoff(app_t *a);
/* saveLocalHandoff: the brief saved as a session artifact: 0 with *file (owned), 1 when the branch has no recorded
 * task, -1 when it could not be saved */
int app_save_local_handoff(app_t *a, char **file);
#define LOCAL_HANDOFF_SAVE_FAILED "Could not save the local handoff; the session has not been changed."
int app_new_session(app_t *a);
/* newSession({sessionDir, sessionId}): a fresh session in `session_dir` (NULL: the configured one) under `session_id`
 * (NULL: a new id) */
int app_new_session_in(app_t *a, const char *session_dir, const char *session_id);
/* user `!cmd` / RPC bash: run, record a bashExecution message (session + context unless exclude); owned message
 * (plus BashResult counters) or NULL when the shell could not start */
json_t *app_user_bash(app_t *a, const char *cmd, bool exclude);
/* app_user_bash in two steps: run (streams merged output to on_output, stops when *cancel turns non-zero)
 * without touching the session, then record the result (session + context unless excluded). */
json_t *app_user_bash_run(app_t *a, const char *cmd, bool exclude, proc_output_cb on_output, void *ud,
                          volatile sig_atomic_t *cancel);
void app_record_bash(app_t *a, const json_t *result);
/* `$ code`: run Python in the eval tool's shared kernel (NULL when the eval tool is unavailable), then record
 * the pythonExecution message like app_record_bash */
json_t *app_user_python_run(app_t *a, const char *code, bool exclude, volatile sig_atomic_t *cancel);
void app_record_python(app_t *a, const json_t *result);
/* apply the steeringMode / followUpMode / interruptMode settings to the agent */
void app_sync_queue_modes(app_t *a);
/* the session journal of an approval wait (tool-approval-records.ts): tool_approval_requested before the prompt or
 * client dialog opens, one tool_approval_resolved on every exit (approved, rejected, cancelled) */
void app_approval_record_requested(app_t *a, const char *call_id, const char *name, const char *mode, const char *why);
void app_approval_record_resolved(app_t *a, const char *call_id, const char *name, bool approved, const char *why);
/* the approval of an eval prelude's host call (`name` as in tools.approval.<name>); false with *err (owned) when refused */
bool app_approve_prelude(app_t *a, const char *name, const json_t *args, const char *call_id, const char *parent_id,
                         volatile sig_atomic_t *cancel, char **err);
int app_switch_session(app_t *a, const char *path, char **err);
/* entry NULL: the whole branch; "": an empty fork. `trigger`: the new header's forkTrigger (session_fork) */
int app_fork_from(app_t *a, const char *entry_id, const char *trigger, char **err);
/* /btw branch: fork the session at `leaf_id` (which must still be the leaf of `session_id`) and append the side
 * question and its answer (branchFromBtw). 0, or -1 + *err (owned). */
/* UsageResetWait: wait out a usage limit until `deadline_ms` (wall clock), or until another account is signed in to
 * `provider`, here or in another process; *cancel ends it */
void app_usage_reset_wait(const char *provider, int64_t deadline_ms, volatile sig_atomic_t *cancel);
/* AgentSession.navigateTree: move the leaf to `target_id` in the same session file, the path it leaves staying as a
 * branch (the move behind Esc Esc, /branch, /rewind and /tree). A user request rewinds past itself (leaf = its parent,
 * its text in *editor_text, set only then); any other entry stays on the branch, landing through the recorded results
 * of its tool-call batch (app_resolve_cut_leaf). With `summarize`, the abandoned branch (old leaf back to the common
 * ancestor) is summarized by the current model (branch-summary prompt, or `custom_instructions`) and a
 * branch_summary entry is recorded at the new position. `keep_part` >= 0: an assistant message is kept only up to and including
 * that content part, as a cut copy on a new branch with the results of the calls it keeps. Blocking (run off the UI thread when summarizing).
 * Returns 0 ok, 1 aborted (app_abort_branch_summary), -1 error (*err owned). */
typedef struct {
    char *editor_text;   /* owned, NULL when none */
    json_t *attachments; /* a rewound prompt's images for the composer: [{image, path?}] (owned), NULL when none */
    bool summarized;     /* a branch_summary entry was written */
    bool moved;          /* the leaf changed (false: already there) */
} app_nav_result_t;
/* userTurnForRewind (omp 304496793d): the branch a rewound prompt (`entry`, its message `request`) leaves ends before
 * the prompt's first prelude (its magic keyword and attachment notices, promptPrelude), never crossing another message,
 * a /clear, a compaction or a summary; its images go back to the composer with the source paths their attachment
 * notices recorded (*attachments: [{image, path?}] or NULL). Owned parent id, NULL at the root. */
char *app_rewound_turn_parent(const session_t *s, const json_t *entry, const json_t *request, json_t **attachments);
int app_navigate_tree(app_t *a, const char *target_id, int keep_part, bool summarize, const char *custom_instructions,
                      app_nav_result_t *out, char **err);
void app_abort_branch_summary(app_t *a);
/* #resolveCutLeaf: `entry_id`, extended through the recorded tool results of the assistant tool-call batch it sits
 * in, so a cut never ends on calls the session answered (owned) */
char *app_resolve_cut_leaf(const session_t *s, const char *entry_id);
int app_branch_from_btw(app_t *a, const char *question, const json_t *images, const json_t *assistant,
                        const char *leaf_id, const char *session_id, char **err);
void app_abort(app_t *a);
void app_abort_user(app_t *a); /* abort({reason: USER_INTERRUPT_LABEL}): Esc, `.`/`c`, loop-mode Esc, RPC abort */
/* AgentSession.runEphemeralTurn: one side-channel turn on the current model, system prompt, tool catalog and
 * history (plus `streaming`, the in-flight assistant reply, and the no-tools reminder), never recorded. */
typedef struct {
    const char *prompt_text;
    const json_t *prompt_images;  /* image blocks or NULL */
    const json_t *history;        /* detached side messages placed before the prompt, or NULL */
    const char *conversation_key; /* provider lineage of a keyed side conversation; NULL: one-off */
    const json_t *streaming;      /* snapshot of the streaming assistant message, or NULL */
    bool dedupe;                  /* dedupeEphemeralReply the reply */
    size_t reply_max_bytes;       /* with dedupe: byte cap, 0 = unlimited */
    void (*on_text_delta)(void *ud, const char *delta); /* called on the requesting thread */
    void *ud;
    volatile sig_atomic_t *cancel;
    /* onUsage: journal the billed request (errors included) as an off-transcript model_usage entry of this purpose
     * and charge it to the cost gate (NULL: not recorded) */
    const char *usage_purpose;
    /* with usage_purpose: a reply that stopped normally is handed back here (owned) with its owner instead of being
     * journaled, for app_note_offered_usage once the caller knows whether it offered it (composer predictions) */
    json_t **pending_usage;
    struct app_usage_owner *pending_owner;
    bool reads_conversation; /* recorded as a read of the conversation's cache entry although capped (composer predictions) */
    /* output cap (0 = none); a capped budget-thinking model turns reasoning off (a hard resource boundary) */
    int64_t max_tokens;
    /* minimizeEffort: the lowest effort where a per-message control carries it. omc has no mid-conversation effort
     * controls, so the session's reasoning is kept (the cache-preserving case upstream) */
    bool minimize_effort;
    /* readTools {read, grep, glob} (/btw): those run from a fresh slate, as many rounds as the model needs (cancel
     * stops them); every other call is refused. false: the no-tools reminder, calls dropped */
    bool read_tools;
} app_ephemeral_t;
/* AgentSession.ephemeralMaxTokensPreservesRequest: an app_ephemeral_t max_tokens cap on the current model is honored
 * without otherwise changing the request (a capped budget-thinking model would turn thinking off) */
bool app_ephemeral_max_tokens_preserves_request(app_t *a);
/* Returns the final assistant message (toolCall blocks dropped, owned) and *reply (owned: trimmed, deduped when
 * asked), or NULL with *err (owned; "Request was aborted" after a cancel). */
json_t *app_ephemeral_turn(app_t *a, const app_ephemeral_t *e, char **reply, char **err);
char *app_dedupe_ephemeral_reply(const char *text, size_t max_bytes); /* owned */
int app_branch_to(app_t *a, const char *entry_id);  /* move the session leaf and reload context */
int app_clear_context(app_t *a);                    /* reset boundary: empty context, same session */
/* AgentSession.freshSession: rotate the provider session id and drop provider stream state; -1 while streaming,
 * else the number of provider states pruned */
int app_fresh_session(app_t *a);
/* /move: relocate the session to `dir` (an existing directory) and re-scope the process, settings, discovery,
 * commands and the system prompt to it (InteractiveMode.applyCwdChange). 0, or -1 with *err (owned); a failure
 * leaves the session where it was */
int app_move(app_t *a, const char *dir, char **err);
/* announceSessionMove: record the move (`session-move` custom message) for the model; the message (owned) to paint */
/* isEmptySession: no message yet and no turn running: a /move goes unannounced, as if the session had started there */
bool app_move_is_quiet(app_t *a);
json_t *app_announce_move(app_t *a, const char *from_cwd, const char *cwd);
/* /switch-folder (omc-only): a displayed `session-folder` custom message telling the model the session now runs in
 * `cwd` while `from_cwd` keeps its own files; same shape and return as app_announce_move */
json_t *app_announce_switch_folder(app_t *a, const char *from_cwd, const char *cwd);
/* /switch-folder (omc-only): after a session opens, tell the model when it last worked in another folder than a->cwd
 * (its newest `session-move` / `session-folder` message, else its own cwd when this folder lists it through a link).
 * Called on resume (app_switch_session) and on a resumed start. Returns whether a notice was added. */
bool app_note_folder(app_t *a);
/* the session dir the /resume picker lists for this folder (the cwd's), owned */
char *app_session_dir_here(app_t *a);
/* multi-root workspace edits applied to the live session (system prompt refreshed) */
int app_add_workspace_dir(app_t *a, const char *dir, char **resolved, char **err); /* session_add_workspace_dir */
int app_remove_workspace_dir(app_t *a, const char *dir, char **resolved);          /* session_remove_workspace_dir */
/* formatWorkspaceDirectories: "Workspace directories:\n  <cwd> (working directory)\n  <extra>..." with an
 * optional leading note line (owned) */
char *app_workspace_dirs_text(app_t *a, const char *note);
/* workspaceDirectoryLines: "<cwd> (working directory)" then the extra directories, one per line after `indent` (owned) */
char *app_workspace_dir_lines(app_t *a, const char *indent);
/* resolveToCwd for a user-typed path (~, absolute, "/" = cwd) (owned) */
char *app_resolve_user_path(app_t *a, const char *p);
/* AgentSession.retry (turn-recovery.ts retry): with the agent idle, strip the failed/aborted last turn (and its
 * synthetic tool results) from context, or, for a fully failed tool batch, its results (the session leaf moves back
 * to the calling turn) so the continuation re-executes the calls; a restored session whose context already lost the
 * failed turn asks the display transcript. False when busy or nothing to retry. Resets the retry budget. */
bool app_retry_prepare(app_t *a);
/* app_retry_prepare with replayTools: false never strips a failed tool batch for re-execution (the model answers from
 * where the transcript stops) */
bool app_retry_prepare_ex(app_t *a, bool replay_tools);
bool app_retry_available(app_t *a);           /* app_retry_prepare would retry (no changes made) */
int app_retry(app_t *a, char **err);          /* app_retry_prepare + agent_continue (blocking); *err "Nothing to retry" */
/* hasAbortedToolCallTail: idle, and the last turn died on a tool call (Esc during a tool, a stream failure after
 * tool calls): the TUI's idle "F5 to retry" row */
bool app_has_aborted_tool_call_tail(app_t *a);
/* /shake (shake-types.ts ShakeResult): mode "elide" | "images" | "thinking"; rewrites the branch on disk */
typedef struct {
    const char *mode;
    int tool_results_dropped, blocks_dropped, images_dropped, thinking_dropped;
    int64_t tokens_freed;
} app_shake_result_t;
void app_shake(app_t *a, const char *mode, app_shake_result_t *out);
char *app_shake_summary(const app_shake_result_t *r); /* formatShakeSummary (owned) */
char *app_generate_title(app_t *a);                 /* owned or NULL */
bool app_set_advisor(app_t *a, bool on);           /* returns whether an advisor is now active */
char *app_job_results_text(app_t *a); /* settled background jobs as the async-result notice (owned) or NULL */
/* deliveries held for a turn of their own (settled results, notify matches, peer messages) fold into context without a
 * turn (omp #recordWithoutTurn): a user interrupt ended the wait on background jobs, or a prompt starting takes them
 * along (#foldIdleDeliveriesIntoPrompt). Returns a clone of the recorded message for the transcript, or NULL. */
json_t *app_fold_job_results(app_t *a);
/* hasPendingAsyncWork: a background job is running or a settled one is not yet delivered */
bool app_pending_async_work(app_t *a);
/* after a run: hidden follow-up prompt (owned) from the advisor or goal mode, or NULL; *custom_type names it.
 * prev_type is the custom type of the run that just ended (NULL for a user prompt). */
char *app_after_run(app_t *a, const json_t *run_messages, const char *prev_type, const char *mode, const char **custom_type);
json_t *app_stats(app_t *a); /* {tokens, cost, messages, contextPercent, ...} owned */
char *app_model_label(app_t *a); /* "provider/id" owned */
/* the primary model an active retry fallback stands in for (TurnRecovery.retryFallbackPrimary), NULL when none */
const ai_model_t *app_retry_fallback_primary(const app_t *a);
const char *app_session_file(app_t *a);
/* run a one-shot completion with no tools (titles, summaries) */
/* generateTitle: a plain title from the title models (title-system.md) for `text`, asked in turn until one names it or
 * declines; owned normalized title or NULL */
char *app_generate_title_from(app_t *a, const char *text);
/* same with a custom system prompt (NULL = title-system.md) */
char *app_generate_title_with(app_t *a, const char *text, const char *system_prompt);
char *app_complete_text(app_t *a, const ai_model_t *m, const char *system, const char *user, ai_effort_t effort);
/* the same, journaling the billed request as a model_usage entry of `usage_purpose` (NULL: none) */
char *app_complete_text_for(app_t *a, const ai_model_t *m, const char *system, const char *user, ai_effort_t effort,
                            const char *usage_purpose);
/* an off-transcript side request billed `msg` (any thread): journaled at once as a model_usage entry {purpose, api,
 * provider, model, usage, stopReason, errorMessage?, duration?, ttft?} on the leaf, and charged to the cost gate when the
 * session writer next flushes */
void app_note_side_usage(app_t *a, const char *purpose, const json_t *msg);
/* the session and leaf a side request starts from: its model_usage entry is journaled there (appendModelUsage owner) */
typedef struct app_usage_owner {
    char *session, *parent;
    bool set;
    /* the request replays the live conversation, so a cache read of it is a read of the conversation's entry: its send time is
     * recorded as conversationReadAt */
    bool reads_conversation;
} app_usage_owner_t;
void app_usage_owner(app_t *a, app_usage_owner_t *o);
void app_usage_owner_free(app_usage_owner_t *o);
/* app_note_side_usage on `owner` (NULL: the leaf now), with duration/ttft and, when `completion`, omp's completion
 * record ({prompt?, reply}) */
void app_note_side_usage_ex(app_t *a, const char *purpose, const json_t *msg, const app_usage_owner_t *owner,
                            bool completion, const char *prompt);
/* journalCompletion: app_note_side_usage_ex with the model role the request resolved through (`role`, NULL: none) */
void app_journal_completion(app_t *a, const char *purpose, const char *role, const json_t *msg, const app_usage_owner_t *owner,
                            bool completion, const char *prompt);
/* the composer prediction's record: the completion carries `offered` and, when offered, the offered text as `reply` */
void app_note_offered_usage(app_t *a, const char *purpose, const json_t *msg, const app_usage_owner_t *owner,
                            const char *offered_reply);
/* child session for subagent `agent_name` (agents dirs); model_override (pattern) and append_prompt are optional */
app_t *app_subagent_new(app_t *parent, const char *agent_name, const char *model_override, const char *append_prompt,
                        char **err);
/* … whose transcript persists at `session_file` (`<artifacts>/<id>.jsonl`; NULL = in memory) */
/* resolveAgentModelPatterns for agent kind `an` (definition `def`): the request model, task.agentModelOverrides[an], the
 * definition's own `model` (bar session-inheriting aliases), else the parent's active model */
strvec_t app_agent_model_patterns(app_t *parent, const char *an, const json_t *def, const char *model_override);
app_t *app_subagent_new_at(app_t *parent, const char *agent_name, const char *model_override, const char *append_prompt,
                           const char *session_file, char **err);
/* subagent runner (task tool) */
char *app_run_subagent(tool_env_t *env, const char *agent_name, const char *assignment, const char *context,
                       json_t **details, volatile sig_atomic_t *cancel);

/* resolve api key for a model (auth.json / env / --api-key) */
char *app_api_key_for(const ai_model_t *m);
/* pick a default model: settings modelRoles.default, else first provider with credentials */
const ai_model_t *app_default_model(void);
/* cycleOrder setting (default smol, default, slow) */
strvec_t app_cycle_order(void);
/* Ctrl+P role cycling (model-controls.ts cycleRoleModels): switches the session model to the next role
 * model; returns the new role's index in app_cycle_order(), or -1 when one or no role model resolves */
int app_cycle_role_model(app_t *a, bool backward);
/* getRoleModelCycle: cycleOrder roles that resolve over the available chat models (owned array, free with
 * app_role_cycle_free) and, in *current, the live one's index (recorded role while its model is live, else
 * the first entry running the session model, else 0) */
typedef struct {
    char *role;
    int order_index; /* index in app_cycle_order() */
    const ai_model_t *model;
    const char *level; /* static or NULL */
    bool explicit_level;
} app_role_entry_t;
size_t app_role_cycle(app_t *a, app_role_entry_t **out, int *current);
void app_role_cycle_free(app_role_entry_t *v, size_t n);
/* applyRoleModel: the role's model (model_change role = the role) and its explicit thinking level */
void app_apply_role_entry(app_t *a, const app_role_entry_t *e);
/* setModelTemporary: session-only switch (model_change role "temporary" unless `role`), never persisted;
 * `level` an explicit thinking selector or NULL (keep / re-clamp). -1 + *err "No API key for p/id" */
int app_set_model_temporary(app_t *a, const ai_model_t *m, const char *level, const char *role, char **err);
/* adoptDefaultModel after a sign-in to `provider`: a session-only default when no model is selected (NULL otherwise) */
const ai_model_t *app_adopt_default_model(app_t *a, const char *provider);
/* a role's model (resolveModelRoleValue("@role") over its candidate pool) */
const ai_model_t *app_role_model(const char *role, ai_effort_t *effort_out, bool *has_effort);
/* first answer from `models` (skipping the session model), then the session model; owned or NULL */
char *app_complete_first(app_t *a, const mr_pool_t *models, const char *system, const char *user, ai_effort_t effort);
/* helpers shared with compaction.c: a notice through a->notice, the agent context rebuilt from the session
 * (load_session_into_agent), and the per-request options of the live loop (prepareSimpleStreamOptions) */
void app_notice(app_t *a, const char *level, const char *fmt, ...) PRINTF_LIKE(3, 4);
/* emitNotice(level, message, source): a notice its consumers can tell apart by omp's source tag ("cost-gate", "auth",
 * "priority"); app_notice_source() reads it from inside a notice callback (NULL for untagged notices) */
void app_notice_src(app_t *a, const char *level, const char *source, const char *fmt, ...) PRINTF_LIKE(4, 5);
const char *app_notice_source(void);
void app_reload_context(app_t *a);
/* refreshSkillsAndCommands: rediscover skills (the system prompt's list too) and the file-based slash commands for the
 * cwd, then rebuild the system prompt; call while no turn runs */
void app_refresh_skills_and_commands(app_t *a);
/* `/reload` on this session (foldHead / reloadContext): a main session runs the host's plugin reload (task agents
 * where `reload_task_agents`, skills, file commands), a subagent only its own skills; then the head folds now (true
 * when the model's head changed), or with `keep` the change is proposed and held while the cache is warm (false) */
bool app_reload(app_t *a, bool keep);
/* `/reload tree`: app_reload on every live subagent below `a` */
typedef struct {
    int reloaded, changed;
} app_reload_tree_t;
void app_reload_subagents(app_t *a, bool keep, app_reload_tree_t *out);
/* the provider-boundary image chain for a request beside the main loop's (/btw, a handoff, the auto-learn capture): images
 * the conversation's requests left out for `m` (session_image_evictions) stay out, and what it drops itself is not kept */
void app_prepare_images(app_t *a, json_t *messages, const ai_model_t *m, const json_t *system, const json_t *tools);
void app_fill_request_opts(app_t *a, ai_stream_opts_t *o);
/* /sampling: a parameter's effective value ("temperature", "topP", "topK": the session override, else the setting;
 * NAN = provider default), and setSamplingOverride (NAN clears it; journaled as a sampling_change entry) */
double app_sampling_value(app_t *a, const char *key);
void app_set_sampling_override(app_t *a, const char *key, double value);
/* omitsDemotedReasoning(model): this session turned replayed foreign reasoning off after a refusal and `m`'s classifier
 * refuses reasoning replayed as text; sets o->omit_demoted_reasoning (a caller's own true is kept) */
bool app_omits_demoted_reasoning(app_t *a, const struct ai_model *m);
void app_omit_demoted_opts(app_t *a, const struct ai_model *m, ai_stream_opts_t *o);
const json_t *app_session_metadata(app_t *a, const char *provider);
/* the prompt-cache key a fork still shares with its parent (owned, NULL none), and the options that send it */
char *app_fork_cache_key(app_t *a, bool commit);
void app_apply_fork_cache_key(const ai_model_t *m, const char *key, ai_stream_opts_t *o);

/* record paid cache-warm requests (cachewarm.c) as model_usage entries; call from the session's own thread */
void app_flush_warm_usage(app_t *a);
/* compaction model candidates in attempt order */
void app_compaction_candidates(app_t *a, mr_pool_t *out);
/* parse "pattern:effort" */
const ai_model_t *app_resolve_model_pattern(const char *pattern, ai_effort_t *effort_out, bool *has_effort);
/* MCP form elicitation through the session's form surface (mcpelicit.c); idempotent */
void app_mcp_elicit_install(void);

#endif
