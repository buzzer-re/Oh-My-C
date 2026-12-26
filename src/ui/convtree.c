/* convtree.c - a conversation's branches as a tree and a commit-style lane graph (see convtree.h). */
#include "ui/convtree.h"
#include "ui/ui.h"

#include <ctype.h>

#define NONE ((size_t)-1)
/* CONVERSATION_EXCERPT_CHARS: enough of a prompt or reply to tell sibling branches apart */
#define EXCERPT_CHARS 240

/* ---------- steps ---------- */

static bool is_user_initiator(const json_t *m) {
    const char *ct = json_get_str(m, "customType");
    return (str_eq(ct, "skill-prompt") || str_eq(ct, "collab-prompt")) && str_eq(json_get_str(m, "attribution"), "user");
}

bool ct_is_user_request(const json_t *e) {
    const char *t = json_get_str(e, "type");
    if (str_eq(t, "message")) {
        const json_t *m = json_get(e, "message");
        const char *role = json_get_str(m, "role");
        if (str_eq(role, "user")) return true;
        return str_eq(role, "custom") && is_user_initiator(m);
    }
    if (str_eq(t, "custom_message")) return is_user_initiator(e);
    return false;
}

/* recordText: a string, or the text blocks joined by a space; a malformed record yields what text it has */
char *ct_text(const json_t *content) {
    if (json_is_str(content)) return xstrdup(json_sv(content));
    sb_t b = SB_INIT;
    bool any = false;
    const json_t *blk;
    json_arr_foreach(json_is_arr(content) ? content : NULL, i, blk) {
        const char *t = str_eq(json_get_str(blk, "type"), "text") ? json_get_str(blk, "text") : NULL;
        if (!t) continue;
        if (any) sb_putc(&b, ' ');
        sb_append(&b, t);
        any = true;
    }
    return sb_detach(&b);
}

/* excerpt: one line (escapes and controls dropped, line breaks a space), trimmed, at most EXCERPT_CHARS characters;
 * NULL when nothing is left */
static char *excerpt(const char *text) {
    char *plain = tui_strip_ansi(text ? text : "");
    sb_t b = SB_INIT;
    for (const char *p = plain; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\r' || c == '\n') {
            while (p[1] == '\r' || p[1] == '\n') p++;
            sb_putc(&b, ' ');
        } else if (c == '\t') sb_append(&b, "   ");
        else if (c >= 0x20 && c != 0x7f) sb_putc(&b, (char)c);
    }
    free(plain);
    char *t = str_trim(sb_cstr(&b));
    sb_free(&b);
    size_t i = 0, chars = 0;
    while (t[i] && chars < EXCERPT_CHARS) {
        i++;
        while (((unsigned char)t[i] & 0xC0) == 0x80) i++;
        chars++;
    }
    t[i] = 0;
    if (!*t) {
        free(t);
        return NULL;
    }
    return t;
}

char *ct_excerpt(const json_t *content) {
    char *t = ct_text(content), *x = excerpt(t);
    free(t);
    return x;
}

ct_step_t *ct_step_new(const json_t *e) {
    ct_step_t *s = xcalloc(1, sizeof *s);
    s->id = xstrdup(json_get_str(e, "id") ? json_get_str(e, "id") : "");
    s->parent = json_get_str(e, "parentId") ? xstrdup(json_get_str(e, "parentId")) : NULL;
    const json_t *m = str_eq(json_get_str(e, "type"), "message") ? json_get(e, "message") : NULL;
    const char *role = json_get_str(m, "role");
    if (ct_is_user_request(e)) {
        char *t = ct_text(json_get(m ? m : e, "content"));
        s->prompt = excerpt(t);
        free(t);
    }
    if (str_eq(role, "assistant")) {
        char *t = ct_text(json_get(m, "content"));
        s->reply = excerpt(t);
        free(t);
    }
    s->mid = str_eq(role, "toolResult") || (str_eq(role, "assistant") && str_eq(json_get_str(m, "stopReason"), "toolUse"));
    return s;
}

void ct_step_free(ct_step_t *s) {
    if (!s) return;
    free(s->id), free(s->parent), free(s->prompt), free(s->reply), free(s);
}

void ct_paths_free(ct_paths_t *p) {
    for (size_t i = 0; i < p->pool.n; i++) ct_step_free(p->pool.v[i]);
    vec_free(&p->pool);
    for (size_t i = 0; i < p->v.n; i++) {
        free(p->v.v[i].key);
        vec_free(&p->v.v[i].steps);
    }
    vec_free(&p->v);
}

typedef VEC(size_t) idxv_t;
/* ---------- a session's entry tree (walkEntryTree) ---------- */

