/* head.c - committed request heads (see head.h; omp session-tools.ts, agent-session.ts, wire-tools.ts) */
#include "coding/head.h"

#include <pthread.h>
#include <string.h>

#include "agent/agent.h"
#include "coding/app.h"
#include "coding/autolearn.h"
#include "coding/cachewarm.h"
#include "coding/ttsr.h"
#include "config/settings.h"
#include "core/core.h"
#include "prompt/template.h"
#include "session/session.h"

/* CommittedHead: what one model's requests send, and the declared roster the notices diff against */
typedef struct {
    char *key; /* wireModelKey (NUL-separated) */
    size_t key_len;
    json_t *system;  /* base system prompt blocks */
    json_t *wire;    /* pinned tool specs */
    json_t *params;  /* name -> parameterHash of each declared tool's schema when it was declared */
    strvec_t active; /* declared tool names */
    int folded_at;   /* forced_seq when it was folded */
    int moved_at;    /* #modelPrefixEpochs: epoch_seq when a fold last changed this model's bytes (0: never) */
    bool sent;       /* a request sent it: replacing it now changes sent bytes */
} head_t;

struct heads {
    pthread_mutex_t mu; /* recursive: a render may propose again (runToolRegistryMutation) */
    VEC(head_t *) v;
    head_t *cur;         /* the current model's head */
    bool drift;          /* live state changed since `cur` was folded, and the change is held */
    bool unpersisted;    /* `cur`'s fold is not written to the branch yet */
    bool step_due;       /* #stepNoticesDue */
    int forced_seq;      /* forced events so far */
    int restart_seq;     /* forced_seq at the last restart: a persisted head counts as folded then */
    int prefix_epoch;    /* #prefixEpoch: epoch_seq at the last move of every model's prefix (forced events, restarts) */
    int epoch_seq;       /* prefix moves so far: each move takes the next value, so epochs never repeat */
    head_t *in_flight;   /* captured by a request that has not gone out */
    bool reply_settled;  /* the session's first reply settled */
    bool replied;        /* the transcript held a reply when the pending request captured its head (a resume) */
    char *pending_key;   /* a request to this model captured its head and awaits its reply (written cache) */
    size_t pending_len;
    strvec_t adv_added, adv_removed, adv_changed; /* #rosterAdvertised */
};

static struct heads *heads_of(app_t *a) {
    if (!a->heads) {
        struct heads *h = xcalloc(1, sizeof *h);
        pthread_mutexattr_t at;
        pthread_mutexattr_init(&at);
        pthread_mutexattr_settype(&at, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&h->mu, &at);
        pthread_mutexattr_destroy(&at);
        a->heads = h;
    }
    return a->heads;
}

static void head_obj_free(head_t *e) {
    if (!e) return;
    free(e->key);
    json_free(e->system);
    json_free(e->wire);
    json_free(e->params);
    strvec_free(&e->active);
    free(e);
}

static void clear_advertised(struct heads *h) {
    strvec_free(&h->adv_added);
    strvec_free(&h->adv_removed);
    strvec_free(&h->adv_changed);
}

void head_free(app_t *a) {
    struct heads *h = a->heads;
    if (!h) return;
    for (size_t i = 0; i < h->v.n; i++) head_obj_free(h->v.v[i]);
    vec_free(&h->v);
    free(h->pending_key);
    clear_advertised(h);
    pthread_mutex_destroy(&h->mu);
    free(h);
    a->heads = NULL;
}

#define SWAP_VEC(x, y)                                                                                                 \
    do {                                                                                                               \
        typeof((x).v) tv_ = (x).v;                                                                                     \
        size_t tn_ = (x).n, tc_ = (x).cap;                                                                             \
        (x).v = (y).v, (x).n = (y).n, (x).cap = (y).cap;                                                               \
        (y).v = tv_, (y).n = tn_, (y).cap = tc_;                                                                       \
    } while (0)

static bool key_eq(const char *a, size_t al, const char *b, size_t bl) { return a && b && al == bl && !memcmp(a, b, al); }

