/* session_families.c - the fork families of the session picker (port of omp modes/view-model/overlays/session-families.ts and
 * session-listing.ts readFamilyTree); see sessions.h. */
#include "ui/sessions.h"

#define FNONE SESS_NONE

static void fleaf_free(fleaf_t *l) {
    if (!l) return;
    free(l->name), free(l->detail);
    for (size_t i = 0; i < l->splits.n; i++) {
        ct_shape_free(&l->splits.v[i].shape);
        free(l->splits.v[i].label), free(l->splits.v[i].detail);
    }
    vec_free(&l->splits);
    free(l);
}

void families_free(families_t *f) {
    for (size_t i = 0; i < f->n; i++) {
        ct_shape_free(&f->shape[i]);
        fleaf_free(f->leaf[i]);
    }
    free(f->root), free(f->folded), free(f->shape), free(f->leaf), free(f->first), free(f->count), free(f->newest);
    vec_free(&f->rows);
    memset(f, 0, sizeof *f);
}

void family_trees_free(sess_view_t *v) {
    for (size_t i = 0; i < v->trees.n; i++) {
        free(v->trees.v[i].root), free(v->trees.v[i].key);
        ct_node_free(v->trees.v[i].tree);
    }
    vec_free(&v->trees);
}

static size_t index_of(const hmap_t *m, const char *key) {
    void *x = key ? hmap_get(m, key) : NULL;
    return x ? (size_t)(uintptr_t)x - 1 : FNONE;
}

typedef struct {
    sess_view_t *v;
    families_t *out;
    bool pins; /* pinned sessions keep rows of their own */
    hmap_t by_path, by_id;
    VEC(size_t) * kids; /* per `all` entry: its forks, oldest first */
    bool *placed;
    const char *current;
} fold_t;

static bool kept(const fold_t *f, size_t i) { return f->pins && sess_pinned(f->v, i); }

static size_t fold_kids(void *ud, size_t node, const size_t **kids) {
    fold_t *f = ud;
    *kids = f->kids[node].v;
    return f->kids[node].n;
}

static const sess_view_t *g_fold_view;
static int cmp_created(const void *a, const void *b) {
    const session_info_t *x = &g_fold_view->all.v[*(const size_t *)a], *y = &g_fold_view->all.v[*(const size_t *)b];
    int64_t cx = x->created_ms ? x->created_ms : x->mtime_ms, cy = y->created_ms ? y->created_ms : y->mtime_ms;
    return cx < cy ? -1 : cx > cy;
}

/* the copies of a leaf rank the current session first, then the most recently modified */
static int cmp_rank(const void *a, const void *b) {
    const session_info_t *x = &g_fold_view->all.v[*(const size_t *)a], *y = &g_fold_view->all.v[*(const size_t *)b];
    const char *cur = g_fold_view->u->app->session ? g_fold_view->u->app->session->file : NULL;
    bool cx = cur && str_eq(x->path, cur), cy = cur && str_eq(y->path, cur);
    if (cx != cy) return cx ? -1 : 1;
    return x->mtime_ms > y->mtime_ms ? -1 : x->mtime_ms < y->mtime_ms;
}

static void fam_place_sessions(fold_t *f, size_t root) {
    sess_view_t *v = f->v;
    size_t n = v->all.n;
    ct_shape_t *shapes = xcalloc(n, sizeof *shapes);
    ct_order_t order = {0};
    ct_layout(n, root, fold_kids, f, &order, shapes);
    for (size_t o = 0; o < order.n; o++) {
        size_t s = order.v[o];
        if (f->placed[s]) continue;
        f->placed[s] = true;
        vec_push(&f->out->rows, s);
        f->out->shape[s] = shapes[s];
        memset(&shapes[s], 0, sizeof shapes[s]);
    }
    for (size_t i = 0; i < n; i++) ct_shape_free(&shapes[i]);
    free(shapes);
    vec_free(&order);
}

static void collect_keys(const ct_node_t *n, strvec_t *out) {
    if (!n->split)
        for (size_t i = 0; i < n->keys.n; i++) strvec_push(out, n->keys.v[i]);
    for (size_t i = 0; i < n->kids.n; i++) collect_keys(n->kids.v[i], out);
}

/* placeTree: the family's rows from its conversation tree, each leaf the newest of the sessions ending there (the
 * current one standing for its copies, a pinned copy keeping a row of its own); false when the tree misses a member */
