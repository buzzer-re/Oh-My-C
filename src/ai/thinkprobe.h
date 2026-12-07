/* thinkprobe.h - thinking-capability probes for models whose reasoning support is unknown (omp
 * packages/ai/src/thinking-probe.ts) and the learned-capability cache (packages/catalog/src/thinking-capability.ts plus the
 * `thinking_capability` table of models.db, kept here as <agent dir>/thinking-capability.json).
 *
 * A chat model nothing classifies (a models.yml row without `reasoning`, a discovered local model) gets a provisional
 * ladder: `thinking: {mode, efforts: all six, unverified: true}`; a chat-completions model whose host dialect nothing
 * establishes (no endpoint type, catalog provider, known host or configured thinkingFormat / reasoningDisableMode) carries
 * `thinking.dialectUnverified`. Before its first request with a thinking level, parallel probes ("What is 17 times
 * 23? ...", 1024 output tokens, 45 s, one HTTP attempt each) try the ladder's efforts in the API's request formats (a
 * known ladder's own dialect first) plus one plain control; before an unverified dialect's first thinking-off request,
 * the off encodings (the resolved one, `reasoning_effort: "none"`, template kwargs, top-level `enable_thinking`,
 * `reasoning.enabled: false`) are probed at once (128 tokens). The verdicts ({enable?, disable?}) are cached per
 * provider, API, credential-free endpoint and wire model id for 30 days (1 day when nothing but the control worked, 30
 * minutes when some probes were inconclusive) and overlaid on the model. */
#ifndef OMC_AI_THINKPROBE_H
#define OMC_AI_THINKPROBE_H

#include "ai/ai.h"

/* the model carries a provisional (unverified) thinking ladder */
bool tp_unverified(const json_t *raw);
/* the model's chat-completions host dialect is unverified (thinking.dialectUnverified) */
bool tp_dialect_unverified(const json_t *raw);

/* withProbedThinking: an effort request learns the on controls of an unverified ladder or host dialect; an off request on
 * an unverified chat-completions dialect learns which encoding stops reasoning (forceReasoningOff applies only what
 * earlier requests learned) */
json_t *tp_stream(const ai_model_t *m, const ai_context_t *ctx, const ai_stream_opts_t *o, ai_event_cb cb, void *ud);

/* withThinkingCapability for a model row: the row with its fresh, complete cached halves applied (owned, resolved), or
 * NULL when neither the ladder nor the dialect is unverified or nothing fresh is cached */
json_t *tp_learned_row(const json_t *raw);

/* ---------- exposed for tests ---------- */

/* isCapability: {enable?, disable?}, at least one, each well-formed */
bool tp_capability_valid(const json_t *cap);
/* the cache key's endpoint: baseUrl without userinfo, query, fragment or trailing slashes (owned; NULL when unparsable) */
char *tp_endpoint(const char *base_url);
/* readThinkingCapability: the fresh halves for this row (owned) or NULL; a row saved before off-switch probing (the
 * enable shape alone) loads as `enable` */
json_t *tp_read(const json_t *raw);
/* writeThinkingCapability: merges the given halves into the stored row (partial evidence never replaces a fresh complete
 * half) and returns the capability now in effect (owned); storage failures are ignored */
json_t *tp_write(const json_t *raw, const json_t *cap);
/* applyThinkingCapability over a row (owned, resolved) or NULL when not applicable */
json_t *tp_apply_raw(const json_t *raw, const json_t *cap);

#endif
