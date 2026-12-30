/* compaction.h - context maintenance (port of omp coding-agent session/session-maintenance.ts, compaction-methods.ts,
 * compact-modes.ts, session-handoff.ts and agent compaction/{compaction,shake,pruning}.ts): the
 * compaction.methodOrder ladder for manual and automatic passes, the summary ("soft") method with omp's
 * preparation (cut point, split turns, file operations, short summary), provider-native ("remote") compaction
 * (OpenAI Responses /responses/compact, the Anthropic compaction beta), handoff documents, shake (fenced/XML
 * regions, recent-tail protection, artifact offload) and per-turn pruning (supersedeReads, dropUseless).
 * The app.h entry points app_compact / app_compact_mode / app_shake are implemented here. */
#ifndef OMC_COMPACTION_H
#define OMC_COMPACTION_H

#include "coding/app.h"

typedef enum { CMP_THRESHOLD, CMP_OVERFLOW, CMP_IDLE, CMP_INCOMPLETE } cmp_reason_t;

/* CompactionCheckResult bits of an automatic pass */
enum { CMP_NONE = 0, CMP_COMMITTED = 1, CMP_REWRITTEN = 2, CMP_BLOCKED = 4 };

/* runAutoCompaction: the first usable method of compaction.methodOrder, falling through on failure.
 * trigger_tokens (<= 0: unknown) is the context size that fired the pass. */
int cmp_auto(app_t *a, cmp_reason_t reason, bool will_retry, int64_t trigger_tokens);
/* compact(focus, {mode: "handoff"}): generate a handoff summary from a snapshot of the branch without interrupting
 * the live turn, then apply it at a safe boundary (between tool turns, at the run's end, or through `idle_commit`,
 * which must call cmp_bg_apply only while no run can start, and return what it returned; NULL: when no run holds
 * the agent). Blocks the calling thread until applied, failed or cancelled; 0 = committed, else -1 + *err
 * ("Compaction cancelled", "Conversation changed while compacting; discarded the summary", ...). */
int app_handoff_background(app_t *a, const char *focus, bool (*idle_commit)(app_t *, void *), void *ud, char **err);
/* commit a ready background compaction on the thread that owns the idle or boundary agent; true when committed */
bool cmp_bg_apply(app_t *a);
/* a background compaction is preparing or waiting to apply (isBackgroundCompacting) */
bool cmp_bg_active(app_t *a);
/* abortCompaction for the background pass: true when one was running */
bool cmp_bg_abort(app_t *a);
/* post-turn maintenance (checkCompaction threshold case): stale-result pruning, tool-output pruning, then
 * the threshold check */
void cmp_after_turn(app_t *a);
/* maintainContextMidRun: called between tool-loop turns (the agent continues) */
void cmp_mid_turn(app_t *a, const json_t *assistant);

/* runPrePromptCompactionIfNeeded: the pending prompt (`pending` messages) pushes the context over the trigger */
void cmp_before_prompt(app_t *a, const json_t *pending);
/* cancelSpeculation + resetColdCompactionState: cancel and join a background speculation and forget a failed pass (session
 * transitions, app teardown) */
void cmp_cancel_speculation(app_t *a);
/* compactionSpeculation: 0 idle, 1 a summary is being written, 2 one is ready. Never waits: while a pass holds the state, what
 * was last seen. UI thread. */
int cmp_speculation(app_t *a);
/* clearCompactionFailure: forget that automatic compaction could not get the context under the ceiling (the session or
 * branch changed, the user made room) */
void cmp_clear_failure(app_t *a);
/* automatic follow-up turns (goal continuation, todo reminder) wait until a threshold pass gets under the ceiling again */
bool cmp_blocks_follow_up(app_t *a);
/* SessionMaintenance.compactionBoundaries: where a threshold pass runs on the live model and where its summary is
 * prepared in the background, in percent of the context window, by the checks those passes apply themselves. Owned
 * `{thresholdPercent, speculationPercent}` (speculationPercent null when nothing is prepared ahead), or a JSON null when no
 * threshold pass would compact or the window is unknown. Any thread. */
json_t *cmp_boundaries(app_t *a);
/* cache-warming bridge compaction (CacheBridgeCompactor): cost inputs for compacting a prompt_tokens prompt, false when
 * no bridge-capable method (remote or handoff, async and mid-turn compaction on) can run now */
bool cmp_bridge_estimate(app_t *a, int64_t prompt_tokens, int64_t *summary_tokens, int64_t *kept_tokens);
/* start compacting the history before the pending tool call in the background (taking over a running speculation of
 * a bridge-capable method) and wait until it settles or *stop: CMP_BRIDGE_ARMED (commits at the next mid-run boundary),
 * _FAILED_ACCEPTED (a provider billed it, so it read the cache), _FAILED_UNACCEPTED */
enum { CMP_BRIDGE_ARMED = 1, CMP_BRIDGE_FAILED_ACCEPTED, CMP_BRIDGE_FAILED_UNACCEPTED };
int cmp_bridge_start(app_t *a, volatile sig_atomic_t *stop);

/* resolveCompactionMethodOrder of compaction.methodOrder (owned strings); `a` (may be NULL) drops `remote` while a retry
 * fallback stands in for a primary that cannot replay its provider-native compaction */
strvec_t cmp_method_order(const app_t *a);
/* ManualCompactionNoOpError: a manual pass that changed nothing ("Nothing to compact…", "Already compacted",
 * "Nothing to shake") is a warning and counts as done */
bool cmp_noop_error(const char *err);
/* canUseRemoteCompaction for omc's transports (OpenAI Responses V1, Anthropic compaction beta) */
bool cmp_remote_supported(const ai_model_t *m);
/* SessionMaintenance.contextFitsModel: the stored context (minus `excluded`) fits m's window less its reserve */
bool cmp_context_fits_model(app_t *a, const ai_model_t *m, const json_t *excluded);
/* overrunsNativeCompaction: `reader` cannot replay the OpenAI-native compaction the active model reads, nor hold the
 * history behind it; a manual pass for `a->compact_reader` then starts with a handoff */
bool cmp_overruns_native(app_t *a, const ai_model_t *reader);
/* the window, not the output cap, is what cut this `length` reply: its prompt was over the compaction trigger, or prompt and
 * output over the window's own prompt budget (also for an unknown window). *occupied: prompt + output */
bool cmp_window_exhausted(app_t *a, const json_t *assistant, int64_t *occupied);
/* rough per-message token estimate (omp uses its tokenizer) */
int64_t cmp_message_tokens(const json_t *msg);

/* pure shake region scan: [start, end) byte ranges of fenced code blocks and top-level XML elements
 * (scanTextForBlockRanges + mergeRanges); returns the count, ranges in out (owned, 2 per range) */
size_t cmp_block_ranges(const char *text, size_t **out);
/* SessionHandoff's document check `/^## Goal[ \t]*\r?$/m`: a `## Goal` heading line anywhere in the text */
bool cmp_handoff_has_goal(const char *text);
/* readToolSupersedeKey (owned; NULL when exempt); `result` (may be NULL): the toolResult, whose details.readTarget names the
 * file really opened. "\x01" / "\x02" stand for omp's U+0000 / U+0001 separators. */
char *cmp_read_supersede_key(const char *tool, const json_t *args, const json_t *result);

#endif
