/* guards.h - default-on agent guards of omp's AgentSession:
 *   - cross-turn tool-call loop guard (pi-ai utils/tool-call-loop-guard.ts, session/stream-guards.ts LoopGuards,
 *     session/tool-call-loop-redirect.ts; model.toolCallLoopGuard.*)
 *   - todo tracker reminders (session/todo-tracker.ts: stop-time completion reminder + mid-run nudge;
 *     todo.reminders, todo.remindersMax)
 *   - empty / unexpected stop recovery (session/turn-recovery.ts handleEmptyAssistantStop /
 *     handleUnexpectedAssistantStop, session/unexpected-stop-classifier.ts; features.unexpectedStopDetection)
 * The stream loop guard lives in ai/loop_guard.c. */
#ifndef OMC_GUARDS_H
#define OMC_GUARDS_H

#include "agent/agent.h"

struct app;
typedef struct guards guards_t;

guards_t *guards_new(void);
void guards_free(guards_t *g);

/* a new prompt cycle (user or hidden prompt): todo reminder/nudge budgets and stop-retry counters restart */
void guards_reset_cycle(struct app *a);
/* print mode: stop-time todo reminders never start extra turns (omp disableStopTimeTodoReminders) */
void guards_disable_stop_reminders(struct app *a);
/* the goal entered or left `paused`: a pause stops continuation while the agent is blocked on the user, so the todo
 * reminders stay silent until a resume or the next prompt */
void guards_set_goal_paused(struct app *a, bool paused);
/* agent events: tool results feed the todo tracker; turn ends run the tool-call loop guard (redirect steered in) */
void guards_on_event(struct app *a, const agent_event_t *ev);
/* turn end after background-job delivery: the hidden mid-run todo nudge (steered in) */
void guards_mid_run_nudge(struct app *a, const agent_event_t *ev);
/* after a run settles (omp agent_end order: these first, then the plan-mode decision reminder, then the todo
 * reminder): the empty-stop / unexpected-stop / length-stop retries. 1 = a hidden retry message was appended (or the
 * context compacted), agent_continue(); 2 = a capped empty or length stop (terminal, no reminders); 0 = nothing */
int guards_stop_recovery(struct app *a);
/* the stop-time todo completion reminder; true when it was appended and the caller must agent_continue() */
bool guards_todo_reminder(struct app *a);
/* the newest user-typed message's text (owned, NULL without one) */
char *guards_latest_request(struct app *a);
/* a ToolCallLoopGuard of its own for a detached loop (the auto-learn capture; `g` from guards_new): records one turn
 * end; returns the repeated tool's name (owned) and *count once the model.toolCallLoopGuard threshold is reached */
char *guards_loop_observe(guards_t *g, const json_t *msg, const json_t *results, const json_t *unresolved, int *count);

/* exposed for tests: todo-tracker isAwaitingUserAnswer over assistant text */
bool guards_awaiting_user_answer(const char *text);
/* exposed for tests: tool-call canonical hash / arguments summary (JSON.stringify of key-sorted args minus `i`) */
char *guards_canonical_args(const json_t *args);

#endif
