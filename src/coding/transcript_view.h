/* transcript_view.h - budgeted transcript views (port of omp session/transcript-view.ts, the message source used by
 * history://<id>, with the history:// query parameters of internal-urls/history-protocol.ts).
 *
 * Records group into turns, each opened by a user message (records before the first form turn 0). Every kind (user,
 * assistant, thinking, call, result) renders at a detail (omit, brief, normal, full); back-to-back lookups (read,
 * glob, grep, find) group per tool with their paths merged into one tree of shared prefixes. Kinds left to `auto`
 * walk a ladder from whole text toward one-line summaries until the rendering fits the budget; when the tersest rung
 * still overflows, blocks drop from the middle outward, agent work before user prompts. */
#ifndef OMC_TRANSCRIPT_VIEW_H
#define OMC_TRANSCRIPT_VIEW_H

#include "core/core.h"
#include "core/json.h"

enum { TV_USER, TV_ASSISTANT, TV_THINKING, TV_CALL, TV_RESULT, TV_KINDS };
enum { TV_AUTO = -1, TV_OMIT = 0, TV_BRIEF, TV_NORMAL, TV_FULL };

typedef struct {
    double budget;        /* most characters of the rendering; INFINITY renders whole at the requested detail */
    int detail[TV_KINDS]; /* TV_AUTO lets the budget choose */
    bool has_turns;       /* one turn or an inclusive range; negatives count back from the last */
    int64_t turn_from, turn_to;
    const char *title;    /* leads the heading: `<title> · 3 turns · …` */
} tv_opts_t;

/* renderTranscriptMessages: a session's message array (omc's agent messages) rendered per `o` (owned) */
char *tv_render_messages(const json_t *messages, const tv_opts_t *o);

/* historyViewOptions: the options of a history://<id> URL's query (`detail`, `budget`, `turns`; NULL or "" when
 * none); `reader_drops_thinking` (the reading model's classifier refuses reasoning) omits thinking even when asked.
 * Returns false with *err (owned) on a malformed parameter. */
bool tv_history_options(const char *query, const char *title, bool reader_drops_thinking, tv_opts_t *o, char **err);

/* the same for a session://<id> URL (sessionViewOptions: session:// error texts) */
bool tv_session_options(const char *query, const char *title, tv_opts_t *o, char **err);

#endif