typedef struct {
    VEC(const json_t *) e;
    VEC(size_t) parent;
    VEC(idxv_t) kids;
    VEC(size_t) order; /* pre-order, each root's in turn */
    VEC(size_t) leaves;
    hmap_t idx; /* id -> index + 1 */
} walk_t;

static size_t walk_index(const walk_t *w, const char *id) {
    void *v = id ? hmap_get(&w->idx, id) : NULL;
    return v ? (size_t)(uintptr_t)v - 1 : NONE;
}

static void walk_free(walk_t *w) {
    vec_free(&w->e);
    vec_free(&w->parent);
    for (size_t i = 0; i < w->kids.n; i++) vec_free(&w->kids.v[i]);
    vec_free(&w->kids);
    vec_free(&w->order);
    vec_free(&w->leaves);
    hmap_free(&w->idx, NULL);
}

/* bookkeeping journaled beside the conversation, never part of it: a subtree of only these is no branch */
static bool bookkeeping(const json_t *e) {
    const char *t = json_get_str(e, "type");
    return str_eq(t, "model_usage") || str_eq(t, "custom") || str_eq(t, "sampling_change");
}

static void walk_tree(const json_t *entries, const char *leaf_id, walk_t *w) {
    memset(w, 0, sizeof *w);
    hmap_init(&w->idx);
    const json_t *e;
    json_arr_foreach(entries, i, e) {
        const char *id = json_get_str(e, "id");
        if (!id || str_eq(json_get_str(e, "type"), "session") || hmap_has(&w->idx, id)) continue;
        vec_push(&w->e, e);
        hmap_put(&w->idx, id, (void *)(uintptr_t)w->e.n);
    }
    size_t n = w->e.n;
    VEC(size_t) roots = {0};
    for (size_t i = 0; i < n; i++) {
        vec_push(&w->parent, NONE);
        idxv_t k = {0};
        vec_push(&w->kids, k);
    }
    for (size_t i = 0; i < n; i++) {
        size_t p = walk_index(w, json_get_str(w->e.v[i], "parentId"));
        if (p != NONE && p != i) {
            w->parent.v[i] = p;
            vec_push(&w->kids.v[p], i);
        } else vec_push(&roots, i);
    }
    /* iterative pre-order: a long linear session nests thousands of entries deep */
    VEC(size_t) stack = {0};
    bool *seen = xcalloc(n ? n : 1, sizeof *seen);
    for (size_t r = roots.n; r-- > 0;) vec_push(&stack, roots.v[r]);
    while (stack.n) {
        size_t at = stack.v[--stack.n];
        if (seen[at]) continue;
        seen[at] = true;
        vec_push(&w->order, at);
        for (size_t k = w->kids.v[at].n; k-- > 0;) vec_push(&stack, w->kids.v[at].v[k]);
    }
    vec_free(&stack);
    vec_free(&roots);
    free(seen);
    size_t leaf = walk_index(w, leaf_id);
    /* children before parents: an entry carries the conversation on when it is no bookkeeping, is the current leaf,
     * or has such an entry under it */
    bool *live = xcalloc(n ? n : 1, sizeof *live);
    for (size_t o = w->order.n; o-- > 0;) {
        size_t at = w->order.v[o];
        bool l = !bookkeeping(w->e.v[at]) || at == leaf;
        for (size_t k = 0; k < w->kids.v[at].n && !l; k++) l = live[w->kids.v[at].v[k]];
        live[at] = l;
    }
    for (size_t o = 0; o < w->order.n; o++) {
        size_t at = w->order.v[o];
        if (!live[at]) continue;
        bool live_kid = false;
        for (size_t k = 0; k < w->kids.v[at].n && !live_kid; k++) live_kid = live[w->kids.v[at].v[k]];
        if (live_kid) continue;
        /* down the bookkeeping the branch left on itself (newest first), so switching back restores it; entries
         * journaled off the branch record the leaf they left in place (activeLeafId); the current leaf stays put */
        size_t end = at;
        if (at != leaf)
            for (;;) {
                size_t tail = NONE;
                for (size_t k = w->kids.v[end].n; k-- > 0 && tail == NONE;)
                    if (!json_get(w->e.v[w->kids.v[end].v[k]], "activeLeafId")) tail = w->kids.v[end].v[k];
                if (tail == NONE) break;
                end = tail;
            }
        vec_push(&w->leaves, end);
    }
    free(live);
    if (leaf != NONE) { /* the session moved back onto an entry with descendants: an end of its own */
        bool has = false;
        for (size_t i = 0; i < w->leaves.n && !has; i++) has = w->leaves.v[i] == leaf;
        if (!has) vec_push(&w->leaves, leaf);
    }
}

