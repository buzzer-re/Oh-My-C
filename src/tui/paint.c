/* paint.c - node to block: the painter registry, the paint context and the per-node block cache (port of omp
 * packages/tui/src/term/paint.ts). */
#include "tui/paint.h"

#include "tui/motion.h"
#include "tui/term/painters.h"

/* most sizes cached per node before the oldest is dropped */
#define MAX_SIZES_PER_NODE 4
#define SMOOTH_TICK_MS (1000 / 20)

/* ---------- registry ---------- */

/* `kind` or `kind|role` -> what is registered for it */
typedef struct {
    hmap_t kinds, roles, prefixes;
} registry_t;

static registry_t g_painters, g_widgets;

static void reg_put(registry_t *r, const char *kind, const char *role, bool prefix, void *what) {
    char *key = role ? xasprintf("%s|%s", kind, role) : NULL;
    free(hmap_put(!role ? &r->kinds : prefix ? &r->prefixes : &r->roles, key ? key : kind, what));
    free(key);
}

/* the exact role first, then the nearest dotted prefix, then the kind */
static const void *reg_find(const registry_t *r, const tui_node_t *n) {
    const char *kind = tui_node_kind(n), *role = tui_node_role(n);
    if (role && *role && (r->roles.n || r->prefixes.n)) {
        char *key = xasprintf("%s|%s", kind, role), *base = key + strlen(kind) + 1;
        const void *found = hmap_get(&r->roles, key);
        while (!found) {
            found = hmap_get(&r->prefixes, key);
            char *dot = strrchr(base, '.');
            if (!dot || dot == base) break;
            *dot = 0;
        }
        free(key);
        if (found) return found;
    }
    return hmap_get(&r->kinds, kind);
}

/* the built-in painters come first: whatever a program registers replaces them */
static void builtins(void) {
    static bool done;
    if (done) return;
    done = true;
    tui_term_painters();
}

typedef struct {
    tui_painter_fn fn;
} painter_t;

void tui_painter_define(const char *kind, tui_painter_fn fn) { tui_painter_define_role(kind, NULL, false, fn); }

void tui_painter_define_role(const char *kind, const char *role, bool prefix, tui_painter_fn fn) {
    builtins();
    painter_t *p = xmalloc(sizeof *p);
    p->fn = fn;
    reg_put(&g_painters, kind, role, prefix, p);
}

tui_painter_fn tui_painter_for(const tui_node_t *n) {
    builtins();
    const painter_t *p = reg_find(&g_painters, n);
    return p ? p->fn : NULL;
}

tui_painter_fn pt_kind_painter(const char *kind) {
    const painter_t *p = hmap_get(&g_painters.kinds, kind);
    return p ? p->fn : NULL;
}

void tui_widget_define(const char *kind, const tui_widget_t *w) { tui_widget_define_role(kind, NULL, false, w); }

void tui_widget_define_role(const char *kind, const char *role, bool prefix, const tui_widget_t *w) {
    builtins();
    tui_widget_t *own = xmalloc(sizeof *own);
    *own = *w;
    reg_put(&g_widgets, kind, role, prefix, own);
}

const tui_widget_t *tui_widget_for(const tui_node_t *n) {
    builtins();
    return reg_find(&g_widgets, n);
}

/* ---------- blocks ---------- */

static void block_free(tui_block_t *b) {
    strvec_free(&b->rows);
    for (size_t i = 0; i < b->hits.n; i++) {
        free(b->hits.v[i].item);
        free(b->hits.v[i].act);
    }
    vec_free(&b->hits);
}

static void block_init(tui_block_t *b) {
    memset(b, 0, sizeof *b);
    b->cursor_row = -1;
}

void tui_block_hit(tui_block_t *out, int row, int col, int width, int height, tui_node_t *n, const char *item, const char *act) {
    vec_push(&out->hits, ((tui_hit_t){row, col, width, height, n, item ? xstrdup(item) : NULL, act ? xstrdup(act) : NULL}));
}

