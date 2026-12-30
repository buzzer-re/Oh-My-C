/* reconcile.c - see reconcile.h (omp packages/tui/src/native/reconcile.ts) */
#define _GNU_SOURCE /* memmem: glibc before 2.38 declares it only with it */
#include "tui/native/reconcile.h"

#include "tui/mdstream.h"
#include "tui/native/icons.h"
#include "tui/native/measure.h"
#include "tui/paint.h"

/* scroll steps sent for one change of a scroll request at most */
#define MAX_SCROLL_STEPS 64
/* below this many columns a centered sheet with tall content fills the pane instead of floating with margins */
#define NARROW_SHEET_COLS 100
#define MAX_FIELD_DEPTH 64

static const char *const REGION_IDS[TUI_REGIONS] = {"main", "dock", "layer"};

typedef struct rec rec_t;

/* an overlay found in main or dock, bound for layer */
typedef struct {
    tui_node_t *node; /* valid while its parent is as last seen; compare `node_id` */
    uint64_t node_id;
    rec_t *owner; /* a reference */
    char *seg;    /* escaped key or index */
} hoist_t;
typedef VEC(hoist_t) hoists_t;

/* a structural child: a wire child, or one hoisted away */
typedef struct {
    rec_t *kid;
    hoist_t hoist;
} child_t;

/* a prop as sent; name and value are owned, or borrowed from the node while its description is being written */
typedef struct {
    const char *name;
    const json_t *val;
    bool own_name, own_val;
} wprop_t;
typedef VEC(wprop_t) wprops_t;

struct rec {
    int refs; /* the tree's, then one per record or hoist it owns */
    char *id;
    char *seg; /* the last segment of the slot it was last placed at, under `owner`; `id` keeps where it was first */
    const char *kind; /* wire kind; static */
    tui_node_t *node; /* NULL for regions, and once the node is gone */
    rec_t *owner;     /* structural parent (a reference) */
    rec_t *parent;    /* wire parent */
    ssize_t index;    /* position in the wire parent's kids, -1 until first placed */
    VEC(rec_t *) kids;
    VEC(child_t) structural; /* every child in order; empty while they are just the kids */
    hoists_t hoists;         /* hoisted descendants in document order (records under main and dock) */
    uint64_t hoists_rev;     /* moves with `hoists` */
    wprops_t props;          /* last sent; dropped once settled */
    uint64_t sent;           /* fingerprint of the props of a settled record */
    uint64_t rev, tree_rev;  /* the node's, when last described */
    int64_t reveal_n, scroll_n;
    uint64_t placed; /* frame it was last placed in */
    uint64_t settle_sent; /* frame its last `settle` went out in */
    size_t canvas_at; /* 1 + its place in the reconciler's list of live canvases */
    bool textual;
    bool child_refs;  /* its props name a child by wire id */
    bool hoisting;    /* overlay and picker descendants are hoisted (in main and dock, outside hoisted nodes) */
    bool live;        /* diffed prop by prop; false inside a settled block */
    bool settled;     /* a settled main block */
    bool has_sent;    /* `sent` holds: the terminal has it as described */
    bool force;       /* look at it again though its node did not change */
    bool force_below; /* a descendant has `force` */
    bool has_reveal;
    bool gone;     /* its node was disposed */
    bool detached; /* left its parent this frame and not placed again (yet) */
    bool released;
};

typedef struct {
    rec_t *rec;
    json_t *ref; /* the anchor as the node gives it */
    char *hit;   /* the id a node number resolved to last */
} anchor_t;

struct tsp_recon {
    char *root;
    tsp_recon_env_t env;
    rec_t *regions[TUI_REGIONS];
    struct {
        uint64_t node_id;
        size_t from, to;
    } seen[TUI_REGIONS]; /* the views last described */
    hmap_t by_id;        /* every id the terminal holds -> its record */
    hoists_t layer_hoists;
    VEC(anchor_t) anchors; /* overlays whose anchor depends on where another record is */
    VEC(rec_t *) canvases;
    int cols; /* the width they are painted at */
    uint64_t epoch; /* marks the nodes evicted since the last reset */
    bool evicted;   /* there are some */
    bool missing[TUI_REGIONS]; /* regions the document lacks: the next frame adds them first */
    bool stale[TUI_REGIONS];   /* regions it holds in an unknown state: deleted before that */
    bool renewing;
    char *sent_focus;
    uint64_t frame;
    /* per frame */
    tsp_ops_t *ops;
    tsp_ops_t late;
    strvec_t *blobs;
    VEC(rec_t *) removed, settles;
    VEC(rec_t *) dead; /* released this frame, freed after it */
    /* node slots, named by their addresses */
    char rec_slot, evicted_slot, filling_slot;
};

static uint64_t g_epoch;

/* ---------- ops ---------- */

void tsp_op_free(tsp_op_t *op) {
    free(op->id);
    free(op->parent);
    free(op->before);
    free(op->rest);
}

void tsp_ops_free(tsp_ops_t *ops) {
    for (size_t i = 0; i < ops->n; i++) tsp_op_free(&ops->v[i]);
    vec_free(ops);
}

static void quote(sb_t *b, const char *s) {
    if (s) json_js_quote_sb(b, s, strlen(s));
    else sb_append(b, "null");
}

void tsp_op_write(sb_t *b, const tsp_op_t *op) {
    static const char *const NAMES[] = {"add",    "set",   "text",   "splice", "move",
                                        "del", "settle", "focus", "reveal", "scroll"};
    sb_append(b, "[\"");
    sb_append(b, NAMES[op->kind]);
    sb_append(b, "\",");
    quote(b, op->id);
    if (op->kind == TSP_OP_ADD || op->kind == TSP_OP_MOVE) {
        sb_putc(b, ',');
        quote(b, op->parent);
        sb_putc(b, ',');
        quote(b, op->before);
    }
    if (op->rest) {
        sb_putc(b, ',');
        sb_appendn(b, op->rest, op->rest_len);
    }
    sb_putc(b, ']');
}

static char *str_dup(const char *s) { return s ? xstrdup(s) : NULL; }

/* `rest` is consumed */
static void push_placed(tsp_ops_t *ops, tsp_op_kind_t kind, const char *id, const char *parent, const char *before, sb_t *rest) {
    size_t len = rest ? rest->len : 0;
    vec_push(ops, ((tsp_op_t){kind, str_dup(id), str_dup(parent), str_dup(before), rest ? sb_detach(rest) : NULL, len}));
}

static void push_op(tsp_ops_t *ops, tsp_op_kind_t kind, const char *id, sb_t *rest) {
    push_placed(ops, kind, id, NULL, NULL, rest);
}

static void push_word(tsp_ops_t *ops, tsp_op_kind_t kind, const char *id, const char *word) {
    sb_t b = SB_INIT;
    quote(&b, word);
    push_op(ops, kind, id, &b);
}

/* ---------- UTF-16 ---------- */

static bool is_cont(char c) { return ((unsigned char)c & 0xc0) == 0x80; }

/* UTF-16 units of valid UTF-8 */
static size_t utf16_len(const char *s, size_t n) {
    size_t units = 0;
    for (size_t i = 0; i < n; i++) units += !is_cont(s[i]) + ((unsigned char)s[i] >= 0xf0);
    return units;
}

/* Where in `a` the text starts that runs to its end and begins `b`: what a sliding window kept; `an`: nothing */
static size_t kept_from(const char *a, size_t an, const char *b, size_t bn) {
    size_t probe = MIN(MIN(an, bn), 256);
    const char *at = a, *end = a + an;
    for (int tries = 0; probe && tries < 16 && (size_t)(end - at) >= probe; tries++, at++) {
        at = memmem(at, (size_t)(end - at), b, probe);
        if (!at) break;
        if ((size_t)(end - at) <= bn && memcmp(at, b, (size_t)(end - at)) == 0) return (size_t)(at - a);
    }
    return an;
}

/* A command's output past its limit: a head that stays, a line that counts what is left out, and a tail that slides. Cuts
 * the lines that left and appends the new ones; false: `b` is no such text. */
static bool slide_op(tsp_ops_t *ops, const rec_t *rec, const char *a, size_t an, const char *b, size_t bn) {
    size_t head = 0, tail, from;
    while (head < an && head < bn && a[head] == b[head]) head++;
    while (head && ((head < an && is_cont(a[head])) || (head < bn && is_cont(b[head])))) head--;
    tail = head;
    from = head + kept_from(a + head, an - head, b + tail, bn - tail);
    const char *nl = from == an ? memchr(b + head, '\n', bn - head) : NULL;
    if (nl) {
        tail = (size_t)(nl - b) + 1;
        from = head + kept_from(a + head, an - head, b + tail, bn - tail);
    }
    if (from == an) return false;
    sb_t rest = SB_INIT;
    sb_appendf(&rest, "%zu,%zu,", utf16_len(a, head), utf16_len(a + head, from - head));
    json_js_quote_sb(&rest, b + head, tail - head);
    push_op(ops, TSP_OP_SPLICE, rec->id, &rest);
    size_t end = tail + (an - from);
    if (end < bn) {
        sb_t more = SB_INIT;
        sb_append(&more, "\"append\",");
        json_js_quote_sb(&more, b + end, bn - end);
        push_op(ops, TSP_OP_TEXT, rec->id, &more);
    }
    return true;
}