static head_t *find_head(struct heads *h, const char *key, size_t n) {
    for (size_t i = 0; i < h->v.n; i++)
        if (key_eq(h->v.v[i]->key, h->v.v[i]->key_len, key, n)) return h->v.v[i];
    return NULL;
}

/* parameterHash: Bun.hash(JSON.stringify(toolWireSchema(tool))).toString(36) */
static char *parameter_hash(const json_t *parameters) {
    char *d = json_dump_js(parameters);
    uint64_t v = hash_wyhash(0, d, strlen(d));
    free(d);
    char buf[16];
    int i = (int)sizeof buf - 1;
    buf[i] = 0;
    do {
        buf[--i] = "0123456789abcdefghijklmnopqrstuvwxyz"[v % 36];
        v /= 36;
    } while (v && i > 0);
    return xstrdup(buf + i);
}

/* the live tools' names and parameter hashes; names in `kept` keep the hash they were declared with */
static json_t *live_params(agent_t *ag, const json_t *kept) {
    json_t *o = json_obj();
    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0; i < ag->tools.n; i++) {
        const char *k = json_get_str(kept, ag->tools.v[i]->name);
        json_set(o, ag->tools.v[i]->name, k ? json_str(k) : json_str_own(parameter_hash(ag->tools.v[i]->parameters)));
    }
    pthread_mutex_unlock(&ag->mu);
    return o;
}

static strvec_t live_names(agent_t *ag) {
    strvec_t v = {0};
    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0; i < ag->tools.n; i++) strvec_push(&v, ag->tools.v[i]->name);
    pthread_mutex_unlock(&ag->mu);
    return v;
}

/* ---------- persisted heads (PersistedHeadData, persistedHeadOf) ---------- */

typedef struct {
    json_t *system, *tools, *params; /* borrowed from `entry` */
    bool same_version;
    json_t *entry; /* owned */
} persisted_t;

/* #persistedHeadFor: the newest head this branch persisted for `key`, stopping at a /clear boundary */
static bool persisted_head(app_t *a, const char *key, size_t n, persisted_t *out) {
    memset(out, 0, sizeof *out);
    if (!a->session) return false;
    session_lock(a->session);
    size_t guard = 0;
    for (const char *id = a->session->leaf_id; id && !out->entry && guard++ < 10000000;) {
        const json_t *e = session_get(a->session, id);
        if (!e) break;
        id = json_get_str(e, "parentId");
        const char *t = json_get_str(e, "type");
        if (str_eq(t, "reset_boundary")) break;
        if (!str_eq(t, "custom") || !str_eq(json_get_str(e, "customType"), COMMITTED_HEAD_CUSTOM_TYPE)) continue;
        json_t *d = json_get_obj(e, "data");
        json_t *mk = json_get(d, "modelKey");
        json_t *sys = json_get_arr(d, "systemPrompt");
        if (!json_is_str(mk) || !sys || !key_eq(mk->u.str.s, mk->u.str.len, key, n)) continue;
        bool ok = true;
        json_t *b;
        json_arr_foreach(sys, k, b) ok = ok && json_is_str(b);
        json_t *wire = json_get(d, "wire");
        if (wire && (!json_is_obj(wire) || !json_get_arr(wire, "tools") || !json_get_arr(wire, "standby"))) ok = false;
        if (!ok) continue;
        out->entry = json_clone(e);
    }
    session_unlock(a->session);
    if (!out->entry) return false;
    json_t *od = json_get_obj(out->entry, "data");
    out->system = json_get_arr(od, "systemPrompt");
    out->tools = json_get(od, "wire") ? json_get_arr(json_get(od, "wire"), "tools") : NULL;
    out->params = json_get_obj(od, "parameterHashes");
    out->same_version = str_eq(json_get_str(od, "version"), OMC_VERSION);
    return true;
}

/* #persistedFoldedAtSeq: folded at the restart; a head another version rendered counts as folded before it, so an
 * upgrade folds it at its next use */
static int persisted_folded_at(struct heads *h, const persisted_t *p) { return p->same_version ? h->restart_seq : h->restart_seq - 1; }

