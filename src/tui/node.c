/* node.c - the retained UI tree: nodes, the surface and event delivery (port of omp packages/tui/src/node.ts,
 * children.ts, surface.ts and dispatch.ts). */
#include "tui/node.h"

typedef struct {
    const void *slot;
    void *val;
    void (*free_val)(void *);
} node_slot_t;

struct tui_node {
    const char *kind; /* interned */
    uint64_t id, rev, tree_rev;
    int refs;
    bool hidden, settled, disposed;
    tui_node_t *parent;     /* borrowed */
    tui_surface_t *surface; /* region roots only */
    json_t *props;
    size_t text_cap; /* bytes allocated for the `text` prop when tui_node_append_text() grew it, else 0 */
    char *key;
    tui_reveal_t reveal;
    tui_scroll_req_t scroll;
    tui_handlers_t handlers;
    tui_canvas_t canvas;
    VEC(tui_node_t *) children;
    VEC(node_slot_t) slots;
};

struct tui_surface {
    tui_node_t *regions[TUI_REGIONS];
    tui_node_t *focus; /* borrowed: cleared when the node leaves the surface */
    bool cover, changed;
    void (*on_change)(void *ud);
    void *ud;
};

/* one counter for every node, so a revision never repeats: not for another node, nor for a child list that got a node with
 * an older history */
static uint64_t g_rev, g_id;

static const char *kind_intern(const char *kind) {
    static VEC(char *) kinds;
    for (size_t i = 0; i < kinds.n; i++)
        if (strcmp(kinds.v[i], kind) == 0) return kinds.v[i];
    vec_push(&kinds, xstrdup(kind));
    return vec_last(&kinds);
}

/* ---------- change tracking ---------- */

static void surface_changed(tui_surface_t *s) {
    if (s->changed) return;
    s->changed = true;
    if (s->on_change) s->on_change(s->ud);
}

/* something below `n` changed */
static void mark_tree(tui_node_t *n) {
    uint64_t rev = ++g_rev;
    for (; n; n = n->parent) {
        n->tree_rev = rev;
        if (n->surface) surface_changed(n->surface);
    }
}

static void mark(tui_node_t *n) {
    n->rev = g_rev + 1;
    mark_tree(n);
}

/* ---------- nodes ---------- */

tui_node_t *tui_node_new(const char *kind) {
    tui_node_t *n = xcalloc(1, sizeof *n);
    n->kind = kind_intern(kind);
    n->id = ++g_id;
    n->rev = n->tree_rev = ++g_rev;
    n->refs = 1;
    n->props = json_obj();
    return n;
}

tui_node_t *tui_node_canvas(const tui_canvas_t *canvas) {
    tui_node_t *n = tui_node_new("canvas");
    n->canvas = *canvas;
    return n;
}

tui_node_t *tui_node_ref(tui_node_t *n) {
    n->refs++;
    return n;
}

static bool within(const tui_node_t *n, const tui_node_t *top) {
    for (; n; n = n->parent)
        if (n == top) return true;
    return false;
}

static tui_surface_t *surface_of(const tui_node_t *n) {
    while (n->parent) n = n->parent;
    return n->surface;
}

/* `child` is about to leave `n`: nothing in it can hold the surface's focus */
static void drop_focus(tui_node_t *n, const tui_node_t *child) {
    tui_surface_t *s = surface_of(n);
    if (s && s->focus && within(s->focus, child)) {
        s->focus = NULL;
        surface_changed(s);
    }
}

static void release_child(tui_node_t *n, tui_node_t *child) {
    drop_focus(n, child);
    child->parent = NULL;
    tui_node_unref(child);
}