/* The op taking a node's primary text from `a` to `b`: an append when it only grew, else a splice of the changed range for
 * an edited field or a streaming answer (whose speculatively closed tail is rewritten as it arrives), else a replace. Beyond omp, a
 * command's output past its limit goes out as what changed, where omp sends all of it again. */
static void text_op(tsp_ops_t *ops, const rec_t *rec, const char *a, size_t an, const char *b, size_t bn) {
    sb_t rest = SB_INIT;
    /* a character still being written goes out as U+FFFD: what completes it is no append */
    if (bn > an && memcmp(a, b, an) == 0 && !is_cont(b[an])) {
        sb_append(&rest, "\"append\",");
        json_js_quote_sb(&rest, b + an, bn - an);
        push_op(ops, TSP_OP_TEXT, rec->id, &rest);
        return;
    }
    bool md = strcmp(rec->kind, "md") == 0;
    if (an && (md || strcmp(rec->kind, "editor") == 0 || strcmp(rec->kind, "input") == 0) && utf8_valid(a, an) &&
        utf8_valid(b, bn)) {
        size_t limit = MIN(an, bn), prefix = 0, suffix = 0;
        while (prefix < limit && a[prefix] == b[prefix]) prefix++;
        while (prefix && ((prefix < an && is_cont(a[prefix])) || (prefix < bn && is_cont(b[prefix])))) prefix--;
        /* a Markdown source rewritten from its start is laid out whole either way */
        if (!md || prefix) {
            while (suffix < limit - prefix && a[an - 1 - suffix] == b[bn - 1 - suffix]) suffix++;
            while (suffix && is_cont(a[an - suffix])) suffix--;
            sb_appendf(&rest, "%zu,%zu,", utf16_len(a, prefix), utf16_len(a + prefix, an - prefix - suffix));
            json_js_quote_sb(&rest, b + prefix, bn - prefix - suffix);
            push_op(ops, TSP_OP_SPLICE, rec->id, &rest);
            return;
        }
    }
    if (strcmp(rec->kind, "ansi") == 0 && utf8_valid(a, an) && utf8_valid(b, bn) && slide_op(ops, rec, a, an, b, bn)) return;
    sb_append(&rest, "\"replace\",");
    json_js_quote_sb(&rest, b, bn);
    push_op(ops, TSP_OP_TEXT, rec->id, &rest);
}

/* ---------- wire props ---------- */

static void wprop_drop(wprop_t *p) {
    if (p->own_name) free((char *)p->name);
    if (p->own_val) json_free((json_t *)p->val);
}

static void wprops_clear(wprops_t *ps) {
    for (size_t i = 0; i < ps->n; i++) wprop_drop(&ps->v[i]);
    vec_free(ps);
}

static wprop_t *wprop_find(const wprops_t *ps, const char *name) {
    for (size_t i = 0; i < ps->n; i++)
        if (strcmp(ps->v[i].name, name) == 0) return &ps->v[i];
    return NULL;
}

static const json_t *wprop_get(const wprops_t *ps, const char *name) {
    const wprop_t *p = wprop_find(ps, name);
    return p ? p->val : NULL;
}

static void wprop_remove(wprops_t *ps, const char *name) {
    wprop_t *p = wprop_find(ps, name);
    if (!p) return;
    wprop_drop(p);
    size_t i = (size_t)(p - ps->v);
    memmove(p, p + 1, (ps->n - i - 1) * sizeof *p);
    ps->n--;
}

/* `name` static, `val` owned */
static void wprop_put(wprops_t *ps, const char *name, json_t *val) {
    wprop_t *p = wprop_find(ps, name);
    if (!p) {
        vec_push(ps, ((wprop_t){name, val, false, true}));
        return;
    }
    if (p->own_val) json_free((json_t *)p->val);
    p->val = val;
    p->own_val = true;
}

static void wprop_own(wprop_t *p) {
    if (!p->own_name) p->name = xstrdup(p->name);
    if (!p->own_val) p->val = json_clone(p->val);
    p->own_name = p->own_val = true;
}

static uint64_t mix(uint64_t h, uint64_t v) { return hash_wyhash(h, &v, sizeof v); }

/* equal for equal values; the order of an object's keys does not count */
static uint64_t json_hash(const json_t *j) {
    uint64_t h = (uint64_t)j->type;
    switch (j->type) {
    case JSON_NULL: break;
    case JSON_BOOL: h = mix(h, j->u.b); break;
    case JSON_NUMBER: {
        double d = j->u.num.d == 0 ? 0 : j->u.num.d; /* -0 */
        h = hash_wyhash(h, &d, sizeof d);
        break;
    }
    case JSON_STRING: h = hash_wyhash(h, j->u.str.s, j->u.str.len); break;
    case JSON_ARRAY:
        for (size_t i = 0; i < j->u.arr.n; i++) h = mix(h, json_hash(j->u.arr.items[i]));
        break;
    case JSON_OBJECT: {
        uint64_t sum = j->u.obj.n;
        for (size_t i = 0; i < j->u.obj.n; i++)
            sum += hash_wyhash(json_hash(j->u.obj.vals[i]), j->u.obj.keys[i], strlen(j->u.obj.keys[i]));
        h = mix(h, sum);
    }
    }
    return h;
}

static uint64_t wprops_hash(const wprops_t *ps) {
    uint64_t sum = ps->n;
    for (size_t i = 0; i < ps->n; i++) sum += hash_wyhash(json_hash(ps->v[i].val), ps->v[i].name, strlen(ps->v[i].name));
    return sum;
}

static void add_blob(strvec_t *out, const json_t *id) {
    if (json_is_str(id) && !strvec_contains(out, id->u.str.s)) strvec_push(out, id->u.str.s);
}

static void collect_blobs(const char *name, const json_t *val, strvec_t *out);

/* a node held in a prop (a hovercard) */
static void collect_node_blobs(const json_t *node, strvec_t *out, int depth) {
    if (!json_is_obj(node) || depth > 64) return;
    const char *name;
    json_t *val, *child;
    json_obj_foreach(json_get(node, "p"), i, name, val) collect_blobs(name, val, out);
    json_arr_foreach(json_get(node, "c"), i, child) collect_node_blobs(child, out, depth + 1);
}

/* the blobs a prop names: an image's `blob`, hovercards, decorations, marks and picker items */
static void collect_blobs(const char *name, const json_t *val, strvec_t *out) {
    if (strcmp(name, "blob") == 0 && json_is_str(val)) {
        add_blob(out, val);
    } else if (strcmp(name, "hovercard") == 0) {
        collect_node_blobs(val, out, 0);
    } else {
        json_t *item;
        json_arr_foreach(val, i, item) {
            if (!json_is_obj(item)) continue;
            add_blob(out, json_get(item, "blob"));
            add_blob(out, json_get(json_get(item, "mark"), "blob"));
            collect_node_blobs(json_get(item, "hovercard"), out, 0);
        }
    }
}

/* ---------- records ---------- */

static rec_t *rec_ref(rec_t *rec) {
    rec->refs++;
    return rec;
}

/* what refers to other records (or to itself, as the owner of what it hoists) went in release() */
static void rec_unref(rec_t *rec) {
    while (rec && --rec->refs == 0) {
        free(rec->id);
        free(rec->seg);
        vec_free(&rec->kids);
        wprops_clear(&rec->props);
        rec_t *owner = rec->owner;
        free(rec);
        rec = owner;
    }
}

static void hoists_clear(hoists_t *hs) {
    for (size_t i = 0; i < hs->n; i++) {
        free(hs->v[i].seg);
        rec_unref(hs->v[i].owner);
    }
    vec_free(hs);
}

static void structural_clear(rec_t *rec) {
    for (size_t i = 0; i < rec->structural.n; i++) {
        child_t *c = &rec->structural.v[i];
        if (c->kid) continue;
        free(c->hoist.seg);
        rec_unref(c->hoist.owner);
    }
    vec_free(&rec->structural);
}

static void hoists_push(hoists_t *hs, const hoist_t *h) {
    vec_push(hs, ((hoist_t){h->node, h->node_id, rec_ref(h->owner), xstrdup(h->seg)}));
}

static bool same_hoists(const hoists_t *a, const hoists_t *b) {
    if (a->n != b->n) return false;
    for (size_t i = 0; i < a->n; i++)
        if (a->v[i].node_id != b->v[i].node_id || a->v[i].owner != b->v[i].owner) return false;
    return true;
}

static void rec_set_owner(rec_t *rec, rec_t *owner) {
    if (rec->owner == owner) return;
    rec_t *old = rec->owner;
    rec->owner = rec_ref(owner);
    rec_unref(old);
}

/* a record's structural children: the hoisted ones, too */
static size_t structural_n(const rec_t *rec) { return rec->structural.n ? rec->structural.n : rec->kids.n; }

static rec_t *rec_of(const tsp_recon_t *r, const tui_node_t *n) { return tui_node_slot(n, &r->rec_slot); }

/* the node behind a record was disposed */
static void on_node_gone(void *val) {
    rec_t *rec = val;
    if (!rec->node) return;
    rec->node = NULL;
    rec->gone = true;
}

