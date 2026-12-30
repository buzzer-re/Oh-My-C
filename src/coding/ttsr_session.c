/* ttsr_session.c - TTSR in a running session (omp session/ttsr-coordinator.ts): the agent hooks, delivery of reminders,
 * the injected-rule records of the session file, and the judge's answers to `question` rules. See ttsr.h. */
#include "ttsr.h"

#include "coding/app.h"
#include "coding/evalhost.h"
#include "config/settings.h"
#include "session/session.h"
#include "tools/interceptor.h"
#include "tools/tools.h"

/* how long a finishing run waits for judgments under way; later verdicts still arrive on their own */
#define JUDGED_SETTLE_TIMEOUT_MS 5000

struct ttsr_session {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int judging;         /* judgments under way, one thread each */
    unsigned generation; /* the transcript they are about */
    volatile sig_atomic_t cancel;
    sb_t idle;       /* warnings waiting for the turn a wake starts */
    json_t *journal; /* a kept interrupt's reminder, recorded once the interrupted turn is */
};

static ttsr_env_t env_of(const app_t *a) {
    return (ttsr_env_t){.cwd = a->cwd, .edit_mode = a->env ? a->env->edit_mode : NULL};
}

ttsr_t *app_ttsr(app_t *a) { return a && settings_bool("ttsr.enabled", true) ? a->ttsr : NULL; }

void ttsr_message_outputs(app_t *a, const json_t *assistant, ttsr_outputs_t *out) {
    ttsr_env_t env = env_of(a);
    ttsr_env_outputs(&env, assistant, out);
}

void ttsr_session_init(app_t *a) {
    struct ttsr_session *s = xcalloc(1, sizeof *s);
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->cv, NULL);
    a->ttsr_session = s;
    a->ttsr = ttsr_new(&a->disc);
}

/* wait until no judgment runs; false when the time (ms, -1: no limit) or `*stop` ends the wait first */
static bool wait_judgments(struct ttsr_session *s, int64_t ms, volatile sig_atomic_t *stop) {
    int64_t deadline = mono_ms() + ms;
    pthread_mutex_lock(&s->mu);
    while (s->judging && !(stop && *stop) && (ms < 0 || mono_ms() < deadline)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&s->cv, &s->mu, &ts);
    }
    bool done = !s->judging;
    pthread_mutex_unlock(&s->mu);
    return done;
}

void ttsr_session_settle(app_t *a) {
    if (!wait_judgments(a->ttsr_session, JUDGED_SETTLE_TIMEOUT_MS, &a->agent->cancel)) LOGD("ttsr: judged rules unsettled at yield");
}

void ttsr_session_free(app_t *a) {
    struct ttsr_session *s = a->ttsr_session;
    if (!s) return;
    s->cancel = 1;
    wait_judgments(s, -1, NULL);
    pthread_mutex_destroy(&s->mu);
    pthread_cond_destroy(&s->cv);
    sb_free(&s->idle);
    json_free(s->journal);
    free(s);
    a->ttsr_session = NULL;
}

/* ---------- announcing and recording ---------- */

/* the ttsr_triggered session event; hosts without structured events get the rule names as a notice. Takes `rules`. */
static void announce(app_t *a, json_t *rules) {
    if (!rules) return;
    sb_t names = SB_INIT;
    json_t *x, *ev = json_obj();
    json_arr_foreach(rules, i, x) sb_appendf(&names, "%s%s", i ? ", " : "", json_get_str(x, "name"));
    json_set_str(ev, "type", "ttsr_triggered");
    json_set(ev, "rules", rules);
    if (!app_emit(a, ev)) app_notice(a, "warning", "Injecting rule: %s", sb_cstr(&names));
    sb_free(&names);
}

/* appendTtsrInjection */
static void record(app_t *a, const json_t *names) {
    if (!json_len(names) || !a->session) return;
    json_t *e = json_obj();
    json_set_str(e, "type", "ttsr_injection");
    json_set(e, "injectedRules", json_clone(names));
    session_append_entry(a->session, e);
}

/* the hidden `ttsr-injection` message carrying a reminder. Takes `details`. */
static json_t *injection(const char *text, json_t *details) {
    json_t *m = msg_developer_text(text);
    json_set_str(m, "attribution", "agent");
    json_set_str(m, "customType", "ttsr-injection");
    json_set_bool(m, "display", false);
    json_set(m, "details", details);
    return m;
}