static bool fam_place_tree(fold_t *f, const ct_node_t *tree, const size_t *family, size_t nfam) {
    sess_view_t *v = f->v;
    strvec_t covered = {0};
    collect_keys(tree, &covered);
    bool all = true;
    for (size_t i = 0; i < nfam && all; i++) all = strvec_contains(&covered, v->all.v[family[i]].path);
    strvec_free(&covered);
    if (!all) return false;
    ct_rows_t rows = {0};
    ct_rows(tree, false, &rows);
    fleaf_t pending = {0};
    for (size_t r = 0; r < rows.n; r++) {
        ct_row_t *row = &rows.v[r];
        if (row->split) {
            fsplit_t sp = {row->shape, row->label, row->detail};
            memset(&row->shape, 0, sizeof row->shape);
            row->label = row->detail = NULL;
            vec_push(&pending.splits, sp);
            continue;
        }
        VEC(size_t) present = {0};
        for (size_t k = 0; k < row->keys.n; k++) {
            size_t s = index_of(&f->by_path, row->keys.v[k]);
            if (s != FNONE && !f->placed[s]) vec_push(&present, s);
        }
        g_fold_view = v;
        if (present.n) xqsort(present.v, present.n, sizeof *present.v, cmp_rank);
        size_t shown = FNONE;
        for (size_t k = 0; k < present.n && shown == FNONE; k++)
            if (!kept(f, present.v[k])) shown = present.v[k];
        if (shown == FNONE && present.n) shown = present.v[0];
        if (shown == FNONE) { /* its splits lead into the next leaf shown */
            vec_free(&present);
            continue;
        }
        size_t copies = 0;
        for (size_t k = 0; k < present.n; k++) {
            f->placed[present.v[k]] = true;
            copies += present.v[k] == shown || !kept(f, present.v[k]);
        }
        const ct_node_t *self = row->node;
        const ct_node_t *const *sibs = row->parent ? (const ct_node_t *const *)row->parent->kids.v : &self;
        size_t nsib = row->parent ? row->parent->kids.n : 1;
        fleaf_t *leaf = xcalloc(1, sizeof *leaf);
        ct_leaf_text(row->node, sibs, nsib, copies, &leaf->name, &leaf->detail);
        leaf->splits = pending.splits;
        memset(&pending, 0, sizeof pending);
        vec_push(&f->out->rows, shown);
        ct_shape_copy(&f->out->shape[shown], &row->shape);
        f->out->leaf[shown] = leaf;
        for (size_t k = 0; k < present.n; k++) { /* pinned copies keep rows of their own, on the same node */
            size_t s = present.v[k];
            if (s == shown || !kept(f, s)) continue;
            fleaf_t *pl = xcalloc(1, sizeof *pl);
            ct_leaf_text(row->node, sibs, nsib, 1, &pl->name, &pl->detail);
            vec_push(&f->out->rows, s);
            ct_shape_copy(&f->out->shape[s], &row->shape);
            f->out->leaf[s] = pl;
        }
        vec_free(&present);
    }
    for (size_t i = 0; i < pending.splits.n; i++) {
        ct_shape_free(&pending.splits.v[i].shape);
        free(pending.splits.v[i].label), free(pending.splits.v[i].detail);
    }
    vec_free(&pending.splits);
    ct_rows_free(&rows);
    return true;
}

/* readFamilyTree: the family's conversation tree from each member's current path, keyed by its file (root first, then
 * oldest first), read again only when its members change; NULL when none can be read */
static const ct_node_t *fam_tree(sess_view_t *v, size_t root, const size_t *family, size_t nfam) {
    size_t *order = xmalloc((nfam ? nfam : 1) * sizeof *order);
    size_t k = 0;
    order[k++] = root;
    for (size_t i = 0; i < nfam; i++)
        if (family[i] != root) order[k++] = family[i];
    g_fold_view = v;
    if (k > 2) xqsort(order + 1, k - 1, sizeof *order, cmp_created);
    sb_t key = SB_INIT;
    for (size_t i = 0; i < k; i++) sb_appendf(&key, "%s\x1f", v->all.v[order[i]].path);
    const char *rp = v->all.v[root].path;
    ftree_t *t = NULL;
    for (size_t i = 0; i < v->trees.n && !t; i++)
        if (str_eq(v->trees.v[i].root, rp)) t = &v->trees.v[i];
    if (t && str_eq(t->key, sb_cstr(&key))) {
        sb_free(&key);
        free(order);
        return t->tree;
    }
    ct_paths_t paths = {0};
    for (size_t i = 0; i < k; i++) { /* a session that cannot be read is left out */
        char *err = NULL;
        session_t *s = session_open(v->all.v[order[i]].path, &err);
        free(err);
        if (!s) continue;
        json_t *path = session_path_to(s, s->leaf_id);
        ct_path_push(&paths, v->all.v[order[i]].path, path);
        json_free(path);
        session_free(s);
    }
    if (!t) {
        ftree_t nt = {xstrdup(rp), NULL, NULL};
        vec_push(&v->trees, nt);
        t = &v->trees.v[v->trees.n - 1];
    }
    free(t->key);
    ct_node_free(t->tree);
    t->key = sb_detach(&key);
    t->tree = ct_build(&paths);
    ct_paths_free(&paths);
    free(order);
    return t->tree;
}

