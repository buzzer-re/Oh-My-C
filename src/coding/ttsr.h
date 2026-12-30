/* ttsr.h - Time Traveling Stream Rules (omp export/ttsr.ts, session/ttsr-coordinator.ts, session/ttsr-outputs.ts): rules
 * that react to what the assistant writes. A `condition` (regex) watches the stream and can interrupt it, an
 * `astCondition` (structural pattern) reads the source an edit or write is about to land, a `question` is asked of the
 * judge about completed output.
 *
 * ttsr.c holds the rules, their matching and repeat policy; ttsr_session.c connects them to a running session. */
#ifndef OMC_TTSR_H
#define OMC_TTSR_H

#include "ai/ai.h"
#include "coding/discovery.h"

#include <signal.h>

typedef struct ttsr ttsr_t;

/* the rules of `disc` that have a trigger, following the ttsr.* settings as they change; a rule TTSR cannot use is
 * logged and marked ttsr_rejected. NULL: an empty set with the default settings, whatever the user's are. */
ttsr_t *ttsr_new(discovery_t *disc);
/* TtsrManager.replaceRules: after rediscovery; a rule keeps its repeat history under its name */
void ttsr_set_rules(ttsr_t *t, discovery_t *disc);
void ttsr_free(ttsr_t *t);
size_t ttsr_rule_count(const ttsr_t *t);
const rule_t *ttsr_rule(const ttsr_t *t, size_t i); /* registration order */

/* what a tool call is read with: the session's directory and edit.mode (NULL: "." and sloppy) */
typedef struct {
    const char *cwd, *edit_mode;
} ttsr_env_t;

/* Reset stream buffers (call at the start of each assistant attempt). */
void ttsr_reset(ttsr_t *t);
/* TtsrManager.resetSession (omp ec0f18532e): a new transcript (/new, RPC new_session) starts with no repeat history;
 * the rules stay registered. /clear and compaction keep it. */
void ttsr_reset_session(ttsr_t *t);
/* restoreInjected: a resumed transcript's rules (a string array) count as delivered at turn 0 */
void ttsr_restore(ttsr_t *t, const json_t *names);
/* TtsrCoordinator.onTurnEnd: one more completed turn for the repeat gap; undelivered tool reminders are dropped */
void ttsr_turn_end(ttsr_t *t);
/* an aborted or errored response never took effect: its matches go unmarked, so a retry can deliver them */
void ttsr_message_failed(ttsr_t *t);

/* Feed a streaming event. Returns true when the stream must be interrupted now. *triggered (owned, may stay NULL) gets
 * the rules to announce (ttsr_triggered). */
bool ttsr_on_event(ttsr_t *t, const ttsr_env_t *env, const ai_event_t *ev, json_t **triggered);
/* The response is complete and none of its calls has run: the astCondition rules read the source its edits write, and a
 * stream whose end event never came gets its final check. True: the calls must not run (ttsr_take_interrupt). */
bool ttsr_check_message(ttsr_t *t, const ttsr_env_t *env, const json_t *assistant, json_t **triggered);
/* a call issued outside the agent loop (eval, a bash tool command), before it runs: true with *reason (owned) to refuse
 * it; other matches wait for ttsr_take_tool_reminder. *injected gets the names a refusal delivered. */
bool ttsr_check_call(ttsr_t *t, const ttsr_env_t *env, const json_t *call, char **reason, json_t **triggered, json_t **injected);

/* what the pending matches say, with *details {rules, matched} (owned): after an interrupt (ttsr-interrupt.md; the
 * rules count as delivered), or as a notice about prose the rules did not interrupt (ttsr-prose-notice.md; they are
 * held until ttsr_mark). Owned text, NULL when nothing is pending. */
char *ttsr_take_interrupt(ttsr_t *t, const ttsr_env_t *env, json_t **details);
char *ttsr_take_deferred(ttsr_t *t, const ttsr_env_t *env, json_t **details);
/* "TTSR matched rule: a" over the pending rules (owned) */
char *ttsr_abort_reason(ttsr_t *t);
/* Non-interrupting tool matches: owned reminder text for a tool call id (ttsr-tool-reminder.md) with the *names it
 * delivers, or NULL. */
char *ttsr_take_tool_reminder(ttsr_t *t, const ttsr_env_t *env, const char *tool_call_id, json_t **names);
/* markInjectedByNames: the message naming these rules (a string array) reached the transcript in the current turn */
void ttsr_mark(ttsr_t *t, const json_t *names);
/* a queued notice was discarded with its queue: its rules can match again */
void ttsr_release(ttsr_t *t);

/* ---------- rules against completed outputs (the live session, /omfg, `omc ttsr`) ---------- */