static void journal_injection(app_t *a, const json_t *msg) {
    if (!a->session) return;
    char *text = ai_message_text(msg);
    json_t *e = json_obj();
    json_set_str(e, "type", "custom_message");
    json_set_str(e, "customType", "ttsr-injection");
    json_set_str(e, "content", text);
    json_set_bool(e, "display", false);
    json_set(e, "details", json_clone(json_get(msg, "details")));
    json_set_str(e, "attribution", "agent");
    session_append_entry(a->session, e);
    free(text);
    record(a, json_get(json_get(msg, "details"), "rules"));
}

void ttsr_session_delivered(app_t *a, const json_t *details) {
    const json_t *names = json_get(details, "rules");
    ttsr_mark(a->ttsr, names);
    record(a, names);
}

void ttsr_session_restore(app_t *a) {
    json_t *path = session_current_path(a->session), *e;
    json_arr_foreach(path, i, e) if (str_eq(json_get_str(e, "type"), "ttsr_injection")) ttsr_restore(a->ttsr, json_get(e, "injectedRules"));
    json_free(path);
}

void ttsr_session_replaced(app_t *a) {
    struct ttsr_session *s = a->ttsr_session;
    pthread_mutex_lock(&s->mu);
    s->generation++;
    sb_clear(&s->idle);
    pthread_mutex_unlock(&s->mu);
    ttsr_reset_session(a->ttsr);
}

/* ---------- the stream and its interrupt ---------- */

int ttsr_session_stream(app_t *a, agent_t *ag, const ai_event_t *ev) {
    ttsr_env_t env = env_of(a);
    json_t *triggered = NULL;
    bool interrupt = ttsr_on_event(a->ttsr, &env, ev, &triggered);
    if (interrupt) {
        a->ttsr_interrupting = true;
        free(ag->interrupt_reason);
        ag->interrupt_reason = ttsr_abort_reason(a->ttsr);
    }
    announce(a, triggered);
    return interrupt ? AGENT_STREAM_INTERRUPT : AGENT_STREAM_CONTINUE;
}

bool ttsr_session_ready(app_t *a, agent_t *ag, json_t *assistant) {
    const char *stop = json_get_str(assistant, "stopReason");
    if (str_eq(stop, "error") || str_eq(stop, "aborted")) return false;
    ttsr_env_t env = env_of(a);
    json_t *triggered = NULL;
    bool interrupt = ttsr_check_message(a->ttsr, &env, assistant, &triggered);
    if (interrupt) {
        a->ttsr_interrupting = true;
        free(ag->interrupt_reason);
        ag->interrupt_reason = ttsr_abort_reason(a->ttsr);
    }
    announce(a, triggered);
    return interrupt;
}

int ttsr_session_interrupted(app_t *a, agent_t *ag, json_t **append) {
    ttsr_env_t env = env_of(a);
    json_t *details = NULL;
    char *text = ttsr_take_interrupt(a->ttsr, &env, &details);
    a->ttsr_interrupting = false;
    if (!text) return AGENT_RETRY_NONE;
    json_t *msg = injection(text, details);
    free(text);
    if (str_eq(settings_str("ttsr.contextMode", "discard"), "keep")) {
        json_free(a->ttsr_session->journal);
        a->ttsr_session->journal = json_clone(msg);
        *append = msg;
        return AGENT_RETRY_CONTINUE;
    }
    journal_injection(a, msg);
    agent_append_message(ag, msg);
    return AGENT_RETRY_REPLAY;
}

void ttsr_session_turn_end(app_t *a) {
    json_t *msg = a->ttsr_session->journal;
    a->ttsr_session->journal = NULL;
    if (msg) journal_injection(a, msg);
    json_free(msg);
    ttsr_turn_end(a->ttsr);
}

/* ---------- tool reminders ---------- */

void ttsr_session_after_tool(app_t *a, agent_t *ag, const char *tool_call_id) {
    ttsr_env_t env = env_of(a);
    json_t *names = NULL;
    char *text = ttsr_take_tool_reminder(a->ttsr, &env, tool_call_id, &names);
    if (!text) return;
    record(a, names);
    agent_add_tool_context(ag, tool_call_id, text);
    json_free(names);
    free(text);
}

