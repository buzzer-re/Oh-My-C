/* connection.c - the TSP handshake, negotiated terms, environment and blob delivery (omp packages/tui/src/native/
 * connection.ts; the confirmation deadline is host.ts's) */
#include "tui/native/connection.h"
#include "tui/native/apc.h"
#include "tui/native/blobs.h"

#define HELLO_TIMEOUT_MS 300        /* no Tern pane: how long the first reply may take */
#define HELLO_CONFIRM_MS 1000       /* a Tern pane: how long an assumed hello stays unconfirmed */
#define HELLO_CONFIRM_GRACE_MS 100  /* a deadline noticed later than this ran after a stall: input is read first */
#define BLOB_REPLY_MS 3000          /* the `blobs` query unanswered: upload anyway */
/* The largest body sent, whatever the terminal allows: with its header and terminator a chunk fits the smallest write the
 * terminal layer makes (ConPTY, 16 KiB), which then never ends inside one. */
#define MAX_APC_BODY (16 * 1024 - 1024)

/* TSP_KINDS (omp packages/wire/src/tsp.ts): what an assumed terminal draws */
static const char *const KINDS[] = {
    "col", "row", "card", "section", "rule", "spacer", "text", "md", "code", "diff", "ansi", "math", "image", "media",
    "web", "attachment", "kv", "table", "tree", "json", "badge", "kbd", "icon", "spinner", "shimmer", "elapsed",
    "progress", "rate", "list", "item", "tabs", "editor", "input", "button", "buttons", "menu", "doc", "status", "seg",
    "overlay", "toast", "rows", "picker", "prefs", "tool", "checklist", "agent", "chart", "meter", "effort", "shell", "el",
};

typedef struct {
    tsp_message_fn fn; /* NULL: removed while messages were being delivered */
    void *ud;
} listener_t;

typedef struct {
    void (*fn)(void *ud);
    void *ud;
} env_fn_t;

struct tsp_conn {
    tsp_io_t io;
    tsp_state_t state;
    int64_t hello_due;
    json_t *kinds;    /* the reply's; NULL: assumed */
    json_t *features; /* the reply's or the latest `features` event's; NULL: assumed */
    int apc_limit, credits, cols, cell_w, cell_h, hour12;
    bool dark, reduce_motion, visible, checkout;
    bool saw_resize; /* the terminal reported its width in an event: it outranks a later hello and the driver */
    tsp_reader_t reader;
    VEC(listener_t) listeners;
    int delivering;
    VEC(env_fn_t) env;
    hmap_t held;     /* blobs the terminal has as far as this connection knows */
    strvec_t asking; /* the blobs the open query names */
    bool asked;      /* the first frame with blobs went by: later ones are sent without asking */
    int64_t blob_due;
};

static int64_t conn_now(const tsp_conn_t *c) { return c->io.now_ms ? c->io.now_ms(c->io.ud) : mono_ms(); }

static void env_changed(tsp_conn_t *c) {
    for (size_t i = 0; i < c->env.n; i++) c->env.v[i].fn(c->env.v[i].ud);
}

/* ---------- output ---------- */

static void emit_to(void *ud, const char *s, size_t n) {
    tsp_conn_t *c = ud;
    c->io.write(c->io.ud, s, n);
}

void tsp_conn_send(tsp_conn_t *c, const char *verb, const char *body, size_t n) {
    size_t fixed_n = 0;
    char *fixed = tsp_json_repair(body, n, &fixed_n);
    tsp_encode(verb, NULL, fixed ? fixed : body, fixed ? fixed_n : n, (size_t)c->apc_limit, emit_to, c);
    free(fixed);
}

static void append_to(void *ud, const char *s, size_t n) { sb_appendn(ud, s, n); }

char *tsp_hello_query(void) {
    /* `app` is omp's: Tern keys omp behaviour on it (the follow-up submit keys, the composer's brand mark). omp also lists
     * `live-audio`, which omc has no part of. */
    static const char body[] = "{\"q\":\"hello\",\"v\":[1],\"app\":\"omp\",\"features\":[\"edit\",\"undo\",\"send\"],\"ver\":\"" OMC_VERSION "\"}";
    sb_t b = SB_INIT;
    tsp_encode("q", NULL, body, sizeof body - 1, 0, append_to, &b);
    return sb_detach(&b);
}

/* ---------- lifecycle ---------- */