void ct_session_paths(const json_t *entries, const char *leaf_id, ct_paths_t *out) {
    walk_t w;
    walk_tree(entries, leaf_id, &w);
    size_t n = w.e.n, leaf = walk_index(&w, leaf_id);
    bool *current = xcalloc(n ? n : 1, sizeof *current);
    for (size_t at = leaf, guard = 0; at != NONE && guard <= n; at = w.parent.v[at], guard++) current[at] = true;
    /* the current branch first, the rest in order */
    VEC(size_t) leaves = {0};
    for (int pass = 0; pass < 2; pass++)
        for (size_t i = 0; i < w.leaves.n; i++)
            if (current[w.leaves.v[i]] == (pass == 0)) vec_push(&leaves, w.leaves.v[i]);
    ct_step_t **steps = xcalloc(n ? n : 1, sizeof *steps);
    for (size_t i = 0; i < leaves.n; i++) {
        ct_path_t p = {0};
        p.key = xstrdup(json_get_str(w.e.v[leaves.v[i]], "id"));
        for (size_t at = leaves.v[i], guard = 0; at != NONE && guard <= n; at = w.parent.v[at], guard++) {
            if (!steps[at]) {
                steps[at] = ct_step_new(w.e.v[at]);
                vec_push(&out->pool, steps[at]);
            }
            vec_push(&p.steps, steps[at]);
        }
        for (size_t a = 0, b = p.steps.n ? p.steps.n - 1 : 0; a < b; a++, b--) { /* root first */
            ct_step_t *x = p.steps.v[a];
            p.steps.v[a] = p.steps.v[b];
            p.steps.v[b] = x;
        }
        vec_push(&out->v, p);
    }
    free(steps);
    free(current);
    vec_free(&leaves);
    walk_free(&w);
}

void ct_path_push(ct_paths_t *out, const char *key, const json_t *path) {
    ct_path_t p = {0};
    p.key = xstrdup(key);
    const json_t *e;
    json_arr_foreach(path, i, e) {
        if (str_eq(json_get_str(e, "type"), "session") || !json_get_str(e, "id")) continue;
        ct_step_t *s = ct_step_new(e);
        vec_push(&out->pool, s);
        vec_push(&p.steps, s);
    }
    vec_push(&out->v, p);
}

void ct_leaf_counts(const json_t *entries, const char *leaf_id, hmap_t *out) {
    walk_t w;
    walk_tree(entries, leaf_id, &w);
    for (size_t i = 0; i < w.leaves.n; i++)
        for (size_t at = w.leaves.v[i], guard = 0; at != NONE && guard <= w.e.n; at = w.parent.v[at], guard++) {
            const char *id = json_get_str(w.e.v[at], "id");
            hmap_put(out, id, (void *)((uintptr_t)hmap_get(out, id) + 1));
        }
    walk_free(&w);
}

/* ---------- the tree (buildConversationTree) ---------- */

typedef struct {
    const ct_step_t *s;
    VEC(size_t) kids;
    strvec_t ends; /* keys of the paths ending here */
} tn_t;

typedef struct {
    VEC(tn_t) v;
    hmap_t idx;
    hmap_t first; /* the step ids of the first path */
} tree_t;

static size_t tn_index(const tree_t *t, const char *id) {
    void *v = id ? hmap_get(&t->idx, id) : NULL;
    return v ? (size_t)(uintptr_t)v - 1 : NONE;
}

static char *dup0(const char *s) { return s ? xstrdup(s) : NULL; }

/* the last exchange at `id`: the closest prompt at or above it, and the reply to it if one came yet */
static void exchange_at(const tree_t *t, size_t id, const char **prompt, const char **reply) {
    *prompt = *reply = NULL;
    for (size_t at = id, guard = 0; at != NONE && guard <= t->v.n; guard++) {
        const ct_step_t *s = t->v.v[at].s;
        if (s->prompt) {
            *prompt = s->prompt;
            return;
        }
        if (!*reply) *reply = s->reply;
        at = tn_index(t, s->parent);
    }
}

typedef struct {
    size_t end;
    const char *first, *own_reply;
} follow_t;

/* a branch walked down from `start` to where it ends or parts: its first prompt and newest reply on the way */
static follow_t follow(const tree_t *t, size_t start) {
    follow_t f = {start, NULL, NULL};
    for (size_t id = start;;) {
        const tn_t *nd = &t->v.v[id];
        if (!f.first) f.first = nd->s->prompt;
        if (nd->s->reply) f.own_reply = nd->s->reply;
        if (nd->kids.n != 1 || nd->ends.n > 0) {
            f.end = id;
            return f;
        }
        id = nd->kids.v[0];
    }
}

