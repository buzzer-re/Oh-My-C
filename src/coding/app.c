#include "app.h"
#include "ai/markup_defuse.h"
#include "ai/anthropic_keepalive.h"
#include "coding/texttools.h"
#include "coding/costgate.h"
#include "coding/turn_recovery.h"
#include "coding/dcr.h"
#include "coding/persistent.h"
#include "coding/autothink.h"
#include "coding/modelctl.h"
#include "coding/cachewarm.h"
#include "coding/power.h"
#include "coding/goal.h"
#include "coding/guards.h"
#include "coding/yieldask.h"
#include "coding/prewalk.h"
#include "coding/keywords.h"
#include "coding/title.h"
#include "tools/outsink.h"
#include "coding/branchsum.h"
#include "coding/compaction.h"
#include "coding/advisor.h"
#include "coding/evalhost.h"
#include "coding/autolearn.h"
#include "coding/memory.h"
#include "coding/xdnotice.h"
#include "coding/media.h"
#include "tools/approval.h"
#include "tools/interceptor.h"
#include "tools/artifacts.h"
#include "tools/jobs.h"
#include "tools/notify.h"
#include "coding/jobcaption.h"
#include "tools/patch.h"
#include "tools/toolcmd.h"
#include "coding/leftovers.h"
#include "coding/postmortem.h"
#include "coding/restore.h"
#include "coding/reqtrace.h"
#include "agents.h"

#include "config/auth.h"
#include "config/settings.h"
#include "config/compaction_point.h"
#include "config/model_resolver.h"
#include "core/fs.h"
#include "core/proc.h"
#include "coding/ttsr.h"
#include "coding/extracmds.h"
#include "dap/dap.h"
#include "lsp/lsp.h"
#include "tools/gh.h"
#include "tools/gl.h"
#include "mcp/mcp.h"
#include "prompt/template.h"
#include "ai/compat_detect.h"
#include "ai/anthropic_threads.h"
#include "ai/responses_ws.h"
#include "ai/kiro.h"
#include "ai/provider_anthropic.h"
#include "ai/ai_images.h"
#include "coding/head.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <unistd.h>

/* ---------- model resolution (config/model_resolver.c) ---------- */

static bool apply_chillax(app_t *a, const char *text);

static void level_out(const char *lv, ai_effort_t *effort_out, bool *has_effort) {
    ai_effort_t e;
    if (lv && effort_parse(lv, &e) == 0) {
        if (effort_out) *effort_out = e;
        if (has_effort) *has_effort = true;
    }
}

/* a user/config selector: role aliases, `provider/id`, bare/fuzzy ids, `:level` suffixes. Resolved
 * over the available chat models first (omp resolveModelRoleValue), then over the whole catalog so
 * an explicit selection of an uncredentialed model still names it (omp resolveCliModel). */
const ai_model_t *app_resolve_model_pattern(const char *pattern, ai_effort_t *effort_out, bool *has_effort) {
    if (has_effort) *has_effort = false;
    if (!pattern || !*pattern) return NULL;
    mr_result_t r;
    const ai_model_t *m = NULL;
    if (mr_resolve_value(pattern, NULL, &r)) m = r.model;
    else {
        mr_result_clear(&r);
        mr_pool_t all = {0};
        mr_pool_all(&all, "all");
        if (mr_resolve_value(pattern, &all, &r)) m = r.model;
        mr_pool_free(&all);
    }
    if (m) level_out(r.level, effort_out, has_effort);
    mr_result_clear(&r);
    return m;
}

/* a role's model (resolveModelRoleValue("@role") over the role's candidate pool) */
const ai_model_t *app_role_model(const char *role, ai_effort_t *effort_out, bool *has_effort) {
    if (has_effort) *has_effort = false;
    const char *lv = NULL;
    const ai_model_t *m = mr_resolve_role(role, &lv);
    if (m) level_out(lv, effort_out, has_effort);
    return m;
}

char *app_api_key_for(const ai_model_t *m) { return m ? auth_get_api_key(m->provider) : NULL; }

const ai_model_t *app_default_model(void) { return mr_default_model(NULL); }

char *app_model_label(app_t *a) {
    return a->model ? xasprintf("%s/%s", a->model->provider, a->model->id) : xstrdup("(no model)");
}

const ai_model_t *app_retry_fallback_primary(const app_t *a) {
    if (!a || !a->fallback.active || !a->fallback.original) return NULL;
    mr_selector_t sel;
    if (!mr_parse_selector(a->fallback.original, &sel)) return NULL;
    const ai_model_t *m = catalog_find(sel.provider, sel.id);
    mr_selector_free(&sel);
    return m;
}

const char *app_session_file(app_t *a) { return a->session ? a->session->file : NULL; }

/* tool_env active_model: web_search's `web/hosted` searches through the session model */
static const ai_model_t *app_tool_active_model(tool_env_t *env, char **session_id) {
    app_t *a = env->session;
    if (!a) return NULL;
    if (session_id) *session_id = a->agent && a->agent->session_id ? xstrdup(a->agent->session_id) : NULL;
    return a->model;
}

/* BashTool #sessionEnv: the session's id and file */
static char *app_tool_session_ident(tool_env_t *env, char **file) {
    app_t *a = env->session;
    if (file) *file = a && app_session_file(a) ? xstrdup(app_session_file(a)) : NULL;
    return a && a->session ? xstrdup(session_id(a->session)) : NULL;
}

/* ---------- persistence listener ---------- */

static void notice(app_t *a, const char *level, const char *fmt, ...) PRINTF_LIKE(3, 4);
static void notice(app_t *a, const char *level, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *s = xvasprintf(fmt, ap);
    va_end(ap);
    LOGI("[%s] %s", level, s);
    if (a->notice) a->notice(a->notice_ud, level, s);
    free(s);
}

static __thread const char *tl_notice_source;

const char *app_notice_source(void) { return tl_notice_source; }

void app_notice_src(app_t *a, const char *level, const char *source, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *s = xvasprintf(fmt, ap);
    va_end(ap);
    LOGI("[%s] %s", level, s);
    const char *prev = tl_notice_source;
    tl_notice_source = source;
    if (a->notice) a->notice(a->notice_ud, level, s);
    tl_notice_source = prev;
    free(s);
}

void app_notice(app_t *a, const char *level, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *s = xvasprintf(fmt, ap);
    va_end(ap);
    LOGI("[%s] %s", level, s);
    if (a->notice) a->notice(a->notice_ud, level, s);
    free(s);
}

/* ---------- structured session events (AgentSessionEvent) ---------- */

bool app_emit(app_t *a, json_t *ev) {
    if (a && a->event_observer) a->event_observer(a->event_observer_ud, ev);
    bool taken = a && a->session_event;
    if (taken) a->session_event(a->session_event_ud, ev);
    json_free(ev);
    return taken;
}

void app_commit_todos(app_t *a, const json_t *phases) {
    pthread_mutex_lock(&a->env->mu);
    json_free(a->env->todo.phases);
    a->env->todo.phases = json_clone(phases);
    pthread_mutex_unlock(&a->env->mu);
    if (a->session) {
        json_t *data = json_obj();
        json_set(data, "phases", json_clone(phases));
        session_append_custom(a->session, "user_todo_edit", data);
    }
    json_t *ev = json_obj();
    json_set_str(ev, "type", "todo_updated");
    json_set(ev, "phases", json_clone(phases));
    app_emit(a, ev);
}

const char *app_cache_retention_setting(const app_t *a) {
    return a && a->cache_retention_setting ? a->cache_retention_setting : settings_str("providers.cacheRetention", "auto");
}

const char *app_wire_thinking(app_t *a) {
    if (!a->model || !a->model->reasoning) return NULL;
    return effort_name(model_clamp_effort(a->model, a->thinking));
}

/* model_changed / thinking_level_changed after a model or thinking mutation (only for real changes) */
static void build_context_for_model(app_t *a, const ai_model_t *m, session_context_t *sc);

/* #setModel: a model that cannot replay the latest provider-native compaction reads the history behind it instead;
 * rebuild the context whenever the two models stand on different boundaries. A switch made while the failed turn is
 * being retried leaves out only that failed turn (persisted at its message_end, never in the live history). */
static void reread_context_for_switch(app_t *a, const ai_model_t *prev) {
    if (!a->session || !a->model || prev == a->model) return;
    const char *was = session_readable_compaction(a->session, prev ? prev->provider : NULL, prev ? prev->api : NULL);
    const char *now = session_readable_compaction(a->session, a->model->provider, a->model->api);
    if (str_eq(was, now)) return;
    session_context_t sc;
    build_context_for_model(a, a->model, &sc);
    size_t n = json_len(sc.messages);
    const json_t *last = n ? json_at(sc.messages, n - 1) : NULL;
    if (agent_is_running(a->agent) && str_eq(json_get_str(last, "role"), "assistant") &&
        (str_eq(json_get_str(last, "stopReason"), "error") || str_eq(json_get_str(last, "stopReason"), "aborted")))
        json_free(json_arr_remove(sc.messages, n - 1));
    agent_replace_messages(a->agent, sc.messages);
    sc.messages = NULL;
    session_context_free(&sc);
}

void app_model_state_changed(app_t *a, const ai_model_t *prev_model, const char *prev_thinking) {
    reread_context_for_switch(a, prev_model);
    /* the TUI's model_changed (showActiveModelNotice); RPC and ACP read the structured event below */
    if (prev_model != a->model && a->notice) a->notice(a->notice_ud, "model_changed", "");
    if (!a->session_event) return;
    if (prev_model != a->model) {
        json_t *e = json_obj();
        json_set_str(e, "type", "model_changed");
        app_emit(a, e);
    }
    const char *now = app_wire_thinking(a);
    if (!str_eq(now, prev_thinking) || (!now) != (!prev_thinking)) {
        json_t *e = json_obj();
        json_set_str(e, "type", "thinking_level_changed");
        if (now) json_set_str(e, "thinkingLevel", now);
        if (a->auto_thinking) json_set_str(e, "configured", "auto");
        app_emit(a, e);
    }
}

json_t *app_queued_messages(app_t *a) {
    json_t *o = json_obj(), *st = json_arr(), *fu = json_arr(), *m;
    pthread_mutex_lock(&a->agent->mu);
    json_arr_foreach(a->agent->steering, i, m) if (agent_msg_user_authored(m)) {
        char *t = ai_message_text(m);
        json_push_str(st, t);
        free(t);
    }
    json_arr_foreach(a->agent->follow_up, i, m) if (agent_msg_user_authored(m)) {
        char *t = ai_message_text(m);
        json_push_str(fu, t);
        free(t);
    }
    pthread_mutex_unlock(&a->agent->mu);
    json_set(o, "steering", st);
    json_set(o, "followUp", fu);
    json_set_int(o, "liveSteered", 0);
    return o;
}

void app_queue_changed(app_t *a) {
    if (!a->session_event) return;
    json_t *snap = app_queued_messages(a);
    pthread_mutex_lock(&a->mu);
    bool same = a->queue_snapshot && json_equal(a->queue_snapshot, snap);
    if (!same) {
        json_free(a->queue_snapshot);
        a->queue_snapshot = json_clone(snap);
    }
    pthread_mutex_unlock(&a->mu);
    if (same) {
        json_free(snap);
        return;
    }
    json_t *e = json_obj();
    json_set_str(e, "type", "queue_update");
    json_set(e, "steering", json_clone(json_get(snap, "steering")));
    json_set(e, "followUp", json_clone(json_get(snap, "followUp")));
    json_set_int(e, "liveSteered", 0);
    json_free(snap);
    app_emit(a, e);
}

static void hook_queue_changed(void *ud, agent_t *ag) {
    UNUSED(ag);
    app_queue_changed(ud);
}

static void maybe_title(app_t *a);

/* a background job settled: running sessions pick it up at the next turn boundary, idle ones are woken */
static void app_job_settled(void *ud) {
    app_t *a = ud;
    agents_touch();
    if (!agent_is_running(a->agent) && a->wake) a->wake(a->wake_ud);
}

/* omp async-result custom message details: {jobs: [{jobId, type, status, agentId?, label, durationMs}]} (owned) */
static json_t *job_batch_details(const json_t *done) {
    json_t *d = json_obj(), *jobs = json_arr(), *j;
    json_arr_foreach(done, i, j) {
        json_t *e = json_obj();
        if (json_get_str(j, "jobId")) json_set_str(e, "jobId", json_get_str(j, "jobId"));
        if (json_get_str(j, "type")) json_set_str(e, "type", json_get_str(j, "type"));
        if (json_get_str(j, "status")) json_set_str(e, "status", json_get_str(j, "status"));
        if (json_get_str(j, "agentId")) json_set_str(e, "agentId", json_get_str(j, "agentId"));
        if (json_get_str(j, "label")) json_set_str(e, "label", json_get_str(j, "label"));
        if (json_get_str(j, "intent")) json_set_str(e, "intent", json_get_str(j, "intent"));
        if (json_get(j, "exitCode")) json_set_int(e, "exitCode", json_get_int(j, "exitCode", 0));
        if (json_get(j, "durationMs")) json_set_int(e, "durationMs", json_get_int(j, "durationMs", 0));
        json_push(jobs, e);
    }
    json_set(d, "jobs", jobs);
    return d;
}

/* buildAsyncNotifyBatchMessage: the queued `notify` batches as one `async-notify` custom message (shown, agent-attributed) */
static char *notify_text(app_t *a, json_t **details) {
    json_t *entries = jobs_take_notices(a->env->jobs);
    char *txt = notify_build_message(entries, details);
    json_free(entries);
    return txt;
}

static json_t *notify_message(app_t *a) {
    json_t *details = NULL;
    char *txt = notify_text(a, &details);
    if (!txt) return NULL;
    json_t *m = msg_user_text(txt);
    json_set_bool(m, "synthetic", true);
    json_set_str(m, "customType", "async-notify");
    json_set_str(m, "attribution", "agent");
    json_set(m, "details", details);
    free(txt);
    return m;
}

static json_t *job_results_message(app_t *a) {
    json_t *done = jobs_take_finished(a->env->jobs);
    if (!json_len(done)) {
        json_free(done);
        return NULL;
    }
    char *txt = jobs_render_results(done);
    json_t *m = msg_user_text(txt);
    json_set_bool(m, "synthetic", true);
    json_set_str(m, "customType", "async-result");
    json_set(m, "details", job_batch_details(done));
    json_free(done);
    free(txt);
    return m;
}

/* sessionManager.onPersistenceError: the first failed session write of an episode, as a "session-persistence" notice
 * carrying the error text; each mode words it (interactive warning, print stderr line, rpc notice frame) */
static void report_persist_error(app_t *a) {
    char *e = session_take_persist_error(a->session);
    if (!e) return;
    for (char *p = e; *p; p++)
        if (*p == '\r' || *p == '\n' || *p == '\t') *p = ' ';
    notice(a, "session-persistence", "%s", e);
    free(e);
}

static void resolve_auto_thinking(app_t *a, ai_effort_t e);
static char *current_selector(app_t *a);

/* provider-refusal.ts providerRefusalData: what the refused turn looked like (no fallback-credit token or handle) */
static json_t *provider_refusal_data(const json_t *m) {
    const json_t *sd = json_get_obj(m, "stopDetails");
    json_t *d = json_obj();
    static const char *const head[] = {"api", "provider", "model"};
    for (size_t i = 0; i < ARRAY_LEN(head); i++)
        if (json_get(m, head[i])) json_set(d, head[i], json_clone(json_get(m, head[i])));
    const char *st = json_get_str(sd, "type");
    json_set_str(d, "stopType", st ? st : json_get_str(m, "stopReason"));
    if (json_get_str(sd, "category")) json_set_str(d, "category", json_get_str(sd, "category"));
    if (json_get_str(sd, "explanation")) json_set_str(d, "explanation", json_get_str(sd, "explanation"));
    static const char *const tail[] = {"errorMessage", "responseId", "demotedReasoningBlocks", "usage", "timestamp",
                                       "duration", "ttft", "content"};
    for (size_t i = 0; i < ARRAY_LEN(tail); i++)
        if (json_get(m, tail[i]) && !json_is_null(json_get(m, tail[i]))) json_set(d, tail[i], json_clone(json_get(m, tail[i])));
    return d;
}

/* messages.ts logTurnError: a turn ending in an error leaves one warn-level line, labeled provider or agent-loop, with
 * the fields that make recurring provider failures diagnosable from the log alone (omp #6177), including the provider
 * request id Anthropic support asks for (omp 832ef9d8e5); internal errors were logged with their cause already */
static void log_turn_error(const json_t *msg) {
    if (!str_eq(json_get_str(msg, "stopReason"), "error") || json_get_bool(msg, "errorInternal", false)) return;
    sb_t b = SB_INIT;
    const char *provider = json_get_str(msg, "provider"), *model = json_get_str(msg, "model");
    sb_appendf(&b, "%s: provider=%s model=%s",
               json_get_bool(msg, "errorFromAgentLoop", false) ? "agent loop stopped the turn with an error" : "agent turn ended with provider error",
               provider ? provider : "", model ? model : "");
    if (json_get(msg, "errorStatus")) sb_appendf(&b, " errorStatus=%lld", (long long)json_get_int(msg, "errorStatus", 0));
    if (json_get(msg, "errorId")) sb_appendf(&b, " errorId=%lld", (long long)json_get_int(msg, "errorId", 0));
    if (json_get_str(msg, "requestId")) sb_appendf(&b, " requestId=%s", json_get_str(msg, "requestId"));
    sb_appendf(&b, " errorMessage=%s", json_get_str(msg, "errorMessage") ? json_get_str(msg, "errorMessage") : "");
    LOGW("%s", sb_cstr(&b));
    sb_free(&b);
}

static void record_image_evictions(app_t *a, const json_t *reply);

static void on_agent_event(void *ud, const agent_event_t *ev) {
    app_t *a = ud;
    if (ev->type == AGENT_EV_AGENT_START) {
        strvec_free(&a->retry_notes);
        if (!a->run_started_ms) a->run_started_ms = now_ms();
    }
    if (ev->type == AGENT_EV_AGENT_END) a->run_started_ms = 0;
    /* #recordToolExecutionStart: the start marker precedes the tool's result on the branch */
    if (ev->type == AGENT_EV_TOOL_START) app_record_tool_start(a, ev->tool_call_id, ev->tool_name, ev->args, ev->intent);
    /* settleAutoThinkingLevel: a run no classification resolved (IRC wakes, resumed, agent-originated and synthetic
     * turns) publishes the level it thinks at as the auto resolution; the next user turn still reclassifies */
    if (ev->type == AGENT_EV_AGENT_START && a->auto_thinking && a->auto_resolved < 0 && a->model && a->model->reasoning &&
        a->thinking != EFFORT_OFF)
        resolve_auto_thinking(a, a->thinking);
    if ((ev->type == AGENT_EV_AGENT_START || ev->type == AGENT_EV_TURN_START) && a->rewind_graveyard) {
        json_free(a->rewind_graveyard);
        a->rewind_graveyard = NULL;
    }
    /* power.sleepPrevention: held while a run is in flight (subagents run inside the parent's run) */
    if (ev->type == AGENT_EV_AGENT_START && !a->opts.subagent) {
        power_acquire();
        a->power_held = true;
    }
    if (ev->type == AGENT_EV_AGENT_END && a->requests) reqmon_release(a->requests);
    if (ev->type == AGENT_EV_AGENT_END) head_run_ended(a);
    if (ev->type == AGENT_EV_AGENT_END && !a->opts.subagent && a->power_held) {
        power_release();
        a->power_held = false;
    }
    /* #relaxOnDelivery: apply `chillax` when a queued message is delivered, so a steer relaxes the running turn from its next
     * request (the run's first prompt already applied it in apply_auto_thinking, and doing so again changes nothing) */
    if (ev->type == AGENT_EV_MESSAGE_END && str_eq(json_get_str(ev->message, "role"), "user") && !json_get_bool(ev->message, "synthetic", false) &&
        !a->opts.subagent) {
        const json_t *ct = json_get(ev->message, "content");
        const char *tx = json_is_str(ct) ? json_sv(ct) : NULL;
        const json_t *b;
        if (!tx) json_arr_foreach(ct, bi, b) {
            if (str_eq(json_get_str(b, "type"), "text")) {
                tx = json_get_str(b, "text");
                break;
            }
        }
        apply_chillax(a, tx);
    }
    if (ev->type == AGENT_EV_MESSAGE_END && str_eq(json_get_str(ev->message, "role"), "assistant")) {
        log_turn_error(ev->message);
        cachewarm_on_response(a->warmer, ev->message);
        /* completedAt: local completion time stamped by the session at message_end (persisted with the message) */
        if (ev->message) json_set_int((json_t *)ev->message, "completedAt", now_ms());
        if (ev->message && a->requests) reqmon_finish(a->requests, (json_t *)ev->message);
        app_settle_service_tier(a, ev->message);
        const char *stop = json_get_str(ev->message, "stopReason");
        if (!str_eq(stop, "error") && !str_eq(stop, "aborted")) {
            if (a->retry_saga > 0) { /* closeRetrySaga success */
                json_t *e = json_obj();
                json_set_str(e, "type", "auto_retry_end");
                json_set_bool(e, "success", true);
                json_set_int(e, "attempt", a->retry_saga);
                a->retry_saga = 0;
                app_emit(a, e);
            }
            if (a->retry_notes.n) {
                char *notes = strvec_join(&a->retry_notes, "\n");
                notice(a, "retry-recovered", "%s", notes);
                free(notes);
                strvec_free(&a->retry_notes);
            }
            if (a->fallback.active && !a->fallback.served && a->model) {
                a->fallback.served = true;
                char *k = current_selector(a); /* formatRetryFallbackSelector(model, thinkingLevel) */
                notice(a, "retry_fallback_succeeded", "%s\x1f%s", k, a->fallback.role ? a->fallback.role : "");
                free(k);
            }
        }
    }
    if (ev->type == AGENT_EV_TOOL_END) app_plan_note_tool_end(a, ev->tool_name, ev->result, ev->is_error);
    guards_on_event(a, ev); /* tool-call loop redirect at the turn end, ahead of async results */
    if (ev->type == AGENT_EV_TURN_END) prewalk_on_turn_end(a, ev);
    /* `notify` matches inject ahead of results at the same boundary (registered first in omp's yield queue) */
    if (ev->type == AGENT_EV_TURN_END && a->env && jobs_has_notices(a->env->jobs)) {
        json_t *m = notify_message(a);
        if (m) agent_steer(a->agent, m);
    }
    if (ev->type == AGENT_EV_TURN_END && a->env && jobs_undelivered(a->env->jobs)) {
        json_t *m = job_results_message(a);
        if (m) agent_steer(a->agent, m);
    }
    guards_mid_run_nudge(a, ev);
    app_goal_on_event(a, ev);
    title_on_event(a, ev);
    if (a->advisor) advisor_on_event(a->advisor, ev);
    autolearn_on_event(a->autolearn, ev);
    if (ev->type == AGENT_EV_TURN_END) ttsr_turn_end(a->ttsr);
    if (ev->type == AGENT_EV_TURN_START || ev->type == AGENT_EV_MESSAGE_START) {
        if (ev->type == AGENT_EV_TURN_START || str_eq(json_get_str(ev->message, "role"), "assistant")) ttsr_reset(a->ttsr);
    }
    if (ev->type == AGENT_EV_TURN_END && a->pending_rewind && a->checkpoint_index > 0) {
        /* cut the context back to the checkpoint and retain only the report */
        pthread_mutex_lock(&a->agent->mu);
        json_t *msgs = a->agent->messages;
        /* the cut includes this turn's assistant message, which ev->message (and the listeners after this one,
         * e.g. RPC) still read: park the removed messages instead of freeing them during the event */
        if (!a->rewind_graveyard) a->rewind_graveyard = json_arr();
        while ((int64_t)json_len(msgs) > a->checkpoint_index) json_push(a->rewind_graveyard, json_arr_remove(msgs, json_len(msgs) - 1));
        pthread_mutex_unlock(&a->agent->mu);
        cmp_clear_failure(a);
        json_t *ctx = json_obj();
        json_set_str(ctx, "report", a->pending_rewind);
        char *txt = prompt_render("coding-agent/prompts/system/rewind-report.md", ctx);
        json_free(ctx);
        json_t *m = msg_user_text(txt);
        json_set_bool(m, "synthetic", true);
        json_t *evictions = a->session ? session_image_evictions(a->session) : NULL; /* holdEvictions: the cut takes their record */
        if (a->session && a->checkpoint_entry) session_branch(a->session, a->checkpoint_entry);
        if (a->session) session_append_message(a->session, m);
        if (evictions) session_record_image_evictions(a->session, evictions);
        json_free(evictions);
        agent_append_message(a->agent, m);
        free(txt);
        free(a->pending_rewind);
        a->pending_rewind = NULL;
        a->checkpoint_index = 0;
        free(a->checkpoint_entry);
        a->checkpoint_entry = NULL;
        notice(a, "info", "Rewound to checkpoint; exploration replaced by report");
        return;
    }
    if (ev->type == AGENT_EV_MESSAGE_END && ev->message) {
        const char *role = json_get_str(ev->message, "role");
        if (a->checkpoint_pending && str_eq(role, "toolResult") && str_eq(json_get_str(ev->message, "toolName"), "checkpoint") &&
            !json_get_bool(ev->message, "isError", false)) {
            a->checkpoint_pending = false;
            a->checkpoint_index = (int64_t)json_len(a->agent->messages); /* result already appended */
            if (a->session) {
                const char *eid = session_append_message(a->session, ev->message);
                free(a->checkpoint_entry);
                a->checkpoint_entry = eid ? xstrdup(eid) : NULL;
                return; /* persisted here */
            }
        }
        /* TTSR discard mode: the interrupted partial response is dropped, never persisted */
        if (a->ttsr_interrupting && str_eq(role, "assistant") && str_eq(json_get_str(ev->message, "stopReason"), "aborted"))
            return;
        if (str_eq(role, "assistant") && (str_eq(json_get_str(ev->message, "stopReason"), "error") ||
                                          str_eq(json_get_str(ev->message, "stopReason"), "aborted")))
            ttsr_drop_tool_buckets(a->ttsr);
        if (str_eq(role, "assistant") && !str_eq(json_get_str(ev->message, "stopReason"), "error")) {
            char *def = ttsr_take_deferred(a->ttsr);
            if (def) {
                json_t *m = msg_user_text(def);
                json_set_bool(m, "synthetic", true);
                agent_follow_up(a->agent, m);
                free(def);
            }
        }
        const char *ctype = json_get_str(ev->message, "customType");
        const char *sdt = json_get_str(json_get_obj(ev->message, "stopDetails"), "type");
        bool refused = str_eq(role, "assistant") && str_eq(json_get_str(ev->message, "stopReason"), "error") &&
                       (str_eq(sdt, "refusal") || str_eq(sdt, "sensitive"));
        if (refused) {
            /* provider-refusal.ts: a classifier-refused turn never becomes a session message (replaying it feeds the
             * classifier its own verdict); a provider_refusal custom entry keeps it inspectable, out of context */
            if (a->session) session_append_custom(a->session, "provider_refusal", provider_refusal_data(ev->message));
        } else if (prewalk_is_plan_nudge(ev->message) || str_eq(ctype, "plan-mode-context")) {
            /* one-run instructions never return from persisted history: the prewalk nudge, and the plan mode rules
             * (rebuilt per prompt only while plan mode is on) */
        } else if (role && a->session && ctype && (str_eq(role, "user") || str_eq(role, "developer"))) {
            /* hidden steering (goal context, continuations, budget limits, guard notices) persists as custom_message
             * like omp */
            char *txt = ai_message_text(ev->message);
            const json_t *det = json_get(ev->message, "details");
            const char *attr = json_get_str(ev->message, "attribution");
            if (det || attr) { /* async-result job rows, guard details, attribution */
                json_t *e = json_obj();
                json_set_str(e, "type", "custom_message");
                json_set_str(e, "customType", ctype);
                const json_t *mc = json_get(ev->message, "content"), *blk;
                bool has_image = false;
                json_arr_foreach(mc, bi, blk) has_image |= str_eq(json_get_str(blk, "type"), "image");
                /* a user-invoked skill with attachments keeps its content blocks */
                if (has_image && str_eq(ctype, "skill-prompt")) json_set(e, "content", json_clone(mc));
                else json_set_str(e, "content", txt);
                json_set_bool(e, "display", json_get_bool(ev->message, "display", false));
                if (det) json_set(e, "details", json_clone(det));
                if (attr) json_set_str(e, "attribution", attr);
                if (json_is_num(json_get(ev->message, "timestamp"))) json_set(e, "timestamp", json_clone(json_get(ev->message, "timestamp")));
                const json_t *pp = json_get(ev->message, "promptPrelude"); /* a prompt's own prelude (rewind takes it) */
                if (json_is_bool(pp)) json_set_bool(e, "promptPrelude", pp->u.b);
                session_append_entry(a->session, e);
            } else session_append_custom_message(a->session, ctype, txt, false);
            free(txt);
        } else if (role && a->session) {
            if (str_eq(role, "assistant")) record_image_evictions(a, ev->message);
            session_append_message(a->session, ev->message);
        }
        report_persist_error(a);
        if (str_eq(role, "assistant")) {
            head_reply_settled(a);
            json_t *u = json_get(ev->message, "usage");
            costgate_add(a, json_get_num(json_get(u, "cost"), "total", 0));
            __atomic_add_fetch(&a->output_tokens, json_get_int(u, "output", 0), __ATOMIC_SEQ_CST);
            int64_t ctx = json_get_int(u, "input", 0) + json_get_int(u, "cacheRead", 0) + json_get_int(u, "cacheWrite", 0) +
                          json_get_int(u, "output", 0);
            if (ctx > 0) a->last_context_tokens = ctx;
        }
    }
}

/* ---------- hooks ---------- */

/* #onAgentPauseChange: turn-scoped sleep prevention is released only once the agent has parked at a safe pause
 * boundary, and taken again before work resumes */
static void hook_pause_change(void *ud, agent_t *ag, bool paused) {
    UNUSED(ag);
    app_t *a = ud;
    if (a->opts.subagent) return;
    if (paused && a->power_held) {
        power_release();
        a->power_held = false;
    } else if (!paused && !a->power_held && agent_is_running(a->agent)) {
        power_acquire();
        a->power_held = true;
    }
}

/* settings-stream-fn.ts timeoutSecondsToMs: < 0 -> provider/env defaults (-1), 0 disables */
static int64_t timeout_seconds_ms(double v) {
    if (!isfinite(v) || v < 0) return -1;
    if (v == 0) return 0;
    return MAX((int64_t)1, (int64_t)(v * 1000));
}

/* session.agent[key] for a sampling parameter ("temperature", "topP", "topK"): the session's /sampling override,
 * else the setting (negative: provider default); NAN for the provider default */
double app_sampling_value(app_t *a, const char *key) {
    json_t *ov = a->session ? session_sampling_overrides(a->session) : NULL;
    bool set = json_is_num(json_get(ov, key));
    double r = set ? json_get_num(ov, key, 0) : settings_num(key, -1);
    json_free(ov);
    return set || r >= 0 ? r : NAN;
}

/* setSamplingOverride: set (finite `value`) or clear (NAN) one sampling override for this session only */
void app_set_sampling_override(app_t *a, const char *key, double value) {
    if (!a->session) return;
    json_t *ov = session_sampling_overrides(a->session);
    if (!ov) ov = json_obj();
    bool cur = json_is_num(json_get(ov, key));
    if (isnan(value) ? !cur : (cur && json_get_num(ov, key, 0) == value)) {
        json_free(ov);
        return;
    }
    if (isnan(value)) json_del(ov, key);
    else json_set_num(ov, key, value);
    session_append_sampling_change(a->session, ov);
    session_ensure_on_disk(a->session);
}

/* per-request options shared by the main loop and side requests (prepareSimpleStreamOptions) */
static void fill_request_opts(app_t *a, ai_stream_opts_t *o) {
    /* omp resolveCacheRetention: explicit setting, else PI_CACHE_RETENTION (long|short|none), else "short" */
    const char *cr = app_cache_retention_setting(a);
    if (!cr || !*cr || str_eq(cr, "auto")) {
        const char *env = env_get("PI_CACHE_RETENTION");
        cr = env && (str_eq(env, "long") || str_eq(env, "short") || str_eq(env, "none")) ? env : "short";
    }
    o->cache_retention = cr;
    /* cfgThinkingBudgets: every level has a budget, configured or default (lives until this thread's next request) */
    static _Thread_local json_t *budgets;
    static const struct {
        const char *key, *path;
        int64_t def;
    } TB[] = {{"minimal", "thinkingBudgets.minimal", 1024}, {"low", "thinkingBudgets.low", 2048},   {"medium", "thinkingBudgets.medium", 8192},
              {"high", "thinkingBudgets.high", 16384},      {"xhigh", "thinkingBudgets.xhigh", 32768}, {"max", "thinkingBudgets.max", 32768}};
    json_free(budgets);
    budgets = json_obj();
    for (size_t i = 0; i < ARRAY_LEN(TB); i++) json_set_int(budgets, TB[i].key, settings_int(TB[i].path, TB[i].def));
    o->thinking_budgets = budgets;
    /* #applySamplingOverrides: the session's /sampling override, else cfgSampling (negative = provider default) */
    double temp = app_sampling_value(a, "temperature"), top_p = app_sampling_value(a, "topP"),
           top_k = app_sampling_value(a, "topK");
    if (!isnan(temp)) o->temperature = temp;
    if (!isnan(top_p)) o->top_p = top_p;
    if (!isnan(top_k) && top_k >= 1) o->top_k = (int64_t)top_k;
    o->text_verbosity = settings_str("textVerbosity", "high");
    o->hide_thinking_summary = settings_bool("omitThinking", false);
    o->thinking_progress_updates = settings_bool("thinkingProgressUpdates", false);
    o->thinking_titles = settings_bool("thinkingTitles", false);
    o->anthropic_cache_keepalive = settings_bool("providers.anthropic.cacheKeepalive", true);
    o->dump_refusals = settings_bool("providers.anthropic.dumpRefusals", false);
    o->loop_guard_enabled = settings_bool("model.loopGuard.enabled", true) ? 1 : -1;
    o->loop_guard_check_text = settings_bool("model.loopGuard.checkAssistantContent", true) ? 1 : -1;
    o->loop_guard_tool_call_reminder = settings_bool("model.loopGuard.toolCallReminder", true) ? 1 : -1;
    app_tier_request_opts(a, o);
    o->slow_hooks = &a->slow_hooks;
    o->first_event_timeout_ms = timeout_seconds_ms(settings_num("providers.streamFirstEventTimeoutSeconds", -1));
    o->idle_timeout_ms = timeout_seconds_ms(settings_num("providers.streamIdleTimeoutSeconds", -1));
    /* settings-stream-fn.ts maxRetryDelayMs: retry.maxDelayMs caps a provider's server-directed transport wait */
    int64_t max_delay = settings_int("retry.maxDelayMs", 5 * 60 * 1000);
    o->max_retry_delay_ms = max_delay > 0 ? max_delay : -1;
    const json_t *lim = settings_get("providers.maxInFlightRequests"); /* read once when the request starts */
    o->max_in_flight = json_is_obj(lim) ? lim : NULL;
    /* resolveWebsocketPreference: the setting opts in for standard Responses models, the model's own false still vetoes */
    if (!o->prefer_websockets) o->prefer_websockets = settings_bool("providers.openaiResponsesWebsockets", false) ? 1 : -1;
}

void app_fill_request_opts(app_t *a, ai_stream_opts_t *o) { fill_request_opts(a, o); }

/* resolveCatalogPolicy(model).classifierCotExtraction: the model's classifier refuses reasoning replayed as text */
static bool classifier_cot_extraction(const ai_model_t *m) {
    const json_t *cot = m ? compat_catalog_policy(m->provider, m->api, m->id, "classifierCotExtraction") : NULL;
    return json_is_bool(cot) && cot->u.b;
}

/* demotedReasoningRefusals: `provider/id` of the models the branch records a reasoning_extraction refusal from, of a
 * request that replayed other models' reasoning as text */
static void demoted_reasoning_refusals(session_t *s, strvec_t *out) {
    json_t *path = session_current_path(s), *e;
    json_arr_foreach(path, i, e) {
        if (!str_eq(json_get_str(e, "type"), "custom") || !str_eq(json_get_str(e, "customType"), "provider_refusal")) continue;
        const json_t *d = json_get_obj(e, "data");
        if (!str_eq(json_get_str(d, "category"), "reasoning_extraction") || json_get_num(d, "demotedReasoningBlocks", 0) <= 0)
            continue;
        char *k = xasprintf("%s/%s", json_get_str(d, "provider") ? json_get_str(d, "provider") : "undefined",
                            json_get_str(d, "model") ? json_get_str(d, "model") : "undefined");
        if (!strvec_contains(out, k)) strvec_push_own(out, k);
        else free(k);
    }
    json_free(path);
}

/* #omitsDemotedReasoningFor: the session turned it off, and `m`'s classifier refuses reasoning replayed as text, per
 * the catalog or because it refused it (a Claude behind a gateway id the taxonomy does not know, omp b23952aaf3) */
static bool omits_demoted_for(app_t *a, const ai_model_t *m, const char *sid) {
    if (!a->demoted_omitted_for || !str_eq(a->demoted_omitted_for, sid)) return false;
    if (classifier_cot_extraction(m)) return true;
    char *k = xasprintf("%s/%s", m->provider, m->id);
    bool hit = strvec_contains(&a->demoted_refused_models, k);
    free(k);
    return hit;
}

bool app_omits_demoted_reasoning(app_t *a, const ai_model_t *m) {
    if (!m || !a->session) return false;
    const char *sid = session_id(a->session);
    /* a resumed session restores the choice its branch recorded, once, instead of paying for the refusal again */
    if (!str_eq(a->demoted_restored_for, sid)) {
        free(a->demoted_restored_for);
        a->demoted_restored_for = xstrdup(sid);
        strvec_t models = {0};
        demoted_reasoning_refusals(a->session, &models);
        if (models.n) {
            free(a->demoted_omitted_for);
            a->demoted_omitted_for = xstrdup(sid);
            strvec_free(&a->demoted_refused_models);
            a->demoted_refused_models = models;
        } else strvec_free(&models);
    }
    return omits_demoted_for(a, m, sid);
}

