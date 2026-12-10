/* sidereq.h - cheap-model side requests that run beside a session's own stream (port of omp session/side-request.ts
 * completeSideRequest): job captions (the `widget` role) and step captions (the `tiny` role). One request is tried
 * against each usable model of the role's chain, under the session's credentials, cost gate and offline policy. */
#ifndef OMC_SIDEREQ_H
#define OMC_SIDEREQ_H

#include "core/core.h"
#include "core/json.h"

#include <signal.h>

typedef struct {
    const char *role;          /* model role whose chain serves the request (`widget`, `tiny`) */
    const char *system_prompt;
    const char *prompt;        /* the user turn */
    int64_t max_tokens;
    double temperature;        /* NAN: unset */
    const char *routing_session_id; /* provider-side routing id of the request's stream, NULL: none */
    const char *oneshot_kind;  /* `job_caption`, `step_summary` (error texts) */
    /* a local primary is the only one tried, so its failure never advances into an online fallback */
    bool local_boundary;
    /* skip candidates on a provider providers.maxInFlightRequests caps */
    bool avoid_capped_providers;
    /* the session's side-request option preparation (prepareSimpleStreamOptions): providers.maxInFlightRequests and
     * the loop guard settings apply, since the request runs beside the session's stream */
    bool prepare_stream_options;
    const char *session_provider; /* offline mode (models.offline) keeps the chain on it, and tries none without one */
    volatile sig_atomic_t *cancel; /* the caller's abort, may be NULL */
    int64_t timeout_ms;            /* AbortSignal.timeout over every attempt, 0: none */
    /* each completed attempt's assistant message (a failed one included), for usage accounting */
    void (*on_usage)(void *ud, const json_t *message);
    void *ud;
} side_request_t;

/* The first reply that is not an error (owned), or NULL: *err NULL when no candidate is left to try or has a
 * credential, else (owned) the cost cap's refusal, the abort, or the last attempt's error once every candidate
 * replied with one. */
json_t *side_request_complete(const side_request_t *rq, char **err);

#endif
