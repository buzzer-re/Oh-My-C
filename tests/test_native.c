/* test_native.c - the native backend (src/tui/native/): the reconciler, frames and credits, recovery, events and pages,
 * against a fake Tern that applies every op strictly. After each step its document must equal the tree. The cases are
 * those omp pins in packages/tui/test/native/{backend,screens}.test.tsx. */
#include "tui/mdstream.h"
#include "tui/native/apc.h"
#include "tui/native/backend_surface.h"
#include "tui/native/blobs.h"
#include "tui/native/icons.h"
#include "tui/native/measure.h"
#include "tui/paint.h"

static int failures;
static const char *g_test = "";

#define CHECK(cond, ...)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__, g_test);                                          \
            fprintf(stderr, "" __VA_ARGS__);                                                                           \
            fputc('\n', stderr);                                                                                       \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

/* ---------- the terminal's document ---------- */

typedef struct mnode mnode_t;
struct mnode {
    char *id, *k;
    json_t *p;
    mnode_t *parent;
    VEC(mnode_t *) c;
    bool settled;
};

typedef struct {
    char *id;
    json_t *open; /* the `o` it was opened with */
    mnode_t *root;
    hmap_t nodes;
    char *focus;
} mdoc_t;

typedef struct {
    int64_t now;
    tsp_conn_t *conn;
    int rows;
    bool auto_ack, backlog;
    int lose;            /* frames still to be lost in transit: reported and dropped */
    VEC(mdoc_t *) docs;
    strvec_t inbox;      /* whole sequences for the program */
    strvec_t errors;     /* refused messages and ops */
    strvec_t log;        /* every message received, `verb body` */
    json_t *ops;         /* ops received since the last take_ops() */
    json_t *acks;        /* surface -> latest frame */
    size_t frames, bytes_max;
    int64_t last_s;
    strvec_t blobs;      /* held */
    bool answer_blobs, wiped;
    tsp_reader_t reader;
    char *b_params;
} tern_t;

static void mnode_free(mnode_t *n) {
    for (size_t i = 0; i < n->c.n; i++) mnode_free(n->c.v[i]);
    vec_free(&n->c);
    json_free(n->p);
    free(n->id);
    free(n->k);
    free(n);
}

static bool textual(const char *k) {
    static const char *const T[] = {"text", "md", "code", "ansi", "math", "editor", "input", "shimmer", "doc", "el"};
    for (size_t i = 0; i < ARRAY_LEN(T); i++)
        if (str_eq(T[i], k)) return true;
    return false;
}

static void unindex(mdoc_t *d, mnode_t *n) {
    hmap_del(&d->nodes, n->id);
    if (str_eq(d->focus, n->id)) {
        free(d->focus);
        d->focus = NULL;
    }
    for (size_t i = 0; i < n->c.n; i++) unindex(d, n->c.v[i]);
}

static size_t child_index(const mnode_t *p, const mnode_t *n) {
    size_t i = 0;
    while (i < p->c.n && p->c.v[i] != n) i++;
    return i;
}

static void detach(mnode_t *n) {
    mnode_t *p = n->parent;
    size_t i = child_index(p, n);
    memmove(p->c.v + i, p->c.v + i + 1, (p->c.n - i - 1) * sizeof *p->c.v);
    p->c.n--;
}

static void unsettle(mnode_t *n) {
    for (; n; n = n->parent) n->settled = false;
}

static int depth_of(const mnode_t *n) {
    int d = 0;
    for (; n; n = n->parent) d++;
    return d;
}

static mnode_t *mount_node(tern_t *t, mdoc_t *d, const json_t *j, mnode_t *parent, const char **err) {
    const char *id = json_get_str(j, "id"), *k = json_get_str(j, "k");
    if (!id || !*id || !k) return *err = "node without id or kind", NULL;
    if (!tsp_conn_kind(t->conn, k)) return *err = "unknown kind", NULL;
    if (hmap_has(&d->nodes, id)) return *err = "duplicate id", NULL;
    if (parent && depth_of(parent) >= 64) return *err = "depth limit", NULL;
    mnode_t *n = xcalloc(1, sizeof *n);
    n->id = xstrdup(id);
    n->k = xstrdup(k);
    n->parent = parent;
    n->p = json_get(j, "p") ? json_clone(json_get(j, "p")) : json_obj();
    if (json_get(j, "p") && json_len(n->p) == 0) *err = "empty p";
    const char *name;
    json_t *val, *child;
    json_obj_foreach(n->p, i, name, val) if (json_is_null(val)) *err = "null prop described";
    hmap_put(&d->nodes, id, n);
    json_arr_foreach(json_get(j, "c"), i, child) {
        mnode_t *c = mount_node(t, d, child, n, err);
        if (!c) break;
        vec_push(&n->c, c);
    }
    return n;
}

/* insert before a sibling; NULL: last */
static const char *insert(mnode_t *parent, mnode_t *n, const mnode_t *before) {
    size_t at = before ? child_index(parent, before) : parent->c.n;
    if (before && at == parent->c.n) return "before is no child of the parent";
    vec_push(&parent->c, n);
    memmove(parent->c.v + at + 1, parent->c.v + at, (parent->c.n - 1 - at) * sizeof *parent->c.v);
    parent->c.v[at] = n;
    n->parent = parent;
    unsettle(parent);
    return NULL;
}

/* the byte offset of a UTF-16 offset, SIZE_MAX when it is out of range or inside a surrogate pair */
static size_t byte_at(const char *s, size_t n, int64_t units) {
    size_t i = 0;
    while (units > 0 && i < n) {
        uint32_t cp;
        int len = utf8_decode(s + i, n - i, &cp);
        units -= cp >= 0x10000 ? 2 : 1;
        i += (size_t)len;
    }
    return units == 0 ? i : SIZE_MAX;
}

static const char *apply_op(tern_t *t, mdoc_t *d, const json_t *op) {
    const char *what = json_sv(json_at(op, 0)), *id = json_sv(json_at(op, 1));
    mnode_t *n = id ? hmap_get(&d->nodes, id) : NULL;
    size_t len = json_len(op);
    if (!what) return "no op";
    if (str_eq(what, "add")) {
        mnode_t *parent = hmap_get(&d->nodes, json_sv(json_at(op, 2)) ? json_sv(json_at(op, 2)) : "");
        const char *b = json_sv(json_at(op, 3)), *err = NULL;
        const mnode_t *before = b ? hmap_get(&d->nodes, b) : NULL;
        if (len != 5 || !parent) return "no parent";
        if (b && !before) return "unknown before";
        if (!str_eq(id, json_get_str(json_at(op, 4), "id"))) return "id mismatch";
        mnode_t *added = mount_node(t, d, json_at(op, 4), parent, &err);
        return !added ? err : err ? err : insert(parent, added, before);
    }
    if (str_eq(what, "focus")) {
        if (id && !n) return "unknown id";
        free(d->focus);
        d->focus = id ? xstrdup(id) : NULL;
        return len == 2 ? NULL : "bad focus";
    }
    if (!n) return "unknown id";
    if (str_eq(what, "reveal") || str_eq(what, "scroll")) return len == 3 && json_sv(json_at(op, 2)) ? NULL : "bad op";
    if (str_eq(what, "settle")) {
        if (n->settled) return "settled twice";
        n->settled = true;
        return len == 2 ? NULL : "bad op";
    }
    if (!n->parent) return "the root stays";
    if (str_eq(what, "del")) {
        unsettle(n->parent);
        detach(n);
        unindex(d, n);
        if (str_eq(id, "main")) t->wiped = true;
        mnode_free(n);
        return len == 2 ? NULL : "bad op";
    }
    if (str_eq(what, "move")) {
        mnode_t *parent = hmap_get(&d->nodes, json_sv(json_at(op, 2)) ? json_sv(json_at(op, 2)) : "");
        const char *b = json_sv(json_at(op, 3));
        mnode_t *before = b ? hmap_get(&d->nodes, b) : NULL;
        if (len != 4 || !parent) return "no parent";
        if ((b && !before) || before == n) return "bad before";
        for (const mnode_t *p = parent; p; p = p->parent)
            if (p == n) return "move into its own subtree";
        unsettle(n); /* a move clears the hint */
        detach(n);
        return insert(parent, n, before);
    }
    unsettle(n);
    if (str_eq(what, "set")) {
        const char *name;
        json_t *val;
        if (len != 3 || json_len(json_at(op, 2)) == 0) return "empty set";
        json_obj_foreach(json_at(op, 2), i, name, val) {
            if (json_equal(json_get(n->p, name), val)) return "set of what is there";
            if (json_is_null(val)) json_del(n->p, name);
            else json_set(n->p, name, json_clone(val));
        }
        return NULL;
    }
    if (!textual(n->k)) return "no text kind";
    const json_t *text = json_get(n->p, "text");
    const char *s = json_is_str(text) ? text->u.str.s : "";
    size_t sn = json_is_str(text) ? text->u.str.len : 0;
    sb_t out = SB_INIT;
    if (str_eq(what, "text")) {
        const json_t *more = json_at(op, 3);
        bool append = str_eq(json_sv(json_at(op, 2)), "append");
        if (len != 4 || !json_is_str(more) || (!append && !str_eq(json_sv(json_at(op, 2)), "replace"))) return "bad text op";
        if (append) sb_appendn(&out, s, sn);
        sb_appendn(&out, more->u.str.s, more->u.str.len);
    } else if (str_eq(what, "splice")) {
        const json_t *more = json_at(op, 4);
        int64_t at = (int64_t)json_at(op, 2)->u.num.d, del = (int64_t)json_at(op, 3)->u.num.d;
        size_t from = byte_at(s, sn, at), to = byte_at(s, sn, at + del);
        if (len != 5 || !json_is_str(more) || from == SIZE_MAX || to == SIZE_MAX) return "bad splice";
        sb_appendn(&out, s, from);
        sb_appendn(&out, more->u.str.s, more->u.str.len);
        sb_appendn(&out, s + to, sn - to);
    } else {
        return "unknown op";
    }
    size_t on = out.len;
    char *own = sb_detach(&out);
    json_set(n->p, "text", json_strn(own, on));
    free(own);
    return NULL;
}

static mdoc_t *doc_find(const tern_t *t, const char *id) {
    for (size_t i = 0; i < t->docs.n; i++)
        if (str_eq(t->docs.v[i]->id, id)) return t->docs.v[i];
    return NULL;
}

static void doc_drop(tern_t *t, const char *id) {
    for (size_t i = 0; i < t->docs.n; i++) {
        mdoc_t *d = t->docs.v[i];
        if (!str_eq(d->id, id)) continue;
        t->docs.v[i] = t->docs.v[--t->docs.n];
        mnode_free(d->root);
        hmap_free(&d->nodes, NULL);
        json_free(d->open);
        free(d->id);
        free(d->focus);
        free(d);
        return;
    }
}

static mnode_t *doc_node(const mdoc_t *d, const char *id) { return hmap_get(&d->nodes, id); }

static void to_program(tern_t *t, const char *verb, const char *body) {
    strvec_push_own(&t->inbox, xasprintf("\x1b_tsp;%s;%s\x1b\\", verb, body));
}
static void event(tern_t *t, const char *fmt, ...) PRINTF_LIKE(2, 3);
static void event(tern_t *t, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *body = xvasprintf(fmt, ap);
    va_end(ap);
    to_program(t, "e", body);
    free(body);
}

static void refuse(tern_t *t, const char *why, const char *what) {
    strvec_push_own(&t->errors, xasprintf("%s: %.160s", why, what));
}

static void on_frame(tern_t *t, const json_t *f) {
    const char *sf = json_get_str(f, "sf");
    mdoc_t *d = doc_find(t, sf);
    t->frames++;
    t->last_s = json_get_int(f, "s", 0);
    json_set_int(t->acks, sf, t->last_s);
    json_t *op;
    if (!d) refuse(t, "frame for unopened surface", sf);
    json_arr_foreach(json_get(f, "ops"), i, op) {
        json_push(t->ops, json_clone(op));
        const char *err = d ? apply_op(t, d, op) : NULL;
        if (!err) continue;
        char *s = json_dump_js(op);
        refuse(t, err, s);
        free(s);
    }
    if (json_len(json_get(f, "ops")) == 0) refuse(t, "empty frame", sf);
    if (t->auto_ack) event(t, "{\"ev\":\"ack\",\"sf\":\"%s\",\"s\":%lld}", sf, (long long)t->last_s);
}

static void receive(tern_t *t, char verb, const char *body, size_t n) {
    strvec_push_own(&t->log, xasprintf("%c %s", verb, verb == 'f' ? "" : body));
    if (verb == 'b') {
        unsigned char *raw = base64_decode(body, n, &(size_t){0});
        free(raw);
        const char *id = t->b_params ? strstr(t->b_params, "id=") : NULL;
        if (id) strvec_push_own(&t->blobs, xstrndup(id + 3, 64));
        return;
    }
    char *err = NULL;
    json_t *j = utf8_valid(body, n) ? json_parse(body, n, &err) : NULL;
    free(err);
    if (!j) {
        refuse(t, "malformed body", body);
        return;
    }
    if (verb == 'o') {
        const char *id = json_get_str(j, "id");
        mdoc_t *d = doc_find(t, id);
        if (json_get_bool(j, "adopt", false)) {
            if (!d) event(t, "{\"ev\":\"gone\",\"ids\":[\"%s\"]}", id);
        } else {
            doc_drop(t, id);
            d = xcalloc(1, sizeof *d);
            d->id = xstrdup(id);
            d->open = json_clone(j);
            d->root = xcalloc(1, sizeof *d->root);
            d->root->id = xstrdup(id);
            d->root->k = xstrdup("col");
            d->root->p = json_obj();
            hmap_put(&d->nodes, id, d->root);
            vec_push(&t->docs, d);
        }
    } else if (verb == 'x') {
        const char *id = json_get_str(j, "id");
        mdoc_t *d = doc_find(t, id);
        if (!d) refuse(t, "close of unknown surface", id);
        else if (!json_get_bool(j, "keep", true)) doc_drop(t, id);
        else for (int i = 0; i < 2; i++) {
            mnode_t *reg = doc_node(d, i ? "layer" : "dock");
            if (!reg) continue;
            detach(reg);
            unindex(d, reg);
            mnode_free(reg);
        }
    } else if (verb == 'f') {
        t->bytes_max = MAX(t->bytes_max, n);
        if (t->lose > 0) {
            t->lose--;
            event(t, "{\"ev\":\"error\",\"msg\":\"malformed f body: control character\"}");
        } else {
            on_frame(t, j);
        }
    } else if (verb == 'q' && t->answer_blobs) {
        json_t *have = json_arr(), *id;
        json_arr_foreach(json_get(j, "ids"), i, id) if (strvec_contains(&t->blobs, json_sv(id))) json_push(have, json_clone(id));
        char *s = json_dump_js(have), *r = xasprintf("{\"r\":\"blobs\",\"have\":%s}", s);
        to_program(t, "r", r);
        free(s);
        free(r);
        json_free(have);
    }
    json_free(j);
}

static void tern_write(void *ud, const char *s, size_t n) {
    tern_t *t = ud;
    tsp_raw_t raw, m;
    if (!tsp_split(s, n, &raw)) {
        refuse(t, "no TSP message", s);
        return;
    }
    if (tsp_verb_is(&raw, "b") && raw.params_n) {
        const char *v;
        size_t vn;
        if (tsp_param(&raw, "id", &v, &vn)) {
            free(t->b_params);
            t->b_params = xasprintf("id=%.*s", (int)vn, v);
        }
    }
    if (tsp_reader_feed(&t->reader, &raw, &m)) {
        char *body = xstrndup(m.body, m.body_n);
        receive(t, m.verb[0], body, m.body_n);
        free(body);
    }
}

static int64_t tern_now(void *ud) { return ((tern_t *)ud)->now; }
static int tern_rows(void *ud) { return ((tern_t *)ud)->rows; }
static bool tern_backlog(void *ud) { return ((tern_t *)ud)->backlog; }

static size_t sent(const tern_t *t, char verb) {
    size_t n = 0;
    for (size_t i = 0; i < t->log.n; i++) n += t->log.v[i][0] == verb;
    return n;
}

static const char *last_sent(const tern_t *t, char verb) {
    for (size_t i = t->log.n; i-- > 0;)
        if (t->log.v[i][0] == verb) return t->log.v[i] + 2;
    return "";
}

/* ---------- harness ---------- */

typedef struct {
    tern_t t;
    tui_surface_t *s;
    tsp_backend_t *b; /* one surface alone, `s:t` */
    tui_native_t *n;  /* or the program's surfaces */
    int wait;         /* the last flush's answer */
    VEC(uint64_t) evicted;
    strvec_t heard; /* what handlers noted */
    bool no_check;
} h_t;

typedef struct {
    int cols, credits;
    const char *features; /* JSON; NULL: blobs, settle, adopt, scroll */
    bool no_ack, native, held;
} opt_t;