void app_omit_demoted_opts(app_t *a, const ai_model_t *m, ai_stream_opts_t *o) {
    if (app_omits_demoted_reasoning(a, m)) o->omit_demoted_reasoning = true;
}

/* session/session-metadata.ts buildSessionMetadata: the per-request `metadata`, so the backend buckets requests under
 * one session; the Claude account stays off every other provider. Interned: providers borrow it for the whole request,
 * and the set is bounded by the sessions and accounts of the process. */
const json_t *app_session_metadata(app_t *a, const char *provider) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static VEC(json_t *) interned;
    const char *sid = a->agent ? a->agent->session_id : NULL;
    if (str_empty(sid)) return NULL;
    json_t *cred = str_eq(provider, "anthropic") ? auth_get_credential_raw("anthropic") : NULL;
    const char *account = str_eq(json_get_str(cred, "type"), "oauth") ? json_get_str(cred, "accountId") : NULL;
    char *uid = anthropic_session_user_id(sid, account);
    json_free(cred);
    json_t *found = NULL;
    pthread_mutex_lock(&mu);
    for (size_t i = 0; i < interned.n && !found; i++)
        if (str_eq(json_get_str(interned.v[i], "user_id"), uid)) found = interned.v[i];
    if (!found) {
        found = json_obj();
        json_set_str(found, "user_id", uid);
        vec_push(&interned, found);
    }
    pthread_mutex_unlock(&mu);
    free(uid);
    return found;
}

void app_usage_owner(app_t *a, app_usage_owner_t *o) {
    memset(o, 0, sizeof *o);
    if (!a || !a->session) return;
    session_lock(a->session);
    o->session = xstrdup(session_id(a->session));
    o->parent = a->session->leaf_id ? xstrdup(a->session->leaf_id) : NULL;
    o->set = true;
    session_unlock(a->session);
}

void app_usage_owner_free(app_usage_owner_t *o) {
    free(o->session);
    free(o->parent);
    memset(o, 0, sizeof *o);
}

#define LOGIN_POLL_MS 5000 /* how often a usage-limit wait checks for a login */
#define COMPLETION_TEXT_MAX_CHARS 4000

/* completionRecord: what a text side channel was sent (`prompt`, when it did not read the conversation) and replied */
static json_t *completion_record(const char *prompt, const json_t *msg) {
    sb_t reply = SB_INIT;
    const json_t *blk;
    json_arr_foreach(json_get_arr(msg, "content"), i, blk) {
        if (str_eq(json_get_str(blk, "type"), "text")) sb_append(&reply, json_get_str(blk, "text") ? json_get_str(blk, "text") : "");
    }
    if (!reply.len) {
        json_arr_foreach(json_get_arr(msg, "content"), i, blk) {
            if (!str_eq(json_get_str(blk, "type"), "toolCall")) continue;
            char *j = json_dump_js(json_get(blk, "arguments"));
            sb_appendf(&reply, "%s%s", reply.len ? "\n" : "", j);
            free(j);
        }
    }
    json_t *r = json_obj();
    if (prompt && utf8_strlen(prompt) <= COMPLETION_TEXT_MAX_CHARS) json_set_str(r, "prompt", prompt);
    if (utf8_strlen(sb_cstr(&reply)) <= COMPLETION_TEXT_MAX_CHARS) json_set_str(r, "reply", sb_cstr(&reply));
    sb_free(&reply);
    return r;
}

static void note_side_usage(app_t *a, const char *purpose, const char *role, const json_t *msg, const app_usage_owner_t *owner,
                            json_t *completion);

void app_note_side_usage_ex(app_t *a, const char *purpose, const json_t *msg, const app_usage_owner_t *owner,
                            bool completion, const char *prompt) {
    app_journal_completion(a, purpose, NULL, msg, owner, completion, prompt);
}

void app_journal_completion(app_t *a, const char *purpose, const char *role, const json_t *msg, const app_usage_owner_t *owner,
                            bool completion, const char *prompt) {
    if (!a || !msg || !json_get(msg, "usage")) return;
    note_side_usage(a, purpose, role, msg, owner, completion ? completion_record(prompt, msg) : NULL);
}

void app_note_offered_usage(app_t *a, const char *purpose, const json_t *msg, const app_usage_owner_t *owner,
                            const char *offered_reply) {
    if (!a || !msg || !json_get(msg, "usage")) return;
    json_t *c = completion_record(NULL, msg);
    if (str_eq(json_get_str(msg, "stopReason"), "stop")) {
        json_set_bool(c, "offered", offered_reply != NULL);
        if (offered_reply && utf8_strlen(offered_reply) <= COMPLETION_TEXT_MAX_CHARS) json_set_str(c, "reply", offered_reply);
    }
    note_side_usage(a, purpose, NULL, msg, owner, c);
}

static void note_side_usage(app_t *a, const char *purpose, const char *role, const json_t *msg, const app_usage_owner_t *owner,
                            json_t *completion) {
    json_t *e = json_obj();
    json_set_str(e, "type", "model_usage");
    json_set_str(e, "purpose", purpose);
    if (role) json_set_str(e, "role", role);
    json_set_str(e, "api", json_get_str(msg, "api") ? json_get_str(msg, "api") : "");
    json_set_str(e, "provider", json_get_str(msg, "provider") ? json_get_str(msg, "provider") : "");
    json_set_str(e, "model", json_get_str(msg, "model") ? json_get_str(msg, "model") : "");
    json_set(e, "usage", json_clone(json_get(msg, "usage")));
    json_set_str(e, "stopReason", json_get_str(msg, "stopReason") ? json_get_str(msg, "stopReason") : "");
    if (json_get_str(msg, "errorMessage")) json_set_str(e, "errorMessage", json_get_str(msg, "errorMessage"));
    if (json_is_num(json_get(msg, "duration"))) json_set(e, "duration", json_clone(json_get(msg, "duration")));
    if (json_is_num(json_get(msg, "ttft"))) json_set(e, "ttft", json_clone(json_get(msg, "ttft")));
    if (owner && owner->reads_conversation && json_is_num(json_get(msg, "timestamp")))
        json_set(e, "conversationReadAt", json_clone(json_get(msg, "timestamp")));
    if (completion) json_set(e, "completion", completion);
    double cost = json_get_num(json_get(json_get(msg, "usage"), "cost"), "total", 0);
    /* appendModelUsage on the branch the request ran from (the leaf when it started), right as it settles */
    if (a->session) {
        app_usage_owner_t now = {0};
        if (!owner) app_usage_owner(a, &now);
        const app_usage_owner_t *o = owner ? owner : &now;
        session_append_usage(a->session, e, o->session, o->set, o->parent);
        app_usage_owner_free(&now);
    } else json_free(e);
    /* the cost gate is charged on the session writer's thread (app_flush_warm_usage) */
    json_t *c = json_obj();
    json_set_bool(c, "costOnly", true);
    json_set_num(c, "cost", cost);
    pthread_mutex_lock(&a->mu);
    if (!a->side_usage) a->side_usage = json_arr();
    json_push(a->side_usage, c);
    pthread_mutex_unlock(&a->mu);
}

void app_note_side_usage(app_t *a, const char *purpose, const json_t *msg) {
    app_note_side_usage_ex(a, purpose, msg, NULL, false, NULL);
}

/* #recordCacheWarmUsage: paid warm requests as off-transcript model_usage entries (session totals include them);
 * title requests (#reportTitleUsage) ride the same queue */
void app_flush_warm_usage(app_t *a) {
    json_t *u = cachewarm_take_usage(a->warmer), *e;
    pthread_mutex_lock(&a->mu);
    json_t *side = a->side_usage;
    a->side_usage = NULL;
    pthread_mutex_unlock(&a->mu);
    json_arr_foreach(side, i, e) costgate_add(a, json_get_num(e, "cost", 0)); /* journaled when they settled */
    json_free(side);
    if (!a->opts.subagent) { /* job captions (off-transcript like warm requests) go on the root session */
        json_t *cap = job_captions_take_usage();
        if (cap) {
            if (!u) u = json_arr();
            json_arr_foreach(cap, i, e) json_push(u, json_clone(e));
            json_free(cap);
        }
    }
    json_arr_foreach(u, i, e) {
        costgate_add(a, json_get_num(json_get(json_get(e, "usage"), "cost"), "total", 0));
        if (!a->session) continue;
        json_t *entry = json_obj();
        json_set_str(entry, "type", "model_usage");
        const char *k;
        json_t *v;
        json_obj_foreach(e, j, k, v) json_set(entry, k, json_clone(v));
        session_append_entry(a->session, entry);
    }
    json_free(u);
}

static void hook_on_request(void *ud, agent_t *ag, const ai_model_t *m, const ai_context_t *ctx, const ai_stream_opts_t *o) {
    UNUSED(ag);
    app_t *a = ud;
    cachewarm_start(a->warmer, m, ctx, o); /* every main-loop request owns the warmer */
    head_dispatched(a);                    /* past the gates: the captured head goes out */
}

/* reconcileHead + noteHeadInFlight: held changes fold once allowed, and the request captures the committed head */
static void hook_before_request(void *ud, agent_t *ag) {
    UNUSED(ag);
    head_before_call(ud);
}

static void warm_settings_changed(void *ud) { cachewarm_mode_changed(((app_t *)ud)->warmer); }

/* the provider session state a request to the current model keeps (omp providerSessionState keys: per-endpoint
 * strict-tools / reasoning fallbacks, Responses chains, the Codex and Anthropic anchors, Duo Workflow); /fresh prunes them and reports how many there were */
static void app_note_provider_state(app_t *a) {
    const ai_model_t *m = a->model;
    if (!m || !m->api) return;
    char *key = NULL;
    if (str_eq(m->api, "openai-completions"))
        key = xasprintf("openai-completions:%s:%s:%s", m->provider, m->base_url ? m->base_url : "", m->id);
    else if (str_eq(m->api, "openai-responses") || str_eq(m->api, "azure-openai-responses"))
        key = xasprintf("openai-responses:%s", m->provider);
    else if (str_eq(m->api, "openai-codex-responses")) key = xstrdup("openai-codex");
    else if (str_eq(m->api, "anthropic-messages")) key = xasprintf("anthropic:%s:%s", m->base_url ? m->base_url : "", m->id);
    else if (str_eq(m->api, "gitlab-duo-workflow")) key = xasprintf("gitlab-duo-workflow:%s", m->provider);
    if (!key) return;
    pthread_mutex_lock(&a->mu);
    if (!strvec_contains(&a->provider_states, key)) strvec_push(&a->provider_states, key);
    pthread_mutex_unlock(&a->mu);
    free(key);
}

/* externalThinking with the `think` tool present on a model that can suppress native reasoning */
static bool external_thinking_active(app_t *a) {
    if (!settings_bool("externalThinking", false) || !think_supported(a->model)) return false;
    agent_tool_t *t = agent_find_tool(a->agent, "think");
    return t && !t->hidden;
}

/* session-tools reconcileThinkTool: the private scratchpad follows externalThinking and the active model */
static void think_reconcile(app_t *a) {
    if (!a->agent || a->opts.no_tools) return;
    bool want = settings_bool("externalThinking", false) && think_supported(a->model);
    agent_tool_t *t = agent_find_tool(a->agent, "think");
    if (want == (t != NULL)) return;
    if (want) agent_add_tool(a->agent, tool_think_new());
    else agent_remove_tool(a->agent, "think");
    tools_finalize(a->agent, a->opts.tools);
}

/* the prompt-cache key a fork inherited (agent-session #inheritedProviderPromptCacheKey): sent until a request goes out with
 * another model or thinking selection than the prefix it was inherited with. `commit`: a main request takes it. Owned. */
char *app_fork_cache_key(app_t *a, bool commit) {
    const ai_model_t *m = a->model;
    bool drop = false;
    pthread_mutex_lock(&a->mu);
    if (commit && a->session && m) {
        char *shape = xasprintf("%s/%s\n%s\n%s\n%d", m->provider, m->id, m->api, m->base_url ? m->base_url : "", (int)a->thinking);
        if (!str_eq(a->fork_key_session, session_id(a->session))) {
            free(a->fork_key);
            free(a->fork_key_session);
            a->fork_key = session_prompt_cache_key(a->session);
            a->fork_key_session = xstrdup(session_id(a->session));
        } else if (a->fork_key && !str_eq(a->fork_key_shape, shape)) {
            free(a->fork_key);
            a->fork_key = NULL;
            drop = true;
        }
        free(a->fork_key_shape);
        a->fork_key_shape = shape;
    }
    char *r = a->fork_key ? xstrdup(a->fork_key) : NULL;
    pthread_mutex_unlock(&a->mu);
    if (drop) session_drop_prompt_cache_key(a->session);
    return r;
}

/* the Codex backend routes prompt caches by session header, so a fork's requests also name the route it inherited */
void app_apply_fork_cache_key(const ai_model_t *m, const char *key, ai_stream_opts_t *o) {
    if (!key) return;
    o->prompt_cache_key = key;
    if (str_eq(m->api, "openai-codex-responses")) o->cache_affinity_session_id = key;
}

static void hook_prepare(void *ud, agent_t *ag, ai_stream_opts_t *o) {
    app_t *a = ud;
    app_flush_warm_usage(a);
    free(ag->api_key);
    ag->api_key = app_api_key_for(a->model);
    o->api_key = ag->api_key;
    if (ag == a->agent) {
        static __thread char *fork_key; /* outlives the request on the agent's thread */
        free(fork_key);
        fork_key = app_fork_cache_key(a, true);
        app_apply_fork_cache_key(ag->model, fork_key, o);
    }
    if (external_thinking_active(a)) { /* sdk.ts: forceReasoningOff while the scratchpad replaces reasoning */
        o->force_reasoning_off = true;
        o->disable_reasoning = true;
        if (a->think_force) { /* the "external-thinking" tool choice: once, on the turn's first request */
            static __thread json_t *forced;
            json_free(forced);
            forced = extracmd_named_choice(a->model, "think");
            if (forced) o->tool_choice = forced;
        }
    }
    a->think_force = false;
    if (a->plan_force_tool_choice) { /* plan-mode-decision: the reminder continuation must call a tool */
        static json_t *required;
        if (!required) required = json_str("required");
        o->tool_choice = required;
        a->plan_force_tool_choice = false;
    }
    extracmd_prepare_request(a, o); /* /force */
    if (ag == a->agent && a->first_effort_model) { /* firstRequestEffort: this one request, if it still targets the model */
        if (ag->model == a->first_effort_model && !o->disable_reasoning) o->reasoning = a->first_effort;
        a->first_effort_model = NULL;
    }
    fill_request_opts(a, o);
    app_omit_demoted_opts(a, ag->model, o); /* sdk.ts streamFn: omitDemotedReasoning */
    if (!o->metadata && ag->model) o->metadata = (json_t *)app_session_metadata(a, ag->model->provider);
    app_note_provider_state(a);
    /* the session traces each main-loop request (RequestMonitor.begin) for the connection line and /debug request */
    if (ag == a->agent && a->requests) o->observer = reqtrace_observer(reqmon_begin(a->requests, ag->model));
}

/* the images `m`'s requests left out before stay left out, so fewer images never bring one back and rewrite the cached prompt.
 * `take`: this is the conversation's own request, whose evictions are saved with its reply; any other works on a copy */
static void prepare_images(app_t *a, json_t *messages, const ai_model_t *m, const json_t *system, const json_t *tools, bool take) {
    if (!m) return;
    char *id = xasprintf("%s/%s", m->provider, m->id);
    json_t *all = a->session ? session_image_evictions(a->session) : json_obj(), *evicted = json_take(all, id);
    if (!evicted) evicted = json_obj();
    ai_prepare_context_images(messages, m, system, tools, evicted);
    if (take) {
        pthread_mutex_lock(&a->images_mu);
        json_free(a->image_evictions);
        a->image_evictions = NULL;
        if (json_len(evicted)) {
            a->image_evictions = json_obj();
            json_set(a->image_evictions, id, evicted);
            evicted = NULL;
        }
        pthread_mutex_unlock(&a->images_mu);
    }
    json_free(evicted);
    json_free(all);
    free(id);
}

/* takePending, just before the reply is saved: a move onto it keeps what its request left out. A reply without content records
 * nothing: its request may never have gone out, and a retry evicts the same images again */
static void record_image_evictions(app_t *a, const json_t *reply) {
    pthread_mutex_lock(&a->images_mu);
    json_t *pending = a->image_evictions;
    a->image_evictions = NULL;
    pthread_mutex_unlock(&a->images_mu);
    if (pending && json_len(json_get_arr(reply, "content"))) session_record_image_evictions(a->session, pending);
    json_free(pending);
}

void app_prepare_images(app_t *a, json_t *messages, const ai_model_t *m, const json_t *system, const json_t *tools) {
    prepare_images(a, messages, m, system, tools, false);
}

static void hook_prepare_images(void *ud, agent_t *ag, json_t *messages, const json_t *system, const json_t *tools) {
    app_t *a = ud;
    prepare_images(a, messages, ag->model, system, tools, ag == a->agent);
}

/* prepareConversationRequest: the main loop's turns carry the Persistent controls; another agent on this transform (the
 * auto-learn capture) replays them as a side request of the main conversation */
static json_t *hook_prepare_context(void *ud, agent_t *ag, const ai_stream_opts_t *o, const json_t *messages) {
    app_t *a = ud;
    if (ag == a->agent) return persist_transform(a->persist, messages, ag->model, o, a->run_started_ms, app_deadline(a), now_ms());
    return persist_replay_side(a->persist, messages, ag->model, a->agent->session_id);
}

/* omp messages.ts wrapSteeringForModel: every steered user message reaches the model inside the
 * user-interjection envelope (text parts joined, images kept); NULL when there is none */
static json_t *wrap_steering(const json_t *messages) {
    json_t *out = NULL, *m;
    json_arr_foreach(messages, i, m) {
        if (!str_eq(json_get_str(m, "role"), "user") || !json_get_bool(m, "steering", false)) continue;
        const json_t *content = json_get(m, "content");
        sb_t text = SB_INIT;
        json_t *images = json_arr();
        bool any = false;
        if (json_is_str(content)) sb_append(&text, json_sv(content)), any = true;
        else {
            const json_t *b;
            json_arr_foreach(content, k, b) {
                if (str_eq(json_get_str(b, "type"), "text")) {
                    if (any) sb_putc(&text, '\n');
                    sb_append(&text, json_get_str(b, "text") ? json_get_str(b, "text") : "");
                    any = true;
                } else if (str_eq(json_get_str(b, "type"), "image")) {
                    json_push(images, json_clone(b));
                }
            }
        }
        if (!out) out = json_clone(messages);
        json_t *w = json_at(out, i);
        json_del(w, "steering");
        if (text.len) {
            json_t *ctx = json_obj();
            json_set_str(ctx, "message", sb_cstr(&text));
            char *env = prompt_render("coding-agent/prompts/steering/user-interjection.md", ctx);
            json_free(ctx);
            if (json_is_str(content)) json_set_str(w, "content", env ? env : sb_cstr(&text));
            else {
                json_t *c = json_arr(), *img;
                json_push(c, text_block(env ? env : sb_cstr(&text)));
                json_arr_foreach(images, k, img) json_push(c, json_clone(img));
                json_set(w, "content", c);
            }
            free(env);
        }
        json_free(images);
        sb_free(&text);
    }
    return out;
}

static char *restore_edit_payload(const char *input, const void *model) { return md_restore_edit_payload(input, model); }

/* AIError.finalize: errorStatus, errorId, errorMessage, in that order on the wire */
static void hook_finalize_error(void *ud, agent_t *ag, json_t *msg) {
    UNUSED(ud);
    UNUSED(ag);
    json_set_int(msg, "errorId", aie_classify_message(msg));
    json_t *em = json_get(msg, "errorMessage") ? json_clone(json_get(msg, "errorMessage")) : NULL;
    json_del(msg, "errorMessage");
    if (em) json_set(msg, "errorMessage", em);
}

/* a stray sloppy payload in plain text becomes a real edit tool call, so the normal pipeline executes it (omp sdk.ts);
 * only the sloppy edit tool recovers, and only for a model that writes its tool calls as text: elsewhere a payload in text
 * is a quote or a slip. It runs when the user allows text tool calls for the model; allowed only just now, this payload is
 * the one in question: it fails, and the model has to write the edit again, which tells one it meant from one it quoted */
static void hook_transform_assistant(void *ud, agent_t *ag, json_t *assistant) {
    app_t *a = ud;
    bool run = text_tools_allowed(ag->model);
    const json_t *b;
    if (!run) json_arr_foreach(json_get_arr(assistant, "content"), i, b) if (str_eq(json_get_str(b, "type"), "toolCall")) {
            text_tools_note_native(ag->model); /* while text calls are refused, any call came through the provider's tool calling */
            return;
        }
    if (!settings_bool("edit.recoverInlineEdits", true)) return;
    if (!a->env || !str_eq(a->env->edit_mode, "sloppy") || !agent_find_tool(ag, "edit") || !md_writes_tool_calls_as_text(ag->model))
        return;
    char *payload = sloppy_find_inline(assistant);
    if (payload && (run || text_tools_ask_edit(a, ag->model, payload)))
        sloppy_recover_inline(assistant, restore_edit_payload, ag->model, run);
    free(payload);
}

/* transformProviderContext's date/cwd step (coding/dcr.c): one injector per conversation. Only the main loop journals its
 * reminders in the session; another agent on this hook (the auto-learn capture) keeps an unjournaled one. A side request
 * runs through the main loop's injector from its own thread, so the state is serialized. */
/* sdk.ts convertToLlmWithBlockImages + replaceLlmImagesWithText: a model that takes no image input sees one placeholder per
 * run of images. NULL when nothing changes. */
static json_t *omit_images_for_model(const json_t *messages, const ai_model_t *m) {
    static const char PLACEHOLDER[] = "[image omitted: the active model does not support image input]";
    if (!m || m->input_image) return NULL;
    json_t *out = NULL, *msg;
    json_arr_foreach((json_t *)messages, i, msg) {
        const char *role = json_get_str(msg, "role");
        if (!str_eq(role, "user") && !str_eq(role, "developer") && !str_eq(role, "toolResult")) continue;
        const json_t *content = json_get(msg, "content");
        if (!json_is_arr(content)) continue;
        bool any = false;
        json_t *part;
        json_arr_foreach((json_t *)content, k, part) any = any || str_eq(json_get_str(part, "type"), "image");
        if (!any) continue;
        if (!out) out = json_clone(messages);
        json_t *replaced = json_arr();
        json_arr_foreach((json_t *)content, k2, part) {
            if (!str_eq(json_get_str(part, "type"), "image")) {
                json_push(replaced, json_clone(part));
                continue;
            }
            size_t n = json_len(replaced);
            const json_t *prev = n ? json_at(replaced, n - 1) : NULL;
            if (prev && str_eq(json_get_str(prev, "type"), "text") && str_eq(json_get_str(prev, "text"), PLACEHOLDER)) continue;
            json_t *t = json_obj();
            json_set_str(t, "type", "text");
            json_set_str(t, "text", PLACEHOLDER);
            json_push(replaced, t);
        }
        json_set(json_at(out, i), "content", replaced);
    }
    return out;
}

static json_t *hook_transform_inner(void *ud, agent_t *ag, const json_t *messages);

static json_t *hook_transform(void *ud, agent_t *ag, const json_t *messages) {
    json_t *r = hook_transform_inner(ud, ag, messages);
    json_t *o = omit_images_for_model(r ? r : messages, ag->model);
    if (o) {
        json_free(r);
        r = o;
    }
    /* sdk.ts filterProviderReplayMessages(convertToLlmWithBlockImages(...)) */
    json_t *p = agent_provider_replay(r ? r : messages);
    if (!p) return r;
    json_free(r);
    return p;
}

static json_t *hook_transform_inner(void *ud, agent_t *ag, const json_t *messages) {
    app_t *a = ud;
    json_t *w = wrap_steering(messages);
    if (!settings_bool("dateCwdReminder", true)) return w;
    pthread_mutex_lock(&ag->mu);
    bool has_system = json_len(ag->system_prompt) > 0;
    pthread_mutex_unlock(&ag->mu);
    if (!has_system) return w;
    char date[16];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(date, sizeof date, "%Y-%m-%d", &tm);
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    dcr_t **slot = ag == a->agent ? &a->dcr : &a->dcr_side;
    if (!*slot && ag == a->agent) {
        dcr_journal_t j = dcr_session_journal(&a->session);
        *slot = dcr_new(&j);
    } else if (!*slot) {
        *slot = dcr_new(NULL);
    }
    json_t *r = dcr_transform(*slot, w ? w : messages, date, a->cwd);
    pthread_mutex_unlock(&mu);
    if (!r) return w;
    json_free(w);
    return r;
}

/* isContextOverflow's text arm (isOverflowText): the status comes from the field, a raw-status id, or the text's own
 * code, as in classifyText */
static bool is_overflow(const json_t *assistant) {
    const char *err = json_get_str(assistant, "errorMessage");
    if (!err) return false;
    int st = (int)json_get_int(assistant, "errorStatus", 0);
    int64_t id = json_get_int(assistant, "errorId", 0);
    if (!st && id && !(id & AIE_CLASS)) st = (int)id;
    if (!st) st = aie_status_from_text(err);
    return aie_overflow_text(err, st);
}

/* AIError.retriable over an error text (RPC prompt_result error.retryable) */
static int hook_stream(void *ud, agent_t *ag, const ai_event_t *ev) {
    (void)ag;
    app_t *a = ud;
    if (!ttsr_on_event(a->ttsr, ev)) return AGENT_STREAM_CONTINUE;
    a->ttsr_interrupting = true;
    return AGENT_STREAM_INTERRUPT;
}

static bool cmd_mutates(const char *cmd) {
    static const char *const pats[] = {"rm ", "rm\t", "rmdir", "mv ", "cp ", "mkdir", "touch ", "chmod", "chown", "ln ",
                                       "git commit", "git push", "git checkout", "git reset", "git merge", "git rebase",
                                       "git add", "git rm", "git mv", "git stash", "git apply", "git switch", "git restore",
                                       "npm install", "npm i ", "pnpm add", "pnpm install", "yarn add", "pip install",
                                       "cargo add", "go get", "apt ", "brew install", "sed -i", "tee ", "truncate",
                                       "dd ", "make install", "patch "};
    for (size_t i = 0; i < ARRAY_LEN(pats); i++)
        if (strstr(cmd, pats[i])) return true;
    /* output redirection to a file (allow 2>&1 and >/dev/null) */
    for (const char *p = strchr(cmd, '>'); p; p = strchr(p + 1, '>')) {
        const char *t = p + 1;
        if (*t == '>') t++;
        while (*t == ' ') t++;
        if (*t == '&' || str_starts(t, "/dev/null")) continue;
        if (p > cmd && p[-1] == '2' && str_starts(t, "/dev/")) continue;
        return true;
    }
    return false;
}

static tool_gate_t hook_before_tool(void *ud, agent_t *ag, const json_t *call, char **reason) {
    app_t *a = ud;
    UNUSED(ag);
    if (!a->plan_mode) return TOOL_ALLOW;
    const char *name = json_get_str(call, "name");
    json_t *args = json_get(call, "arguments");
    if (str_eq(name, "write")) {
        const char *p = json_get_str(args, "path");
        if (p && str_starts(p, "local://")) return TOOL_ALLOW;
        *reason = xstrdup("Plan mode is active: the working tree is read-only. Write plans to local://<slug>-plan.md and "
                          "submit them with `propose`.");
        return TOOL_BLOCK;
    }
    if (str_eq(name, "edit")) {
        const char *in = json_get_str(args, "input");
        const char *p = json_get_str(args, "path");
        bool ok = p && str_starts(p, "local://");
        if (in && !p) {
            ok = true;
            bool any = false;
            for (const char *s2 = in; (s2 = strchr(s2, '[')); s2++) {
                if (s2 != in && s2[-1] != '\n') continue;
                const char *h = strchr(s2, '#'), *e = strchr(s2, ']');
                if (!h || !e || h > e) continue;
                char *hp = xstrndup(s2 + 1, (size_t)(h - s2 - 1));
                char *abs = tool_resolve_path(a->env, hp);
                if (!a->env->local_dir || !str_starts(abs, a->env->local_dir)) ok = false;
                any = true;
                free(abs);
                free(hp);
            }
            if (!any) ok = false;
        }
        if (ok) return TOOL_ALLOW;
        *reason = xstrdup("Plan mode is active: only the plan file (local://) may be edited.");
        return TOOL_BLOCK;
    }
    /* the read-only check reads bash; a PowerShell command (the Windows powershell tool, or bash running PowerShell
     * without a bash) cannot be vetted, so plan mode explores with the other tools */
    if (str_eq(name, "powershell") || (str_eq(name, "bash") && proc_shell_is_powershell())) {
        *reason = xstrdup("Plan mode is active: PowerShell commands cannot be checked for changes. Explore read-only with "
                          "read, grep and glob.");
        return TOOL_BLOCK;
    }
    if (str_eq(name, "bash")) {
        const char *c = json_get_str(args, "command");
        if (c && cmd_mutates(c)) {
            *reason = xasprintf("Plan mode is active: refusing a state-changing command (`%s`). Explore read-only.", c);
            return TOOL_BLOCK;
        }
    }
    return TOOL_ALLOW;
}

/* local:// root of the current session */
static void app_bind_local(app_t *a) {
    const char *sid = session_id(a->session);
    free(a->env->local_dir);
    /* a subagent adopts its parent's store, whose session directory keys its local:// root (getArtifactsDir) */
    const char *shared = a->opts.subagent ? artifacts_dir(a->env->artifacts) : NULL;
    char *adir = shared ? xstrdup(shared) : a->session->persist ? artifacts_dir_for_session(a->session->file) : NULL;
    if (adir) { /* resolveLocalRoot: <artifacts dir>/local; sessions from before this keep <sessions>/<id>/local */
        a->env->local_dir = path_join(adir, "local");
        free(adir);
        char *old = a->session->dir ? xasprintf("%s/%s/local", a->session->dir, sid) : NULL;
        if (old && !fs_exists(a->env->local_dir) && fs_exists(old)) {
            free(a->env->local_dir);
            a->env->local_dir = old;
        } else {
            free(old);
        }
    } else if (a->session->dir) a->env->local_dir = xasprintf("%s/%s/local", a->session->dir, sid);
    else { /* resolveLocalRoot without a session file: $TMPDIR/omp-local/<safe session id> (omc-local here) */
        const char *tmp = getenv("TMPDIR");
        char *safe = xstrdup(sid ? sid : "session");
        for (char *p = safe; *p; p++)
            if (!isalnum((unsigned char)*p) && *p != '_' && *p != '.' && *p != '-') *p = '_';
        if (!*safe || !strcmp(safe, ".") || !strcmp(safe, "..")) {
            free(safe);
            safe = xstrdup("session");
        }
        a->env->local_dir = xasprintf("%s/omc-local/%s", tmp && *tmp ? tmp : "/tmp", safe);
        free(safe);
    }
    /* spills (local://N.log) live at the local:// root; a subagent's store is the parent's, already bound */
    if (!a->opts.subagent) artifacts_set_root(a->env->artifacts, a->env->local_dir);
}

/* point the tool env at the session's artifact directory (session file minus `.jsonl`) */
static void app_bind_artifacts(app_t *a, const char *copy_from_dir) {
    char *dir = artifacts_dir_for_session(a->session ? a->session->file : NULL);
    if (dir && copy_from_dir && strcmp(copy_from_dir, dir) != 0) artifacts_copy_dir(copy_from_dir, dir);
    artifacts_unref(a->env->artifacts);
    a->env->artifacts = artifacts_new(dir);
    free(dir);
}

static void hook_after_tool(void *ud, agent_t *ag, const json_t *call, tool_result_t *res) {
    app_t *a = ud;
    UNUSED(ag);
    tool_postprocess_result(a->env, json_get_str(call, "name"), res);
    if (a->result_filter)
        for (size_t i = 0; i < json_len(res->content); i++) {
            json_t *b = json_at(res->content, i);
            const char *text = json_get_str(b, "text");
            if (!text) continue;
            char *f = a->result_filter(a->result_filter_ud, json_get_str(call, "name"), text);
            if (!f) continue;
            json_set_str(b, "text", f);
            if (a->result_filter_release) a->result_filter_release(a->result_filter_ud, f);
            else free(f);
        }
    char *rem = ttsr_take_tool_reminder(a->ttsr, json_get_str(call, "id"));
    if (rem) {
        tool_result_text(res, rem);
        notice(a, "info", "Rule reminder attached to %s result", json_get_str(call, "name"));
        free(rem);
    }
}

/* ---------- retry model fallback (session/turn-recovery.ts) ---------- */

/* AIError.is(id, Flag.UsageLimit) on the classified turn (#classifyRetryMessage): what retry.fallbackOn, the usage-limit
 * wait and the retry notes key on. A 402 counts only when its body is a billing cap (omp 34c8e4ecb1), so an
 * informative 402 ("a subscription is required") stays a plain failure. */
static bool is_usage_limit(const json_t *assistant) { return aie_is(aie_classify_message(assistant), AIE_USAGE_LIMIT); }

static bool is_abort_error(const char *err) {
    return err && (str_istr(err, "aborted") || str_istr(err, "cancelled by user") || str_istr(err, "interrupted"));
}

/* retry-after hints in the error text ("retry after 12s", "retry-after: 30", "try again in 2m"): ms or -1 */
static int64_t retry_after_ms(const char *err) {
    if (!err) return -1;
    static const char *const keys[] = {"retry-after-ms:", "retry-after-ms=", "retry after ", "retry-after: ", "retry-after:", "try again in ",
                                       "retry in ", "reset after ", "resets in "};
    for (size_t k = 0; k < ARRAY_LEN(keys); k++) {
        const char *p = str_istr(err, keys[k]);
        if (!p) continue;
        p += strlen(keys[k]);
        char *end;
        double v = strtod(p, &end);
        if (end == p || !(v >= 0)) continue; /* also NaN ("retry after nan") */
        while (*end == ' ') end++;
        double ms = v * 1000;
        if (k <= 1 || !strncasecmp(end, "ms", 2)) ms = v;
        else if (!strncasecmp(end, "m", 1) && strncasecmp(end, "ms", 2)) ms = v * 60000;
        else if (!strncasecmp(end, "h", 1)) ms = v * 3600000;
        return ms < 9.0e18 ? (int64_t)ms : INT64_MAX; /* "retry after 1e30s" / "inf": saturate */
    }
    return -1;
}

int64_t app_retry_after_ms(const char *err) { return retry_after_ms(err); }

char *app_fallback_notice_text(const char *fields) {
    strvec_t f = {0};
    for (const char *s = fields; s;) {
        const char *sep = strchr(s, '\x1f');
        char *t = sep ? xstrndup(s, (size_t)(sep - s)) : xstrdup(s);
        strvec_push(&f, t);
        free(t);
        s = sep ? sep + 1 : NULL;
    }
    char *r = f.n >= 4 && *f.v[3] ? xasprintf("Fallback: %s -> %s\n%s", f.v[0], f.v[1], f.v[3])
                                   : xasprintf("Fallback: %s -> %s", f.n > 0 ? f.v[0] : "", f.n > 1 ? f.v[1] : "");
    strvec_free(&f);
    return r;
}

/* formatRetryFallbackSelector: provider/id plus the configured thinking level */
static char *current_selector(app_t *a) {
    char *k = mr_model_key(a->model);
    char *s = mr_selector_with_level(k, a->model->reasoning ? effort_name(a->thinking) : NULL);
    free(k);
    return s;
}

/* turn-recovery.ts #liveRetryRoleHint: the role the branch last assigned (temporary fallback / prewalk switches
 * passed over), when its configured model is the current one; owned or NULL */
static char *live_retry_role_hint(app_t *a) {
    if (!a->session || !a->model) return NULL;
    json_t *path = session_path_to(a->session, a->session->leaf_id);
    const char *role = NULL;
    for (size_t i = json_len(path); i-- > 0 && !role;) {
        const json_t *e = json_at(path, i);
        if (!str_eq(json_get_str(e, "type"), "model_change")) continue;
        const char *r = json_get_str(e, "role") ? json_get_str(e, "role") : "default";
        if (str_eq(r, "fallback") || str_eq(r, "prewalk")) continue;
        role = r;
    }
    char *out = NULL;
    if (role && mr_role_get(role) && app_resolve_model_pattern(mr_role_get(role), NULL, NULL) == a->model) out = xstrdup(role);
    json_free(path);
    return out;
}

/* the last assistant turn before the failed one carries Anthropic signed thinking from another model */
static bool signed_thinking_blocks(agent_t *ag, const json_t *failed, const ai_model_t *cand) {
    json_t *msgs = ag->messages, *last = NULL;
    for (size_t i = json_len(msgs); i-- > 0;) {
        json_t *m = json_at(msgs, i);
        if (m == failed || !str_eq(json_get_str(m, "role"), "assistant")) continue;
        last = m;
        break;
    }
    if (!last || !str_eq(json_get_str(last, "api"), "anthropic-messages") || !str_eq(cand->api, "anthropic-messages"))
        return false;
    if (!str_eq(json_get_str(last, "provider"), cand->provider) || str_eq(json_get_str(last, "model"), cand->id))
        return false;
    json_t *b;
    json_arr_foreach(json_get_arr(last, "content"), i, b) {
        const char *t = json_get_str(b, "type");
        const char *sig = json_get_str(b, "thinkingSignature");
        if ((str_eq(t, "thinking") && sig && *sig) || str_eq(t, "redactedThinking")) return true;
    }
    return false;
}

/* describeFallbackCause: the reason retry_fallback_applied shows for a cause (owned) */
static char *describe_fallback_cause(const char *trigger, const char *reason) {
    if (str_eq(trigger, "request-error")) return xasprintf("Request failed: %s", reason ? reason : "provider returned an error without details");
    if (str_eq(trigger, "agent-loop")) return xasprintf("Turn stopped: %s", reason ? reason : "the agent loop gave no details");
    return reason ? xstrdup(reason) : NULL;
}

