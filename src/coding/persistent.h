/* persistent.h - Persistent-mode controls (port of omp session/persistent-thinking.ts).
 *
 * While a session runs at the `persistent` effort on a model that offers it, every main-loop request carries
 * synthetic developer controls (prompts/.../system/persistent-thinking.md): the mode's instructions when it turns on,
 * the current time once a later turn follows the last control by a second, a renewable task deadline (the model's
 * persistentTurnBudget, else 24 h renewed every 12 h, never past the session's --max-time), and "disabled" when it
 * turns off. Controls are never saved to the transcript; each stays anchored after the message it followed (role and
 * timestamp), so later requests resend the same bytes for encrypted-reasoning replay and the prompt cache. A rewritten
 * history drops the controls it no longer anchors. Side requests replaying the conversation (ephemeral turns,
 * handoff, the auto-learn capture) replay the controls up to their first own message and switch the mode off for the
 * side task; native compaction replays the ones inside its cut. Thread-safe. */
#ifndef OMC_PERSISTENT_H
#define OMC_PERSISTENT_H

#include "ai/ai.h"
#include "core/json.h"

/* marks the first message a side request adds after the history it replays (omp kSideRequestStart); never on the
 * wire: encoders build their own blocks */
#define PERSIST_SIDE_START_KEY "_sideRequestStart"

typedef struct persist persist_t;

/* root: the main session (subagents get no task deadline) */
persist_t *persist_new(bool root);
void persist_free(persist_t *p);

/* PersistentThinking.transform over a main-loop request's messages (after the context hooks): owned new array, NULL
 * when nothing changes. run_started_ms: when the agent run began (0: unknown); deadline_ms: 0 for none */
json_t *persist_transform(persist_t *p, const json_t *messages, const ai_model_t *m, const ai_stream_opts_t *o,
                          int64_t run_started_ms, int64_t deadline_ms, int64_t now_ms);

/* replaySideTurn: the controls anchored before the side request's first own message (PERSIST_SIDE_START_KEY), then a
 * "disabled" control when the mode was on. `session_id` is the conversation the side request branches from. Owned
 * new array, NULL when nothing changes. */
json_t *persist_replay_side(persist_t *p, const json_t *messages, const ai_model_t *m, const char *session_id);

/* replayPrefix: native compaction resends messages[0..cut) with the controls inside it. Owned new array, NULL when
 * nothing changes. */
json_t *persist_replay_prefix(persist_t *p, const json_t *messages, size_t cut, const ai_model_t *m);

/* rekey: the conversation continues under a new provider session id */
void persist_rekey(persist_t *p, const char *from, const char *to);

#endif