/* #persistFoldedHead: the fold a request is sending, written to the branch as it goes out */
static void persist(app_t *a, const head_t *e) {
    if (!a->session) return;
    json_t *d = json_obj();
    json_set_str(d, "version", OMC_VERSION);
    json_set(d, "modelKey", json_strn(e->key, e->key_len));
    json_set(d, "systemPrompt", json_clone(e->system));
    json_t *w = json_obj();
    json_set(w, "modelKey", json_strn(e->key, e->key_len));
    json_set(w, "tools", json_clone(e->wire));
    json_set(w, "standby", json_arr());
    json_set_bool(w, "intentTracing", agent_intent_tracing());
    json_set_bool(w, "pruned", false);
    json_set(d, "wire", w);
    json_set(d, "parameterHashes", json_clone(e->params));
    /* omp writes it as the request goes out while the prompt's own message entry is still queued, so it precedes the
     * user message the request sends (the date/cwd placement's rule, dcr.c) */
    session_lock(a->session);
    const json_t *leaf = a->session->leaf_id ? session_get(a->session, a->session->leaf_id) : NULL;
    bool before = leaf && str_eq(json_get_str(leaf, "type"), "message") &&
                  str_eq(json_get_str(json_get(leaf, "message"), "role"), "user");
    json_t *en = json_obj();
    json_set_str(en, "type", "custom");
    json_set_str(en, "customType", COMMITTED_HEAD_CUSTOM_TYPE);
    json_set(en, "data", d);
    if (before) session_append_before_leaf(a->session, en);
    else session_append_entry(a->session, en);
    session_unlock(a->session);
}

/* ---------- the fold policy ---------- */

/* headFoldAllowed: a forced event since `folded_at`, a cache that never expires, or a cold one no request is writing */
static bool host_allowed(app_t *a, struct heads *h, const char *key, size_t n, int folded_at) {
    if (folded_at < h->forced_seq) return true;
    const ai_model_t *m = a->model;
    if (cachewarm_persistent(m)) return true;
    /* #promptCacheBeingWritten: not during the first request of a transcript without replies (startup tools and MCP
     * servers may still fold); a resumed transcript's first request writes its whole history, so it counts (omp
     * c8901a1460) */
    if ((h->reply_settled || h->replied) && key_eq(h->pending_key, h->pending_len, key, n)) return false;
    return !cachewarm_prefix_warm(a, m, now_ms());
}

static bool head_sent(struct heads *h, const head_t *e) { return e->sent || h->in_flight == e; }

/* #headFoldAllowed for the current model's head */
static bool fold_allowed(app_t *a, struct heads *h, head_t *e) {
    if (!a->model) return true;
    if (!e) return true;
    return !head_sent(h, e) || host_allowed(a, h, e->key, e->key_len, e->folded_at);
}

/* #commitHead: publish a render and the live tools as the current model's head; the only writer of a fold */
static void commit(app_t *a, struct heads *h, app_render_t *r, json_t *wire, const char *key, size_t n) {
    head_t *e = find_head(h, key, n);
    if (!e) {
        e = xcalloc(1, sizeof *e);
        e->key = xmalloc(n + 1);
        memcpy(e->key, key, n);
        e->key[n] = 0;
        e->key_len = n;
        vec_push(&h->v, e);
    }
    /* a fold that reproduces what the model already holds changes nothing on disk or on the wire */
    bool same = e->system && json_equal(e->system, r->blocks) && e->wire && json_equal(e->wire, wire);
    json_free(e->system);
    json_free(e->wire);
    json_free(e->params);
    strvec_free(&e->active);
    e->system = r->blocks;
    r->blocks = NULL;
    e->wire = wire;
    e->params = live_params(a->agent, NULL);
    e->active = live_names(a->agent);
    e->folded_at = h->forced_seq;
    if (!same) {
        e->sent = false;
        e->moved_at = ++h->epoch_seq; /* a fold moves only its own model's prefix */
    }
    agent_set_system_prompt_parts(a->agent, json_clone(e->system));
    agent_set_wire_tools(a->agent, json_clone(e->wire), key, n);
    app_render_commit(a, r);
    h->cur = e;
    h->drift = false;
    clear_advertised(h);
    if (!same) {
        persisted_t p = {0};
        bool on_branch = !h->unpersisted && persisted_head(a, key, n, &p) && p.system && json_equal(p.system, e->system) &&
                         p.tools && json_equal(p.tools, e->wire);
        if (on_branch) e->sent = true;
        h->unpersisted = !on_branch;
        json_free(p.entry);
    }
}