static void rec_bind(tsp_recon_t *r, rec_t *rec, tui_node_t *node) {
    rec->node = node;
    rec->gone = false;
    tui_node_set_slot(node, &r->rec_slot, rec, on_node_gone);
}

static void rec_unbind(tsp_recon_t *r, rec_t *rec) {
    tui_node_t *node = rec->node;
    rec->node = NULL;
    if (node && rec_of(r, node) == rec) tui_node_set_slot(node, &r->rec_slot, NULL, NULL);
}

static void canvas_forget(tsp_recon_t *r, rec_t *rec) {
    if (!rec->canvas_at) return;
    rec_t *last = vec_pop(&r->canvases);
    if (last != rec) {
        r->canvases.v[rec->canvas_at - 1] = last;
        last->canvas_at = rec->canvas_at;
    }
    rec->canvas_at = 0;
}

static void canvas_track(tsp_recon_t *r, rec_t *rec) {
    if (rec->canvas_at || !tui_node_canvas_of(rec->node)) return;
    vec_push(&r->canvases, rec);
    rec->canvas_at = r->canvases.n;
}

static void anchor_forget(tsp_recon_t *r, const rec_t *rec) {
    for (size_t i = 0; i < r->anchors.n; i++) {
        if (r->anchors.v[i].rec != rec) continue;
        json_free(r->anchors.v[i].ref);
        free(r->anchors.v[i].hit);
        memmove(&r->anchors.v[i], &r->anchors.v[i + 1], (r->anchors.n - i - 1) * sizeof *r->anchors.v);
        r->anchors.n--;
        return;
    }
}

/* Forget a deleted record and its subtree (children moved elsewhere stay). The memory lives until flush_dead(). */
static void release(tsp_recon_t *r, rec_t *rec, hmap_t *gone) {
    if (rec->released) return;
    rec->released = true;
    if (gone) free(hmap_put(gone, rec->id, NULL));
    anchor_forget(r, rec);
    canvas_forget(r, rec);
    if (hmap_get(&r->by_id, rec->id) == rec) hmap_del(&r->by_id, rec->id);
    rec_unbind(r, rec);
    for (size_t i = 0; i < rec->kids.n; i++)
        if (rec->kids.v[i]->parent == rec) release(r, rec->kids.v[i], gone);
    structural_clear(rec);
    hoists_clear(&rec->hoists);
    vec_push(&r->dead, rec);
}

static void flush_dead(tsp_recon_t *r) {
    for (size_t i = 0; i < r->dead.n; i++) rec_unref(r->dead.v[i]);
    r->dead.n = 0;
}

static void mark_dirty(rec_t *rec) {
    rec->force = true;
    for (rec_t *p = rec->parent; p; p = p->parent) p->force_below = true;
}

/* ---------- the tree as a record sees it ---------- */

static int region_of(const tsp_recon_t *r, const rec_t *rec) {
    for (int i = 0; i < TUI_REGIONS; i++)
        if (r->regions[i] == rec) return i;
    return -1;
}

static bool view_same(const tsp_recon_t *r, int region, const tsp_view_t *v) {
    return r->seen[region].node_id == tui_node_id(v->node) && r->seen[region].from == v->from && r->seen[region].to == v->to;
}

/* what a record's children come from */
static tsp_view_t source_of(const tsp_recon_t *r, const rec_t *rec) {
    int region = region_of(r, rec);
    if (region < 0) return (tsp_view_t){rec->node, 0, SIZE_MAX, NULL};
    tsp_view_t views[TUI_REGIONS];
    r->env.views(r->env.ud, views);
    return views[region];
}

static size_t source_n(const tsp_view_t *v) {
    size_t n = v->node ? tui_node_count(v->node) : 0, to = MIN(v->to, n);
    return to > v->from ? to - v->from : 0;
}

static tui_node_t *source_at(const tsp_view_t *v, size_t i) {
    tui_node_t *n = tui_node_at(v->node, v->from + i);
    return v->map ? v->map(n) : n;
}

static bool is_evicted(const tsp_recon_t *r, const tui_node_t *n) {
    return r->evicted && (uintptr_t)tui_node_slot(n, &r->evicted_slot) == (uintptr_t)r->epoch;
}

/* Whether `n` is drawn in layer wherever it is declared. A picker sized to the screen is its program's content and stays. */
static bool hoisted_kind(const tui_node_t *n) {
    const char *kind = tui_node_kind(n);
    if (strcmp(kind, "overlay") == 0) return true;
    return strcmp(kind, "picker") == 0 && !str_eq(json_get_str(tui_node_props(n), "size"), "screen");
}

bool tui_native_floats(const tui_node_t *n) {
    if (hoisted_kind(n)) return true;
    size_t count = tui_node_count(n);
    for (size_t i = 0; i < count; i++)
        if (!tui_native_floats(tui_node_at(n, i))) return false;
    return count > 0;
}

static const char *wire_kind(const tui_node_t *n) { return tui_node_canvas_of(n) ? "rows" : tui_node_kind(n); }

static char *escape_segment(const char *s) {
    if (!s[strcspn(s, "%/~^")]) return xstrdup(s);
    sb_t b = SB_INIT;
    for (; *s; s++) {
        if (strchr("%/~^", *s)) sb_appendf(&b, "%%%02X", (unsigned char)*s);
        else sb_putc(&b, *s);
    }
    return sb_detach(&b);
}

/* a child to place under a wire parent */
typedef struct {
    tui_node_t *node;
    rec_t *owner; /* structural parent (the wire parent unless hoisted) */
    char *seg;    /* its keypath segment: escaped key or index, `^` before it when hoisted */
    bool floats;  /* leaves for layer: a hoist to note, not a child */
} placement_t;
typedef VEC(placement_t) placements_t;

static void placements_free(placements_t *ps) {
    for (size_t i = 0; i < ps->n; i++) free(ps->v[i].seg);
    vec_free(ps);
}

/* the placements a record's children are now, from its child `start` on */
static placements_t placements_of(const tsp_recon_t *r, rec_t *rec, const tsp_view_t *src, size_t start) {
    placements_t out = {0};
    if (rec == r->regions[TUI_REGION_LAYER])
        for (size_t i = 0; i < r->layer_hoists.n; i++) {
            const hoist_t *h = &r->layer_hoists.v[i];
            vec_push(&out, ((placement_t){h->node, h->owner, xasprintf("^%s", h->seg), false}));
        }
    for (size_t i = start, n = source_n(src); i < n; i++) {
        tui_node_t *node = source_at(src, i);
        if (is_evicted(r, node)) continue;
        const char *key = tui_node_key(node);
        vec_push(&out, ((placement_t){node, rec, key ? escape_segment(key) : xasprintf("%zu", i),
                                      rec->hoisting && hoisted_kind(node)}));
    }
    return out;
}

/* whether `rec`'s children are still the nodes it was described with, in order */
static bool same_children(const tsp_recon_t *r, const rec_t *rec, const tsp_view_t *src) {
    size_t at = 0, count = structural_n(rec);
    for (size_t i = 0, n = source_n(src); i < n; i++) {
        const tui_node_t *node = source_at(src, i);
        if (is_evicted(r, node)) continue;
        if (at >= count) return false;
        const rec_t *kid = rec->structural.n ? rec->structural.v[at].kid : rec->kids.v[at];
        if (kid ? kid->node != node || kid->parent != rec || kid->detached
                : rec->structural.v[at].hoist.node_id != tui_node_id(node))
            return false;
        if (!kid != (rec->hoisting && hoisted_kind(node))) return false;
        at++;
    }
    return at == count;
}

/* ---------- describing ---------- */

static const char *live_id(const rec_t *rec) {
    /* a record under a subtree leaving this frame is on its way out too */
    for (const rec_t *p = rec; p; p = p->parent)
        if (p->released || p->detached) return NULL;
    return rec ? rec->id : NULL;
}

static rec_t *rec_by_node_id(const tsp_recon_t *r, anchor_t *a, uint64_t node_id) {
    rec_t *rec = a->hit ? hmap_get(&r->by_id, a->hit) : NULL;
    if (rec && rec->node && tui_node_id(rec->node) == node_id) return rec;
    hmap_foreach(&r->by_id, it) {
        rec = it->val;
        if (!rec->node || tui_node_id(rec->node) != node_id) continue;
        free(a->hit);
        a->hit = xstrdup(rec->id);
        return rec;
    }
    return NULL;
}

/* Resolve a keypath through the owner's structural children, never guessing a collision suffix or a moved id. */
static rec_t *rec_by_path(const tsp_recon_t *r, rec_t *owner, const char *path) {
    rec_t *target = owner;
    strvec_t segs = str_split(path, "/");
    for (size_t s = 0; s < segs.n && target; s++) {
        tsp_view_t src = source_of(r, target);
        rec_t *found = NULL;
        for (size_t i = 0, n = source_n(&src); i < n; i++) {
            tui_node_t *node = source_at(&src, i);
            const char *key = tui_node_key(node);
            char *seg = key ? escape_segment(key) : xasprintf("%zu", i);
            bool hit = strcmp(seg, segs.v[s]) == 0;
            free(seg);
            if (!hit) continue;
            found = rec_of(r, node);
            break;
        }
        target = found && found->owner == target ? found : NULL;
    }
    strvec_free(&segs);
    /* a layer may also name an already qualified wire id in another region */
    return target ? target : hmap_get(&r->by_id, path);
}