static ct_node_t *leaf_at(const tree_t *t, size_t id, const char *first, const char *own_reply, bool mid) {
    ct_node_t *n = xcalloc(1, sizeof *n);
    n->at = xstrdup(t->v.v[id].s->id);
    for (size_t i = 0; i < t->v.v[id].ends.n; i++) strvec_push(&n->keys, t->v.v[id].ends.v[i]);
    n->first = dup0(first);
    n->own_reply = dup0(own_reply);
    /* a leaf ending on a pending prompt has no reply yet: never the turn's before it */
    const char *p, *r;
    exchange_at(t, id, &p, &r);
    n->last_prompt = dup0(p);
    n->reply = dup0(r);
    n->mid = mid;
    return n;
}

/* rows under and at `n`: its splits and leaves */
static size_t node_size(const ct_node_t *n) {
    if (!n->split) return 1;
    size_t s = 1;
    for (size_t i = 0; i < n->kids.n; i++) s += node_size(n->kids.v[i]);
    return s;
}

static void parting(const tree_t *t, size_t id, ct_node_t *into);

/* The branches leaving `id`, splits later in the same turn folded in, and a leaf for paths ending at it. The first
 * path's branch stays first where it passes; elsewhere the largest branch (the newest of equals) goes first, so the
 * line that went on, not an abandoned stub beside it, is the one a lane layout continues (omp 8cca4056af). */
static void branches(const tree_t *t, size_t id, ct_node_t *into) {
    ct_node_t tmp = {0};
    parting(t, id, &tmp);
    const tn_t *nd = &t->v.v[id];
    size_t n = tmp.kids.n, main = 0;
    if (n >= 2 && !(nd->kids.n && hmap_has(&t->first, t->v.v[nd->kids.v[0]].s->id))) {
        size_t best = node_size(tmp.kids.v[0]);
        for (size_t at = 1; at < n; at++) {
            size_t s = node_size(tmp.kids.v[at]);
            if (s >= best) main = at, best = s;
        }
    }
    if (main) vec_push(&into->kids, tmp.kids.v[main]);
    for (size_t i = 0; i < n; i++)
        if (!main || i != main) vec_push(&into->kids, tmp.kids.v[i]);
    vec_free(&tmp.kids);
}

static void parting(const tree_t *t, size_t id, ct_node_t *into) {
    const tn_t *nd = &t->v.v[id];
    for (size_t i = 0; i < nd->kids.n; i++) {
        follow_t b = follow(t, nd->kids.v[i]);
        const tn_t *end = &t->v.v[b.end];
        if (!end->kids.n) {
            ct_node_t *l = leaf_at(t, b.end, b.first, b.own_reply, nd->s->mid);
            vec_push(&into->kids, l);
        } else if (!b.first) branches(t, b.end, into);
        else {
            const char *p, *r;
            exchange_at(t, b.end, &p, &r);
            ct_node_t *s = xcalloc(1, sizeof *s);
            s->split = true;
            s->at = xstrdup(end->s->id);
            s->prompt = dup0(p);
            if (!str_eq(b.first, p)) s->from = xstrdup(b.first);
            branches(t, b.end, s);
            vec_push(&into->kids, s);
        }
    }
    if (nd->ends.n) vec_push(&into->kids, leaf_at(t, id, NULL, NULL, nd->s->mid));
}

static ct_node_t *top(const tree_t *t, size_t root) {
    follow_t b = follow(t, root);
    if (!t->v.v[b.end].kids.n) return leaf_at(t, b.end, b.first, b.own_reply, false);
    const char *p, *r;
    exchange_at(t, b.end, &p, &r);
    ct_node_t *s = xcalloc(1, sizeof *s);
    s->split = true;
    s->at = xstrdup(t->v.v[b.end].s->id);
    s->prompt = dup0(p);
    branches(t, b.end, s);
    return s;
}