/* applyRetryFallbackCandidate with its cause: `trigger` and the raw `reason` (the failed turn's error, or the condition) */
static void apply_fallback(app_t *a, const char *role, const ai_model_t *cand, const char *level, const char *cur,
                           const char *trigger, const char *reason) {
    ai_effort_t prev = a->thinking, next = a->thinking;
    if (level && effort_parse(level, &next) != 0) next = a->thinking;
    char *from = xstrdup(cur);
    const ai_model_t *prev_model = a->model;
    const char *prev_wire = app_wire_thinking(a);
    a->model = cand;
    agent_set_model(a->agent, cand);
    app_model_state_changed(a, prev_model, prev_wire);
    char *key = mr_model_key(cand);
    session_append_fallback_change(a->session, key, "fallback", from, trigger, reason);
    mr_usage_record(key);
    if (next != a->thinking) app_set_thinking_within_ceiling(a, next);
    if (!a->fallback.active) {
        a->fallback.active = true;
        free(a->fallback.role);
        free(a->fallback.original);
        a->fallback.role = xstrdup(role);
        a->fallback.original = xstrdup(from);
        a->fallback.original_thinking = prev;
        a->fallback.pinned = false;
    }
    a->fallback.served = false;
    a->fallback.last_thinking = next;
    app_rebuild_system_prompt(a);
    /* retry_fallback_applied {from, to, role, reason}: fields separated by \x1f */
    char *shown = describe_fallback_cause(trigger, reason);
    notice(a, "retry_fallback_applied", "%s\x1f%s\x1f%s\x1f%s", from, key, role, shown ? shown : "");
    free(shown);
    free(key);
    free(from);
}

/* #fallbackWalkKey: the routed model plus the level a request to it would run at, compared like #isNoOpRetryFallback:
 * the configured level (auto stays auto) unless the chain entry pins one (owned) */
static char *fallback_walk_key(const app_t *a, const ai_model_t *m, const char *requested) {
    const char *req = requested ? requested : a->auto_thinking ? "auto" : effort_name(a->thinking);
    ai_effort_t e;
    if (a->auto_thinking || str_eq(req, "auto") || effort_parse(req, &e) != 0) return xasprintf("%s/%s:%s", m->provider, m->id, req);
    return xasprintf("%s/%s:%s", m->provider, m->id, m->reasoning ? effort_name(model_clamp_effort(m, app_cap_effort(a, m, e))) : "");
}

/* #tryRetryModelFallback: walk the pinned chain, then the current model's own chain. A refusal walk skips the models
 * the saga's refusals already moved off and pins the fallback (no revert to the primary on cooldown expiry). Any walk
 * skips the request shapes a hop of this saga already left (#fallbackWalkTried, omp 4a2787e94a): an expired cooldown
 * must not route back to a failed model once its switch reset the retry budget (A -> B -> A). */
static bool try_retry_fallback(app_t *a, agent_t *ag, const char *cur, const json_t *failed, const char *err,
                               bool same_model_retry, bool refusal_walk) {
    char *left = a->model ? fallback_walk_key(a, a->model, NULL) : NULL;
    strvec_t keys = {0};
    char *hint = live_retry_role_hint(a);
    char *own = mr_fallback_chain_key(cur, a->model, hint);
    free(hint);
    if (a->fallback.active && a->fallback.role) strvec_push(&keys, a->fallback.role);
    if (own && !strvec_contains(&keys, own)) strvec_push(&keys, own);
    free(own);
    mr_pool_t avail = {0};
    mr_pool_available(&avail, "all");
    bool done = false;
    for (size_t k = 0; k < keys.n && !done; k++) {
        mr_selector_t *c = NULL;
        size_t n = mr_fallback_candidates(keys.v[k], cur, a->model, false, &c);
        for (size_t i = 0; i < n; i++) {
            if (done || mr_selector_suppressed(c[i].raw)) continue;
            if (refusal_walk) { /* formatRetryFallbackBaseSelector: provider/id */
                char *base = xasprintf("%s/%s", c[i].provider, c[i].id);
                bool tried = strvec_contains(&a->refusal_walk, base);
                free(base);
                if (tried) continue;
            }
            mr_result_t r;
            const ai_model_t *cand = mr_resolve_value(c[i].raw, &avail, &r) ? r.model : NULL;
            mr_result_clear(&r);
            if (!cand) cand = catalog_find(c[i].provider, c[i].id);
            if (!cand || (cand == a->model && (!c[i].level || !strcmp(c[i].level, effort_name(a->thinking))))) continue;
            char *wk = fallback_walk_key(a, cand, c[i].level);
            bool walked = strvec_contains(&a->fallback_walk, wk);
            free(wk);
            if (walked) continue;
            if (same_model_retry && signed_thinking_blocks(ag, failed, cand)) continue;
            if (a->last_context_tokens > 0 && cand->context_window > 0 && a->last_context_tokens > cand->context_window) {
                char *fk = xasprintf("%s/%s", cand->provider, cand->id);
                if (!strvec_contains(&a->fit_rejections, fk)) strvec_push_own(&a->fit_rejections, fk);
                else free(fk);
                continue;
            }
            if (!mr_provider_available(cand->provider)) continue;
            apply_fallback(a, keys.v[k], cand, c[i].level, cur, "request-error", err); /* failedTurnFallbackCause */
            if (refusal_walk) a->fallback.pinned = true; /* pinFallback */
            if (left) {
                strvec_push_own(&a->fallback_walk, left);
                left = NULL;
            }
            done = true;
        }
        for (size_t i = 0; i < n; i++) mr_selector_free(&c[i]);
        free(c);
    }
    mr_pool_free(&avail);
    strvec_free(&keys);
    free(left);
    return done;
}

/* getApiKey at prompt time: keyless providers need none */
static bool model_has_usable_credential(const ai_model_t *m) {
    return catalog_provider_keyless(m->provider) || auth_has_usable_credential(m->provider);
}

/* applyMissingCredentialFallback + #findKeyedRetryFallback: move off a model whose provider has no usable credential
 * onto the first chain candidate with one that fits the live context. Unpinned: once the primary's credential returns
 * maybe_restore_primary switches back at the next prompt. */
static bool missing_credential_fallback(app_t *a) {
    if (!settings_bool("retry.modelFallback", true)) return false;
    char *cur = current_selector(a);
    strvec_t keys = {0};
    char *hint = live_retry_role_hint(a);
    char *own = mr_fallback_chain_key(cur, a->model, hint);
    free(hint);
    if (a->fallback.active && a->fallback.role) strvec_push(&keys, a->fallback.role);
    if (own && !strvec_contains(&keys, own)) strvec_push(&keys, own);
    free(own);
    mr_pool_t avail = {0};
    mr_pool_available(&avail, "all");
    bool done = false;
    for (size_t k = 0; k < keys.n && !done; k++) {
        mr_selector_t *c = NULL;
        size_t n = mr_fallback_candidates(keys.v[k], cur, a->model, false, &c);
        for (size_t i = 0; i < n; i++) {
            if (done || mr_selector_suppressed(c[i].raw)) continue;
            mr_result_t r;
            const ai_model_t *cand = mr_resolve_value(c[i].raw, &avail, &r) ? r.model : NULL;
            mr_result_clear(&r);
            if (!cand) cand = catalog_find(c[i].provider, c[i].id);
            if (!cand || cand == a->model) continue;
            if (a->last_context_tokens > 0 && cand->context_window > 0 && a->last_context_tokens > cand->context_window)
                continue;
            if (!mr_provider_available(cand->provider) || !model_has_usable_credential(cand)) continue;
            char *reason = xasprintf("no credential for %s", a->model->provider);
            apply_fallback(a, keys.v[k], cand, c[i].level, cur, "missing-credential", reason);
            free(reason);
            done = true;
        }
        for (size_t i = 0; i < n; i++) mr_selector_free(&c[i]);
        free(c);
    }
    mr_pool_free(&avail);
    strvec_free(&keys);
    free(cur);
    return done;
}

/* #promptWithMessage: "Validate API key"; a provider without one walks the retry fallback chain first. False refuses
 * the prompt (the error is reported). */
static bool credential_preflight(app_t *a) {
    if (!a->model || model_has_usable_credential(a->model) || missing_credential_fallback(a)) return true;
    char *agent_dir = omc_agent_path("");
    free(a->prompt_refusal);
    a->prompt_refusal = xasprintf("No API key found for %s.\n\nUse /login, set an API key environment variable, or create %s/models.yml",
                                  a->model->provider, agent_dir);
    free(agent_dir);
    notice(a, "error", "%s", a->prompt_refusal);
    return false;
}

/* #maybeRestoreRetryFallbackPrimary: back to the primary once its cooldown ends (retry.fallbackRevertPolicy) */
static void maybe_restore_primary(app_t *a) {
    if (!a->fallback.active || a->fallback.pinned || !a->model) return;
    if (str_eq(settings_str("retry.fallbackRevertPolicy", "cooldown-expiry"), "never")) return;
    mr_selector_t orig;
    if (!mr_parse_selector(a->fallback.original, &orig)) {
        a->fallback.active = false;
        return;
    }
    char *cur = current_selector(a);
    bool same = !strcmp(cur, orig.raw);
    free(cur);
    if (mr_selector_suppressed(orig.raw)) {
        mr_selector_free(&orig);
        return;
    }
    if (same) {
        a->fallback.active = false;
        mr_selector_free(&orig);
        return;
    }
    const ai_model_t *pm = catalog_find(orig.provider, orig.id);
    if (pm && mr_provider_available(pm->provider) && model_has_usable_credential(pm)) {
        ai_effort_t th = a->thinking == a->fallback.last_thinking ? a->fallback.original_thinking : a->thinking;
        a->fallback.active = false;
        const ai_model_t *prev_model = a->model;
        const char *prev_wire = app_wire_thinking(a);
        a->model = pm;
        agent_set_model(a->agent, pm);
        app_model_state_changed(a, prev_model, prev_wire);
        char *key = mr_model_key(pm);
        session_append_model_change_ex(a->session, key, "fallback", false);
        mr_usage_record(key);
        free(key);
        if (th != a->thinking) app_set_thinking(a, th);
        app_rebuild_system_prompt(a);
    }
    mr_selector_free(&orig);
}

/* maintainContextMidRun between tool-loop turns */
static void hook_turn_boundary(void *ud, agent_t *ag, const json_t *assistant) {
    app_t *a = ud;
    /* a tool loop reaches neither a new prompt nor a scheduled continuation, where a fallback's primary is otherwise
     * restored once its cooldown ends: check where a tool batch leads into a new turn, before mid-run maintenance fits
     * the history to the restored window. Not when the next request continues this turn (a pause_turn reply), nor
     * during an open retry saga (omp 3302291966) */
    if (a->fallback.active && a->retry_saga == 0 && str_eq(json_get_str(assistant, "stopReason"), "toolUse") &&
        !str_eq(json_get_str(json_get_obj(assistant, "stopDetails"), "type"), "pause_turn"))
        maybe_restore_primary(a);
    cmp_mid_turn(ud, assistant);
    bool step = head_take_step_due(a);
    if (ag->mcp_tools_dirty && a->mcp) { /* the call that loaded tools returned: they reach this session's next request */
        ag->mcp_tools_dirty = 0;
        step = true;
        mcp_sync_tools(a->mcp, ag);
        tools_finalize(ag, a->opts.tools);
        app_rebuild_system_prompt(a);
        xdnotice_sync(a, NULL);
    }
    if (step || head_take_step_due(a)) {
        /* takeStepNotices: a tool-surface change (a call that loaded tools, a held head change) reaches the next model
         * call, not the next prompt */
        json_t *xn = xdnotice_take(a);
        if (xn) agent_steer(ag, xn);
        json_t *rn = head_take_roster_notice(a);
        if (rn) agent_steer(ag, rn);
        json_t *mn = app_take_mcp_instructions_notice(a);
        if (mn) agent_steer(ag, mn);
    }
    /* #steerAnthropicWrapUp: once per wrap-up window, tell the model to checkpoint when nothing (low priority, extra
     * usage) carries the work past the allowance */
    if (app_anthropic_wrap_up_key(a) >= 0) {
        char *txt = prompt_render("coding-agent/prompts/system/anthropic-usage-wrap-up.md", NULL);
        json_t *m = msg_developer_text(txt ? txt : "");
        json_set_str(m, "attribution", "agent");
        json_set_str(m, "customType", "anthropic-usage-wrap-up");
        json_set_bool(m, "display", false);
        agent_steer(ag, m);
        free(txt);
    }
}

/* auto_retry_start (a switched model announces one too, with no wait); where no session-event listener takes it, the
 * "Retrying (n/max) in Ns: error" notice the TUI and print mode render */
static void announce_retry(app_t *a, const json_t *assistant, int saga, int max, double delay, const char *err) {
    json_t *ev = json_obj();
    json_set_str(ev, "type", "auto_retry_start");
    json_set_int(ev, "attempt", saga);
    json_set_int(ev, "maxAttempts", max);
    json_set_num(ev, "delayMs", delay);
    json_set_str(ev, "errorMessage", err ? err : "error");
    if (json_get(assistant, "errorId")) json_set(ev, "errorId", json_clone(json_get(assistant, "errorId")));
    a->retry_saga = saga;
    if (!app_emit(a, ev))
        notice(a, "warning", "Retrying (%d/%d) in %llds: %s", saga, max, (long long)ceil(delay / 1000), err ? err : "error");
}

/* persistTerminalEmptyErrorTurn for a classifier refusal: the refused turn is kept out of the session at message_end (a
 * provider_refusal entry stands for it), but one a retry announces or a saga closes on, carrying nothing but the error
 * (isEmptyErrorTurn), is recorded as a session message (replay drops provider refusals) */
static void persist_refused_turn(app_t *a, const json_t *m) {
    const char *sdt = json_get_str(json_get_obj(m, "stopDetails"), "type");
    if (!a->session || !str_eq(json_get_str(m, "stopReason"), "error") || !(str_eq(sdt, "refusal") || str_eq(sdt, "sensitive")))
        return;
    const json_t *b;
    json_arr_foreach(json_get(m, "content"), i, b) {
        const char *t = json_get_str(b, "type");
        const char *txt = str_eq(t, "text") ? json_get_str(b, "text") : str_eq(t, "thinking") ? json_get_str(b, "thinking") : NULL;
        if (str_eq(t, "fallback")) continue;
        if (!str_eq(t, "text") && !str_eq(t, "thinking")) return; /* tool calls, redacted thinking, unknown blocks */
        for (const char *c = txt; c && *c; c++)
            if (!isspace((unsigned char)*c)) return;
        if (str_eq(t, "thinking") && !str_empty(json_get_str(b, "thinkingSignature"))) return;
    }
    session_append_message(a->session, m);
}

/* withFitSkipped (omp 1b0f25058e, 4304a62a39): a saga exit names the fallbacks the context guard skipped while handling
 * this error, so the exit's own reason is not the only one shown. Owned. */
static char *with_fit_skipped(app_t *a, const char *err) {
    if (!a->fit_rejections.n) return xstrdup(err);
    char *list = strvec_join(&a->fit_rejections, ", ");
    char *r = xasprintf("%s\n\nFallback skipped for context fit: %s.", err, list);
    free(list);
    return r;
}

/* closeRetrySaga failure without superseded attempts (a refusal with no model left to walk to): auto_retry_end, or the
 * "retry-ended" notice ("<attempt>\x1f<final error>") */
static void close_retry_saga_failed(app_t *a, const char *err) {
    int n = a->retry_saga;
    a->retry_saga = 0;
    strvec_free(&a->retry_notes);
    json_t *ev = json_obj();
    json_set_str(ev, "type", "auto_retry_end");
    json_set_bool(ev, "success", false);
    json_set_int(ev, "attempt", n);
    json_set_str(ev, "finalError", err ? err : "Unknown error");
    if (!app_emit(a, ev)) notice(a, "retry-ended", "%d\x1f%s", n, err ? err : "Unknown error");
}

/* mapEffortToAnthropicAdaptiveEffort: the effortMap's wire value, minimal as low */
static const char *adaptive_wire_effort(const ai_model_t *m, ai_effort_t e) {
    const char *v = json_get_str(json_get_obj(m->thinking, "effortMap"), effort_name(e));
    v = v ? v : effort_name(e);
    return str_eq(v, "minimal") ? "low" : v;
}

/* the lower effort a repeated reasoning-only refusal retries once at: the model's lowest standard effort when the
 * turn held only thinking and the session runs a different, supported one; EFFORT_OFF when none applies */
static ai_effort_t refusal_effort_floor(app_t *a, const json_t *assistant) {
    const ai_model_t *m = a->model;
    const json_t *content = json_get_arr(assistant, "content"), *blk;
    if (!json_len(content)) return EFFORT_OFF;
    json_arr_foreach(content, i, blk) {
        const char *t = json_get_str(blk, "type");
        if (!str_eq(t, "thinking") && !str_eq(t, "redactedThinking")) return EFFORT_OFF;
    }
    if (!m->reasoning || !json_get_arr(m->thinking, "efforts") || json_get_bool(m->thinking, "unverified", false)) return EFFORT_OFF;
    ai_effort_t floor = EFFORT_OFF, cur = model_clamp_effort(m, a->agent->thinking);
    for (int e = EFFORT_MINIMAL; e <= EFFORT_MAX && floor == EFFORT_OFF; e++) /* minimumSupportedEffort */
        if (model_supports_effort(m, (ai_effort_t)e)) floor = (ai_effort_t)e;
    if (floor == EFFORT_OFF || cur == EFFORT_OFF || cur == floor || !model_supports_effort(m, cur)) return EFFORT_OFF;
    if (str_eq(json_get_str(m->thinking, "mode"), "anthropic-adaptive") &&
        str_eq(adaptive_wire_effort(m, cur), adaptive_wire_effort(m, floor)))
        return EFFORT_OFF;
    return floor;
}

static int hook_should_retry(void *ud, agent_t *ag, const json_t *assistant, int attempt, json_t **append) {
    app_t *a = ud;
    if (attempt < 0) {
        json_t *names = NULL;
        char *inj = ttsr_take_interrupt(a->ttsr, &names);
        a->ttsr_interrupting = false;
        if (!inj) return false;
        sb_t nl = SB_INIT;
        json_t *x;
        json_arr_foreach(names, i, x) sb_appendf(&nl, "%s%s", i ? ", " : "", json_sv(x));
        notice(a, "warning", "Injecting rule: %s", sb_cstr(&nl));
        sb_free(&nl);
        json_t *m = json_obj();
        json_set_str(m, "role", "custom");
        json_set_str(m, "customType", "ttsr-injection");
        json_set_str(m, "content", inj);
        json_set_bool(m, "display", false);
        json_t *det = json_obj();
        json_set(det, "rules", names);
        json_set(m, "details", det);
        json_set_int(m, "timestamp", now_ms());
        /* the agent sends custom messages as user content (see session to_llm) */
        json_t *llm = msg_user_text(inj);
        json_set_bool(llm, "synthetic", true);
        agent_append_message(ag, llm);
        if (a->session) {
            json_t *e = json_obj();
            json_set_str(e, "type", "custom_message");
            json_set_str(e, "customType", "ttsr-injection");
            json_set_str(e, "content", inj);
            json_set_bool(e, "display", false);
            json_set(e, "details", json_clone(det));
            session_append_entry(a->session, e);
        }
        json_free(m);
        free(inj);
        return true;
    }
    const char *stop = json_get_str(assistant, "stopReason");
    if (str_eq(stop, "aborted") || ag->cancel) return false;
    /* a signed-content rejection replays identically: no retry, fallback, usage-limit marking or compaction */
    if (tr_signed_content_rejection(a->model ? a->model->api : json_get_str(assistant, "api"), assistant)) return false;
    const char *err = json_get_str(assistant, "errorMessage");
    strvec_free(&a->fit_rejections); /* #contextFitRejections: per retry decision (omp 6ab4213127) */
    bool flagged = false; /* providers mark opaque overflow errors (Devin large-history invalid_argument) */
    json_t *fl;
    json_arr_foreach(json_get(assistant, "errorFlags"), fi, fl) flagged = flagged || str_eq(json_sv(fl), "contextOverflow");
    /* omp 44a52fe4f5: an overflow known only from the error text while the live context fits the model's usable
     * window is some other rejection (a local server's prefill memory guard): compaction cannot help, the fallback
     * chain can, so it is consulted like any other hard error */
    bool text_overflow_fits = false;
    if (!flagged && is_overflow(assistant) && a->model && a->model->context_window > 0) {
        const json_t *u = json_get_obj(assistant, "usage");
        int64_t in = u ? (json_get(u, "contextTokens") ? json_get_int(u, "contextTokens", 0)
                                                        : json_get_int(u, "input", 0) + json_get_int(u, "cacheRead", 0) +
                                                              json_get_int(u, "cacheWrite", 0))
                       : 0;
        text_overflow_fits = in <= a->model->context_window && cmp_context_fits_model(a, a->model, assistant);
    }
    if (text_overflow_fits && !is_abort_error(err) && settings_bool("retry.enabled", true) &&
        settings_bool("retry.modelFallback", true) && mr_fallback_admits(is_usage_limit(assistant))) {
        char *cur = current_selector(a);
        bool switched = try_retry_fallback(a, ag, cur, assistant, err, false, false);
        free(cur);
        if (switched) {
            int max = (int)settings_int("retry.maxRetries", 10);
            if (attempt == 0) a->retry_offset = 0;
            int saga = attempt - a->retry_offset + 1;
            if (saga > max) { /* a fallback model gets a fresh retry budget once the old one is spent */
                a->retry_offset = attempt;
                saga = 1;
            }
            strvec_push(&a->retry_notes, "switched model; retried");
            announce_retry(a, assistant, saga, max, 0, err);
            return AGENT_RETRY_REPLAY;
        }
    }
    if ((flagged || is_overflow(assistant)) && !a->compacting) {
        /* overflow recovery: the method ladder with a retry of the failed turn (session-maintenance.ts) */
        int64_t billed = 0;
        const json_t *u = json_get_obj(assistant, "usage");
        if (u) billed = json_get_int(u, "input", 0) + json_get_int(u, "cacheRead", 0) + json_get_int(u, "cacheWrite", 0);
        return (cmp_auto(a, CMP_OVERFLOW, true, billed) & CMP_COMMITTED) != 0;
    }
    /* turn-recovery.ts (agent_end): a transport failure after streamed text keeps the partial turn and continues with
     * a reminder (checked first: discardable text could replay, but continuing keeps what streamed); a tool turn
     * interrupted by a mid-stream transport failure resumes with its synthetic results; otherwise a retryable error
     * replays the turn unless it already showed committed text or ran tools */
    text_sink_t sink = (text_sink_t)a->text_sink;
    bool reset = false;
    bool stall = settings_bool("retry.enabled", true) && tr_committed_text_stall(assistant, sink, ag->cancel, &reset);
    if (reset) a->stall_continues = 0;
    if (stall) {
        if (++a->stall_continues <= TR_STREAM_STALL_CONTINUE_MAX) {
            LOGI("Stream failed after committed text; continuing with resume reminder (attempt %d): %s", a->stall_continues,
                 err ? err : "");
            *append = tr_stream_stall_reminder(a->stall_continues);
            return AGENT_RETRY_CONTINUE;
        }
        LOGW("Stream kept stalling after committed text past retry cap (%d attempts)", a->stall_continues - 1);
        a->stall_continues = 0;
    }
    bool resolved_stall = tr_resolved_interrupted_tool_turn(assistant, ag->cancel);
    bool retryable = resolved_stall || tr_is_retryable_error(assistant, sink);
    /* resolved stream-stall tools and proven-unexecuted calls keep their assistant/result pair */
    uint32_t eid = aie_classify_message(assistant);
    const json_t *rsd = json_get_obj(assistant, "stopDetails");
    bool classifier_refusal = str_eq(json_get_str(rsd, "type"), "refusal") || str_eq(json_get_str(rsd, "type"), "sensitive");
    /* a schema enforcement failure is discarded whole and resent, so its unrun calls are never preserved */
    bool schema_failure = tr_schema_enforcement_failure(assistant);
    bool preserve = resolved_stall || (!schema_failure &&
                                       (classifier_refusal || aie_retriable(eid) || (eid & AIE_MALFORMED_FUNCTION_CALL)) &&
                                       tr_unexecuted_tool_calls_replay_safe(assistant, sink, 0));
    int again = preserve ? AGENT_RETRY_PRESERVE : AGENT_RETRY_REPLAY;
    /* handleMalformedFunctionCallStop: a malformed call or schema enforcement failure that cannot replay (its text was
     * already shown) never executed anything: keep the turn and continue with a corrective reminder, bounded per prompt */
    if (!retryable && str_eq(stop, "error")) {
        if (!schema_failure && !(eid & AIE_MALFORMED_FUNCTION_CALL)) {
            a->malformed_retries = 0;
        } else if (++a->malformed_retries > TR_MALFORMED_FUNCTION_CALL_MAX) {
            LOGW("Assistant kept emitting malformed function calls after retry cap (%d attempts)", a->malformed_retries - 1);
            a->malformed_retries = 0;
        } else {
            LOGI("Malformed function call; continuing with corrective reminder (attempt %d)", a->malformed_retries);
            *append = tr_malformed_call_reminder(schema_failure, a->malformed_retries);
            return AGENT_RETRY_CONTINUE;
        }
    }
    if (!settings_bool("retry.enabled", true)) return false;
    if (attempt == 0) { /* a new retry saga: resolveRetry cleared the last one's walk */
        a->retry_offset = 0;
        free(a->refusal_retried_model);
        a->refusal_retried_model = NULL;
        strvec_free(&a->refusal_walk);
        strvec_free(&a->fallback_walk);
    }
    int max = (int)settings_int("retry.maxRetries", 10);
    if (schema_failure) max = MIN(max, TR_SCHEMA_ENFORCEMENT_MAX);
    int saga = attempt - a->retry_offset + 1; /* omp #retryAttempt after its increment */
    bool exhausted = saga > max;
    bool immediate = false; /* a same-model retry at once (delayMs 0), before any fallback */
    bool reasoning_refusal = classifier_refusal && str_eq(json_get_str(rsd, "category"), "reasoning_extraction");
    char *cur_key = a->model ? mr_model_key(a->model) : NULL;
    char *prev_retried = a->refusal_retried_model ? xstrdup(a->refusal_retried_model) : NULL;
    /* a reasoning_extraction refusal of a request that replayed other models' reasoning as text: resent once on this
     * model without that reasoning, which stays out for the rest of the session, before walking the chain. A refusal
     * of a request that carried none would only be refused again (omp 873763609a, 69f22a4733) */
    /* The category itself proves the classifier, whatever the model id says (omp b23952aaf3). */
    if (retryable && !exhausted && classifier_refusal && str_eq(json_get_str(rsd, "category"), "reasoning_extraction") &&
        json_get_int(assistant, "demotedReasoningBlocks", 0) > 0 && a->model && a->session &&
        !omits_demoted_for(a, a->model, session_id(a->session))) {
        if (!str_eq(a->demoted_omitted_for, session_id(a->session))) strvec_free(&a->demoted_refused_models);
        free(a->demoted_omitted_for);
        a->demoted_omitted_for = xstrdup(session_id(a->session));
        char *k = xasprintf("%s/%s", a->model->provider, a->model->id);
        if (!strvec_contains(&a->demoted_refused_models, k)) strvec_push_own(&a->demoted_refused_models, k);
        else free(k);
        LOGI("Classifier refused other models' reasoning replayed as text; retrying without it (%s/%s, %lld blocks)",
             a->model->provider, a->model->id, (long long)json_get_int(assistant, "demotedReasoningBlocks", 0));
        immediate = true;
    }
    /* a reasoning_extraction refusal that stopped output already streaming judged that sample, not the request: the
     * same request on this model answers on the next try. Resampled at once, once per saga, before any fallback
     * (omp 92fe816a0e, 0425748b00) */
    if (!immediate && retryable && !exhausted && !prev_retried && reasoning_refusal) {
        bool streamed = false;
        const json_t *blk;
        json_arr_foreach(json_get(assistant, "content"), bi, blk) {
            const char *bt = json_get_str(blk, "type");
            const char *bs = str_eq(bt, "thinking") ? json_get_str(blk, "thinking") : str_eq(bt, "text") ? json_get_str(blk, "text") : NULL;
            if (str_eq(bt, "toolCall")) streamed = true;
            for (const char *c = bs; c && *c && !streamed; c++) streamed = !isspace((unsigned char)*c);
        }
        if (streamed) {
            LOGI("Classifier refused a turn mid-stream; resampling it on the same model");
            immediate = true;
        }
    }
    if (immediate && cur_key) { /* the demoted-reasoning resend or the resample: this model retried the refusal */
        free(a->refusal_retried_model);
        a->refusal_retried_model = xstrdup(cur_key);
    }
    bool usage_limit = is_usage_limit(assistant);
    /* an account out of money has no reset to wait for: fallbacks still run, then the provider's error surfaces and
     * the error frame's Retry re-attempts at once */
    int status = (int)json_get_int(assistant, "errorStatus", 0);
    bool billing_cap = tr_billing_cap_usage_limit(status ? status : aie_status_from_text(err), err);
    /* model fallback: consulted on every failed attempt, retryable or hard (hardErrorFallback) */
    bool switched = false;
    /* a classifier refusal walks the chain instead of retrying the same model (that reproduces a refusal of the request
     * itself), and visits any one model at most once per saga, so chains naming each other end (A -> B -> A stops) */
    char *walk_key = classifier_refusal && a->model ? mr_model_key(a->model) : NULL;
    bool walk_repeats = walk_key && strvec_contains(&a->refusal_walk, walk_key);
    if (!immediate && a->model && !walk_repeats && (!classifier_refusal || retryable) && !is_abort_error(err) && settings_bool("retry.modelFallback", true) &&
        mr_fallback_admits(usage_limit) && !(is_overflow(assistant))) {
        char *cur = current_selector(a);
        if (classifier_refusal) {
            strvec_push(&a->refusal_walk, walk_key);
        } else {
            int64_t hint = retry_after_ms(err);
            mr_suppress_selector(cur, now_ms() + (hint > 0 ? hint : mr_rate_limit_backoff_ms(err)));
        }
        bool rate_limited = str_istr(err, "429") || str_eq(mr_rate_limit_reason(err), "RATE_LIMIT_EXCEEDED");
        bool same_model_retry = retryable && !exhausted && !billing_cap && !classifier_refusal &&
                                !(settings_bool("retry.rateLimitWalksChain", false) && rate_limited);
        switched = try_retry_fallback(a, ag, cur, assistant, err, same_model_retry, classifier_refusal);
        free(cur);
    }
    free(walk_key);
    /* the skips are logged even when recovery waits or succeeds without a final error (omp b7f0c20ad4) */
    if (a->fit_rejections.n) {
        char *list = strvec_join(&a->fit_rejections, ", ");
        LOGW("Fallback skipped for context fit: %s. (sessionId %s)", list, ag->session_id ? ag->session_id : "");
        free(list);
    }
    /* the provider stopped during reasoning, not before generation: when the configured chain cannot take over, the
     * second attempt runs one request at the model's lowest effort without rewriting history; the next tool round
     * uses the original effort (omp 0425748b00) */
    if (!switched && !immediate && retryable && reasoning_refusal && saga == 2 && !exhausted && a->model && prev_retried &&
        str_eq(prev_retried, cur_key)) {
        ai_effort_t floor = refusal_effort_floor(a, assistant);
        if (floor != EFFORT_OFF) {
            a->first_effort_model = a->model;
            a->first_effort = floor;
            immediate = true;
            LOGI("Reasoning-only refusal repeated; using lower effort on one request (%s, %s)", a->model->id, effort_name(floor));
        }
    }
    free(cur_key);
    free(prev_retried);
    if (switched) {
        if (exhausted) { /* a fallback model gets a fresh retry budget once the old one is spent */
            a->retry_offset = attempt;
            saga = 1;
        }
        strvec_push(&a->retry_notes, usage_limit ? "rate-limited; switched model; retried" : "switched model; retried");
        announce_retry(a, assistant, saga, max, 0, err);
        persist_refused_turn(a, assistant); /* #recordPendingRetryError */
        return again;
    }
    if (!retryable) return false;
    if (exhausted) {
        /* closeRetrySaga failure: the final turn reads "Retry budget exhausted …", superseded attempts hide,
         * then "Retry failed after N attempts: <error>" (fields: attempts \x1f final turn error \x1f error) */
        a->retry_saga = 0;
        char *fe = with_fit_skipped(a, err ? err : "Unknown error");
        notice(a, "retry-failed", "%d\x1fRetry budget exhausted after %d %s: %s\x1f%s", saga - 1, saga - 1,
               saga - 1 == 1 ? "retry" : "retries", err ? err : "error", fe);
        free(fe);
        strvec_free(&a->retry_notes);
        return false;
    }
    if (classifier_refusal && !immediate) {
        /* no model left to walk to: the refusal ends the turn; a saga an earlier attempt announced closes with it */
        if (a->retry_saga > 0) {
            persist_refused_turn(a, assistant); /* the saga's terminal turn */
            char *fe = with_fit_skipped(a, err ? err : "Unknown error");
            close_retry_saga_failed(a, fe);
            free(fe);
        }
        return false;
    }
    double delay = immediate ? 0 : mr_retry_backoff_ms(settings_int("retry.baseDelayMs", 500), saga);
    int64_t hint = immediate ? -1 : retry_after_ms(err);
    int64_t window = immediate ? 0 : mr_reason_window_ms(err, mr_error_status(err), usage_limit, hint >= 0);
    if ((double)window > delay) delay = (double)window;
    if ((double)hint > delay) delay = (double)hint;
    int64_t maxd = settings_int("retry.maxDelayMs", 5 * 60 * 1000);
    if (billing_cap || (maxd > 0 && delay > (double)maxd)) {
        char *fit = a->fit_rejections.n ? strvec_join(&a->fit_rejections, ", ") : NULL;
        char *fe = billing_cap ? xstrdup(err)
                               : xasprintf("%s %.0fms wait, exceeds retry.maxDelayMs (%lldms).%s%s%s Original error: %s",
                                           hint >= 0 && delay == (double)hint ? "Provider requested" : "Retry requires",
                                           ceil(delay), (long long)maxd, fit ? " Fallback skipped for context fit: " : "",
                                           fit ? fit : "", fit ? "." : "", err ? err : "error");
        free(fit);
        json_t *ev = json_obj();
        json_set_str(ev, "type", "auto_retry_end");
        json_set_bool(ev, "success", false);
        json_set_int(ev, "attempt", saga);
        json_set_str(ev, "finalError", fe);
        a->retry_saga = 0;
        if (!app_emit(a, ev)) notice(a, "error", "%s", fe);
        free(fe);
        return false;
    }
    /* captured before event delivery, so delivery counts toward the announced wait */
    int64_t usage_reset_deadline = now_ms() + (int64_t)ceil(delay);
    announce_retry(a, assistant, saga, max, delay, err);
    persist_refused_turn(a, assistant); /* #recordPendingRetryError */
    strvec_push(&a->retry_notes, usage_limit ? "rate-limited; waited; retried" : "error; retried");
    /* ordinary backoff keeps its monotonic duration; a quota reset elapses while the machine sleeps too */
    int64_t until = time_add_ms(mono_ms(), ceil(delay));
    a->retry_waiting = 1; /* Esc cancels a retry still waiting to send without the stop-turn confirmation */
    if (usage_limit) app_usage_reset_wait(json_get_str(assistant, "provider"), usage_reset_deadline, &ag->cancel);
    else
        while (!ag->cancel && mono_ms() < until) sleep_ms(50);
    a->retry_waiting = 0;
    if (ag->cancel) return false; /* run_guarded ends the saga (#endCancelledRetry) */
    return again;
}

void app_usage_reset_wait(const char *provider, int64_t deadline_ms, volatile sig_atomic_t *cancel) {
    char *known = provider ? auth_login_identity(provider) : NULL;
    int64_t poll = now_ms() + LOGIN_POLL_MS;
    while (!*cancel && now_ms() < deadline_ms) {
        sleep_ms(50);
        if (!provider || now_ms() < poll) continue;
        auth_reload(); /* a sign-in from another omc process counts too */
        char *id = auth_login_identity(provider);
        bool signed_in = id && !str_eq(id, known);
        free(id);
        if (signed_in) {
            LOGI("Signed in to %s during a usage-limit wait; retrying now", provider);
            break;
        }
        poll = now_ms() + LOGIN_POLL_MS;
    }
    free(known);
}

/* ---------- checkpoint / rewind ---------- */

static int checkpoint_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    app_t *a = self->ud;
    UNUSED(ctx);
    if (a->checkpoint_index > 0 || a->checkpoint_pending) {
        tool_result_error(out, "Checkpoint already active.");
        return 0;
    }
    a->checkpoint_pending = true;
    char *ts = iso8601_now();
    const char *goal = json_get_str(args, "goal");
    tool_result_textf(out, "Checkpoint started%s%s. Explore, then call rewind with a concise report before yielding.",
                      goal ? ": " : "", goal ? goal : "");
    out->details = json_obj();
    json_set_str(out->details, "startedAt", ts);
    if (goal) json_set_str(out->details, "goal", goal);
    free(ts);
    return 0;
}

static int rewind_execute(agent_tool_t *self, tool_ctx_t *ctx, const json_t *args, tool_result_t *out) {
    app_t *a = self->ud;
    UNUSED(ctx);
    const char *report = json_get_str(args, "report");
    if (a->checkpoint_index <= 0) {
        tool_result_error(out, "No active checkpoint.");
        return 0;
    }
    if (!report || !*report) {
        tool_result_error(out, "report is required");
        return 0;
    }
    free(a->pending_rewind);
    a->pending_rewind = xstrdup(report);
    tool_result_text(out, "Rewinding to checkpoint; exploration will be replaced by the report.");
    return 0;
}