/* the anchor as sent, NULL until its target is placed */
static json_t *resolve_anchor(const tsp_recon_t *r, anchor_t *a) {
    const json_t *caret = json_get(a->ref, "caret"), *named = caret ? caret : json_get(a->ref, "node");
    rec_t *rec = json_is_str(named)   ? rec_by_path(r, a->rec->owner, named->u.str.s)
                 : json_is_num(named) ? rec_by_node_id(r, a, (uint64_t)json_d2i(named->u.num.d))
                                      : NULL;
    const char *id = rec && rec->node ? live_id(rec) : NULL;
    if (!id) return NULL;
    json_t *out = json_obj();
    json_set_str(out, caret ? "caret" : "node", id);
    /* only the keypath resolves: a picker's `query` range goes out as given */
    const char *more = caret ? "query" : "side";
    const json_t *val = json_get(a->ref, more);
    if (json_truthy(val)) json_set(out, more, json_clone(val));
    return out;
}

static anchor_t *anchor_note(tsp_recon_t *r, rec_t *rec, const json_t *ref) {
    anchor_t *a = NULL;
    for (size_t i = 0; i < r->anchors.n && !a; i++)
        if (r->anchors.v[i].rec == rec) a = &r->anchors.v[i];
    if (!a) {
        vec_push(&r->anchors, ((anchor_t){rec, NULL, NULL}));
        a = &vec_last(&r->anchors);
    }
    json_free(a->ref);
    a->ref = json_clone(ref);
    return a;
}

static const rec_t *kid_keyed(const rec_t *rec, const char *key) {
    for (size_t i = 0; i < rec->kids.n; i++)
        if (rec->kids.v[i]->node && str_eq(tui_node_key(rec->kids.v[i]->node), key)) return rec->kids.v[i];
    return NULL;
}

static bool is_filling(const tsp_recon_t *r, const tui_node_t *n) { return tui_node_slot(n, &r->filling_slot) != NULL; }

/* A node's props as sent: canvas rows, a list's selection, a fold's `head` and an overlay's `end` as wire ids, anchors
 * resolved, icons split off. Borrows from the node where it can. */
static wprops_t wire_props(tsp_recon_t *r, rec_t *rec) {
    tui_node_t *node = rec->node;
    const char *kind = rec->kind, *name;
    json_t *val;
    wprops_t out = {0};
    const json_t *raw = tui_node_props(node);
    bool overlay = strcmp(kind, "overlay") == 0, md = strcmp(kind, "md") == 0;
    json_obj_foreach(raw, i, name, val) {
        /* a null has nothing to say; terminal-only facts, an overlay's page declaration, and an `md`'s link schemes (omc
         * routes none itself) and note that its text is final never travel */
        if (json_is_null(val) || strcmp(name, "term") == 0) continue;
        if (overlay && strcmp(name, "page") == 0) continue;
        if (md && (strcmp(name, "links") == 0 || strcmp(name, "prepared") == 0)) continue;
        vec_push(&out, ((wprop_t){name, val, false, false}));
    }
    const tui_canvas_t *canvas = tui_node_canvas_of(node);
    if (canvas) {
        int cols = MAX(1, r->env.cols(r->env.ud));
        cols = (int)MAX(1, MIN(cols, json_get_int(raw, "cols", cols)));
        strvec_t rows = {0};
        canvas->paint(node, cols, &rows, canvas->ud);
        json_t *lines = json_arr();
        for (size_t i = 0; i < rows.n; i++) json_push(lines, json_str_own(rows.v[i]));
        vec_free(&rows);
        wprop_put(&out, "cols", json_int(cols));
        wprop_put(&out, "lines", lines);
        return out;
    }
    if (md && json_get_bool(raw, "stream", false) && !json_get_bool(raw, "prepared", false)) {
        /* a terminal lays out every row it gets: hold the table row being written, close an open link or math span */
        const json_t *text = json_get(raw, "text");
        if (json_is_str(text)) {
            size_t held = tui_md_hold_table_row(text->u.str.s, text->u.str.len), n;
            char *closed = tui_md_speculative(text->u.str.s, held, &n);
            if (closed) wprop_put(&out, "text", json_strn(closed, n));
            else if (held < text->u.str.len) wprop_put(&out, "text", json_strn(text->u.str.s, held));
            free(closed);
        }
    }
    if (strcmp(kind, "editor") == 0 || strcmp(kind, "input") == 0) {
        int64_t at = tui_field_anchor(node); /* selected with raw keys */
        if (at >= 0) wprop_put(&out, "anchor", json_int(at));
    }
    const rec_t *kid;
    if (overlay && !wprop_find(&out, "end") && (kid = kid_keyed(rec, "end"))) wprop_put(&out, "end", json_str(kid->id));
    if (overlay || strcmp(kind, "picker") == 0) {
        const json_t *ref = wprop_get(&out, "anchor");
        if (json_is_obj(ref)) {
            json_t *anchor = resolve_anchor(r, anchor_note(r, rec, ref));
            if (anchor) wprop_put(&out, "anchor", anchor);
            else wprop_remove(&out, "anchor");
        } else {
            anchor_forget(r, rec);
            if (overlay && is_filling(r, node)) wprop_put(&out, "size", json_str("full"));
        }
    }
    if (strcmp(kind, "list") == 0 && json_is_str(wprop_get(&out, "selected"))) {
        const char *selected = wprop_get(&out, "selected")->u.str.s;
        kid = kid_keyed(rec, selected);
        for (size_t i = 0; !kid && i < tui_node_count(node); i++) {
            char index[24];
            snprintf(index, sizeof index, "%zu", i);
            if (strcmp(index, selected) == 0) kid = rec_of(r, tui_node_at(node, i));
        }
        if (kid && kid->parent == rec) wprop_put(&out, "selected", json_str(kid->id));
        else wprop_remove(&out, "selected");
    }
    if ((strcmp(kind, "card") == 0 || strcmp(kind, "section") == 0) && !wprop_find(&out, "head") &&
        (kid = kid_keyed(rec, "head")))
        wprop_put(&out, "head", json_str(kid->id));
    /* a plain label holding an icon becomes spans */
    if (strcmp(kind, "text") == 0 || strcmp(kind, "shimmer") == 0) {
        json_t *spans = tsp_icon_text(json_is_str(wprop_get(&out, "text")) ? wprop_get(&out, "text") : NULL);
        if (spans) {
            wprop_remove(&out, "text");
            wprop_put(&out, "spans", spans);
        }
    }
    for (size_t i = 0; i < out.n; i++) {
        json_t *norm = tsp_icon_prop(kind, out.v[i].name, out.v[i].val);
        if (norm) wprop_put(&out, out.v[i].name, norm);
    }
    return out;
}

/* recompute a record's hoisted descendants */
static void gather_hoists(rec_t *rec) {
    hoists_t out = {0};
    for (size_t i = 0, n = structural_n(rec); i < n; i++) {
        const rec_t *kid = rec->structural.n ? rec->structural.v[i].kid : rec->kids.v[i];
        if (!kid) hoists_push(&out, &rec->structural.v[i].hoist);
        else for (size_t h = 0; h < kid->hoists.n; h++) hoists_push(&out, &kid->hoists.v[h]);
    }
    hoists_t old = rec->hoists;
    if (!same_hoists(&out, &old)) rec->hoists_rev++;
    rec->hoists = out;
    hoists_clear(&old);
}

static void note_removed(tsp_recon_t *r, rec_t *rec) {
    rec->detached = true;
    vec_push(&r->removed, rec);
}

static rec_t *rec_new(const char *id, const char *seg, const char *kind) {
    rec_t *rec = xcalloc(1, sizeof *rec);
    rec->refs = 1;
    rec->id = xstrdup(id);
    rec->seg = xstrdup(seg);
    rec->kind = kind;
    rec->index = -1;
    return rec;
}

static bool is_text_kind(const char *kind) {
    static const char *const KINDS[] = {"text", "md", "code", "ansi", "math", "editor", "input", "shimmer", "doc"};
    for (size_t i = 0; i < ARRAY_LEN(KINDS); i++)
        if (strcmp(KINDS[i], kind) == 0) return true;
    return false;
}

static bool names_children(const char *kind) {
    return strcmp(kind, "list") == 0 || strcmp(kind, "card") == 0 || strcmp(kind, "section") == 0 || strcmp(kind, "overlay") == 0;
}

static rec_t *create(tsp_recon_t *r, const placement_t *p, rec_t *parent) {
    char *id = xasprintf("%s/%s", p->owner->id, p->seg);
    if (hmap_has(&r->by_id, id)) {
        char *base = id;
        id = NULL;
        for (int n = 1; !id; n++) {
            id = xasprintf("%s~%d", base, n);
            if (hmap_has(&r->by_id, id)) {
                free(id);
                id = NULL;
            }
        }
        free(base);
    }
    /* a node still described elsewhere (moved into a new subtree) gets a fresh record; the old one is deleted */
    rec_t *previous = rec_of(r, p->node);
    if (previous) {
        if (previous->placed != r->frame && !previous->detached) note_removed(r, previous);
        rec_unbind(r, previous);
    }
    rec_t *rec = rec_new(id, p->seg, wire_kind(p->node));
    free(id);
    rec->owner = rec_ref(p->owner);
    rec->parent = parent;
    rec->hoisting = parent->hoisting && p->owner == parent;
    rec->textual = is_text_kind(rec->kind);
    rec->child_refs = names_children(rec->kind);
    rec->placed = r->frame;
    hmap_put(&r->by_id, rec->id, rec);
    rec_bind(r, rec, p->node);
    return rec;
}