bool ttsr_session_bridged_call(app_t *a, const json_t *call, char **reason) {
    ttsr_env_t env = env_of(a);
    json_t *triggered = NULL, *names = NULL;
    bool refuse = ttsr_check_call(a->ttsr, &env, call, reason, &triggered, &names);
    announce(a, triggered);
    record(a, names);
    json_free(names);
    return refuse;
}

char *ttsr_session_bridged_reminder(app_t *a, const char *tool_call_id) {
    ttsr_env_t env = env_of(a);
    json_t *names = NULL;
    char *text = ttsr_take_tool_reminder(a->ttsr, &env, tool_call_id, &names);
    record(a, names);
    json_free(names);
    return text;
}

/* ---------- question rules ---------- */

/* judgeRules: every question about one output in one request, which bills the shared state once. flags[i]: the judge
 * finds question i true. false with *err (owned) without a judge (ttsr.judge) or an answer. */
static bool ask_judge(app_t *a, const char *const *questions, size_t n, const char *subject, const char *content,
                      volatile sig_atomic_t *cancel, bool *flags, char **err) {
    if (!tools_judge_gate_open("ttsr.judge")) {
        *err = xstrdup(str_eq(settings_str("ttsr.judge", "auto"), "off")
                           ? "judged rules are off (ttsr.judge)"
                           : "no judge: the judge role has no native judgment model (ttsr.judge: on asks whichever model it resolves to)");
        return false;
    }
    json_t *state = json_obj(), *qs = json_obj();
    json_set_str(state, "output", subject);
    json_set(state, "content", json_str_own(judged_content(content)));
    char key[24];
    for (size_t i = 0; i < n; i++) {
        json_t *q = json_obj();
        json_set_str(q, "type", "bool"); /* a NoulQuestion: omc's judgment names it `bool` */
        json_set_str(q, "instructions", questions[i]);
        snprintf(key, sizeof key, "q%zu", i);
        json_set(qs, key, q);
    }
    double usage[3] = {0};
    json_t *answers = evalhost_judge(a, state, qs, cancel, usage, err);
    if (usage[0] || usage[1] || usage[2]) { /* journaled as model_usage, like other side requests */
        json_t *msg = json_obj(), *u = json_obj(), *cost = json_obj();
        json_set_str(msg, "model", "judge");
        json_set_num(u, "input", usage[0]);
        json_set_num(u, "output", usage[1]);
        json_set_num(cost, "total", usage[2]);
        json_set(u, "cost", cost);
        json_set(msg, "usage", u);
        app_note_side_usage(a, "ttsr", msg);
        json_free(msg);
    }
    json_free(state);
    json_free(qs);
    if (!answers) return false;
    for (size_t i = 0; i < n; i++) {
        snprintf(key, sizeof key, "q%zu", i);
        const json_t *ans = json_get(answers, key), *v = json_get(ans, "bool");
        if (!v) v = json_get(ans, "noul");
        flags[i] = json_is_num(v) && v->u.num.d >= JUDGED_RULE_THRESHOLD;
    }
    json_free(answers);
    return true;
}

int ttsr_ask(app_t *a, const char *question, const ttsr_output_t *o, volatile sig_atomic_t *cancel, char **err) {
    bool yes = false;
    *err = NULL;
    return ask_judge(a, &question, 1, o->subject, o->content, cancel, &yes, err) ? yes : -1;
}

typedef struct {
    app_t *a;
    unsigned generation;
    json_t *names;     /* the candidates */
    strvec_t questions; /* index for index */
    char *subject, *content, *cwd;
} judgment_t;

/* #deliverRuleWarning: mid-run the warning joins the next step; an idle session starts a turn with it */
static void deliver_warning(app_t *a, const char *text, const json_t *names) {
    if (agent_is_running(a->agent)) {
        json_t *details = json_obj();
        json_set(details, "rules", json_clone(names));
        agent_aside(a->agent, injection(text, details));
        return;
    }
    if (!a->wake) return;
    struct ttsr_session *s = a->ttsr_session;
    pthread_mutex_lock(&s->mu);
    sb_appendf(&s->idle, "%s%s", s->idle.len ? "\n\n" : "", text);
    pthread_mutex_unlock(&s->mu);
    record(a, names);
    a->wake(a->wake_ud);
}

