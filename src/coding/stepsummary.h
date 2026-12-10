/* stepsummary.h - step captions (`display.stepSummaries`; port of omp step-summary/step-summarizer.ts): after each
 * agent step that called tools, one plain-English line saying what came of it leads the step's usage row.
 *
 * A small model (the `tiny` role) writes the line from a bounded digest of the step: its text and its tool calls with
 * their purposes and results, rendered like a transcript. Any failure, timeout or missing model yields no caption: the
 * row stays as it was. The model's reply is saved as a `step-summary` model_usage entry attached to the step, and a
 * rebuilt transcript reads its captions from those entries. */
#ifndef OMC_STEPSUMMARY_H
#define OMC_STEPSUMMARY_H

#include "coding/app.h"

/* `purpose` of the model_usage entry that saves a step's caption */
#define STEP_SUMMARY_PURPOSE "step-summary"
/* longest step caption (the caption prompt asks for 12 words): UTF-16 units when normalized, cells when drawn */
#define STEP_CAPTION_MAX_WIDTH 120

/* buildStepDigest: the step (its assistant message) and its tool results as a transcript, each call with its purpose
 * and the head of its result, without the user's request or the model's thinking, cut to one total cap (owned) */
char *step_summary_digest(const json_t *step, const json_t *tool_results);
/* normalizeStepSummary: the first line of a reply with paired markdown emphasis and code marks, list markers, a label,
 * quotes and the trailing period stripped and home paths shortened (owned); NULL when nothing is left */
char *step_summary_normalize(const char *reply);
/* stepSummariesFromUsage: the captions saved for the steps of `branch` (root..leaf entries), by the step's assistant
 * message timestamp (see step_summary_key), read from the `step-summary` model_usage entries among `entries` whose
 * parent is the step or an entry after it; failed and aborted attempts make none (owned object, {} when none) */
json_t *step_summaries_from_usage(const json_t *branch, const json_t *entries);
/* the step_summaries_from_usage key of an assistant message timestamp (owned) */
char *step_summary_key(double timestamp);

/* Caption a step that just ended (its assistant message and tool results): asks the `tiny` role's model for the caption
 * of the step's digest on a worker thread, under `a`'s credentials and cost gate, and journals each attempt on the
 * step's last tool result. `done` runs on that thread with the normalized caption (owned, NULL when none). */
void step_summary_request(app_t *a, const json_t *step, const json_t *tool_results, void (*done)(void *ud, char *caption),
                          void *ud);

#endif