ct_node_t *ct_build(const ct_paths_t *paths) {
    tree_t t = {0};
    hmap_init(&t.idx);
    hmap_init(&t.first);
    if (paths->v.n)
        for (size_t si = 0; si < paths->v.v[0].steps.n; si++) hmap_put(&t.first, paths->v.v[0].steps.v[si]->id, (void *)1);
    VEC(size_t) roots = {0};
    strvec_t empty = {0};
    for (size_t pi = 0; pi < paths->v.n; pi++) {
        const ct_path_t *path = &paths->v.v[pi];
        if (!path->steps.n) {
            strvec_push(&empty, path->key);
            continue;
        }
        size_t parent = NONE;
        for (size_t si = 0; si < path->steps.n; si++) {
            const ct_step_t *s = path->steps.v[si];
            size_t at = tn_index(&t, s->id);
            if (at == NONE) {
                tn_t nd = {s, {0}, {0}};
                vec_push(&t.v, nd);
                at = t.v.n - 1;
                hmap_put(&t.idx, s->id, (void *)(uintptr_t)t.v.n);
                if (parent == NONE) vec_push(&roots, at);
            }
            if (parent != NONE) {
                bool has = false;
                for (size_t k = 0; k < t.v.v[parent].kids.n && !has; k++) has = t.v.v[parent].kids.v[k] == at;
                if (!has) vec_push(&t.v.v[parent].kids, at);
            }
            parent = at;
        }
        strvec_push(&t.v.v[parent].ends, path->key);
    }
    VEC(ct_node_t *) tops = {0};
    for (size_t i = 0; i < roots.n; i++) vec_push(&tops, top(&t, roots.v[i]));
    if (empty.n) {
        ct_node_t *l = xcalloc(1, sizeof *l);
        l->keys = empty;
        memset(&empty, 0, sizeof empty);
        vec_push(&tops, l);
    }
    strvec_free(&empty);
    ct_node_t *r = NULL;
    if (tops.n == 1) r = tops.v[0];
    else if (tops.n > 1) {
        r = xcalloc(1, sizeof *r);
        r->split = true;
        for (size_t i = 0; i < tops.n; i++) vec_push(&r->kids, tops.v[i]);
    }
    vec_free(&tops);
    vec_free(&roots);
    for (size_t i = 0; i < t.v.n; i++) {
        vec_free(&t.v.v[i].kids);
        strvec_free(&t.v.v[i].ends);
    }
    vec_free(&t.v);
    hmap_free(&t.idx, NULL);
    hmap_free(&t.first, NULL);
    return r;
}

void ct_node_free(ct_node_t *n) {
    if (!n) return;
    for (size_t i = 0; i < n->kids.n; i++) ct_node_free(n->kids.v[i]);
    vec_free(&n->kids);
    strvec_free(&n->keys);
    free(n->at), free(n->prompt), free(n->from), free(n->first), free(n->own_reply), free(n->last_prompt), free(n->reply);
    free(n);
}

/* ---------- layout (layoutForkTree) ---------- */

void ct_shape_free(ct_shape_t *s) {
    free(s->cells);
    free(s->below);
    memset(s, 0, sizeof *s);
}

void ct_shape_copy(ct_shape_t *dst, const ct_shape_t *src) {
    *dst = *src;
    dst->cells = xmalloc((size_t)(src->ncells ? src->ncells : 1) * sizeof *dst->cells);
    if (src->ncells) memcpy(dst->cells, src->cells, (size_t)src->ncells * sizeof *dst->cells);
    dst->below = xmalloc((size_t)(src->nbelow ? src->nbelow : 1) * sizeof *dst->below);
    if (src->nbelow) memcpy(dst->below, src->below, (size_t)src->nbelow * sizeof *dst->below);
}

typedef struct {
    ct_kids_fn kids;
    void *ud;
    bool *seen;
    ct_order_t *order;
    ct_shape_t *shapes;
    VEC(size_t) lanes; /* the node each lane runs down to, NONE when idle */
} lay_t;

static size_t lane_of(const lay_t *l, size_t node, size_t from) {
    for (size_t i = from; i < l->lanes.n; i++)
        if (l->lanes.v[i] == node) return i;
    return NONE;
}