void tui_node_unref(tui_node_t *n) {
    if (!n || --n->refs > 0 || n->disposed) return;
    n->disposed = true;
    /* a slot's destructor may still read the node */
    while (n->slots.n) {
        node_slot_t s = vec_pop(&n->slots);
        if (s.free_val) s.free_val(s.val);
    }
    vec_free(&n->slots);
    for (size_t i = 0; i < n->children.n; i++) {
        n->children.v[i]->parent = NULL;
        tui_node_unref(n->children.v[i]);
    }
    vec_free(&n->children);
    if (n->canvas.free_ud) n->canvas.free_ud(n->canvas.ud);
    json_free(n->props);
    free(n->key);
    free(n);
}

const char *tui_node_kind(const tui_node_t *n) { return n->kind; }
uint64_t tui_node_id(const tui_node_t *n) { return n->id; }
tui_node_t *tui_node_parent(const tui_node_t *n) { return n->parent; }
const tui_canvas_t *tui_node_canvas_of(const tui_node_t *n) { return n->canvas.paint ? &n->canvas : NULL; }
uint64_t tui_node_rev(const tui_node_t *n) { return n->rev; }
uint64_t tui_node_tree_rev(const tui_node_t *n) { return n->tree_rev; }
void tui_node_touch(tui_node_t *n) { mark(n); }

/* ---------- props ---------- */

const json_t *tui_node_props(const tui_node_t *n) { return n->props; }

static void props_changed(tui_node_t *n) {
    n->hidden = json_get_bool(n->props, "hidden", false);
    mark(n);
}

void tui_node_set_props(tui_node_t *n, json_t *props) {
    if (!json_is_obj(props)) {
        json_free(props);
        props = json_obj();
    }
    if (json_equal(n->props, props)) {
        json_free(props);
        return;
    }
    json_free(n->props);
    n->props = props;
    n->text_cap = 0;
    props_changed(n);
}

void tui_node_set(tui_node_t *n, const char *prop, json_t *val) {
    const json_t *cur = json_get(n->props, prop);
    if (val ? json_equal(cur, val) : !cur) {
        json_free(val);
        return;
    }
    if (strcmp(prop, "text") == 0) n->text_cap = 0;
    if (val) json_set(n->props, prop, val);
    else json_del(n->props, prop);
    props_changed(n);
}

void tui_node_set_str(tui_node_t *n, const char *prop, const char *s) {
    const json_t *cur = json_get(n->props, prop);
    if (s && json_is_str(cur) && strlen(s) == cur->u.str.len && memcmp(s, cur->u.str.s, cur->u.str.len) == 0) return;
    tui_node_set(n, prop, s ? json_str(s) : NULL);
}

void tui_node_set_int(tui_node_t *n, const char *prop, int64_t v) { tui_node_set(n, prop, json_int(v)); }
void tui_node_set_bool(tui_node_t *n, const char *prop, bool v) { tui_node_set(n, prop, json_bool(v)); }

void tui_node_append_text(tui_node_t *n, const char *s, size_t len) {
    if (len == 0) return;
    json_t *text = json_get(n->props, "text");
    if (!json_is_str(text)) {
        tui_node_set(n, "text", json_strn(s, len));
        return;
    }
    size_t need = text->u.str.len + len + 1;
    if (need > n->text_cap) {
        /* doubled, so a long answer arriving in small pieces is moved a few times only */
        n->text_cap = need < 128 ? 256 : need * 2;
        text->u.str.s = xrealloc(text->u.str.s, n->text_cap);
    }
    memcpy(text->u.str.s + text->u.str.len, s, len);
    text->u.str.len += len;
    text->u.str.s[text->u.str.len] = 0;
    mark(n);
}

const char *tui_node_role(const tui_node_t *n) {
    const char *role = json_get_str(n->props, "role");
    return role ? role : json_get_str(json_get(n->props, "term"), "role");
}

bool tui_node_hidden(const tui_node_t *n) { return n->hidden; }

void tui_node_set_key(tui_node_t *n, const char *key) {
    if (str_eq(n->key, key)) return;
    char *own = key ? xstrdup(key) : NULL;
    free(n->key);
    n->key = own;
    mark(n);
}

const char *tui_node_key(const tui_node_t *n) { return n->key; }