void tui_block_hits(tui_block_t *out, const tui_block_t *child, int row, int col) {
    for (size_t i = 0; i < child->hits.n; i++) {
        const tui_hit_t *h = &child->hits.v[i];
        tui_block_hit(out, h->row + row, h->col + col, h->width, h->height, h->node, h->item, h->act);
    }
}

void tui_block_append(tui_block_t *out, const tui_block_t *child, int col) {
    if (child->rows.n == 0) return;
    int top = (int)out->rows.n;
    out->covering += child->covering;
    if (out->cursor_row < 0 && child->cursor_row >= 0) {
        out->cursor_row = child->cursor_row + top;
        out->cursor_col = child->cursor_col + col;
    }
    tui_block_hits(out, child, top, col);
    /* the stable head runs on through children that are wholly stable */
    if (out->stable == top && child->stable > 0) out->stable = top + MIN(child->stable, (int)child->rows.n);
    if (top == 0) out->heading = child->heading;
    for (size_t i = 0; i < child->rows.n; i++) {
        if (col > 0) strvec_push_own(&out->rows, xasprintf("%*s%s", col, "", child->rows.v[i]));
        else strvec_push(&out->rows, child->rows.v[i]);
    }
}

/* ---------- cache and context ---------- */

/* what a painter read through the context, its children's reads included */
enum { READ_CLOCK = 1, READ_SMOOTH = 2, READ_FOCUS = 4, READ_HOVER = 8, READ_MOTION = 16, READ_SECONDS = 32 };

typedef struct {
    int width, height;
    tui_block_t block;
    uint64_t rev; /* the node's tree revision it was painted at */
    unsigned reads, gen, focus, hover, motion;
    int64_t now;
} entry_t;

typedef struct {
    const tui_paint_env_t *env;
    VEC(entry_t *) entries; /* oldest first */
} cache_t;

struct tui_paint_env {
    int64_t now;
    uint64_t focus_id, hover_id; /* 0: none */
    char *hover_item, *hover_act;
    bool reduce_motion;
    int spinner_interval;
    unsigned gen, focus, hover, motion; /* moved by each change of that input */
    int tick, depth;
    VEC(entry_t *) dropped; /* evicted while painters above may still read them */
};

struct tui_paint {
    tui_paint_env_t *env;
    entry_t *entry;
    int width;
    bool still;       /* tui_paint_with() */
    strvec_t scratch; /* pt_keep(): strings of this call */
};

static const char g_slot;

static void entry_free(entry_t *e) {
    block_free(&e->block);
    free(e);
}

static void cache_free(void *p) {
    cache_t *c = p;
    for (size_t i = 0; i < c->entries.n; i++) entry_free(c->entries.v[i]);
    vec_free(&c->entries);
    free(c);
}

tui_paint_env_t *tui_paint_env_new(void) {
    tui_paint_env_t *env = xcalloc(1, sizeof *env);
    env->spinner_interval = TUI_DEFAULT_SPINNER_INTERVAL_MS;
    env->gen = 1;
    return env;
}

void tui_paint_env_free(tui_paint_env_t *env) {
    if (!env) return;
    free(env->hover_item);
    free(env->hover_act);
    vec_free(&env->dropped);
    free(env);
}

void tui_paint_env_set_now(tui_paint_env_t *env, int64_t now_ms) {
    env->now = now_ms;
    env->tick = 0;
}

void tui_paint_env_set_focus(tui_paint_env_t *env, const tui_node_t *n) {
    uint64_t id = n ? tui_node_id(n) : 0;
    if (id == env->focus_id) return;
    env->focus_id = id;
    env->focus++;
}

void tui_paint_env_set_hover(tui_paint_env_t *env, const tui_node_t *n, const char *item, const char *act) {
    uint64_t id = n ? tui_node_id(n) : 0;
    if (id == env->hover_id && str_eq(item, env->hover_item) && str_eq(act, env->hover_act)) return;
    free(env->hover_item);
    free(env->hover_act);
    env->hover_id = id;
    env->hover_item = item ? xstrdup(item) : NULL;
    env->hover_act = act ? xstrdup(act) : NULL;
    env->hover++;
}