static void add_checkpoint_tools(app_t *a, agent_t *ag) {
    char *d1 = tool_prompt("checkpoint", NULL), *d2 = tool_prompt("rewind", NULL);
    json_t *s1 = schema_lit("{\"type\":\"object\",\"properties\":{\"goal\":{\"type\":\"string\",\"description\":\"investigati"
        "on goal\"}},\"required\":[\"goal\"],\"additionalProperties\":false}");
    agent_tool_t *t1 = agent_tool_new("checkpoint", "Checkpoint", d1, s1, checkpoint_execute);
    t1->strict = TOOL_STRICT;
    t1->ud = a;
    t1->exclusive = true;
    t1->intent_mode = INTENT_OMIT; /* checkpoint.ts derives its intent from the goal */
    json_t *s2 = schema_lit("{\"type\":\"object\",\"properties\":{\"report\":{\"type\":\"string\",\"description\":\"investiga"
        "tion findings\"}},\"required\":[\"report\"],\"additionalProperties\":false}");
    agent_tool_t *t2 = agent_tool_new("rewind", "Rewind", d2, s2, rewind_execute);
    t2->strict = TOOL_STRICT;
    t2->ud = a;
    t2->exclusive = true;
    t2->intent_mode = INTENT_OMIT;
    agent_add_tool(ag, t1);
    agent_add_tool(ag, t2);
    free(d1);
    free(d2);
}

/* ---------- setup ---------- */

static json_t *app_tool_judge(tool_env_t *env, const char *lead_model, const json_t *state, const json_t *questions,
                              volatile sig_atomic_t *cancel, double usage[3], char **err) {
    return evalhost_judge_lead(env->session, lead_model, state, questions, cancel, usage, err);
}

static void app_tool_side_usage(tool_env_t *env, const char *purpose, const json_t *msg) {
    app_note_side_usage(env->session, purpose, msg);
}

static json_t *app_eval_bridge(tool_env_t *env, const char *name, const json_t *args, int64_t cell,
                               volatile sig_atomic_t *cancel, char **err) {
    app_t *a = env->session;
    if (!a || !a->evalhost) {
        *err = xstrdup("eval helpers are unavailable in this session");
        return NULL;
    }
    if (str_eq(name, "__prelude__")) return media_call(a, json_get(args, "parameters"), json_get_str(args, "toolCallId"), cancel, err);
    return evalhost_call(a->evalhost, name, args, cell, cancel, err);
}

static const char *app_media_availability(tool_env_t *env) { return env->session ? media_availability(env->session) : NULL; }

/* AgentSession.promptCacheEntry ttlMs (wait.ts agentWaitTopMs): the lifetime of the entry the latest request wrote */
static int64_t app_prompt_cache_ttl(tool_env_t *env) {
    app_t *a = env->session;
    cache_status_t st;
    if (!a || !cachewarm_status(a, now_ms(), 0, &st)) return -1;
    int64_t ttl = st.ttl_ms;
    cache_status_free(&st);
    return ttl;
}

static char *app_after_write(tool_env_t *env, const char *abs) {
    app_t *a = env->session;
    /* lsp.enabled gates the writethrough per write (a settings change applies at once) */
    if (!a || !a->lsp || !settings_bool("lsp.enabled", true) || !settings_bool("lsp.diagnosticsOnWrite", true)) return NULL;
    return lsp_after_write(a->lsp, abs, settings_int("lsp.diagnosticsWaitMs", 3000));
}

/* edits report diagnostics only with lsp.diagnosticsOnEdit (omp default: off) */
static char *app_after_edit(tool_env_t *env, const char *abs) {
    app_t *a = env->session;
    if (!a || !a->lsp || !settings_bool("lsp.enabled", true) || !settings_bool("lsp.diagnosticsOnEdit", false)) return NULL;
    return lsp_after_write(a->lsp, abs, settings_int("lsp.diagnosticsWaitMs", 3000));
}

void app_sync_queue_modes(app_t *a) {
    if (!a || !a->agent) return;
    a->agent->steer_all = str_eq(settings_str("steeringMode", "one-at-a-time"), "all");
    a->agent->follow_up_all = str_eq(settings_str("followUpMode", "one-at-a-time"), "all");
    a->agent->interrupt_wait = str_eq(settings_str("interruptMode", "immediate"), "wait");
}

/* tool_approval_resolved: the wait ended (approved, denied, aborted, or refused for lack of a UI) */
static void approval_record_resolved(app_t *a, const char *call_id, const char *name, bool approved, const char *why) {
    if (!a->session) return;
    json_t *d = json_obj();
    json_set_str(d, "toolCallId", call_id);
    json_set_str(d, "toolName", name);
    json_set_bool(d, "approved", approved);
    if (why) json_set_str(d, "reason", why);
    json_set_str(d, "by", "local"); /* omc has no extension that could answer (`extension`) */
    char *at = iso8601_now();
    json_set_str(d, "resolvedAt", at);
    free(at);
    session_append_custom(a->session, "tool_approval_resolved", d);
}

void app_approval_record_resolved(app_t *a, const char *call_id, const char *name, bool approved, const char *why) {
    approval_record_resolved(a, call_id, name, approved, why);
}

/* tool-approval-records.ts recordToolApprovalRequested: the wait is on disk before the prompt opens (the session file
 * is created when no assistant message wrote it yet), so a process reading the file sees a session blocked on the user */
void app_approval_record_requested(app_t *a, const char *call_id, const char *name, const char *mode, const char *why) {
    if (!a->session) return;
    json_t *rq = json_obj();
    json_set_str(rq, "toolCallId", call_id);
    json_set_str(rq, "toolName", name);
    json_set_str(rq, "approvalMode", mode);
    if (why && *why) json_set_str(rq, "reason", why);
    char *at = iso8601_now();
    json_set_str(rq, "requestedAt", at);
    free(at);
    session_ensure_on_disk(a->session);
    session_append_custom(a->session, "tool_approval_requested", rq);
}

/* toolInterceptor: true with *reason (owned) when a rule blocks the call (a deny from tool policy) or the run's abort
 * ended the judge request */
static bool app_intercept(app_t *a, agent_t *ag, const char *name, const json_t *args, const approval_resolved_t *r,
                          const char *policy, char **reason) {
    strvec_t aliases = {0}, avail = {0};
    if (r->policy_key && *r->policy_key) strvec_push(&aliases, r->policy_key);
    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0; i < ag->tools.n; i++) strvec_push(&avail, ag->tools.v[i]->name);
    pthread_mutex_unlock(&ag->mu);
    tool_interceptor_call_t ic = {.tool = name, .aliases = &aliases, .policy = policy, .args = args, .available = &avail,
                                  .cancel = &ag->cancel};
    bool aborted = false;
    char *why = tool_interceptor_check(a->env, &ic, &aborted);
    strvec_free(&aliases);
    strvec_free(&avail);
    if (aborted) {
        *reason = xstrdup("Tool execution was aborted");
        return true;
    }
    if (!why) return false;
    approval_resolved_t deny = {.policy = APOL_DENY, .tier = r->tier, .override = true, .source = ASRC_TOOL,
                                .reason = *why ? why : NULL, .policy_key = r->policy_key};
    *reason = approval_deny_error(&deny, name);
    free(why);
    return true;
}

/* the extension wrapper's approval gate (extensibility/extensions/wrapper.ts execute): resolve against the
 * validated input, deny, or prompt through the UI (requestApproval) and remember what the answer covers */
/* checkApprovalContext: a verdict holds only for the session and working directory it was asked in */
static bool approval_context_moved(app_t *a, const char *sid, const char *cwd, char **reason) {
    const char *now = a->session ? session_id(a->session) : NULL;
    if ((sid ? str_eq(now, sid) : !now) && str_eq(a->cwd, cwd)) return false;
    free(*reason);
    *reason = xstrdup("Session or working directory changed before the tool could run");
    return true;
}

static tool_gate_t hook_approve_tool(void *ud, agent_t *ag, const json_t *call, const json_t *args, volatile sig_atomic_t *cancel,
                                     char **reason) {
    if (!cancel) cancel = &ag->cancel;
    app_t *a = ud;
    const char *name = json_get_str(call, "name");
    if (!name) return TOOL_ALLOW;
    bool client_approved = false;
    /* copies: the session or the directory can change while a client or the user is asked */
    char *sid = a->session && session_id(a->session) ? xstrdup(session_id(a->session)) : NULL, *cwd = xstrdup(a->cwd);
    approval_ctx_t ctx;
    approval_ctx_from_settings(&ctx, a->opts.auto_approve, sid, cwd);
    approval_call_t c = {a->env, ag, name, args};
    approval_resolved_t r;
    approval_resolve(&c, &ctx, &r);
    tool_gate_t gate = TOOL_ALLOW;
    char *scope_subject = NULL, *scope_key = NULL;
    strvec_t targets = {0};
    bool intercept = settings_bool("toolInterceptor.enabled", false);
    /* an ACP client is asked only after the interceptor let the call through (session-tools.ts) */
    if (intercept && a->permission_gate) {
        intercept = false;
        if (app_intercept(a, ag, name, args, &r, "prompt", reason)) {
            gate = TOOL_BLOCK;
            goto done;
        }
    }
    if (a->permission_gate && a->permission_gate(a->permission_gate_ud, a, call, args, &client_approved, reason) == TOOL_BLOCK) {
        gate = TOOL_BLOCK;
        goto done;
    }
    if (client_approved && approval_context_moved(a, sid, cwd, reason)) {
        gate = TOOL_BLOCK;
        goto done;
    }
    if (r.policy == APOL_DENY) {
        *reason = approval_deny_error(&r, name);
        gate = TOOL_BLOCK;
        goto done;
    }
    bool asks = r.policy == APOL_PROMPT && !client_approved;
    /* only a prompt always-ask-cached itself raised can be remembered by target; otherwise a prompt the mode
     * raised can be approved for the rest of the session */
    bool grantable = asks && ctx.use_grants && r.source == ASRC_MODE;
    if (grantable) approval_cache_targets(&c, &targets);
    bool cache_targets = grantable && targets.n > 0;
    bool scoped = asks && !cache_targets && approval_session_scope(&r, name, &scope_subject, &scope_key);
    bool session_approved = scoped && approval_session_has(sid, scope_key);
    /* toolInterceptor (wrapper.ts): after the deny check, before any prompt; its whenPolicy sees whether one opens */
    if (intercept && !client_approved && app_intercept(a, ag, name, args, &r, asks && !session_approved ? "prompt" : "allow", reason)) {
        gate = TOOL_BLOCK;
        goto done;
    }
    if (!asks || session_approved) goto done;
    const char *call_id = json_get_str(call, "id") ? json_get_str(call, "id") : "";
    app_approval_record_requested(a, call_id, name, approval_mode_name(ctx.mode), r.reason);
    if (!a->env->ui.approve) {
        approval_record_resolved(a, call_id, name, false, "no interactive UI available");
        if (r.source == ASRC_RESTRICTION)
            *reason = xasprintf("Tool \"%s\" requires approval but no interactive UI available.\nReason: %s\nA restricted "
                                "folder (tools.restrictedFolders) asks in every approval mode.",
                                name, r.reason ? r.reason : "");
        else
            *reason = xasprintf("Tool \"%s\" requires approval but no interactive UI available.\nOptions:\n  1. Set "
                                "tools.approvalMode: yolo in /settings\n  2. Add tools.approval.%s: allow to config\n  3. "
                                "Use an interactive UI to approve the tool call",
                                name, name);
        gate = TOOL_BLOCK;
        goto done;
    }
    approval_prompt_t p;
    approval_prompt_build(&c, r.reason, scoped ? scope_subject : NULL, cache_targets, &p);
    char *status = approval_format_prompt(&c, r.reason);
    int grant = 0;
    bool always = false;
    agents_user_wait(a->env, true);
    int answer = a->env->ui.approve(a->env->ui.ud, json_get_str(call, "id"), json_get_str(call, "parentToolCallId"), name,
                                    status, &p, &grant, &always, cancel);
    agents_user_wait(a->env, false);
    free(status);
    bool answered = answer == APPROVE_ONCE || answer == APPROVE_SESSION || answer == APPROVE_GRANT;
    if (answered && approval_context_moved(a, sid, cwd, reason)) gate = TOOL_BLOCK;
    else if (answer == APPROVE_SESSION && scoped) approval_session_grant(sid, scope_key);
    else if (answer == APPROVE_GRANT && grant >= 0 && (size_t)grant < p.ngrants)
        approval_record_grant(&c, sid, r.tier, p.grants[grant].folder, always);
    else if (answer != APPROVE_ONCE) {
        *reason = xasprintf("Tool call denied by user: %s", name);
        gate = TOOL_BLOCK;
    }
    /* an abort (Esc, a session switch) closes the prompt as a refusal too; the record goes to the session that holds the
     * request, never to one opened since */
    const char *now = a->session ? session_id(a->session) : NULL;
    if (sid ? str_eq(now, sid) : !now)
        approval_record_resolved(a, call_id, name, gate == TOOL_ALLOW,
                                 gate == TOOL_ALLOW ? NULL : answered ? *reason : *cancel ? "approval aborted" : "denied by user");
    approval_prompt_free(&p);
done:
    free(sid);
    free(cwd);
    strvec_free(&targets);
    free(scope_subject);
    free(scope_key);
    approval_resolved_free(&r);
    return gate;
}

/* approvePreludeInvocation: a prelude's host call resolves like a tool of its name, but a prompt covers this call only */
bool app_approve_prelude(app_t *a, const char *name, const json_t *args, const char *call_id, const char *parent_id,
                         volatile sig_atomic_t *cancel, char **err) {
    approval_ctx_t ctx;
    approval_ctx_from_settings(&ctx, a->opts.auto_approve, a->session ? session_id(a->session) : NULL, a->cwd);
    approval_call_t c = {a->env, a->agent, name, args};
    approval_resolved_t r;
    approval_resolve(&c, &ctx, &r);
    if (r.policy == APOL_DENY) *err = approval_deny_error(&r, name);
    else if (r.policy == APOL_PROMPT) {
        app_approval_record_requested(a, call_id, name, approval_mode_name(ctx.mode), r.reason);
        const char *why = NULL;
        if (!a->env->ui.approve) {
            *err = xasprintf("Eval prelude \"%s\" requires approval but no interactive UI is available.\n"
                             "Set tools.approval.%s: allow or use an interactive UI to approve the call.",
                             name, name);
            why = "no interactive UI available";
        } else {
            approval_prompt_t p;
            approval_prompt_build(&c, r.reason, NULL, false, &p);
            char *status = approval_format_prompt(&c, r.reason);
            int grant = 0;
            bool always = false;
            agents_user_wait(a->env, true);
            int answer = a->env->ui.approve(a->env->ui.ud, call_id, parent_id, name, status, &p, &grant, &always, cancel);
            agents_user_wait(a->env, false);
            free(status);
            approval_prompt_free(&p);
            if (answer != APPROVE_ONCE) {
                *err = xasprintf("Eval prelude call denied by user: %s", name);
                why = cancel && *cancel ? "approval aborted" : "denied by user";
            }
        }
        approval_record_resolved(a, call_id, name, !why, why);
    }
    approval_resolved_free(&r);
    return !*err;
}

/* resolveToolEffect's approval step: the tool's tier asked with the call's arguments and no context */
static tool_effect_t hook_tool_effect(void *ud, agent_t *ag, agent_tool_t *tool, const json_t *args) {
    app_t *a = ud;
    approval_call_t c = {a->env, ag, tool->name, args};
    approval_decision_t d;
    approval_tool_decision(&c, &d);
    tool_effect_t e = d.tier == TIER_READ ? TOOL_EFFECT_READ : d.tier == TIER_WRITE ? TOOL_EFFECT_WRITE : TOOL_EFFECT_EXEC;
    approval_decision_free(&d);
    return e;
}

/* getServerInstructions of the session's (possibly server-scoped) MCP view */
static json_t *scoped_mcp_instructions(app_t *a) {
    json_t *all = a->mcp ? mcp_instructions_map(a->mcp) : json_obj();
    if (!a->agent || !a->agent->mcp_servers) return all;
    json_t *out = json_obj(), *v;
    const char *k;
    json_obj_foreach(all, i, k, v) if (mcp_server_granted(a->agent->mcp_servers, k)) json_set(out, k, json_clone(v));
    json_free(all);
    return out;
}

/* automaticThinkingLevel: a persistent selector (default, --thinking, a restored entry) on a model that does not offer
 * it runs at the model's declared default level, else at none */
/* #syncAgentSessionId: the conversation continues under a new provider session id (takes id); Persistent controls a
 * rewritten history no longer anchors drop on the next request */
static void app_set_agent_session_id(app_t *a, char *id) {
    persist_rekey(a->persist, a->agent->session_id, id);
    anthropic_keepalive_stop(a->agent->session_id, NULL); /* releaseSession: the old session's cache goes cold */
    free(a->agent->session_id);
    a->agent->session_id = id;
}

static void settle_persistent(app_t *a) {
    if (a->auto_thinking || a->thinking != EFFORT_PERSISTENT || !a->model) return;
    a->thinking = model_clamp_effort(a->model, EFFORT_PERSISTENT);
    if (a->agent) a->agent->thinking = a->thinking;
}

static void install_agent(app_t *a) {
    agent_t *ag = agent_new();
    a->agent = ag;
    ag->app = a;
    app_sync_queue_modes(a);
    ag->max_turns = a->opts.max_turns;
    ag->hooks.prepare_request = hook_prepare;
    ag->hooks.prepare_context = hook_prepare_context;
    ag->hooks.prepare_images = hook_prepare_images;
    if (!a->requests) a->requests = reqmon_new();
    ag->hooks.on_request = hook_on_request;
    ag->hooks.before_request = hook_before_request;
    ag->hooks.should_retry = hook_should_retry;
    ag->hooks.transform_context = hook_transform;
    ag->hooks.finalize_error = hook_finalize_error;
    ag->hooks.transform_assistant = hook_transform_assistant;
    ag->hooks.on_stream_delta = hook_stream;
    ag->hooks.after_tool = hook_after_tool;
    ag->hooks.before_tool = hook_before_tool;
    ag->hooks.approve_tool = hook_approve_tool;
    ag->hooks.turn_boundary = hook_turn_boundary;
    ag->hooks.queue_changed = hook_queue_changed;
    ag->hooks.pause_change = hook_pause_change;
    ag->hooks.tool_effect = hook_tool_effect;
    ag->hooks.ud = a;
    free(ag->session_id);
    ag->session_id = a->session ? xstrdup(session_id(a->session)) : uuid_v7();
    agent_subscribe(ag, on_agent_event, a);
    agent_set_model(ag, a->model);
    settle_persistent(a);
    ag->thinking = a->thinking;
    a->env->can_prompt_user = a->opts.has_ui;
    a->env->ask_ui = a->opts.rpc_ui || a->opts.interactive_prompts;
    a->env->delegation_bias = model_delegation_bias(a->model);
    agent_set_text_sanitizer(out_sanitize); /* coerceToolResult's sanitizeText (tools/outsink.c) */
    /* intentTracingActive: an explicit tools.intentTracing (any layer or PI_INTENT_TRACING) wins; unset, the host decides */
    if (settings_configured("tools.intentTracing")) agent_set_intent_tracing(settings_bool("tools.intentTracing", true));
    else agent_reset_intent_tracing();
    /* --no-tools is a restricted session (restrictToolNames, omp 8f6cd5955d): only the built-ins named by --tools; no
     * MCP, LSP, custom, memory or auto-learn tools, tool commands or special tools, and subagents inherit it */
    bool restricted = a->opts.no_tools;
    ag->restrict_tools = restricted;
    if (!restricted || a->opts.tools) tools_register_builtin(ag, a->env, a->opts.tools);
    /* agent `mcp:` / task.agentMcp (server-scope.ts): only the granted servers' tools, instructions and resources */
    if (a->opts.mcp_servers) ag->mcp_servers = json_clone(a->opts.mcp_servers);
    a->opts.mcp_servers = NULL; /* borrowed from the spawn: the agent owns its copy */
    a->env->mcp_servers = ag->mcp_servers;
    if (a->mcp && a->opts.subagent) { /* subagents share the parent's connections, each with its own view */
        free(ag->mcp_scope);
        ag->mcp_scope = xstrdup(ag->session_id);
        mcp_open_tool_scope(a->mcp, ag->mcp_scope, a->opts.mcp_seed_scope);
    }
    if (a->mcp && !a->opts.no_tools) mcp_register_tools(a->mcp, ag);
    /* subagents always get the lsp tool; task.enableLsp (off by default) only gates the formatting / diagnostics
     * writethrough on their edits (executor.ts subagentLspWritethroughSettings, omp 3312e428d0) */
    bool lsp_ok = !a->opts.no_tools && project_trusted() && settings_bool("lsp.enabled", true) && (!a->opts.tools || strvec_contains(a->opts.tools, "lsp"));
    if (lsp_ok) {
        if (!a->lsp && a->opts.lsp) a->lsp = a->opts.lsp;
        if (!a->lsp) {
            a->lsp = lsp_manager_new(a->cwd);
            a->owns_lsp = true;
        }
        agent_add_tool(ag, tool_lsp_new(a->env, a->lsp));
        if (!a->opts.subagent || settings_bool("task.enableLsp", false)) {
            a->env->after_write = app_after_write;
            a->env->after_edit = app_after_edit;
        }
    }
    /* checkpoint/rewind: off by default (checkpoint.enabled); top-level sessions or explicit lists; paired */
    if ((!restricted || a->opts.tools) && settings_bool("checkpoint.enabled", false) &&
        (a->opts.tools ? strvec_contains(a->opts.tools, "checkpoint") || strvec_contains(a->opts.tools, "rewind")
                       : !a->opts.subagent))
        add_checkpoint_tools(a, ag);
    /* github: discoverable; only with the gh CLI on PATH and github.enabled (tools/index.ts) */
    if ((!restricted || a->opts.tools) && settings_bool("github.enabled", false) && (!a->opts.tools || strvec_contains(a->opts.tools, "github"))) {
        agent_tool_t *gt = tool_github_new(a->env);
        if (gt) agent_add_tool(ag, gt);
    }
    /* gitlab: discoverable; only with the glab CLI on PATH and gitlab.enabled (tools/registry.ts) */
    if ((!restricted || a->opts.tools) && settings_bool("gitlab.enabled", false) && (!a->opts.tools || strvec_contains(a->opts.tools, "gitlab"))) {
        agent_tool_t *gt = tool_gitlab_new(a->env);
        if (gt) agent_add_tool(ag, gt);
    }
    if ((!restricted || a->opts.tools) && settings_bool("debug.enabled", true) && (!a->opts.tools || strvec_contains(a->opts.tools, "debug"))) {
        if (!a->dap) a->dap = dap_manager_new(a->cwd);
        agent_add_tool(ag, tool_debug_new(a->env, a->dap));
    }
    if (a->opts.subagent && a->opts.subagent_depth >= (int)settings_int("task.maxRecursionDepth", 1))
        agent_remove_tool(ag, "task");
    /* todos are parent-owned bookkeeping, stripped from subagents (task/executor.ts isParentOwnedTool) */
    if (a->opts.subagent) agent_remove_tool(ag, "todo");
    if (!a->opts.no_tools) autolearn_register_tools(a, ag);
    if (!a->opts.no_tools && settings_bool("externalThinking", false) && think_supported(a->model))
        agent_add_tool(ag, tool_think_new());
    /* discoverable (command-mountable) tools added outside tools_register_builtin; MCP tools too */
    for (size_t i = 0; i < ag->all_tools.n; i++) {
        agent_tool_t *t = ag->all_tools.v[i];
        if (str_eq(t->name, "lsp") || str_eq(t->name, "debug") || str_eq(t->name, "github") || str_eq(t->name, "gitlab") || str_eq(t->name, "checkpoint") ||
            str_eq(t->name, "rewind") || str_starts(t->name, "mcp__"))
            t->discoverable = true;
    }
    /* resolve / reject / propose / report_issue: commands while bash is on, top-level otherwise */
    if (!a->opts.no_tools) toolcmd_register_special(ag, a->env);
    tools_finalize(ag, a->opts.tools);
}

/* buildSystemPrompt over live state (session-tools.ts #renderHead): tools, skills, MCP, memory and workspace roots as they
 * are now; nothing is published (see app_render_commit) */
void app_render_base(app_t *a, app_render_t *r) {
    memset(r, 0, sizeof *r);
    think_reconcile(a); /* model / externalThinking changes rebuild the prompt */
    strvec_t names = {0};
    json_t *labels = json_obj();
    json_t *refs = json_obj();
    /* edit's wire name in apply_patch mode (edit/index.ts customWireName) is how prompts reference it */
    if (str_eq(a->env->edit_mode, "apply_patch")) json_set_str(refs, "edit", "apply_patch");
    for (size_t i = 0; i < a->agent->tools.n; i++) {
        strvec_push(&names, a->agent->tools.v[i]->name);
        if (a->agent->tools.v[i]->label) json_set_str(labels, a->agent->tools.v[i]->name, a->agent->tools.v[i]->label);
    }
    char *label = app_model_label(a);
    json_t *mounted = toolcmd_entries(a->agent);
    /* sdk.ts appendParts: memory backend instructions, then auto-learn guidance (driven by the tools present) */
    sb_t gen = SB_INIT;
    char *mem = a->opts.no_tools ? NULL : memory_instructions(a); /* --no-tools: no memory backend */
    char *al = autolearn_instructions(a->agent);
    if (mem) sb_append(&gen, mem);
    if (al) sb_appendf(&gen, "%s%s", gen.len ? "\n\n" : "", al);
    free(mem);
    free(al);
    /* mounted MCP route guidance (a routed tool carries its catalog summary on the route line, no catalog line),
     * then the connected servers' instructions */
    r->routes = toolcmd_mcp_guidance(a->agent, &r->routed);
    r->mcp = scoped_mcp_instructions(a);
    if (r->routes) sb_appendf(&gen, "%s%s", gen.len ? "\n\n" : "", r->routes);
    char *mi = mcp_instructions_render(r->mcp);
    if (mi && *mi) sb_appendf(&gen, "%s%s", gen.len ? "\n\n" : "", mi);
    free(mi);
    char *tc_docs = json_len(mounted) ? toolcmd_prompt_docs(a->agent, &r->routed) : xstrdup("");
    strvec_t roots = {0};
    if (a->session) roots = session_additional_dirs(a->session);
    /* model-instructions follow the model the session chose: a retry fallback keeps its primary's, so the hop reuses
     * the rendered prompt and its cache */
    const ai_model_t *im = app_retry_fallback_primary(a);
    if (!im) im = a->model;
    sysprompt_opts_t so = {.cwd = a->cwd,
                           .additional_roots = &roots,
                           .model_name = label,
                           .tool_names = &names,
                           .disc = &a->disc,
                           .custom_prompt = a->sys_custom,
                           .append_prompt = a->sys_append,
                           .custom_prompt_file = a->opts.system_prompt_file,
                           .append_prompt_file = a->opts.append_system_prompt_file,
                           .template_file = a->opts.subagent ? NULL : a->opts.system_prompt_template_file,
                           .prompt_files = a->prompt_files,
                           .model_key = a->model ? label : NULL,
                           .instruction_model = im,
                           .subagent = a->opts.subagent,
                           .print_mode = a->opts.print_mode,
                           .no_memory = a->opts.no_memory,
                           .tool_labels = labels,
                           .mounted_commands = mounted,
                           .tool_command_docs = tc_docs,
                           .auto_qa = !a->opts.tools && !a->opts.no_tools && toolcmd_autoqa_enabled(),
                           .tool_refs = refs,
                           .delegation_bias = model_delegation_bias(a->model),
                           .irc_enabled = !a->opts.tools && !a->opts.no_tools && agent_find_tool(a->agent, "task") != NULL &&
                                          agents_irc_enabled(a->env->subagent_depth),
                           .generated_append = sb_cstr(&gen),
                           .tui_transcript = a->opts.has_ui && !a->opts.subagent,
                           .no_mcp_servers = a->agent->mcp_servers && !json_len(a->agent->mcp_servers)};
    r->blocks = build_system_prompt(&so);
    strvec_free(&roots);
    sb_free(&gen);
    json_free(labels);
    json_free(refs);
    json_free(mounted);
    /* toolCommandCatalogNames: the mounted commands count as delivered when block 0 carries the tool-command docs */
    const char *b0 = json_sv(json_at(r->blocks, 0));
    r->catalog_delivered = !a->sys_custom && !a->opts.system_prompt_file && b0 && *tc_docs && strstr(b0, tc_docs);
    free(tc_docs);
    free(label);
    strvec_free(&names);
}

/* a fold publishes what its render declared: the notice baselines (skills, MCP instructions and routes, mounted
 * tool commands) follow only what the model was actually shown */
void app_render_commit(app_t *a, const app_render_t *r) {
    json_free(a->mcp_committed);
    a->mcp_committed = json_clone(r->mcp);
    free(a->mcp_routes_committed);
    a->mcp_routes_committed = r->routes ? xstrdup(r->routes) : NULL;
    strvec_free(&a->mcp_routed_committed);
    for (size_t i = 0; i < r->routed.n; i++) strvec_push(&a->mcp_routed_committed, r->routed.v[i]);
    discovery_copy_skills(&a->prompt_skills, &a->disc);
    xdnotice_base_rebuilt(a, r->catalog_delivered);
}

void app_render_free(app_render_t *r) {
    json_free(r->blocks);
    json_free(r->mcp);
    free(r->routes);
    strvec_free(&r->routed);
    memset(r, 0, sizeof *r);
}

void app_rebuild_system_prompt(app_t *a) { head_propose(a); }

#define MCP_INSTRUCTIONS_NOTICE_TYPE "mcp-instructions-notice"

json_t *app_take_mcp_instructions_notice(app_t *a) {
    if (!a->mcp_committed) return NULL;
    json_t *known = json_clone(a->mcp_committed), *m;
    pthread_mutex_lock(&a->agent->mu);
    json_arr_foreach(a->agent->messages, i, m) {
        if (!str_eq(json_get_str(m, "customType"), MCP_INSTRUCTIONS_NOTICE_TYPE)) continue;
        const json_t *d = json_get_obj(m, "details");
        if (!json_is_arr(json_get(d, "announced")) || !json_is_arr(json_get(d, "removed"))) continue;
        const json_t *e;
        json_arr_foreach(json_get(d, "announced"), k, e) {
            const char *srv = json_get_str(e, "server"), *ins = json_get_str(e, "instructions");
            if (srv && ins) json_set_str(known, srv, ins);
        }
        json_arr_foreach(json_get(d, "removed"), k, e) if (json_is_str(e)) json_del(known, json_sv(e));
    }
    pthread_mutex_unlock(&a->agent->mu);
    json_t *live = scoped_mcp_instructions(a);
    json_t *announced = json_arr(), *removed = json_arr();
    const char *k;
    json_t *v;
    json_obj_foreach(live, i, k, v) {
        if (str_eq(json_get_str(known, k), json_sv(v))) continue;
        json_t *e = json_obj();
        json_set_str(e, "server", k);
        json_set_str(e, "instructions", json_sv(v));
        json_push(announced, e);
    }
    json_obj_foreach(known, i, k, v) if (!json_get(live, k)) json_push_str(removed, k);
    json_free(known);
    json_free(live);
    if (!json_len(announced) && !json_len(removed)) {
        json_free(announced);
        json_free(removed);
        return NULL;
    }
    json_t *ctx = json_obj();
    json_set(ctx, "announced", json_clone(announced));
    json_set(ctx, "removed", json_clone(removed));
    char *content = prompt_render("coding-agent/prompts/system/mcp-instructions-notice.md", ctx);
    json_free(ctx);
    json_t *msg = msg_developer_text(content ? content : "");
    free(content);
    json_set_str(msg, "attribution", "agent");
    json_set_str(msg, "customType", MCP_INSTRUCTIONS_NOTICE_TYPE);
    json_set_bool(msg, "display", false);
    json_t *details = json_obj();
    json_set(details, "announced", announced);
    json_set(details, "removed", removed);
    json_set(msg, "details", details);
    return msg;
}

static void record_initial_model_change(app_t *a, const char *role) {
    char *label = app_model_label(a);
    session_append_model_change(a->session, label, NULL);
    if (role && strcmp(role, "default") != 0) session_append_model_change(a->session, label, role);
    free(label);
}

/* the agent's messages as `m` reads them (SessionProviderBoundary.buildDisplaySessionContext(model)) */
static void build_context_for_model(app_t *a, const ai_model_t *m, session_context_t *sc) {
    session_build_context_as(a->session, m ? m->provider : NULL, m ? m->api : NULL, sc);
}

/* restoreSessionModel: the first restorable selector (getRestorableSessionModels: the last model_change role's model,
 * then the default role's) that names a registered model with credentials; *level is that selector's thinking suffix */
static const ai_model_t *restore_session_model(const session_context_t *sc, const char **level) {
    *level = NULL;
    for (size_t i = 0; i < sc->restore_models.n; i++) {
        const ai_model_t *m = mr_session_selector(sc->restore_models.v[i], level);
        if (m) return m;
    }
    return NULL;
}

/* capEffortCeilingAtParent: a subagent never thinks harder than its spawner did (omp 2a37f428c5); on a model whose
 * lowest effort is above that, the cap is the floor, so the child runs as low as its model allows */
ai_effort_t app_cap_effort(const app_t *a, const ai_model_t *m, ai_effort_t e) {
    ai_effort_t cap = (ai_effort_t)a->effort_ceiling;
    if (a->effort_ceiling < 0 || e == EFFORT_OFF || (e == EFFORT_PERSISTENT && !m)) return e;
    if (m && m->reasoning) {
        e = model_clamp_effort(m, e);
        cap = model_clamp_effort(m, cap);
    }
    return e <= cap ? e : cap;
}

void app_set_thinking_within_ceiling(app_t *a, ai_effort_t e) { app_set_thinking(a, app_cap_effort(a, a->model, e)); }

void app_enforce_effort_ceiling(app_t *a) {
    if (!a->auto_thinking && app_cap_effort(a, a->model, a->thinking) != a->thinking) app_set_thinking_within_ceiling(a, a->thinking);
}

/* auto thinking's provisional level before the first classified turn */
static ai_effort_t provisional_thinking(const app_t *a) {
    ai_effort_t e;
    return autothink_provisional(a->model, &e) ? app_cap_effort(a, a->model, e) : EFFORT_OFF;
}

/* restoreThinkingLevel: "auto" restores auto thinking (provisional, unresolved), a level name pins it */
static void restore_thinking_selector(app_t *a, const char *level) {
    ai_effort_t e;
    if (str_eq(level, "auto")) {
        a->auto_thinking = true;
        a->auto_resolved = -1;
        a->thinking = provisional_thinking(a);
        a->agent->thinking = a->thinking;
    } else if (level && effort_parse(level, &e) == 0) {
        a->auto_thinking = false;
        a->auto_resolved = -1;
        a->thinking = e; /* as saved: a level the user picked above a subagent's ceiling survives a revive */
        a->agent->thinking = e;
    }
}

/* `switching`: AgentSession.switchSession, where a path with no saved thinking choice takes the configured default */
static void load_session_into_agent_as(app_t *a, bool switching) {
    xdnotice_reset_announced(a); /* the replaced transcript's notices no longer apply */
    session_context_t sc;
    build_context_for_model(a, a->model, &sc);
    const char *restored_level = NULL;
    const ai_model_t *restored = !a->opts.model ? restore_session_model(&sc, &restored_level) : NULL;
    if (restored && restored != a->model &&
        !str_eq(session_readable_compaction(a->session, a->model ? a->model->provider : NULL, a->model ? a->model->api : NULL),
                session_readable_compaction(a->session, restored->provider, restored->api))) {
        /* the first build was read by the departing model; rebuild it for the one this session adopts */
        session_context_t again;
        build_context_for_model(a, restored, &again);
        json_free(sc.messages);
        sc.messages = again.messages;
        again.messages = NULL;
        session_context_free(&again);
    }
    agent_replace_messages(a->agent, sc.messages);
    sc.messages = NULL;
    if (restored) {
        a->model = restored;
        agent_set_model(a->agent, restored);
    }
    /* restoreServiceTiers: the session's latest service_tier_change, else the configured tier.* settings */
    ai_service_tiers_t tiers;
    if (sc.has_service_tier) modelctl_tiers_from_json(sc.service_tier, &tiers);
    else modelctl_tiers_from_settings(&tiers);
    app_restore_service_tiers(a, &tiers);
    /* pickInitialThinkingLevel: the session's saved thinking choice, else (startup) the restored selector's `:level`;
     * switchSession takes the configured default instead */
    if (!a->opts.thinking) {
        if (sc.thinking) restore_thinking_selector(a, str_eq(sc.thinking_configured, "auto") ? "auto" : sc.thinking);
        else if (switching) restore_thinking_selector(a, settings_str("defaultThinkingLevel", "high"));
        else if (restored && restored_level) restore_thinking_selector(a, restored_level);
    }
    settle_persistent(a);
    session_context_free(&sc);
}

static void load_session_into_agent(app_t *a) { load_session_into_agent_as(a, false); }

/* a history rewrite (compaction, shake, pruning): the history the head's cache covered is gone, so held drift folds now */
void app_reload_context(app_t *a) {
    load_session_into_agent(a);
    head_force(a);
}

void app_refresh_skills_and_commands(app_t *a) {
    if (!a->opts.no_skills) {
        discovery_t fresh = {0};
        discover_all(a->cwd, &fresh, true, false, true);
        discovery_add_explicit_skills(&fresh, &a->skill_paths); /* a reload keeps the --skill ones */
        if (a->skill_allow) discovery_keep_skills(&fresh, a->skill_allow);
        autolearn_adopt_skills(a, &fresh);
        discovery_free(&fresh);
    }
    if (!a->opts.subagent) {
        commands_free(&a->file_cmds);
        commands_load(a->cwd, &a->file_cmds);
    }
    app_rebuild_system_prompt(a);
    /* the command-metadata notification: RPC/ACP re-advertise the command palette */
    if (a->commands_changed) a->commands_changed(a->commands_changed_ud);
}

/* runtime.reloadPlugins: the task agents (refreshAgentDiscovery, where the host republishes them), skills and file
 * commands */