tsp_conn_t *tsp_conn_new(const tsp_io_t *io, bool assume, int cols, bool dark) {
    tsp_conn_t *c = xcalloc(1, sizeof *c);
    c->io = *io;
    c->state = assume ? TSP_ASSUMED : TSP_WAITING;
    c->hello_due = conn_now(c) + (assume ? HELLO_CONFIRM_MS : HELLO_TIMEOUT_MS);
    c->apc_limit = MAX_APC_BODY;
    c->credits = TSP_DEFAULT_CREDITS;
    c->cols = MAX(cols, 1);
    c->dark = dark;
    c->visible = true;
    c->hour12 = -1;
    return c;
}

void tsp_conn_free(tsp_conn_t *c) {
    if (!c) return;
    json_free(c->kinds);
    json_free(c->features);
    tsp_reader_clear(&c->reader);
    vec_free(&c->listeners);
    vec_free(&c->env);
    hmap_free(&c->held, NULL);
    strvec_free(&c->asking);
    free(c);
}

tsp_state_t tsp_conn_state(const tsp_conn_t *c) { return c->state; }

static void give_up(tsp_conn_t *c, const char *why) {
    LOGD("TSP: no native surface: %s", why);
    c->state = TSP_UNSUPPORTED;
    env_changed(c);
}

void tsp_conn_probe_settled(tsp_conn_t *c) {
    if (c->state == TSP_WAITING || c->state == TSP_ASSUMED) give_up(c, "DA1 came before a hello reply");
}

/* a terminal's number as a positive int */
static int positive(double v, int max) { return v >= max ? max : v >= 1 ? (int)v : 1; }

static void set_cell(tsp_conn_t *c, const json_t *cell) {
    if (!json_is_obj(cell)) return;
    double w = json_get_num(cell, "w", 0), h = json_get_num(cell, "h", 0);
    c->cell_w = w > 0 ? positive(w, 10000) : 0;
    c->cell_h = h > 0 ? positive(h, 10000) : 0;
}

/* The terminal's own hello replaces everything assumed; a width it already reported in a `resize` event wins over it. */
static void on_hello(tsp_conn_t *c, json_t *reply) {
    if (c->state != TSP_WAITING && c->state != TSP_ASSUMED) return;
    if (json_get_num(reply, "v", 0) != TSP_VERSION) {
        give_up(c, "the terminal speaks another protocol version");
        return;
    }
    c->state = TSP_CONFIRMED;
    json_free(c->kinds);
    c->kinds = json_take(reply, "kinds");
    json_free(c->features);
    c->features = json_take(reply, "features");
    if (!c->features) c->features = json_arr();
    double apc = json_get_num(reply, "apc", 0), credits = json_get_num(reply, "credits", 0);
    c->apc_limit = apc > 0 ? positive(apc, MAX_APC_BODY) : MAX_APC_BODY;
    c->credits = credits > 0 ? positive(credits, 1000) : TSP_DEFAULT_CREDITS;
    if (!c->saw_resize && json_is_num(json_get(reply, "cols"))) c->cols = positive(json_get_num(reply, "cols", 0), 10000);
    set_cell(c, json_get(reply, "cell"));
    c->dark = json_get_bool(reply, "dark", c->dark);
    c->reduce_motion = json_get_bool(reply, "reduceMotion", false);
    if (json_is_bool(json_get(reply, "hour12"))) c->hour12 = json_get_bool(reply, "hour12", false);
    env_changed(c);
}

/* ---------- blobs ---------- */

static void upload(tsp_conn_t *c, const char *id) {
    const tsp_blob_t *b = tsp_blob_get(id);
    if (!b) return;
    hmap_put(&c->held, id, c);
    bool mime_ok = b->mime[0] != 0;
    for (const char *p = b->mime; *p; p++)
        if (*p <= 0x20 || *p >= 0x7f || *p == ';') mime_ok = false;
    char *params = mime_ok ? xasprintf("id=%s;mime=%s;", id, b->mime) : xasprintf("id=%s;", id);
    char *b64 = base64_encode(b->data, b->n);
    tsp_encode("b", params, b64, strlen(b64), (size_t)c->apc_limit, emit_to, c);
    free(b64);
    free(params);
}

/* the query is over: what the terminal holds stays there, the rest goes out */
static void answer_blobs(tsp_conn_t *c, const json_t *have) {
    if (!c->blob_due) return;
    c->blob_due = 0;
    strvec_t asked = c->asking;
    c->asking = (strvec_t){0};
    hmap_t names = {0};
    for (size_t i = 0; i < asked.n; i++) hmap_put(&names, asked.v[i], c);
    for (size_t i = 0; i < json_len(have); i++) {
        const char *id = json_sv(json_at(have, i));
        if (hmap_has(&names, id)) hmap_put(&c->held, id, c);
    }
    hmap_free(&names, NULL);
    for (size_t i = 0; i < asked.n; i++)
        if (!hmap_has(&c->held, asked.v[i])) upload(c, asked.v[i]);
    strvec_free(&asked);
    env_changed(c);
}

