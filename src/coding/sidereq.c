/* sidereq.c - see sidereq.h */
#include "coding/sidereq.h"

#include "agent/agent.h"
#include "ai/ai.h"
#include "coding/app.h"
#include "coding/costgate.h"
#include "config/model_resolver.h"
#include "config/settings.h"

#include <math.h>
#include <pthread.h>

typedef struct {
    pthread_mutex_t mu;
    bool done;
    volatile sig_atomic_t flag;
    volatile sig_atomic_t *caller;
    int64_t deadline; /* mono ms, 0 = none */
} watch_t;

/* the request's abort: the caller's cancel, or the timeout running out */
static void *watch_main(void *ud) {
    watch_t *w = ud;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        bool done = w->done;
        pthread_mutex_unlock(&w->mu);
        if (done) break;
        if (w->caller && *w->caller) w->flag = 1;
        if (w->deadline && mono_ms() >= w->deadline) w->flag = 1;
        sleep_ms(20);
    }
    return NULL;
}

/* providerHasInFlightLimit: requests to the provider wait for a slot (providers.maxInFlightRequests or its plan cap) */
static bool provider_capped(const char *provider) {
    return ai_in_flight_limit(provider, settings_get("providers.maxInFlightRequests")) > 0;
}

json_t *side_request_complete(const side_request_t *rq, char **err) {
    *err = NULL;
    mr_chain_t chain = {0};
    if (!settings_bool("models.offline", false)) mr_role_chain(rq->role, NULL, &chain);
    else if (rq->session_provider) { /* offline: the session provider's catalog only, and none without one */
        mr_pool_t role = {0}, pool = {0};
        mr_pool_role(&role, rq->role);
        for (size_t i = 0; i < role.n; i++)
            if (str_eq(role.v[i]->provider, rq->session_provider)) mr_pool_push(&pool, role.v[i]);
        mr_role_chain(rq->role, &pool, &chain);
        mr_pool_free(&role);
        mr_pool_free(&pool);
    }
    size_t n = chain.n;
    if (rq->local_boundary && n && str_eq(chain.v[0].model->api, "local-inference")) n = 1;

    json_t *user = msg_user_text(rq->prompt ? rq->prompt : "");
    json_set_int(user, "timestamp", now_ms());
    json_t *sys = json_arr(), *msgs = json_arr();
    json_push_str(sys, rq->system_prompt ? rq->system_prompt : "");
    json_push(msgs, user);
    ai_context_t ctx = {.system_prompt = sys, .messages = msgs};

    watch_t w = {.caller = rq->cancel, .deadline = rq->timeout_ms > 0 ? mono_ms() + rq->timeout_ms : 0};
    pthread_mutex_init(&w.mu, NULL);
    pthread_t th;
    bool watching = rq->timeout_ms > 0 && pthread_create(&th, NULL, watch_main, &w) == 0;
    volatile sig_atomic_t *cancel = watching ? &w.flag : rq->cancel;

    json_t *reply = NULL, *failure = NULL;
    for (size_t i = 0; i < n; i++) {
        const ai_model_t *m = chain.v[i].model;
        if (rq->avoid_capped_providers && provider_capped(m->provider)) continue;
        if (cancel && *cancel) break;
        char *key = app_api_key_for(m);
        if (!key) continue;
        char *refusal = costgate_refusal();
        if (refusal) {
            free(key);
            free(*err);
            *err = refusal;
            json_free(failure);
            failure = NULL;
            break;
        }
        ai_stream_opts_t o;
        ai_stream_opts_init(&o);
        o.api_key = key;
        o.session_id = rq->routing_session_id;
        /* side requests are formatting work */
        o.disable_reasoning = true;
        o.max_tokens = rq->max_tokens;
        if (!isnan(rq->temperature)) o.temperature = rq->temperature;
        o.cancel = cancel;
        if (rq->prepare_stream_options) {
            const json_t *lim = settings_get("providers.maxInFlightRequests");
            o.max_in_flight = json_is_obj(lim) ? lim : NULL;
            o.loop_guard_enabled = settings_bool("model.loopGuard.enabled", true) ? 1 : -1;
            o.loop_guard_check_text = settings_bool("model.loopGuard.checkAssistantContent", true) ? 1 : -1;
            o.loop_guard_tool_call_reminder = settings_bool("model.loopGuard.toolCallReminder", true) ? 1 : -1;
        }
        json_t *r = ai_complete(m, &ctx, &o);
        free(key);
        if (rq->on_usage && r) rq->on_usage(rq->ud, r);
        const char *stop = json_get_str(r, "stopReason");
        if (str_eq(stop, "aborted") || (cancel && *cancel)) {
            const char *em = json_get_str(r, "errorMessage");
            *err = em ? xstrdup(em) : xasprintf("%s request aborted", rq->oneshot_kind);
            json_free(r);
            json_free(failure);
            failure = NULL;
            break;
        }
        if (r && !str_eq(stop, "error")) {
            reply = r;
            json_free(failure);
            failure = NULL;
            break;
        }
        json_free(failure);
        failure = r;
    }
    if (failure) {
        const char *em = json_get_str(failure, "errorMessage");
        *err = em ? xstrdup(em) : xasprintf("%s request failed", rq->oneshot_kind);
        json_free(failure);
    }
    if (watching) {
        pthread_mutex_lock(&w.mu);
        w.done = true;
        pthread_mutex_unlock(&w.mu);
        pthread_join(th, NULL);
    }
    pthread_mutex_destroy(&w.mu);
    mr_chain_free(&chain);
    json_free(sys);
    json_free(msgs);
    return reply;
}
