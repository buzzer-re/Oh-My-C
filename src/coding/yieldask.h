/* yieldask.h - yield-to-ask (port of omp session/yield-to-ask.ts and TurnRecovery.handleYieldToAskStop): a finished
 * text-only turn that asks the user for a go-ahead or a choice in prose is recognised by the `judge` role, turned into a short
 * form by the @smol model, and shown as an `ask` form before the turn counts as complete (`features.yieldToAsk`). Only the
 * interactive TUI's main session does this. */
#ifndef OMC_YIELDASK_H
#define OMC_YIELDASK_H

#include "core/json.h"
#include "text/htmlform.h"

struct app;

#define YIELD_TO_ASK_MAX_PER_TURN 3

/* handleYieldToAskStop on the settled turn: the user's answer as the next user message (owned), or NULL when the turn stands
 * (nothing asked, no judge or @smol model answered, the form was dismissed, or the user went on meanwhile). Blocks while the
 * form is open. */
json_t *yieldask_run(struct app *a);

/* evaluateYieldToAskScores over the judge's answers */
bool yieldask_gate(const json_t *answers);
/* parseExtractedAskSpec + renderExtractedAskHtml: the form for the @smol model's JSON reply (owned), NULL when there is nothing
 * to ask or the reply is unusable (then *unusable is true and the next model is tried) */
char *yieldask_form_html(const char *reply, bool *unusable);
/* formatYieldAskAnswer: the submitted answers and option notes as readable text (owned), NULL when nothing was answered */
char *yieldask_answer_text(const hf_form_t *form, const json_t *data, const json_t *notes);

#endif