/* makes a head (kept for this model, or persisted on the branch) current again, bytes unchanged */
static void restore(app_t *a, struct heads *h, head_t *e) {
    agent_set_system_prompt_parts(a->agent, json_clone(e->system));
    agent_set_wire_tools(a->agent, json_clone(e->wire), e->key, e->key_len);
    h->cur = e;
    h->unpersisted = false;
    clear_advertised(h);
}

static head_t *adopt_persisted(app_t *a, struct heads *h, persisted_t *p, const char *key, size_t n) {
    head_t *e = find_head(h, key, n);
    if (!e) {
        e = xcalloc(1, sizeof *e);
        e->key = xmalloc(n + 1);
        memcpy(e->key, key, n);
        e->key[n] = 0;
        e->key_len = n;
        vec_push(&h->v, e);
    }
    json_free(e->system);
    json_free(e->wire);
    json_free(e->params);
    strvec_free(&e->active);
    e->system = json_clone(p->system);
    e->wire = p->tools ? json_clone(p->tools) : json_arr();
    json_t *t;
    json_arr_foreach(e->wire, i, t) if (json_get_str(t, "name")) strvec_push(&e->active, json_get_str(t, "name"));
    /* older entries did not persist the declared schemas: the live ones are the best guess */
    e->params = p->params ? json_clone(p->params) : live_params(a->agent, NULL);
    e->folded_at = persisted_folded_at(h, p);
    e->sent = true;
    restore(a, h, e);
    return e;
}

void head_propose(app_t *a) {
    if (!a->agent) return;
    struct heads *h = heads_of(a);
    pthread_mutex_lock(&h->mu);
    app_render_t r;
    app_render_base(a, &r);
    if (!a->model) { /* nothing to pin a head for: the prompt follows live state */
        agent_set_system_prompt_parts(a->agent, r.blocks);
        r.blocks = NULL;
        agent_set_wire_tools(a->agent, NULL, NULL, 0);
        app_render_commit(a, &r);
        app_render_free(&r);
        pthread_mutex_unlock(&h->mu);
        return;
    }
    size_t n;
    char *key = agent_model_key(a->model, &n);
    json_t *wire = agent_live_wire_tools(a->agent);
    head_t *e = find_head(h, key, n);
    bool switched = h->cur != e || !e;
    if (switched && !e) {
        /* a model this process never folded for: the branch's persisted head while its cache may be warm */
        persisted_t p;
        if (persisted_head(a, key, n, &p) && !host_allowed(a, h, key, n, persisted_folded_at(h, &p))) e = adopt_persisted(a, h, &p, key, n);
        json_free(p.entry);
    } else if (switched && !fold_allowed(a, h, e)) {
        restore(a, h, e); /* a round trip back to a still-warm model reads its cache */
    }
    bool differs = !e || !json_equal(e->system, r.blocks) || !json_equal(e->wire, wire);
    bool tools_differ = !e || !json_equal(e->wire, wire);
    /* `context.applyToolChangesImmediately` trades the cached prefix for tools that apply at once */
    bool immediate = tools_differ && settings_bool("context.applyToolChangesImmediately", false);
    if (!e || (differs && (fold_allowed(a, h, e) || immediate))) {
        commit(a, h, &r, wire, key, n);
        wire = NULL;
    } else if (differs) {
        h->drift = true; /* held: the roster, MCP, mount and skill notices tell the model meanwhile */
        h->step_due = true;
    } else {
        h->drift = false; /* reverting a change clears what it held */
    }
    json_free(wire);
    free(key);
    app_render_free(&r);
    pthread_mutex_unlock(&h->mu);
}