void tui_node_set_reveal(tui_node_t *n, tui_reveal_t r) {
    if (n->reveal.at == r.at && n->reveal.n == r.n) return;
    n->reveal = r;
    mark(n);
}

tui_reveal_t tui_node_reveal(const tui_node_t *n) { return n->reveal; }

void tui_node_set_scroll(tui_node_t *n, tui_scroll_req_t s) {
    if (str_eq(n->scroll.by, s.by) && n->scroll.n == s.n) return;
    n->scroll = s;
    mark(n);
}

tui_scroll_req_t tui_node_scroll(const tui_node_t *n) { return n->scroll; }
void tui_node_set_handlers(tui_node_t *n, const tui_handlers_t *h) { n->handlers = h ? *h : (tui_handlers_t){0}; }
const tui_handlers_t *tui_node_handlers(const tui_node_t *n) { return &n->handlers; }

/* ---------- children ---------- */

size_t tui_node_count(const tui_node_t *n) { return n->children.n; }
tui_node_t *tui_node_at(const tui_node_t *n, size_t i) { return i < n->children.n ? n->children.v[i] : NULL; }

static size_t index_of(const tui_node_t *n, const tui_node_t *child) {
    size_t i = 0;
    while (i < n->children.n && n->children.v[i] != child) i++;
    return i;
}

static void children_cut(tui_node_t *n, size_t i) {
    memmove(n->children.v + i, n->children.v + i + 1, (n->children.n - i - 1) * sizeof *n->children.v);
    n->children.n--;
}

void tui_node_add(tui_node_t *n, tui_node_t *child) { tui_node_insert(n, SIZE_MAX, child); }

void tui_node_insert(tui_node_t *n, size_t at, tui_node_t *child) {
    if (within(n, child)) die("tui_node_insert: <%s> would hold itself", child->kind);
    tui_surface_t *s = surface_of(n);
    /* a node that only moves within its surface keeps the keys */
    tui_node_t *focus = s && s->focus && within(s->focus, child) ? s->focus : NULL;
    if (child->parent) tui_node_remove(child->parent, child);
    vec_push(&n->children, child);
    if (at < n->children.n - 1) {
        memmove(n->children.v + at + 1, n->children.v + at, (n->children.n - 1 - at) * sizeof *n->children.v);
        n->children.v[at] = child;
    }
    child->parent = n;
    if (focus) s->focus = focus;
    mark(n);
}

void tui_node_remove(tui_node_t *n, tui_node_t *child) {
    size_t i = index_of(n, child);
    if (i == n->children.n) return;
    children_cut(n, i);
    mark(n);
    release_child(n, child);
}

void tui_node_clear(tui_node_t *n) {
    if (n->children.n == 0) return;
    size_t count = n->children.n;
    tui_node_t **old = n->children.v;
    n->children.v = NULL;
    n->children.n = n->children.cap = 0;
    mark(n);
    for (size_t i = 0; i < count; i++) release_child(n, old[i]);
    free(old);
}

/* ---------- patch ---------- */

/* the old child `fresh` (at `i`) describes again: the same key, or no key and the same index */
static size_t match_old(tui_node_t **old, size_t count, const hmap_t *by_key, const tui_node_t *fresh, size_t i) {
    if (!fresh->key) return i < count && old[i] && !old[i]->key ? i : SIZE_MAX;
    if (i < count && old[i] && str_eq(old[i]->key, fresh->key)) return i;
    size_t at = (size_t)(uintptr_t)hmap_get(by_key, fresh->key);
    if (at == 0) return SIZE_MAX;
    /* a repeated key: the first one not taken yet */
    for (at--; at < count; at++)
        if (old[at] && str_eq(old[at]->key, fresh->key)) return at;
    return SIZE_MAX;
}