static void plain_views(void *ud, tsp_view_t out[TUI_REGIONS]) {
    for (int r = 0; r < TUI_REGIONS; r++) out[r] = (tsp_view_t){tui_surface_region(((h_t *)ud)->s, r), 0, SIZE_MAX, NULL};
}
static bool always(void *ud) { return true; }
static tui_node_t *nothing(void *ud) { return NULL; }

static bool note_global_key(void *ud, const tui_key_t *k) {
    char id[64];
    tui_key_id(k, id, sizeof id);
    tern_t *t = ud;
    h_t *h = (h_t *)((char *)t - offsetof(h_t, t));
    strvec_push_own(&h->heard, xasprintf("global:%s", id));
    return true;
}

/* one round of a program's loop: input, then a flush, until both are quiet */
static void settle_down(h_t *h) {
    for (int i = 0; i < 50; i++) {
        tsp_conn_tick(h->t.conn);
        h->wait = h->n ? tui_native_flush(h->n) : tsp_backend_flush(h->b);
        if (!h->t.inbox.n) return;
        strvec_t in = h->t.inbox;
        h->t.inbox = (strvec_t){0};
        for (size_t k = 0; k < in.n; k++) tsp_conn_feed(h->t.conn, in.v[k], strlen(in.v[k]));
        strvec_free(&in);
    }
    CHECK(false, "input did not settle");
}

static void check_doc(h_t *h, int line);
#define CHECK_DOC(h) check_doc(h, __LINE__)

static void advance(h_t *h, int64_t ms) {
    h->t.now += ms;
    settle_down(h);
}

static json_t *take_ops(h_t *h) {
    json_t *ops = h->t.ops;
    h->t.ops = json_arr();
    return ops;
}

static void expect_json(json_t *got, const char *want, int line) { /* consumes got */
    json_t *w = json_parse_str(want);
    char *g = json_dump_js(got);
    if (!w) fprintf(stderr, "line %d: bad expectation %s\n", line, want);
    if (!w || !json_equal(got, w)) {
        fprintf(stderr, "FAIL %s:%d (%s):\n  got  %.1500s\n  want %s\n", __FILE__, line, g_test, g, want);
        failures++;
    }
    free(g);
    json_free(w);
    json_free(got);
}
#define EXPECT_JSON(got, want) expect_json(got, want, __LINE__)
/* settles, compares the document with the tree and the ops sent since the last time with `want` */
#define EXPECT_OPS(h, want)                                                                                            \
    do {                                                                                                               \
        settle_down(h);                                                                                                \
        CHECK_DOC(h);                                                                                                  \
        expect_json(take_ops(h), want, __LINE__);                                                                      \
    } while (0)
#define STR(...) #__VA_ARGS__

/* the first `take` elements of every op */
static json_t *heads(json_t *ops, size_t take) {
    json_t *op, *out = json_arr();
    json_arr_foreach(ops, i, op) {
        json_t *head = json_arr();
        for (size_t k = 0; k < take && k < json_len(op); k++) json_push(head, json_clone(json_at(op, k)));
        json_push(out, head);
    }
    json_free(ops);
    return out;
}

static tui_node_t *region(h_t *h, tui_region_t r) { return tui_surface_region(h->s, r); }
#define MAIN(h) region(h, TUI_REGION_MAIN)
#define DOCK(h) region(h, TUI_REGION_DOCK)
#define LAYER(h) region(h, TUI_REGION_LAYER)

static h_t *open_h(const char *name, opt_t o) {
    g_test = name;
    h_t *h = xcalloc(1, sizeof *h);
    tern_t *t = &h->t;
    t->now = 1000;
    t->rows = 30;
    t->auto_ack = !o.no_ack;
    t->answer_blobs = true;
    t->ops = json_arr();
    t->acks = json_obj();
    int cols = o.cols ? o.cols : 80;
    t->conn = tsp_conn_new(&(tsp_io_t){tern_write, tern_now, t}, true, cols, true);
    char *hello = xasprintf("\x1b_tsp;r;{\"r\":\"hello\",\"v\":1,\"term\":\"fake\",\"kinds\":[\"col\",\"row\",\"card\",\"section\",\"text\","
                            "\"md\",\"code\",\"ansi\",\"image\",\"kv\",\"tree\",\"list\",\"item\",\"editor\",\"input\",\"button\","
                            "\"menu\",\"doc\",\"overlay\",\"toast\",\"rows\",\"picker\",\"prefs\",\"tool\",\"el\",\"shimmer\"],"
                            "\"features\":%s,\"credits\":%d,\"cols\":%d}\x1b\\",
                            o.features ? o.features : "[\"blobs\",\"settle\",\"adopt\",\"scroll\"]", o.credits ? o.credits : 2, cols);
    tsp_conn_feed(t->conn, hello, strlen(hello));
    free(hello);
    CHECK(tsp_conn_state(t->conn) == TSP_CONFIRMED, "the hello is taken");
    h->s = tui_surface_new();
    tui_native_opts_t opts = {.title = o.native ? "app" : NULL,
                              .role = o.native ? "app.session" : NULL,
                              .on_key = note_global_key,
                              .backlog = tern_backlog,
                              .rows = tern_rows,
                              .now_ms = tern_now,
                              .ud = t};
    if (o.native) h->n = tui_native_new(t->conn, h->s, &opts);
    else h->b = tsp_backend_new(t->conn, h->s, &opts,
                                &(tsp_backend_cfg_t){.id = "s:t", .views = plain_views, .active = always, .keys = nothing, .ud = h});
    return h;
}

static void start(h_t *h, bool held) {
    if (h->n) tui_native_start(h->n, held);
    else tsp_backend_start(h->b, held);
    settle_down(h);
    json_free(take_ops(h));
    if (!h->n && !held && h->t.auto_ack) CHECK_DOC(h);
}

static void close_h(h_t *h) {
    for (size_t i = 0; i < h->t.errors.n; i++) {
        fprintf(stderr, "FAIL (%s) the terminal refused: %s\n", g_test, h->t.errors.v[i]);
        failures++;
    }
    if (h->n) tui_native_stop(h->n);
    tui_native_free(h->n);
    tsp_backend_free(h->b);
    tui_surface_free(h->s);
    tsp_conn_free(h->t.conn);
    while (h->t.docs.n) doc_drop(&h->t, h->t.docs.v[0]->id);
    vec_free(&h->t.docs);
    strvec_free(&h->t.inbox);
    strvec_free(&h->t.errors);
    strvec_free(&h->t.log);
    strvec_free(&h->t.blobs);
    strvec_free(&h->heard);
    json_free(h->t.ops);
    json_free(h->t.acks);
    tsp_reader_clear(&h->t.reader);
    free(h->t.b_params);
    vec_free(&h->evicted);
    free(h);
}

static void ack_all(h_t *h) {
    const char *sf;
    json_t *s;
    json_obj_foreach(h->t.acks, i, sf, s) event(&h->t, "{\"ev\":\"ack\",\"sf\":\"%s\",\"s\":%lld}", sf, (long long)s->u.num.i);
    settle_down(h);
}

static mdoc_t *doc(h_t *h) {
    static mdoc_t none;
    mdoc_t *d = doc_find(&h->t, "s:t");
    CHECK(d, "the surface is open");
    return d ? d : &none;
}

static json_t *props_of(h_t *h, const char *id) {
    mnode_t *n = doc_node(doc(h), id);
    return n ? json_clone(n->p) : json_null();
}

/* the document below `id` as `[kind, props, [children]]` lists */
static json_t *shape_of(const mnode_t *n) {
    json_t *out = json_arr();
    for (size_t i = 0; n && i < n->c.n; i++) {
        json_t *one = json_arr();
        json_push_str(one, n->c.v[i]->k);
        json_push(one, json_clone(n->c.v[i]->p));
        if (n->c.v[i]->c.n) json_push(one, shape_of(n->c.v[i]));
        json_push(out, one);
    }
    return out;
}
static json_t *shape(h_t *h, const char *id) { return shape_of(doc_node(doc(h), id)); }

/* the ids of a node's children, in order */
static char *kid_ids(h_t *h, const char *id) {
    sb_t b = SB_INIT;
    mnode_t *n = doc_node(doc(h), id);
    for (size_t i = 0; n && i < n->c.n; i++) sb_appendf(&b, "%s%s", i ? " " : "", n->c.v[i]->id);
    return sb_detach(&b);
}
#define EXPECT_STR(got_owned, want)                                                                                    \
    do {                                                                                                               \
        char *got_ = (got_owned);                                                                                      \
        CHECK(str_eq(got_, want), "got `%s`, want `%s`", got_, want);                                                  \
        free(got_);                                                                                                    \
    } while (0)

/* ---------- nodes ---------- */

/* `props` JSON or NULL, then the children up to NULL */
static tui_node_t *node(const char *kind, const char *key, const char *props, ...) {
    tui_node_t *n = tui_node_new(kind), *child;
    if (key) tui_node_set_key(n, key);
    if (props) {
        json_t *p = json_parse_str(props);
        CHECK(p, "props: %s", props);
        tui_node_set_props(n, p);
    }
    va_list ap;
    va_start(ap, props);
    while ((child = va_arg(ap, tui_node_t *))) tui_node_add(n, child);
    va_end(ap);
    return n;
}
#define N(kind, key, ...) node(kind, key, __VA_ARGS__, NULL)

static tui_node_t *txt(const char *key, const char *s) {
    tui_node_t *n = tui_node_new("text");
    tui_node_set_key(n, key);
    tui_node_set_str(n, "text", s);
    return n;
}

typedef struct {
    int paints;
    const char *row; /* repeated over the width */
} canvas_ud_t;

static void paint_row(tui_node_t *n, int width, strvec_t *out, void *ud) {
    canvas_ud_t *c = ud;
    c->paints++;
    sb_t b = SB_INIT;
    if (c->row[1]) sb_append(&b, c->row);
    else sb_repeat(&b, c->row, width);
    strvec_push_own(out, sb_detach(&b));
}

static tui_node_t *canvas(canvas_ud_t *c) { return tui_node_canvas(&(tui_canvas_t){.paint = paint_row, .ud = c}); }

static bool hear(tui_node_t *n, const tui_event_t *ev, void *ud) {
    static const char *const NAMES[] = {"toggle", "select", "activate", "range",  "action",     "change",      "edit",      "undo",
                                        "send",   "hold",   "focus",    "doc",    "comment",    "commentNote", "uncomment", "editing"};
    if (ev->type == TUI_EV_FOCUS) return false;
    h_t *h = ud;
    sb_t b = SB_INIT;
    sb_appendf(&b, "%s key=%s", NAMES[ev->type], ev->key);
    if (ev->item) sb_appendf(&b, " item=%s", ev->item);
    if (ev->act) sb_appendf(&b, " act=%s", ev->act);
    if (ev->value) sb_appendf(&b, " value=%s", ev->value);
    if (ev->text) sb_appendf(&b, " text=%.*s", (int)ev->text_len, ev->text);
    if (ev->type == TUI_EV_RANGE || ev->type == TUI_EV_EDIT || ev->type == TUI_EV_COMMENT) sb_appendf(&b, " from=%d", (int)ev->from);
    if (ev->type == TUI_EV_RANGE || ev->type == TUI_EV_EDIT) sb_appendf(&b, " to=%d", (int)ev->to);
    if (ev->type == TUI_EV_EDIT) sb_appendf(&b, " cursor=%d len=%d", (int)ev->cursor, (int)ev->len);
    if (ev->mods && ev->mods->n) sb_appendf(&b, " mods=%s", ev->mods->v[0]);
    if (ev->json) {
        char *j = json_dump_js(ev->json);
        sb_appendf(&b, " json=%s", j);
        free(j);
    }
    if (ev->type == TUI_EV_TOGGLE || ev->type == TUI_EV_HOLD || ev->type == TUI_EV_EDITING || ev->has_on)
        sb_append(&b, ev->on ? " on" : " off");
    strvec_push_own(&h->heard, sb_detach(&b));
    return true;
}

static tui_node_t *hearing(h_t *h, tui_node_t *n) {
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = hear, .ud = h});
    return n;
}

static char *heard(h_t *h) {
    char *s = strvec_join(&h->heard, "\n");
    strvec_free(&h->heard);
    return s;
}

/* an editor that applies its own edits, and types what no widget is there to type */
static bool edit_self(tui_node_t *n, const tui_event_t *ev, void *ud) {
    if (ev->type != TUI_EV_EDIT) return false;
    const json_t *text = json_get(tui_node_props(n), "text");
    const char *s = text->u.str.s;
    size_t len = text->u.str.len, from = byte_at(s, len, ev->from), to = byte_at(s, len, ev->to);
    if (from == SIZE_MAX || to == SIZE_MAX) return true;
    sb_t b = SB_INIT;
    sb_appendn(&b, s, from);
    sb_appendn(&b, ev->text, ev->text_len);
    sb_appendn(&b, s + to, len - to);
    tui_node_set_str(n, "text", sb_cstr(&b));
    sb_free(&b);
    return true;
}

static bool type_self(tui_node_t *n, const tui_key_t *k, void *ud) {
    const json_t *text = json_get(tui_node_props(n), "text");
    const char *s = tui_key_text(k);
    if (!s) return k->kind == TUI_KEY_LEFT;
    int64_t end = (int64_t)text->u.str.len; /* ASCII here */
    return tui_node_bubble(n, &(tui_event_t){.type = TUI_EV_EDIT, .key = "", .text = s, .text_len = strlen(s), .from = end, .to = end,
                                             .cursor = end + 1, .len = end});
}

static tui_node_t *self_editing(const char *key) {
    tui_node_t *n = N("editor", key, "{\"text\":\"\"}");
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = edit_self, .on_key = type_self});
    return n;
}

static void press(h_t *h, const char *bytes) {
    tui_key_t keys[8];
    size_t n = tui_keys_decode_all(bytes, strlen(bytes), keys, 8);
    for (size_t i = 0; i < n; i++) {
        if (h->n) tui_native_key(h->n, &keys[i]);
        else tsp_backend_key(h->b, &keys[i]);
        tui_key_free(&keys[i]);
    }
    settle_down(h);
}

static void set_text(tui_node_t *n, const char *s) { tui_node_set_str(n, "text", s); }

/* a node with a parent goes elsewhere */
static void move_to(tui_node_t *parent, size_t at, tui_node_t *n) { tui_node_insert(parent, at, tui_node_ref(n)); }

static void replace_child(tui_node_t *parent, size_t at, tui_node_t *n) {
    tui_node_remove(parent, tui_node_at(parent, at));
    tui_node_insert(parent, at, n);
}

/* ---------- the reference: the document the tree describes ---------- */

typedef VEC(tui_node_t *) nodes_t;

static bool is_evicted(const h_t *h, const tui_node_t *n) {
    for (size_t i = 0; i < h->evicted.n; i++)
        if (h->evicted.v[i] == tui_node_id(n)) return true;
    return false;
}

static bool floats(const tui_node_t *n) {
    const char *k = tui_node_kind(n);
    return str_eq(k, "overlay") || (str_eq(k, "picker") && !str_eq(json_get_str(tui_node_props(n), "size"), "screen"));
}

static const char *id_of(const h_t *h, const tui_node_t *n) { return tsp_backend_id_of(h->b, n); }

static tui_node_t *keyed(const h_t *h, const tui_node_t *n, const char *key, bool hoisting) {
    for (size_t i = 0; i < tui_node_count(n); i++) {
        tui_node_t *kid = tui_node_at(n, i);
        if (str_eq(tui_node_key(kid), key) && !(hoisting && floats(kid)) && !is_evicted(h, kid)) return kid;
    }
    return NULL;
}

/* props where omc and the terminal may spell the same differently: an empty text and none */
static void drop_empty_text(json_t *p) {
    const json_t *t = json_get(p, "text");
    if (json_is_str(t) && !t->u.str.len) json_del(p, "text");
}

