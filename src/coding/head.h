/* head.h - committed request heads (omp session-tools.ts SessionTools #commitHead / reconcileHead, agent-session.ts
 * headFoldAllowed / foldHead / forceHeadFold; omp b71f0e1662, 7c9b6e9560, f5dd0e59b6).
 *
 * Every request is an extension of the last, except at a sanctioned fold. Each model has a committed head: the base
 * system prompt and the pinned tool specs its requests send. A live change (tools, MCP servers, skills, memory,
 * settings, workspace roots) proposes a fold: it folds when allowed (the head was never sent, the model's prompt cache
 * is cold or never expires, or a forced event happened since the head was folded), with
 * `context.applyToolChangesImmediately` also for a tool change; otherwise it is held, and the tool-roster,
 * mcp-instructions, mount and skill notices tell the model meanwhile. Calls execute against the live tools at once.
 * Forced events (compaction, shake and other history rewrites, memory clear, plan mode, security settings, account
 * failover, /reload) let every head fold at its next use and fold the current one now. Heads are written to the branch
 * as `committed-head` custom entries when a request first sends them, so a resumed transcript keeps its bytes while its
 * cache may be warm. */
#ifndef OMC_HEAD_H
#define OMC_HEAD_H

#include <stdbool.h>

#include "core/json.h"

typedef struct app app_t;
struct ai_model;

#define COMMITTED_HEAD_CUSTOM_TYPE "committed-head"

void head_free(app_t *a);

/* proposeHeadRefresh / #applyActiveToolsByName: render live state and fold it when allowed, else hold it */
void head_propose(app_t *a);
/* forceHeadFold: a forced event; the current head re-renders now, even while the cache is warm */
void head_force(app_t *a);
/* foldHead (`/reload`): runs `reload` (the runtime's skill / command / agent / MCP reload), rereads context files and
 * rules from disk, then a forced fold when the live head differs; false when the head the model gets is unchanged.
 * Without `fold` (`/reload keep`) the new head is only proposed (held while the cache is warm) and false returned. */
bool head_reload(app_t *a, void (*reload)(app_t *a), bool fold);
/* sentFormEpochFor: moves at every sanctioned move of `m`'s request prefix (its own folds, forced events and transcript
 * restarts); transforms that pick a form for content already sent keep their choice until it moves */
int head_sent_form_epoch(app_t *a, const struct ai_model *m);
/* reconcileHead before each model call: folds held drift once allowed (cold cache, a forced event since), re-pins an
 * unsent head, follows a model change, and captures the head the request sends (noteHeadInFlight); from here the model
 * awaits the reply that writes that head to its cache */
void head_before_call(app_t *a);
/* the captured head went out (markHeadSent + #persistFoldedHead) */
void head_dispatched(app_t *a);
/* a primary reply settled (the cache was written under the head it sent) */
void head_reply_settled(app_t *a);
/* the run ended: a head captured but never sent is replaceable again (clearHeadInFlight) */
void head_run_ended(app_t *a);
/* restartHeads: the transcript changed underneath (resume, new session, switch, branch move, /clear); the branch's
 * persisted head for the current model stays committed until a fold is allowed */
void head_restart(app_t *a);
/* headChangeHeld: live state differs from the committed head and the change is held */
bool head_held(app_t *a);
/* takePendingToolRosterNotice: the hidden `tool-roster-notice` for a held roster change (owned message), or NULL */
json_t *head_take_roster_notice(app_t *a);
/* a tool-surface change happened since the last step boundary looked (#stepNoticesDue); clears the flag */
bool head_take_step_due(app_t *a);

#endif