static void patch_children(tui_node_t *n, tui_node_t *fresh) {
    size_t count = n->children.n, fcount = fresh->children.n;
    if (count == 0 && fcount == 0) return;
    hmap_t by_key;
    hmap_init(&by_key);
    for (size_t i = count; i-- > 0;)
        if (n->children.v[i]->key) hmap_put(&by_key, n->children.v[i]->key, (void *)(uintptr_t)(i + 1));
    tui_node_t **old = n->children.v;
    bool moved = count != fcount;
    n->children.v = NULL;
    n->children.n = n->children.cap = 0;
    for (size_t i = 0; i < fcount; i++) {
        tui_node_t *f = fresh->children.v[i];
        size_t at = match_old(old, count, &by_key, f, i);
        tui_node_t *keep = f;
        f->parent = NULL;
        if (at != SIZE_MAX && old[at]->kind == f->kind) {
            keep = old[at];
            old[at] = NULL;
            moved |= at != i;
        } else {
            moved = true;
        }
        keep->parent = n;
        vec_push(&n->children, keep);
        /* its place first: the change then reaches the ancestors */
        if (keep != f) tui_node_patch(keep, f);
    }
    fresh->children.n = 0;
    hmap_free(&by_key, NULL);
    if (moved) mark(n);
    for (size_t i = 0; i < count; i++)
        if (old[i]) release_child(n, old[i]);
    free(old);
}

void tui_node_patch(tui_node_t *n, tui_node_t *fresh) {
    if (n == fresh) die("tui_node_patch: a node cannot describe itself");
    if (n->kind != fresh->kind) die("tui_node_patch: <%s> described as <%s>", n->kind, fresh->kind);
    json_t *props = fresh->props;
    fresh->props = json_obj();
    tui_node_set_props(n, props);
    n->handlers = fresh->handlers;
    tui_node_set_key(n, fresh->key);
    tui_node_set_reveal(n, fresh->reveal);
    tui_node_set_scroll(n, fresh->scroll);
    if (fresh->canvas.paint) {
        tui_canvas_t old = n->canvas;
        n->canvas = fresh->canvas;
        fresh->canvas = (tui_canvas_t){0};
        if (old.free_ud && old.ud != n->canvas.ud) old.free_ud(old.ud);
        mark(n);
    }
    patch_children(n, fresh);
    if (fresh->settled) tui_node_settle(n);
    tui_node_unref(fresh);
}

/* ---------- slots ---------- */

void *tui_node_slot(const tui_node_t *n, const void *slot) {
    for (size_t i = 0; i < n->slots.n; i++)
        if (n->slots.v[i].slot == slot) return n->slots.v[i].val;
    return NULL;
}

void tui_node_set_slot(tui_node_t *n, const void *slot, void *val, void (*free_val)(void *)) {
    size_t i = 0;
    while (i < n->slots.n && n->slots.v[i].slot != slot) i++;
    node_slot_t old = {0};
    if (i < n->slots.n) {
        old = n->slots.v[i];
        n->slots.v[i] = vec_last(&n->slots);
        n->slots.n--;
    }
    if (!val) {
        /* removed */
    } else if (n->slots.n < n->slots.cap) {
        n->slots.v[n->slots.n++] = (node_slot_t){slot, val, free_val};
    } else { /* there are as many nodes as words on the screen, and seldom more than two owners */
        n->slots.v = xrealloc(n->slots.v, ++n->slots.cap * sizeof *n->slots.v);
        n->slots.v[n->slots.n++] = (node_slot_t){slot, val, free_val};
    }
    if (old.free_val && old.val != val) old.free_val(old.val);
}

/* ---------- settling ---------- */

void tui_node_settle(tui_node_t *n) {
    if (n->settled) return;
    n->settled = true;
    /* the node looks the same; a backend walking down from the region must still find it */
    if (n->parent) mark_tree(n->parent);
}

bool tui_node_settled(const tui_node_t *n) { return n->settled; }

bool tui_node_is_modal_overlay(const tui_node_t *n) {
    return strcmp(n->kind, "overlay") == 0 && json_get_bool(n->props, "modal", false) && !n->hidden;
}