/* whether a fork that recorded no trigger folds into its parent: it still goes by its parent's name (title, else first
 * prompt), so it reads as the same conversation, whichever way it was made; one renamed since stands on its own */
static bool looks_automatic(const session_info_t *s, const session_info_t *p) {
    const char *a = s->title ? s->title : s->first_message, *b = p->title ? p->title : p->first_message;
    return a && b ? !strcmp(a, b) : a == b;
}

/* foldSessionFamilies over `in` (recency order, pinned first): automatic forks (rewind, edit, retry, and unrecorded
 * ones that look automatic) join their parents' families. A folded family shows one row in its newest member's place
 * (the current session when it is a member); an unfolded one (its root in `open`) its conversation tree there, or,
 * until that covers every member, its fork tree, root first, each session's forks oldest first. Pinned sessions never
 * fold away while `pins`. */
void families_fold(sess_view_t *v, const sess_rows_t *in, const strvec_t *open, bool pins, families_t *out) {
    families_free(out);
    size_t n = v->all.n;
    out->n = n;
    out->root = xmalloc((n ? n : 1) * sizeof *out->root);
    out->folded = xcalloc(n ? n : 1, sizeof *out->folded);
    out->shape = xcalloc(n ? n : 1, sizeof *out->shape);
    out->leaf = xcalloc(n ? n : 1, sizeof *out->leaf);
    out->first = xcalloc(n ? n : 1, sizeof *out->first);
    out->count = xcalloc(n ? n : 1, sizeof *out->count);
    out->newest = xmalloc((n ? n : 1) * sizeof *out->newest);
    fold_t f = {v, out, pins, {0}, {0}, xcalloc(n ? n : 1, sizeof *f.kids), xcalloc(n ? n : 1, sizeof *f.placed),
                v->u->app->session ? v->u->app->session->file : NULL};
    hmap_init(&f.by_path);
    hmap_init(&f.by_id);
    size_t *parent = xmalloc((n ? n : 1) * sizeof *parent);
    for (size_t i = 0; i < n; i++) {
        out->root[i] = out->newest[i] = parent[i] = FNONE;
        if (v->all.v[i].path) hmap_put(&f.by_path, v->all.v[i].path, (void *)(uintptr_t)(i + 1));
        if (v->all.v[i].id) hmap_put(&f.by_id, v->all.v[i].id, (void *)(uintptr_t)(i + 1));
    }
    /* nest under the session it branches off in the conversation, else (unrecorded, or not listed) the one it was
     * made from */
    for (size_t k = 0; k < in->n; k++) {
        size_t s = in->v[k];
        const session_info_t *e = &v->all.v[s];
        if (!e->parent || (e->fork_trigger && !session_fork_trigger_automatic(e->fork_trigger))) continue;
        size_t p = index_of(&f.by_id, e->branch_of);
        if (p == FNONE) p = index_of(&f.by_path, e->parent);
        if (p == FNONE) p = index_of(&f.by_id, e->parent);
        if (p == FNONE || p == s || (!e->fork_trigger && !looks_automatic(e, &v->all.v[p]))) continue;
        parent[s] = p;
        vec_push(&f.kids[p], s);
    }
    VEC(size_t) *members = xcalloc(n ? n : 1, sizeof *members);
    for (size_t k = 0; k < in->n; k++) {
        size_t s = in->v[k];
        if (parent[s] == FNONE && !f.kids[s].n) continue;
        size_t root = s;
        for (size_t up = parent[root], guard = 0; up != FNONE && up != s && guard <= n; up = parent[root], guard++)
            root = up;
        out->root[s] = root;
        vec_push(&members[root], s);
        out->count[root]++;
        size_t nw = out->newest[root];
        if (nw == FNONE || v->all.v[s].mtime_ms > v->all.v[nw].mtime_ms) out->newest[root] = s;
    }
    g_fold_view = v;
    for (size_t i = 0; i < n; i++)
        if (f.kids[i].n > 1) xqsort(f.kids[i].v, f.kids[i].n, sizeof *f.kids[i].v, cmp_created);
    /* oldest first, but the fork the line goes on along leads (omp 8cca4056af, see ct_layout): the one leading to the
     * current session, else the largest (the newest of equals), so abandoned forks, not the line past them, take side
     * lanes */
    {
        size_t *size = xcalloc(n ? n : 1, sizeof *size); /* sessions at and under each (a fork cycle counts once) */
        VEC(size_t) stack = {0}, order = {0};
        for (size_t i = 0; i < n; i++) {
            if (parent[i] != FNONE || size[i]) continue;
            vec_push(&stack, i);
            while (stack.n) {
                size_t x = stack.v[--stack.n];
                if (size[x]) continue;
                size[x] = 1;
                vec_push(&order, x);
                for (size_t c = 0; c < f.kids[x].n; c++) vec_push(&stack, f.kids[x].v[c]);
            }
        }
        for (size_t o = order.n; o-- > 0;)
            for (size_t c = 0; c < f.kids[order.v[o]].n; c++) size[order.v[o]] += size[f.kids[order.v[o]].v[c]];
        bool *on_current = xcalloc(n ? n : 1, sizeof *on_current);
        size_t cur = f.current ? index_of(&f.by_path, f.current) : FNONE;
        for (size_t at = cur, guard = 0; at != FNONE && !on_current[at] && guard <= n; at = parent[at], guard++) on_current[at] = true;
        for (size_t i = 0; i < n; i++) {
            size_t *fk = f.kids[i].v, nk = f.kids[i].n, main = FNONE;
            if (nk < 2) continue;
            for (size_t k = 0; k < nk && main == FNONE; k++)
                if (on_current[fk[k]]) main = k;
            if (main == FNONE) {
                main = 0;
                for (size_t k = 1; k < nk; k++)
                    if (size[fk[k]] >= size[fk[main]]) main = k;
            }
            size_t m = fk[main];
            memmove(fk + 1, fk, main * sizeof *fk);
            fk[0] = m;
        }
        free(on_current);
        free(size);
        vec_free(&stack);
        vec_free(&order);
    }
    for (size_t k = 0; k < in->n; k++) {
        size_t s = in->v[k];
        if (f.placed[s]) continue;
        size_t root = out->root[s];
        if (root == FNONE) {
            vec_push(&out->rows, s);
            continue;
        }
        const size_t *fam = members[root].v;
        size_t nfam = members[root].n;
        bool pinned = kept(&f, s);
        if (strvec_contains(open, v->all.v[root].path)) {
            /* an unfolded family opens whole where its first unpinned member stands, its pinned members in it */
            bool all_pinned = true;
            for (size_t i = 0; i < nfam && all_pinned; i++) all_pinned = kept(&f, fam[i]);
            if (pinned && !all_pinned) continue;
            const ct_node_t *tree = fam_tree(v, root, fam, nfam);
            if (!tree || !fam_place_tree(&f, tree, fam, nfam)) fam_place_sessions(&f, root);
            continue;
        }
        if (pinned) {
            f.placed[s] = true;
            vec_push(&out->rows, s);
            continue;
        }
        /* recency order: the first unpinned member seen is the newest */
        size_t shown = s, hidden = 0;
        for (size_t i = 0; i < nfam; i++)
            if (f.current && str_eq(v->all.v[fam[i]].path, f.current) && !kept(&f, fam[i])) shown = fam[i];
        for (size_t i = 0; i < nfam; i++) {
            if (fam[i] == shown || kept(&f, fam[i])) continue;
            f.placed[fam[i]] = true;
            hidden++;
        }
        f.placed[shown] = true;
        vec_push(&out->rows, shown);
        out->folded[shown] = hidden;
    }
    /* the first row of each unfolded family carries the family's heading */
    size_t previous = FNONE;
    for (size_t k = 0; k < out->rows.n; k++) {
        size_t s = out->rows.v[k], root = out->shape[s].cells ? out->root[s] : FNONE;
        if (root != FNONE && root != previous) out->first[s] = true;
        previous = root;
    }
    for (size_t i = 0; i < n; i++) {
        vec_free(&f.kids[i]);
        vec_free(&members[i]);
    }
    free(f.kids), free(f.placed), free(members), free(parent);
    hmap_free(&f.by_path, NULL);
    hmap_free(&f.by_id, NULL);
}