int head_sent_form_epoch(app_t *a, const ai_model_t *m) {
    struct heads *h = heads_of(a);
    size_t n;
    char *key = agent_model_key(m, &n);
    pthread_mutex_lock(&h->mu);
    head_t *e = find_head(h, key, n);
    int epoch = MAX(h->prefix_epoch, e ? e->moved_at : 0);
    pthread_mutex_unlock(&h->mu);
    free(key);
    return epoch;
}

void head_force(app_t *a) {
    if (!a->agent) return;
    struct heads *h = heads_of(a);
    pthread_mutex_lock(&h->mu);
    h->forced_seq++;
    h->prefix_epoch = ++h->epoch_seq;
    head_propose(a);
    pthread_mutex_unlock(&h->mu);
}

bool head_reload(app_t *a, void (*reload)(app_t *a), bool fold) {
    if (!a->agent) return false;
    struct heads *h = heads_of(a);
    pthread_mutex_lock(&h->mu);
    json_t *sys0 = h->cur ? json_clone(h->cur->system) : NULL, *wire0 = h->cur ? json_clone(h->cur->wire) : NULL;
    pthread_mutex_unlock(&h->mu);
    /* the runtime's reload owns skill rediscovery; a reload may itself fold the head when a fold is free */
    reload(a);
    /* disk edits no event reported: context files and rules are read again (omp re-renders them on every rebuild) */
    discovery_t fresh = {0};
    discover_all(a->cwd, &fresh, a->opts.no_context_files, true, a->opts.no_rules);
    pthread_mutex_lock(&a->mu);
    SWAP_VEC(a->disc.files, fresh.files);
    bool swap_rules = !a->agent->running; /* a running stream reads the rules TTSR holds */
    if (swap_rules) SWAP_VEC(a->disc.rules, fresh.rules);
    pthread_mutex_unlock(&a->mu);
    if (swap_rules) {
        ttsr_free(a->ttsr);
        a->ttsr = ttsr_new(&a->disc);
    }
    discovery_free(&fresh);
    if (!fold) { /* `/reload keep`: the new head is proposed, held while the cache is warm */
        head_propose(a);
        json_free(sys0);
        json_free(wire0);
        return false;
    }

    pthread_mutex_lock(&h->mu);
    bool differs = true;
    if (a->model && h->cur) {
        size_t n;
        char *key = agent_model_key(a->model, &n);
        if (key_eq(h->cur->key, h->cur->key_len, key, n)) {
            app_render_t r;
            app_render_base(a, &r);
            json_t *wire = agent_live_wire_tools(a->agent);
            differs = !json_equal(h->cur->system, r.blocks) || !json_equal(h->cur->wire, wire);
            json_free(wire);
            app_render_free(&r);
        }
        free(key);
    }
    if (differs) head_force(a);
    /* nothing left to apply: still a change when the reload's own fold moved the committed head */
    bool moved = !differs && (!h->cur || !json_equal(h->cur->system, sys0) || !json_equal(h->cur->wire, wire0));
    pthread_mutex_unlock(&h->mu);
    json_free(sys0);
    json_free(wire0);
    return differs || moved;
}

void head_before_call(app_t *a) {
    if (!a->agent) return;
    struct heads *h = heads_of(a);
    bool replied = false;
    const json_t *m;
    pthread_mutex_lock(&a->agent->mu);
    json_arr_foreach(a->agent->messages, i, m) replied |= str_eq(json_get_str(m, "role"), "assistant");
    pthread_mutex_unlock(&a->agent->mu);
    pthread_mutex_lock(&h->mu);
    bool reconcile = !h->cur || !a->model;
    if (!reconcile) {
        size_t n;
        char *key = agent_model_key(a->model, &n);
        reconcile = !key_eq(h->cur->key, h->cur->key_len, key, n) || /* a model change */
                    !head_sent(h, h->cur) ||                         /* an unsent head re-pins for free */
                    (h->drift && fold_allowed(a, h, h->cur));        /* held drift a fold may now absorb */
        free(key);
    }
    if (reconcile) head_propose(a);
    h->in_flight = h->cur && !h->cur->sent ? h->cur : NULL;
    /* the request caches the head it captured whatever changes before dispatch (transforms, credentials) */
    free(h->pending_key);
    h->pending_key = a->model ? agent_model_key(a->model, &h->pending_len) : NULL;
    h->replied = replied;
    pthread_mutex_unlock(&h->mu);
}