/* ---------- surface ---------- */

tui_surface_t *tui_surface_new(void) {
    tui_surface_t *s = xcalloc(1, sizeof *s);
    for (int r = 0; r < TUI_REGIONS; r++) {
        s->regions[r] = tui_node_new("col");
        s->regions[r]->surface = s;
    }
    return s;
}

void tui_surface_free(tui_surface_t *s) {
    if (!s) return;
    s->focus = NULL;
    s->on_change = NULL;
    for (int r = 0; r < TUI_REGIONS; r++) {
        s->regions[r]->surface = NULL;
        tui_node_unref(s->regions[r]);
    }
    free(s);
}

tui_node_t *tui_surface_region(const tui_surface_t *s, tui_region_t r) { return s->regions[r]; }

void tui_surface_focus(tui_surface_t *s, tui_node_t *n) {
    if (n && surface_of(n) != s) n = NULL;
    if (s->focus == n) return;
    s->focus = n;
    surface_changed(s);
}

tui_node_t *tui_surface_focused(const tui_surface_t *s) { return s->focus; }

void tui_surface_set_cover_inline(tui_surface_t *s, bool on) {
    if (s->cover == on) return;
    s->cover = on;
    surface_changed(s);
}

bool tui_surface_cover_inline(const tui_surface_t *s) { return s->cover; }

void tui_surface_on_change(tui_surface_t *s, void (*fn)(void *ud), void *ud) {
    s->on_change = fn;
    s->ud = ud;
}

void tui_surface_clear_changed(tui_surface_t *s) { s->changed = false; }

/* ---------- dispatch ---------- */

static void keypath_sb(const tui_node_t *n, sb_t *out) {
    const tui_node_t *p = n->parent;
    if (!p) return;
    keypath_sb(p, out);
    if (p->parent) sb_putc(out, '/');
    if (n->key) sb_append(out, n->key);
    else sb_appendf(out, "%zu", index_of(p, n));
}

char *tui_node_keypath(const tui_node_t *n) {
    sb_t out = SB_INIT;
    keypath_sb(n, &out);
    return sb_detach(&out);
}

typedef bool (*offer_fn)(tui_node_t *n, const void *what);

/* a handler may change the tree, its own node included */
static bool bubble(tui_node_t *n, offer_fn offer, const void *what) {
    bool taken = false;
    if (n) tui_node_ref(n);
    while (n) {
        taken = offer(n, what);
        tui_node_t *up = taken || !n->parent ? NULL : tui_node_ref(n->parent);
        tui_node_unref(n);
        n = up;
    }
    return taken;
}

static bool offer_event(tui_node_t *n, const void *ev) {
    return n->handlers.on_event && n->handlers.on_event(n, ev, n->handlers.ud);
}

static bool offer_key(tui_node_t *n, const void *k) {
    return n->handlers.on_key && n->handlers.on_key(n, k, n->handlers.ud);
}

typedef struct {
    const char *text;
    size_t len;
} paste_t;

static bool offer_paste(tui_node_t *n, const void *what) {
    const paste_t *p = what;
    return n->handlers.on_paste && n->handlers.on_paste(n, p->text, p->len, n->handlers.ud);
}

bool tui_node_bubble(tui_node_t *n, const tui_event_t *ev) { return bubble(n, offer_event, ev); }
bool tui_node_bubble_key(tui_node_t *n, const tui_key_t *k) { return bubble(n, offer_key, k); }
bool tui_node_bubble_paste(tui_node_t *n, const char *text, size_t len) {
    return bubble(n, offer_paste, &(paste_t){text, len});
}

char *tui_event_act(const tui_event_t *ev, const char **ref) {
    const char *act = ev->act ? ev->act : "";
    const char *eq = ev->value ? NULL : strchr(act, '=');
    *ref = eq ? eq + 1 : ev->value ? ev->value : "";
    return eq ? xstrndup(act, (size_t)(eq - act)) : xstrdup(act);
}