void tui_paint_env_set_motion(tui_paint_env_t *env, bool reduce, int spinner_interval_ms) {
    if (env->reduce_motion == reduce && env->spinner_interval == spinner_interval_ms) return;
    env->reduce_motion = reduce;
    env->spinner_interval = spinner_interval_ms;
    env->motion++;
}

void tui_paint_env_bump(tui_paint_env_t *env) { env->gen++; }
int tui_paint_env_tick(const tui_paint_env_t *env) { return env->tick; }

static int tick_of(const tui_paint_env_t *env, unsigned reads) {
    if (reads & READ_SMOOTH) return SMOOTH_TICK_MS;
    if (!(reads & READ_CLOCK)) return 0;
    /* slower or still spinners do not slow other clock readers down */
    int interval = env->spinner_interval > 0 ? env->spinner_interval : TUI_DEFAULT_SPINNER_INTERVAL_MS;
    return MIN(interval, TUI_DEFAULT_SPINNER_INTERVAL_MS);
}

static bool entry_holds(const tui_paint_env_t *env, const entry_t *e, const tui_node_t *n) {
    if (e->rev != tui_node_tree_rev(n) || e->gen != env->gen) return false;
    if ((e->reads & READ_FOCUS) && e->focus != env->focus) return false;
    if ((e->reads & READ_HOVER) && e->hover != env->hover) return false;
    if ((e->reads & READ_MOTION) && e->motion != env->motion) return false;
    if ((e->reads & READ_SECONDS) && e->now / 1000 != env->now / 1000) return false;
    return !(e->reads & READ_CLOCK) || e->now == env->now;
}

static cache_t *cache_of(const tui_paint_env_t *env, tui_node_t *n) {
    cache_t *c = tui_node_slot(n, &g_slot);
    if (c && c->env == env) return c;
    c = xcalloc(1, sizeof *c);
    c->env = env;
    tui_node_set_slot(n, &g_slot, c, cache_free);
    return c;
}

static const entry_t *paint_entry(tui_paint_env_t *env, tui_node_t *n, int width, int height) {
    cache_t *c = cache_of(env, n);
    entry_t *e = NULL;
    for (size_t i = 0; i < c->entries.n && !e; i++)
        if (c->entries.v[i]->width == width && c->entries.v[i]->height == height) e = c->entries.v[i];
    if (!e) {
        if (c->entries.n >= MAX_SIZES_PER_NODE) {
            vec_push(&env->dropped, c->entries.v[0]);
            memmove(c->entries.v, c->entries.v + 1, (c->entries.n - 1) * sizeof *c->entries.v);
            c->entries.n--;
        }
        e = xcalloc(1, sizeof *e);
        e->width = width;
        e->height = height;
        vec_push(&c->entries, e);
    } else if (entry_holds(env, e, n)) {
        return e;
    }
    tui_painter_fn fn = tui_painter_for(n);
    if (!fn) die("no terminal painter for <%s>", tui_node_kind(n));
    block_free(&e->block);
    block_init(&e->block);
    e->reads = 0;
    e->rev = tui_node_tree_rev(n);
    e->gen = env->gen;
    e->focus = env->focus;
    e->hover = env->hover;
    e->motion = env->motion;
    e->now = env->now;
    tui_paint_t cx = {.env = env, .entry = e, .width = width};
    fn(n, &cx, &e->block);
    strvec_free(&cx.scratch);
    return e;
}

/* NULL: a hidden node */
static const entry_t *paint_cached(tui_paint_env_t *env, tui_node_t *n, int width, int height) {
    if (tui_node_hidden(n)) return NULL;
    env->depth++;
    const entry_t *e = paint_entry(env, n, width, height);
    if (--env->depth == 0) {
        for (size_t i = 0; i < env->dropped.n; i++) entry_free(env->dropped.v[i]);
        env->dropped.n = 0;
        int tick = tick_of(env, e->reads);
        if (tick && (!env->tick || tick < env->tick)) env->tick = tick;
    }
    return e;
}

static const tui_block_t EMPTY = {.cursor_row = -1};

const tui_block_t *tui_paint_node(tui_paint_env_t *env, tui_node_t *n, int width, int height) {
    const entry_t *e = paint_cached(env, n, width, height);
    return e ? &e->block : &EMPTY;
}

