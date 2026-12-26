/* job_tree.c - background jobs as a tree of the agents that own them (port of omp coding-agent/src/modes/view-model/overlays/
 * job-tree.ts): subagents stand under their parents, a task job heads its subagent, the other jobs stand under their owner. The larger
 * subtree comes first, then running before settled, then the older. */
#include "ui/overlays/jobs.h"

typedef struct jnode {
    const json_t *job;
    const json_t *agent;
    VEC(struct jnode *) kids;
    int size;
    bool running;
    int64_t start;
} jnode_t;

static int jnode_cmp(const void *pa, const void *pb) {
    const jnode_t *a = *(const jnode_t *const *)pa, *b = *(const jnode_t *const *)pb;
    if (a->size != b->size) return b->size - a->size;
    if (a->running != b->running) return a->running ? -1 : 1;
    return a->start < b->start ? -1 : a->start > b->start;
}

static void jnode_settle(jnode_t *n, int depth) {
    size_t w = 0;
    for (size_t i = 0; i < n->kids.n; i++) {
        jnode_t *k = n->kids.v[i];
        if (depth < 64) jnode_settle(k, depth + 1);
        if (k->job || k->kids.n) n->kids.v[w++] = k;
    }
    n->kids.n = w;
    xqsort(n->kids.v, n->kids.n, sizeof *n->kids.v, jnode_cmp);
    n->size = 0;
    n->running = n->job && str_eq(json_get_str(n->job, "status"), "running");
    n->start = n->job ? json_get_int(n->job, "startedAt", 0) : INT64_MAX;
    for (size_t i = 0; i < n->kids.n; i++) {
        jnode_t *k = n->kids.v[i];
        n->size += 1 + k->size;
        n->running = n->running || k->running;
        if (k->start < n->start) n->start = k->start;
    }
}

static void jnode_flatten(jnode_t *n, int depth, const bool *rails, int nrails, bool last, job_rows_t *out) {
    if (n->job || n->agent) {
        job_row_t r = {n->job, n->agent, depth, last, n->kids.n > 0, {0}, nrails};
        memcpy(r.rails, rails, sizeof(bool) * (size_t)nrails);
        vec_push(out, r);
    }
    bool sub[64];
    int ns = 0;
    if (depth > 0) {
        memcpy(sub, rails, sizeof(bool) * (size_t)nrails);
        ns = nrails;
        if (ns < 63) sub[ns++] = !last;
    }
    for (size_t i = 0; i < n->kids.n && depth < 64; i++) jnode_flatten(n->kids.v[i], depth + 1, sub, ns, i + 1 == n->kids.n, out);
}

static char *rails_prefix(const bool *rails, int n) {
    sb_t b = SB_INIT;
    for (int i = 0; i < n; i++) {
        if (rails[i]) sb_appendf(&b, "%s  ", tui_sym("tree.vertical"));
        else sb_append(&b, "   ");
    }
    return sb_detach(&b);
}

char *job_row_guide(const job_row_t *r) {
    if (r->depth == 0) return xstrdup("");
    char *p = rails_prefix(r->rails, r->nrails), *g = xasprintf("%s%s ", p, tui_sym(r->last ? "tree.last" : "tree.branch"));
    free(p);
    return g;
}

char *job_row_indent(const job_row_t *r) {
    char *rails = xstrdup("");
    if (r->depth > 0) {
        bool tmp[65];
        memcpy(tmp, r->rails, sizeof(bool) * (size_t)r->nrails);
        tmp[r->nrails] = !r->last;
        free(rails);
        rails = rails_prefix(tmp, r->nrails + 1);
    }
    char *s = r->parent ? xasprintf("%s%s ", rails, tui_sym("tree.vertical")) : xasprintf("%s  ", rails);
    free(rails);
    return s;
}

/* buildJobTree of an agents_job_tree() */
job_rows_t job_tree(const json_t *tree) {
    const json_t *running = json_get_arr(tree, "running"), *recent = json_get_arr(tree, "recent"), *x;
    const char *root_id = json_get_str(tree, "rootId");
    VEC(jnode_t *) all = {0}; /* every node allocated (pruned ones included) */
    jnode_t *top = xcalloc(1, sizeof *top);
    vec_push(&all, top);
    json_t *anodes = json_obj(); /* agent id -> index into nodes */
    VEC(jnode_t *) nodes = {0};
    json_arr_foreach(json_get_arr(tree, "agents"), i, x) {
        if (str_eq(json_get_str(x, "id"), root_id)) continue;
        jnode_t *n = xcalloc(1, sizeof *n);
        n->agent = x;
        json_set_int(anodes, json_get_str(x, "id"), (int64_t)nodes.n);
        vec_push(&nodes, n);
        vec_push(&all, n);
    }
#define ANODE(id) ((id) && json_get(anodes, id) ? nodes.v[json_get_int(anodes, id, 0)] : NULL)
    for (int pass = 0; pass < 2; pass++) {
        json_arr_foreach(pass ? recent : running, i, x) {
            jnode_t *n = ANODE(json_get_str(x, "agentId"));
            if (!n) continue;
            const json_t *held = n->job;
            if (!held || (!str_eq(json_get_str(held, "status"), "running") &&
                          (str_eq(json_get_str(x, "status"), "running") || json_get_int(x, "startedAt", 0) > json_get_int(held, "startedAt", 0))))
                n->job = x;
        }
    }
    for (size_t i = 0; i < nodes.n; i++) {
        jnode_t *n = nodes.v[i];
        const char *pid = json_get_str(n->agent, "parentId");
        jnode_t *p = ANODE(pid);
        /* parentNode: a lineage that cycles back to the agent puts it on top */
        const char *c = pid;
        for (int guard = 0; p && c && guard < 64; guard++) {
            if (str_eq(c, json_get_str(n->agent, "id"))) p = NULL;
            jnode_t *cn = ANODE(c);
            c = cn ? json_get_str(cn->agent, "parentId") : NULL;
        }
        vec_push(p ? &p->kids : &top->kids, n);
    }
    for (int pass = 0; pass < 2; pass++) {
        json_arr_foreach(pass ? recent : running, i, x) {
            jnode_t *an = ANODE(json_get_str(x, "agentId"));
            if (an && an->job == x) continue;
            const char *own = json_get_str(x, "ownerId");
            jnode_t *o = own && !str_eq(own, root_id) ? ANODE(own) : NULL;
            jnode_t *n = xcalloc(1, sizeof *n);
            n->job = x;
            vec_push(&all, n);
            vec_push(o ? &o->kids : &top->kids, n);
        }
    }
#undef ANODE
    jnode_settle(top, 0);
    job_rows_t rows = {0};
    bool none[1] = {false};
    for (size_t i = 0; i < top->kids.n; i++) jnode_flatten(top->kids.v[i], 0, none, 0, i + 1 == top->kids.n, &rows);
    for (size_t i = 0; i < all.n; i++) {
        vec_free(&all.v[i]->kids);
        free(all.v[i]);
    }
    vec_free(&all);
    vec_free(&nodes);
    json_free(anodes);
    return rows;
}