void head_dispatched(app_t *a) {
    struct heads *h = heads_of(a);
    pthread_mutex_lock(&h->mu);
    head_t *e = h->in_flight;
    h->in_flight = NULL;
    if (e) {
        if (e == h->cur && h->unpersisted) {
            persist(a, e);
            h->unpersisted = false;
        }
        e->sent = true;
    }
    pthread_mutex_unlock(&h->mu);
}

void head_reply_settled(app_t *a) {
    struct heads *h = heads_of(a);
    pthread_mutex_lock(&h->mu);
    h->reply_settled = true;
    free(h->pending_key);
    h->pending_key = NULL;
    pthread_mutex_unlock(&h->mu);
}

void head_run_ended(app_t *a) {
    struct heads *h = heads_of(a);
    pthread_mutex_lock(&h->mu);
    h->in_flight = NULL;
    free(h->pending_key);
    h->pending_key = NULL;
    pthread_mutex_unlock(&h->mu);
}

void head_restart(app_t *a) {
    if (!a->agent) return;
    struct heads *h = heads_of(a);
    pthread_mutex_lock(&h->mu);
    h->prefix_epoch = ++h->epoch_seq; /* a transcript change: every model's prefix may move */
    for (size_t i = 0; i < h->v.n; i++) head_obj_free(h->v.v[i]);
    h->v.n = 0;
    h->cur = h->in_flight = NULL;
    h->unpersisted = false;
    h->restart_seq = h->forced_seq;
    clear_advertised(h);
    /* the notice baselines start from live state; the head itself is what the branch was sent with */
    app_render_t r;
    app_render_base(a, &r);
    app_render_commit(a, &r);
    app_render_free(&r);
    if (a->model) {
        size_t n;
        char *key = agent_model_key(a->model, &n);
        persisted_t p;
        if (persisted_head(a, key, n, &p)) {
            adopt_persisted(a, h, &p, key, n);
            h->drift = true;
        }
        json_free(p.entry);
        free(key);
    }
    /* the next allowed reconcile folds whatever differs */
    if (!h->cur || fold_allowed(a, h, h->cur)) head_propose(a);
    pthread_mutex_unlock(&h->mu);
}

bool head_held(app_t *a) {
    struct heads *h = a->heads;
    if (!h) return false;
    pthread_mutex_lock(&h->mu);
    bool r = h->drift;
    pthread_mutex_unlock(&h->mu);
    return r;
}

bool head_take_step_due(app_t *a) {
    struct heads *h = a->heads;
    if (!h) return false;
    pthread_mutex_lock(&h->mu);
    bool r = h->step_due;
    h->step_due = false;
    pthread_mutex_unlock(&h->mu);
    return r;
}

static bool same_list(const strvec_t *x, const strvec_t *y) {
    if (x->n != y->n) return false;
    for (size_t i = 0; i < x->n; i++)
        if (strcmp(x->v[i], y->v[i])) return false;
    return true;
}

static char *join(const strvec_t *v) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < v->n; i++) sb_appendf(&b, "%s%s", i ? ", " : "", v->v[i]);
    return sb_detach(&b);
}

static json_t *names_json(const strvec_t *v) {
    json_t *arr = json_arr();
    for (size_t i = 0; i < v->n; i++) json_push_str(arr, v->v[i]);
    return arr;
}