static void reload_plugins(app_t *a) {
    if (a->reload_task_agents) tool_task_refresh(a->agent, a->env);
    app_refresh_skills_and_commands(a);
}

bool app_reload(app_t *a, bool keep) {
    /* a subagent reloads only its own skills and commands, never the host's plugins */
    return head_reload(a, a->opts.subagent ? app_refresh_skills_and_commands : reload_plugins, !keep);
}

/* reloadSubagents: every live session below `a`, one at a time */
typedef struct {
    bool keep;
    app_reload_tree_t *r;
} tree_ud_t;

static void reload_descendant(app_t *sub, const char *id, void *ud) {
    tree_ud_t *t = ud;
    (void)id;
    if (app_reload(sub, t->keep)) t->r->changed++;
    t->r->reloaded++;
}

void app_reload_subagents(app_t *a, bool keep, app_reload_tree_t *out) {
    memset(out, 0, sizeof *out);
    tree_ud_t t = {keep, out};
    agents_each_descendant(a, reload_descendant, &t);
}


static bool app_env_plan_mode(tool_env_t *env) { return env && env->session && ((app_t *)env->session)->plan_mode; }

app_t *app_create(const app_opts_t *o, char **err) {
    *err = NULL;
    ai_providers_init();
    catalog_init();
    auth_init();
    catalog_discover_local(false); /* implicit local servers (ollama, llama.cpp, LM Studio); once per process */
    if (auth_has_credentials("kiro")) kiro_discover(false); /* Kiro's roster is per credential (2 h cache) */
    app_t *a = xcalloc(1, sizeof(*a));
    pthread_mutex_init(&a->mu, NULL);
    pthread_mutex_init(&a->tier_mu, NULL);
    pthread_mutex_init(&a->images_mu, NULL);
    app_slow_hooks_init(a);
    a->opts = *o;
    a->text_sink = o->subagent ? TEXT_SINK_BUFFERED : TEXT_SINK_COMMITTED; /* a subagent's text reaches no sink until
                                                                              the run settles */
    if (o->service_tier && !ai_service_tier_intern(o->service_tier) && !str_eq(o->service_tier, "none")) {
        *err = xasprintf("Invalid --service-tier value: \"%s\". Expected one of: none, auto, default, flex, scale, priority, ultrafast.",
                         o->service_tier);
        app_free(a);
        return NULL;
    }
    if (!o->subagent) {
        modelctl_apply_context_policy();
        modelctl_watch_settings();
        /* prompt-cache warmer for the main agent loop */
        a->warmer = cachewarm_new(a, "idle");
        settings_on_change(warm_settings_changed, a);
    } else {
        /* task subagents bridge their long tool waits but never warm after they settle; the user's "off" still wins */
        a->warmer = cachewarm_new(a, "streaming");
        settings_on_change(warm_settings_changed, a);
    }
    a->cwd = o->cwd ? path_abs(o->cwd, NULL) : get_cwd();
    a->sys_custom = o->system_prompt ? xstrdup(o->system_prompt) : NULL;
    a->sys_append = o->append_system_prompt ? xstrdup(o->append_system_prompt) : NULL;
    a->prompt_files = json_obj();
    /* model */
    ai_effort_t eff = EFFORT_OFF;
    bool has_eff = false;
    /* main.ts splitCliModelSpeed: `--model opus:fast` runs the model's family at that speed (a literal id wins) */
    ai_model_speed_t speed = AI_SPEED_NONE;
    char *model_sel = NULL;
    if (o->model) {
        if (o->subagent) model_sel = xstrdup(o->model);
        else {
            size_t nm = catalog_count();
            const ai_model_t **all = xcalloc(nm + 1, sizeof *all);
            for (size_t i = 0; i < nm; i++) all[i] = catalog_at(i);
            model_sel = ai_split_cli_model_speed(o->model, all, nm, &speed);
            free(all);
        }
        char *pat = o->provider && !strchr(model_sel, '/') ? xasprintf("%s/%s", o->provider, model_sel) : xstrdup(model_sel);
        a->model = app_resolve_model_pattern(pat, &eff, &has_eff);
        free(pat);
        if (!a->model) {
            bool known = !o->provider;
            for (size_t i = 0; i < catalog_count() && !known; i++) known = !strcasecmp(catalog_at(i)->provider, o->provider);
            size_t pl = o->provider ? strlen(o->provider) : 0;
            bool named = !pl || (!strncasecmp(o->model, o->provider, pl) && o->model[pl] == '/');
            *err = known ? xasprintf("Model \"%s%s%s\" not found\n\nRun `omc models find <pattern>` to search, or `omc models` to list all.",
                                     named ? "" : o->provider, named ? "" : "/", o->model)
                         : xasprintf("Unknown provider \"%s\". Run \"omc models\" to see available providers/models.", o->provider);
            free(model_sel);
            app_free(a);
            return NULL;
        }
        char *speed_err = speed ? ai_model_speed_error(a->model, speed) : NULL;
        if (speed_err) {
            *err = speed_err;
            free(model_sel);
            app_free(a);
            return NULL;
        }
    } else if (o->provider) {
        const char *dm = catalog_provider_default_model(o->provider);
        a->model = dm ? catalog_find(o->provider, dm) : NULL;
        if (!a->model) {
            for (size_t i = 0; i < catalog_count() && !a->model; i++)
                if (!strcmp(catalog_at(i)->provider, o->provider)) a->model = catalog_at(i);
        }
    }
    if (o->api_key && o->api_key_provider && a->model && strcmp(a->model->provider, o->api_key_provider)) {
        /* createAcpSessionFactory bindApiKey: never copy one CLI key to a second provider (omp b0d9551f7d) */
        *err = xasprintf("--api-key is bound to %s, not %s", o->api_key_provider, a->model->provider);
        app_free(a);
        return NULL;
    }
    if (o->api_key && (a->model || o->provider)) auth_set_runtime_key(a->model ? a->model->provider : o->provider, o->api_key);
    a->auto_resolved = -1;
    a->effort_ceiling = -1;
    if (o->thinking) {
        if (!strcmp(o->thinking, "auto")) a->auto_thinking = true;
        else if (effort_parse(o->thinking, &eff) != 0) {
            *err = xasprintf("Invalid thinking level: %s", o->thinking);
            app_free(a);
            return NULL;
        }
        has_eff = true;
    }
    /* the --model default role takes only the selector's or --thinking's level; a scope entry's seeds the session */
    bool role_eff = has_eff;
    ai_effort_t role_effort = eff;
    bool role_auto = a->auto_thinking;
    if (!has_eff && !a->auto_thinking && o->scope_thinking) {
        if (!strcmp(o->scope_thinking, "auto")) a->auto_thinking = true;
        else if (effort_parse(o->scope_thinking, &eff) == 0) has_eff = true;
    }
    /* newSessionThinkingLevel: a configured auto or persistent is the user's explicit choice; otherwise the model's own
     * default level (Claude 5.6: medium) wins over the configured default, once the model is known */
    bool model_default_level = false;
    if (!has_eff && !a->auto_thinking) {
        const char *dl = settings_str("defaultThinkingLevel", "high");
        if (str_eq(dl, "auto")) a->auto_thinking = true;
        else effort_parse(dl, &eff);
        model_default_level = !a->auto_thinking && !str_eq(dl, "persistent");
    }
    a->thinking = eff;
    /* main.ts overrideModelRoles: `--model` is the session's default role (roles that inherit it, like smol, follow), with
     * the effort it starts at; ephemeral, never persisted */
    /* resolveCliModel configuredRole: `--model pi/<role>` / `@<role>` / a bare configured role name */
    char *cli_role = NULL;
    if (o->model && a->model && !o->subagent && !o->provider) {
        cli_role = mr_explicit_role(model_sel);
        if (!cli_role) {
            char *base = NULL;
            mr_split_level(model_sel, -1, true, &base);
            if (base && !strchr(base, '/') && mr_role_get(base)) cli_role = xstrdup(base);
            free(base);
        }
    }
    if (o->model && a->model && !o->subagent) {
        char *key = mr_model_key(a->model);
        char *val = role_eff && !role_auto ? mr_selector_with_level(key, effort_name(role_effort)) : xstrdup(key);
        settings_set_runtime_quiet("modelRoles.default", json_str_own(val));
        free(key);
    }
    free(model_sel);
    a->guards = guards_new();
    /* environment & discovery */
    a->env = tool_env_new(a->cwd);
    a->env->jobs = jobs_new();
    jobs_set_notify(a->env->jobs, app_job_settled, a);
    a->env->settings = settings_effective();
    a->env->subagent_depth = o->subagent_depth;
    a->env->session = a;
    app_bind_image_attachments(a); /* attachment://N */
    if (!o->subagent) agents_register_main(a);
    postmortem_register_app(a);
    a->env->run_subagent = app_run_subagent;
    a->env->plan_mode_active = app_env_plan_mode;
    a->env->prompt_cache_ttl_ms = app_prompt_cache_ttl;
    a->env->judge = app_tool_judge;
    a->env->side_usage = app_tool_side_usage;
    a->env->active_model = app_tool_active_model;
    a->env->session_ident = app_tool_session_ident;
    a->evalhost = evalhost_new(a);
    a->env->eval_bridge = app_eval_bridge;
    a->env->media_availability = app_media_availability;
    if (o->skill_paths)
        for (size_t i = 0; i < o->skill_paths->n; i++) strvec_push(&a->skill_paths, o->skill_paths->v[i]);
    discover_all(a->cwd, &a->disc, o->no_context_files, o->no_skills, o->no_rules);
    discovery_add_explicit_skills(&a->disc, &a->skill_paths); /* --skill loads under --no-skills too */
    if (!o->subagent) { /* discoverSlashCommands / discoverPromptTemplates (top-level sessions take user input) */
        commands_load(a->cwd, &a->file_cmds);
        prompt_templates_load(a->cwd, &a->prompt_tpls);
    }
    a->env->disc = &a->disc;
    discovery_copy_skills(&a->prompt_skills, &a->disc);
    if (!o->subagent) a->env->rediscover_skills = autolearn_rediscover_skills; /* a subagent's list is fixed */
    a->ttsr = ttsr_new(&a->disc);
    app_mcp_elicit_install();
    if (o->mcp) {
        a->mcp = o->mcp;
    } else if (!o->no_mcp && !o->no_tools && settings_bool("mcp.enabled", true)) {
        json_t *cfg = mcp_discover_config(a->cwd);
        if (json_len(cfg)) {
            a->mcp = mcp_manager_new();
            a->owns_mcp = true;
            mcp_set_tool_cache(a->mcp, true); /* sdk.ts: MCPManager(cwd, new MCPToolCache(storage)) */
            mcp_connect_all(a->mcp, cfg, mcp_startup_timeout_ms());
        }
        json_free(cfg);
    }
    /* session */
    if (o->session_file) {
        a->session = session_create_file(a->cwd, o->session_file);
    } else if (o->no_session) {
        a->session = session_in_memory(a->cwd);
        if (o->session_id) session_set_id(a->session, o->session_id);
    } else if (o->resume) {
        char *path = session_resolve(o->resume, a->cwd);
        if (!path) {
            *err = xasprintf("Session not found: %s", o->resume);
            free(cli_role);
            app_free(a);
            return NULL;
        }
        a->session = session_open(path, err);
        free(path);
        if (!a->session) {
            free(cli_role);
            app_free(a);
            return NULL;
        }
    } else if (o->fork) {
        char *path = session_resolve(o->fork, a->cwd);
        session_t *src = path ? session_open(path, err) : NULL;
        free(path);
        if (!src) {
            if (!*err) *err = xasprintf("Session not found: %s", o->fork);
            free(cli_role);
            app_free(a);
            return NULL;
        }
        a->session = session_fork_id(src, NULL, o->session_dir, o->session_id, "fork");
        session_free(src);
    } else if (o->continue_recent) {
        a->session = session_continue_recent(a->cwd, o->session_dir);
        if (!a->session) a->session = session_create(a->cwd, o->session_dir);
    } else {
        a->session = session_create(a->cwd, o->session_dir);
        if (o->session_id) session_set_id(a->session, o->session_id);
    }
    if (!a->model) {
        session_context_t sc;
        session_build_context(a->session, &sc);
        const char *lv = NULL;
        a->model = restore_session_model(&sc, &lv); /* sdk.ts restoreSessionModel */
        session_context_free(&sc);
    }
    /* workspace roots: --add-dir / workspace.additionalDirectories (a subagent: its parent's), merged with the
     * ones the session header restored (sdk.ts configuredDirs) */
    {
        strvec_t conf = {0};
        if (o->add_dirs) {
            for (size_t i = 0; i < o->add_dirs->n; i++) strvec_push(&conf, o->add_dirs->v[i]);
        } else {
            json_t *x;
            json_arr_foreach(settings_get("workspace.additionalDirectories"), i, x) if (json_is_str(x)) strvec_push(&conf, json_sv(x));
        }
        if (conf.n) {
            strvec_t merged = session_additional_dirs(a->session);
            for (size_t i = 0; i < conf.n; i++)
                if (!strvec_contains(&merged, conf.v[i])) strvec_push(&merged, conf.v[i]);
            session_set_additional_dirs(a->session, &merged);
            strvec_free(&merged);
        }
        strvec_free(&conf);
    }
    if (!a->model) a->model = app_default_model();
    if (model_default_level && a->model && a->model->thinking) {
        ai_effort_t d;
        const char *md = json_get_str(a->model->thinking, "defaultLevel");
        if (md && effort_parse(md, &d) == 0) a->thinking = d;
    }
    if (a->model && !a->auto_thinking) a->thinking = model_resolve_off(a->model, a->thinking); /* resolveConfiguredThinkingLevel */
    if (!a->model && !o->allow_no_model) {
        *err = xstrdup("No model available. Set an API key (e.g. ANTHROPIC_API_KEY or OPENAI_API_KEY), run `omc login`, "
                       "or pass --model provider/id with --api-key.");
        free(cli_role);
        app_free(a);
        return NULL;
    }
    if (!o->subagent) app_bind_artifacts(a, NULL);
    app_bind_local(a);
    a->memory = memory_rt_new();
    if (!o->subagent) a->autolearn = autolearn_new(a);
    a->persist = persist_new(!o->subagent);
    if (a->auto_thinking) a->thinking = provisional_thinking(a); /* keep auto pending until the first turn while exposing a valid wire effort */
    install_agent(a);
    modelctl_tiers_from_settings(&a->tiers);
    bool resumed = json_len(a->session->entries) > 0;
    if (resumed && !o->subagent && (o->resume || o->continue_recent || o->fork)) {
        /* main.ts: a resumed branch that ended mid-tool-call says so, from the entries as the last process left them */
        json_t *path = session_current_path(a->session);
        size_t n = json_len(path);
        json_t **ents = n ? xcalloc(n, sizeof *ents) : NULL;
        for (size_t i = 0; i < n; i++) ents[i] = json_at(path, i);
        a->resume_warning = restore_describe_pending(ents, n);
        free(ents);
        json_free(path);
    }
    if (resumed) app_recover_exited_turn(a);
    if (resumed) load_session_into_agent(a);
    if (resumed && !o->subagent) app_note_folder(a);
    /* sdk.ts recordInitialModelChange: an explicit model (or role) on a resumed session is recorded as the default
     * entry, then its role's own entry so retry chain lookup prefers that role's chain while resume still restores
     * this model as the default */
    if (resumed && a->model && o->model && !o->subagent && a->session->persist) record_initial_model_change(a, cli_role);
    /* sdk.ts initial service tiers: a resolver (subagent tier.subagent) or --service-tier overrides the session's /
     * configured map and is persisted */
    bool persist_tiers = o->service_tier || o->service_tiers || speed;
    if (o->service_tiers) app_restore_service_tiers(a, o->service_tiers);
    if (o->service_tier) {
        ai_service_tiers_t t = a->tiers;
        t.openai = ai_service_tier_intern(o->service_tier);
        app_restore_service_tiers(a, &t);
    }
    if (speed && a->model) { /* sdk.ts options.modelSpeed: the startup model's family tier, `std` clearing it */
        const char *family = ai_service_tier_family(a->model), *tier = ai_model_speed_tier(speed);
        if (family && ai_realizes_service_tier_setting(tier, a->model)) {
            ai_service_tiers_t t = a->tiers;
            const char **slot = str_eq(family, "openai") ? &t.openai : str_eq(family, "anthropic") ? &t.anthropic : &t.google;
            *slot = tier ? ai_service_tier_intern(tier) : NULL;
            app_restore_service_tiers(a, &t);
        } else {
            LOGW("Startup model cannot run the requested speed; keeping its configured tier: %s/%s %s", a->model->provider,
                 a->model->id, ai_model_speed_name(speed));
        }
    }
    if (resumed && persist_tiers) app_append_service_tier_entry(a);
    if (!o->subagent) app_goal_restore(a);
    if (resumed) head_restart(a); /* a resumed transcript keeps the head it was sent with while its cache may be warm */
    else app_rebuild_system_prompt(a);
    xdnotice_init(a);
    if (!json_len(a->session->entries) && a->session->persist && a->model) {
        char *label = app_model_label(a);
        record_initial_model_change(a, cli_role);
        /* `auto` is not written before the first turn resolves (sdk.ts) */
        if (!a->auto_thinking) session_append_thinking_change(a->session, effort_name(a->thinking));
        if (persist_tiers || !modelctl_tiers_empty(&a->tiers)) app_append_service_tier_entry(a);
        free(label);
    }
    free(cli_role);
    a->title_done = a->session->title != NULL;
    if (settings_bool("advisor.enabled", false) && !o->subagent) app_set_advisor(a, true);
    if (!o->subagent) {
        a->prewalk = prewalk_new();
        prewalk_startup(a, o->prewalk, o->prewalk_into, o->resume || o->continue_recent);
    }
    memory_start(a);
    return a;
}

void app_free(app_t *a) {
    if (!a) return;
    /* dispose: the exit is recorded before teardown (a turn the process shutdown cut off records a process exit) */
    app_record_session_exit(a, a->exit_cutoff ? "exit" : "dispose");
    if (!a->opts.subagent) postmortem_cut_off_children(a);
    postmortem_unregister_app(a);
    json_free(a->rewind_graveyard);
    free(a->expand_error);
    a->expand_error = NULL;
    free(a->oauth_pin);
    a->oauth_pin = NULL;
    xdnotice_free(a);
    head_free(a);
    json_free(a->queue_snapshot);
    a->queue_snapshot = NULL;
    if (a->warmer) {
        settings_off_change(warm_settings_changed, a);
        cachewarm_stop(a->warmer); /* stop a refresh before the session state it reads goes away */
        app_flush_warm_usage(a);
        cachewarm_free(a->warmer);
        a->warmer = NULL;
    }
    if (a->agent) anthropic_keepalive_stop(a->agent->session_id, NULL); /* the closed session's touches end */
    agents_unregister(a);
    cmp_cancel_speculation(a); /* join a background speculative compaction */
    autolearn_free(a->autolearn); /* abort a private capture before the session it reads goes away */
    a->autolearn = NULL;
    prewalk_close(a);
    memory_rt_free(a->memory);   /* cancel + join the memory startup pipeline */
    a->memory = NULL;
    evalhost_shutdown(a->evalhost); /* cancel completions / judge batches before their jobs are joined */
    /* the `&` processes the session's bash calls left behind, while running jobs still own theirs (omp db0979e973) */
    leftovers_reap(a);
    if (a->env && a->env->jobs) {
        /* join background jobs (task runs, auto-backgrounded commands) before their session state goes away */
        jobs_set_notify(a->env->jobs, NULL, NULL);
        jobs_free(a->env->jobs);
        a->env->jobs = NULL;
    }
    agents_release_children(a);
    agent_free(a->agent); /* the eval tool's bridge workers finish here */
    reqmon_free(a->requests);
    a->requests = NULL;
    evalhost_free(a->evalhost);
    session_free(a->session);
    tool_env_free(a->env);
    ttsr_free(a->ttsr);
    if (a->owns_mcp) mcp_manager_free(a->mcp);
    if (a->owns_lsp) lsp_manager_free(a->lsp);
    dap_manager_free(a->dap);
    discovery_free(&a->disc);
    discovery_free(&a->prompt_skills);
    autolearn_free_skill_graveyard(a);
    strvec_free(&a->skill_paths);
    json_free(a->side_usage);
    commands_free(&a->file_cmds);
    prompt_templates_free(&a->prompt_tpls);
    free(a->cwd);
    free(a->fork_key);
    free(a->fork_key_session);
    free(a->fork_key_shape);
    free(a->sys_custom);
    free(a->sys_append);
    json_free(a->prompt_files);
    free(a->cost_refusal);
    free(a->cache_retention_setting);
    free(a->demoted_omitted_for);
    free(a->refusal_retried_model);
    free(a->demoted_restored_for);
    strvec_free(&a->demoted_refused_models);
    strvec_free(&a->fit_rejections);
    free(a->fixed_dead_end_session);
    json_free(a->skill_allow);
    free(a->failed_spec_key);
    free(a->failed_compaction_key);
    free(a->plan_file);
    free(a->plan_prev_identity);
    free(a->plan_reference_path);
    free(a->fallback.role);
    free(a->fallback.original);
    json_free(a->mcp_committed);
    free(a->mcp_routes_committed);
    strvec_free(&a->mcp_routed_committed);
    strvec_free(&a->retry_notes);
    strvec_free(&a->leftover_reported);
    strvec_free(&a->refusal_walk);
    strvec_free(&a->fallback_walk);
    free(a->model_role);
    free(a->checkpoint_entry);
    free(a->resume_warning);
    free(a->pending_rewind);
    advisor_free(a->advisor);
    goal_free(a->goal);
    guards_free(a->guards);
    title_free(a);
    json_free(a->forced_choice);
    dcr_free(a->dcr);
    persist_free(a->persist);
    dcr_free(a->dcr_side);
    json_free(a->job_batch);
    json_free(a->fast_disabled);
    json_free(a->tier_refused);
    free(a->slow_lane);
    pthread_mutex_destroy(&a->tier_mu);
    json_free(a->image_evictions);
    pthread_mutex_destroy(&a->images_mu);
    strvec_free(&a->provider_states);
    pthread_mutex_destroy(&a->mu);
    free(a);
}

int app_set_model(app_t *a, const char *pattern, char **err) {
    ai_effort_t e;
    bool has_e;
    const ai_model_t *m = app_resolve_model_pattern(pattern, &e, &has_e);
    if (!m) {
        *err = xasprintf("Unknown model: %s", pattern);
        return -1;
    }
    app_apply_model(a, m, has_e, e);
    return 0;
}

void app_use_model(app_t *a, const ai_model_t *m) { app_apply_model(a, m, false, EFFORT_OFF); }

static void apply_model_role(app_t *a, const ai_model_t *m, bool has_e, ai_effort_t e, const char *role);
static void reapply_thinking(app_t *a, const ai_model_t *prev);

void app_use_model_role(app_t *a, const ai_model_t *m, const char *role) { apply_model_role(a, m, false, EFFORT_OFF, role); }

void app_apply_model(app_t *a, const ai_model_t *m, bool has_e, ai_effort_t e) { apply_model_role(a, m, has_e, e, NULL); }

static void apply_model_role(app_t *a, const ai_model_t *m, bool has_e, ai_effort_t e, const char *role) {
    const ai_model_t *prev_model = a->model;
    const char *prev_wire = app_wire_thinking(a);
    a->model = m;
    agent_set_model(a->agent, m);
    a->fallback.active = false; /* an explicit model change clears fallback ownership */
    prewalk_release_handoff(a);
    free(a->model_role);
    a->model_role = NULL;
    char *uk = mr_model_key(m);
    mr_usage_record(uk);
    free(uk);
    char *label = app_model_label(a);
    session_append_model_change(a->session, label, role);
    free(label);
    if (has_e) app_set_thinking(a, e);
    else reapply_thinking(a, prev_model); /* setModel: #reapplyThinkingLevel(the model's default as the fallback) */
    app_rebuild_system_prompt(a);
    app_model_state_changed(a, prev_model, prev_wire);
}

void app_set_thinking(app_t *a, ai_effort_t e) {
    if (e == EFFORT_PERSISTENT && a->model) e = model_clamp_effort(a->model, e); /* never invent the opt-in mode */
    e = model_resolve_off(a->model, e);
    const char *prev_wire = app_wire_thinking(a);
    bool was_auto = a->auto_thinking;
    a->auto_thinking = false;
    a->auto_resolved = -1;
    a->thinking = e;
    a->agent->thinking = e;
    session_append_thinking_change(a->session, effort_name(e));
    if (was_auto && str_eq(prev_wire, app_wire_thinking(a)) && a->session_event) {
        /* leaving auto is a change even when the effort stays (model-controls.ts isChanging) */
        json_t *ev = json_obj();
        json_set_str(ev, "type", "thinking_level_changed");
        if (app_wire_thinking(a)) json_set_str(ev, "thinkingLevel", app_wire_thinking(a));
        app_emit(a, ev);
    } else app_model_state_changed(a, a->model, prev_wire);
}

void app_set_thinking_auto(app_t *a) {
    ai_effort_t prov = provisional_thinking(a);
    bool was = a->auto_thinking;
    ai_effort_t prev = a->thinking;
    a->auto_thinking = true;
    a->auto_resolved = -1;
    a->thinking = prov;
    a->agent->thinking = prov;
    if (!was || prev != prov) {
        session_append_thinking_change_ex(a->session, a->model && a->model->reasoning ? effort_name(prov) : NULL, "auto");
        json_t *ev = json_obj();
        json_set_str(ev, "type", "thinking_level_changed");
        if (app_wire_thinking(a)) json_set_str(ev, "thinkingLevel", app_wire_thinking(a));
        json_set_str(ev, "configured", "auto");
        app_emit(a, ev);
    }
}

void app_cycle_thinking(app_t *a) {
    /* getAvailableEffortSelectors order: off (where the model can stop thinking), auto, then the supported efforts */
    bool off = model_can_turn_thinking_off(a->model);
    if (a->auto_thinking) {
        ai_effort_t e = EFFORT_MINIMAL;
        while (e <= EFFORT_PERSISTENT && !model_supports_effort(a->model, e)) e++;
        app_set_thinking(a, e > EFFORT_PERSISTENT ? EFFORT_OFF : e);
        return;
    }
    if (a->thinking == EFFORT_OFF) {
        app_set_thinking_auto(a);
        return;
    }
    for (int e = (int)a->thinking + 1; e <= EFFORT_PERSISTENT; e++)
        if (model_supports_effort(a->model, (ai_effort_t)e)) {
            app_set_thinking(a, (ai_effort_t)e);
            return;
        }
    if (off) app_set_thinking(a, EFFORT_OFF); /* past the last effort the cycle wraps to its first selector */
    else app_set_thinking_auto(a);
}

bool app_set_thinking_level(app_t *a, const char *level) {
    if (str_eq(level, "auto")) {
        app_set_thinking_auto(a);
        return true;
    }
    ai_effort_t e;
    if (!level || effort_parse(level, &e) != 0) return false;
    app_set_thinking(a, e);
    return true;
}

void app_abort(app_t *a) {
    __atomic_add_fetch(&a->abort_gen, 1, __ATOMIC_SEQ_CST);
    cmp_bg_abort(a); /* abort() cancels a background compaction too (abortCompaction) */
    agent_abort(a->agent);
    app_goal_on_abort(a);
}

void app_abort_user(app_t *a) {
    agent_abort_user(a->agent);
    app_abort(a);
}

/* ---------- one-shot completion ---------- */

char *app_complete_text(app_t *a, const ai_model_t *m, const char *system, const char *user, ai_effort_t effort) {
    return app_complete_text_for(a, m, system, user, effort, NULL);
}