static json_t *want_props(h_t *h, tui_node_t *n, bool hoisting) {
    json_t *p = json_clone(tui_node_props(n));
    const char *k = tui_node_kind(n);
    json_del(p, "term");
    for (size_t i = 0; i < p->u.obj.n;)
        if (json_is_null(p->u.obj.vals[i])) json_del(p, p->u.obj.keys[i]);
        else i++;
    const tui_canvas_t *c = tui_node_canvas_of(n);
    if (c) {
        canvas_ud_t ud = *(canvas_ud_t *)c->ud;
        strvec_t rows = {0};
        c->paint(n, tsp_conn_cols(h->t.conn), &rows, &ud);
        json_t *lines = json_arr();
        for (size_t i = 0; i < rows.n; i++) json_push_str(lines, rows.v[i]);
        strvec_free(&rows);
        json_set(p, "lines", lines);
        json_set_int(p, "cols", tsp_conn_cols(h->t.conn));
    }
    if (str_eq(k, "md")) {
        json_del(p, "links");
        json_del(p, "prepared");
        const json_t *text = json_get(p, "text");
        if (json_get_bool(p, "stream", false) && json_is_str(text)) {
            size_t held = tui_md_hold_table_row(text->u.str.s, text->u.str.len), len = held;
            char *closed = tui_md_speculative(text->u.str.s, held, &len);
            json_t *final = json_strn(closed ? closed : text->u.str.s, len);
            free(closed);
            json_set(p, "text", final);
        }
    }
    const char *ref = str_eq(k, "overlay") ? "end" : str_eq(k, "card") || str_eq(k, "section") ? "head" : NULL;
    tui_node_t *named = ref && !json_get(p, ref) ? keyed(h, n, ref, hoisting) : NULL;
    if (named) json_set_str(p, ref, id_of(h, named));
    const char *selected = str_eq(k, "list") ? json_get_str(p, "selected") : NULL;
    if (selected) {
        tui_node_t *item = keyed(h, n, selected, hoisting);
        if (!item) item = tui_node_at(n, strspn(selected, "0123456789") == strlen(selected) ? (size_t)atoi(selected) : SIZE_MAX);
        json_set(p, "selected", item ? json_str(id_of(h, item)) : json_null());
        if (!item) json_del(p, "selected");
    }
    json_del(p, "anchor"); /* the anchor tests look at those */
    drop_empty_text(p);
    return p;
}

static bool check_nodes(h_t *h, const mnode_t *parent, const nodes_t *want, bool hoisting, nodes_t *hoists, sb_t *why);

static bool check_node(h_t *h, const mnode_t *got, tui_node_t *n, bool hoisting, nodes_t *hoists, sb_t *why) {
    const char *kind = tui_node_canvas_of(n) ? "rows" : tui_node_kind(n);
    if (!str_eq(got->k, kind) || !str_eq(got->id, id_of(h, n))) {
        sb_appendf(why, "%s <%s> where %s <%s> should be", got->id, got->k, id_of(h, n) ? id_of(h, n) : "(none)", kind);
        return false;
    }
    json_t *want = want_props(h, n, hoisting), *have = json_clone(got->p);
    json_del(have, "anchor");
    drop_empty_text(have);
    bool same = json_equal(have, want);
    if (!same) {
        char *a = json_dump_js(have), *b = json_dump_js(want);
        sb_appendf(why, "%s has %.300s, want %.300s", got->id, a, b);
        free(a);
        free(b);
    }
    json_free(want);
    json_free(have);
    nodes_t kids = {0};
    for (size_t i = 0; i < tui_node_count(n); i++) vec_push(&kids, tui_node_at(n, i));
    same = same && check_nodes(h, got, &kids, hoisting, hoists, why);
    vec_free(&kids);
    return same;
}

static bool check_nodes(h_t *h, const mnode_t *parent, const nodes_t *want, bool hoisting, nodes_t *hoists, sb_t *why) {
    size_t at = 0;
    for (size_t i = 0; i < want->n; i++) {
        tui_node_t *n = want->v[i];
        if (hoisting && floats(n)) {
            vec_push(hoists, n);
            continue;
        }
        if (is_evicted(h, n)) continue;
        if (at >= parent->c.n) {
            sb_appendf(why, "%s lacks its child %zu", parent->id, at);
            return false;
        }
        if (!check_node(h, parent->c.v[at++], n, hoisting, hoists, why)) return false;
    }
    if (at != parent->c.n) sb_appendf(why, "%s has %zu children, want %zu", parent->id, parent->c.n, at);
    return at == parent->c.n;
}

/* the terminal's document equals the described tree, ids and settle hints included */
static void check_doc(h_t *h, int line) {
    if (h->n || h->no_check) return;
    static const char *const IDS[] = {"main", "dock", "layer"};
    mdoc_t *d = doc(h);
    if (h->t.wiped) h->evicted.n = 0; /* described anew */
    h->t.wiped = false;
    sb_t why = SB_INIT;
    nodes_t hoists = {0}, layer = {0};
    for (int r = 0; r < TUI_REGIONS && !why.len; r++) {
        const mnode_t *got = doc_node(d, IDS[r]);
        if (!got || child_index(d->root, got) != (size_t)r) {
            sb_appendf(&why, "no region %s", IDS[r]);
            break;
        }
        nodes_t kids = {0};
        if (r == TUI_REGION_LAYER)
            for (size_t i = 0; i < hoists.n; i++) vec_push(&kids, hoists.v[i]);
        for (size_t i = 0; i < tui_node_count(region(h, r)); i++) vec_push(&kids, tui_node_at(region(h, r), i));
        check_nodes(h, got, &kids, r != TUI_REGION_LAYER, r == TUI_REGION_LAYER ? &layer : &hoists, &why);
        vec_free(&kids);
    }
    for (size_t i = 0; i < tui_node_count(MAIN(h)) && !why.len; i++) {
        const tui_node_t *n = tui_node_at(MAIN(h), i);
        const char *id = id_of(h, n);
        if (id && !floats(n) && doc_node(d, id)->settled != tui_node_settled(n) && tsp_conn_feature(h->t.conn, "settle"))
            sb_appendf(&why, "%s: settle hint %d, want %d", id, doc_node(d, id)->settled, tui_node_settled(n));
    }
    if (why.len) {
        fprintf(stderr, "FAIL %s:%d (%s): the document is not the tree: %s\n", __FILE__, line, g_test, why.s);
        failures++;
    }
    sb_free(&why);
    vec_free(&hoists);
    vec_free(&layer);
}

/* the terminal evicts settled main blocks, as its retention budget does */
static void evict_node(h_t *h, mdoc_t *d, mnode_t *n) {
    char *id = xstrdup(n->id);
    detach(n);
    unindex(d, n);
    mnode_free(n);
    event(&h->t, "{\"ev\":\"gone\",\"sf\":\"%s\",\"ids\":[\"%s\"]}", d->id, id);
    free(id);
}

static void evict(h_t *h, const char *id) {
    mdoc_t *d = doc(h);
    mnode_t *n = doc_node(d, id);
    CHECK(n && n->settled, "%s is there and settled", id);
    for (size_t i = 0; i < tui_node_count(MAIN(h)); i++) {
        const tui_node_t *m = tui_node_at(MAIN(h), i);
        if (str_eq(id_of(h, m), id)) vec_push(&h->evicted, tui_node_id(m));
    }
    if (n) evict_node(h, d, n);
}

/* ---------- reconciler ---------- */

static void test_props_and_order(void) {
    h_t *h = open_h("props", (opt_t){0});
    tui_node_t *spans = N("text", NULL, "{\"spans\":[{\"t\":\"a\"}]}"), *card = N("card", NULL, "{\"title\":\"Run\",\"tone\":\"info\"}", spans);
    tui_node_add(MAIN(h), card);
    tui_node_add(DOCK(h), N("editor", NULL, "{\"text\":\"\"}"));
    tsp_backend_start(h->b, false);
    CHECK(str_eq(last_sent(&h->t, 'o'), "{\"id\":\"s:t\",\"mode\":\"inline\"}"), "open: %s", last_sent(&h->t, 'o'));
    EXPECT_OPS(h, "[[\"add\",\"main\",\"s:t\",null,{\"id\":\"main\",\"k\":\"col\"}],[\"add\",\"dock\",\"s:t\",null,{\"id\":\"dock\",\"k\":\"col\"}],"
                  "[\"add\",\"layer\",\"s:t\",null,{\"id\":\"layer\",\"k\":\"col\"}],[\"add\",\"main/0\",\"main\",null,{\"id\":\"main/0\",\"k\":\"card\","
                  "\"p\":{\"title\":\"Run\",\"tone\":\"info\"},\"c\":[{\"id\":\"main/0/0\",\"k\":\"text\",\"p\":{\"spans\":[{\"t\":\"a\"}]}}]}],"
                  "[\"add\",\"dock/0\",\"dock\",null,{\"id\":\"dock/0\",\"k\":\"editor\",\"p\":{\"text\":\"\"}}]]");
    tui_node_set(spans, "spans", json_parse_str("[{\"t\":\"a\"}]"));
    EXPECT_OPS(h, "[]");
    tui_node_set_str(card, "tone", "error");
    EXPECT_OPS(h, "[[\"set\",\"main/0\",{\"tone\":\"error\"}]]");
    tui_node_set(card, "tone", NULL);
    EXPECT_OPS(h, "[[\"set\",\"main/0\",{\"tone\":null}]]");
    close_h(h);

    h = open_h("keyed children", (opt_t){0});
    tui_node_t *list = N("list", NULL, NULL), *it[4];
    for (int i = 0; i < 4; i++) tui_node_add(list, it[i] = N("item", (const char *const[]){"a", "b", "c", "d"}[i], "{\"label\":\"x\"}"));
    tui_node_add(MAIN(h), list);
    start(h, false);
    EXPECT_STR(kid_ids(h, "main/0"), "main/0/a main/0/b main/0/c main/0/d");
    move_to(list, 0, it[3]);
    EXPECT_OPS(h, "[[\"move\",\"main/0/d\",\"main/0\",\"main/0/a\"]]");
    tui_node_insert(list, 2, N("item", "x", "{\"label\":\"x\"}"));
    EXPECT_OPS(h, "[[\"add\",\"main/0/x\",\"main/0\",\"main/0/b\",{\"id\":\"main/0/x\",\"k\":\"item\",\"p\":{\"label\":\"x\"}}]]");
    tui_node_remove(list, it[0]);
    EXPECT_OPS(h, "[[\"del\",\"main/0/a\"]]");
    for (size_t i = 0; i < 3; i++) move_to(list, i, tui_node_at(list, 3)); /* reversed */
    settle_down(h);
    CHECK_DOC(h);
    EXPECT_JSON(heads(take_ops(h), 1), "[[\"move\"],[\"move\"],[\"move\"]]");
    EXPECT_STR(kid_ids(h, "main/0"), "main/0/c main/0/b main/0/x main/0/d");
    close_h(h);

    /* rows the program keeps and hands over again (json_ref): nothing to send, and either may let go of them first */
    h = open_h("shared rows", (opt_t){0});
    json_t *rows = json_parse_str("[{\"id\":\"a\"},{\"id\":\"b\"}]");
    tui_node_t *picker = N("picker", NULL, "{\"size\":\"screen\",\"query\":\"\"}");
    tui_node_set(picker, "items", json_ref(rows));
    tui_node_add(MAIN(h), picker);
    start(h, false);
    tui_node_t *fresh = N("picker", NULL, "{\"size\":\"screen\",\"query\":\"b\"}");
    tui_node_set(fresh, "items", json_ref(rows));
    tui_node_patch(picker, fresh);
    EXPECT_OPS(h, "[[\"set\",\"main/0\",{\"query\":\"b\"}]]");
    json_free(rows);
    EXPECT_JSON(json_clone(json_get(tui_node_props(picker), "items")), "[{\"id\":\"a\"},{\"id\":\"b\"}]");
    tui_node_set(picker, "items", json_parse_str("[{\"id\":\"b\"}]"));
    EXPECT_OPS(h, "[[\"set\",\"main/0\",{\"items\":[{\"id\":\"b\"}]}]]");
    close_h(h);
}

static void test_identity(void) {
    h_t *h = open_h("takeover and renew", (opt_t){0});
    tui_node_add(MAIN(h), txt(NULL, "a"));
    start(h, false);
    replace_child(MAIN(h), 0, txt(NULL, "b"));
    EXPECT_OPS(h, "[[\"text\",\"main/0\",\"replace\",\"b\"]]");
    replace_child(MAIN(h), 0, txt(NULL, "c"));
    tsp_backend_renew(h->b);
    EXPECT_OPS(h, "[[\"add\",\"main/0~1\",\"main\",null,{\"id\":\"main/0~1\",\"k\":\"text\",\"p\":{\"text\":\"c\"}}],[\"del\",\"main/0\"]]");
    replace_child(MAIN(h), 0, txt(NULL, "d"));
    EXPECT_OPS(h, "[[\"text\",\"main/0~1\",\"replace\",\"d\"]]");
    close_h(h);

    h = open_h("a node that moved up is taken over where it is", (opt_t){0});
    for (int i = 0; i < 3; i++) tui_node_add(MAIN(h), txt(NULL, "x"));
    tui_node_add(MAIN(h), N("col", NULL, NULL, txt(NULL, "a")));
    start(h, false);
    tui_node_remove(MAIN(h), tui_node_at(MAIN(h), 0));
    EXPECT_OPS(h, "[[\"del\",\"main/0\"]]");
    replace_child(MAIN(h), 2, N("col", NULL, NULL, txt(NULL, "ab")));
    EXPECT_OPS(h, "[[\"text\",\"main/3/0\",\"append\",\"b\"]]");
    close_h(h);

    h = open_h("another kind", (opt_t){0});
    tui_node_t *col = N("col", NULL, NULL, txt(NULL, "x"));
    tui_node_add(MAIN(h), col);
    start(h, false);
    replace_child(col, 0, N("code", NULL, "{\"text\":\"x\"}"));
    EXPECT_OPS(h, "[[\"add\",\"main/0/0~1\",\"main/0\",null,{\"id\":\"main/0/0~1\",\"k\":\"code\",\"p\":{\"text\":\"x\"}}],[\"del\",\"main/0/0\"]]");
    close_h(h);

    h = open_h("out of a deleted subtree", (opt_t){0});
    tui_node_t *leaf = txt("leaf", "kept"), *box = N("card", "box", NULL, leaf), *dest = N("section", "dest", NULL);
    col = N("col", NULL, NULL, box, dest);
    tui_node_add(MAIN(h), col);
    start(h, false);
    move_to(dest, 0, leaf);
    tui_node_remove(col, box);
    EXPECT_OPS(h, "[[\"move\",\"main/0/box/leaf\",\"main/0/dest\",null],[\"del\",\"main/0/box\"]]");
    /* into a new subtree: described there, the old one deleted */
    tui_node_t *fresh = N("card", "new", NULL);
    move_to(fresh, 0, leaf);
    tui_node_add(col, fresh);
    settle_down(h);
    CHECK_DOC(h);
    EXPECT_JSON(heads(take_ops(h), 2), "[[\"add\",\"main/0/new\"],[\"del\",\"main/0/box/leaf\"]]");
    close_h(h);

    h = open_h("escaped keys", (opt_t){0});
    tui_node_add(MAIN(h), txt("a/b%~^", "x"));
    tui_node_add(MAIN(h), txt("same", "1"));
    tui_node_add(MAIN(h), txt("same", "2"));
    start(h, false);
    EXPECT_STR(kid_ids(h, "main"), "main/a%2Fb%25%7E%5E main/same main/same~1");
    close_h(h);
}

static void test_text(void) {
    h_t *h = open_h("text ops", (opt_t){0});
    tui_node_t *md = N("md", NULL, "{\"stream\":true,\"text\":\"Hello\"}"), *ed = N("editor", NULL, "{\"text\":\"a😀b\"}");
    tui_node_t *out = N("ansi", NULL, "{\"text\":\"first\"}");
    tui_node_add(MAIN(h), md);
    tui_node_add(MAIN(h), out);
    tui_node_add(DOCK(h), ed);
    start(h, false);
    tui_node_append_text(md, ", wörld", strlen(", wörld"));
    EXPECT_OPS(h, "[[\"text\",\"main/0\",\"append\",\", wörld\"]]");
    set_text(md, "see [docs](https://ex");
    settle_down(h);
    json_free(take_ops(h));
    EXPECT_JSON(props_of(h, "main/0"), "{\"stream\":true,\"text\":\"see [docs](https://ex)\"}");
    set_text(md, "see [docs](https://example.com) now");
    EXPECT_OPS(h, "[[\"splice\",\"main/0\",21,1,\"ample.com) now\"]]");
    set_text(md, "Bye");
    EXPECT_OPS(h, "[[\"text\",\"main/0\",\"replace\",\"Bye\"]]");
    /* offsets are UTF-16 units; a cut never splits a character */
    set_text(ed, "a😀xb");
    EXPECT_OPS(h, "[[\"splice\",\"dock/0\",3,0,\"x\"]]");
    set_text(ed, "a😁xb"); /* shares three bytes, and in UTF-16 the first half */
    EXPECT_OPS(h, "[[\"splice\",\"dock/0\",1,2,\"😁\"]]");
    set_text(ed, "");
    EXPECT_OPS(h, "[[\"splice\",\"dock/0\",0,5,\"\"]]");
    /* a command's output past its limit: the head stays, the line counting what is left out changes, the tail slides */
    char kept[400];
    memset(kept, '-', sizeof kept - 1);
    kept[sizeof kept - 1] = 0;
#define OUTPUT(before, after) (free(shown), shown = xasprintf("%s€%s%s", before, kept, after))
    char *shown = NULL;
    set_text(out, OUTPUT("one\n[2 left out]\n€ four\n", ""));
    settle_down(h);
    json_free(take_ops(h));
    set_text(out, OUTPUT("one\n[3 left out]\n", "\nseven"));
    EXPECT_OPS(h, "[[\"splice\",\"main/1\",5,19,\"3 left out]\\n\"],[\"text\",\"main/1\",\"append\",\"\\nseven\"]]");
    set_text(out, OUTPUT("", "\nseven\neight"));
    EXPECT_OPS(h, "[[\"splice\",\"main/1\",0,17,\"\"],[\"text\",\"main/1\",\"append\",\"\\neight\"]]");
    set_text(out, "nothing of it");
    EXPECT_OPS(h, "[[\"text\",\"main/1\",\"replace\",\"nothing of it\"]]");
    free(shown);
#undef OUTPUT
    h->no_check = true; /* a character cut off in the middle shows as U+FFFD until the rest is there */
    set_text(md, "Bye \xe2\x82");
    settle_down(h);
    set_text(md, "Bye \xe2\x82\xac");
    settle_down(h);
    h->no_check = false;
    CHECK_DOC(h);
    json_free(take_ops(h));
    set_text(md, "| a | b |\n|---|---|\n| 1 | 2 |\n| 3");
    settle_down(h);
    EXPECT_JSON(props_of(h, "main/0"), "{\"stream\":true,\"text\":\"| a | b |\\n|---|---|\\n| 1 | 2 |\\n\"}");
    json_free(take_ops(h));
    tui_node_append_text(md, " | 4 |\n", 7);
    EXPECT_OPS(h, "[[\"text\",\"main/0\",\"append\",\"| 3 | 4 |\\n\"]]");
    /* text already final, link schemes and terminal-only facts stay home */
    tui_node_set_bool(md, "prepared", true);
    tui_node_set(md, "links", json_parse_str("[\"x\"]"));
    tui_node_set(md, "term", json_parse_str("{\"a\":1}"));
    set_text(md, "see [docs](https://ex");
    settle_down(h);
    EXPECT_JSON(props_of(h, "main/0"), "{\"stream\":true,\"text\":\"see [docs](https://ex\"}");
    close_h(h);
}