static entry_t *held_entry(const tui_paint_env_t *env, const tui_node_t *n, int width, int height) {
    const cache_t *c = tui_node_slot(n, &g_slot);
    for (size_t i = 0; c && c->env == env && i < c->entries.n; i++) {
        entry_t *e = c->entries.v[i];
        if (e->width == width && e->height == height) return entry_holds(env, e, n) ? e : NULL;
    }
    return NULL;
}

bool tui_paint_holds(const tui_paint_env_t *env, const tui_node_t *n, int width, int height) {
    return held_entry(env, n, width, height) != NULL;
}

bool tui_paint_strip(tui_paint_env_t *env, tui_node_t *n, int width, int height) {
    entry_t *e = held_entry(env, n, width, height);
    if (!e || (e->reads & (READ_CLOCK | READ_SMOOTH | READ_SECONDS | READ_FOCUS | READ_HOVER))) return false;
    cache_t *c = tui_node_slot(n, &g_slot);
    for (size_t i = 0; i < c->entries.n; i++)
        if (c->entries.v[i] != e) entry_free(c->entries.v[i]);
    c->entries.v[0] = e;
    c->entries.n = 1;
    for (size_t i = 0; i < e->block.hits.n; i++) free(e->block.hits.v[i].item), free(e->block.hits.v[i].act);
    vec_free(&e->block.hits); /* they name the children */
    bool hidden = tui_node_hidden(n);
    tui_node_clear(n);
    tui_node_set_props(n, json_obj());
    if (hidden) tui_node_set_bool(n, "hidden", true);
    e->rev = tui_node_tree_rev(n);
    return true;
}

const tui_block_t *tui_paint_child(tui_paint_t *cx, tui_node_t *child, int width, int height) {
    const entry_t *e = paint_cached(cx->env, child, width, height);
    if (!e) return &EMPTY;
    cx->entry->reads |= e->reads;
    return &e->block;
}

const char *pt_keep(tui_paint_t *cx, char *owned) {
    strvec_push_own(&cx->scratch, owned);
    return owned;
}

int tui_paint_width(const tui_paint_t *cx) { return cx->width; }
int tui_paint_height(const tui_paint_t *cx) { return cx->entry->height; }
const tui_theme_t *tui_paint_theme(tui_paint_t *cx) { return tui_theme(); }

int64_t tui_paint_now(tui_paint_t *cx, bool smooth) {
    cx->entry->reads |= smooth ? READ_CLOCK | READ_SMOOTH : READ_CLOCK;
    return cx->env->now;
}

int64_t tui_paint_seconds(tui_paint_t *cx) {
    cx->entry->reads |= READ_SECONDS;
    return cx->env->now;
}

bool tui_paint_focused(tui_paint_t *cx, const tui_node_t *n) {
    cx->entry->reads |= READ_FOCUS;
    return tui_node_id(n) == cx->env->focus_id;
}

bool tui_paint_hovered(tui_paint_t *cx, const tui_node_t *n, const char **item, const char **act) {
    cx->entry->reads |= READ_HOVER;
    if (tui_node_id(n) != cx->env->hover_id) return false;
    if (item) *item = cx->env->hover_item;
    if (act) *act = cx->env->hover_act;
    return true;
}

void tui_paint_with(tui_paint_t *cx, tui_painter_fn fn, tui_node_t *n, int width, bool still, tui_block_t *out) {
    tui_paint_t own = {.env = cx->env, .entry = cx->entry, .width = width, .still = still || cx->still};
    fn(n, &own, out);
    strvec_free(&own.scratch);
}

bool tui_paint_still(const tui_paint_t *cx) { return cx->still; }

bool tui_paint_reduce_motion(tui_paint_t *cx) {
    if (cx->still) return true;
    cx->entry->reads |= READ_MOTION;
    return cx->env->reduce_motion;
}

int tui_paint_spinner_interval(tui_paint_t *cx) {
    if (cx->still) return 0;
    cx->entry->reads |= READ_MOTION;
    return cx->env->spinner_interval;
}