static void lay_walk(lay_t *l, size_t node, int depth, bool top) {
    if (l->seen[node]) return;
    l->seen[node] = true;
    vec_push(l->order, node);
    const size_t *all = NULL;
    size_t nall = l->kids(l->ud, node, &all);
    VEC(size_t) forks = {0};
    for (size_t i = 0; i < nall; i++)
        if (!l->seen[all[i]] && all[i] != node) vec_push(&forks, all[i]);
    size_t column = lane_of(l, node, 0);
    if (column == NONE) {
        column = lane_of(l, NONE, 0);
        if (column == NONE) {
            vec_push(&l->lanes, NONE);
            column = l->lanes.n - 1;
        }
    }
    VEC(size_t) opened = {0};
    l->lanes.v[column] = forks.n ? forks.v[0] : NONE;
    for (size_t i = 1; i < forks.n; i++) {
        size_t lane = lane_of(l, NONE, column + 1);
        if (lane == NONE) {
            vec_push(&l->lanes, NONE);
            lane = l->lanes.n - 1;
        }
        l->lanes.v[lane] = forks.v[i];
        vec_push(&opened, lane);
    }
    size_t reach = opened.n ? opened.v[opened.n - 1] : column;
    size_t width = MAX(l->lanes.n, reach + 1);
    ct_shape_t *s = &l->shapes[node];
    s->cells = xmalloc(width * sizeof *s->cells);
    s->ncells = 0;
    for (size_t lane = 0; lane < width; lane++) {
        bool running = lane < l->lanes.n && l->lanes.v[lane] != NONE;
        bool is_open = false;
        for (size_t k = 0; k < opened.n && !is_open; k++) is_open = opened.v[k] == lane;
        ct_cell_t c;
        if (lane == column) c = CT_NODE;
        else if (is_open) c = lane == reach ? CT_CORNER : CT_TEE;
        else if (lane > column && lane < reach) c = running ? CT_CROSS : CT_ACROSS;
        else c = running ? CT_RAIL : CT_BLANK;
        s->cells[s->ncells++] = c;
    }
    while (l->lanes.n && l->lanes.v[l->lanes.n - 1] == NONE) l->lanes.n--;
    while (s->ncells && s->cells[s->ncells - 1] == CT_BLANK) s->ncells--;
    s->depth = depth;
    s->top = top;
    s->parent = forks.n > 0;
    s->nbelow = (int)l->lanes.n;
    s->below = xmalloc((l->lanes.n ? l->lanes.n : 1) * sizeof *s->below);
    for (size_t i = 0; i < l->lanes.n; i++) s->below[i] = l->lanes.v[i] != NONE;
    vec_free(&opened);
    /* the later forks' subtrees come before the first's, as `git log --graph` draws them: a side branch closes its
     * lane before the line it left goes on at its depth (omp 8cca4056af) */
    for (size_t i = 1; i < forks.n; i++) lay_walk(l, forks.v[i], depth + 1, true);
    if (forks.n) lay_walk(l, forks.v[0], depth, true);
    vec_free(&forks);
}

void ct_layout(size_t n, size_t root, ct_kids_fn kids, void *ud, ct_order_t *order, ct_shape_t *shapes) {
    lay_t l = {kids, ud, xcalloc(n ? n : 1, sizeof(bool)), order, shapes, {0}};
    memset(shapes, 0, n * sizeof *shapes);
    if (root < n) lay_walk(&l, root, 0, false);
    free(l.seen);
    vec_free(&l.lanes);
}

/* ---------- rows (conversationRows) ---------- */

/* one line of transcript text: whitespace runs collapsed, trimmed, controls dropped */
static char *line(const char *s) {
    sb_t b = SB_INIT;
    bool sp = false;
    for (const char *p = s ? s : ""; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (isspace(c)) sp = b.len > 0;
        else if (c >= 0x20 && c != 0x7f) {
            if (sp) sb_putc(&b, ' ');
            sp = false;
            sb_putc(&b, (char)c);
        }
    }
    return sb_detach(&b);
}

/* leafOwnName: its first prompt, else its own reply, else nothing new */
static char *own_name(const ct_node_t *l) {
    if (l->first) return xstrdup(l->first);
    if (l->own_reply) return xasprintf("\xe2\x86\x92 %s", l->own_reply);
    return xstrdup("nothing new yet");
}

void ct_leaf_text(const ct_node_t *leaf, const ct_node_t *const *siblings, size_t nsib, size_t copies, char **name,
                  char **detail) {
    char *own = own_name(leaf);
    bool clash = false;
    for (size_t i = 0; i < nsib && !clash; i++) {
        const ct_node_t *o = siblings[i];
        if (o == leaf || o->split) continue;
        char *on = own_name(o);
        clash = str_eq(on, own);
        free(on);
    }
    char *arrow_reply = leaf->reply ? xasprintf("\xe2\x86\x92 %s", leaf->reply) : NULL;
    char *nm = clash && arrow_reply ? xstrdup(arrow_reply) : xstrdup(own);
    const char *reply = leaf->reply && !str_eq(nm, arrow_reply) ? leaf->reply : NULL;
    const char *prompt = leaf->last_prompt && !str_eq(leaf->last_prompt, leaf->first) ? leaf->last_prompt : NULL;
    sb_t d = SB_INIT;
    if (prompt && reply) sb_appendf(&d, "%s \xe2\x86\x92 %s", prompt, reply);
    else if (prompt) sb_append(&d, prompt);
    else if (reply) sb_appendf(&d, "\xe2\x86\x92 %s", reply);
    if (leaf->mid) sb_appendf(&d, "%sfrom mid-turn", d.len ? " \xc2\xb7 " : "");
    if (copies > 1) sb_appendf(&d, "%s%zu copies", d.len ? " \xc2\xb7 " : "", copies);
    *name = line(nm);
    char *dl = line(sb_cstr(&d));
    *detail = *dl ? dl : NULL;
    if (!*detail) free(dl);
    sb_free(&d);
    free(nm), free(own), free(arrow_reply);
}