static void test_settle(void) {
    h_t *h = open_h("settle", (opt_t){0});
    tui_node_t *out = txt(NULL, "running"), *card = N("card", NULL, "{\"title\":\"running\"}", out);
    tui_node_add(MAIN(h), card);
    start(h, false);
    tui_node_set_str(card, "title", "done");
    set_text(out, "done");
    tui_node_settle(card);
    EXPECT_OPS(h, "[[\"set\",\"main/0\",{\"title\":\"done\"}],[\"text\",\"main/0/0\",\"replace\",\"done\"],[\"settle\",\"main/0\"]]");
    EXPECT_OPS(h, "[]");
    set_text(out, "changed after settle");
    settle_down(h);
    CHECK_DOC(h);
    EXPECT_JSON(heads(take_ops(h), 2), "[[\"del\",\"main/0\"],[\"add\",\"main/0\"],[\"settle\",\"main/0\"]]");
    /* a change that describes the same sends nothing, and leaves the scroll alone */
    tui_node_set_reveal(out, (tui_reveal_t){TUI_REVEAL_END, 0});
    set_text(out, "other");
    set_text(out, "changed after settle");
    EXPECT_OPS(h, "[]");
    close_h(h);

    h = open_h("a last update that replaces a nested child", (opt_t){0});
    tui_node_t *col = N("col", NULL, NULL, N("button", NULL, "{\"text\":\"Cancel\"}"));
    card = N("card", "call", NULL, col);
    tui_node_add(MAIN(h), card);
    start(h, false);
    replace_child(col, 0, txt(NULL, "Result"));
    tui_node_settle(card);
    settle_down(h);
    CHECK_DOC(h); /* the settle hint survives the delete */
    json_t *ops = take_ops(h);
    EXPECT_JSON(json_clone(json_at(ops, json_len(ops) - 1)), "[\"settle\",\"main/call\"]");
    json_free(ops);
    close_h(h);

    h = open_h("only the settled block that changed", (opt_t){0});
    tui_node_t *fold = hearing(h, N("section", "fold", "{\"collapsible\":true,\"collapsed\":true}"));
    tui_node_add(MAIN(h), N("card", "details", NULL, fold));
    tui_node_add(MAIN(h), txt("after", "Following message"));
    tui_node_settle(tui_node_at(MAIN(h), 0));
    start(h, false);
    event(&h->t, "{\"ev\":\"toggle\",\"sf\":\"s:t\",\"id\":\"main/details/fold\",\"collapsed\":false}");
    settle_down(h);
    EXPECT_STR(heard(h), "toggle key=details/fold off");
    tui_node_set_bool(fold, "collapsed", false);
    tui_node_add(fold, N("md", "body", "{\"text\":\"Full details\"}"));
    settle_down(h);
    CHECK_DOC(h);
    EXPECT_STR(kid_ids(h, "main"), "main/details main/after");
    EXPECT_JSON(heads(take_ops(h), 2), "[[\"del\",\"main/details\"],[\"add\",\"main/details\"],[\"settle\",\"main/details\"]]");
    /* described again on request, though it looks the same; any node of the block names it */
    tsp_backend_redescribe(h->b, fold);
    settle_down(h);
    CHECK_DOC(h);
    EXPECT_JSON(heads(take_ops(h), 2), "[[\"del\",\"main/details\"],[\"add\",\"main/details\"],[\"settle\",\"main/details\"]]");
    tsp_backend_redescribe(h->b, tui_node_at(MAIN(h), 1)); /* not settled: it is diffed anyway */
    EXPECT_OPS(h, "[]");
    close_h(h);

    h = open_h("a rebuilt transcript", (opt_t){0});
    for (int round = 0; round < 4; round++) {
        const char *text = round < 3 ? "a" : "b";
        tui_node_clear(MAIN(h));
        tui_node_add(MAIN(h), N("card", "call", "{\"title\":\"Run\",\"n\":[1,{\"x\":null}]}", txt("out", text)));
        tui_node_add(MAIN(h), txt("after", "Following message"));
        for (int i = 0; i < 2; i++) tui_node_settle(tui_node_at(MAIN(h), (size_t)i));
        if (!round) start(h, false);
        settle_down(h);
        CHECK_DOC(h);
        EXPECT_JSON(heads(take_ops(h), 2), round < 3 ? "[]" : "[[\"del\",\"main/call\"],[\"add\",\"main/call\"],[\"settle\",\"main/call\"]]");
    }
    /* out of a settled block: described as it is now */
    tui_node_t *leaf = tui_node_at(tui_node_at(MAIN(h), 0), 0);
    move_to(DOCK(h), 0, leaf);
    settle_down(h);
    CHECK_DOC(h);
    set_text(leaf, "b, alive");
    json_free(take_ops(h));
    EXPECT_OPS(h, "[[\"text\",\"dock/out\",\"append\",\", alive\"]]");
    close_h(h);
}

static void test_eviction(void) {
    h_t *h = open_h("eviction", (opt_t){0});
    tui_node_t *old = hearing(h, N("card", "old", NULL, N("button", "copy", "{\"text\":\"Copy\"}")));
    tui_node_add(MAIN(h), old);
    tui_node_add(MAIN(h), txt("last", "Last"));
    tui_node_settle(old);
    start(h, false);
    event(&h->t, "{\"ev\":\"gone\",\"sf\":\"another\",\"ids\":[\"main/old\"]}");
    settle_down(h);
    CHECK(str_eq(id_of(h, old), "main/old"), "another surface's loss is not ours");
    evict(h, "main/old");
    event(&h->t, "{\"ev\":\"action\",\"sf\":\"s:t\",\"id\":\"main/old/copy\",\"act\":\"copy\"}");
    EXPECT_OPS(h, "[]");
    CHECK(!id_of(h, old) && h->heard.n == 0, "forgotten");
    tui_node_insert(MAIN(h), 0, txt("new", "New"));
    settle_down(h);
    CHECK_DOC(h);
    EXPECT_JSON(shape(h, "main"), "[[\"text\",{\"text\":\"New\"}],[\"text\",{\"text\":\"Last\"}]]");
    set_text(tui_node_at(MAIN(h), 2), "Last, longer");
    tui_node_remove(MAIN(h), old);
    settle_down(h);
    CHECK_DOC(h);
    close_h(h);

    /* a transcript cut short enough to fit gets its evicted rows again (omp e0f4e9a8c0) */
    h = open_h("restored rows", (opt_t){0});
    for (int i = 0; i < 3; i++) {
        tui_node_t *row = txt(NULL, i ? "kept" : "gone");
        tui_node_add(MAIN(h), row);
        tui_node_settle(row);
    }
    start(h, false);
    evict(h, "main/0");
    EXPECT_OPS(h, "[]");
    tsp_backend_restore_evicted(h->b);
    h->evicted.n = 0;
    settle_down(h);
    CHECK_DOC(h);
    json_free(take_ops(h));
    /* a move clears the terminal's settle hint: the moved row settles again (omp 9fe9a7eb46) */
    tui_node_t *first = tui_node_ref(tui_node_at(MAIN(h), 0));
    tui_node_insert(MAIN(h), 3, first);
    settle_down(h);
    CHECK_DOC(h);
    json_t *ops = heads(take_ops(h), 1), *last = json_at(ops, json_len(ops) - 1);
    CHECK(json_len(ops) == 2 && str_eq(json_sv(json_at(json_at(ops, 0), 0)), "move") && str_eq(json_sv(json_at(last, 0)), "settle"), "a moved row settles again");
    json_free(ops);
    close_h(h);
}

static void test_hoists(void) {
    h_t *h = open_h("hoisted overlays and focus", (opt_t){0});
    tui_node_t *col = N("col", NULL, NULL, N("editor", NULL, "{\"text\":\"\"}"));
    tui_node_add(MAIN(h), txt(NULL, "transcript"));
    tui_node_add(DOCK(h), col);
    tui_node_add(LAYER(h), N("toast", NULL, "{\"text\":\"saved\"}"));
    start(h, false);
    tui_node_t *field = N("input", NULL, "{\"text\":\"linear\"}"), *sheet = N("overlay", "sheet", "{\"modal\":true}", field);
    tui_node_add(col, sheet);
    tui_surface_focus(h->s, field);
    EXPECT_OPS(h, "[[\"add\",\"dock/0/^sheet\",\"layer\",\"layer/0\",{\"id\":\"dock/0/^sheet\",\"k\":\"overlay\",\"p\":{\"modal\":true},"
                  "\"c\":[{\"id\":\"dock/0/^sheet/0\",\"k\":\"input\",\"p\":{\"text\":\"linear\"}}]}],[\"focus\",\"dock/0/^sheet/0\"]]");
    /* a hoisted overlay is diffed where it is declared */
    set_text(field, "linear!");
    EXPECT_OPS(h, "[[\"text\",\"dock/0/^sheet/0\",\"append\",\"!\"]]");
    /* a wrapper's focus names its first field */
    tui_surface_focus(h->s, sheet);
    EXPECT_OPS(h, "[]");
    tui_node_remove(col, sheet);
    EXPECT_OPS(h, "[[\"focus\",null],[\"del\",\"dock/0/^sheet\"]]");
    /* a picker sized to the screen is its program's content */
    tui_node_add(col, N("picker", "p", "{\"size\":\"screen\"}"));
    settle_down(h);
    CHECK_DOC(h);
    CHECK(doc_node(doc(h), "dock/0/p"), "it stays put");
    /* a block of main that goes takes its overlay with it, settled or not */
    tui_node_t *card = N("card", "c", NULL, N("overlay", "o", NULL, txt(NULL, "x")), txt("t", "y"));
    tui_node_add(MAIN(h), card);
    tui_node_settle(card);
    settle_down(h);
    CHECK_DOC(h);
    set_text(tui_node_at(card, 1), "z");
    settle_down(h);
    CHECK_DOC(h);
    evict(h, "main/c");
    h->no_check = true; /* what it held in layer goes with the next frame */
    settle_down(h);
    h->no_check = false;
    tui_node_remove(MAIN(h), card);
    settle_down(h);
    CHECK_DOC(h);
    close_h(h);
}

static void test_canvas(void) {
    h_t *h = open_h("canvas", (opt_t){.cols = 6});
    canvas_ud_t eq = {0, "="}, fixed = {0, "ab"}, done = {0, "-"};
    tui_node_t *c = canvas(&eq);
    tui_node_add(MAIN(h), c);
    tui_node_add(MAIN(h), canvas(&fixed));
    tui_node_add(MAIN(h), canvas(&done));
    tui_node_settle(tui_node_at(MAIN(h), 2));
    start(h, false);
    EXPECT_JSON(shape(h, "main"), "[[\"rows\",{\"cols\":6,\"lines\":[\"======\"]}],[\"rows\",{\"cols\":6,\"lines\":[\"ab\"]}],"
                                  "[\"rows\",{\"cols\":6,\"lines\":[\"------\"]}]]");
    eq.paints = fixed.paints = done.paints = 0;
    h->no_check = true; /* rows that look the same at the new width, and settled ones, keep the width they were sent with */
    event(&h->t, "{\"ev\":\"resize\",\"cols\":3}");
    EXPECT_OPS(h, "[[\"set\",\"main/0\",{\"cols\":3,\"lines\":[\"===\"]}]]");
    CHECK(eq.paints == 1 && done.paints == 0, "live canvases are painted once, settled ones are left alone");
    tui_node_touch(c);
    EXPECT_OPS(h, "[]");
    eq.row = "#";
    tui_node_touch(c);
    tui_node_touch(tui_node_at(MAIN(h), 2)); /* a program that wants a settled one to follow says so */
    settle_down(h);
    EXPECT_JSON(heads(take_ops(h), 2), "[[\"set\",\"main/0\"],[\"del\",\"main/2\"],[\"add\",\"main/2\"],[\"settle\",\"main/2\"]]");
    /* a canvas that takes over a retired one */
    replace_child(MAIN(h), 0, canvas(&fixed));
    EXPECT_OPS(h, "[[\"set\",\"main/0\",{\"lines\":[\"ab\"]}]]");
    close_h(h);
}

static void test_reveal(void) {
    h_t *h = open_h("reveal and scroll", (opt_t){0});
    tui_node_t *md = N("md", NULL, "{\"text\":\"a\"}"), *log = N("ansi", NULL, "{\"text\":\"log\"}");
    tui_node_set_reveal(md, (tui_reveal_t){TUI_REVEAL_END, 0});
    tui_node_set_reveal(log, (tui_reveal_t){TUI_REVEAL_START, 1});
    tui_node_set_scroll(log, (tui_scroll_req_t){"page-up", 1});
    tui_node_add(MAIN(h), md);
    tui_node_add(MAIN(h), log);
    tsp_backend_start(h->b, false);
    json_t *first = take_ops(h);
    EXPECT_JSON(json_clone(json_at(first, json_len(first) - 1)), "[\"reveal\",\"main/0\",\"end\"]");
    json_free(first);
    tui_node_set_reveal(log, (tui_reveal_t){TUI_REVEAL_START, 2});
    tui_node_set_scroll(log, (tui_scroll_req_t){"page-up", 3});
    EXPECT_OPS(h, "[[\"reveal\",\"main/1\",\"start\"],[\"scroll\",\"main/1\",\"page-up\"],[\"scroll\",\"main/1\",\"page-up\"]]");
    event(&h->t, "{\"ev\":\"features\",\"features\":[\"adopt\"]}");
    settle_down(h);
    tui_node_set_scroll(log, (tui_scroll_req_t){"page-down", 4});
    EXPECT_OPS(h, "[]");
    event(&h->t, "{\"ev\":\"features\",\"features\":[\"scroll\"]}");
    settle_down(h);
    tui_node_set_scroll(log, (tui_scroll_req_t){"page-down", 5});
    EXPECT_OPS(h, "[[\"scroll\",\"main/1\",\"page-down\"]]");
    /* the first request a node gets scrolls; the one it was added with does not */
    tui_node_set_scroll(md, (tui_scroll_req_t){"start", 1});
    EXPECT_OPS(h, "[[\"scroll\",\"main/0\",\"start\"]]");
    /* a rebuilt node reveals or scrolls again only when its request moves (omp f10c68a6bc) */
    int64_t n[] = {0, 1, 1, 2};
    const char *want[] = {"[[\"scroll\",\"main/q\"]]", "[[\"reveal\",\"main/q\"]]", "[]", "[[\"reveal\",\"main/q\"]]"};
    tui_node_add(MAIN(h), N("col", "q", NULL));
    settle_down(h);
    json_free(take_ops(h));
    for (int i = 0; i < 4; i++) {
        tui_node_t *q = N("col", "q", NULL);
        if (n[i]) tui_node_set_reveal(q, (tui_reveal_t){TUI_REVEAL_START, n[i]});
        tui_node_set_scroll(q, (tui_scroll_req_t){"end", 1});
        replace_child(MAIN(h), 2, q);
        settle_down(h);
        CHECK_DOC(h);
        EXPECT_JSON(heads(take_ops(h), 2), want[i]);
    }
    close_h(h);
}

