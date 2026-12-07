/* loop_guard.h - the stream loop guard (port of omp pi-ai utils/thinking-loop.ts). It wraps every ai_stream request:
 * a thinking/prose stream that repeats an exact cycle (every guarded model) or near-identical / low-information
 * paragraphs (semantic level: the catalog's `thinking-loop-guard` axis, Gemini / DeepSeek / Grok) is cut where the
 * repetition began and the turn continues in one follow-up request with the same options: the context gets the
 * progress before the loop as the model's own reply plus the thinking-loop-continuation notice. Gemini reasoning that
 * narrates 64 planning headers without a tool call is cut the same way on the first attempt (all its reasoning kept,
 * thinking-planning-continuation notice; loopGuard.toolCallReminder: false turns it off), and a repetition stop the
 * provider reports itself (errorId with the ThinkingLoop flag) continues with nothing carried over. The follow-up's
 * events stream on behind the cut (block indexes shifted past the kept reasoning); its message leads with that
 * reasoning and bills and times both requests. A follow-up that loops too ends as the empty, retryable "Thinking loop
 * detected" error. Options: ai_stream_opts_t.loop_guard_*; PI_NO_THINKING_LOOP_GUARD=1 disables. */
#ifndef OMC_LOOP_GUARD_H
#define OMC_LOOP_GUARD_H

#include "ai/ai.h"

/* loopGuardLevel: 0 off, 1 exact cycles only, 2 semantic */
int ai_loop_guard_level(const ai_model_t *m, const ai_stream_opts_t *o);

/* withThinkingLoopGuard: run `dispatch` (one unguarded request) under the guard at the model's level */
typedef json_t *(*ai_loop_dispatch_fn)(const ai_model_t *m, const ai_context_t *ctx, const ai_stream_opts_t *o,
                                       ai_event_cb cb, void *ud);
json_t *ai_loop_guard_stream(const ai_model_t *m, const ai_context_t *ctx, const ai_stream_opts_t *o, ai_event_cb cb,
                             void *ud, ai_loop_dispatch_fn dispatch);

/* exposed for tests: one detector over a delta sequence ("semantic" heuristics or exact only); owned reason/NULL.
 * tl_detector_loop_start: after a hit, the offset in the fed text where the loop's earliest evidence starts. */
typedef struct tl_detector tl_detector_t;
tl_detector_t *tl_detector_new(bool semantic);
void tl_detector_free(tl_detector_t *d);
char *tl_detector_push(tl_detector_t *d, const char *delta, size_t len);
char *tl_detector_flush(tl_detector_t *d);
size_t tl_detector_loop_start(const tl_detector_t *d);

#endif