struct app;
typedef enum { TTSR_TEXT, TTSR_THINKING, TTSR_TOOL } ttsr_source_t;
/* one completed assistant output as rules see it (TtsrOutput) */
typedef struct { ttsr_source_t source; char *tool_name; strvec_t paths; char *content, *subject; } ttsr_output_t;
typedef VEC(ttsr_output_t) ttsr_outputs_t;
void ttsr_outputs_free(ttsr_outputs_t *v);
/* TtsrToolInspector.outputs: appends the outputs of an assistant message; edit/write as the source they write, one entry per file */
void ttsr_message_outputs(struct app *a, const json_t *assistant_message, ttsr_outputs_t *out);
void ttsr_env_outputs(const ttsr_env_t *env, const json_t *assistant_message, ttsr_outputs_t *out); /* the same without a session */
/* TtsrManager.addRule: false (with *err, owned, may be NULL) when the rule has no valid trigger or no reachable scope; a rule of the same name is replaced. The rule is copied. */
bool ttsr_add_rule(ttsr_t *t, const rule_t *r, char **err);
/* checkSnapshot || checkAstSnapshot of one rule set against a completed output */
bool ttsr_matches(ttsr_t *t, const ttsr_output_t *o);
/* the same for one rule */
bool ttsr_rule_matches(ttsr_t *t, size_t i, const ttsr_output_t *o);
/* judgedCandidates: a `question` rule's scope and prefilter let this output through */
bool ttsr_question_reaches(ttsr_t *t, const ttsr_output_t *o);
/* judgeRules for one question: 1 yes, 0 no, -1 no judge or it failed (*err owned) */
int ttsr_ask(struct app *a, const char *question, const ttsr_output_t *o, volatile sig_atomic_t *cancel, char **err);
/* ttsrManager of the running session (NULL: TTSR is off) */
ttsr_t *app_ttsr(struct app *a);

bool ttsr_has_questions(ttsr_t *t); /* some question rule is registered */
/* the question rules to ask about `o` as {name: question} (owned), NULL when none */
json_t *ttsr_judged_candidates(ttsr_t *t, const ttsr_output_t *o);
/* TtsrManager.claim: the flagged rules nobody else delivered meanwhile, now marked: their warning about `subject`
 * (ttsr-warning.md, owned) with *names and *triggered (owned), or NULL */
char *ttsr_claim_warning(ttsr_t *t, const ttsr_env_t *env, const json_t *flagged, const char *subject, json_t **names,
                         json_t **triggered);

/* ---------- conditions and scopes on their own (`omc ttsr`) ---------- */

/* one `condition`: `(?i)`-style leading flags, look-around and backreferences allowed. NULL with *err (owned). */
typedef struct ttsr_cond ttsr_cond_t;
ttsr_cond_t *ttsr_cond_new(const char *pattern, char **err);
void ttsr_cond_free(ttsr_cond_t *c);
bool ttsr_cond_matches(const ttsr_cond_t *c, const char *text, size_t len);
/* the extension that names a path's language ("ts"), "" for none (borrowed) */
const char *ttsr_path_lang(const strvec_t *paths);
/* a rule's edit/write scope and `globs` admit a file named by any of `paths` (`omc ttsr scan`) */
bool ttsr_rule_covers_file(const rule_t *r, const strvec_t *paths);

/* ---------- a running session (ttsr_session.c) ---------- */

struct agent;
void ttsr_session_init(struct app *a); /* a->ttsr over the session's discovered rules */
/* agent hooks: the stream, the complete response before its calls run, the end of a response, before the run yields */
int ttsr_session_stream(struct app *a, struct agent *ag, const ai_event_t *ev);
bool ttsr_session_ready(struct app *a, struct agent *ag, json_t *assistant);
void ttsr_session_message_end(struct app *a, const json_t *assistant);
void ttsr_session_settle(struct app *a);
/* should_retry(-1) after an interrupt: the retry starts with the reminder. AGENT_RETRY_REPLAY drops the interrupted
 * output; with ttsr.contextMode `keep` it stays (AGENT_RETRY_CONTINUE) and *append (owned) follows it. */
int ttsr_session_interrupted(struct app *a, struct agent *ag, json_t **append);
/* a delivered `ttsr-injection` message: its rules are marked and recorded (ttsr_injection entry) */
void ttsr_session_delivered(struct app *a, const json_t *details);
/* a finished call's reminder joins the developer message after the batch */
void ttsr_session_after_tool(struct app *a, struct agent *ag, const char *tool_call_id);
/* a call from outside the loop: true with *reason (owned) refuses it; its reminder once it ran (owned or NULL) */
bool ttsr_session_bridged_call(struct app *a, const json_t *call, char **reason);
char *ttsr_session_bridged_reminder(struct app *a, const char *tool_call_id);
void ttsr_session_turn_end(struct app *a);
/* the rules a loaded transcript already delivered (its ttsr_injection entries) */
void ttsr_session_restore(struct app *a);
/* judge warnings that came while the session was idle (owned text or NULL) */
char *ttsr_session_take_idle(struct app *a);
/* the transcript was replaced: verdicts about the old one are dropped */
void ttsr_session_replaced(struct app *a);
void ttsr_session_free(struct app *a); /* cancels and joins the running judgments */

#endif
