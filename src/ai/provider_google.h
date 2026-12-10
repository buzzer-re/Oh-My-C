/*
 * provider_google.h - Gemini generateContent providers ("google-generative-ai", "google-vertex") internals and the
 * google-shared mapping.
 *
 * provider_google_stream (ai.h) serves both generateContent apis: it dispatches on model->api.
 */
#ifndef OMC_PROVIDER_GOOGLE_H
#define OMC_PROVIDER_GOOGLE_H

#include "ai/ai.h"

/* Wire request body (contents, systemInstruction, tools, toolConfig, generationConfig, ...). Owned. */
json_t *google_build_request(const ai_model_t *m, const ai_context_t *ctx, const ai_stream_opts_t *o);

/* Gemini-API streaming URL: `{base}/models/{id}:streamGenerateContent?alt=sse`. Owned. */
char *google_request_url(const ai_model_t *m);

/* normalizeSchemaForGoogle (owned). */
json_t *google_normalize_schema(const json_t *schema);

/* ---------- google-shared ---------- */
/* convertMessages over already-transformed messages (ai_transform_messages). Owned `contents` array. */
json_t *google_convert_messages(const ai_model_t *m, const json_t *transformed);
/* convertTools: [{functionDeclarations:[...]}] or NULL when there are no tools. Owned. */
json_t *google_convert_tools(const ai_model_t *m, const json_t *tools);
/* nextToolCallId: `<name>_<ms>_<n>` (owned). */
char *google_next_tool_call_id(const char *name);
/* mapGoogleUsage onto the builder's usage. */
void google_apply_usage(ai_builder_t *b, const json_t *usage_metadata);

/* ---------- segmented generations (followGoogleContinuations) ---------- */
/* Gemini 4 Hydrogen ends each 65,536-token output segment with finishReason CONTINUATION + a continuationToken;
 * resending the request with the token streams the next segment. */
typedef struct {
    char *token;    /* owned: the token of the segment that just ended, until taken */
    json_t *earlier; /* owned: summed usageMetadata of the finished segments (NULL until a segment continued) */
    json_t *seg;     /* owned: the current segment's latest usageMetadata */
} google_cont_t;
#define GOOGLE_CONTINUATION_MAX_ATTEMPTS 4 /* attempts per resume request */
/* a chunk's candidate and usageMetadata, before the parser reads them: drops a token-carrying CONTINUATION finish
 * (the next segment follows) and replaces the usage with the sum across segments from the second one on */
void google_cont_observe(google_cont_t *c, json_t *candidate, json_t *usage_holder);
/* the segment ended: its token (owned) when it continues, else NULL; folds its usage into the earlier sum */
char *google_cont_take(google_cont_t *c);
void google_cont_free(google_cont_t *c);

/* ---------- SSE state machine ---------- */
typedef struct {
    ai_builder_t b;
    const ai_model_t *model;
    bool saw_finish;
    const char *stop_reason; /* static */
    char *error;             /* owned */
    google_cont_t cont;
} google_sse_t;

void google_sse_init(google_sse_t *s, const ai_model_t *m, ai_event_cb cb, void *ud);
/* ai_sse_cb-compatible. Returns 2 on an in-band error frame. */
int google_sse_event(void *ud, const char *event, const char *data, size_t len);
/* True when the stream finished with STOP but carries no text/tool call (upstream retries these). */
bool google_sse_empty_stop(const google_sse_t *s, int rc);
json_t *google_sse_finish(google_sse_t *s, int rc, const char *err); /* owned final message */
void google_sse_free(google_sse_t *s);

const char *google_map_finish_reason(const char *reason);

/* ---------- google-interactions (provider_google_interactions.c) ---------- */
/* the wire request: {model, store:false, stream:true, system_instruction?, tools?, generation_config, input}. Owned. */
json_t *google_interactions_build_request(const ai_model_t *m, const ai_context_t *ctx, const ai_stream_opts_t *o);
/* convertInteractionSteps: the full ordered step history (user_input/thought/model_output/function_call/
 * function_result). Owned. */
json_t *google_interactions_steps(const ai_model_t *m, const ai_context_t *ctx);
/* requestGoogleAiUltraReconsent: the next Google AI Ultra sign-in forces Google's consent screen (email, may be NULL,
 * becomes its login hint); written to <agentDir>/google-ai-ultra-reconsent.json */
void google_ultra_request_reconsent(const char *email);
/* interactionRefusal: the error text for a refused per-user quota request (the plan's own copy for a spent allowance,
 * a zero quota, plan eligibility, a declined scope, unsupported regions); a grant missing the plan scope also requests
 * re-consent. Shared by the chat transport and Gemini web search. Owned. */
char *google_interactions_refusal(const char *model_id, int status, const char *body, const http_headers_t *h);
/* isRetryableInteractionResponse: every retryable status except a 429 for a spent allowance or a zero quota */
bool google_interactions_retryable(int status, const http_headers_t *h, const char *body);
#define GOOGLE_INTERACTIONS_BASE_URL "https://generativelanguage.googleapis.com/v1beta"
#define GOOGLE_INTERACTIONS_PATH "/interactions:createPerUserQuota"

#endif
