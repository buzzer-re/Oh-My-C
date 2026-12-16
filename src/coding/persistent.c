/* persistent.c - Persistent-mode controls (port of omp session/persistent-thinking.ts). See persistent.h. */
#include "coding/persistent.h"
#include "coding/dcr.h"
#include "prompt/template.h"

#include <math.h>
#include <pthread.h>

#define PERSISTENT_PROMPT "coding-agent/prompts/system/persistent-thinking.md"
/* Codex's bundled Persistent budget; only the model-visible deadline renews */
#define DEFAULT_BUDGET_S 86400
#define DEFAULT_REFRESH_S 43200

typedef struct {
    size_t after;      /* the control follows messages[after - 1] */
    char *role;        /* that anchor's role and timestamp */
    double ts;
    bool has_ts;
    bool active;
    int64_t deadline;  /* 0: none */
    json_t *message;   /* the developer control sent */
} control_t;

struct persist {
    pthread_mutex_t mu;
    bool root;
    VEC(control_t) controls;
    char *session_id;
    int64_t started_at, renewed_at; /* 0: unset */
};

persist_t *persist_new(bool root) {
    persist_t *p = xcalloc(1, sizeof *p);
    pthread_mutex_init(&p->mu, NULL);
    p->root = root;
    return p;
}

static void truncate_controls(persist_t *p, size_t n) {
    while (p->controls.n > n) {
        control_t *c = &p->controls.v[--p->controls.n];
        free(c->role);
        json_free(c->message);
    }
}

void persist_free(persist_t *p) {
    if (!p) return;
    truncate_controls(p, 0);
    free(p->controls.v);
    free(p->session_id);
    pthread_mutex_destroy(&p->mu);
    free(p);
}

static bool offers_persistent(const ai_model_t *m) {
    if (!m || !m->reasoning) return false;
    json_t *it;
    json_arr_foreach(json_get_arr(m->thinking, "efforts"), i, it) if (str_eq(json_sv(it), "persistent")) return true;
    return false;
}

static bool matches_anchor(const control_t *c, const json_t *messages) {
    if (c->after == 0 || c->after > json_len(messages)) return false;
    const json_t *src = json_at(messages, c->after - 1);
    const json_t *ts = json_get(src, "timestamp");
    if (!str_eq(json_get_str(src, "role"), c->role)) return false;
    if (json_is_num(ts) != c->has_ts) return false;
    return !c->has_ts || ts->u.num.d == c->ts;
}

/* the template's {% if %} blocks: absent keys are false */
static char *render(bool active, bool changed, int64_t now, int64_t deadline) {
    json_t *ctx = json_obj();
    json_set_bool(ctx, "active", active);
    if (changed) json_set_bool(ctx, "changed", true);
    if (now) json_set(ctx, "now", json_str_own(iso8601_from_ms(now)));
    if (deadline) json_set(ctx, "deadline", json_str_own(iso8601_from_ms(deadline)));
    char *r = prompt_render(PERSISTENT_PROMPT, ctx);
    json_free(ctx);
    char *t = str_trim(r ? r : "");
    free(r);
    return t;
}

static json_t *control_message(char *content, int64_t ts) {
    json_t *m = json_obj();
    json_set_str(m, "role", "developer");
    json_set(m, "content", json_str_own(content));
    json_set_bool(m, "synthetic", true);
    json_set_int(m, "timestamp", ts);
    return m;
}

/* #project: messages[0..end) with the first `count` controls in place */
static json_t *project(const persist_t *p, const json_t *messages, size_t end, size_t count) {
    json_t *out = json_arr();
    size_t idx = 0;
    for (size_t i = 0; i < count; i++) {
        const control_t *c = &p->controls.v[i];
        while (idx < c->after) json_push(out, json_clone(json_at(messages, idx++)));
        json_push(out, json_clone(c->message));
    }
    while (idx < end) json_push(out, json_clone(json_at(messages, idx++)));
    return out;
}