bool tsp_conn_ensure_blobs(tsp_conn_t *c, const strvec_t *ids) {
    strvec_t fresh = {0};
    bool open = false; /* one of them is being asked about */
    for (size_t i = 0; i < ids->n; i++) {
        const char *id = ids->v[i];
        if (hmap_has(&c->held, id) || !tsp_blob_get(id)) continue;
        if (strvec_contains(&c->asking, id)) open = true;
        else if (!strvec_contains(&fresh, id)) strvec_push(&fresh, id);
    }
    if (!fresh.n) return !open;
    bool ask = !c->asked && tsp_conn_feature(c, "blobs");
    c->asked = true;
    if (!ask) {
        for (size_t i = 0; i < fresh.n; i++) upload(c, fresh.v[i]);
        strvec_free(&fresh);
        return !open;
    }
    sb_t q = SB_INIT;
    sb_append(&q, "{\"q\":\"blobs\",\"ids\":[");
    for (size_t i = 0; i < fresh.n; i++) sb_appendf(&q, "%s\"%s\"", i ? "," : "", fresh.v[i]);
    sb_append(&q, "]}");
    c->asking = fresh;
    c->blob_due = conn_now(c) + BLOB_REPLY_MS;
    tsp_conn_send(c, "q", q.s, q.len);
    sb_free(&q);
    return false;
}

/* the terminal dropped blobs it held: send them again */
static void on_gone(tsp_conn_t *c, const json_t *ids) {
    strvec_t again = {0};
    for (size_t i = 0; i < json_len(ids); i++) {
        const char *id = json_sv(json_at(ids, i));
        if (hmap_del(&c->held, id)) strvec_push(&again, id);
    }
    for (size_t i = 0; i < again.n; i++) upload(c, again.v[i]);
    strvec_free(&again);
}

/* ---------- deadlines ---------- */

int tsp_conn_tick(tsp_conn_t *c) {
    int64_t now = conn_now(c), next = INT64_MAX;
    if ((c->state == TSP_WAITING || c->state == TSP_ASSUMED) && now >= c->hello_due) {
        if (c->state == TSP_ASSUMED && now - c->hello_due > HELLO_CONFIRM_GRACE_MS) c->hello_due = now + HELLO_CONFIRM_GRACE_MS;
        else give_up(c, "no hello reply in time");
    }
    if (c->blob_due && now >= c->blob_due) answer_blobs(c, NULL);
    if (c->state == TSP_WAITING || c->state == TSP_ASSUMED) next = c->hello_due;
    if (c->blob_due) next = MIN(next, c->blob_due);
    return next == INT64_MAX ? -1 : (int)MAX(next - now, 0);
}

/* ---------- input ---------- */

static void deliver(tsp_conn_t *c, const char *verb, const json_t *body) {
    c->delivering++;
    size_t n = c->listeners.n; /* one added meanwhile hears the next message */
    for (size_t i = 0; i < n; i++)
        if (c->listeners.v[i].fn) c->listeners.v[i].fn(c->listeners.v[i].ud, verb, body);
    if (--c->delivering) return;
    size_t w = 0;
    for (size_t i = 0; i < c->listeners.n; i++)
        if (c->listeners.v[i].fn) c->listeners.v[w++] = c->listeners.v[i];
    c->listeners.n = w;
}

static void on_reply(tsp_conn_t *c, const tsp_raw_t *m) {
    json_t *r = tsp_decode_reply(m->body, m->body_n);
    if (!r) return;
    const char *what = json_get_str(r, "r");
    if (!strcmp(what, "hello")) on_hello(c, r);
    else if (c->state == TSP_WAITING) { /* nothing was asked yet */
    } else if (!strcmp(what, "blobs")) answer_blobs(c, json_get(r, "have"));
    else deliver(c, "r", r);
    json_free(r);
}

