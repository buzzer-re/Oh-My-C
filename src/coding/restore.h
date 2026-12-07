/* restore.h - exit diagnostics (port of omp session/exit-diagnostics.ts and AgentSession #recordToolExecutionStart /
 * #recordSessionExit): the `tool_execution_start` and `session_exit` records omc writes, and `omc --restore` going on
 * with the turn a session's last process left unfinished (findUnfinishedTurn / createInterruptedToolResults /
 * createInterruptedTurnAbortMessage and AgentSession.restoreInterruptedTurn's preparation). */
#ifndef OMC_RESTORE_H
#define OMC_RESTORE_H

#include "coding/app.h"

#define INTERRUPTED_TURN_ERROR "Previous OMC process exited before completing the turn."

/* hasRestorableTurn on the current branch: the turn the last process left unfinished (a prompt or tool results the model
 * never answered, tool calls without results; a trailing eval snapshot after a finished answer does not count), or one
 * exit recovery already closed. A cut-off turn is closed first: "outcome unknown" results for its unresolved calls and
 * the interrupted-turn abort are appended to the session and the agent. True when an app_retry() should go on with it;
 * *branch (may be NULL) then receives the branch's entries as they were before (owned). */
bool app_restore_interrupted_turn(app_t *a, json_t **branch);
/* restoreTerminatedBashJobs, once the restored turn's retry is under way: a background bash job the branch shows running
 * with no recorded outcome, unknown to this process, is published as a failed job ("its outcome is unknown") so `wait`,
 * proc:// and the delivery see it instead of an id that never existed */
void app_restore_terminated_jobs(app_t *a, const json_t *branch);

/* #recordToolExecutionStart: a `tool_execution_start` custom entry {toolCallId, toolName, startedAt, args?: the
 * command/path projection, intent?} before the tool runs (its result follows it on the branch) */
void app_record_tool_start(app_t *a, const char *tool_call_id, const char *tool_name, const json_t *args, const char *intent);
/* #recordSessionExit, once per app: a `session_exit` custom entry {reason, kind, recordedAt, pendingToolCalls?} at the
 * end of the session's current branch. `reason` is "dispose" (a normal teardown, kind normal), "exit" (a turn the
 * process shutdown cut off, kind process_exit), "sigterm" / "sighup" / "sigint" (kind signal); NULL marks the exit
 * handled without a record (a death omp records nothing for). Nothing is written for a session without an assistant
 * message or a pending tool call, or one another running process owns. */
void app_record_session_exit(app_t *a, const char *reason);

/* sdk.ts createAgentSession on a resumed session: a turn whose recorded exit follows its non-terminal tail (no exit
 * assumed) is closed in the session like --restore closes it, before the context is loaded */
void app_recover_exited_turn(app_t *a);
/* describePendingToolCalls: main.ts's resume warning "Previous session ended while N tool call(s) remained pending:
 * <tool> <id> command `…`, …. The prior OMC process exited before recording tool result(s)." or NULL (owned) */
char *restore_describe_pending(json_t *const *ents, size_t n);

/* pure parts (tests): hasRestorableTurn over root..leaf entries (assumeExit); the bash jobs a branch leaves running
 * without an outcome, [{id, label}] in first-seen order (owned) */
bool restore_branch_restorable(const json_t *entries);
json_t *restore_unsettled_bash_jobs(const json_t *branch);
/* lastBatchStarted: a call of the branch's last tool batch since its last user prompt has a `tool_execution_start`
 * marker after the batch (its effects may have landed, so --restore must not replay the batch) */
bool restore_last_batch_started(const json_t *branch);
/* collectPendingToolCalls over root..leaf entries: [{toolName, assistantTimestamp?, toolCallId?, args?, startedAt?,
 * intent?}] in omp's order and key order (owned); summarizeToolArguments: {command?, path?} truncated to 200 UTF-16
 * units, or NULL (owned) */
json_t *restore_pending_tool_calls(json_t *const *ents, size_t n);
json_t *restore_summarize_args(const json_t *args);

#endif