json_t *persist_transform(persist_t *p, const json_t *messages, const ai_model_t *m, const ai_stream_opts_t *o,
                          int64_t run_started_ms, int64_t deadline_ms, int64_t now) {
    if (!p) return NULL;
    pthread_mutex_lock(&p->mu);
    json_t *out = NULL;
    bool active = o->reasoning == EFFORT_PERSISTENT && !o->disable_reasoning && !o->force_reasoning_off;
    if (!active && !p->controls.n) goto done;
    if (!str_eq(p->session_id, o->session_id)) {
        free(p->session_id);
        p->session_id = o->session_id ? xstrdup(o->session_id) : NULL;
        p->started_at = 0;
        truncate_controls(p, 0);
    }
    if (!offers_persistent(m)) {
        truncate_controls(p, 0);
        goto done;
    }
    size_t len = json_len(messages), after = len;
    /* isPerCallContextMessage: a date/cwd reminder still at the tail rides on this call only */
    while (after && dcr_is_control(json_at(messages, after - 1))) after--;
    if (!after) goto done;
    const json_t *anchor = json_at(messages, after - 1);
    /* controls before a rewrite (a branch switch, a cut fork) still describe the bytes those turns sent */
    for (size_t i = 0; i < p->controls.n; i++) {
        if (p->controls.v[i].after > after || !matches_anchor(&p->controls.v[i], messages)) {
            truncate_controls(p, i);
            break;
        }
    }
    const control_t *last = p->controls.n ? &p->controls.v[p->controls.n - 1] : NULL;
    if (!active && !last) goto done;
    int64_t start = run_started_ms ? run_started_ms : p->started_at ? p->started_at : now;
    bool new_turn = start != p->started_at;
    if (new_turn) {
        p->started_at = start;
        p->renewed_at = 0;
    }
    int64_t deadline = 0;
    if (active && p->root) {
        const json_t *budget = json_get_obj(m->raw, "persistentTurnBudget");
        double budget_s = budget ? json_get_num(budget, "budgetSeconds", DEFAULT_BUDGET_S) : DEFAULT_BUDGET_S;
        double refresh_s = budget ? json_get_num(budget, "refreshIntervalSeconds", 0) : DEFAULT_REFRESH_S;
        if (refresh_s > 0 && (double)(now - (p->renewed_at ? p->renewed_at : start)) >= refresh_s * 1000) p->renewed_at = now;
        deadline = (p->renewed_at ? p->renewed_at : start) + (int64_t)llround(budget_s * 1000);
        if (deadline_ms && deadline_ms < deadline) deadline = deadline_ms;
    }
    bool changed = !last || active != last->active;
    bool budget_changed = active && (new_turn || deadline != (last ? last->deadline : 0));
    bool clock_due = active && last && after > last->after &&
                     now - json_get_int(last->message, "timestamp", 0) >= 1000;
    if (changed || budget_changed || clock_due) {
        char *content = render(active, changed, active ? now : 0, budget_changed ? deadline : 0);
        const json_t *ts = json_get(anchor, "timestamp");
        control_t c = {.after = after,
                       .role = xstrdup(json_get_str(anchor, "role") ? json_get_str(anchor, "role") : ""),
                       .ts = json_is_num(ts) ? ts->u.num.d : 0,
                       .has_ts = json_is_num(ts),
                       .active = active,
                       .deadline = deadline,
                       .message = control_message(content, now)};
        vec_push(&p->controls, c);
    }
    out = project(p, messages, len, p->controls.n);
done:
    pthread_mutex_unlock(&p->mu);
    return out;
}

/* #replayCount: the controls anchored at or before messages[last_anchor - 1], up to where history diverged */
static size_t replay_count(const persist_t *p, const json_t *messages, size_t last_anchor, const ai_model_t *m) {
    if (!p->controls.n || !offers_persistent(m)) return 0;
    size_t count = 0;
    for (size_t i = 0; i < p->controls.n; i++) {
        const control_t *c = &p->controls.v[i];
        if (c->after > last_anchor) break;
        if (!matches_anchor(c, messages)) break; /* a rewritten history still carries the controls before it */
        count++;
    }
    return count;
}

json_t *persist_replay_prefix(persist_t *p, const json_t *messages, size_t cut, const ai_model_t *m) {
    if (!p || !cut) return NULL;
    pthread_mutex_lock(&p->mu);
    size_t count = replay_count(p, messages, cut - 1, m);
    json_t *out = count ? project(p, messages, cut, count) : NULL;
    pthread_mutex_unlock(&p->mu);
    return out;
}

json_t *persist_replay_side(persist_t *p, const json_t *messages, const ai_model_t *m, const char *session_id) {
    if (!p) return NULL;
    pthread_mutex_lock(&p->mu);
    json_t *out = NULL;
    if (!p->controls.n || !session_id || !str_eq(session_id, p->session_id)) goto done; /* a prompt-cache miss */
    size_t end = SIZE_MAX, n = json_len(messages);
    for (size_t i = 0; i < n && end == SIZE_MAX; i++)
        if (json_get_bool(json_at(messages, i), PERSIST_SIDE_START_KEY, false)) end = i;
    if (end == SIZE_MAX) goto done;
    size_t count = replay_count(p, messages, end, m);
    if (!count) goto done;
    out = project(p, messages, end, count);
    if (p->controls.v[count - 1].active)
        json_push(out, control_message(render(false, false, 0, 0), json_get_int(json_at(messages, end), "timestamp", 0)));
    for (size_t i = end; i < n; i++) json_push(out, json_clone(json_at(messages, i)));
done:
    pthread_mutex_unlock(&p->mu);
    return out;
}

void persist_rekey(persist_t *p, const char *from, const char *to) {
    if (!p || !from) return;
    pthread_mutex_lock(&p->mu);
    if (str_eq(p->session_id, from)) {
        free(p->session_id);
        p->session_id = to ? xstrdup(to) : NULL;
    }
    pthread_mutex_unlock(&p->mu);
}