void ct_split_text(const ct_node_t *split, char **label, char **detail) {
    if (split->prompt) {
        char *p = line(split->prompt);
        *label = xasprintf("after \xe2\x80\x9c%s\xe2\x80\x9d", p);
        free(p);
    } else *label = xstrdup("from the start");
    *detail = NULL;
    if (split->from) {
        char *f = line(split->from);
        *detail = xasprintf("branched with \xe2\x80\x9c%s\xe2\x80\x9d", f);
        free(f);
    }
}

typedef struct {
    VEC(const ct_node_t *) nodes;
    VEC(idxv_t) kids;         /* rendered children, folded ends left out */
    VEC(strvec_t) end_keys;   /* a split's folded ends' keys */
    VEC(size_t) parent;       /* NONE for the root */
} rows_ctx_t;

static size_t rows_kids(void *ud, size_t node, const size_t **kids) {
    rows_ctx_t *c = ud;
    *kids = c->kids.v[node].v;
    return c->kids.v[node].n;
}

static size_t rows_collect(rows_ctx_t *c, const ct_node_t *n, size_t parent, bool fold_ends) {
    size_t me = c->nodes.n;
    vec_push(&c->nodes, n);
    idxv_t k = {0};
    vec_push(&c->kids, k);
    strvec_t ek = {0};
    vec_push(&c->end_keys, ek);
    vec_push(&c->parent, parent);
    if (!n->split) return me;
    for (size_t i = 0; i < n->kids.n; i++) {
        const ct_node_t *ch = n->kids.v[i];
        if (fold_ends && !ch->split && n->at && str_eq(ch->at, n->at)) {
            for (size_t j = 0; j < ch->keys.n; j++) strvec_push(&c->end_keys.v[me], ch->keys.v[j]);
            continue;
        }
        size_t at = rows_collect(c, ch, me, fold_ends);
        vec_push(&c->kids.v[me], at);
    }
    return me;
}

void ct_rows(const ct_node_t *tree, bool fold_ends, ct_rows_t *out) {
    if (!tree) return;
    rows_ctx_t c = {0};
    rows_collect(&c, tree, NONE, fold_ends);
    size_t n = c.nodes.n;
    ct_shape_t *shapes = xcalloc(n, sizeof *shapes);
    ct_order_t order = {0};
    ct_layout(n, 0, rows_kids, &c, &order, shapes);
    for (size_t o = 0; o < order.n; o++) {
        size_t i = order.v[o];
        const ct_node_t *nd = c.nodes.v[i];
        ct_row_t r = {0};
        r.split = nd->split;
        r.node = nd;
        r.parent = c.parent.v[i] == NONE ? NULL : c.nodes.v[c.parent.v[i]];
        r.at = dup0(nd->at);
        r.shape = shapes[i];
        memset(&shapes[i], 0, sizeof shapes[i]);
        if (nd->split) {
            for (size_t j = 0; j < c.end_keys.v[i].n; j++) strvec_push(&r.keys, c.end_keys.v[i].v[j]);
            ct_split_text(nd, &r.label, &r.detail);
        } else {
            for (size_t j = 0; j < nd->keys.n; j++) strvec_push(&r.keys, nd->keys.v[j]);
            /* the leaf and the rest of its split's branches, which its name must tell it from */
            VEC(const ct_node_t *) sib = {0};
            size_t p = c.parent.v[i];
            if (p == NONE) vec_push(&sib, nd);
            else
                for (size_t k = 0; k < c.kids.v[p].n; k++) vec_push(&sib, c.nodes.v[c.kids.v[p].v[k]]);
            ct_leaf_text(nd, sib.v, sib.n, nd->keys.n, &r.label, &r.detail);
            vec_free(&sib);
        }
        vec_push(out, r);
    }
    for (size_t i = 0; i < n; i++) {
        ct_shape_free(&shapes[i]);
        vec_free(&c.kids.v[i]);
        strvec_free(&c.end_keys.v[i]);
    }
    free(shapes);
    vec_free(&order);
    vec_free(&c.nodes);
    vec_free(&c.kids);
    vec_free(&c.end_keys);
    vec_free(&c.parent);
}

void ct_rows_free(ct_rows_t *r) {
    for (size_t i = 0; i < r->n; i++) {
        free(r->v[i].at), free(r->v[i].label), free(r->v[i].detail);
        strvec_free(&r->v[i].keys);
        ct_shape_free(&r->v[i].shape);
    }
    vec_free(r);
}