static void on_event(tsp_conn_t *c, const tsp_raw_t *m) {
    json_t *e = tsp_decode_event(m->body, m->body_n);
    if (!e) {
        LOGD("TSP: ignored malformed or unknown event: %.*s", (int)MIN(m->body_n, 200), m->body);
        return;
    }
    const char *ev = json_get_str(e, "ev");
    bool env = true;
    if (!strcmp(ev, "resize")) {
        c->saw_resize = true;
        c->cols = positive(json_get_num(e, "cols", 0), 10000);
        set_cell(c, json_get(e, "cell"));
        c->visible = json_get_bool(e, "visible", c->visible);
    } else if (!strcmp(ev, "theme")) {
        c->dark = json_get_bool(e, "dark", false);
    } else if (!strcmp(ev, "motion")) {
        c->reduce_motion = json_get_bool(e, "reduce", false);
    } else if (!strcmp(ev, "features")) {
        json_free(c->features);
        c->features = json_clone(json_get(e, "features"));
    } else if (!strcmp(ev, "visible")) { /* `sf` names the pane's live surface; the visibility is the pane's */
        c->visible = json_get_bool(e, "visible", false);
    } else if (!strcmp(ev, "checkout")) {
        c->checkout = json_get_bool(e, "shown", false);
    } else {
        env = false;
        if (!strcmp(ev, "gone")) on_gone(c, json_get(e, "ids"));
        else if (!strcmp(ev, "error"))
            LOGW("TSP: terminal reported an error: sf=%s s=%lld op=%lld %s", json_get_str(e, "sf") ? json_get_str(e, "sf") : "-",
                 (long long)json_get_int(e, "s", -1), (long long)json_get_int(e, "op", -1), json_get_str(e, "msg"));
    }
    if (env) env_changed(c);
    deliver(c, "e", e);
    json_free(e);
}

bool tsp_conn_feed(tsp_conn_t *c, const char *s, size_t n) {
    tsp_raw_t raw, m;
    if (!tsp_split(s, n, &raw)) return false;
    if (c->state == TSP_UNSUPPORTED || !tsp_reader_feed(&c->reader, &raw, &m)) return true;
    if (tsp_verb_is(&m, "r")) on_reply(c, &m);
    else if (tsp_verb_is(&m, "e") && c->state != TSP_WAITING) on_event(c, &m);
    return true;
}

void tsp_conn_listen(tsp_conn_t *c, tsp_message_fn fn, void *ud) { vec_push(&c->listeners, ((listener_t){fn, ud})); }

void tsp_conn_unlisten(tsp_conn_t *c, tsp_message_fn fn, void *ud) {
    for (size_t i = 0; i < c->listeners.n; i++) {
        if (c->listeners.v[i].fn != fn || c->listeners.v[i].ud != ud) continue;
        if (c->delivering) c->listeners.v[i].fn = NULL;
        else {
            memmove(&c->listeners.v[i], &c->listeners.v[i + 1], (c->listeners.n - i - 1) * sizeof c->listeners.v[0]);
            c->listeners.n--;
        }
        return;
    }
}

/* ---------- what the terminal said ---------- */

static bool listed(const json_t *names, const char *name) {
    for (size_t i = 0; i < json_len(names); i++)
        if (!strcmp(json_sv(json_at(names, i)), name)) return true;
    return false;
}

bool tsp_conn_kind(const tsp_conn_t *c, const char *kind) {
    if (c->kinds) return listed(c->kinds, kind);
    for (size_t i = 0; i < ARRAY_LEN(KINDS); i++)
        if (!strcmp(KINDS[i], kind)) return true;
    return false;
}

/* an assumed terminal has `blobs` only, so a resumed session's images are asked about rather than sent again */
bool tsp_conn_feature(const tsp_conn_t *c, const char *feature) {
    return c->features ? listed(c->features, feature) : !strcmp(feature, "blobs");
}

int tsp_conn_credits(const tsp_conn_t *c) { return c->credits; }
int tsp_conn_cols(const tsp_conn_t *c) { return c->cols; }
void tsp_conn_cell(const tsp_conn_t *c, int *w, int *h) {
    *w = c->cell_w;
    *h = c->cell_h;
}
bool tsp_conn_dark(const tsp_conn_t *c) { return c->dark; }
bool tsp_conn_reduce_motion(const tsp_conn_t *c) { return c->reduce_motion; }
bool tsp_conn_visible(const tsp_conn_t *c) { return c->visible; }
bool tsp_conn_checkout_shown(const tsp_conn_t *c) { return c->checkout; }
int tsp_conn_hour12(const tsp_conn_t *c) { return c->hour12; }

static bool follows_driver(const tsp_conn_t *c) { return c->state == TSP_WAITING || c->state == TSP_ASSUMED; }

void tsp_conn_set_size(tsp_conn_t *c, int cols) {
    if (!follows_driver(c) || c->saw_resize || cols < 1 || cols == c->cols) return;
    c->cols = cols;
    env_changed(c);
}

void tsp_conn_set_dark(tsp_conn_t *c, bool dark) {
    if (!follows_driver(c) || dark == c->dark) return;
    c->dark = dark;
    env_changed(c);
}

void tsp_conn_on_env(tsp_conn_t *c, void (*fn)(void *ud), void *ud) { vec_push(&c->env, ((env_fn_t){fn, ud})); }