char *ttsr_session_take_idle(app_t *a) {
    struct ttsr_session *s = a->ttsr_session;
    pthread_mutex_lock(&s->mu);
    char *text = s->idle.len ? xstrdup(sb_cstr(&s->idle)) : NULL;
    sb_clear(&s->idle);
    pthread_mutex_unlock(&s->mu);
    return text;
}

static void judge_output(judgment_t *j) {
    app_t *a = j->a;
    struct ttsr_session *s = a->ttsr_session;
    size_t n = j->questions.n;
    bool *flags = xcalloc(n, sizeof *flags);
    char *err = NULL;
    json_t *flagged = json_arr(), *x;
    if (ask_judge(a, (const char *const *)j->questions.v, n, j->subject, j->content, &s->cancel, flags, &err))
        json_arr_foreach(j->names, i, x) if (flags[i]) json_push_str(flagged, json_sv(x));
    if (err && !s->cancel) LOGW("ttsr: judging the %s failed: %s", j->subject, err);
    free(err);
    free(flags);
    pthread_mutex_lock(&s->mu);
    bool current = s->generation == j->generation && !s->cancel;
    pthread_mutex_unlock(&s->mu);
    if (current && json_len(flagged)) {
        ttsr_env_t env = {.cwd = j->cwd};
        json_t *names = NULL, *triggered = NULL;
        char *text = ttsr_claim_warning(a->ttsr, &env, flagged, j->subject, &names, &triggered);
        announce(a, triggered);
        if (text) deliver_warning(a, text, names);
        json_free(names);
        free(text);
    }
    json_free(flagged);
}

static void *judge_main(void *p) {
    judgment_t *j = p;
    struct ttsr_session *s = j->a->ttsr_session;
    judge_output(j);
    json_free(j->names);
    strvec_free(&j->questions);
    free(j->subject);
    free(j->content);
    free(j->cwd);
    free(j);
    pthread_mutex_lock(&s->mu);
    s->judging--;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

/* #judgeCompletedMessage: a request per output that some question reaches, in the background */
static void judge_message(app_t *a, const json_t *assistant) {
    bool any = false;
    for (size_t i = 0; i < ttsr_rule_count(a->ttsr); i++) any |= ttsr_rule(a->ttsr, i)->question != NULL;
    if (!any || !app_ttsr(a) || !tools_judge_gate_open("ttsr.judge")) return;
    struct ttsr_session *s = a->ttsr_session;
    ttsr_outputs_t outs = {0};
    ttsr_message_outputs(a, assistant, &outs);
    for (size_t i = 0; i < outs.n; i++) {
        json_t *names = ttsr_judged_candidates(a->ttsr, &outs.v[i]), *x;
        if (!names) continue;
        judgment_t *j = xcalloc(1, sizeof *j);
        *j = (judgment_t){.a = a, .names = names, .subject = outs.v[i].subject, .content = outs.v[i].content, .cwd = xstrdup(a->cwd)};
        outs.v[i].subject = outs.v[i].content = NULL;
        json_arr_foreach(names, k, x)
            for (size_t r = 0; r < ttsr_rule_count(a->ttsr); r++)
                if (str_eq(ttsr_rule(a->ttsr, r)->name, json_sv(x))) strvec_push(&j->questions, ttsr_rule(a->ttsr, r)->question);
        pthread_mutex_lock(&s->mu);
        j->generation = s->generation;
        s->judging++;
        pthread_mutex_unlock(&s->mu);
        pthread_t th;
        if (pthread_create(&th, NULL, judge_main, j) == 0) pthread_detach(th);
        else judge_main(j);
    }
    ttsr_outputs_free(&outs);
}

void ttsr_session_message_end(app_t *a, const json_t *assistant) {
    const char *stop = json_get_str(assistant, "stopReason");
    if (str_eq(stop, "error") || str_eq(stop, "aborted")) { /* its output never took effect */
        ttsr_message_failed(a->ttsr);
        return;
    }
    ttsr_env_t env = env_of(a);
    json_t *details = NULL;
    char *text = ttsr_take_deferred(a->ttsr, &env, &details);
    if (text) agent_follow_up(a->agent, injection(text, details));
    free(text);
    judge_message(a, assistant);
}