static void push_child(rec_t *rec, const placement_t *p, rec_t *kid) {
    child_t c = {kid, {0}};
    if (!kid) c.hoist = (hoist_t){p->node, tui_node_id(p->node), rec_ref(p->owner), xstrdup(p->seg)};
    vec_push(&rec->structural, c);
}

/* Set up the records of a new subtree. `settling`: it belongs to a main block that settles as it is described, so nothing
 * in it is kept for diffing. */
static void build(tsp_recon_t *r, rec_t *rec, bool settling) {
    tui_node_t *node = rec->node;
    settling = settling || (rec->parent == r->regions[TUI_REGION_MAIN] && tui_node_settled(node));
    rec->live = !settling;
    rec->rev = tui_node_rev(node);
    rec->tree_rev = tui_node_tree_rev(node);
    rec->force = rec->force_below = false;
    vec_free(&rec->kids);
    structural_clear(rec);
    tsp_view_t src = source_of(r, rec);
    placements_t places = placements_of(r, rec, &src, 0);
    bool mixed = false;
    for (size_t i = 0; i < places.n; i++) mixed |= places.v[i].floats;
    for (size_t i = 0; i < places.n; i++) {
        const placement_t *p = &places.v[i];
        rec_t *kid = NULL;
        if (!p->floats) {
            kid = create(r, p, rec);
            kid->index = (ssize_t)rec->kids.n;
            vec_push(&rec->kids, kid);
        }
        if (mixed) push_child(rec, p, kid);
        if (kid) build(r, kid, settling);
    }
    placements_free(&places);
    if (rec->hoisting) gather_hoists(rec);
    wprops_clear(&rec->props);
    rec->props = wire_props(r, rec);
    for (size_t i = 0; i < rec->props.n; i++) {
        collect_blobs(rec->props.v[i].name, rec->props.v[i].val, r->blobs);
        if (rec->live) wprop_own(&rec->props.v[i]);
    }
    if (rec->live) canvas_track(r, rec);
    tui_reveal_t reveal = tui_node_reveal(node);
    rec->has_reveal = reveal.at != TUI_REVEAL_NONE && reveal.n != 0;
    rec->reveal_n = reveal.n;
    static const char *const AT[] = {NULL, "start", "end", "nearest"};
    if (reveal.at != TUI_REVEAL_NONE && reveal.n == 0) push_word(&r->late, TSP_OP_REVEAL, rec->id, AT[reveal.at]);
    tui_scroll_req_t scroll = tui_node_scroll(node);
    rec->scroll_n = scroll.by ? scroll.n : 0;
}

static void write_node(sb_t *b, const rec_t *rec) {
    sb_append(b, "{\"id\":");
    quote(b, rec->id);
    sb_append(b, ",\"k\":");
    quote(b, rec->kind);
    for (size_t i = 0; i < rec->props.n; i++) {
        sb_append(b, i ? "," : ",\"p\":{");
        quote(b, rec->props.v[i].name);
        sb_putc(b, ':');
        json_dump_js_sb(b, rec->props.v[i].val);
    }
    if (rec->props.n) sb_putc(b, '}');
    for (size_t i = 0; i < rec->kids.n; i++) {
        sb_append(b, i ? "," : ",\"c\":[");
        write_node(b, rec->kids.v[i]);
    }
    if (rec->kids.n) sb_putc(b, ']');
    sb_putc(b, '}');
}

static void drop_props(tsp_recon_t *r, rec_t *rec) {
    canvas_forget(r, rec);
    rec->live = false;
    rec->sent = wprops_hash(&rec->props);
    rec->has_sent = true;
    wprops_clear(&rec->props);
    rec->force = rec->force_below = false;
    for (size_t i = 0; i < rec->kids.n; i++) drop_props(r, rec->kids.v[i]);
}

/* send `settle` and keep only fingerprints of the block */
static void settle(tsp_recon_t *r, rec_t *rec) {
    rec->settled = true;
    if (r->env.feature(r->env.ud, "settle")) vec_push(&r->settles, rec);
    drop_props(r, rec);
}

/* describe a new record and its subtree as a wire node, settling it when it is final */
static void describe(tsp_recon_t *r, rec_t *rec, sb_t *out) {
    build(r, rec, false);
    write_node(out, rec);
    if (!rec->live) settle(r, rec);
}

/* ---------- diffing ---------- */

/* a block described again against its old records, whose root alone was reused in place */
static bool same_description(uint64_t sent, rec_t *const *kids, size_t n, const rec_t *rec) {
    if (!rec->has_sent || sent != rec->sent || n != rec->kids.n) return false;
    for (size_t i = 0; i < n; i++) {
        const rec_t *a = kids[i], *b = rec->kids.v[i];
        if (strcmp(a->id, b->id) != 0 || strcmp(a->kind, b->kind) != 0 || !a->has_sent) return false;
        if (!same_description(a->sent, a->kids.v, a->kids.n, b)) return false;
    }
    return true;
}

/* whether the field that has the terminal's focus is in `rec` */
static bool holds_focus(const tsp_recon_t *r, const rec_t *rec) {
    const rec_t *f = r->sent_focus ? hmap_get(&r->by_id, r->sent_focus) : NULL;
    while (f && f != rec) f = f->parent;
    return f != NULL;
}

/* Describe a settled main block again under its id: its props were dropped. */
static void republish(tsp_recon_t *r, rec_t *rec, const char *before) {
    bool focused = holds_focus(r, rec);
    for (size_t i = 0; i < rec->kids.n; i++)
        if (rec->kids.v[i]->parent == rec) release(r, rec->kids.v[i], NULL);
    bool held = rec->has_sent, same_node = rec->rev != 0;
    uint64_t held_sent = rec->sent;
    size_t held_n = rec->kids.n, late = r->late.n;
    rec_t **held_kids = rec->kids.v;
    rec->kids.v = NULL;
    rec->kids.n = rec->kids.cap = 0;
    rec->settled = rec->has_sent = false;
    sb_t wire = SB_INIT;
    describe(r, rec, &wire);
    if (held && same_description(held_sent, held_kids, held_n, rec)) {
        /* settled again exactly as the terminal holds it: nothing to send, nor a reveal it had before */
        if (r->settles.n && vec_last(&r->settles) == rec) r->settles.n--;
        while (same_node && r->late.n > late) tsp_op_free(&vec_pop(&r->late));
        sb_free(&wire);
    } else {
        push_op(r->ops, TSP_OP_DEL, rec->id, NULL);
        push_placed(r->ops, TSP_OP_ADD, rec->id, rec->parent->id, before, &wire);
        if (focused) { /* it went with the delete */
            free(r->sent_focus);
            r->sent_focus = NULL;
        }
    }
    free(held_kids);
}

/* point an existing record at the node that replaced its retired one */
static void rebind(tsp_recon_t *r, rec_t *rec, tui_node_t *node) {
    canvas_forget(r, rec);
    rec_bind(r, rec, node);
    rec->rev = rec->tree_rev = 0;
    /* it reveals or scrolls when its request differs from the one this record last had: a node rebuilt with the same request
     * leaves the scroll alone */
    rec->force = rec->force_below = true;
    rec->detached = false;
    if (rec->live) canvas_track(r, rec);
}