static void test_icons(void) {
#define ACTIVE "\xef\x84\x91" /* U+F111 */
    h_t *h = open_h("icons", (opt_t){0});
    tui_node_t *state = txt("state", ACTIVE " Active");
    tui_node_add(MAIN(h), N("col", "c", NULL,
        N("text", NULL, "{\"spans\":[{\"t\":\"Model \\ue26d opus \\uf00c\",\"s\":\"accent\"},{\"t\":\" done\"}]}"),
        N("item", NULL, "{\"label\":[{\"t\":\"\\uf07b src\",\"s\":\"muted\"}],\"detail\":\"no glyph here\",\"value\":\"\\uf00c\"}"),
        N("kv", NULL, "{\"items\":[{\"k\":\"\\uf017 Time\",\"v\":[{\"t\":\"now\"}]}]}"),
        N("section", NULL, "{\"head\":\"\\uf0e2 Rewind\"}"),
        N("tree", NULL, "{\"nodes\":[{\"id\":\"a\",\"label\":\"x\",\"children\":[{\"id\":\"b\",\"label\":\"\\uf07b b\"}]}]}"), state));
    h->no_check = true;
    start(h, false);
    EXPECT_JSON(shape(h, "main/c"),
        "[[\"text\",{\"spans\":[{\"t\":\"Model\",\"s\":\"accent\"},{\"t\":\"\\ue26d\",\"s\":\"accent icon\"},{\"t\":\"opus\",\"s\":\"accent\"},"
        "{\"t\":\"\\uf00c\",\"s\":\"accent icon\"},{\"t\":\"done\"}]}],"
        "[\"item\",{\"label\":[{\"t\":\"\\uf07b\",\"s\":\"muted icon\"},{\"t\":\"src\",\"s\":\"muted\"}],\"detail\":\"no glyph here\","
        "\"value\":[{\"t\":\"\\uf00c\",\"s\":\"icon\"}]}],"
        "[\"kv\",{\"items\":[{\"k\":[{\"t\":\"\\uf017\",\"s\":\"icon\"},{\"t\":\"Time\"}],\"v\":[{\"t\":\"now\"}]}]}],"
        "[\"section\",{\"head\":[{\"t\":\"\\uf0e2\",\"s\":\"icon\"},{\"t\":\"Rewind\"}]}],"
        "[\"tree\",{\"nodes\":[{\"id\":\"a\",\"label\":\"x\",\"children\":[{\"id\":\"b\",\"label\":[{\"t\":\"\\uf07b\",\"s\":\"icon\"},{\"t\":\"b\"}]}]}]}],"
        "[\"text\",{\"spans\":[{\"t\":\"\\uf111\",\"s\":\"icon\"},{\"t\":\"Active\"}]}]]");
    /* a plain label turns into spans while it holds an icon, and back */
    set_text(state, "Idle");
    settle_down(h);
    EXPECT_JSON(props_of(h, "main/c/state"), "{\"text\":\"Idle\"}");
    set_text(state, ACTIVE " Busy");
    settle_down(h);
    EXPECT_JSON(props_of(h, "main/c/state"), "{\"text\":\"\",\"spans\":[{\"t\":\"\\uf111\",\"s\":\"icon\"},{\"t\":\"Busy\"}]}");
    close_h(h);
}

static void test_references(void) {
    h_t *h = open_h("anchors", (opt_t){0});
    tui_node_t *line = N("row", "line", NULL, N("editor", "input", NULL));
    tui_node_t *pick = N("picker", "popup", "{\"anchor\":{\"caret\":\"line/input\",\"query\":[1,1]}}");
    tui_node_add(DOCK(h), N("col", "left", NULL, N("row", "line", NULL, N("editor", "input", NULL)), pick));
    tui_node_add(DOCK(h), N("col", "right", NULL, line, N("overlay", "popup", "{\"anchor\":{\"caret\":\"line/input\"}}")));
    start(h, false);
    EXPECT_JSON(shape(h, "layer"), "[[\"picker\",{\"anchor\":{\"caret\":\"dock/left/line/input\",\"query\":[1,1]}}],"
                                   "[\"overlay\",{\"anchor\":{\"caret\":\"dock/right/line/input\"}}]]");
    tui_node_set(pick, "anchor", json_parse_str("{\"caret\":\"line/input\",\"query\":[1,3]}"));
    EXPECT_OPS(h, "[[\"set\",\"dock/left/^popup\",{\"anchor\":{\"caret\":\"dock/left/line/input\",\"query\":[1,3]}}]]");
    replace_child(line, 0, N("input", "input", NULL)); /* another field: another id */
    settle_down(h);
    CHECK_DOC(h);
    EXPECT_JSON(props_of(h, "dock/right/^popup"), "{\"anchor\":{\"caret\":\"dock/right/line/input~1\"}}");
    close_h(h);

    h = open_h("an anchor that moves", (opt_t){0});
    tui_node_t *field = N("input", "field", NULL), *idle = N("row", "idle", NULL, field), *active = N("row", "active", NULL);
    tui_node_add(LAYER(h), N("col", NULL, NULL, N("overlay", "popup", "{\"anchor\":{\"node\":\"active/field\",\"side\":\"above\"}}"), idle, active));
    start(h, false);
    EXPECT_JSON(props_of(h, "layer/0/popup"), "{}");
    move_to(active, 0, field);
    settle_down(h);
    CHECK_DOC(h);
    EXPECT_JSON(props_of(h, "layer/0/popup"), "{\"anchor\":{\"node\":\"layer/0/idle/field\",\"side\":\"above\"}}");
    move_to(idle, 0, field);
    settle_down(h);
    EXPECT_JSON(props_of(h, "layer/0/popup"), "{}");
    /* a node in another region, by its number */
    tui_node_t *chip = N("card", "chip", NULL), *preview = N("overlay", "preview", NULL);
    json_t *anchor = json_obj();
    json_set_int(anchor, "node", (int64_t)tui_node_id(chip));
    json_set_str(anchor, "side", "above");
    tui_node_set(preview, "anchor", anchor);
    tui_node_add(LAYER(h), preview);
    settle_down(h);
    EXPECT_JSON(props_of(h, "layer/preview"), "{}");
    tui_node_add(DOCK(h), chip);
    settle_down(h);
    EXPECT_JSON(props_of(h, "layer/preview"), "{\"anchor\":{\"node\":\"dock/chip\",\"side\":\"above\"}}");
    close_h(h);

    h = open_h("child references", (opt_t){0});
    tui_node_t *popup = N("overlay", "popup", "{\"head\":\"Preview\"}", txt("body", "body"));
    tui_node_t *list = N("list", NULL, "{\"selected\":\"b\"}", N("item", "a", NULL), N("item", "b", NULL), N("item", NULL, NULL));
    tui_node_t *section = N("section", NULL, "{\"collapsible\":true}", N("row", "head", NULL), txt("body", "body"));
    tui_node_add(LAYER(h), popup);
    tui_node_add(MAIN(h), list);
    tui_node_add(MAIN(h), section);
    start(h, false);
    EXPECT_JSON(props_of(h, "main/0"), "{\"selected\":\"main/0/b\"}");
    EXPECT_JSON(props_of(h, "main/1"), "{\"collapsible\":true,\"head\":\"main/1/head\"}");
    tui_node_set_str(list, "selected", "2");
    EXPECT_OPS(h, "[[\"set\",\"main/0\",{\"selected\":\"main/0/2\"}]]");
    tui_node_set_str(list, "selected", "gone");
    EXPECT_OPS(h, "[[\"set\",\"main/0\",{\"selected\":null}]]");
    replace_child(section, 0, txt("head", "Thought"));
    settle_down(h);
    CHECK_DOC(h);
    EXPECT_JSON(props_of(h, "main/1"), "{\"collapsible\":true,\"head\":\"main/1/head~1\"}");
    json_free(take_ops(h));
    /* only the children change, not the overlay's props */
    tui_node_t *pen = N("button", "end", "{\"icon\":\"pen\"}");
    tui_node_insert(popup, 0, pen);
    settle_down(h);
    CHECK_DOC(h);
    EXPECT_JSON(props_of(h, "layer/popup"), "{\"head\":\"Preview\",\"end\":\"layer/popup/end\"}");
    tui_node_remove(popup, pen);
    settle_down(h);
    CHECK_DOC(h);
    close_h(h);
}

/* ---------- pacing and transport ---------- */

static void test_credits(void) {
    h_t *h = open_h("credits", (opt_t){.credits = 2, .no_ack = true});
    tui_node_t *md = N("md", NULL, "{\"stream\":true,\"text\":\"\"}");
    tui_node_add(MAIN(h), md);
    start(h, false);
    ack_all(h);
    size_t frames = h->t.frames;
    static const char *const TOKENS[] = {"one", " two", " three", " four"};
    for (int i = 0; i < 4; i++) {
        tui_node_append_text(md, TOKENS[i], strlen(TOKENS[i]));
        settle_down(h);
    }
    CHECK(h->t.frames == frames + 2, "at most two frames wait for an ack");
    json_free(take_ops(h));
    ack_all(h);
    EXPECT_OPS(h, "[[\"text\",\"main/0\",\"append\",\" three four\"]]");
    close_h(h);

    h = open_h("stalled acks", (opt_t){.credits = 1, .no_ack = true});
    tui_node_t *t = txt(NULL, "a");
    tui_node_add(MAIN(h), t);
    start(h, false);
    frames = h->t.frames;
    set_text(t, "ab");
    settle_down(h);
    CHECK(h->wait == 5000, "the wait is until the credits reset: %d", h->wait);
    advance(h, 4999);
    CHECK(h->t.frames == frames && h->wait == 1, "held");
    advance(h, 1);
    CHECK(h->t.frames == frames + 1 && h->wait == -1, "the credits reset");
    CHECK_DOC(h);
    close_h(h);
}

/* a focused self-editing composer under one transcript text, on a terminal granting one credit and acknowledging nothing */
static h_t *stalled(const char *name, tui_node_t **transcript, tui_node_t **field) {
    h_t *h = open_h(name, (opt_t){.credits = 1, .no_ack = true});
    tui_node_add(MAIN(h), *transcript = txt(NULL, ""));
    tui_node_add(DOCK(h), *field = self_editing(NULL));
    start(h, false);
    tui_surface_focus(h->s, *field);
    ack_all(h);
    ack_all(h);
    return h;
}

static void test_echo(void) {
    tui_node_t *t, *field;
    h_t *h = stalled("an echo overdraws", &t, &field);
    set_text(t, "one");
    settle_down(h);
    size_t frames = h->t.frames;
    set_text(t, "one two");
    settle_down(h);
    CHECK(h->t.frames == frames, "the transcript waits");
    press(h, "h");
    CHECK(h->t.frames == frames + 1, "the echo goes at once, and what waited with it");
    CHECK_DOC(h);
    set_text(t, "one two three");
    settle_down(h);
    CHECK(h->t.frames == frames + 1, "a transcript change alone still waits");
    press(h, "i");
    CHECK(h->t.frames == frames + 2, "two frames past the credit");
    press(h, "!");
    CHECK(h->t.frames == frames + 2 && h->wait == 250, "then until the oldest stops counting: %d", h->wait);
    advance(h, 249);
    CHECK(h->t.frames == frames + 2, "249 ms");
    advance(h, 1);
    CHECK(h->t.frames == frames + 3, "250 ms");
    CHECK_DOC(h);
    close_h(h);

    h = stalled("input that changes nothing", &t, &field);
    set_text(t, "one");
    settle_down(h);
    frames = h->t.frames;
    press(h, "\x1b[D");
    event(&h->t, "{\"ev\":\"edit\",\"sf\":\"s:t\",\"id\":\"dock/0\",\"from\":0,\"to\":0,\"text\":\"\",\"cursor\":0,\"len\":0}");
    settle_down(h);
    set_text(t, "one two");
    settle_down(h);
    press(h, "\x1b[D");
    set_text(t, "one two three");
    settle_down(h);
    CHECK(h->t.frames == frames, "no overdraft for the transcript");
    event(&h->t, "{\"ev\":\"edit\",\"sf\":\"s:t\",\"id\":\"dock/0\",\"from\":0,\"to\":0,\"text\":\"h\",\"cursor\":1,\"len\":0}");
    settle_down(h);
    CHECK(h->t.frames == frames + 1, "an edit that changes the field echoes at once");
    CHECK_DOC(h);
    /* a program that describes the change only after the key was handled */
    press(h, "\x1b[D");
    tui_key_t left = {.kind = TUI_KEY_LEFT};
    tsp_backend_key(h->b, &left);
    set_text(field, "moved");
    settle_down(h);
    CHECK(h->t.frames == frames + 2, "what changed by the next flush counts as the echo");
    close_h(h);

    h = stalled("a key during a split", &t, &field);
    frames = h->t.frames;
    char *big = xmalloc(72 * 1024 * 3 + 1);
    for (int i = 0; i < 72 * 1024; i++) memcpy(big + 3 * i, "界", 3);
    big[72 * 1024 * 3] = 0;
    for (int i = 0; i < 3; i++) tui_node_add(MAIN(h), txt(NULL, big));
    settle_down(h);
    CHECK(h->t.frames == frames + 1, "a redraw over the limit goes in two frames, the second after an ack");
    press(h, "h");
    CHECK(h->t.frames == frames + 1, "a key typed meanwhile waits behind it");
    ack_all(h);
    CHECK(h->t.frames == frames + 3, "the rest, then the echo without another ack: %zu", h->t.frames - frames);
    CHECK(h->t.bytes_max <= TSP_MAX_FRAME_BYTES, "%zu bytes", h->t.bytes_max);
    CHECK_DOC(h);
    close_h(h);

    h = open_h("a split and an eviction", (opt_t){.credits = 3, .no_ack = true});
    tui_node_t *removed = txt("removed", "Removed from the new view"), *old = N("card", "old", NULL, txt(NULL, "Old chat"));
    tui_node_add(MAIN(h), removed);
    tui_node_add(MAIN(h), old);
    tui_node_settle(removed);
    tui_node_settle(old);
    start(h, false);
    ack_all(h);
    frames = h->t.frames;
    tui_node_insert(MAIN(h), 0, txt("a", big));
    tui_node_remove(MAIN(h), removed);
    tui_node_add(MAIN(h), txt("b", big));
    tui_node_add(MAIN(h), txt("c", big));
    settle_down(h);
    CHECK(h->t.frames == frames + 1, "one batch at a time");
    /* retention removes both a queued insertion's sibling and a row about to be deleted */
    evict(h, "main/old");
    event(&h->t, "{\"ev\":\"gone\",\"sf\":\"s:t\",\"ids\":[\"main/removed\"]}");
    mnode_t *gone = doc_node(doc(h), "main/removed");
    if (gone) {
        detach(gone);
        unindex(doc(h), gone);
        mnode_free(gone);
    }
    settle_down(h);
    ack_all(h);
    CHECK_DOC(h);
    CHECK(h->t.bytes_max <= TSP_MAX_FRAME_BYTES, "%zu bytes", h->t.bytes_max);
    EXPECT_STR(kid_ids(h, "main"), "main/a main/b main/c");
    free(big);
    close_h(h);
}

static void drop_form(void *ud) { tui_node_clear(ud); }

static bool close_form(tui_node_t *n, const tui_event_t *ev, void *ud) {
    if (ev->type != TUI_EV_ACTION) return false;
    drop_form(ud); /* frees the node the event names */
    return true;
}

static void test_click_echo(void) {
    h_t *h = open_h("the echo of a click", (opt_t){.credits = 1, .no_ack = true});
    tui_node_t *form = N("col", "form", NULL, N("button", "submit", "{\"text\":\"Submit\"}"));
    tui_node_set_handlers(tui_node_at(form, 0), &(tui_handlers_t){.on_event = close_form, .ud = form});
    tui_node_add(MAIN(h), txt(NULL, "streaming"));
    tui_node_add(MAIN(h), form);
    start(h, false);
    CHECK(doc_node(doc(h), "main/form/submit"), "shown");
    event(&h->t, "{\"ev\":\"action\",\"sf\":\"s:t\",\"id\":\"main/form/submit\",\"act\":\"click\"}");
    settle_down(h);
    CHECK(!doc_node(doc(h), "main/form/submit"), "the form leaves without waiting for an ack");
    CHECK_DOC(h);
    close_h(h);
}

static void test_backlog(void) {
    h_t *h = open_h("output backlog", (opt_t){.credits = 1, .no_ack = true});
    tui_node_t *t = txt(NULL, "before");
    tui_node_add(MAIN(h), t);
    start(h, false);
    ack_all(h);
    set_text(t, "unacknowledged");
    settle_down(h);
    size_t frames = h->t.frames;
    set_text(t, "held");
    h->t.backlog = true;
    advance(h, TSP_STALLED_ACK_MS);
    set_text(t, "latest");
    settle_down(h);
    CHECK(h->t.frames == frames && h->wait > 0, "a full queue holds everything back, even past the ack deadline");
    h->t.backlog = false;
    settle_down(h);
    CHECK(h->t.frames == frames + 1, "one frame has it all");
    CHECK_DOC(h);
    close_h(h);

    h = open_h("losses behind a slow queue", (opt_t){.credits = 1});
    tui_node_add(MAIN(h), t = txt(NULL, "before"));
    start(h, false);
    frames = h->t.frames;
    h->t.backlog = true;
    for (int i = 0; i < 2; i++) {
        event(&h->t, "{\"ev\":\"error\",\"msg\":\"chunked f message dropped: timed out\"}");
        settle_down(h);
        set_text(t, i ? "latest" : "during");
        advance(h, 6000);
    }
    CHECK(h->t.frames == frames, "held");
    h->t.backlog = false;
    settle_down(h);
    advance(h, TSP_RESYNC_INTERVAL_MS);
    CHECK(h->t.frames == frames + 1, "one replacement");
    CHECK_DOC(h);
    close_h(h);
}

