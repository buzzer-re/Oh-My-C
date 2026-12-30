/* ttsr.h - Time Traveling Stream Rules: regex rules that interrupt a streaming response and inject guidance. */
#ifndef OMC_TTSR_H
#define OMC_TTSR_H

#include "ai/ai.h"
#include "coding/discovery.h"

#include <signal.h>

typedef struct ttsr ttsr_t;

ttsr_t *ttsr_new(const discovery_t *disc);
void ttsr_free(ttsr_t *t);
size_t ttsr_rule_count(const ttsr_t *t);

/* Reset stream buffers (call at the start of each assistant attempt). */
void ttsr_reset(ttsr_t *t);
/* TtsrManager.resetSession (omp ec0f18532e): a new transcript (/new, RPC new_session) starts with no repeat history;
 * the rules stay registered. /clear and compaction keep it. */
void ttsr_reset_session(ttsr_t *t);
/* TtsrCoordinator.onTurnEnd: one more completed turn for the repeat gap; undelivered tool reminders are dropped */
void ttsr_turn_end(ttsr_t *t);
/* an aborted or errored response runs none of its calls: their buckets go, unmarked, so a retry can deliver them */
void ttsr_drop_tool_buckets(ttsr_t *t);
/* Feed a streaming event. Returns true when the stream must be interrupted now. */
bool ttsr_on_event(ttsr_t *t, const ai_event_t *ev);
/* After an interrupt: owned injection text (ttsr-interrupt.md for each pending rule) or NULL; clears pending
 * and marks the rules injected. *names_out receives an owned array of rule names. */
char *ttsr_take_interrupt(ttsr_t *t, json_t **names_out);
/* Non-interrupting tool matches: owned reminder text for a tool call id (ttsr-tool-reminder.md), or NULL. */
char *ttsr_take_tool_reminder(ttsr_t *t, const char *tool_call_id);
/* Non-interrupting prose matches queued for after the message: owned text or NULL. */
char *ttsr_take_deferred(ttsr_t *t);

/* ---------- rules against completed outputs (the live session, /omfg, `omc ttsr`) ---------- */

struct app;
typedef enum { TTSR_TEXT, TTSR_THINKING, TTSR_TOOL } ttsr_source_t;
/* one completed assistant output as rules see it (TtsrOutput) */
typedef struct { ttsr_source_t source; char *tool_name; strvec_t paths; char *content, *subject; } ttsr_output_t;
typedef VEC(ttsr_output_t) ttsr_outputs_t;
void ttsr_outputs_free(ttsr_outputs_t *v);
/* TtsrToolInspector.outputs: appends the outputs of an assistant message; edit/write as the source they write, one entry per file */
void ttsr_message_outputs(struct app *a, const json_t *assistant_message, ttsr_outputs_t *out);
/* TtsrManager.addRule: false (with *err, owned, may be NULL) when the rule has no valid trigger or no reachable scope; a rule of the same name is replaced */
bool ttsr_add_rule(ttsr_t *t, const rule_t *r, char **err);
/* checkSnapshot || checkAstSnapshot of one rule set against a completed output */
bool ttsr_matches(ttsr_t *t, const ttsr_output_t *o);
/* judgedCandidates: a `question` rule's scope and prefilter let this output through */
bool ttsr_question_reaches(ttsr_t *t, const ttsr_output_t *o);
/* judgeRules for one question: 1 yes, 0 no, -1 no judge or it failed (*err owned) */
int ttsr_ask(struct app *a, const char *question, const ttsr_output_t *o, volatile sig_atomic_t *cancel, char **err);
/* ttsrManager of the running session (NULL: TTSR is off) */
ttsr_t *app_ttsr(struct app *a);

#endif