/* diff a node's props, text, reveal and scroll against what was sent */
static void update_node(tsp_recon_t *r, rec_t *rec) {
    wprops_t next = wire_props(r, rec), prev = rec->props;
    const wprop_t *text_was = rec->textual ? wprop_find(&prev, "text") : NULL;
    const json_t *text_is = rec->textual ? wprop_get(&next, "text") : NULL;
    tsp_ops_t text = {0}; /* goes after the `set` */
    if (text_was || text_is) {
        const json_t *a = text_was && json_is_str(text_was->val) ? text_was->val : NULL, *b = json_is_str(text_is) ? text_is : NULL;
        const char *as = a ? a->u.str.s : "", *bs = b ? b->u.str.s : "";
        size_t an = a ? a->u.str.len : 0, bn = b ? b->u.str.len : 0;
        if (an != bn || memcmp(as, bs, an) != 0) text_op(&text, rec, as, an, bs, bn);
    }
    sb_t set = SB_INIT;
    int changed = 0;
    bool cols_only = tui_node_canvas_of(rec->node) != NULL;
    for (size_t i = 0; i < next.n; i++) {
        wprop_t *p = &next.v[i], *was = wprop_find(&prev, p->name);
        bool is_text = rec->textual && strcmp(p->name, "text") == 0;
        if (was && json_equal(was->val, p->val)) {
            wprop_drop(p); /* the copy at hand serves on */
            *p = *was;
            was->own_name = was->own_val = false;
            continue;
        }
        if (!is_text) {
            sb_append(&set, changed++ ? "," : "{");
            quote(&set, p->name);
            sb_putc(&set, ':');
            json_dump_js_sb(&set, p->val);
            collect_blobs(p->name, p->val, r->blobs);
            cols_only = cols_only && strcmp(p->name, "cols") == 0;
        }
        wprop_own(p);
    }
    for (size_t i = 0; i < prev.n; i++) {
        const char *name = prev.v[i].name;
        if ((rec->textual && strcmp(name, "text") == 0) || wprop_find(&next, name)) continue;
        sb_append(&set, changed++ ? "," : "{");
        quote(&set, name);
        sb_append(&set, ":null");
        cols_only = false;
    }
    if (changed && cols_only) {
        /* the same rows at another width are no change */
        wprop_put(&next, "cols", json_clone(wprop_get(&prev, "cols")));
        sb_free(&set);
    } else if (changed) {
        sb_putc(&set, '}');
        push_op(r->ops, TSP_OP_SET, rec->id, &set);
    }
    for (size_t i = 0; i < text.n; i++) vec_push(r->ops, text.v[i]);
    vec_free(&text);
    wprops_clear(&prev);
    rec->props = next;

    static const char *const AT[] = {NULL, "start", "end", "nearest"};
    tui_reveal_t reveal = tui_node_reveal(rec->node);
    if (reveal.at != TUI_REVEAL_NONE && reveal.n != 0 && (!rec->has_reveal || reveal.n != rec->reveal_n)) {
        rec->has_reveal = true;
        rec->reveal_n = reveal.n;
        push_word(&r->late, TSP_OP_REVEAL, rec->id, AT[reveal.at]);
    }
    tui_scroll_req_t scroll = tui_node_scroll(rec->node);
    if (scroll.by && scroll.n != rec->scroll_n) {
        int64_t steps = scroll.n > rec->scroll_n ? MIN(MAX_SCROLL_STEPS, scroll.n - rec->scroll_n) : 0;
        rec->scroll_n = scroll.n;
        if (r->env.feature(r->env.ud, "scroll"))
            for (int64_t i = 0; i < steps; i++) push_word(&r->late, TSP_OP_SCROLL, rec->id, scroll.by);
    }
}

/* marks in `keep` a longest increasing subsequence of `v` (entries below 0 are skipped) */
static void longest_increasing(const ssize_t *v, size_t n, bool *keep) {
    /* children kept in order (an append, an edit in place): every kept one stays put */
    ssize_t last = -1;
    bool sorted = true;
    for (size_t i = 0; i < n && sorted; i++) {
        if (v[i] < 0) continue;
        sorted = v[i] >= last;
        last = v[i];
    }
    for (size_t i = 0; i < n; i++) keep[i] = sorted && v[i] >= 0;
    if (sorted) return;
    ssize_t *tails = xmalloc(n * sizeof *tails), *prev = xmalloc(n * sizeof *prev);
    size_t len = 0;
    for (size_t i = 0; i < n; i++) {
        prev[i] = -1;
        if (v[i] < 0) continue;
        size_t lo = 0, hi = len;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (v[tails[mid]] < v[i]) lo = mid + 1;
            else hi = mid;
        }
        if (lo > 0) prev[i] = tails[lo - 1];
        tails[lo] = (ssize_t)i;
        if (lo == len) len++;
    }
    for (ssize_t i = len ? tails[len - 1] : -1; i >= 0; i = prev[i]) keep[i] = true;
    free(tails);
    free(prev);
}

/* A record moved between a region and a hoisted node: the overlays in it are hoisted now, or no longer. (omp's records keep
 * what they were born with, and its overlays then stay where they should not.) */
static void rehoist(rec_t *rec, bool hoisting) {
    rec->hoisting = hoisting;
    rec->force_below = true;
    if (rec->structural.n) rec->force = true;
    for (size_t i = 0; i < rec->kids.n; i++) {
        rec_t *kid = rec->kids.v[i];
        if (kid->node && hoisted_kind(kid->node)) rec->force = true;
        else if (kid->parent == rec) rehoist(kid, hoisting);
    }
    if (!hoisting && rec->hoists.n) {
        hoists_clear(&rec->hoists);
        rec->hoists_rev++;
    }
}

static char *vacancy(const char *kind, const rec_t *owner, const char *seg) { return xasprintf("%s|%s/%s", kind, owner->id, seg); }

/* reconcile a record's wire children with its node's current children */
static void update_children(tsp_recon_t *r, rec_t *rec, const tsp_view_t *src) {
    bool renewing = rec == r->regions[TUI_REGION_MAIN] && r->renewing;
    if (renewing) r->renewing = false;
    /* The children kept at the front (a transcript grown at its end) need no placing: only the rest is reconciled. Not past
     * a hoisted child, which `structural` holds apart from the kids. */
    size_t start = 0, from = 0, count = source_n(src);
    if (!renewing && rec != r->regions[TUI_REGION_LAYER] && !rec->structural.n) {
        while (start < count && from < rec->kids.n) {
            const tui_node_t *node = source_at(src, start);
            const rec_t *kid = rec->kids.v[from];
            bool floats = rec->hoisting && hoisted_kind(node);
            if (kid->node == node && kid->parent == rec && !kid->detached && kid->placed != r->frame && !floats) from++;
            else if (!is_evicted(r, node)) break;
            start++;
        }
    }
    placements_t places = placements_of(r, rec, src, start);
    bool mixed = false;
    for (size_t i = 0; i < places.n; i++) mixed |= places.v[i].floats;
    if (from > 0 && mixed) {
        from = 0;
        placements_free(&places);
        places = placements_of(r, rec, src, 0);
    }
    size_t old_n = rec->kids.n - from, next_n = 0;
    rec_t **old = rec->kids.v + from;
    /* old children that a node replacing them may take over (their node is gone); none in a renewed main, whose nodes belong
     * to another document */
    hmap_t vacant;
    hmap_init(&vacant);
    for (size_t i = 0; i < old_n && !renewing; i++) {
        if (!old[i]->gone || old[i]->parent != rec || old[i]->detached) continue;
        char *key = vacancy(old[i]->kind, old[i]->owner, old[i]->seg);
        hmap_put(&vacant, key, old[i]);
        free(key);
    }
    rec_t **next = xmalloc((places.n + 1) * sizeof *next);
    structural_clear(rec);
    for (size_t i = 0; i < places.n; i++) {
        placement_t *p = &places.v[i];
        if (p->floats) {
            push_child(rec, p, NULL);
            continue;
        }
        rec_t *kid = rec_of(r, p->node);
        /* What moves out of a settled block lost its props with it: it is described as it is now, by a new record. (omp keeps
         * the id for that, and then deletes twice what leaves together with its parent.) */
        if (kid && (kid->placed == r->frame || (!kid->live && kid->parent != rec))) kid = NULL;
        if (!kid && vacant.n) {
            char *key = vacancy(wire_kind(p->node), p->owner, p->seg);
            kid = hmap_del(&vacant, key);
            free(key);
            if (kid) {
                rebind(r, kid, p->node);
                rec->force_below = true;
            }
        }
        if (kid) {
            rec_set_owner(kid, p->owner);
            kid->detached = false;
            bool hoisting = rec->hoisting && p->owner == rec;
            if (kid->hoisting != hoisting) {
                rehoist(kid, hoisting);
                rec->force_below = true;
            }
            if (strcmp(kid->seg, p->seg) != 0) {
                free(kid->seg);
                kid->seg = p->seg;
                p->seg = NULL;
            }
        } else {
            kid = create(r, p, rec);
        }
        kid->placed = r->frame;
        next[next_n++] = kid;
        if (mixed) push_child(rec, p, kid);
    }
    hmap_free(&vacant, NULL);
    /* old children not placed again leave (their delete waits for the frame's end) */
    for (size_t i = 0; i < old_n; i++)
        if (old[i]->parent == rec && old[i]->placed != r->frame && !old[i]->detached) note_removed(r, old[i]);
    /* keep the longest run of children already in order; place the rest right to left, so that each `before` sibling already
     * sits where it ends up */
    ssize_t *order = xmalloc((next_n + 1) * sizeof *order);
    bool *stable = xmalloc((next_n + 1) * sizeof *stable);
    for (size_t i = 0; i < next_n; i++) {
        ssize_t index = next[i]->index - (ssize_t)from;
        bool here = index >= 0 && (size_t)index < old_n && next[i]->parent == rec && old[index] == next[i];
        order[i] = here ? index : -1;
    }
    longest_increasing(order, next_n, stable);
    const char *before = NULL;
    for (size_t i = next_n; i-- > 0;) {
        rec_t *kid = next[i];
        bool fresh = kid->index < 0;
        kid->index = (ssize_t)(from + i);
        if (fresh) {
            sb_t wire = SB_INIT;
            describe(r, kid, &wire);
            push_placed(r->ops, TSP_OP_ADD, kid->id, rec->id, before, &wire);
        } else if (!stable[i]) {
            kid->parent = rec;
            push_placed(r->ops, TSP_OP_MOVE, kid->id, rec->id, before, NULL);
            /* a move clears the terminal's settle hint, and an unsettled block stops eviction at its place */
            if (kid->settled && r->env.feature(r->env.ud, "settle")) vec_push(&r->settles, kid);
        }
        before = kid->id;
    }
    free(order);
    free(stable);
    rec->kids.n = from;
    for (size_t i = 0; i < next_n; i++) vec_push(&rec->kids, next[i]);
    free(next);
    placements_free(&places);
}