static void test_recovery(void) {
    h_t *h = open_h("held", (opt_t){0});
    tui_node_t *t = txt(NULL, "welcome");
    tui_node_add(MAIN(h), t);
    start(h, true);
    set_text(t, "resumed transcript");
    settle_down(h);
    CHECK(sent(&h->t, 'o') == 1 && h->t.frames == 0, "open, without a frame");
    tsp_backend_release(h->b);
    settle_down(h);
    CHECK(h->t.frames == 1, "one whole frame");
    CHECK_DOC(h);
    close_h(h);

    h = open_h("a lost frame", (opt_t){0});
    tui_node_add(MAIN(h), t = txt(NULL, "streamed"));
    start(h, false);
    mdoc_t *was = doc(h);
    h->t.lose = 1;
    set_text(t, "streamed, then lost");
    settle_down(h);
    set_text(t, "streamed, then lost, then more");
    settle_down(h);
    CHECK_DOC(h);
    CHECK(doc(h) == was && sent(&h->t, 'o') == 1, "described again in place");
    h->t.lose = 1;
    set_text(t, "again");
    settle_down(h);
    EXPECT_JSON(shape(h, "main"), "[[\"text\",{\"text\":\"streamed, then lost, then more\"}]]");
    CHECK(h->wait == TSP_RESYNC_INTERVAL_MS, "at most once a second: %d", h->wait);
    advance(h, TSP_RESYNC_INTERVAL_MS);
    CHECK_DOC(h);
    close_h(h);

    h = open_h("a lost surface", (opt_t){0});
    tui_node_add(MAIN(h), t = txt(NULL, "before"));
    start(h, false);
    doc_drop(&h->t, "s:t");
    set_text(t, "after");
    settle_down(h);
    long long s = (long long)h->t.last_s;
    event(&h->t, "{\"ev\":\"error\",\"sf\":\"s:t\",\"s\":%lld,\"msg\":\"unknown surface s:t\"}", s);
    settle_down(h);
    CHECK_DOC(h);
    event(&h->t, "{\"ev\":\"error\",\"sf\":\"s:t\",\"s\":%lld,\"msg\":\"unknown surface s:t\"}", s); /* late */
    set_text(t, "later");
    settle_down(h);
    CHECK_DOC(h);
    CHECK(sent(&h->t, 'o') == 2 && h->t.errors.n == 1, "only the frame to the lost surface was refused");
    strvec_free(&h->t.errors);
    close_h(h);

    h = open_h("a rejected reopen", (opt_t){.credits = 1, .no_ack = true});
    tui_node_add(MAIN(h), t = txt(NULL, "before"));
    start(h, false);
    ack_all(h);
    doc_drop(&h->t, "s:t");
    set_text(t, "lost");
    settle_down(h);
    s = (long long)h->t.last_s;
    event(&h->t, "{\"ev\":\"error\",\"sf\":\"s:t\",\"s\":%lld,\"msg\":\"unknown surface s:t\"}", s);
    settle_down(h);
    long long retry = (long long)h->t.last_s;
    CHECK(retry > s, "tried again");
    doc_drop(&h->t, "s:t");
    event(&h->t, "{\"ev\":\"ack\",\"sf\":\"s:t\",\"s\":%lld}", s); /* of the old surface: no sign of life */
    event(&h->t, "{\"ev\":\"error\",\"sf\":\"s:t\",\"s\":%lld,\"msg\":\"unknown surface s:t\"}", retry);
    settle_down(h);
    set_text(t, "while blocked");
    advance(h, 5000);
    set_text(t, "latest");
    advance(h, 5000);
    CHECK(h->t.last_s == retry && h->t.docs.n == 0 && h->wait == -1, "silent until the terminal says it is gone");
    event(&h->t, "{\"ev\":\"gone\",\"ids\":[\"s:t\"]}");
    settle_down(h);
    CHECK_DOC(h);
    strvec_free(&h->t.errors);
    close_h(h);

    h = open_h("adoption", (opt_t){0});
    tui_node_add(MAIN(h), txt(NULL, "kept"));
    tui_node_add(DOCK(h), txt(NULL, "composer"));
    start(h, false);
    tsp_backend_stop(h->b, true);
    CHECK(str_eq(last_sent(&h->t, 'x'), "{\"id\":\"s:t\",\"keep\":true}"), "%s", last_sent(&h->t, 'x'));
    tsp_backend_start(h->b, false);
    settle_down(h);
    CHECK_DOC(h);
    CHECK(str_eq(last_sent(&h->t, 'o'), "{\"id\":\"s:t\",\"mode\":\"inline\",\"adopt\":true}"), "%s", last_sent(&h->t, 'o'));
    EXPECT_JSON(heads(take_ops(h), 3), "[[\"add\",\"dock\",\"s:t\"],[\"add\",\"layer\",\"s:t\"],[\"add\",\"dock/0\",\"dock\"]]");
    tsp_backend_stop(h->b, true);
    doc_drop(&h->t, "s:t");
    tsp_backend_start(h->b, false);
    settle_down(h);
    CHECK_DOC(h);
    CHECK(sent(&h->t, 'o') == 4 && h->t.errors.n == 1, "reopened fresh once the terminal says it lost it");
    strvec_free(&h->t.errors);
    /* discarded: everything is described again */
    tsp_backend_stop(h->b, false);
    CHECK(h->t.docs.n == 0, "gone");
    tsp_backend_start(h->b, false);
    settle_down(h);
    CHECK_DOC(h);
    close_h(h);
}

static void test_blobs_and_sheets(void) {
    char a[65], b[65];
    tsp_blob_register("first", 5, "image/png", a);
    tsp_blob_register("later", 5, "image/png", b);
    h_t *h = open_h("blobs", (opt_t){0});
    tui_node_t *pic = N("image", NULL, NULL);
    tui_node_set_str(pic, "blob", a);
    tui_node_add(MAIN(h), pic);
    start(h, false);
    CHECK(sent(&h->t, 'q') == 1 && sent(&h->t, 'b') == 1 && strvec_contains(&h->t.blobs, a), "asked about, then sent");
    tui_node_t *more = N("md", NULL, "{\"text\":\"x\"}");
    json_t *card = json_parse_str("{\"id\":\"h\",\"k\":\"col\",\"c\":[{\"id\":\"i\",\"k\":\"image\",\"p\":{}}]}");
    json_set_str(json_get(json_at(json_get(card, "c"), 0), "p"), "blob", b);
    tui_node_set(more, "hovercard", card);
    tui_node_add(MAIN(h), more);
    settle_down(h);
    CHECK(sent(&h->t, 'b') == 2 && h->t.log.n >= 2 && h->t.log.v[h->t.log.n - 2][0] == 'b' && vec_last(&h->t.log)[0] == 'f',
          "a later one goes ahead of the frame that names it, in a hovercard too");
    CHECK(sent(&h->t, 'q') == 1, "without asking");
    close_h(h);

    h = open_h("unanswered blob query", (opt_t){0});
    h->t.answer_blobs = false;
    pic = N("image", NULL, NULL);
    tui_node_set_str(pic, "blob", a);
    tui_node_add(MAIN(h), pic);
    start(h, false);
    CHECK(h->t.frames == 1 && sent(&h->t, 'b') == 0, "the frame does not wait");
    advance(h, 3000);
    CHECK(sent(&h->t, 'b') == 1, "sent anyway");
    close_h(h);

    tui_native_stylesheet("test-graph", ".g{color:red}");
    h = open_h("stylesheets", (opt_t){.features = "[\"styles\"]"});
    start(h, false);
    CHECK(str_eq(last_sent(&h->t, 's'), "{\"sf\":\"s:t\",\"name\":\"test-graph\",\"css\":\".g{color:red}\"}"), "%s", last_sent(&h->t, 's'));
    tui_node_add(MAIN(h), N("el", NULL, "{\"tag\":\"div\",\"class\":\"g\"}"));
    settle_down(h);
    CHECK(sent(&h->t, 's') == 1, "once");
    tui_native_stylesheet("test-graph", ".g{color:blue}");
    tui_node_clear(MAIN(h));
    settle_down(h);
    CHECK(sent(&h->t, 's') == 2 && h->t.log.v[h->t.log.n - 2][0] == 's', "again on a change, ahead of the frame");
    event(&h->t, "{\"ev\":\"gone\",\"ids\":[\"s:t\"]}");
    settle_down(h);
    CHECK(sent(&h->t, 's') == 3, "a surface opened again starts without them");
    close_h(h);
    h = open_h("no styles feature", (opt_t){0});
    start(h, false);
    CHECK(sent(&h->t, 's') == 0, "none");
    close_h(h);
}

/* ---------- events ---------- */

static bool toggle_only(tui_node_t *n, const tui_event_t *ev, void *ud) { return ev->type == TUI_EV_TOGGLE && hear(n, ev, ud); }

static bool ctrl_s(tui_node_t *n, const tui_key_t *k, void *ud) {
    if (!tui_key_matches(k, "ctrl+s")) return false;
    strvec_push(&((h_t *)ud)->heard, "col:ctrl+s");
    return true;
}

static void test_events(void) {
    h_t *h = open_h("events", (opt_t){0});
    tui_node_t *tool = hearing(h, N("card", "tool", NULL, N("list", "body", NULL, N("item", "a", NULL), N("item", "b", NULL), N("item", NULL, NULL))));
    tui_node_set_handlers(tui_node_at(tool, 0), &(tui_handlers_t){.on_event = toggle_only, .ud = h});
    tui_node_add(MAIN(h), txt(NULL, "other"));
    tui_node_add(MAIN(h), tool);
    tui_node_add(MAIN(h), hearing(h, N("md", "reply", "{\"text\":\"x\"}")));
    tui_node_add(DOCK(h), hearing(h, N("doc", "plan", "{\"text\":\"Alpha line\"}")));
    tui_node_add(DOCK(h), hearing(h, N("editor", "ed", "{\"text\":\"ab\"}")));
    start(h, false);
    static const char *const EVENTS[][2] = {
        {"\"ev\":\"toggle\",\"id\":\"main/tool\",\"collapsed\":true", "toggle key=tool on"},
        {"\"ev\":\"toggle\",\"id\":\"main/tool\",\"open\":true,\"item\":\"m\"", "toggle key=tool item=m off"},
        {"\"ev\":\"toggle\",\"id\":\"main/tool\",\"key\":\"src\",\"collapsed\":true", "toggle key=tool item=src on"},
        {"\"ev\":\"select\",\"id\":\"main/tool/body\",\"item\":\"main/tool/body/a\"", "select key=tool/body item=a"},
        {"\"ev\":\"select\",\"id\":\"main/tool/body\",\"item\":\"main/tool/body/2\"", "select key=tool/body item=2"},
        {"\"ev\":\"activate\",\"id\":\"main/tool/body\",\"item\":\"other\"", "activate key=tool/body item=other"},
        {"\"ev\":\"range\",\"id\":\"main/tool/body\",\"from\":3,\"to\":9", "range key=tool/body from=3 to=9"},
        {"\"ev\":\"action\",\"id\":\"main/tool/body/b\",\"act\":\"copy\",\"mods\":[\"shift\"]", "action key=tool/body/b act=copy mods=shift"},
        {"\"ev\":\"action\",\"id\":\"main/tool\",\"act\":\"stamps\",\"value\":\"v\",\"checked\":false", "action key=tool act=stamps value=v off"},
        {"\"ev\":\"action\",\"id\":\"main/tool\",\"act\":\"link\",\"value\":\"x\"", "action key=tool act=link value=x"},
        {"\"ev\":\"action\",\"id\":\"main/reply\",\"act\":\"link\",\"value\":\"cc:open/1\"", "select key=reply item=cc:open/1"},
        {"\"ev\":\"change\",\"id\":\"main/tool\",\"item\":\"row\",\"value\":null", "change key=tool item=row json=null"},
        {"\"ev\":\"comment\",\"id\":\"dock/plan\",\"quote\":\"Alpha\",\"at\":2,\"note\":\"clarify\"", "comment key=plan value=clarify text=Alpha from=2"},
        {"\"ev\":\"editing\",\"id\":\"dock/plan\",\"on\":true", "editing key=plan on"},
        {"\"ev\":\"comment\",\"id\":\"dock/plan\",\"comment\":\"c1\",\"note\":\"name it\"", "commentNote key=plan item=c1 value=name it"},
        {"\"ev\":\"change\",\"id\":\"dock/plan\",\"text\":\"# Plan\\n\"", "doc key=plan text=# Plan\n"},
        {"\"ev\":\"uncomment\",\"id\":\"dock/plan\",\"comment\":\"c1\"", "uncomment key=plan item=c1"},
        {"\"ev\":\"edit\",\"id\":\"dock/ed\",\"from\":2,\"to\":2,\"text\":\"c€\",\"cursor\":4,\"len\":2",
         "edit key=ed text=c€ from=2 to=2 cursor=4 len=2"},
        {"\"ev\":\"undo\",\"id\":\"dock/ed\"", "undo key=ed"},
        {"\"ev\":\"hold\",\"id\":\"dock/ed\",\"key\":\"ctrl+space\",\"on\":true", "hold key=ed item=ctrl+space on"},
        {"\"ev\":\"action\",\"id\":\"main/none\",\"act\":\"copy\"", ""},
    };
    for (size_t i = 0; i < ARRAY_LEN(EVENTS); i++) {
        event(&h->t, "{\"sf\":\"s:t\",%s}", EVENTS[i][0]);
        event(&h->t, "{\"sf\":\"other\",%s}", EVENTS[i][0]);
        settle_down(h);
        EXPECT_STR(heard(h), EVENTS[i][1]);
    }
    /* a row rebuilt by something else before its click arrives in the same read */
    replace_child(MAIN(h), 1, hearing(h, N("card", "tool", NULL, N("button", "body", NULL))));
    event(&h->t, "{\"ev\":\"action\",\"sf\":\"s:t\",\"id\":\"main/tool\",\"act\":\"late\"}");
    strvec_t in = h->t.inbox;
    h->t.inbox = (strvec_t){0};
    tsp_conn_feed(h->t.conn, in.v[0], strlen(in.v[0]));
    strvec_free(&in);
    EXPECT_STR(heard(h), "action key=tool act=late");
    settle_down(h);
    CHECK_DOC(h);
    close_h(h);

    h = open_h("sends", (opt_t){0});
    tui_node_t *composer = N("input", "composer", "{\"sendable\":true}");
    tui_node_add(DOCK(h), hearing(h, N("col", NULL, NULL, composer, N("input", "filter", NULL),
                                       N("input", "locked", "{\"sendable\":true,\"readonly\":true}"), txt("hint", "Type a prompt"))));
    start(h, false);
    static const char *const SENDS[][2] = {{"composer", "first"}, {"filter", "wrong"}, {"locked", "readonly"}, {"composer", "  \\n"},
                                           {"hint", "no field"},  {"composer/stale", "unknown"}};
    for (size_t i = 0; i < ARRAY_LEN(SENDS); i++)
        event(&h->t, "{\"ev\":\"send\",\"sf\":\"s:t\",\"id\":\"dock/0/%s\",\"text\":\"%s\"}", SENDS[i][0], SENDS[i][1]);
    settle_down(h);
    EXPECT_STR(heard(h), "send key=0/composer text=first");
    tui_node_set_bool(composer, "sendable", false);
    event(&h->t, "{\"ev\":\"send\",\"sf\":\"s:t\",\"id\":\"dock/0/composer\",\"text\":\"late\"}");
    settle_down(h);
    CHECK(h->heard.n == 0, "no longer sendable");
    close_h(h);
}