char *app_complete_text_for(app_t *a, const ai_model_t *m, const char *system, const char *user, ai_effort_t effort,
                            const char *usage_purpose) {
    if (!m) m = a->model;
    json_t *sys = json_arr();
    if (system) json_push_str(sys, system);
    json_t *msgs = json_arr();
    json_push(msgs, msg_user_text(user));
    ai_context_t ctx = {.system_prompt = sys, .messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    char *key = app_api_key_for(m);
    o.api_key = key;
    o.reasoning = model_clamp_effort(m, effort);
    o.disable_reasoning = effort == EFFORT_OFF;
    o.cancel = &a->agent->cancel;
    app_usage_owner_t owner;
    app_usage_owner(a, &owner);
    json_t *r = ai_complete(m, &ctx, &o);
    /* the title model (#reportTitleUsage "title") records what it was sent */
    if (usage_purpose) app_note_side_usage_ex(a, usage_purpose, r, &owner, str_eq(usage_purpose, "title"), user);
    app_usage_owner_free(&owner);
    char *text = NULL;
    const char *stop = json_get_str(r, "stopReason");
    if (!str_eq(stop, "error") && !str_eq(stop, "aborted")) text = ai_message_text(r);
    else LOGW("one-shot completion failed: %s", json_get_str(r, "errorMessage"));
    json_free(r);
    json_free(sys);
    json_free(msgs);
    free(key);
    return text;
}

strvec_t app_cycle_order(void) {
    strvec_t v = {0};
    json_t *c = settings_get("cycleOrder"), *x;
    if (json_is_arr(c)) {
        json_arr_foreach(c, i, x) if (json_is_str(x)) strvec_push(&v, json_sv(x));
    } else {
        strvec_push(&v, "smol");
        strvec_push(&v, "default");
        strvec_push(&v, "slow");
    }
    return v;
}

/* #reapplyThinkingLevel after a model change: keep auto (re-clamped), else carry the level that was effective on
 * the previous model, clamped to the nearest effort the new one supports; the new model's thinking.defaultLevel
 * applies only when no level is set (the previous model had no thinking, omp's undefined level)
 * (automaticThinkingLevel: a provisional ladder follows it too, its probes run on the first request) */
static void reapply_thinking(app_t *a, const ai_model_t *prev) {
    if (a->auto_thinking) {
        app_set_thinking_auto(a);
        return;
    }
    const ai_model_t *m = a->model;
    if (!m) return;
    ai_effort_t base = prev ? model_clamp_effort(prev, a->thinking) : a->thinking, d;
    const char *dl = json_get_str(m->thinking, "defaultLevel");
    if (prev && !prev->reasoning && dl && effort_parse(dl, &d) == 0) base = d;
    ai_effort_t eff = base == EFFORT_OFF ? model_resolve_off(m, EFFORT_OFF) : model_clamp_effort(m, base);
    if (eff == a->thinking) return;
    if (prev && eff == model_clamp_effort(prev, a->thinking)) {
        /* omp already stores the level clamped to the previous model: nothing changes there */
        a->thinking = eff;
        a->agent->thinking = eff;
        return;
    }
    app_set_thinking(a, eff);
}

size_t app_role_cycle(app_t *a, app_role_entry_t **out, int *current) {
    *out = NULL;
    if (current) *current = 0;
    if (!a->model) return 0;
    strvec_t order = app_cycle_order();
    mr_pool_t avail = {0};
    mr_pool_available(&avail, "chat");
    VEC(app_role_entry_t) es = {0};
    for (size_t i = 0; i < order.n && avail.n; i++) {
        char *cur = NULL;
        const char *v = mr_role_get(order.v[i]);
        if (!v && !strcmp(order.v[i], "default")) v = cur = mr_model_key(a->model);
        mr_result_t r = {0};
        if (v && mr_resolve_value(v, &avail, &r))
            vec_push(&es, ((app_role_entry_t){xstrdup(order.v[i]), (int)i, r.model, r.level, r.explicit_level}));
        mr_result_clear(&r);
        free(cur);
    }
    /* the recorded role counts only while its resolved model is the live one */
    long at = -1;
    for (size_t i = 0; i < es.n && a->model_role && at < 0; i++)
        if (!strcmp(es.v[i].role, a->model_role)) at = es.v[i].model == a->model ? (long)i : -2;
    if (at < 0)
        for (size_t i = 0; i < es.n && at < 0; i++)
            if (es.v[i].model == a->model) at = (long)i;
    if (at < 0) at = 0;
    if (current) *current = (int)at;
    mr_pool_free(&avail);
    strvec_free(&order);
    *out = es.v;
    return es.n;
}

void app_role_cycle_free(app_role_entry_t *v, size_t n) {
    for (size_t i = 0; i < n; i++) free(v[i].role);
    free(v);
}

void app_apply_role_entry(app_t *a, const app_role_entry_t *e) {
    const ai_model_t *prev_model = a->model;
    const char *prev_wire = app_wire_thinking(a);
    a->model = e->model;
    agent_set_model(a->agent, e->model);
    app_model_state_changed(a, prev_model, prev_wire);
    a->fallback.active = false;
    free(a->model_role);
    a->model_role = xstrdup(e->role);
    char *k = mr_model_key(e->model);
    mr_clear_suppressed_selector(k);
    session_append_model_change(a->session, k, e->role);
    mr_usage_record(k);
    free(k);
    ai_effort_t ef;
    reapply_thinking(a, prev_model);
    if (e->explicit_level && e->level && effort_parse(e->level, &ef) == 0) app_set_thinking(a, ef);
    app_rebuild_system_prompt(a);
}

int app_cycle_role_model(app_t *a, bool backward) {
    int at;
    app_role_entry_t *es;
    size_t n = app_role_cycle(a, &es, &at);
    int res = -1;
    if (n > 1) {
        const app_role_entry_t *nx = &es[(at + (backward ? -1 : 1) + (long)n) % (long)n];
        app_apply_role_entry(a, nx);
        res = nx->order_index;
    }
    app_role_cycle_free(es, n);
    return res;
}

int app_set_model_temporary(app_t *a, const ai_model_t *m, const char *level, const char *role, char **err) {
    char *key = app_api_key_for(m);
    if (!key && !catalog_provider_keyless(m->provider)) {
        *err = xasprintf("No API key for %s/%s", m->provider, m->id);
        return -1;
    }
    free(key);
    const ai_model_t *prev_model = a->model;
    const char *prev_wire = app_wire_thinking(a);
    char *k = mr_model_key(m);
    mr_clear_suppressed_selector(k);
    a->fallback.active = false;  /* clearActiveRetryFallback */
    a->model = m;
    agent_set_model(a->agent, m);
    free(a->model_role);
    a->model_role = NULL;
    session_append_model_change(a->session, k, role ? role : "temporary");
    if (!role) prewalk_release_handoff(a); /* an explicit selection owns the active model */
    mr_usage_record(k);
    free(k);
    if (str_eq(level, "auto")) app_set_thinking_auto(a);
    else {
        ai_effort_t e;
        if (level && strcmp(level, "inherit") && effort_parse(level, &e) == 0) app_set_thinking(a, e);
        else reapply_thinking(a, prev_model);
    }
    app_rebuild_system_prompt(a);
    app_model_state_changed(a, prev_model, prev_wire);
    return 0;
}

/* ModelControls.adoptDefaultModel (after a sign-in): with no model selected, the configured `default` role resolved in
 * the `enabledModels` scope, else the first credentialed available model, preferring `provider`'s models so a fresh
 * sign-in lands on the provider just authenticated rather than an ambient one (#9967). Session-only. */
const ai_model_t *app_adopt_default_model(app_t *a, const char *provider) {
    if (a->model) return NULL;
    mr_pool_t pool = {0}, preferred = {0};
    mr_pool_enabled(&pool);
    const ai_model_t *pick = NULL;
    const char *level = NULL, *def = mr_role_get("default");
    mr_result_t r = {0};
    if (def && mr_resolve_value(def, &pool, &r) && r.model) {
        pick = r.model;
        if (r.explicit_level) level = r.level;
    }
    mr_result_clear(&r);
    if (!pick) {
        for (size_t i = 0; provider && i < pool.n; i++)
            if (str_eq(pool.v[i]->provider, provider)) mr_pool_push(&preferred, pool.v[i]);
        pick = mr_pick_default_available(preferred.n ? &preferred : &pool);
    }
    mr_pool_free(&preferred);
    mr_pool_free(&pool);
    char *err = NULL;
    if (pick && app_set_model_temporary(a, pick, level, "default", &err) != 0) pick = NULL; /* logged upstream */
    free(err);
    return pick;
}

/* try each model (then the session model) until one answers */
char *app_complete_first(app_t *a, const mr_pool_t *models, const char *system, const char *user, ai_effort_t effort) {
    for (size_t i = 0; models && i < models->n; i++) {
        if (models->v[i] == a->model) continue;
        char *t = app_complete_text(a, models->v[i], system, user, effort);
        if (t) return t;
        if (a->agent->cancel) return NULL;
    }
    return a->model ? app_complete_text(a, a->model, system, user, effort) : NULL;
}

/* ---------- advisor ---------- */

/* setAdvisorEnabled: the setting flips; a runtime exists only when the `advisor` role resolves */
bool app_set_advisor(app_t *a, bool on) {
    a->advisor_enabled = on;
    if (on && !a->advisor && advisor_role_model()) a->advisor = advisor_new(a);
    else if (!on && a->advisor) {
        advisor_free(a->advisor);
        a->advisor = NULL;
    }
    return a->advisor != NULL;
}

char *app_job_results_text(app_t *a) {
    json_t *nd = NULL;
    char *ntxt = notify_text(a, &nd); /* a job's matches read before its result */
    json_free(nd);
    json_t *done = jobs_take_finished(a->env->jobs);
    char *txt = json_len(done) ? jobs_render_results(done) : NULL;
    if (ntxt) {
        char *both = txt ? xasprintf("%s\n\n%s", ntxt, txt) : xstrdup(ntxt);
        free(ntxt);
        free(txt);
        txt = both;
    }
    json_free(a->job_batch);
    a->job_batch = json_len(done) ? job_batch_details(done) : NULL;
    json_free(done);
    /* peer messages that arrived while this session was idle */
    char *irc = agents_take_pending_for(a);
    if (irc) {
        char *both = txt ? xasprintf("%s\n\n%s", txt, irc) : xstrdup(irc);
        free(txt);
        free(irc);
        txt = both;
    }
    return txt;
}

json_t *app_fold_job_results(app_t *a) {
    if (!a->env || !a->env->jobs) return NULL;
    /* yieldQueue.takeIdle + irc.flushPending: notify matches, settled results and peer messages held for a turn */
    char *t = app_job_results_text(a);
    if (!t) return NULL;
    json_t *m = msg_user_text(t);
    free(t);
    json_set_bool(m, "synthetic", true);
    json_set_str(m, "customType", "async-result");
    if (a->job_batch) {
        json_set(m, "details", a->job_batch);
        a->job_batch = NULL;
    }
    if (a->session) { /* persisted like a delivered batch (on_agent_event's hidden custom_message entry) */
        char *txt = ai_message_text(m);
        json_t *e = json_obj();
        json_set_str(e, "type", "custom_message");
        json_set_str(e, "customType", "async-result");
        json_set_str(e, "content", txt);
        json_set_bool(e, "display", false);
        if (json_get(m, "details")) json_set(e, "details", json_clone(json_get(m, "details")));
        session_append_entry(a->session, e);
        free(txt);
    }
    json_t *view = json_clone(m);
    agent_append_message(a->agent, m);
    return view;
}

/* wakeSources: running jobs that hold the run (an observe-only shell child does not) or results not delivered yet */
bool app_pending_async_work(app_t *a) {
    return a && a->env && a->env->jobs && (jobs_running_held(a->env->jobs) > 0 || jobs_undelivered(a->env->jobs) > 0);
}

char *app_after_run(app_t *a, const json_t *run_messages, const char *prev_type, const char *mode, const char **custom_type) {
    *custom_type = NULL;
    /* print-mode.ts: `async.printWake` (on by default since omp 8eaa22fd6c) / `--wait-async` keeps it alive while they run, each result waking the session for another turn, with no time
     * limit but --max-time's (reaching it ends the wait: print mode reports it and fails) */
    if (!strcmp(mode, "print") && settings_bool("async.printWake", true) && jobs_running_held(a->env->jobs) &&
        !str_eq(json_get_str(last_assistant(a->agent->messages), "stopReason"), "aborted")) {
        int64_t dl = app_deadline(a);
        while ((dl <= 0 || now_ms() < dl) && !agents_has_pending(a) &&
               !jobs_wait_any(a->env->jobs, NULL, dl > 0 ? MIN(500, MAX(1, dl - now_ms())) : 500) && jobs_running_held(a->env->jobs)) {}
        if (dl > 0 && now_ms() >= dl && jobs_running_held(a->env->jobs) && !jobs_undelivered(a->env->jobs) && !agents_has_pending(a)) {
            a->print_wait_expired = true;
            return NULL;
        }
    }
    if (jobs_undelivered(a->env->jobs) || jobs_has_notices(a->env->jobs) || agents_has_pending(a)) {
        char *t = app_job_results_text(a);
        if (t) {
            *custom_type = "async-result";
            return t;
        }
    }
    const char *stop = json_get_str(last_assistant(a->agent->messages), "stopReason");
    if (a->advisor && !str_eq(stop, "aborted")) {
        bool cont = false;
        char *t = advisor_after_run(a->advisor, &cont);
        if (t && cont) {
            *custom_type = "advisor";
            return t;
        }
        free(t);
    }
    if (a->goal_held || cmp_blocks_follow_up(a)) return NULL; /* continuationBlocked: an RPC loop owns the next turn */
    char *g = app_goal_after_run(a, run_messages, str_eq(prev_type, "goal-continuation"), mode);
    if (g) *custom_type = "goal-continuation";
    return g;
}

/* ---------- side questions, branching, maintenance ---------- */

/* dedupeEphemeralReply (session/messages.ts): runs of more than three identical lines collapse to the line and
 * `[…N×]`; a positive max_bytes bounds the result on a UTF-8 boundary with a `\n[…truncated]` suffix. Owned. */
char *app_dedupe_ephemeral_reply(const char *text, size_t max_bytes) {
    if (!text || !*text) return xstrdup(text ? text : "");
    strvec_t lines = {0};
    for (const char *p = text;;) {
        const char *nl = strchr(p, '\n');
        strvec_push_own(&lines, nl ? xstrndup(p, (size_t)(nl - p)) : xstrdup(p));
        if (!nl) break;
        p = nl + 1;
    }
    sb_t b = SB_INIT;
    bool first = true;
    for (size_t i = 0; i < lines.n;) {
        size_t j = i + 1;
        while (j < lines.n && !strcmp(lines.v[j], lines.v[i])) j++;
        size_t run = j - i;
        size_t emit = run > 3 ? 1 : run;
        for (size_t k = 0; k < emit; k++) {
            if (!first) sb_putc(&b, '\n');
            sb_append(&b, lines.v[i]);
            first = false;
        }
        if (run > 3) sb_appendf(&b, "\n[\xe2\x80\xa6%zu\xc3\x97]", run);
        i = j;
    }
    strvec_free(&lines);
    if (!max_bytes || b.len <= max_bytes) return sb_detach(&b);
    static const char suffix[] = "\n[\xe2\x80\xa6truncated]";
    size_t cut = max_bytes > sizeof suffix - 1 ? max_bytes - (sizeof suffix - 1) : 0;
    while (cut > 0 && ((unsigned char)b.s[cut] & 0xc0) == 0x80) cut--;
    sb_truncate(&b, cut);
    sb_append(&b, suffix);
    return sb_detach(&b);
}

typedef struct {
    const app_ephemeral_t *e;
    sb_t text; /* provider reply text so far */
} eph_ud_t;

static void eph_event(void *ud, const ai_event_t *ev) {
    eph_ud_t *x = ud;
    if (ev->type != AI_EV_TEXT_DELTA || !ev->delta) return;
    size_t n = ev->delta_len ? ev->delta_len : strlen(ev->delta);
    if (!n) return;
    sb_appendn(&x->text, ev->delta, n);
    if (x->e->on_text_delta) {
        char *d = xstrndup(ev->delta, n);
        x->e->on_text_delta(x->e->ud, d);
        free(d);
    }
}

/* text a round's provider produced but never streamed as deltas (from `round_start` of the reply) */
static void eph_flush_unstreamed(eph_ud_t *x, const json_t *r, size_t round_start) {
    char *full = ai_message_text(r);
    size_t got = x->text.len - round_start, n = full ? strlen(full) : 0;
    if (n > got && !strncmp(full, x->text.s ? x->text.s + round_start : "", got)) {
        sb_append(&x->text, full + got);
        if (x->e->on_text_delta) x->e->on_text_delta(x->e->ud, full + got);
    }
    free(full);
}

/* sideToolResult: a refused or failed side-turn call */
static json_t *side_tool_result(const json_t *call, const char *text) {
    json_t *m = json_obj();
    json_set_str(m, "role", "toolResult");
    json_set_str(m, "toolCallId", json_get_str(call, "id") ? json_get_str(call, "id") : "");
    json_set_str(m, "toolName", json_get_str(call, "name") ? json_get_str(call, "name") : "");
    json_t *content = json_arr();
    json_push(content, text_block(text));
    json_set(m, "content", content);
    json_set_bool(m, "isError", true);
    json_set_int(m, "timestamp", now_ms());
    return m;
}

/* #runSideTool: one side-turn call from the turn's own slate; a tool outside it, or a call that does more than read
 * (ssh://, an lsp action that writes), is refused. The user's approval rules apply as to the agent's own calls. Errors come
 * back as the call's result, like the main loop's. Images reach only a model that reads them. */
static json_t *run_side_tool(app_t *a, tool_env_t *env, const json_t *call, agent_tool_t *const *slate, size_t n,
                             const ai_model_t *model, volatile sig_atomic_t *cancel) {
    const char *name = json_get_str(call, "name");
    agent_tool_t *t = NULL;
    for (size_t i = 0; i < n; i++)
        if (str_eq(slate[i]->name, name)) t = slate[i];
    if (!t) {
        sb_t names = SB_INIT;
        for (size_t i = 0; i < n; i++) sb_appendf(&names, "%s%s", i ? ", " : "", slate[i]->name);
        char *msg = xasprintf("%s does not run in a side turn; only %s do.", name ? name : "", sb_cstr(&names));
        sb_free(&names);
        json_t *m = side_tool_result(call, msg);
        free(msg);
        return m;
    }
    json_t *args = json_is_obj(json_get(call, "arguments")) ? json_clone(json_get(call, "arguments")) : json_obj();
    /* the side context declares main's tools, `i` included: a harness intent, not an argument (omp 8f4cbc24af) */
    if (!schema_declares_property(t->parameters, INTENT_FIELD)) json_free(json_take(args, INTENT_FIELD));
    char *recv = NULL;
    char *verr = schema_validate_args(t->parameters, args, &recv);
    json_t *m;
    if (verr) {
        char *msg = xasprintf("Validation failed for tool \"%s\":\n%s\n\nReceived arguments:\n%s", name, verr, recv);
        m = side_tool_result(call, msg);
        free(msg);
    } else {
        static volatile sig_atomic_t never;
        approval_call_t c = {env, a->agent, name, args};
        approval_decision_t d;
        approval_tool_decision(&c, &d);
        char *refused = NULL;
        if (d.tier != TIER_READ) refused = xasprintf("This %s call does more than read; a side turn cannot run it.", name);
        else if (hook_approve_tool(a, a->agent, call, args, cancel ? cancel : &never, &refused) == TOOL_BLOCK && !refused)
            refused = xstrdup("Tool execution was blocked");
        approval_decision_free(&d);
        if (refused) {
            m = side_tool_result(call, refused);
            free(refused);
            free(recv);
            free(verr);
            json_free(args);
            return m;
        }
        tool_ctx_t ctx = {.tool_call_id = json_get_str(call, "id"), .tool_name = name, .cancel = cancel ? cancel : &never,
                          .app = a};
        tool_result_t r = {0};
        t->execute(t, &ctx, args, &r);
        if (!model->input_image && json_is_arr(r.content)) {
            json_t *kept = json_arr(), *blk;
            json_arr_foreach(r.content, i, blk) if (!str_eq(json_get_str(blk, "type"), "image")) json_push(kept, json_clone(blk));
            json_free(r.content);
            r.content = kept;
        }
        m = msg_tool_result(json_get_str(call, "id"), name, &r);
        json_del(m, "details");
        json_del(m, "useless");
        tool_result_free(&r);
    }
    free(verr);
    free(recv);
    json_free(args);
    return m;
}

/* AgentSession.runEphemeralTurn: a single side-channel turn against the session's current model, system
 * prompt, tool catalog (kept for the prompt cache; the model is told tools are unavailable and any call is
 * dropped) and history. Never touches the session or the agent's messages. */
static bool budget_thinking(const ai_model_t *m) {
    const char *mode = m && m->thinking ? json_get_str(m->thinking, "mode") : NULL;
    return str_eq(mode, "budget") || str_eq(mode, "anthropic-budget-effort");
}

/* ephemeralMaxTokensRejection: true when an ephemeral turn would reject a maxTokens cap on `m` */
static bool ephemeral_max_tokens_rejected(const ai_model_t *m) {
    if (budget_thinking(m) && json_get_bool(m->thinking, "requiresEffort", false) &&
        !json_get_bool(m->thinking, "suppressWhenOff", false))
        return true;
    /* supportsOutputTokenLimit */
    return json_get_bool(m->raw, "omitMaxOutputTokens", false) || !model_compat_bool(m, "preservesMaxOutputTokens", true);
}

bool app_ephemeral_max_tokens_preserves_request(app_t *a) {
    const ai_model_t *m = a->model;
    if (!m || ephemeral_max_tokens_rejected(m)) return false;
    return !budget_thinking(m) || a->thinking == EFFORT_OFF;
}

/* BTW_READ_TOOLS: what a side turn may read with, as far as the session has them */
static const char *const SIDE_READ_TOOLS[] = {"read", "grep", "glob", "find", "ast_grep", "lsp", "web_search"};

static agent_tool_t *side_tool_new(app_t *a, tool_env_t *env, const char *name) {
    static agent_tool_t *(*const make[])(tool_env_t *) = {tool_read_new, tool_grep_new, tool_glob_new, tool_find_new,
                                                          tool_ast_grep_new, NULL, tool_web_search_new};
    if (str_eq(name, "lsp")) return a->lsp ? tool_lsp_new(env, a->lsp) : NULL;
    for (size_t i = 0; i < ARRAY_LEN(make); i++)
        if (str_eq(SIDE_READ_TOOLS[i], name)) return make[i](env);
    return NULL;
}

/* the request declares `name`: a tool the schema does not carry is never offered */
static bool side_tool_declared(const json_t *tools, const char *name) {
    const json_t *t;
    json_arr_foreach(tools, i, t) if (str_eq(json_get_str(t, "name"), name)) return true;
    return false;
}

json_t *app_ephemeral_turn(app_t *a, const app_ephemeral_t *e, char **reply, char **err) {
    *reply = NULL;
    *err = NULL;
    const ai_model_t *model = a->model;
    if (!model) {
        *err = xstrdup("No active model on session");
        return NULL;
    }
    /* created with the snapshot, so the usage entry sits on the leaf the turn read */
    app_usage_owner_t owner;
    app_usage_owner(a, &owner);
    /* under an output cap or after an earlier side turn it can read an entry of its own */
    owner.reads_conversation = e->reads_conversation || (e->max_tokens <= 0 && !json_len(e->history));
    pthread_mutex_lock(&a->agent->mu);
    json_t *msgs = json_clone(a->agent->messages);
    json_t *sys = json_clone(a->agent->system_prompt);
    json_t *tools = agent_request_tools(a->agent); /* the conversation prefix's committed head */
    char *main_sid = a->agent->session_id ? xstrdup(a->agent->session_id) : NULL;
    pthread_mutex_unlock(&a->agent->mu);
    /* the in-flight streaming reply: its thinking blocks and joined text replace (or follow) the last message */
    const json_t *st = e->streaming;
    bool per_call_message = false; /* markPerCallContextMessage: rebuilt next request, so no thread can continue past it */
    if (st && str_eq(json_get_str(st, "role"), "assistant") && json_is_arr(json_get(st, "content"))) {
        json_t *blocks = json_arr(), *blk;
        sb_t txt = SB_INIT;
        /* a thinking block still streaming has no signature: a reader whose classifier refuses quoted reasoning
         * (snapcompact readerIncludesThinking: catalog classifierCotExtraction, Claude) gets none of those */
        const json_t *cot = compat_catalog_policy(model->provider, model->api, model->id, "classifierCotExtraction");
        bool keep_unsigned = !(json_is_bool(cot) && cot->u.b);
        json_arr_foreach(json_get(st, "content"), i, blk) {
            const char *t = json_get_str(blk, "type");
            const char *sig = json_get_str(blk, "thinkingSignature");
            char *sig_t = sig ? str_trim(sig) : NULL;
            bool signed_blk = sig_t && *sig_t;
            free(sig_t);
            if (str_eq(t, "thinking") && (keep_unsigned || signed_blk)) json_push(blocks, json_clone(blk));
            else if (str_eq(t, "text") && json_get_str(blk, "text")) sb_append(&txt, json_get_str(blk, "text"));
        }
        if (txt.len) json_push(blocks, text_block(sb_cstr(&txt)));
        sb_free(&txt);
        if (json_len(blocks)) {
            json_t *m = json_clone(st);
            json_set(m, "content", blocks);
            size_t n = json_len(msgs);
            if (n && str_eq(json_get_str(json_at(msgs, n - 1), "role"), "assistant")) json_free(json_arr_remove(msgs, n - 1));
            json_push(msgs, m);
            per_call_message = true;
        } else {
            json_free(blocks);
        }
    }
    /* a fresh slate per turn: its tool session, not main's, keeps what the calls record */
    tool_env_t *senv = NULL;
    agent_tool_t *slate[ARRAY_LEN(SIDE_READ_TOOLS)];
    size_t nslate = 0;
    char *reminder;
    if (e->read_tools) {
        senv = tool_env_new(a->cwd);
        senv->settings = a->env->settings;
        free(senv->edit_mode);
        senv->edit_mode = xstrdup(a->env->edit_mode);
        senv->disc = a->env->disc;
        senv->session = a;
        senv->judge = a->env->judge;
        senv->active_model = a->env->active_model;
        senv->side_usage = a->env->side_usage;
        senv->mcp_servers = a->env->mcp_servers;
        sb_t names = SB_INIT;
        for (size_t i = 0; i < ARRAY_LEN(SIDE_READ_TOOLS); i++) {
            agent_tool_t *t = side_tool_declared(tools, SIDE_READ_TOOLS[i]) ? side_tool_new(a, senv, SIDE_READ_TOOLS[i]) : NULL;
            if (!t) continue;
            sb_appendf(&names, "%s%s", nslate ? ", " : "", t->name);
            slate[nslate++] = t;
        }
        json_t *c = json_obj();
        json_set_str(c, "tools", sb_cstr(&names));
        reminder = nslate ? prompt_render("coding-agent/prompts/system/side-channel-read-tools.md", c) : NULL;
        json_free(c);
        sb_free(&names);
    } else {
        reminder = NULL;
    }
    if (!nslate) reminder = prompt_load("coding-agent/prompts/system/side-channel-no-tools.md");
    json_t *dev = msg_developer_text(reminder ? reminder : "");
    json_set_str(dev, "attribution", "agent");
    json_set_bool(dev, PERSIST_SIDE_START_KEY, true);
    json_push(msgs, dev);
    free(reminder);
    json_t *h;
    json_arr_foreach(e->history, i, h) json_push(msgs, json_clone(h));
    json_t *content = json_arr();
    json_push(content, text_block(e->prompt_text ? e->prompt_text : ""));
    json_arr_foreach(e->prompt_images, i, h) json_push(content, json_clone(h));
    json_t *um = msg_user_content(content);
    json_set_str(um, "attribution", "agent");
    json_push(msgs, um);
    dcr_set_side_thread(true); /* runs next to the turn that writes the session */
    json_t *tx = a->agent->hooks.transform_context ? a->agent->hooks.transform_context(a, a->agent, msgs) : NULL;
    dcr_set_side_thread(false);
    json_t *px = persist_replay_side(a->persist, tx ? tx : msgs, model, main_sid);
    if (px) {
        json_free(tx);
        tx = px;
    }
    json_t *base = tx ? tx : msgs; /* the side context the tool rounds extend */
    if (tx) json_free(msgs);
    app_prepare_images(a, base, model, sys, tools);
    json_t *wire = ai_transform_messages(base, model);
    ai_context_t ctx = {.system_prompt = sys, .messages = wire, .tools = json_len(tools) ? tools : NULL};
    ai_stream_opts_t o = a->agent->base_opts;
    char *key = app_api_key_for(model);
    o.api_key = key;
    fill_request_opts(a, &o);
    app_omit_demoted_opts(a, model, &o); /* #sideStreamFn */
    /* side requests never share provider conversation state with the main turn; a keyed topic keeps one lineage,
     * while the prompt-cache key stays the main session's */
    char *rid = e->conversation_key ? NULL : short_id();
    char *sid = e->conversation_key ? xasprintf("%s:side:conversation:%s", main_sid ? main_sid : "", e->conversation_key)
                                    : xasprintf("%s:side:%s", main_sid ? main_sid : "", rid);
    free(rid);
    o.session_id = sid;
    o.provider_session_state = !per_call_message;
    o.metadata = (json_t *)app_session_metadata(a, model->provider);
    o.prompt_cache_key = main_sid;
    char *fork_key = app_fork_cache_key(a, false);
    app_apply_fork_cache_key(model, fork_key, &o);
    o.parent_session_id = main_sid; /* request controls and OpenCode / generic session routing follow the parent */
    o.reasoning = model_clamp_effort(model, a->thinking);
    /* budget-thinking transports can raise explicit caps to make room for their default thinking budget */
    o.disable_reasoning = a->thinking == EFFORT_OFF || (e->max_tokens > 0 && budget_thinking(model));
    if (e->max_tokens > 0) o.max_tokens = e->max_tokens;
    o.cancel = e->cancel;
    o.on_payload = NULL;
    o.cursor_exec = NULL;
    eph_ud_t x = {.e = e};
    json_t *rounds = json_arr(), *r;
    for (size_t round = 0;; round++) {
        /* rounds read as one reply: what the model wrote before its calls, then after them */
        if (round > 0 && x.text.len && !(x.text.len >= 2 && !strcmp(x.text.s + x.text.len - 2, "\n\n"))) {
            sb_append(&x.text, "\n\n");
            if (e->on_text_delta) e->on_text_delta(e->ud, "\n\n");
        }
        size_t round_start = x.text.len;
        r = ai_stream(model, &ctx, &o, eph_event, &x);
        const char *rs = json_get_str(r, "stopReason");
        if (r && !str_eq(rs, "error") && !str_eq(rs, "aborted")) eph_flush_unstreamed(&x, r, round_start);
        if (!nslate || !r || (e->cancel && *e->cancel)) break;
        /* a reply cut off by the token limit may carry truncated arguments: it never starts another round */
        if (!str_eq(rs, "toolUse") && !str_eq(rs, "stop")) break;
        json_t *calls = json_arr(), *blk;
        json_arr_foreach(json_get(r, "content"), i, blk) if (str_eq(json_get_str(blk, "type"), "toolCall")) json_push(calls, json_clone(blk));
        if (!json_len(calls)) {
            json_free(calls);
            break;
        }
        if (e->usage_purpose) app_note_side_usage_ex(a, e->usage_purpose, r, &owner, true, NULL);
        json_push(rounds, r);
        json_arr_foreach(calls, i, blk) json_push(rounds, run_side_tool(a, senv, blk, slate, nslate, model, e->cancel));
        json_free(calls);
        json_t *all = json_clone(base), *m;
        json_arr_foreach(rounds, i, m) json_push(all, json_clone(m));
        json_free(wire);
        app_prepare_images(a, all, model, sys, tools);
        wire = ai_transform_messages(all, model);
        json_free(all);
        ctx.messages = wire;
    }
    json_free(rounds);
    json_free(base);
    for (size_t i = 0; i < nslate; i++) agent_tool_free(slate[i]);
    tool_env_free(senv);
    /* a finished reply's record waits for the caller (pending_usage: was it offered?); others are billed now, errors
     * included */
    if (e->usage_purpose && e->pending_usage && str_eq(json_get_str(r, "stopReason"), "stop")) {
        *e->pending_usage = json_clone(r);
        *e->pending_owner = owner;
        memset(&owner, 0, sizeof owner);
    } else if (e->usage_purpose) app_note_side_usage_ex(a, e->usage_purpose, r, &owner, true, NULL);
    app_usage_owner_free(&owner);
    if (!e->conversation_key) { /* a one-shot side id: its chain would pin the conversation, its socket stay open */
        anth_threads_release_session(sid);
        rws_release_session(sid);
    }
    json_free(wire);
    json_free(tools);
    json_free(sys);
    free(key);
    free(fork_key);
    free(sid);
    free(main_sid);
    const char *stop = json_get_str(r, "stopReason");
    bool cancelled = e->cancel && *e->cancel;
    if (!r || str_eq(stop, "error") || str_eq(stop, "aborted") || cancelled) {
        const char *em = json_get_str(r, "errorMessage");
        *err = xstrdup(cancelled || str_eq(stop, "aborted") ? "Request was aborted"
                       : em && *em                          ? em
                                                            : "Ephemeral turn failed");
        json_free(r);
        sb_free(&x.text);
        return NULL;
    }
    char *trim = str_trim(sb_cstr(&x.text));
    *reply = e->dedupe ? app_dedupe_ephemeral_reply(trim, e->reply_max_bytes) : xstrdup(trim);
    free(trim);
    sb_free(&x.text);
    json_t *blocks = json_arr(), *blk;
    json_arr_foreach(json_get(r, "content"), i, blk) {
        if (!str_eq(json_get_str(blk, "type"), "toolCall")) json_push(blocks, json_clone(blk));
    }
    json_set(r, "content", blocks);
    return r;
}

int app_branch_to(app_t *a, const char *entry_id) {
    if (!a->session || agent_is_running(a->agent)) return -1;
    cmp_cancel_speculation(a); /* a background summary of the abandoned branch is stale */
    if (entry_id) session_branch(a->session, entry_id);
    else session_reset_leaf(a->session);
    load_session_into_agent(a);
    if (!entry_id) agent_replace_messages(a->agent, json_arr());
    head_restart(a);
    advisor_reset(a->advisor);
    return 0;
}

/* ---------- tree navigation (AgentSession.navigateTree + generateBranchSummary) ---------- */

static volatile sig_atomic_t g_branch_summary_cancel;

void app_abort_branch_summary(app_t *a) {
    UNUSED(a);
    g_branch_summary_cancel = 1;
}

static bool is_user_request_entry(const json_t *e) {
    const char *t = json_get_str(e, "type");
    const json_t *m = str_eq(t, "message") ? json_get(e, "message") : e;
    const char *role = str_eq(t, "message") ? json_get_str(m, "role") : str_eq(t, "custom_message") ? "custom" : NULL;
    if (str_eq(role, "user")) return true;
    const char *ct = json_get_str(m, "customType");
    return str_eq(role, "custom") && (str_eq(ct, "skill-prompt") || str_eq(ct, "collab-prompt")) &&
           str_eq(json_get_str(m, "attribution"), "user");
}

static char *content_text(const json_t *content) {
    if (json_is_str(content)) return xstrdup(json_sv(content));
    sb_t b = SB_INIT;
    const json_t *blk;
    json_arr_foreach(content, i, blk) if (str_eq(json_get_str(blk, "type"), "text"))
        sb_append(&b, json_get_str(blk, "text") ? json_get_str(blk, "text") : "");
    return sb_detach(&b);
}

/* generateBranchSummary: 0 ok (*summary, *details owned), 1 aborted, -1 error */
static int branch_summary(app_t *a, const json_t *entries, const char *custom, char **summary, json_t **details,
                          char **err) {
    const ai_model_t *m = a->model;
    int64_t window = m->context_window > 0 ? m->context_window : 128000;
    json_t *ops = NULL;
    const json_t *identity = m->raw ? json_get_obj(m->raw, "identity") : NULL;
    const char *dialect = branchsum_dialect(identity ? json_get_str(identity, "class") : NULL, m->id);
    char *prompt = branchsum_prompt(entries, window - settings_int("branchSummary.reserveTokens", 16384), custom, dialect, &ops);
    if (!prompt) {
        json_free(ops);
        *summary = xstrdup("No content to summarize");
        *details = json_parse_str("{\"readFiles\":[],\"modifiedFiles\":[]}");
        return 0;
    }
    char *sys = prompt_load_or("agent/compaction/prompts/summarization-system.md", "Summarize.");
    json_t *sysarr = json_arr();
    json_push_str(sysarr, sys);
    json_t *msgs = json_arr();
    json_push(msgs, msg_user_text(prompt));
    ai_context_t ctx = {.system_prompt = sysarr, .messages = msgs};
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    char *key = app_api_key_for(m);
    o.api_key = key;
    o.max_tokens = 2048;
    o.disable_reasoning = true;
    o.cancel = &g_branch_summary_cancel;
    app_omit_demoted_opts(a, m, &o); /* #sideStreamFn */
    json_t *r = ai_complete(m, &ctx, &o);
    const char *stop = json_get_str(r, "stopReason");
    int rc = 0;
    if (str_eq(stop, "aborted") || g_branch_summary_cancel) rc = 1;
    else if (str_eq(stop, "error")) {
        const char *em = json_get_str(r, "errorMessage");
        *err = xstrdup(em && *em ? em : "Summarization failed");
        rc = -1;
    } else if (str_eq(stop, "length")) {
        *err = xstrdup("Summarization failed: model output ended incomplete (stopReason: length)");
        rc = -1;
    } else {
        sb_t text = SB_INIT;
        const json_t *blk;
        bool first = true;
        json_arr_foreach(json_get_arr(r, "content"), i, blk) {
            if (!str_eq(json_get_str(blk, "type"), "text")) continue;
            if (!first) sb_putc(&text, '\n');
            sb_append(&text, json_get_str(blk, "text") ? json_get_str(blk, "text") : "");
            first = false;
        }
        json_t *rf = NULL, *mf = NULL;
        *summary = branchsum_finish(sb_cstr(&text), ops, &rf, &mf);
        *details = json_obj();
        json_set(*details, "readFiles", rf);
        json_set(*details, "modifiedFiles", mf);
        sb_free(&text);
    }
    json_free(r);
    json_free(sysarr);
    json_free(msgs);
    json_free(ops);
    free(key);
    free(sys);
    free(prompt);
    return rc;
}

/* isBatchBoundary: no tool batch spans a /clear, a compaction or a branch summary */
static bool batch_boundary(const json_t *e) {
    const char *t = json_get_str(e, "type");
    return str_eq(t, "reset_boundary") || str_eq(t, "compaction") || str_eq(t, "branch_summary");
}

/* #resolveCutLeaf: the last entry a cut at `entry_id` keeps (a fork, or a tree move onto a non-user entry): the entry,
 * extended through its batch's tool results. On the active branch the path up to its leaf is authoritative (never a
 * sibling answer); off it, the newest recorded result is followed rather than replaying answered calls as unanswered,
 * else a unique continuation. Bookkeeping entries are kept only when a later matching result follows them (omp
 * 07d0babec3, 425c19999b, d263703c22). Owned. */
char *app_resolve_cut_leaf(const session_t *s, const char *entry_id) {
    json_t *path = session_path_to(s, entry_id), *answered = json_obj();
    const json_t *batch = NULL;
    for (size_t i = json_len(path); i-- > 0;) {
        const json_t *e = json_at(path, i);
        if (batch_boundary(e)) break;
        if (!str_eq(json_get_str(e, "type"), "message")) continue;
        const json_t *m = json_get(e, "message");
        const char *role = json_get_str(m, "role");
        if (str_eq(role, "toolResult")) {
            if (json_get_str(m, "toolCallId")) json_set_bool(answered, json_get_str(m, "toolCallId"), true);
            continue;
        }
        if (str_eq(role, "assistant")) batch = m;
        break;
    }
    json_t *pending = json_obj();
    const json_t *blk;
    json_arr_foreach(json_get_arr(batch, "content"), i, blk) {
        const char *id = json_get_str(blk, "id");
        if (str_eq(json_get_str(blk, "type"), "toolCall") && id && !json_get(answered, id)) json_set_bool(pending, id, true);
    }
    char *leaf = xstrdup(entry_id);
    if (!json_len(pending)) {
        json_free(pending);
        json_free(answered);
        json_free(path);
        return leaf;
    }
    json_t *active = s->leaf_id ? session_path_to(s, s->leaf_id) : json_arr();
    size_t idx = json_len(path);
    bool on_active = idx > 0 && json_len(active) >= idx && str_eq(json_get_str(json_at(active, idx - 1), "id"), entry_id);
    char *cursor = xstrdup(entry_id);
    while (json_len(pending)) {
        json_t *kids = NULL, *next = NULL;
        if (on_active) {
            next = idx < json_len(active) ? json_at(active, idx++) : NULL;
        } else {
            kids = session_children(s, cursor);
            for (size_t i = json_len(kids); i-- > 0 && !next;) {
                json_t *k = json_at(kids, i), *m = json_get(k, "message");
                if (str_eq(json_get_str(k, "type"), "message") && str_eq(json_get_str(m, "role"), "toolResult") &&
                    json_get_str(m, "toolCallId") && json_get(pending, json_get_str(m, "toolCallId")))
                    next = k;
            }
            if (!next && json_len(kids) == 1) next = json_at(kids, 0);
        }
        bool stop = !next;
        if (next && str_eq(json_get_str(next, "type"), "message")) {
            const json_t *m = json_get(next, "message");
            const char *cid = json_get_str(m, "toolCallId");
            if (!str_eq(json_get_str(m, "role"), "toolResult") || !cid || !json_get(pending, cid)) {
                stop = true;
            } else {
                json_del(pending, cid);
                free(leaf);
                leaf = xstrdup(json_get_str(next, "id"));
            }
        } else if (next && batch_boundary(next)) {
            stop = true;
        }
        if (!stop) {
            free(cursor);
            cursor = xstrdup(json_get_str(next, "id"));
        }
        json_free(kids);
        if (stop) break;
    }
    free(cursor);
    json_free(active);
    json_free(pending);
    json_free(answered);
    json_free(path);
    return leaf;
}

/* the custom message is a typed companion of a user prompt (isUserCompanionNotice) */
static bool user_companion(const json_t *e) {
    if (!json_is_bool(json_get(e, "display")) || json_get_bool(e, "display", true)) return false;
    const char *t = json_get_str(e, "customType");
    if (str_eq(t, "session-agent-notice")) return true;
    return str_eq(json_get_str(e, "attribution"), "user") &&
           (keywords_is_notice_type(t) || str_eq(t, "image-attachment-description") || str_eq(t, "video-attachment") ||
            str_eq(t, "audio-attachment") || str_eq(t, "image-attachment"));
}

char *app_rewound_turn_parent(const session_t *s, const json_t *entry, const json_t *request, json_t **attachments) {
    *attachments = NULL;
    const char *role = json_get_str(request, "role");
    json_t *images = json_arr();
    const json_t *b;
    if (str_eq(role, "user") || str_eq(role, "custom") || !role)
        json_arr_foreach(json_get_arr(request, "content"), i, b) if (str_eq(json_get_str(b, "type"), "image")) {
            json_t *att = json_obj();
            json_set(att, "image", json_clone(b));
            json_push(images, att);
        }
    const char *parent = json_get_str(entry, "parentId");
    const char *cursor = parent;
    int64_t req_ts = json_get_int(request, "timestamp", -1);
    while (cursor) {
        const json_t *row = session_get(s, cursor);
        if (!row) break;
        cursor = json_get_str(row, "parentId");
        const char *t = json_get_str(row, "type");
        if (str_eq(t, "message") || str_eq(t, "reset_boundary") || str_eq(t, "compaction") || str_eq(t, "branch_summary")) break;
        if (!str_eq(t, "custom_message") || json_get_bool(row, "excludeFromContext", false)) continue;
        const json_t *pp = json_get(row, "promptPrelude");
        if (json_get_bool(row, "display", false) || (json_is_bool(pp) && !pp->u.b) ||
            (str_eq(json_get_str(row, "attribution"), "user") && is_user_request_entry(row)))
            break;
        if (!json_get_bool(row, "promptPrelude", false) && !user_companion(row)) continue;
        parent = json_get_str(row, "parentId");
        const char *ct = json_get_str(row, "customType");
        if (!str_eq(ct, "image-attachment") && !str_eq(ct, "video-attachment")) continue;
        /* an older, already-rewound journal can hold two notices for image #1: only the request's own counts */
        char *want = req_ts >= 0 ? iso8601_from_ms(req_ts) : NULL;
        bool same = want && str_eq(json_get_str(row, "timestamp"), want);
        free(want);
        if (!same) continue;
        const json_t *d = json_get_obj(row, "details");
        if (!json_is_num(json_get(d, "index")) || !json_get_str(d, "path")) continue;
        json_t *att = json_at(images, (size_t)(json_get_int(d, "index", 0) - 1));
        if (att && !json_get(att, "path")) json_set_str(att, "path", json_get_str(d, "path"));
    }
    if (json_len(images)) *attachments = images;
    else json_free(images);
    return parent ? xstrdup(parent) : NULL;
}

/* #appendCutCopy: a copy of the assistant message `target` cut after its content part `keep` off its parent, then the recorded results
 * of the calls it keeps; a kept call never goes without its result. The new leaf's id (owned). */
static char *append_cut_copy(app_t *a, const json_t *target, int keep) {
    session_t *s = a->session;
    const char *id = json_get_str(target, "id"), *parent = json_get_str(target, "parentId");
    char *through = app_resolve_cut_leaf(s, id);
    json_t *path = session_path_to(s, through), *results = json_obj(), *msg = json_clone(json_get(target, "message")), *content = json_arr();
    bool after = false;
    const json_t *e, *part;
    json_arr_foreach(path, i, e) {
        const json_t *m = json_get(e, "message");
        const char *call = json_get_str(m, "toolCallId");
        if (after && call && str_eq(json_get_str(m, "role"), "toolResult")) json_set(results, call, json_clone(m));
        after = after || str_eq(json_get_str(e, "id"), id);
    }
    const char *last = NULL;
    json_arr_foreach(json_get_arr(msg, "content"), i, part) {
        const char *type = json_get_str(part, "type");
        if ((int)i > keep) break;
        if (str_eq(type, "toolCall") && !(json_get_str(part, "id") && json_get(results, json_get_str(part, "id")))) continue;
        json_push(content, json_clone(part));
        last = type;
    }
    bool called = str_eq(last, "toolCall");
    json_set(msg, "content", content);
    json_del(msg, "errorMessage");
    json_set_str(msg, "stopReason", called ? "toolUse" : "stop");
    if (parent) session_branch(s, parent);
    else session_reset_leaf(s);
    const char *leaf = session_append_message(s, msg);
    json_arr_foreach(json_get_arr(msg, "content"), i, part)
        if (str_eq(json_get_str(part, "type"), "toolCall")) leaf = session_append_message(s, json_get(results, json_get_str(part, "id")));
    char *out = xstrdup(leaf);
    json_free(path), json_free(results), json_free(msg);
    free(through);
    return out;
}

int app_navigate_tree(app_t *a, const char *target_id, int keep_part, bool summarize, const char *custom, app_nav_result_t *out,
                      char **err) {
    memset(out, 0, sizeof *out);
    *err = NULL;
    if (!a->session) {
        *err = xstrdup("No session");
        return -1;
    }
    if (agent_is_running(a->agent)) {
        *err = xstrdup("Cannot switch branches while the agent is running.");
        return -1;
    }
    cmp_cancel_speculation(a);
    json_t *target = session_get(a->session, target_id);
    if (!target) {
        *err = xasprintf("Entry %s not found", target_id);
        return -1;
    }
    /* a user request always rewinds past itself, even as the leaf; any other pick lands through its batch's results */
    bool user_target = is_user_request_entry(target);
    bool cut = keep_part >= 0 && str_eq(json_get_str(json_get(target, "message"), "role"), "assistant");
    char *landing = user_target ? xstrdup(target_id)
                    : cut       ? xstrdup(json_get_str(target, "parentId") ? json_get_str(target, "parentId") : target_id)
                                : app_resolve_cut_leaf(a->session, target_id);
    char *old_leaf = a->session->leaf_id ? xstrdup(a->session->leaf_id) : NULL;
    if (str_eq(landing, old_leaf) && !user_target) {
        free(old_leaf);
        free(landing);
        return 0;
    }
    if (summarize && !a->model) {
        free(old_leaf);
        free(landing);
        *err = xstrdup("No model available for summarization");
        return -1;
    }
    char *summary = NULL;
    json_t *details = NULL;
    json_t *entries = branchsum_collect(a->session, old_leaf, landing, NULL);
    if (summarize && json_len(entries)) {
        g_branch_summary_cancel = 0;
        int rc = branch_summary(a, entries, custom, &summary, &details, err);
        g_branch_summary_cancel = 0;
        if (rc != 0) {
            json_free(entries);
            free(old_leaf);
            free(landing);
            return rc;
        }
    }
    json_free(entries);
    free(old_leaf);
    /* the new leaf: a user request rewinds past itself, its draft going back to the editor; anything else (assistant
     * and tool messages, notices, an injected skill prompt) stays on the branch */
    char *leaf;
    if (user_target) {
        const json_t *m = str_eq(json_get_str(target, "type"), "message") ? json_get(target, "message") : target;
        leaf = app_rewound_turn_parent(a->session, target, m, &out->attachments);
        out->editor_text = content_text(json_get(m, "content"));
        free(landing);
    } else if (cut) {
        leaf = append_cut_copy(a, target, keep_part);
        free(landing);
    } else leaf = landing;
    if (leaf) session_branch(a->session, leaf);
    else session_reset_leaf(a->session);
    if (summary) {
        json_t *e = json_obj();
        json_set_str(e, "type", "branch_summary");
        json_set_str(e, "fromId", leaf ? leaf : "root");
        json_set_str(e, "summary", summary);
        if (details) json_set(e, "details", details);
        details = NULL;
        json_set_bool(e, "fromExtension", false); /* the default summarizer (no extension hook) */
        session_append_entry(a->session, e);
        out->summarized = true;
    }
    json_free(details);
    free(summary);
    free(leaf);
    load_session_into_agent(a);
    if (!a->session->leaf_id) agent_replace_messages(a->agent, json_arr());
    head_restart(a);
    advisor_reset(a->advisor);
    /* the context gauge follows the new branch: its last assistant usage */
    a->last_context_tokens = 0;
    pthread_mutex_lock(&a->agent->mu);
    for (size_t i = json_len(a->agent->messages); i-- > 0;) {
        const json_t *msg = json_at(a->agent->messages, i);
        if (!str_eq(json_get_str(msg, "role"), "assistant")) continue;
        const json_t *u = json_get(msg, "usage");
        int64_t ctx = json_get_int(u, "input", 0) + json_get_int(u, "cacheRead", 0) + json_get_int(u, "cacheWrite", 0) +
                      json_get_int(u, "output", 0);
        if (ctx > 0) {
            a->last_context_tokens = ctx;
            break;
        }
    }
    pthread_mutex_unlock(&a->agent->mu);
    out->moved = true;
    return 0;
}

int app_clear_context(app_t *a) {
    if (agent_is_running(a->agent)) return -1;
    cmp_cancel_speculation(a);
    if (a->session) session_append_reset_boundary(a->session);
    agent_replace_messages(a->agent, json_arr());
    a->last_context_tokens = 0;
    head_restart(a);
    return 0;
}

/* buildSessionContext({transcript: true}).messages, as far as the retry tail rules read it: every message on the
 * current branch in order (failed turns included), custom messages as `custom`, summaries by their own roles */
static json_t *transcript_messages(app_t *a) {
    json_t *out = json_arr();
    if (!a->session || !a->session->leaf_id) return out;
    json_t *path = session_path_to(a->session, a->session->leaf_id);
    const json_t *e;
    size_t start = 0; /* a failed turn before /clear is not retryable (omp 63a8a6c4d5) */
    json_arr_foreach(path, i, e) if (str_eq(json_get_str(e, "type"), "reset_boundary")) start = i + 1;
    json_arr_foreach(path, i, e) {
        const char *t = json_get_str(e, "type");
        if (i < start) continue;
        if (str_eq(t, "message") && json_get_obj(e, "message")) {
            json_push(out, json_clone(json_get(e, "message")));
        } else if (str_eq(t, "custom_message")) {
            json_t *m = json_obj();
            json_set_str(m, "role", "custom");
            if (json_get_str(e, "customType")) json_set_str(m, "customType", json_get_str(e, "customType"));
            if (json_get_str(e, "attribution")) json_set_str(m, "attribution", json_get_str(e, "attribution"));
            json_push(out, m);
        } else if (str_eq(t, "branch_summary") || str_eq(t, "compaction")) {
            json_t *m = json_obj();
            json_set_str(m, "role", str_eq(t, "compaction") ? "compactionSummary" : "branchSummary");
            json_push(out, m);
        }
    }
    json_free(path);
    return out;
}

bool app_has_aborted_tool_call_tail(app_t *a) {
    if (agent_is_running(a->agent)) return false;
    pthread_mutex_lock(&a->agent->mu);
    const json_t *active = a->agent->messages;
    bool tail = tr_aborted_tool_call_tail(active);
    size_t end = tr_conversation_end(active);
    /* a trailing assistant message is authoritative for a live session: a settled turn leaves nothing to retry */
    bool settled = !tail && end > 0 && str_eq(json_get_str(json_at(active, end - 1), "role"), "assistant");
    pthread_mutex_unlock(&a->agent->mu);
    if (tail || settled) return tail;
    /* a restored session omits the failed turn from provider context: the display transcript decides */
    json_t *tr = transcript_messages(a);
    tail = tr_aborted_tool_call_tail(tr);
    json_free(tr);
    return tail;
}

/* #isSameAssistantMessage */
static bool same_assistant(const json_t *x, const json_t *y) {
    return json_get_int(x, "timestamp", -1) == json_get_int(y, "timestamp", -2) &&
           str_eq(json_get_str(x, "provider"), json_get_str(y, "provider")) &&
           str_eq(json_get_str(x, "model"), json_get_str(y, "model")) &&
           str_eq(json_get_str(x, "stopReason"), json_get_str(y, "stopReason")) &&
           str_eq(json_get_str(x, "errorMessage"), json_get_str(y, "errorMessage")) &&
           json_equal(json_get(x, "content"), json_get(y, "content"));
}

/* #stripForToolReplay (agent lock held): reparent the persisted leaf onto the anchor assistant entry, so the dropped
 * results cannot resurface on reload or pair duplicate tool call ids on replay, then cut the context to it */
static void strip_for_tool_replay(app_t *a, json_t *msgs, size_t start) {
    const json_t *anchor = json_at(msgs, start - 1);
    json_t *path = a->session && a->session->leaf_id ? session_path_to(a->session, a->session->leaf_id) : NULL;
    const char *anchor_id = NULL;
    for (size_t i = json_len(path); i-- > 0 && !anchor_id;) {
        const json_t *e = json_at(path, i);
        const json_t *m = json_get_obj(e, "message");
        if (str_eq(json_get_str(e, "type"), "message") && str_eq(json_get_str(m, "role"), "assistant") &&
            same_assistant(m, anchor))
            anchor_id = json_get_str(e, "id");
    }
    if (anchor_id) session_branch(a->session, anchor_id);
    json_free(path);
    while (json_len(msgs) > start) json_free(json_arr_remove(msgs, json_len(msgs) - 1));
}

bool app_retry_prepare(app_t *a) { return app_retry_prepare_ex(a, true); }

bool app_retry_prepare_ex(app_t *a, bool replay_tools) {
    if (agent_is_running(a->agent)) return false;
    pthread_mutex_lock(&a->agent->mu);
    json_t *msgs = a->agent->messages;
    ssize_t turn_end = tr_retryable_turn_end(msgs);
    if (turn_end >= 0) {
        ssize_t replay = replay_tools ? tr_tool_replay_start(msgs) : -1;
        if (replay >= 0) {
            strip_for_tool_replay(a, msgs, (size_t)replay);
        } else {
            /* drop the failed/aborted turn and its synthetic results, keeping the trailing context deliveries */
            size_t end = tr_conversation_end(msgs);
            for (size_t i = end; i-- > (size_t)turn_end - 1;) json_free(json_arr_remove(msgs, i));
        }
    } else {
        pthread_mutex_unlock(&a->agent->mu);
        /* a restored session already dropped the failed turn from provider context: the display transcript is
         * the source of truth for a retryable failed tail */
        json_t *tr = transcript_messages(a);
        bool retryable = tr_retryable_turn_end(tr) >= 0;
        json_free(tr);
        if (!retryable) return false;
        pthread_mutex_lock(&a->agent->mu);
        msgs = a->agent->messages;
        /* the boundary is already gone from active context; an intact failed batch still at the tail replays */
        ssize_t replay = replay_tools ? tr_tool_replay_start(msgs) : -1;
        if (replay >= 0) strip_for_tool_replay(a, msgs, (size_t)replay);
    }
    pthread_mutex_unlock(&a->agent->mu);
    a->retry_count = 0; /* a fresh retry budget */
    return true;
}

int app_retry(app_t *a, char **err) {
    if (!app_retry_prepare(a)) {
        *err = xstrdup("Nothing to retry");
        return -1;
    }
    return agent_continue(a->agent);
}

bool app_retry_available(app_t *a) {
    if (agent_is_running(a->agent)) return false;
    pthread_mutex_lock(&a->agent->mu);
    bool ok = tr_retryable_turn_end(a->agent->messages) >= 0;
    pthread_mutex_unlock(&a->agent->mu);
    if (ok) return true;
    json_t *tr = transcript_messages(a);
    ok = tr_retryable_turn_end(tr) >= 0;
    json_free(tr);
    return ok;
}

/* session-maintenance.ts resolveCompactionModelCandidates: the model's compactionModel target, the
 * session model, each configured chat role, then the largest-context available model */
void app_compaction_candidates(app_t *a, mr_pool_t *out) {
    mr_pool_t avail = {0};
    mr_pool_available(&avail, "chat");
    const ai_model_t *pm = a->model;
#define ADD(M_)                                                                                          \
    do {                                                                                                 \
        const ai_model_t *m_ = (M_);                                                                     \
        if (m_ && !mr_pool_contains(out, m_)) mr_pool_push(out, m_);                                     \
    } while (0)
    if (pm) {
        const char *target = json_get_str(pm->raw, "compactionModel");
        if (target && *target) {
            char *base;
            mr_split_level(target, -1, true, &base);
            const ai_model_t *t = NULL;
            for (size_t i = 0; i < avail.n && !t; i++) {
                char *k = mr_model_key(avail.v[i]);
                if (!strcmp(k, base)) t = avail.v[i];
                free(k);
            }
            for (size_t i = 0; i < avail.n && !t; i++)
                if (!strcmp(avail.v[i]->provider, pm->provider) && !strcmp(avail.v[i]->id, target)) t = avail.v[i];
            free(base);
            ADD(t);
        }
        ADD(pm);
    }
    for (size_t r = 0; r < MR_CHAT_ROLE_COUNT; r++) {
        const char *v = mr_role_get(MR_ROLE_IDS[r]);
        char *dflt = NULL;
        if (!v && !strcmp(MR_ROLE_IDS[r], "default") && pm) v = dflt = mr_model_key(pm);
        mr_result_t res = {0};
        if (v && mr_resolve_value(v, &avail, &res)) ADD(res.model);
        mr_result_clear(&res);
        free(dflt);
    }
    const ai_model_t *big = NULL;
    for (size_t i = 0; i < avail.n; i++)
        if (!mr_pool_contains(out, avail.v[i]) && (!big || avail.v[i]->context_window > big->context_window)) big = avail.v[i];
    ADD(big);
#undef ADD
    mr_pool_free(&avail);
}

/* ---------- title ---------- */

char *app_generate_title_from(app_t *a, const char *text) { return app_generate_title_with(a, text, NULL); }

/* one candidate of generateTitleOnlineWithModels: a provider error (logged by the completion) or an unusable reply sends
 * the request on to the next model; a clean decline ends the search. default_prompt: the default title prompt (NULL
 * under a custom one), whose example titles count as unusable */
static int title_ask(app_t *a, const ai_model_t *m, const char *sys, const char *default_prompt, const char *user, char **title) {
    *title = NULL;
    char *reply = app_complete_text_for(a, m, sys, user, EFFORT_OFF, "title");
    if (!reply) return TITLE_INVALID;
    int r = title_judge_reply(reply, title);
    free(reply);
    bool copied = r == TITLE_OK && title_copies_example(default_prompt, *title);
    if (copied) {
        free(*title);
        *title = NULL;
        r = TITLE_INVALID;
    }
    if (r != TITLE_OK)
        LOGD("title-generator: no title returned provider=%s model=%s reason=%s", m->provider, m->id,
             r == TITLE_DECLINED ? "model-returned-none" : copied ? "copied-example" : "invalid-title");
    return r;
}

char *app_generate_title_with(app_t *a, const char *text, const char *system_prompt) {
    if (!text || !*text) return NULL;
    char *sys = system_prompt ? xstrdup(system_prompt)
                              : prompt_load_or("coding-agent/prompts/system/title-system.md",
                                               "Generate a concise 3-6 word title for this conversation. Output only the title.");
    /* title-generator.ts getTitleModels: tiny/commit/smol role primaries + their retry chains, then
     * the session model and its own chain */
    static const char *const roles[] = {"tiny", "commit", "smol"};
    mr_pool_t models = {0};
    mr_online_tiny_candidates(roles, ARRAY_LEN(roles), a->model, &models);
    char *snippet = xasprintf("%.2000s", text);
    char *title = NULL;
    /* a model that declines (`<title/>`, `none`) is not second-guessed by paid fallbacks (omp 15d38fb094) */
    for (size_t i = 0; i < models.n && !title && !a->agent->cancel; i++)
        if (title_ask(a, models.v[i], sys, system_prompt ? NULL : sys, snippet, &title) == TITLE_DECLINED) break;
    if (!models.n && a->model) title_ask(a, a->model, sys, system_prompt ? NULL : sys, snippet, &title);
    mr_pool_free(&models);
    free(snippet);
    free(sys);
    return title;
}

char *app_generate_title(app_t *a) {
    const char *first = NULL;
    json_t *m;
    json_arr_foreach(a->agent->messages, i, m) {
        if (!first && str_eq(json_get_str(m, "role"), "user") && !json_get_bool(m, "synthetic", false)) {
            json_t *c = json_get(m, "content");
            if (json_is_str(c)) first = json_sv(c);
            else first = json_get_str(json_at(c, 0), "text");
        }
    }
    if (!first || title_low_signal(first)) return NULL;
    return app_generate_title_from(a, first);
}

static void maybe_title(app_t *a) {
    /* the side request started when the reply began; give it a moment, then apply */
    title_wait(a, 3000);
    title_apply(a);
    app_flush_warm_usage(a); /* the title's model_usage entries */
}

/* omp's context-maintenance trigger: thresholdTokens (>0) overrides thresholdPercent (>0); both -1 =
 * legacy reserve-based budget (window - max(15% of window, reserveTokens)) */
int64_t app_compaction_threshold(const ai_model_t *m, int64_t window) { return cp_model_threshold(m, window); }

/* post-turn context maintenance (pruning + the compaction.methodOrder ladder; coding/compaction.c) */
static void maybe_auto_compact(app_t *a) { cmp_after_turn(a); }

json_t *app_compaction_result(app_t *a) {
    json_t *path = session_path_to(a->session, a->session->leaf_id), *e, *last = NULL;
    json_arr_foreach(path, i, e) if (str_eq(json_get_str(e, "type"), "compaction")) last = e;
    json_t *r = json_obj();
    if (last) {
        json_set_str(r, "summary", json_get_str(last, "summary") ? json_get_str(last, "summary") : "");
        if (json_get_str(last, "shortSummary")) json_set_str(r, "shortSummary", json_get_str(last, "shortSummary"));
        json_set_str(r, "firstKeptEntryId", json_get_str(last, "firstKeptEntryId") ? json_get_str(last, "firstKeptEntryId") : "");
        json_set_int(r, "tokensBefore", json_get_int(last, "tokensBefore", 0));
        if (json_get(last, "details")) json_set(r, "details", json_clone(json_get(last, "details")));
        if (json_get(last, "preserveData")) json_set(r, "preserveData", json_clone(json_get(last, "preserveData")));
    }
    json_free(path);
    return r;
}

/* ---------- prompting ---------- */

/* omp `@path` mentions: inline existing files (bounded) after the prompt text */
static void add_mentions(app_t *a, const char *text, json_t *content) {
    size_t budget = 256u * 1024;
    strvec_t seen = {0};
    for (const char *p = text; (p = strchr(p, '@')); p++) {
        if (p > text && !isspace((unsigned char)p[-1]) && p[-1] != '(' && p[-1] != '"') continue;
        size_t n = 0;
        while (p[1 + n] && !isspace((unsigned char)p[1 + n]) && !strchr("\"'`),;", p[1 + n])) n++;
        while (n && strchr(".:!?", p[n])) n--; /* trailing punctuation */
        if (!n) continue;
        char *rel = xstrndup(p + 1, n);
        char *abs = path_abs(rel, a->cwd);
        if (fs_is_file(abs) && !strvec_contains(&seen, abs)) {
            size_t len;
            bool trunc = false;
            char *data = fs_read_limit(abs, MIN(budget, (size_t)(64u * 1024)), &len, &trunc);
            if (data && !fs_is_binary(data, len)) {
                char *t = xasprintf("<file path=\"%s\">\n%s%s\n</file>", rel, data, trunc ? "\n[…truncated]" : "");
                json_push(content, text_block(t));
                free(t);
                budget = budget > len ? budget - len : 0;
                strvec_push(&seen, abs);
            }
            free(data);
        }
        free(abs);
        free(rel);
        if (!budget) break;
    }
    strvec_free(&seen);
}

/* `+Nk` turn budget directive (modes/turn-budget.ts): a standalone `+<number>[k|m][!]` token */
static void begin_turn_budget(app_t *a, const char *text) {
    int64_t total = 0;
    bool hard = false;
    for (const char *p = text ? text : ""; *p; p++) {
        if (*p != '+' || (p > text && !isspace((unsigned char)p[-1]))) continue;
        const char *q = p + 1;
        if (!isdigit((unsigned char)*q)) continue;
        char *end;
        double v = strtod(q, &end);
        if (end == q || (end[-1] == '.')) continue;
        for (const char *d = q; d < end; d++)
            if (!isdigit((unsigned char)*d) && *d != '.') v = -1;
        if (v < 0) continue;
        q = end;
        double mul = 1;
        if (*q == 'k' || *q == 'K') mul = 1e3, q++;
        else if (*q == 'm' || *q == 'M') mul = 1e6, q++;
        bool h = *q == '!';
        if (h) q++;
        if (*q && !isspace((unsigned char)*q)) continue;
        if (v > 0 && isfinite(v * mul)) {
            total = (int64_t)llround(v * mul);
            hard = h;
        }
        break;
    }
    a->turn_budget_total = total;
    a->turn_budget_hard = hard;
    a->turn_output_baseline = __atomic_load_n(&a->output_tokens, __ATOMIC_SEQ_CST);
}

/* run the agent, then the settle passes in omp's agent_end order: empty/unexpected-stop retries, the plan-mode
 * decision reminder, the stop-time todo reminder, the yield-to-ask form; each may append a message and continue the agent */
static int run_guarded_inner(app_t *a, json_t *msgs);

/* run state idle: idle cache warming takes over (or streaming warming stops), paid warms are recorded */
static int run_guarded(app_t *a, json_t *msgs) {
    a->stall_continues = 0; /* TurnRecovery.resetForNewPrompt */
    a->malformed_retries = 0;
    int rc = run_guarded_inner(a, msgs);
    /* #endCancelledRetry / finishAbortedRetry: a cancel during the wait or with the retried request in flight ends the
     * open saga, so the retry indicator clears and no later success reports a stale attempt count (omp fbce40a8bf) */
    if (a->agent->cancel && a->retry_saga > 0) close_retry_saga_failed(a, "Retry cancelled");
    cachewarm_settled(a->warmer);
    app_flush_warm_usage(a);
    return rc;
}

/* the leftover-process reminder fires where the todo reminder may: a final stop without tool calls that is no error */
static bool leftover_yield_ok(app_t *a) {
    json_t *msgs = a->agent->messages, *last = NULL, *m;
    json_arr_foreach(msgs, i, m) if (str_eq(json_get_str(m, "role"), "assistant")) last = m;
    if (!last) return false;
    const char *stop = json_get_str(last, "stopReason");
    if (str_eq(stop, "error") || str_eq(stop, "aborted")) return false;
    json_t *blk;
    json_arr_foreach(json_get(last, "content"), i, blk) if (str_eq(json_get_str(blk, "type"), "toolCall")) return false;
    return true;
}

static int run_guarded_inner(app_t *a, json_t *msgs) {
    int asked = 0; /* forms put to the user for prose questions of this prompt */
    int rc = agent_prompt(a->agent, msgs);
    while (rc == 0 && !a->agent->cancel) {
        int rec = guards_stop_recovery(a);
        if (rec == 1) {
            rc = agent_continue(a->agent);
            continue;
        }
        if (rec == 2) break; /* a capped empty stop is terminal: no reminder restarts it */
        size_t before = json_len(a->agent->messages);
        rc = app_plan_settle(a, rc);
        if (rc != 0 || json_len(a->agent->messages) != before) continue; /* the plan reminder ran a turn */
        if (cmp_blocks_follow_up(a)) break;
        if (guards_todo_reminder(a) || (leftover_yield_ok(a) && leftovers_remind(a))) {
            rc = agent_continue(a->agent);
            continue;
        }
        json_t *answer = asked < YIELD_TO_ASK_MAX_PER_TURN ? yieldask_run(a) : NULL;
        if (!answer) break;
        asked++;
        json_t *next = json_arr();
        json_push(next, answer);
        rc = agent_prompt(a->agent, next);
    }
    return rc;
}

/* applyAutoThinkingLevel: classify this user turn; false when an abort superseded the prompt meanwhile */
/* #resolveAutoThinkingLevel: publish `e` as the turn's auto resolution; the transcript records only a changed level */
static void resolve_auto_thinking(app_t *a, ai_effort_t e) {
    e = app_cap_effort(a, a->model, e);
    bool changed = a->thinking != e;
    a->auto_resolved = (int)e;
    a->thinking = e;
    a->agent->thinking = e;
    if (changed) session_append_thinking_change_ex(a->session, effort_name(e), "auto");
    if (a->session_event) { /* applyAutoThinkingLevel: thinking_level_changed {configured: auto, resolved} */
        json_t *ev = json_obj();
        json_set_str(ev, "type", "thinking_level_changed");
        if (app_wire_thinking(a)) {
            json_set_str(ev, "thinkingLevel", app_wire_thinking(a));
            json_set_str(ev, "configured", "auto");
            json_set_str(ev, "resolved", app_wire_thinking(a));
        } else json_set_str(ev, "configured", "auto");
        app_emit(a, ev);
    }
}

/* applyChillax: drop effort to the model's lowest supported level from the next request on. Only models that take per-message
 * effort qualify (they switch effort between steps without rewriting the cached prefix, so a steer relaxes the running turn). In
 * auto mode the floor is this turn's resolution; a pinned level is re-pinned lower, never raised, and off stays off. Whether the
 * keyword applied, so auto classification must not run for the turn. */
static bool apply_chillax(app_t *a, const char *text) {
    if (!text || !keywords_enabled("chillax") || !keywords_contains(text, "chillax")) return false;
    const ai_model_t *m = a->model;
    ai_effort_t sup[6];
    if (!m || !m->reasoning || !model_compat_bool(m, "supportsPerMessageEffort", false) ||
        !autothink_supported(m, sup))
        return false;
    ai_effort_t floor_e = sup[0];
    if (a->auto_thinking) {
        resolve_auto_thinking(a, floor_e);
        return true;
    }
    if (a->thinking != EFFORT_OFF && floor_e < a->thinking) app_set_thinking(a, floor_e);
    return true;
}

static bool apply_auto_thinking(app_t *a, const char *text) {
    /* `chillax` settles the turn's effort itself, so classification is skipped */
    if (apply_chillax(a, text)) return true;
    if (!a->auto_thinking) return true;
    int gen = __atomic_load_n(&a->abort_gen, __ATOMIC_SEQ_CST);
    char *before = a->model ? mr_model_key(a->model) : NULL;
    ai_effort_t e;
    bool ok = autothink_resolve(a, text, &e);
    if (__atomic_load_n(&a->abort_gen, __ATOMIC_SEQ_CST) != gen) {
        free(before);
        return false;
    }
    /* another model was selected while classifying: the classifier chose from the previous model's levels, so the
     * turn keeps the new model's provisional auto level, as when classification fails */
    char *after = a->model ? mr_model_key(a->model) : NULL;
    bool same = str_eq(before, after);
    free(before);
    free(after);
    if (!ok || !a->auto_thinking || !same) return true;
    resolve_auto_thinking(a, e);
    return true;
}

/* renderAttachmentSourceNotice: the hidden custom message naming the file behind `[Image #index]` */
static json_t *attachment_notice(int index, const char *path) {
    json_t *c = json_obj();
    char idx[16];
    snprintf(idx, sizeof idx, "%d", index);
    json_set_str(c, "index", idx);
    json_set_str(c, "path", path);
    char *r = prompt_render("coding-agent/prompts/system/image-attachment.md", c);
    json_free(c);
    char *t = str_trim(r ? r : "");
    free(r);
    json_t *m = msg_developer_text(t); /* custom messages reach the model as developer turns (convertMessageToLlm) */
    free(t);
    json_set_bool(m, "synthetic", true);
    json_set_str(m, "customType", "image-attachment");
    json_set_str(m, "attribution", "user");
    json_t *d = json_obj();
    json_set_int(d, "index", index);
    json_set_str(d, "path", path);
    json_set(m, "details", d);
    return m;
}

int app_prompt_attachments(app_t *a, const char *text, json_t *attachments) {
    json_t *images = json_arr(), *notices = json_arr(), *e;
    json_arr_foreach(attachments, i, e) {
        json_t *img = json_get(e, "image");
        if (!img) continue;
        json_push(images, json_clone(img));
        const char *path = json_get_str(e, "path");
        if (path && *path) json_push(notices, attachment_notice((int)json_len(images), path));
    }
    json_free(attachments);
    if (!json_len(images)) {
        json_free(images);
        images = NULL;
    }
    return app_prompt_ex(a, text, images, notices);
}

int app_prompt(app_t *a, const char *text, json_t *images) { return app_prompt_ex(a, text, images, NULL); }

void app_steer_attachments(app_t *a, const char *text, json_t *attachments) {
    /* prependNotices: magic keywords ride ahead of a queued message as they do a direct prompt */
    {
        json_t *kn = keywords_notices(a, text), *k;
        json_arr_foreach(kn, ki, k) agent_steer(a->agent, json_clone(k));
        json_free(kn);
    }
    json_t *images = json_arr(), *e;
    json_arr_foreach(attachments, i, e) {
        json_t *img = json_get(e, "image");
        if (!img) continue;
        json_push(images, json_clone(img));
        const char *path = json_get_str(e, "path");
        if (path && *path) agent_steer(a->agent, attachment_notice((int)json_len(images), path));
    }
    json_free(attachments);
    json_t *content = json_arr();
    json_push(content, text_block(text));
    json_t *norm = ai_normalize_images(images, a->model, !settings_bool("images.noAutoResize", false)), *img;
    json_arr_foreach(norm, i, img) json_push(content, json_clone(img));
    json_free(norm);
    json_free(images);
    agent_steer(a->agent, msg_user_content(content));
}

int app_prompt_ex(app_t *a, const char *text, json_t *images, json_t *notices) {
    app_plan_note_user_turn(a);
    app_plan_yolo_arm(a);
    memory_take_prompt_refresh(a);
    maybe_restore_primary(a);
    if (!credential_preflight(a)) {
        json_free(images);
        json_free(notices);
        return APP_PROMPT_REFUSED;
    }
    begin_turn_budget(a, text);
    guards_reset_cycle(a);
    json_t *content = json_arr();
    json_push(content, text_block(text));
    add_mentions(a, text, content);
    /* normalizeModelContextImages: every attached image is resized / re-encoded for the active model */
    json_t *norm = ai_normalize_images(images, a->model, !settings_bool("images.noAutoResize", false)), *img;
    json_arr_foreach(norm, i, img) json_push(content, json_clone(img));
    json_free(norm);
    json_free(images);
    json_t *msgs = json_arr();
    json_t *pr = app_plan_reference_message(a);
    if (pr) json_push(msgs, pr);
    json_t *pm = app_plan_mode_message(a);
    if (pm) json_push(msgs, pm);
    json_t *gm = app_goal_context_message(a);
    if (gm) json_push(msgs, gm);
    a->think_force = a->forced_step == 0; /* the turn's first request (a pending /force directive wins) */
    /* the pending session notices ride with the next user prompt, ahead of the prompt's own preludes: a rewind cuts
     * before the first prelude, and these one-shot notices are never re-queued (omp 304496793d) */
    json_t *xn = xdnotice_take(a); /* the pending tool-command mount delta */
    if (xn) json_push(msgs, xn);
    json_t *rn = head_take_roster_notice(a); /* tools enabled, withdrawn or reshaped since the committed head */
    if (rn) json_push(msgs, rn);
    json_t *mn = app_take_mcp_instructions_notice(a); /* server instructions added, changed or withdrawn */
    if (mn) json_push(msgs, mn);
    json_t *sn = autolearn_take_skill_notice(a); /* skills written or found since the prompt listed them */
    if (sn) json_push(msgs, sn);
    /* magic keywords: hidden user-attributed notices ride ahead of the prompt (and its attachment notices); they are
     * the prompt's preludes, which a rewind of it takes along (promptPrelude) */
    json_t *kn = keywords_notices(a, text), *k;
    json_arr_foreach(kn, i, k) {
        json_t *c = json_clone(k);
        json_set_bool(c, "promptPrelude", true);
        json_push(msgs, c);
    }
    json_free(kn);
    json_t *um = msg_user_typed(content);
    json_arr_foreach(notices, i, img) {
        json_t *c = json_clone(img);
        json_set_bool(c, "promptPrelude", true);
        json_set(c, "timestamp", json_clone(json_get(um, "timestamp"))); /* the request's own time, as omp stamps it */
        json_push(msgs, c);
    }
    json_free(notices);
    json_push(msgs, um);
    if (!apply_auto_thinking(a, text)) {
        json_free(msgs);
        return 0;
    }
    cmp_before_prompt(a, msgs); /* the pending prompt may push the context over the trigger */
    int rc = run_guarded(a, msgs);
    if (rc == 0) {
        maybe_title(a);
        maybe_auto_compact(a);
    }
    return rc;
}

/* ---------- non-builtin slash commands ---------- */

/* the MCP prompt command (buildMCPPromptCommands entry, owned) named by "/<name> ..." */
static json_t *mcp_command_for(app_t *a, const char *text, char **args) {
    *args = NULL;
    if (!a->mcp || !text || text[0] != '/') return NULL;
    char *name;
    if (!commands_parse_invocation(text, &name, args)) return NULL;
    json_t *all = mcp_prompt_commands(a->mcp), *c, *hit = NULL;
    json_arr_foreach(all, i, c) if (!hit && str_eq(json_get_str(c, "name"), name)) hit = json_clone(c);
    json_free(all);
    free(name);
    if (!hit) {
        free(*args);
        *args = NULL;
    }
    return hit;
}

bool app_is_mcp_prompt_command(app_t *a, const char *text) {
    char *args;
    json_t *c = mcp_command_for(a, text, &args);
    free(args);
    json_free(c);
    return c != NULL;
}

char *app_expand_input(app_t *a, const char *text, bool mcp) {
    char *cur = xstrdup(text ? text : "");
    if (cur[0] == '/' && mcp) {
        /* #tryExecuteCustomCommand: the typed tokens become the prompt's arguments (mapPromptArguments); a failure
         * or empty result consumes the input */
        char *args;
        json_t *c = mcp_command_for(a, cur, &args);
        if (c) {
            strvec_t av = commands_parse_args(args);
            json_t *pa = mcp_map_prompt_arguments(json_get(c, "arguments"), &av);
            strvec_free(&av);
            char *err = mcp_prompt_missing(json_get_str(c, "name"), json_get(c, "arguments"), pa), *r = NULL;
            if (err) json_free(pa); /* the server would only answer with an error of its own (omp 684da147f3) */
            else r = mcp_run_prompt(a->mcp, json_get_str(c, "server"), json_get_str(c, "prompt"), pa, &err);
            if (err) notice(a, "error", "Extension \"custom-command:%s\" error: %s", json_get_str(c, "name"), err);
            free(err);
            free(args);
            json_free(c);
            free(cur);
            if (!r || !*r) {
                free(r);
                return NULL;
            }
            cur = r;
        }
    }
    char *err = NULL;
    if (cur[0] == '/') {
        char *r = commands_expand(&a->file_cmds, cur, &err);
        if (r) {
            free(cur);
            cur = r;
        }
    }
    char *t = err ? NULL : prompt_templates_expand(&a->prompt_tpls, cur, &err);
    if (t) {
        free(cur);
        cur = t;
    }
    free(a->expand_error);
    a->expand_error = NULL;
    if (err) { /* a malformed template (TemplateError) fails the prompt */
        notice(a, "error", "%s", err);
        a->expand_error = xasprintf("TemplateError: %s", err);
        free(err);
        free(cur);
        return NULL;
    }
    return cur;
}

char *app_expand_templates(app_t *a, const char *text) {
    char *err = NULL;
    char *t = prompt_templates_expand(&a->prompt_tpls, text, &err);
    if (err) {
        notice(a, "error", "%s", err);
        free(err);
    }
    return t ? t : xstrdup(text ? text : "");
}

const skill_t *app_skill_command(app_t *a, const char *text, skill_invocation_t *inv) {
    memset(inv, 0, sizeof *inv);
    if (!settings_bool("skills.enableSkillCommands", true)) return NULL;
    if (!skill_parse_invocation(text, inv)) return NULL;
    const skill_t *s = discovery_find_skill(&a->disc, inv->name);
    if (!s) skill_invocation_free(inv);
    return s;
}

json_t *app_skill_message(app_t *a, const char *text, json_t *images, char **err) {
    return app_skill_message_ctx(a, text, NULL, images, err);
}

json_t *app_skill_message_ctx(app_t *a, const char *text, const char *context, json_t *images, char **err) {
    *err = NULL;
    skill_invocation_t inv;
    const skill_t *s = app_skill_command(a, text, &inv);
    if (!s) {
        json_free(images);
        return NULL;
    }
    /* buildSkillCommandPrompt: CLI stdin / @file text joins the invocation's args (it never selects the skill) */
    char *ctx = str_trim(context ? context : "");
    if (*ctx) {
        char *args = inv.args && *inv.args ? xasprintf("%s\n%s", ctx, inv.args) : xstrdup(ctx);
        free(inv.args);
        inv.args = args;
    }
    free(ctx);
    char *message;
    json_t *details;
    if (skill_build_user_prompt(s, &inv, &message, &details, err) != 0) {
        skill_invocation_free(&inv);
        json_free(images);
        return NULL;
    }
    json_t *content = json_arr();
    json_push(content, text_block(message));
    json_t *norm = ai_normalize_images(images, a->model, !settings_bool("images.noAutoResize", false)), *img;
    json_arr_foreach(norm, i, img) json_push(content, json_clone(img));
    json_free(norm);
    json_free(images);
    json_t *m = msg_user_content(content);
    json_set_str(m, "customType", "skill-prompt");
    json_set_bool(m, "display", true);
    json_set(m, "details", details);
    json_set_str(m, "attribution", "user");
    free(message);
    skill_invocation_free(&inv);
    return m;
}

int app_prompt_skill(app_t *a, json_t *msg) {
    app_plan_note_user_turn(a);
    app_plan_yolo_arm(a);
    memory_take_prompt_refresh(a);
    maybe_restore_primary(a);
    if (!credential_preflight(a)) {
        json_free(msg);
        return APP_PROMPT_REFUSED;
    }
    guards_reset_cycle(a);
    char *text = ai_message_text(msg);
    const char *args = json_get_str(json_get(msg, "details"), "args");
    json_t *msgs = json_arr();
    json_t *pr = app_plan_reference_message(a);
    if (pr) json_push(msgs, pr);
    json_t *pm = app_plan_mode_message(a);
    if (pm) json_push(msgs, pm);
    json_t *gm = app_goal_context_message(a);
    if (gm) json_push(msgs, gm);
    /* magic keywords read the skill's user args (#dispatchCustomPrompt) */
    json_t *kn = keywords_notices(a, args ? args : ""), *k;
    json_arr_foreach(kn, i, k) json_push(msgs, json_clone(k));
    json_free(kn);
    json_push(msgs, msg);
    if (!apply_auto_thinking(a, text)) {
        free(text);
        json_free(msgs);
        return 0;
    }
    free(text);
    int rc = run_guarded(a, msgs);
    if (rc == 0) {
        maybe_title(a);
        maybe_auto_compact(a);
    }
    return rc;
}

int app_prompt_hidden(app_t *a, const char *text, const char *custom_type) {
    maybe_restore_primary(a);
    if (!credential_preflight(a)) return APP_PROMPT_REFUSED;
    json_t *msgs = json_arr();
    json_t *gm = app_goal_context_message(a);
    if (gm) json_push(msgs, gm);
    json_t *m = msg_user_text(text);
    json_set_bool(m, "synthetic", true);
    json_set_str(m, "customType", custom_type);
    if (str_eq(custom_type, "async-result") && a->job_batch) {
        json_set(m, "details", a->job_batch);
        a->job_batch = NULL;
    }
    json_push(msgs, m);
    guards_reset_cycle(a);
    int rc = run_guarded(a, msgs);
    if (rc == 0) maybe_auto_compact(a);
    return rc;
}

int app_prompt_notice(app_t *a, const char *text) {
    if (!credential_preflight(a)) return APP_PROMPT_REFUSED;
    json_t *msgs = json_arr();
    json_t *m = msg_user_text(text);
    json_set_bool(m, "synthetic", true);
    json_set_str(m, "attribution", "agent");
    json_push(msgs, m);
    guards_reset_cycle(a);
    int rc = run_guarded(a, msgs);
    if (rc == 0) maybe_auto_compact(a);
    return rc;
}

/* isCutOffAssistant: an assistant turn cut off before any text or tool call; no provider replays it */
static bool is_cut_off_assistant(const json_t *m) {
    if (!str_eq(json_get_str(m, "role"), "assistant")) return false;
    const char *stop = json_get_str(m, "stopReason");
    if (!str_eq(stop, "error") && !str_eq(stop, "aborted") && !str_eq(stop, "length")) return false;
    const json_t *blk;
    json_arr_foreach(json_get(m, "content"), j, blk) {
        const char *bt = json_get_str(blk, "type");
        if (str_eq(bt, "text") || str_eq(bt, "toolCall")) return false;
    }
    return true;
}

/* conversationEnd + the cut-off tail + unansweredPrompt (turn-recovery.ts). Sets the tail range; caller holds the lock. */
static bool unanswered_prompt_locked(const json_t *msgs, size_t *tail_out, size_t *end_out) {
    /* conversationEnd: trailing custom messages the user did not author */
    size_t end = json_len(msgs);
    while (end > 0) {
        const json_t *m = json_at(msgs, end - 1);
        if (!str_eq(json_get_str(m, "role"), "custom") || str_eq(json_get_str(m, "attribution"), "user")) break;
        end--;
    }
    size_t tail = end;
    while (tail > 0 && is_cut_off_assistant(json_at(msgs, tail - 1))) tail--;
    *tail_out = tail;
    *end_out = end;
    for (size_t i = tail; i-- > 0;) {
        const json_t *m = json_at(msgs, i);
        const char *role = json_get_str(m, "role");
        if (str_eq(role, "assistant")) {
            if (!is_cut_off_assistant(m)) return false;
        } else if (json_get_bool(m, "sessionSummary", false)) {
            continue; /* a handoff or compaction can leave only the summary: the directive resumes it */
        } else if (str_eq(role, "user") || (str_eq(role, "custom") && str_eq(json_get_str(m, "attribution"), "user") && json_get_bool(m, "display", true)) ||
                   (str_eq(role, "developer") && json_get_bool(m, "userInitiated", false))) {
            return true;
        }
    }
    return false;
}

bool app_has_unanswered_prompt(app_t *a) {
    size_t tail, end;
    pthread_mutex_lock(&a->agent->mu);
    bool r = unanswered_prompt_locked(a->agent->messages, &tail, &end);
    pthread_mutex_unlock(&a->agent->mu);
    return r;
}

/* AgentSession.resume, the `.`/`c` continue shortcut. A prompt the model has not answered yet runs again as is;
 * otherwise the hidden manual-continue directive asks the model to pick its work back up. omc's summaries and
 * user-invoked /skill: prompts are `user` messages, so has_user below covers omp's resumable check. */
int app_resume(app_t *a, char **err) {
    maybe_restore_primary(a);
    pthread_mutex_lock(&a->agent->mu);
    json_t *msgs = a->agent->messages;
    size_t tail, end;
    bool unanswered = unanswered_prompt_locked(msgs, &tail, &end);
    if (unanswered)
        for (size_t i = end; i-- > tail;) json_free(json_arr_remove(msgs, i));
    bool has_user = false;
    const json_t *m;
    json_arr_foreach(msgs, i, m) if (str_eq(json_get_str(m, "role"), "user")) has_user = true;
    pthread_mutex_unlock(&a->agent->mu);
    guards_reset_cycle(a);
    if (unanswered) {
        a->retry_count = 0;
        return agent_continue(a->agent);
    }
    if (!has_user) {
        *err = xstrdup("Nothing to resume");
        return -1;
    }
    char *text = prompt_load("coding-agent/prompts/system/manual-continue.md");
    json_t *dev = msg_developer_text(text ? text : "");
    free(text);
    json_set_str(dev, "attribution", "agent");
    json_set_bool(dev, "synthetic", true);
    json_set_bool(dev, "userInitiated", true);
    json_t *run = json_arr();
    json_push(run, dev);
    int rc = run_guarded(a, run);
    if (rc == 0) maybe_auto_compact(a);
    return rc;
}

json_t *app_user_bash_run(app_t *a, const char *cmd, bool exclude, proc_output_cb on_output, void *ud,
                          volatile sig_atomic_t *cancel) {
    /* sessionShellEnv: the session's id and file reach `!` commands too (omp 2637ea27dc) */
    strvec_t senv = {0};
    tool_session_shell_env(a->env, &senv);
    vec_push(&senv, NULL);
    proc_opts_t o = {.cwd = a->cwd, .env_extra = (const char *const *)senv.v, .timeout_ms = 300000, .merge_stderr = true,
                     .new_session = true, .model_work = true, .cancel = cancel, .on_output = on_output, .ud = ud};
    proc_result_t r;
    int prc = cmd ? proc_shell(cmd, &o, &r) : -1;
    senv.n--;
    strvec_free(&senv);
    if (prc != 0) return NULL;
    /* executeBash: sanitized, column-capped, head/tail elided capture; what does not fit goes to a session log */
    out_sink_opts_t so;
    out_sink_opts_from_settings(&so);
    so.artifact_alloc = a->env->artifacts ? artifacts_alloc_lazy : NULL;
    so.artifact_alloc_ud = a->env->artifacts;
    out_sink_t *sink = out_sink_new(&so);
    out_sink_push(sink, r.out ? r.out : "", r.out_len);
    out_summary_t sum;
    bool cancelled = r.cancelled || r.timed_out;
    out_sink_dump(sink, r.timed_out ? "timed out after 300s" : r.cancelled ? "cancelled" : NULL, &sum);
    out_sink_free(sink);
    int code = r.term_signal ? 128 + r.term_signal : r.exit_code;
    json_t *m = json_obj();
    json_set_str(m, "role", "bashExecution");
    json_set_str(m, "command", cmd);
    json_set_str(m, "output", sum.output);
    if (!cancelled) json_set_int(m, "exitCode", code);
    json_set_bool(m, "cancelled", cancelled);
    json_set_bool(m, "truncated", sum.truncated);
    json_t *meta = NULL;
    out_meta_from_summary(&meta, &sum, "tail", 1, 0);
    if (meta) json_set(m, "meta", meta);
    if (exclude) json_set_bool(m, "excludeFromContext", true);
    json_set_int(m, "timestamp", now_ms());
    /* BashResult fields for RPC callers (dropped when recorded) */
    if (sum.artifact_id) json_set_str(m, "artifactId", sum.artifact_id);
    json_set_int(m, "totalLines", sum.total_lines);
    json_set_int(m, "totalBytes", sum.total_bytes);
    json_set_int(m, "outputLines", sum.output_lines);
    json_set_int(m, "outputBytes", sum.output_bytes);
    if (sum.elided_bytes >= 0) json_set_int(m, "elidedBytes", sum.elided_bytes);
    if (sum.elided_lines >= 0) json_set_int(m, "elidedLines", sum.elided_lines);
    if (sum.column_dropped_bytes > 0) json_set_int(m, "columnDroppedBytes", sum.column_dropped_bytes);
    if (sum.column_truncated_lines > 0) json_set_int(m, "columnTruncatedLines", sum.column_truncated_lines);
    if (sum.column_first > 0) {
        json_t *range = json_obj();
        json_set_int(range, "first", sum.column_first);
        json_set_int(range, "last", sum.column_last);
        json_set(m, "columnTruncatedRange", range);
    }
    if (sum.column_max > 0) json_set_int(m, "columnMax", sum.column_max);
    out_summary_free(&sum);
    proc_result_free(&r);
    return m;
}

void app_record_bash(app_t *a, const json_t *result) {
    json_t *m = json_clone(result);
    static const char *const counters[] = {"artifactId", "totalLines", "totalBytes", "outputLines", "outputBytes", "elidedBytes", "elidedLines",
                                           "columnDroppedBytes", "columnTruncatedLines", "columnTruncatedRange", "columnMax"};
    for (size_t i = 0; i < ARRAY_LEN(counters); i++) json_del(m, counters[i]);
    if (a->session) session_append_message(a->session, m);
    if (!json_get_bool(m, "excludeFromContext", false)) {
        char *t = out_bash_execution_text(m);
        json_t *um = msg_user_text(t);
        json_set_str(um, "sourceRole", "bashExecution"); /* omp keeps the bashExecution message (session stats) */
        agent_append_message(a->agent, um);
        free(t);
    }
    json_free(m);
}

json_t *app_user_python_run(app_t *a, const char *code, bool exclude, volatile sig_atomic_t *cancel) {
    agent_tool_t *t = agent_find_tool(a->agent, "eval");
    if (!t || !t->execute) return NULL;
    /* the eval tool's shared kernel (omp EvalRunner.executePython uses the session's eval executor) */
    json_t *args = json_obj();
    json_set_str(args, "language", "py");
    json_set_str(args, "code", code);
    json_set_int(args, "timeout", 0);
    tool_ctx_t ctx = {.agent = a->agent, .tool_name = "eval", .cancel = cancel, .app = a};
    tool_result_t r = {0};
    t->execute(t, &ctx, args, &r);
    json_free(args);
    const json_t *cell = json_at(json_get_arr(r.details, "cells"), 0);
    bool cancelled = cancel && *cancel;
    json_t *m = json_obj();
    json_set_str(m, "role", "pythonExecution");
    json_set_str(m, "code", code);
    if (cell) json_set_str(m, "output", json_get_str(cell, "output") ? json_get_str(cell, "output") : "");
    else {
        char *txt = tool_result_joined_text(&r);
        json_set_str(m, "output", txt);
        free(txt);
    }
    if (!cancelled) json_set_int(m, "exitCode", r.is_error ? 1 : 0);
    json_set_bool(m, "cancelled", cancelled);
    json_set_bool(m, "truncated", false);
    const json_t *meta = json_get_obj(r.details, "meta");
    if (meta) json_set(m, "meta", json_clone(meta));
    if (exclude) json_set_bool(m, "excludeFromContext", true);
    json_set_int(m, "timestamp", now_ms());
    tool_result_free(&r);
    return m;
}

void app_record_python(app_t *a, const json_t *result) {
    if (a->session) session_append_message(a->session, result);
    if (!json_get_bool(result, "excludeFromContext", false)) {
        char *t = out_python_execution_text(result);
        json_t *um = msg_user_text(t);
        json_set_str(um, "sourceRole", "pythonExecution");
        agent_append_message(a->agent, um);
        free(t);
    }
}

json_t *app_user_bash(app_t *a, const char *cmd, bool exclude) {
    json_t *m = app_user_bash_run(a, cmd, exclude, NULL, NULL, NULL);
    if (m) app_record_bash(a, m);
    return m;
}

/* omp 84f5adc3bb: a new or switched-to conversation starts the tools' conversation state fresh */
static void app_reset_tool_state(app_t *a) {
    tool_env_reset_conversation(a->env);
    if (a->lsp) lsp_manager_reset_ledger(a->lsp);
}

/* omp 345271b1b4: a session transition releases the previous session's eval kernel */
static void app_release_eval(app_t *a) {
    if (!a->agent) return;
    for (size_t i = 0; i < a->agent->all_tools.n; i++)
        if (!strcmp(a->agent->all_tools.v[i]->name, "eval")) eval_release_session(a->agent->all_tools.v[i]);
}

int app_new_session(app_t *a) { return app_new_session_in(a, NULL, NULL); }

int app_new_session_in(app_t *a, const char *session_dir, const char *new_id) {
    app_plan_clear_transient(a); /* the reconciler on a session switch: a fresh session has no plan mode */
    cmp_cancel_speculation(a);
    session_t *ns = a->opts.no_session ? session_in_memory(a->cwd)
                                       : session_create(a->cwd, session_dir ? session_dir : a->opts.session_dir);
    if (new_id) session_set_id(ns, new_id);
    session_free(a->session);
    a->session = ns;
    app_bind_artifacts(a, NULL);
    app_bind_local(a);
    /* newSession: plan reference back to the default, unsent */
    a->plan_reference_sent = false;
    free(a->plan_reference_path);
    a->plan_reference_path = NULL;
    a->plan_reference_approved = false;
    agent_replace_messages(a->agent, json_arr());
    ttsr_reset_session(a->ttsr); /* the new transcript has no TTSR repeat history (omp ec0f18532e) */
    xdnotice_reset_announced(a);
    head_restart(a);
    app_set_agent_session_id(a, xstrdup(session_id(ns)));
    char *label = app_model_label(a);
    session_append_model_change(ns, label, NULL);
    session_append_thinking_change(ns, effort_name(a->thinking));
    app_append_service_tier_entry(a);
    free(label);
    a->title_done = false;
    a->total_cost = 0;
    a->subagent_cost = 0;
    costgate_reseed(a);
    a->last_context_tokens = 0;
    json_free(a->env->todo.phases);
    a->env->todo.phases = json_arr();
    app_reset_tool_state(a);
    app_goal_restore(a);
    prewalk_new_session(a);
    app_release_eval(a);
    return 0;
}

int app_switch_session(app_t *a, const char *path, char **err) {
    session_t *s = session_open(path, err);
    if (!s) return -1; /* a failed switch keeps the current session and its lease */
    cmp_cancel_speculation(a);
    session_hand_over_lease(a->session, s); /* a reload of this session keeps its lease without a gap */
    session_free(a->session);
    a->session = s;
    app_bind_artifacts(a, NULL);
    app_bind_local(a);
    app_set_agent_session_id(a, xstrdup(session_id(s)));
    load_session_into_agent_as(a, true);
    head_restart(a);
    app_note_folder(a);
    a->title_done = s->title != NULL;
    costgate_reseed(a);
    app_reset_tool_state(a);
    app_goal_restore(a);
    app_release_eval(a);
    return 0;
}

int app_fork_from(app_t *a, const char *entry_id, const char *trigger, char **err) {
    /* a whole-session fork keeps this recovery state running under the fresh id (reanchorServedAttribution) */
    bool whole = !entry_id || str_eq(entry_id, a->session->leaf_id);
    bool omitted = a->demoted_omitted_for && str_eq(a->demoted_omitted_for, session_id(a->session));
    cmp_cancel_speculation(a);
    session_t *ns = session_fork(a->session, entry_id, a->opts.session_dir, trigger);
    if (!ns) {
        *err = xstrdup("fork failed");
        return -1;
    }
    /* the copied artifacts carry the subagent tree, so its spend counts in the fork's baseline */
    session_set_fork_baseline(ns, a->subagent_cost);
    if (whole && omitted) {
        free(a->demoted_omitted_for);
        a->demoted_omitted_for = xstrdup(session_id(ns));
    }
    char *old_dir = a->env->artifacts && artifacts_dir(a->env->artifacts) ? xstrdup(artifacts_dir(a->env->artifacts)) : NULL;
    session_free(a->session);
    a->session = ns;
    app_bind_artifacts(a, old_dir);
    free(old_dir);
    load_session_into_agent(a);
    head_restart(a);
    app_release_eval(a);
    return 0;
}

/* AgentSession.branchFromBtw: a new session file forked at `leaf_id` holding the /btw question and its answer */
int app_branch_from_btw(app_t *a, const char *question, const json_t *images, const json_t *assistant,
                        const char *leaf_id, const char *session_id_, char **err) {
    if (!a->session || !a->session->file || !a->session->persist) {
        *err = xstrdup("session is not persisted");
        return -1;
    }
    if (!leaf_id || !str_eq(session_id(a->session), session_id_) || !str_eq(a->session->leaf_id, leaf_id)) {
        *err = xstrdup("session changed since /btw started");
        return -1;
    }
    if (agent_is_running(a->agent)) {
        *err = xstrdup("Cannot branch /btw while the agent is running");
        return -1;
    }
    cmp_cancel_speculation(a);
    agent_clear_queues(a->agent);
    session_t *ns = session_fork(a->session, leaf_id, a->opts.session_dir, "btw");
    if (!ns) {
        *err = xstrdup("fork failed");
        return -1;
    }
    session_set_fork_baseline(ns, 0); /* no artifacts are copied, so no subagent spend is carried into the branch */
    char *old_dir = a->env->artifacts && artifacts_dir(a->env->artifacts) ? xstrdup(artifacts_dir(a->env->artifacts)) : NULL;
    session_free(a->session);
    a->session = ns;
    app_bind_artifacts(a, old_dir);
    free(old_dir);
    json_t *content = json_arr(), *img;
    json_push(content, text_block(question));
    json_arr_foreach(images, i, img) json_push(content, json_clone(img));
    json_t *um = msg_user_content(content);
    json_set_str(um, "attribution", "user");
    session_append_message(a->session, um);
    json_free(um);
    /* sanitizeAssistantForReparentedHistory: replay-bound signatures and provider payloads go */
    json_t *am = json_clone(assistant), *blocks = json_arr(), *blk;
    json_arr_foreach(json_get(assistant, "content"), i, blk) {
        const char *t = json_get_str(blk, "type");
        if (str_eq(t, "redactedThinking") || str_eq(t, "anthropicServerTool")) continue;
        if (str_eq(t, "thinking")) {
            json_t *b = json_obj();
            json_set_str(b, "type", "thinking");
            json_set_str(b, "thinking", json_get_str(blk, "thinking") ? json_get_str(blk, "thinking") : "");
            if (json_get(blk, "summary")) json_set(b, "summary", json_clone(json_get(blk, "summary")));
            if (json_get_bool(blk, "narration", false)) json_set_bool(b, "narration", true);
            json_push(blocks, b);
            continue;
        }
        json_push(blocks, json_clone(blk));
    }
    json_set(am, "content", blocks);
    json_del(am, "providerPayload");
    session_append_message(a->session, am);
    json_t *u = json_get(am, "usage");
    int64_t ctx = json_get_int(u, "input", 0) + json_get_int(u, "cacheRead", 0) + json_get_int(u, "cacheWrite", 0) +
                  json_get_int(u, "output", 0);
    a->last_context_tokens = ctx > 0 ? ctx : 0; /* the branched answer's usage is the context gauge */
    json_free(am);
    load_session_into_agent(a);
    head_restart(a);
    advisor_reset(a->advisor);
    return 0;
}

json_t *app_stats(app_t *a) {
    json_t *o = json_obj();
    int64_t in = 0, out = 0, cr = 0, cw = 0;
    int user = 0, asst = 0, tools = 0;
    json_t *m;
    json_arr_foreach(a->agent->messages, i, m) {
        const char *role = json_get_str(m, "role");
        if (session_message_is_user(m)) user++;
        else if (str_eq(role, "toolResult")) tools++;
        else if (str_eq(role, "assistant")) {
            asst++;
            json_t *u = json_get(m, "usage");
            in += json_get_int(u, "input", 0);
            out += json_get_int(u, "output", 0);
            cr += json_get_int(u, "cacheRead", 0);
            cw += json_get_int(u, "cacheWrite", 0);
        }
    }
    json_set_int(o, "userMessages", user);
    json_set_int(o, "assistantMessages", asst);
    json_set_int(o, "toolResults", tools);
    json_set_int(o, "input", in);
    json_set_int(o, "output", out);
    json_set_int(o, "cacheRead", cr);
    json_set_int(o, "cacheWrite", cw);
    json_set_num(o, "cost", a->total_cost);
    json_set_int(o, "contextTokens", a->last_context_tokens);
    json_set_int(o, "contextWindow", a->model ? a->model->context_window : 0);
    json_set_num(o, "contextPercent",
                 a->model && a->model->context_window ? 100.0 * (double)a->last_context_tokens / (double)a->model->context_window : 0);
    if (a->session->file) json_set_str(o, "sessionFile", a->session->file);
    json_set_str(o, "sessionId", session_id(a->session));
    return o;
}

/* ---------- subagents ---------- */

typedef struct {
    volatile sig_atomic_t *pc;
    agent_t *ag;
    volatile int done;
} watch_ctx_t;

static void *cancel_watch(void *x) {
    watch_ctx_t *w = x;
    while (!w->done) {
        if (*w->pc) {
            agent_abort(w->ag);
            break;
        }
        sleep_ms(50);
    }
    return NULL;
}

app_t *app_subagent_new(app_t *parent, const char *agent_name, const char *model_override, const char *append_prompt,
                        char **err) {
    return app_subagent_new_at(parent, agent_name, model_override, append_prompt, NULL, err);
}

/* resolveAgentModelPatterns: the request model, task.agentModelOverrides[agent], the agent's own `model` (bar
 * session-inheriting aliases), else the parent's active model */
strvec_t app_agent_model_patterns(app_t *parent, const char *an, const json_t *def, const char *model_override) {
    char *source;
    strvec_t pats = mr_agent_configured_patterns(an, def, model_override, &source);
    free(source);
    if (!pats.n) {
        strvec_free(&pats);
        char *label = app_model_label(parent);
        pats = mr_configured_patterns(label);
        free(label);
    }
    return pats;
}

app_t *app_subagent_new_at(app_t *parent, const char *agent_name, const char *model_override, const char *append_prompt,
                           const char *session_file, char **err) {
    app_opts_t o = {0};
    o.session_file = session_file;
    o.cwd = parent->cwd;
    char *label = app_model_label(parent);
    json_t *defs = agent_defs_load(parent->cwd);
    json_t *def = json_get(defs, agent_name ? agent_name : "task");
    /* resolveAgentModelSelection: the first pattern that resolves over the available models
     * (resolveModelOverrideWithAuthFallback) */
    strvec_t pats = app_agent_model_patterns(parent, agent_name ? agent_name : "task", def, model_override);
    mr_result_t sel;
    char *chosen = NULL;
    if (mr_resolve_override(&pats, &sel)) {
        char *k = mr_model_key(sel.model);
        chosen = sel.explicit_level ? mr_selector_with_level(k, sel.level) : xstrdup(k);
        free(k);
    }
    mr_result_clear(&sel);
    strvec_free(&pats);
    o.model = chosen ? chosen : label;
    o.append_system_prompt = append_prompt ? append_prompt : json_get_str(def, "body");
    /* task.agentMcp replaces the frontmatter `mcp:` declaration (agents without an entry keep theirs); a child never
     * sees a server its spawner could not (intersectMCPServers). No server left: no MCP at all (enableMCP). */
    const char *an = agent_name ? agent_name : "task";
    json_t *mcp_overrides = settings_get("task.agentMcp");
    json_t *declared = json_is_obj(mcp_overrides) && json_get(mcp_overrides, an) ? agent_mcp_parse(json_get(mcp_overrides, an))
                       : json_get(def, "mcp")                                    ? json_clone(json_get(def, "mcp"))
                                                                                  : NULL;
    if (json_len(declared) && parent->mcp) { /* only the declared names are looked up */
        json_t *x;
        json_arr_foreach(declared, i, x) if (!mcp_has_server(parent->mcp, json_sv(x)))
            LOGW("Agent mcp declaration names unknown MCP servers: agent=%s server=%s", an, json_sv(x));
    }
    const json_t *inherited = parent->agent->mcp_servers;
    json_t *mcp_scope = declared;
    if (inherited) {
        mcp_scope = json_arr();
        const json_t *from = declared ? declared : inherited, *x;
        json_arr_foreach(from, i, x) {
            if (mcp_server_granted(inherited, json_sv(x))) json_push_str(mcp_scope, json_sv(x));
        }
        json_free(declared);
    }
    o.no_mcp = mcp_scope && !json_len(mcp_scope); /* never connects servers of its own either */
    o.mcp = o.no_mcp ? NULL : parent->mcp;
    o.mcp_servers = mcp_scope;
    o.mcp_seed_scope = parent->agent->mcp_scope;
    o.lsp = parent->lsp;
    strvec_t tools = {0};
    json_t *tl = json_get_arr(def, "tools"), *tn;
    json_arr_foreach(tl, i, tn) if (json_is_str(tn)) strvec_push(&tools, json_sv(tn));
    if (tools.n) o.tools = &tools;
    o.no_tools = parent->opts.no_tools; /* restrictToolNames: subagents inherit the restriction */
    o.no_session = true;
    o.subagent = true;
    o.auto_approve = parent->opts.auto_approve;
    o.subagent_depth = parent->env->subagent_depth + 1;
    o.no_context_files = false;
    /* `memory: false` (executor.ts MEMORY_OFF_SETTINGS): memory.backend off and autolearn off for this child */
    json_t *memv = json_get(def, "memory");
    o.no_memory = json_is_bool(memv) && !memv->u.b;
    /* `skills`: the allowlist the child's skill list is filtered by (absent: every skill) */
    json_t *allow = json_is_arr(json_get(def, "skills")) ? json_clone(json_get(def, "skills")) : NULL;
    /* tier.subagent: inherit the parent's live per-family tiers (tracks /fast), or one tier for every family */
    ai_service_tiers_t parent_tiers, child_tiers;
    pthread_mutex_lock(&parent->tier_mu);
    parent_tiers = parent->tiers;
    pthread_mutex_unlock(&parent->tier_mu);
    modelctl_tiers_for_setting(settings_str("tier.subagent", "inherit"), &parent_tiers, &child_tiers);
    o.service_tiers = &child_tiers;
    strvec_t roots = session_additional_dirs(parent->session); /* forwarded to subagents (ToolSession) */
    o.add_dirs = &roots;
    bool revived = session_file && fs_exists(session_file);
    app_t *child = app_create(&o, err);
    strvec_free(&roots);
    free(label);
    free(chosen);
    strvec_free(&tools);
    json_free(defs);
    json_free(mcp_scope);
    if (!child) {
        json_free(allow);
        return NULL;
    }
    if (allow) { /* executor.ts subagentSkills: the child lists only what the agent's allowlist admits */
        discovery_keep_skills(&child->disc, allow);
        discovery_keep_skills(&child->prompt_skills, allow);
        child->skill_allow = allow;
        app_rebuild_system_prompt(child);
    }
    postmortem_set_spawner(child, parent);
    costgate_attach_subagent(child);
    /* subagents share the parent's artifact id space and directory (omp adoptArtifactManager) */
    artifacts_unref(child->env->artifacts);
    child->env->artifacts = artifacts_ref(parent->env->artifacts);
    app_bind_local(child); /* the parent's local:// root (spills included) */
    /* task.capEffortAtParent (default on): the spawner's effective effort (its resolved level under auto) caps every
     * level the child resolves to; a spawner thinking off spawns it with thinking off; one without an effort surface
     * leaves it uncapped (omp 2a37f428c5, e714a46861). Off, the child starts at the spawner's selector, uncapped. */
    bool cap = settings_bool("task.capEffortAtParent", true);
    bool parent_off = cap && parent->model && parent->model->reasoning && parent->thinking == EFFORT_OFF;
    if (cap && parent->model && parent->model->reasoning && !parent_off) child->effort_ceiling = (int)parent->thinking;
    bool saved = false; /* a revived one keeps the level its transcript restored, also one the user set above the ceiling */
    json_t *path = revived ? session_current_path(child->session) : NULL, *pe;
    json_arr_foreach(path, i, pe) saved |= str_eq(json_get_str(pe, "type"), "thinking_level_change");
    json_free(path);
    if (saved) return child;
    child->thinking = app_cap_effort(child, child->model, parent->thinking);
    child->agent->thinking = child->thinking;
    child->auto_thinking = parent->auto_thinking && !parent_off;
    child->auto_resolved = child->auto_thinking ? parent->auto_resolved : -1;
    return child;
}

char *app_run_subagent(tool_env_t *env, const char *agent_name, const char *assignment, const char *context,
                       json_t **details, volatile sig_atomic_t *cancel) {
    app_t *parent = env->session;
    char *err = NULL;
    app_t *child = app_subagent_new(parent, agent_name, NULL, NULL, &err);
    if (!child) {
        char *r = xasprintf("Failed to start subagent: %s", err ? err : "?");
        free(err);
        return r;
    }
    sb_t p = SB_INIT;
    if (agent_name && *agent_name) sb_appendf(&p, "You are the `%s` subagent.\n\n", agent_name);
    if (context && *context) sb_appendf(&p, "<context>\n%s\n</context>\n\n", context);
    sb_append(&p, assignment ? assignment : "");
    /* propagate cancellation */
    volatile sig_atomic_t *pc = cancel;
    pthread_t watcher;
    watch_ctx_t wc = {pc, child->agent, 0};
    bool watching = pc && pthread_create(&watcher, NULL, cancel_watch, &wc) == 0;
    free(child->cost_refusal);
    child->cost_refusal = NULL;
    bool refused = app_prompt(child, sb_cstr(&p), NULL) == APP_PROMPT_REFUSED;
    wc.done = 1;
    if (watching) pthread_join(watcher, NULL);
    sb_free(&p);
    const json_t *last = last_assistant(child->agent->messages);
    char *text = last ? ai_message_text(last) : xstrdup("");
    if (details) {
        *details = app_stats(child);
        json_set_str(*details, "agent", agent_name ? agent_name : "task");
        if (refused && child->prompt_refusal) json_set_str(*details, "error", child->prompt_refusal);
        else if (last && json_get_str(last, "errorMessage")) json_set_str(*details, "error", json_get_str(last, "errorMessage"));
        else if (child->cost_refusal && !child->agent->cancel) json_set_str(*details, "error", child->cost_refusal);
    }
    costgate_merge_child(parent, child->total_cost);
    app_free(child);
    return text;
}

/* ---------- workspace and session lifecycle (WP-21) ---------- */

int app_fresh_session(app_t *a) {
    if (agent_is_running(a->agent)) return -1;
    cmp_cancel_speculation(a);
    pthread_mutex_lock(&a->mu);
    int n = (int)a->provider_states.n;
    strvec_free(&a->provider_states);
    memset(&a->provider_states, 0, sizeof a->provider_states);
    pthread_mutex_unlock(&a->mu);
    /* a fresh provider session id: prompt-cache keys and server-side conversations start over */
    app_set_agent_session_id(a, uuid_v7());
    return n;
}

char *app_resolve_user_path(app_t *a, const char *p) {
    const char *s = p ? p : "";
    /* expandPath: a stray leading ':' before a path shape, an '@' before an absolute / ~ path, file:// */
    if (s[0] == ':' && (s[1] == '/' || s[1] == '~' || str_starts(s + 1, "./") || str_starts(s + 1, "../"))) s++;
    if (s[0] == '@' && (s[1] == '/' || s[1] == '~')) s++;
    if (str_starts(s, "file://")) s += 7;
    bool slashes = *s != 0;
    for (const char *q = s; *q; q++) slashes &= *q == '/';
    if (slashes) return xstrdup(a->cwd);
    return path_abs(s, a->cwd);
}

/* workspaceDirectoryLines: the working directory first and marked, one per line, each after `indent` */
char *app_workspace_dir_lines(app_t *a, const char *indent) {
    sb_t b = SB_INIT;
    sb_appendf(&b, "%s%s (working directory)", indent, a->cwd);
    strvec_t roots = session_additional_dirs(a->session);
    for (size_t i = 0; i < roots.n; i++) sb_appendf(&b, "\n%s%s", indent, roots.v[i]);
    strvec_free(&roots);
    return sb_detach(&b);
}

char *app_workspace_dirs_text(app_t *a, const char *note) {
    char *lines = app_workspace_dir_lines(a, "  ");
    char *r = note ? xasprintf("%s\nWorkspace directories:\n%s", note, lines) : xasprintf("Workspace directories:\n%s", lines);
    free(lines);
    return r;
}

int app_add_workspace_dir(app_t *a, const char *dir, char **resolved, char **err) {
    int rc = session_add_workspace_dir(a->session, dir, resolved, err);
    if (rc > 0) app_rebuild_system_prompt(a); /* refreshBaseSystemPrompt */
    return rc;
}

int app_remove_workspace_dir(app_t *a, const char *dir, char **resolved) {
    int rc = session_remove_workspace_dir(a->session, dir, resolved);
    if (rc > 0) app_rebuild_system_prompt(a);
    return rc;
}

/* applyCwdChange: everything derived from the working directory follows it */
static void app_apply_cwd(app_t *a, const char *cwd) {
    free(a->cwd);
    a->cwd = xstrdup(cwd);
    free(a->env->cwd);
    a->env->cwd = xstrdup(cwd);
    settings_reload_for_cwd(cwd);
    a->env->settings = settings_effective();
    discovery_free(&a->disc);
    discover_all(cwd, &a->disc, a->opts.no_context_files, a->opts.no_skills, a->opts.no_rules);
    discovery_add_explicit_skills(&a->disc, &a->skill_paths);
    a->env->disc = &a->disc;
    ttsr_free(a->ttsr);
    a->ttsr = ttsr_new(&a->disc);
    if (!a->opts.subagent) {
        commands_free(&a->file_cmds);
        commands_load(cwd, &a->file_cmds);
        prompt_templates_free(&a->prompt_tpls);
        prompt_templates_load(cwd, &a->prompt_tpls);
        app_bind_artifacts(a, NULL);
    }
    app_bind_local(a);
    app_rebuild_system_prompt(a);
}

int app_move(app_t *a, const char *dir, char **err) {
    *err = NULL;
    char *target = path_abs(dir, a->cwd);
    char *prev = xstrdup(a->cwd);
    int rc = -1;
    char *merr = NULL;
    if (session_move(a->session, target, &merr) != 0) {
        *err = xasprintf("Move failed: %s", merr ? merr : "unknown error");
        goto out;
    }
    if (chdir(target) != 0) {
        *err = xasprintf("Cannot change working directory to %s: %s", target, strerror(errno));
        char *rerr = NULL;
        session_move(a->session, prev, &rerr); /* nothing committed: the session goes back */
        free(rerr);
        goto out;
    }
    app_apply_cwd(a, target);
    rc = 0;
out:
    free(merr);
    free(target);
    free(prev);
    return rc;
}

/* a displayed custom message of `type` with `body` and details {fromCwd, cwd}: the transcript entry, the context
 * message and the painted message (owned) */
static json_t *announce_folder(app_t *a, const char *type, const char *body, const char *from_cwd, const char *cwd) {
    json_t *det = json_obj();
    json_set_str(det, "fromCwd", from_cwd);
    json_set_str(det, "cwd", cwd);
    if (a->session) {
        json_t *e = json_obj();
        json_set_str(e, "type", "custom_message");
        json_set_str(e, "customType", type);
        json_set_str(e, "content", body);
        json_set_bool(e, "display", true);
        json_set(e, "details", json_clone(det));
        session_append_entry(a->session, e);
    }
    json_t *m = msg_user_text(body);
    json_set_str(m, "customType", type);
    json_set_bool(m, "display", true);
    json_set(m, "details", json_clone(det));
    agent_append_message(a->agent, m);
    json_t *shown = json_obj();
    json_set_str(shown, "role", "custom");
    json_set_str(shown, "customType", type);
    json_set_str(shown, "content", body);
    json_set_bool(shown, "display", true);
    json_set(shown, "details", det);
    return shown;
}

/* session-move-notice.ts announceSessionMove: a displayed `session-move` custom message (prompts/session/move.md)
 * so the model reads where the session now lives; the transcript entry and the context message. Returns the message
 * (owned) for a host that paints it. */
bool app_move_is_quiet(app_t *a) {
    pthread_mutex_lock(&a->agent->mu);
    bool empty = json_len(a->agent->messages) == 0 && !a->agent->running;
    pthread_mutex_unlock(&a->agent->mu);
    return empty;
}

json_t *app_announce_move(app_t *a, const char *from_cwd, const char *cwd) {
    json_t *det = json_obj();
    json_set_str(det, "fromCwd", from_cwd);
    json_set_str(det, "cwd", cwd);
    char *raw = prompt_render("coding-agent/prompts/session/move.md", det), *body = str_trim(raw ? raw : "");
    free(raw);
    json_free(det);
    json_t *shown = announce_folder(a, "session-move", body, from_cwd, cwd);
    free(body);
    return shown;
}

/* omc-only (/switch-folder): the session is listed in several folders and now runs in `cwd`, while the files of
 * `from_cwd` stay where they are, so earlier paths are not remapped as a move's are */
json_t *app_announce_switch_folder(app_t *a, const char *from_cwd, const char *cwd) {
    char *body = xasprintf("This session now works in `%s`; it last worked in `%s`. That folder still exists and keeps "
                           "its own files: paths from earlier turns under `%s` refer to it, not to `%s`. Check files "
                           "under `%s` before relying on what earlier turns found.",
                           cwd, from_cwd, from_cwd, cwd, cwd);
    json_t *shown = announce_folder(a, "session-folder", body, from_cwd, cwd);
    free(body);
    return shown;
}

/* details.cwd of the newest `session-move` / `session-folder` message on the current branch (owned), NULL none */
static char *last_folder_cwd(app_t *a) {
    json_t *path = session_current_path(a->session), *e;
    char *cwd = NULL;
    for (size_t i = json_len(path); i-- > 0 && !cwd;) {
        e = json_at(path, i);
        const char *t = json_get_str(e, "customType");
        if (str_eq(json_get_str(e, "type"), "custom_message") && (str_eq(t, "session-move") || str_eq(t, "session-folder"))) {
            const char *c = json_get_str(json_get_obj(e, "details"), "cwd");
            if (c) cwd = xstrdup(c);
        }
    }
    json_free(path);
    return cwd;
}

/* the folder's session dir the /resume picker lists (always the cwd's, as ui/sessions.c sess_load) */
char *app_session_dir_here(app_t *a) { return session_dir_for_cwd(a->cwd); }

bool app_note_folder(app_t *a) {
    if (!a->session || !a->session->persist) return false;
    char *prev = last_folder_cwd(a);
    if (!prev) { /* no folder notice yet: a session this folder lists through a link last worked where it was made */
        char *here = app_session_dir_here(a);
        if (session_linked_in(here, session_id(a->session))) prev = xstrdup(session_cwd(a->session));
        free(here);
    }
    char *p = prev ? path_abs(prev, NULL) : NULL, *c = path_abs(a->cwd, NULL);
    json_t *shown = p && strcmp(p, c) != 0 ? app_announce_switch_folder(a, p, c) : NULL;
    bool noted = shown != NULL;
    json_free(shown); /* hosts paint it from the session's entries */
    free(prev);
    free(p);
    free(c);
    return noted;
}