static void visit(tsp_recon_t *r, rec_t *rec, const char *next);

/* Whether a kid's node, or something below it, is not as last described. Settling moves the revisions above a node only. */
static bool kid_changed(const rec_t *kid, bool settles) {
    if (kid->force || kid->force_below) return true;
    return kid->node && (tui_node_tree_rev(kid->node) != kid->tree_rev || (settles && !kid->settled && tui_node_settled(kid->node)));
}

/* Visits the kids that changed; true when their hoisted descendants did. `*renamed`: one of them itself changed, so its key
 * may have. */
static bool visit_kids(tsp_recon_t *r, rec_t *rec, bool *renamed) {
    bool restructured = false, settles = rec == r->regions[TUI_REGION_MAIN];
    for (size_t i = 0; i < rec->kids.n; i++) {
        rec_t *kid = rec->kids.v[i];
        if (!kid_changed(kid, settles)) continue;
        if (kid->node && tui_node_rev(kid->node) != kid->rev) *renamed = true;
        uint64_t hoists = kid->hoists_rev;
        visit(r, kid, i + 1 < rec->kids.n ? rec->kids.v[i + 1]->id : NULL);
        restructured |= kid->hoists_rev != hoists;
    }
    return restructured;
}

static void visit(tsp_recon_t *r, rec_t *rec, const char *next) {
    if (rec->settled) {
        republish(r, rec, next);
        return;
    }
    tui_node_t *node = rec->node;
    if (!node) return;
    bool self = rec->force || tui_node_rev(node) != rec->rev, below = rec->force_below || tui_node_tree_rev(node) != rec->tree_rev;
    /* before anything is painted: what a painter changes is seen by the next frame */
    rec->rev = tui_node_rev(node);
    rec->tree_rev = tui_node_tree_rev(node);
    rec->force = rec->force_below = false;
    /* hoisted descendants change only with this record's children or within a visited child */
    bool restructured = false;
    if (self) {
        tsp_view_t src = source_of(r, rec);
        if (!same_children(r, rec, &src)) {
            update_children(r, rec, &src);
            restructured = true;
            below = true;
        }
        update_node(r, rec);
    }
    if (below) {
        bool renamed = false;
        rec->force_below = false;
        restructured |= visit_kids(r, rec, &renamed);
        if (renamed && rec->child_refs) update_node(r, rec);
    }
    if (rec->hoisting && restructured) gather_hoists(rec);
    if (rec->parent == r->regions[TUI_REGION_MAIN] && tui_node_settled(node)) settle(r, rec);
}

static void visit_region(tsp_recon_t *r, int region, const tsp_view_t *view) {
    rec_t *rec = r->regions[region];
    bool layer = region == TUI_REGION_LAYER, same = view_same(r, region, view);
    bool self = rec->force || !same || tui_node_rev(view->node) != rec->rev;
    bool below = rec->force_below || !same || tui_node_tree_rev(view->node) != rec->tree_rev;
    r->seen[region].node_id = tui_node_id(view->node);
    r->seen[region].from = view->from;
    r->seen[region].to = view->to;
    rec->rev = tui_node_rev(view->node);
    rec->tree_rev = tui_node_tree_rev(view->node);
    bool force = rec->force, restructured = false;
    rec->force = false;
    /* a sheet's wrapper may change what the layer shows in its place without a change of the layer's own children */
    if (force || ((self || (layer && below)) && (layer || !same_children(r, rec, view)))) {
        update_children(r, rec, view);
        restructured = below = true;
    }
    rec->force_below = false;
    /* hoisted overlays change with the nodes of main and dock */
    bool renamed = false;
    if (below || layer) restructured |= visit_kids(r, rec, &renamed);
    if (rec->hoisting && restructured) gather_hoists(rec);
}

/* ---------- sheets in narrow panes ---------- */

static const char *measured_kind(const void *node) { return ((const rec_t *)node)->kind; }
static const json_t *measured_prop(const void *node, const char *name) { return wprop_get(&((const rec_t *)node)->props, name); }
static size_t measured_count(const void *node) { return ((const rec_t *)node)->kids.n; }
static const void *measured_at(const void *node, size_t i) { return ((const rec_t *)node)->kids.v[i]; }

/* A narrow pane has no room for a floating sheet with margins, but a sheet stretched over a few lines is mostly empty. A
 * centered sheet whose content reaches half the viewport fills the pane from the next frame on, and keeps filling while it
 * stays open, so a filter or a reload never makes it jump between sizes. */
static void measure_sheets(tsp_recon_t *r) {
    static const tsp_measured_t MEASURED = {measured_kind, measured_prop, measured_count, measured_at};
    int cols = r->env.cols(r->env.ud);
    if (cols >= NARROW_SHEET_COLS) return;
    int limit = MAX(1, (r->env.rows(r->env.ud) + 1) / 2);
    rec_t *layer = r->regions[TUI_REGION_LAYER];
    for (size_t i = 0; i < layer->kids.n; i++) {
        rec_t *rec = layer->kids.v[i];
        if (!rec->node || !rec->live || strcmp(rec->kind, "overlay") != 0 || is_filling(r, rec->node)) continue;
        const json_t *anchor = wprop_get(&rec->props, "anchor");
        if (str_eq(json_sv(wprop_get(&rec->props, "size")), "full") || (anchor && !str_eq(json_sv(anchor), "center"))) continue;
        if (tsp_estimate_rows(&MEASURED, rec, cols, limit) < limit) continue;
        tui_node_set_slot(rec->node, &r->filling_slot, r, NULL);
        mark_dirty(rec);
    }
}

/* ---------- frames ---------- */

/* The first text field at or under `n`: the terminal's keyboard focus is a field's (it edits and selects there natively);
 * any other focused node keeps the keys in the program. */
static tui_node_t *first_field(tui_node_t *n, int depth) {
    const char *kind = tui_node_kind(n);
    if (strcmp(kind, "editor") == 0 || strcmp(kind, "input") == 0) return n;
    if (depth > MAX_FIELD_DEPTH) return NULL;
    for (size_t i = 0; i < tui_node_count(n); i++) {
        tui_node_t *found = first_field(tui_node_at(n, i), depth + 1);
        if (found) return found;
    }
    return NULL;
}

static const char *focus_id(const tsp_recon_t *r) {
    tui_node_t *n = r->env.focused(r->env.ud);
    n = n ? first_field(n, 0) : NULL;
    return n ? tsp_recon_id(r, n) : NULL;
}

/* A target can move or be replaced without its overlay changing: resolve again after everything has been placed. */
static void update_anchors(tsp_recon_t *r) {
    for (size_t i = 0; i < r->anchors.n; i++) {
        anchor_t *a = &r->anchors.v[i];
        rec_t *rec = a->rec;
        if (!rec->node || !rec->live || !live_id(rec)) continue;
        json_t *anchor = resolve_anchor(r, a);
        const json_t *was = wprop_get(&rec->props, "anchor");
        if (anchor ? json_equal(anchor, was) : !was) {
            json_free(anchor);
            continue;
        }
        sb_t set = SB_INIT;
        sb_append(&set, "{\"anchor\":");
        json_dump_js_sb(&set, anchor);
        sb_putc(&set, '}');
        push_op(r->ops, TSP_OP_SET, rec->id, &set);
        if (anchor) wprop_put(&rec->props, "anchor", anchor);
        else wprop_remove(&rec->props, "anchor");
    }
}