static void test_focus(void) {
    h_t *h = open_h("focus and keys", (opt_t){0});
    tui_node_t *field = N("input", NULL, "{\"text\":\"\"}"), *col = N("col", NULL, NULL, field);
    tui_node_set_handlers(col, &(tui_handlers_t){.on_key = ctrl_s, .ud = h});
    tui_node_add(DOCK(h), col);
    start(h, false);
    event(&h->t, "{\"ev\":\"focus\",\"sf\":\"s:t\",\"id\":\"dock/0/0\"}");
    settle_down(h);
    CHECK(tui_surface_focused(h->s) == field && str_eq(doc(h)->focus, "dock/0/0"), "a click moves the focus");
    press(h, "\x13"); /* ctrl+s */
    press(h, "\x11"); /* ctrl+q */
    EXPECT_STR(heard(h), "col:ctrl+s\nglobal:ctrl+q");
    tui_node_remove(DOCK(h), col);
    settle_down(h);
    CHECK_DOC(h);
    CHECK(!doc(h)->focus, "nothing has the keys");
    press(h, "x");
    EXPECT_STR(heard(h), "global:x");
    close_h(h);

    h = open_h("focus and modals", (opt_t){0});
    tui_node_t *inside = N("input", NULL, NULL), *dialog = N("overlay", "dialog", "{\"modal\":true}", inside);
    tui_node_t *composer = N("editor", NULL, NULL);
    tui_node_add(DOCK(h), composer);
    tui_node_add(LAYER(h), dialog);
    start(h, false);
    tui_surface_focus(h->s, inside);
    settle_down(h);
    event(&h->t, "{\"ev\":\"focus\",\"sf\":\"s:t\",\"id\":\"dock/0\"}");
    settle_down(h);
    CHECK(tui_surface_focused(h->s) == inside && str_eq(doc(h)->focus, "layer/dialog/0"), "a modal keeps the keys");
    tui_node_set_bool(dialog, "modal", false);
    event(&h->t, "{\"ev\":\"focus\",\"sf\":\"s:t\",\"id\":\"dock/0\"}");
    settle_down(h);
    CHECK(tui_surface_focused(h->s) == composer && str_eq(doc(h)->focus, "dock/0"), "a plain sheet yields them");
    close_h(h);
}

static int g_widget_rows;

static bool widget_key(tui_node_t *n, const tui_key_t *k, tui_surface_t *s, int page_rows) {
    g_widget_rows = page_rows;
    return type_self(n, k, NULL);
}

static bool widget_paste(tui_node_t *n, const char *text, size_t len, tui_surface_t *s) {
    tui_node_append_text(n, text, len);
    return true;
}

/* the terminal forwards keys raw: the focused node's widget edits */
static void test_widgets(void) {
    tui_widget_define("editor", &(tui_widget_t){.key = widget_key, .paste = widget_paste});
    h_t *h = open_h("widgets", (opt_t){0});
    tui_node_t *n = N("editor", NULL, "{\"text\":\"\"}");
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = edit_self});
    tui_node_add(DOCK(h), n);
    start(h, false);
    tui_surface_focus(h->s, n);
    press(h, "hi");
    CHECK(tsp_backend_paste(h->b, " there", 6), "pasted");
    settle_down(h);
    CHECK_DOC(h);
    EXPECT_JSON(props_of(h, "dock/0"), "{\"text\":\"hi there\"}");
    CHECK(g_widget_rows == 28, "a page is the pane less two rows");
    close_h(h);
}

/* a selection made with raw keys (the built-in widget) goes out as `anchor`, until the terminal edits or undoes */
static void test_field_selection(void) {
    h_t *h = open_h("field selection", (opt_t){0});
    tui_node_t *n = N("editor", NULL, "{\"text\":\"h\u00e9llo\",\"cursor\":5}");
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = edit_self});
    tui_node_add(DOCK(h), n);
    start(h, false);
    tui_surface_focus(h->s, n);
    static const char *const ENDS[] = {"\"ev\":\"edit\",\"from\":3,\"to\":3,\"text\":\"\",\"cursor\":3,\"len\":5", "\"ev\":\"undo\""};
    for (size_t i = 0; i < ARRAY_LEN(ENDS); i++) {
        tui_key_t left = {.kind = TUI_KEY_LEFT, .mods = TUI_MOD_SHIFT};
        CHECK(tsp_backend_key(h->b, &left), "taken");
        settle_down(h);
        const json_t *anchor = json_get(doc_node(h->t.docs.v[0], "dock/0")->p, "anchor");
        CHECK(json_is_num(anchor) && json_d2i(anchor->u.num.d) == 5, "the other end is sent");
        event(&h->t, "{\"sf\":\"%s\",\"id\":\"dock/0\",%s}", h->t.docs.v[0]->id, ENDS[i]);
        settle_down(h);
        CHECK(!json_get(doc_node(h->t.docs.v[0], "dock/0")->p, "anchor"), "the terminal ended it");
    }
    close_h(h);
}

/* ---------- pages ---------- */

/* the open surface of a mode, NULL without one */
static mdoc_t *surface_of_mode(h_t *h, const char *mode) {
    mdoc_t *found = NULL;
    for (size_t i = 0; i < h->t.docs.n; i++)
        if (str_eq(json_get_str(h->t.docs.v[i]->open, "mode"), mode)) {
            CHECK(!found, "one %s surface", mode);
            found = h->t.docs.v[i];
        }
    return found;
}
#define EXPECT_SHAPE(d, id, want) EXPECT_JSON((d) ? shape_of(doc_node(d, id)) : json_null(), want)

static bool page_key(tui_node_t *n, const tui_key_t *k, void *ud) {
    char id[64];
    tui_key_id(k, id, sizeof id);
    strvec_push_own(&((h_t *)ud)->heard, xasprintf("page:%s", id));
    return str_eq(id, "q") || str_eq(id, "down");
}

static bool close_page(tui_node_t *n, const tui_event_t *ev, void *ud) {
    h_t *h = ud;
    if (ev->type != TUI_EV_ACTION) return false;
    tui_node_clear(LAYER(h));
    tui_native_flush(h->n); /* a handler that draws at once: the page's surface goes while it is being called */
    return true;
}

static void test_screens(void) {
    h_t *h = open_h("a covered transcript", (opt_t){.native = true, .features = "[\"settle\",\"inline\"]"});
    tui_node_t *main_card = hearing(h, N("card", "main-card", "{\"head\":\"Main history\"}"));
    tui_node_add(MAIN(h), tui_node_ref(main_card));
    tui_node_add(DOCK(h), N("editor", "input", NULL));
    start(h, false);
    CHECK(tui_native_rendering() && tui_native_supports("card") && !tui_native_supports("chart") && tui_native_feature("inline"),
          "what components ask");
    mdoc_t *in = surface_of_mode(h, "inline");
    EXPECT_JSON(json_clone(in->open), "{\"id\":\"s:1\",\"mode\":\"inline\",\"title\":\"app\",\"role\":\"app.session\"}");
    tui_surface_set_cover_inline(h->s, true);
    tui_node_remove(MAIN(h), main_card);
    tui_node_add(MAIN(h), txt("worker", "Worker history"));
    settle_down(h);
    mdoc_t *screen = surface_of_mode(h, "screen");
    CHECK(screen && json_get_bool(screen->open, "inline", false) && str_eq(json_get_str(screen->open, "role"), "app.session"), "in place");
    EXPECT_SHAPE(screen, "main", "[[\"text\",{\"text\":\"Worker history\"}]]");
    EXPECT_SHAPE(screen, "dock", "[[\"editor\",{}]]");
    EXPECT_SHAPE(in, "main", "[[\"card\",{\"head\":\"Main history\"}]]");
    json_free(take_ops(h));
    event(&h->t, "{\"ev\":\"action\",\"sf\":\"%s\",\"id\":\"main/main-card\",\"act\":\"open\"}", in->id);
    settle_down(h);
    CHECK(h->heard.n == 0, "no clicks into what is covered");
    size_t frames = h->t.frames;
    tui_node_clear(MAIN(h));
    tui_node_add(MAIN(h), main_card);
    tui_surface_set_cover_inline(h->s, false);
    settle_down(h);
    CHECK(!surface_of_mode(h, "screen") && h->t.frames == frames, "back without a frame");
    EXPECT_SHAPE(in, "main", "[[\"card\",{\"head\":\"Main history\"}]]");
    /* what is evicted while it is covered made room for the cover: it is described anew once it shows (omp 6127d22f19) */
    tui_node_settle(main_card);
    settle_down(h);
    tui_surface_set_cover_inline(h->s, true);
    tui_node_ref(main_card);
    tui_node_remove(MAIN(h), main_card);
    tui_node_add(MAIN(h), txt("worker", "Worker history"));
    settle_down(h);
    mnode_t *gone = doc_node(in, "main/main-card");
    CHECK(gone && gone->settled, "a settled card");
    evict_node(h, in, gone);
    settle_down(h);
    tui_node_clear(MAIN(h));
    tui_node_add(MAIN(h), main_card);
    tui_surface_set_cover_inline(h->s, false);
    settle_down(h);
    EXPECT_SHAPE(in, "main", "[[\"card\",{\"head\":\"Main history\"}]]");
    close_h(h);

    h = open_h("a terminal that cannot cover in place", (opt_t){.native = true});
    tui_node_add(MAIN(h), txt(NULL, "Main history"));
    start(h, false);
    tui_surface_set_cover_inline(h->s, true);
    set_text(tui_node_at(MAIN(h), 0), "Worker history");
    settle_down(h);
    CHECK(!surface_of_mode(h, "screen"), "no screen");
    EXPECT_SHAPE(surface_of_mode(h, "inline"), "main", "[[\"text\",{\"text\":\"Worker history\"}]]");
    close_h(h);

    h = open_h("a page", (opt_t){.native = true});
    tui_node_t *note = txt("note", "before");
    tui_node_add(MAIN(h), note);
    tui_node_add(DOCK(h), N("editor", "field", "{\"text\":\"\"}"));
    start(h, false);
    in = surface_of_mode(h, "inline");
    tui_node_t *page = N("overlay", "page", "{\"size\":\"full\",\"role\":\"app.screen\",\"page\":{\"role\":\"app.rewind\",\"dock\":1}}",
                         txt("replica", "replica"), N("row", "bar", "{\"role\":\"app.rewind.bar\"}"));
    tui_node_add(LAYER(h), page);
    set_text(note, "changed under the page");
    settle_down(h);
    screen = surface_of_mode(h, "screen");
    CHECK(screen && str_eq(json_get_str(screen->open, "role"), "app.rewind") && !json_get(screen->open, "inline"), "a surface of its own");
    EXPECT_SHAPE(screen, "main", "[[\"text\",{\"text\":\"replica\"}]]");
    EXPECT_SHAPE(screen, "dock", "[[\"row\",{\"role\":\"app.rewind.bar\"}]]");
    EXPECT_SHAPE(in, "layer", "[]");
    EXPECT_SHAPE(in, "main", "[[\"text\",{\"text\":\"before\"}]]");
    /* what opens above it is its sheet, what it gains its content */
    tui_node_add(LAYER(h), N("toast", "t", "{\"text\":\"hi\"}"));
    tui_node_insert(page, 1, txt("more", "more"));
    settle_down(h);
    EXPECT_SHAPE(screen, "main", "[[\"text\",{\"text\":\"replica\"}],[\"text\",{\"text\":\"more\"}]]");
    EXPECT_SHAPE(screen, "dock", "[[\"row\",{\"role\":\"app.rewind.bar\"}]]");
    EXPECT_SHAPE(screen, "layer", "[[\"toast\",{\"text\":\"hi\"}]]");
    /* the next page shares the surface when its role is the same, and gets its own when it is not */
    char *id = xstrdup(screen->id);
    replace_child(LAYER(h), 0, N("overlay", "page2", "{\"page\":{\"role\":\"app.rewind\"}}", txt("two", "two")));
    settle_down(h);
    screen = surface_of_mode(h, "screen");
    CHECK(screen && str_eq(screen->id, id), "shared");
    EXPECT_SHAPE(screen, "main", "[[\"text\",{\"text\":\"two\"}]]");
    EXPECT_SHAPE(screen, "dock", "[]");
    replace_child(LAYER(h), 0, N("overlay", "page3", "{\"page\":{\"role\":\"app.setup\"}}", txt("three", "three")));
    settle_down(h);
    screen = surface_of_mode(h, "screen");
    CHECK(screen && !str_eq(screen->id, id) && str_eq(json_get_str(screen->open, "role"), "app.setup"), "another");
    free(id);
    tui_node_clear(LAYER(h));
    settle_down(h);
    CHECK(!surface_of_mode(h, "screen"), "closed");
    EXPECT_SHAPE(in, "main", "[[\"text\",{\"text\":\"changed under the page\"}]]");
    close_h(h);

    h = open_h("a page's keys", (opt_t){.native = true});
    tui_node_add(DOCK(h), N("editor", "composer", "{\"text\":\"\"}"));
    page = N("overlay", "page", "{\"size\":\"full\",\"page\":{}}", txt("close", "Close"));
    tui_node_set_handlers(page, &(tui_handlers_t){.on_event = close_page, .on_key = page_key, .ud = h});
    tui_node_add(LAYER(h), page);
    start(h, false);
    tui_surface_focus(h->s, tui_node_at(page, 0));
    press(h, "q");
    press(h, "x");
    tui_surface_focus(h->s, NULL); /* nothing focused: the page has them */
    press(h, "q");
    EXPECT_STR(heard(h), "page:q\npage:x\nglobal:x\npage:q");
    screen = surface_of_mode(h, "screen");
    CHECK(screen && str_eq(json_get_str(screen->open, "role"), "app.session"), "styled as the session it belongs to");
    if (screen) event(&h->t, "{\"ev\":\"action\",\"sf\":\"%s\",\"id\":\"main/close\",\"act\":\"close\"}", screen->id);
    settle_down(h);
    CHECK(!surface_of_mode(h, "screen"), "closed by its own button");
    close_h(h);

    h = open_h("a bare sheet", (opt_t){.native = true});
    tui_node_t *menu = N("overlay", "menu", "{\"size\":\"full\",\"page\":{}}", N("picker", "models", "{\"title\":\"Models\",\"items\":[]}"));
    tui_node_set_handlers(menu, &(tui_handlers_t){.on_key = page_key, .ud = h});
    tui_node_add(LAYER(h), menu);
    start(h, false);
    tui_surface_focus(h->s, menu);
    CHECK(!surface_of_mode(h, "screen"), "no page");
    EXPECT_SHAPE(surface_of_mode(h, "inline"), "layer", "[[\"picker\",{\"title\":\"Models\",\"items\":[]}]]");
    press(h, "\x1b[B");
    EXPECT_STR(heard(h), "page:down");
    /* sized to the screen it is the page's content */
    tui_node_set_str(tui_node_at(menu, 0), "size", "screen");
    settle_down(h);
    EXPECT_SHAPE(surface_of_mode(h, "inline"), "layer", "[[\"picker\",{\"title\":\"Models\",\"items\":[]}]]");
    EXPECT_SHAPE(surface_of_mode(h, "screen"), "main", "[[\"picker\",{\"title\":\"Models\",\"items\":[],\"size\":\"screen\"}]]");
    /* an external editor: everything closed, then described again */
    tui_native_stop(h->n);
    CHECK(h->t.docs.n == 0 && !tui_native_rendering(), "stopped");
    tui_native_start(h->n, true);
    settle_down(h);
    CHECK(h->t.docs.n == 2 && !surface_of_mode(h, "screen")->root->c.n, "held");
    tui_native_release(h->n);
    settle_down(h);
    EXPECT_SHAPE(surface_of_mode(h, "screen"), "main", "[[\"picker\",{\"title\":\"Models\",\"items\":[],\"size\":\"screen\"}]]");
    close_h(h);
}

static json_t *sheet_size(int cols, int rows, h_t **keep) {
    h_t *h = open_h("narrow panes", (opt_t){.cols = cols});
    tui_node_t *sheet = N("overlay", "sheet", "{\"anchor\":\"center\",\"size\":\"lg\",\"modal\":true}");
    for (int i = 0; i < rows; i++) tui_node_add(sheet, txt(NULL, "row"));
    tui_node_add(LAYER(h), sheet);
    h->no_check = true;
    start(h, false);
    json_t *size = json_clone(json_get(doc_node(doc(h), "layer/sheet")->p, "size"));
    if (keep) *keep = h;
    else close_h(h);
    return size;
}

static void test_narrow(void) {
    h_t *h;
    EXPECT_JSON(sheet_size(80, 20, &h), "\"full\"");
    tui_node_t *sheet = tui_node_at(LAYER(h), 0);
    while (tui_node_count(sheet) > 2) tui_node_remove(sheet, tui_node_at(sheet, 2));
    settle_down(h);
    EXPECT_JSON(json_clone(json_get(doc_node(doc(h), "layer/sheet")->p, "size")), "\"full\"");
    close_h(h);
    EXPECT_JSON(sheet_size(80, 2, NULL), "\"lg\"");
    EXPECT_JSON(sheet_size(120, 20, NULL), "\"lg\"");
}

/* ---------- helpers on their own ---------- */

static const char *est_kind(const void *n) { return json_get_str(n, "k"); }
static const json_t *est_prop(const void *n, const char *name) { return json_get(json_get(n, "p"), name); }
static size_t est_count(const void *n) { return json_len(json_get(n, "c")); }
static const void *est_at(const void *n, size_t i) { return json_at(json_get(n, "c"), i); }