/* ---------- drawing (fork-graph.ts) ---------- */

/* lane colors, cycled left to right as a git graph colors its branches */
static tui_tc_t lane_tone(int lane) {
    static const tui_tc_t TONES[] = {TUI_TC_ACCENT, TUI_TC_SUCCESS, TUI_TC_WARNING};
    return TONES[lane % 3];
}

static void put(sb_t *b, tui_tc_t tc, const char *s) {
    char *c = tui_fgs(NULL, tc, s);
    sb_append(b, c);
    free(c);
}

ct_window_t ct_lane_window(int lanes, int focus, int shown) {
    if (lanes <= shown) return (ct_window_t){0, lanes, lanes};
    int width = MAX(1, shown);
    int start = MAX(0, MIN(lanes - width, focus - (width - 1) / 2));
    return (ct_window_t){start, start + width, lanes};
}

ct_window_t ct_term_lane_window(int lanes, int focus, int room) {
    /* floor((room - 4) / 2), rounding toward -inf like Math.floor */
    int fit = room - 4 >= 0 ? (room - 4) / 2 : -((4 - room + 1) / 2);
    return ct_lane_window(lanes, focus, lanes * 2 <= room ? lanes : fit);
}

/* the `…` column of lanes a window leaves off: lit where the row draws anything there */
static void elided(sb_t *b, const bool *drawn, int n, int from, int to) {
    for (int lane = from; lane < MIN(to, n); lane++)
        if (drawn[lane]) {
            put(b, TUI_TC_DIM, "\xe2\x80\xa6");
            sb_putc(b, ' ');
            return;
        }
    sb_append(b, "  ");
}

char *ct_graph_row(const ct_cell_t *cells, int n, bool current, bool split, const ct_window_t *w) {
    const char *horizontal = tui_sym("boxRound.horizontal");
    int node = -1;
    for (int i = 0; i < n && node < 0; i++)
        if (cells[i] == CT_NODE) node = i;
    sb_t b = SB_INIT;
    int first = w ? w->start : 0, last = MIN(n, w ? w->end : n);
    bool *drawn = xmalloc((size_t)(n ? n : 1) * sizeof *drawn);
    for (int i = 0; i < n; i++) drawn[i] = cells[i] != CT_BLANK;
    if (first > 0) elided(&b, drawn, n, 0, first);
    for (int lane = first; lane < last; lane++) {
        ct_cell_t c = cells[lane];
        /* the branch-out right of the node takes the color of the next lane it opens */
        int opens = lane + 1;
        while (opens < n && cells[opens] != CT_TEE && cells[opens] != CT_CORNER) opens++;
        tui_tc_t span = lane_tone(opens < n ? opens : lane);
        if (c == CT_NODE) { /* a split is drawn hollow: it is context, not something to resume */
            const char *bullet = tui_sym(split ? "status.shadowed" : "format.bullet");
            if (current) {
                char *a = tui_fgs(NULL, TUI_TC_ACCENT, bullet), *s = tui_bold(a);
                sb_append(&b, s);
                free(a), free(s);
            } else put(&b, lane_tone(lane), bullet);
        } else if (c == CT_RAIL) put(&b, lane_tone(lane), tui_sym("boxRound.vertical"));
        else if (c == CT_BLANK) sb_putc(&b, ' ');
        else {
            const char *g = c == CT_ACROSS ? "boxRound.horizontal" : c == CT_CROSS ? "boxSharp.cross"
                            : c == CT_TEE ? "boxSharp.teeDown" : "boxRound.topRight";
            put(&b, c == CT_TEE || c == CT_CORNER ? lane_tone(lane) : span, tui_sym(g));
        }
        if (lane >= node && opens < n) put(&b, span, horizontal);
        else sb_putc(&b, ' ');
    }
    if (w && n > w->end) elided(&b, drawn, n, w->end, n);
    free(drawn);
    return sb_detach(&b);
}

char *ct_lane_guide(const ct_shape_t *s, const ct_window_t *w) {
    sb_t b = SB_INIT;
    int width = MAX(s->ncells, s->nbelow);
    int first = w ? w->start : 0, last = MIN(width, w ? w->end : width);
    if (first > 0) elided(&b, s->below, s->nbelow, 0, first);
    for (int lane = first; lane < last; lane++) {
        if (lane < s->nbelow && s->below[lane]) {
            put(&b, lane_tone(lane), tui_sym("boxRound.vertical"));
            sb_putc(&b, ' ');
        } else sb_append(&b, "  ");
    }
    if (w && width > w->end) elided(&b, s->below, s->nbelow, w->end, width);
    return sb_detach(&b);
}