void tsp_recon_frame(tsp_recon_t *r, tsp_ops_t *ops, strvec_t *blobs) {
    r->frame++;
    r->ops = ops;
    r->blobs = blobs;
    r->removed.n = r->settles.n = 0;
    for (int i = 0; i < TUI_REGIONS; i++)
        if (r->stale[i]) push_op(ops, TSP_OP_DEL, REGION_IDS[i], NULL);
    /* a document starts as its root alone; the regions are the program's to add */
    for (int i = 0; i < TUI_REGIONS; i++) {
        r->stale[i] = false;
        if (!r->missing[i]) continue;
        r->missing[i] = false;
        sb_t b = SB_INIT;
        sb_appendf(&b, "{\"id\":\"%s\",\"k\":\"col\"}", REGION_IDS[i]);
        push_placed(ops, TSP_OP_ADD, REGION_IDS[i], r->root, NULL, &b);
    }
    int cols = r->env.cols(r->env.ud);
    if (cols != r->cols) {
        r->cols = cols;
        for (size_t i = 0; i < r->canvases.n; i++) mark_dirty(r->canvases.v[i]);
    }
    tsp_view_t views[TUI_REGIONS];
    r->env.views(r->env.ud, views);
    rec_t *main = r->regions[TUI_REGION_MAIN], *dock = r->regions[TUI_REGION_DOCK], *layer = r->regions[TUI_REGION_LAYER];
    visit_region(r, TUI_REGION_MAIN, &views[TUI_REGION_MAIN]);
    visit_region(r, TUI_REGION_DOCK, &views[TUI_REGION_DOCK]);
    hoists_t hoists = {0};
    for (size_t i = 0; i < main->hoists.n; i++) hoists_push(&hoists, &main->hoists.v[i]);
    for (size_t i = 0; i < dock->hoists.n; i++) hoists_push(&hoists, &dock->hoists.v[i]);
    if (same_hoists(&hoists, &r->layer_hoists)) {
        hoists_clear(&hoists);
    } else {
        hoists_clear(&r->layer_hoists);
        r->layer_hoists = hoists;
        layer->force = true;
    }
    visit_region(r, TUI_REGION_LAYER, &views[TUI_REGION_LAYER]);
    update_anchors(r);
    measure_sheets(r);
    /* the focused node may have been described (or created again) this frame: resolve it every time */
    const char *focus = focus_id(r);
    if (!str_eq(focus, r->sent_focus)) {
        push_op(&r->late, TSP_OP_FOCUS, focus, NULL);
        free(r->sent_focus);
        r->sent_focus = str_dup(focus);
    }
    for (size_t i = 0; i < r->late.n; i++) vec_push(ops, r->late.v[i]);
    r->late.n = 0;
    for (size_t i = 0; i < r->removed.n; i++) {
        rec_t *rec = r->removed.v[i];
        if (!rec->detached || rec->released) continue;
        push_op(ops, TSP_OP_DEL, rec->id, NULL);
        release(r, rec, NULL);
    }
    /* deleting even a nested child clears the settle hint of its whole block, so settles go last */
    for (size_t i = 0; i < r->settles.n; i++) {
        rec_t *rec = r->settles.v[i];
        /* one that moved may be live again, or have been described anew as well */
        if (!rec->settled || rec->released || rec->settle_sent == r->frame) continue;
        rec->settle_sent = r->frame;
        push_op(ops, TSP_OP_SETTLE, rec->id, NULL);
    }
    flush_dead(r);
    r->ops = NULL;
    r->blobs = NULL;
}

bool tsp_recon_dirty(const tsp_recon_t *r) {
    tsp_view_t views[TUI_REGIONS];
    r->env.views(r->env.ud, views);
    for (int i = 0; i < TUI_REGIONS; i++) {
        const rec_t *rec = r->regions[i];
        if (r->missing[i] || r->stale[i] || rec->force || rec->force_below || !view_same(r, i, &views[i]) ||
            tui_node_tree_rev(views[i].node) != rec->tree_rev)
            return true;
    }
    return (r->canvases.n && r->env.cols(r->env.ud) != r->cols) || !str_eq(focus_id(r), r->sent_focus);
}

uint64_t tsp_recon_stamp(const tsp_recon_t *r) {
    tsp_view_t views[TUI_REGIONS];
    r->env.views(r->env.ud, views);
    const tui_node_t *focused = r->env.focused(r->env.ud);
    uint64_t h = focused ? tui_node_id(focused) : 0;
    for (int i = 0; i < TUI_REGIONS; i++) {
        uint64_t v[4] = {tui_node_id(views[i].node), views[i].from, views[i].to, tui_node_tree_rev(views[i].node)};
        h = hash_wyhash(h, v, sizeof v);
    }
    return h;
}

/* ---------- lookups ---------- */

const char *tsp_recon_id(const tsp_recon_t *r, const tui_node_t *n) { return live_id(rec_of(r, n)); }

tui_node_t *tsp_recon_node(const tsp_recon_t *r, const char *id) {
    const rec_t *rec = hmap_get(&r->by_id, id);
    return rec ? rec->node : NULL;
}

bool tsp_recon_awaits_rebind(const tsp_recon_t *r, const char *id) {
    const rec_t *rec = hmap_get(&r->by_id, id);
    return rec && rec->gone && tsp_recon_dirty(r);
}

char *tsp_recon_item_key(const tsp_recon_t *r, const char *id, const char *item) {
    const rec_t *rec = hmap_get(&r->by_id, id), *child = hmap_get(&r->by_id, item);
    if (!rec || !rec->node || !child || !child->node || child->owner != rec) return xstrdup(item);
    const char *key = tui_node_key(child->node);
    if (key) return xstrdup(key);
    size_t i = 0;
    while (i < tui_node_count(rec->node) && tui_node_at(rec->node, i) != child->node) i++;
    return i < tui_node_count(rec->node) ? xasprintf("%zu", i) : xstrdup("-1");
}

/* ---------- losing and starting over ---------- */

static void region_init(tsp_recon_t *r, int region) {
    rec_t *rec = rec_new(REGION_IDS[region], REGION_IDS[region], "col");
    rec->hoisting = region != TUI_REGION_LAYER;
    rec->force = true;
    r->regions[region] = rec;
}

static void region_clear(tsp_recon_t *r, int region) {
    rec_t *rec = r->regions[region];
    for (size_t i = 0; i < rec->kids.n; i++)
        if (rec->kids.v[i]->parent == rec) release(r, rec->kids.v[i], NULL);
    rec->kids.n = 0;
    structural_clear(rec);
    hoists_clear(&rec->hoists);
}

tsp_recon_t *tsp_recon_new(const char *root, const tsp_recon_env_t *env) {
    tsp_recon_t *r = xcalloc(1, sizeof *r);
    r->root = xstrdup(root);
    r->env = *env;
    r->epoch = ++g_epoch;
    r->cols = -1;
    for (int i = 0; i < TUI_REGIONS; i++) {
        region_init(r, i);
        r->missing[i] = true;
    }
    return r;
}

static void forget_all(tsp_recon_t *r) {
    for (int i = 0; i < TUI_REGIONS; i++) region_clear(r, i);
    hoists_clear(&r->layer_hoists);
    flush_dead(r);
    for (int i = 0; i < TUI_REGIONS; i++) rec_unref(r->regions[i]);
    hmap_free(&r->by_id, NULL);
    free(r->sent_focus);
    r->sent_focus = NULL;
}

void tsp_recon_free(tsp_recon_t *r) {
    if (!r) return;
    forget_all(r);
    vec_free(&r->anchors);
    vec_free(&r->canvases);
    vec_free(&r->late);
    vec_free(&r->removed);
    vec_free(&r->settles);
    vec_free(&r->dead);
    free(r->root);
    free(r);
}

void tsp_recon_reset(tsp_recon_t *r) {
    forget_all(r);
    r->epoch = ++g_epoch;
    r->evicted = false;
    for (int i = 0; i < TUI_REGIONS; i++) {
        region_init(r, i);
        r->missing[i] = true;
        r->stale[i] = false;
    }
}

void tsp_recon_resync(tsp_recon_t *r) {
    tsp_recon_reset(r);
    for (int i = 0; i < TUI_REGIONS; i++) r->stale[i] = true;
}

void tsp_recon_drop_live(tsp_recon_t *r) {
    for (int i = TUI_REGION_DOCK; i <= TUI_REGION_LAYER; i++) {
        region_clear(r, i);
        r->regions[i]->force = true;
        r->missing[i] = true;
    }
    hoists_clear(&r->layer_hoists);
    flush_dead(r);
    free(r->sent_focus);
    r->sent_focus = NULL;
}

void tsp_recon_renew(tsp_recon_t *r) {
    r->renewing = true;
    r->regions[TUI_REGION_MAIN]->force = true;
}

void tsp_recon_redescribe(tsp_recon_t *r, const tui_node_t *n) {
    rec_t *rec = rec_of(r, n);
    while (rec && rec->parent != r->regions[TUI_REGION_MAIN]) rec = rec->parent;
    if (!rec || !rec->settled) return;
    rec->has_sent = false;
    mark_dirty(rec);
}

void tsp_recon_restore_evicted(tsp_recon_t *r) {
    if (!r->evicted) return;
    r->evicted = false;
    r->epoch = ++g_epoch;
    r->regions[TUI_REGION_MAIN]->force = true;
}

void tsp_recon_forget(tsp_recon_t *r, const strvec_t *ids, bool covered, hmap_t *gone) {
    rec_t *main = r->regions[TUI_REGION_MAIN];
    bool lost = false;
    for (size_t i = 0; i < ids->n; i++) {
        rec_t *rec = hmap_get(&r->by_id, ids->v[i]);
        if (!rec || rec->parent != main || !rec->settled) continue;
        lost = true;
        if (rec->node && !covered) {
            r->evicted = true;
            tui_node_set_slot(rec->node, &r->evicted_slot, (void *)(uintptr_t)r->epoch, NULL);
        }
        release(r, rec, gone);
    }
    if (!lost) return;
    const char *next = NULL;
    for (size_t i = main->kids.n; gone && i-- > 0;) {
        const rec_t *kid = main->kids.v[i];
        if (kid->released) free(hmap_put(gone, kid->id, str_dup(next)));
        else next = kid->id;
    }
    /* they are already absent: neither delete them nor use them as `before` siblings */
    size_t kept = 0;
    for (size_t i = 0; i < main->kids.n; i++) {
        rec_t *kid = main->kids.v[i];
        if (kid->released) continue;
        kid->index = (ssize_t)kept;
        main->kids.v[kept++] = kid;
    }
    main->kids.n = kept;
    if (main->structural.n) {
        size_t at = 0;
        for (size_t i = 0; i < main->structural.n; i++)
            if (!main->structural.v[i].kid || !main->structural.v[i].kid->released) main->structural.v[at++] = main->structural.v[i];
        main->structural.n = at;
    }
    main->force = true;
    flush_dead(r);
}