static void test_measure(void) {
    g_test = "measure";
    static const struct {
        int rows;
        const char *node;
    } CASES[] = {
        {3, "{\"k\":\"col\",\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"a\\nb\"}},{\"k\":\"badge\"}]}"},
        {2, "{\"k\":\"row\",\"c\":[{\"k\":\"text\",\"p\":{\"text\":\"a\\nb\"}},{\"k\":\"badge\"}]}"},
        {3, "{\"k\":\"text\",\"p\":{\"text\":\"aaaaaaaaaaaaaaaaaaaaaaaaa\"}}"},
        {1, "{\"k\":\"text\",\"p\":{\"text\":\"aaaaaaaaaaaaaaaaaaaaaaaaa\",\"wrap\":\"none\"}}"},
        {2, "{\"k\":\"text\",\"p\":{\"spans\":[{\"t\":\"aaaaaaaa\"},{\"t\":\"aaaaaaaa\"}]}}"},
        {20, "{\"k\":\"picker\"}"},
        {8, "{\"k\":\"image\"}"},
        {0, "{\"k\":\"card\",\"p\":{\"hidden\":true}}"},
        {1, "{\"k\":\"card\",\"p\":{\"head\":\"x\",\"collapsed\":true},\"c\":[{\"k\":\"image\"}]}"},
        {3, "{\"k\":\"card\",\"p\":{\"head\":\"x\",\"collapsed\":true,\"preview\":{\"lines\":2}},\"c\":[{\"k\":\"image\"}]}"},
        {5, "{\"k\":\"col\",\"p\":{\"max\":{\"h\":\"5lines\"}},\"c\":[{\"k\":\"image\"}]}"},
        {4, "{\"k\":\"col\",\"p\":{\"min\":{\"h\":\"4lines\"}},\"c\":[{\"k\":\"badge\"}]}"},
        {2, "{\"k\":\"json\",\"p\":{\"value\":{\"a\":1,\"b\":[1,2]}}}"},
        {3, "{\"k\":\"json\",\"p\":{\"value\":[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21]}}"},
        {4, "{\"k\":\"checklist\",\"p\":{\"phases\":[{\"items\":[1,2]},{\"collapsed\":true,\"items\":[1]}]}}"},
        {3, "{\"k\":\"tree\",\"p\":{\"nodes\":[{\"open\":true,\"children\":[{},{\"children\":[{}]}]}]}}"},
    };
    static const tsp_measured_t EST = {est_kind, est_prop, est_count, est_at};
    for (size_t i = 0; i < ARRAY_LEN(CASES); i++) {
        json_t *n = json_parse_str(CASES[i].node);
        int rows = tsp_estimate_rows(&EST, n, 10, 20);
        CHECK(rows == CASES[i].rows, "%d rows, want %d: %s", rows, CASES[i].rows, CASES[i].node);
        json_free(n);
    }
}

static void test_mdstream(void) {
    g_test = "mdstream";
    static const char *const CASES[][2] = {
        {"plain", NULL},
        {"see [docs](https://ex", "see [docs](https://ex)"},
        {"see [docs](https://ex(a", "see [docs](https://ex(a))"},
        {"see ![pic](https://ex", NULL},
        {"see [docs] and", NULL},
        {"a $x^", "a $x$"},
        {"a $\\frac{a", "a $\\frac{a}$"},
        {"a $\\frac{a}{b}\\al", "a $\\frac{a}{b}$"},
        {"a $\\frac{a}{b} + \\al", NULL},
        {"costs $5", NULL},
        {"$$x + y", "$$x + y$$"},
        {"$$x + y$", "$$x + y$$"},
        {"$$ so on and on", NULL},
        {"\\(x", "\\(x\\)"},
        {"`$x", NULL},
        {"```\n[docs](https://ex", NULL},
        {"```\ncode\n```\n[docs](https://ex", "```\ncode\n```\n[docs](https://ex)"},
        {"$a\n\nnext", NULL},
        {"\\$x", NULL},
    };
    for (size_t i = 0; i < ARRAY_LEN(CASES); i++) {
        size_t n = 0;
        char *got = tui_md_speculative(CASES[i][0], strlen(CASES[i][0]), &n);
        CHECK(str_eq(got, CASES[i][1]) && (!got || n == strlen(got)), "`%s` closes as `%s`", CASES[i][0], got ? got : "(nothing)");
        free(got);
    }
    static const struct {
        const char *text;
        size_t kept;
    } HELD[] = {
        {"| a |\n|---|\n| 1 |\n| 2", 18}, {"| a |\n|---|\n| 1 |\n", 18},          {"| a |\n| 2", 9},
        {"```\n| a |\n|---|\n| 1 |\n| 2", 25}, {"a|b\n-|-\n1|2\n> ", 12}, {"| a |\n|---|\n| 1 |\ntext", 22},
    };
    for (size_t i = 0; i < ARRAY_LEN(HELD); i++) {
        size_t kept = tui_md_hold_table_row(HELD[i].text, strlen(HELD[i].text));
        CHECK(kept == HELD[i].kept, "`%s` keeps %zu, want %zu", HELD[i].text, kept, HELD[i].kept);
    }
    CHECK(tui_md_in_open_fence("- a\n\n  ```c\n  x", 15) && !tui_md_in_open_fence("    ```\nx", 9) && tui_md_in_open_fence("> ~~~\n> a", 9),
          "fences in items, quotes and indented code");
}

/* ---------- random edits ---------- */

static uint32_t g_seed;
static uint32_t rnd(uint32_t n) {
    g_seed = g_seed * 1103515245u + 12345u;
    return (g_seed >> 8) % n;
}
#define PICK(...) ((const char *const[]){__VA_ARGS__}[rnd((uint32_t)ARRAY_LEN(((const char *const[]){__VA_ARGS__})))])

static canvas_ud_t g_canvases[] = {{0, "="}, {0, "fixed"}, {0, "-"}};

static tui_node_t *random_node(int depth) {
    uint32_t roll = rnd(100);
    tui_node_t *n;
    if (roll < 10) n = canvas(&g_canvases[rnd(3)]);
    else if (roll < 45 || depth > 3) {
        n = tui_node_new(PICK("text", "md", "editor", "input", "code"));
        set_text(n, PICK("x", "xy", "héllo", "a😀b", "[l](u", "$x", ""));
    } else {
        n = tui_node_new(roll < 55 && depth ? "overlay" : PICK("col", "card", "section", "list"));
        for (uint32_t i = rnd(4); i > 0; i--) tui_node_add(n, random_node(depth + 1));
    }
    if (rnd(2)) tui_node_set_key(n, PICK("a", "b", "c", "d", "head", "end", "x/y"));
    if (rnd(3) == 0) tui_node_set_str(n, "tone", PICK("info", "error"));
    if (rnd(8) == 0) tui_node_set_reveal(n, (tui_reveal_t){TUI_REVEAL_NEAREST, rnd(3)});
    return n;
}

static void collect(tui_node_t *n, nodes_t *out) {
    for (size_t i = 0; i < tui_node_count(n); i++) {
        vec_push(out, tui_node_at(n, i));
        collect(tui_node_at(n, i), out);
    }
}

static bool holds(const tui_node_t *n) {
    const char *k = tui_node_kind(n);
    return !textual(k) && !tui_node_canvas_of(n);
}

static bool below(const tui_node_t *n, const tui_node_t *top) {
    for (; n; n = tui_node_parent(n))
        if (n == top) return true;
    return false;
}

static int depth_in_tree(const tui_node_t *n) {
    int d = 0;
    for (; n; n = tui_node_parent(n)) d++;
    return d;
}

static tui_node_t *random_node_of(h_t *h, nodes_t *all) {
    all->n = 0;
    for (int r = 0; r < TUI_REGIONS; r++) collect(region(h, r), all);
    return all->n ? all->v[rnd((uint32_t)all->n)] : NULL;
}

/* somewhere a node can go */
static tui_node_t *random_parent(h_t *h, nodes_t *all) {
    tui_node_t *n = rnd(3) ? random_node_of(h, all) : NULL;
    return n && holds(n) && depth_in_tree(n) < 12 ? n : region(h, rnd(5) == 0 ? TUI_REGION_LAYER : rnd(3) ? TUI_REGION_MAIN : TUI_REGION_DOCK);
}

/* the same node described anew: some props, texts and children differ */
static tui_node_t *redescribed(const tui_node_t *n) {
    const tui_canvas_t *c = tui_node_canvas_of(n);
    tui_node_t *out = c ? tui_node_canvas(c) : tui_node_new(tui_node_kind(n));
    tui_node_set_key(out, tui_node_key(n));
    tui_node_set_props(out, json_clone(tui_node_props(n)));
    tui_node_set_reveal(out, tui_node_reveal(n));
    if (rnd(4) == 0) tui_node_set_str(out, "tone", PICK("success", "warning"));
    for (size_t i = 0; i < tui_node_count(n); i++)
        if (rnd(8)) tui_node_add(out, redescribed(tui_node_at(n, i)));
    if (holds(n) && rnd(8) == 0) tui_node_add(out, random_node(3));
    return out;
}

static void random_edit(h_t *h, nodes_t *all) {
    tui_node_t *n = random_node_of(h, all), *p;
    switch (rnd(12)) {
    case 0:
    case 1:
        p = random_parent(h, all);
        tui_node_insert(p, rnd((uint32_t)tui_node_count(p) + 1), random_node(1));
        break;
    case 2:
        if (n) tui_node_remove(tui_node_parent(n), n);
        break;
    case 3: /* move anywhere */
    case 4:
        p = random_parent(h, all);
        if (n && !below(p, n)) move_to(p, rnd((uint32_t)tui_node_count(p) + 1), n);
        break;
    case 5:
        if (n) tui_node_set_key(n, rnd(3) ? PICK("a", "b", "c", "k1", "head", "end") : NULL);
        break;
    case 6:
        if (n && rnd(2)) tui_node_set_str(n, "tone", PICK("info", "error", "success"));
        else if (n) tui_node_set(n, "tone", NULL);
        break;
    case 7: /* a text grows, is edited or rewritten */
    case 8:
        if (!n || !textual(tui_node_kind(n))) break;
        if (rnd(2)) {
            const char *more = PICK("!", "é", "😀", " | a |\n", "](v)");
            tui_node_append_text(n, more, strlen(more));
        } else {
            set_text(n, PICK("héllo wörld", "a😁b", "new", "x", ""));
        }
        if (rnd(4) == 0) tui_node_set_bool(n, "stream", rnd(2));
        break;
    case 9:
        if (n) tui_node_patch(n, redescribed(n));
        break;
    case 10: /* a block rebuilt in place, its old node gone */
        if (!n) break;
        p = redescribed(n);
        if (tui_node_settled(n)) tui_node_settle(p);
        for (size_t i = 0; i < tui_node_count(tui_node_parent(n)); i++)
            if (tui_node_at(tui_node_parent(n), i) == n) {
                replace_child(tui_node_parent(n), i, p);
                break;
            }
        break;
    case 11:
        if (n && rnd(2)) tui_surface_focus(h->s, n);
        else if (n && tui_node_canvas_of(n)) tui_node_touch(n);
        else if (n) tui_node_set_scroll(n, (tui_scroll_req_t){"line-up", (int64_t)rnd(5)});
        break;
    }
}

static void test_random(int seeds, int steps) {
    char name[64];
    size_t frames = 0, evictions = 0, losses = 0;
    for (int seed = 1; seed <= seeds && failures < 10; seed++) {
        snprintf(name, sizeof name, "random seed %d", seed);
        g_seed = (uint32_t)seed * 2654435761u;
        bool slow = seed % 3 == 0; /* the terminal acknowledges when it likes */
        h_t *h = open_h(name, (opt_t){.cols = 120, .credits = 1 + seed % 3, .no_ack = slow});
        for (uint32_t i = rnd(5); i > 0; i--) tui_node_add(MAIN(h), random_node(0));
        for (uint32_t i = rnd(3); i > 0; i--) tui_node_add(DOCK(h), random_node(0));
        nodes_t all = {0};
        start(h, false);
        for (int step = 0; step < steps && failures < 10; step++) {
            for (uint32_t i = 1 + rnd(4); i > 0; i--) random_edit(h, &all);
            size_t count = tui_node_count(MAIN(h));
            if (count && rnd(3) == 0) tui_node_settle(tui_node_at(MAIN(h), rnd((uint32_t)count)));
            if (rnd(40) == 0) tsp_backend_renew(h->b);
            if (count && rnd(20) == 0) tsp_backend_redescribe(h->b, tui_node_at(MAIN(h), rnd((uint32_t)count)));
            if (rnd(25) == 0) {
                h->t.lose = 1;
                losses++;
            }
            settle_down(h);
            /* what waits (a lost frame's replacement, an ack) comes */
            if (slow && rnd(2)) continue;
            while (h->wait >= 0 || h->t.lose) {
                h->t.lose = 0;
                if (slow) ack_all(h);
                if (h->wait >= 0) advance(h, h->wait);
            }
            CHECK_DOC(h);
            const mnode_t *main = doc_node(doc(h), "main");
            if (rnd(4) == 0 && main->c.n && main->c.v[0]->settled) {
                char *id = xstrdup(main->c.v[0]->id);
                evict(h, id);
                free(id);
                settle_down(h);
                if (slow) ack_all(h);
                CHECK_DOC(h);
                evictions++;
            }
        }
        while (h->wait >= 0 || h->t.lose) {
            h->t.lose = 0;
            if (slow) ack_all(h);
            if (h->wait >= 0) advance(h, h->wait);
        }
        CHECK_DOC(h);
        const tui_node_t *focused = tui_surface_focused(h->s);
        const char *want = focused && !holds(focused) && (str_eq(tui_node_kind(focused), "editor") || str_eq(tui_node_kind(focused), "input"))
                               ? id_of(h, focused) : doc(h)->focus;
        CHECK(str_eq(doc(h)->focus, want), "focus %s, want %s", doc(h)->focus ? doc(h)->focus : "none", want ? want : "none");
        frames += h->t.frames;
        vec_free(&all);
        close_h(h);
    }
    printf("random: %d seeds, %zu frames, %zu evictions, %zu losses\n", seeds, frames, evictions, losses);
}

/* one changed block of a long transcript */
static void test_long_transcript(void) {
    enum { BLOCKS = 5000, FRAMES = 200 };
    h_t *h = open_h("a long transcript", (opt_t){0});
    canvas_ud_t row = {0, "row"};
    for (int i = 0; i < BLOCKS; i++) {
        tui_node_t *block = N("col", NULL, NULL, canvas(&row), txt(NULL, "x"));
        tui_node_add(MAIN(h), block);
        if (i < BLOCKS / 2) tui_node_settle(block);
    }
    int64_t t0 = mono_ms();
    start(h, false);
    int64_t t1 = mono_ms();
    h->no_check = true;
    CHECK(row.paints == BLOCKS, "each block is painted once: %d", row.paints);
    row.paints = 0;
    static const int AT[] = {BLOCKS - 1, 0, BLOCKS / 2};
    struct timespec a, b;
    double us = 0;
    size_t bytes = 0;
    for (int i = 0; i < FRAMES; i++) {
        tui_node_t *block = tui_node_at(MAIN(h), (size_t)AT[i % 3]);
        char s[32];
        snprintf(s, sizeof s, "x%d", i);
        set_text(tui_node_at(block, 1), s);
        tui_node_touch(tui_node_at(block, 0));
        clock_gettime(CLOCK_MONOTONIC, &a);
        tsp_backend_flush(h->b);
        clock_gettime(CLOCK_MONOTONIC, &b);
        us += (double)(b.tv_sec - a.tv_sec) * 1e6 + (double)(b.tv_nsec - a.tv_nsec) / 1e3;
        settle_down(h);
        json_t *ops = take_ops(h), *op;
        json_arr_foreach(ops, k, op) bytes += json_len(op);
        CHECK(json_len(ops) <= 3, "only the block that changed: %zu ops", json_len(ops));
        json_free(ops);
    }
    CHECK(row.paints == FRAMES, "only the block that changed is painted: %d", row.paints);
    printf("%d blocks: first frame %lld ms, a frame for one changed block %.1f us\n", BLOCKS, (long long)(t1 - t0), us / FRAMES);
    h->no_check = false;
    CHECK_DOC(h);
    close_h(h);
}

int main(int argc, char **argv) {
    test_props_and_order();
    test_identity();
    test_text();
    test_settle();
    test_eviction();
    test_hoists();
    test_canvas();
    test_reveal();
    test_icons();
    test_references();
    test_credits();
    test_echo();
    test_click_echo();
    test_backlog();
    test_recovery();
    test_blobs_and_sheets();
    test_events();
    test_focus();
    test_field_selection();
    test_widgets();
    test_screens();
    test_narrow();
    test_measure();
    test_mdstream();
    test_random(argc > 1 ? atoi(argv[1]) : 400, 60);
    test_long_transcript();
    if (failures) fprintf(stderr, "%d failures\n", failures);
    else printf("test_native: ok\n");
    return failures != 0;
}