json_t *head_take_roster_notice(app_t *a) {
    struct heads *h = a->heads;
    if (!h || !a->agent) return NULL;
    pthread_mutex_lock(&h->mu);
    head_t *e = h->cur;
    /* held drift a fold may now absorb folds before this request's model call: it declares the live roster itself */
    if (!e || (h->drift && fold_allowed(a, h, e))) {
        pthread_mutex_unlock(&h->mu);
        return NULL;
    }
    strvec_t added = {0}, removed = {0}, changed = {0}, restored = {0};
    agent_t *ag = a->agent;
    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0; i < ag->tools.n; i++) {
        agent_tool_t *t = ag->tools.v[i];
        if (!strvec_contains(&e->active, t->name)) strvec_push(&added, t->name);
        /* calls are checked against the live schema while the model still sees the declared one */
        const char *declared = json_get_str(e->params, t->name);
        if (declared) {
            char *live = parameter_hash(t->parameters);
            if (strcmp(live, declared)) strvec_push(&changed, t->name);
            free(live);
        }
    }
    strvec_t live = {0};
    for (size_t i = 0; i < ag->tools.n; i++) strvec_push(&live, ag->tools.v[i]->name);
    pthread_mutex_unlock(&ag->mu);
    for (size_t i = 0; i < e->active.n; i++)
        if (!strvec_contains(&live, e->active.v[i])) strvec_push(&removed, e->active.v[i]);
    /* a tool announced as enabled and disabled again before a fold is withdrawn like a declared one */
    for (size_t i = 0; i < h->adv_added.n; i++)
        if (!strvec_contains(&live, h->adv_added.v[i]) && !strvec_contains(&e->active, h->adv_added.v[i]))
            strvec_push(&removed, h->adv_added.v[i]);
    json_t *msg = NULL;
    if (!same_list(&added, &h->adv_added) || !same_list(&removed, &h->adv_removed) || !same_list(&changed, &h->adv_changed)) {
        strvec_t was = {0};
        for (size_t i = 0; i < h->adv_removed.n; i++) strvec_push(&was, h->adv_removed.v[i]);
        for (size_t i = 0; i < h->adv_changed.n; i++) strvec_push(&was, h->adv_changed.v[i]);
        for (size_t i = 0; i < was.n; i++) {
            const char *nm = was.v[i];
            if (!strvec_contains(&restored, nm) && strvec_contains(&e->active, nm) && strvec_contains(&live, nm) &&
                !strvec_contains(&changed, nm))
                strvec_push(&restored, nm);
        }
        strvec_free(&was);
        clear_advertised(h);
        for (size_t i = 0; i < added.n; i++) strvec_push(&h->adv_added, added.v[i]);
        for (size_t i = 0; i < removed.n; i++) strvec_push(&h->adv_removed, removed.v[i]);
        for (size_t i = 0; i < changed.n; i++) strvec_push(&h->adv_changed, changed.v[i]);
        if (added.n || removed.n || changed.n || restored.n) {
            json_t *ctx = json_obj();
            if (added.n) json_set(ctx, "added", json_str_own(join(&added)));
            if (removed.n) json_set(ctx, "removed", json_str_own(join(&removed)));
            if (changed.n) json_set(ctx, "changed", json_str_own(join(&changed)));
            if (restored.n) json_set(ctx, "restored", json_str_own(join(&restored)));
            char *content = prompt_render("coding-agent/prompts/system/tool-roster-notice.md", ctx);
            json_free(ctx);
            msg = msg_developer_text(content ? content : "");
            free(content);
            json_set_str(msg, "attribution", "agent");
            json_set_str(msg, "customType", "tool-roster-notice");
            json_set_bool(msg, "display", false);
            json_t *d = json_obj();
            json_set(d, "added", names_json(&added));
            json_set(d, "removed", names_json(&removed));
            json_set(d, "changed", names_json(&changed));
            if (restored.n) json_set(d, "restored", names_json(&restored));
            json_set(msg, "details", d);
        }
    }
    strvec_free(&live);
    strvec_free(&added);
    strvec_free(&removed);
    strvec_free(&changed);
    strvec_free(&restored);
    pthread_mutex_unlock(&h->mu);
    return msg;
}
