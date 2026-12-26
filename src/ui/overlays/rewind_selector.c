/* rewind_selector.c - the rewind selector in a Tern terminal (the page of omp ui/overlays/pickers/rewind-selector.tsx and
 * modes/interactive/transcript-replica.ts).
 *
 * The turns are the session's own blocks, replayed, standing before the bar as the page's `main`. Up and down step over items: a
 * user message, and each thinking, reply text and tool call of a reply. Enter on a user message rewinds to before it, on any other
 * item it continues from there and keeps it. The outlined item's node carries the mark `pick`, every item after it `drop`; a click on
 * an item outlines it. A turn where branches part opens with a note that counts them; outlined, the rest of the branch and each
 * sibling branch stand side by side in a strip. */
#include "ui/rewind.h"

#include "ui/copysel.h"
#include "ui/overlays/select_sheet.h"

#include <ctype.h>

#define PICK "rewind-pick"
#define FORK_PICK "rewind-fork"
#define NONE ((size_t)-1)

/* a stop of the page */
typedef struct {
    const char *entry_id; /* where a rewind goes: the reply itself for a part before its last (borrowed from the lane) */
    const char *turn_id;
    bool user;
    int part;      /* the last content part of the reply a rewind keeps, -1: all of it */
    size_t turn, block;
    char key[8];   /* of its node in the block's `col`, "": the block's own node */
    bool shows;
} item_t;

/* one column of turns: the current path or a sibling branch */
typedef struct {
    char *root_id;     /* NULL: the current path */
    char *label;       /* what the column's head names it by */
    json_t *entries;
    tui_container_t *box; /* a block for each child */
    ui_tx_targets_t turns;
    char **texts;      /* per turn: what the filter searches, lowercase; NULL: not made */
    VEC(item_t) items;
    size_t *owner;     /* per block: the item a click on it outlines, NONE: nothing there */
} lane_t;

typedef struct {
    char *turn_id;
    VEC(lane_t *) lanes;
} fork_t;

/* where a node of the page stands, for its events */
typedef struct {
    rewind_t *r;
    lane_t *lane;
    size_t item;
    bool own_click; /* its click does something of its own */
    tui_handlers_t handlers;
} place_t;
typedef VEC(place_t *) places_t;

/* where branches part (indexBranches): per entry of the session */
typedef struct {
    size_t n;
    hmap_t by_id;    /* id -> index + 1 */
    size_t *parent;  /* NONE: a root */
    bool *carries;   /* it, or something under it, is a transcript entry */
    VEC(size_t) *kids;
    VEC(size_t) roots;
} branches_t;

typedef struct rewind_page {
    lane_t *main;
    bool truncated;
    size_t selected;      /* of the current path's items */
    size_t variant;       /* 0: the current path; n: the n-th sibling branch of the selected turn */
    size_t sibling;       /* its item */
    VEC(fork_t) forks;    /* the sibling lanes of each turn asked for */
    bool indexed;
    branches_t index;
    uint64_t rev;         /* of the description */
    places_t places, old; /* of the nodes described last, and of those they replace */
} page_t;

static bool native_col(const tui_node_t *n) { return !strcmp(tui_node_kind(n), "col") || !strcmp(tui_node_kind(n), "row"); }

/* showsAnything */
static bool shows(const tui_node_t *n) {
    if (tui_node_hidden(n)) return false;
    if (!native_col(n)) return true;
    for (size_t i = 0; i < tui_node_count(n); i++)
        if (shows(tui_node_at(n, i))) return true;
    return false;
}

/* ---------- lanes ---------- */

static void lane_free(lane_t *l) {
    if (!l) return;
    if (l->box) tui_component_destroy(&l->box->base);
    for (size_t i = 0; l->texts && i < l->turns.n; i++) free(l->texts[i]);
    free(l->texts), free(l->owner), free(l->root_id), free(l->label);
    ui_tx_targets_free(&l->turns);
    vec_free(&l->items);
    json_free(l->entries);
    free(l);
}

/* the block as a node, with the selector's own state of what is expanded; NULL: it shows nothing */
static tui_node_t *block_node(const rewind_t *r, const lane_t *l, size_t block) {
    tui_component_t *c = l->box->children.v[block];
    bool saved = r->u->expand_tools;
    r->u->expand_tools = r->expanded;
    tui_node_t *n = c->describe ? c->describe(c) : NULL, *none = tui_describe_nothing();
    r->u->expand_tools = saved;
    bool nothing = n == none;
    tui_node_unref(none);
    if (!nothing) return n;
    tui_node_unref(n);
    return NULL;
}

/* PART_KEY: `k3` thinking, `t3` text, by content index; -1: another node */
static int part_index(const tui_node_t *n) {
    const char *key = tui_node_key(n);
    if (!key || (*key != 'k' && *key != 't') || !key[1] || key[1 + strspn(key + 1, "0123456789")]) return -1;
    return atoi(key + 1);
}

static bool is_reply(const tui_node_t *n) {
    const char *role = tui_node_role(n);
    return !strcmp(tui_node_kind(n), "col") && role && str_starts(role, "omp.assistant");
}

static bool blank(const char *s) { return !s || !s[strspn(s, " \t\r\n\v\f")]; }

/* the last content part that draws anything */
static int last_part(const json_t *content) {
    int last = -1;
    const json_t *p;
    json_arr_foreach(content, i, p) {
        const char *type = json_get_str(p, "type");
        if (str_eq(type, "toolCall") || (str_eq(type, "thinking") && !blank(json_get_str(p, "thinking"))) ||
            (str_eq(type, "text") && !blank(json_get_str(p, "text"))))
            last = (int)i;
    }
    return last;
}

static void add_item(lane_t *l, size_t turn, size_t block, const char *key, int part, int last, bool shown) {
    const ui_tx_target_t *t = &l->turns.v[turn];
    bool whole = part < 0 || part >= last;
    item_t it = {.entry_id = whole ? t->entry_id : t->turn_id, .turn_id = t->turn_id, .user = part < 0 && t->user,
                 .part = whole ? -1 : part, .turn = turn, .block = block, .shows = shown};
    snprintf(it.key, sizeof it.key, "%s", key);
    vec_push(&l->items, it);
}

/* pageItems: the items of the lane's turns as its blocks draw them */
static void find_items(const rewind_t *r, lane_t *l) {
    size_t blocks = l->box->children.n;
    l->items.n = 0;
    free(l->owner);
    l->owner = xmalloc((blocks ? blocks : 1) * sizeof *l->owner);
    for (size_t i = 0; i < blocks; i++) l->owner[i] = NONE;
    for (size_t t = 0; t < l->turns.n; t++) {
        const ui_tx_target_t *turn = &l->turns.v[t];
        const json_t *m = json_get(json_at(l->entries, turn->ents.v[0]), "message");
        const json_t *content = str_eq(json_get_str(m, "role"), "assistant") ? json_get_arr(m, "content") : NULL;
        size_t first = l->items.n, first_block = NONE;
        int last = last_part(content), offset = 0;
        bool first_shows = false;
        for (size_t b = turn->start; b < turn->end; b++) {
            tui_node_t *n = block_node(r, l, b);
            if (!n) continue;
            if (first_block == NONE) first_block = b, first_shows = shows(n);
            if (content && is_reply(n)) {
                for (size_t c = 0; c < tui_node_count(n); c++) {
                    tui_node_t *part = tui_node_at(n, c);
                    int at = part_index(part);
                    if (at < 0) continue;
                    l->owner[b] = l->items.n; /* of the block around them: the last */
                    add_item(l, t, b, tui_node_key(part), offset + at, last, !tui_node_hidden(n) && shows(part));
                }
            } else if (content) {
                const char *key = json_get_str(tui_node_props(n), "key");
                const json_t *p;
                json_arr_foreach(content, i, p) {
                    if (!key || !str_eq(json_get_str(p, "type"), "toolCall") || !str_eq(json_get_str(p, "id"), key)) continue;
                    l->owner[b] = l->items.n;
                    add_item(l, t, b, "", (int)i, last, shows(n));
                    offset = (int)i + 1;
                    break;
                }
            }
            tui_node_unref(n);
        }
        if (l->items.n == first && first_block != NONE) { /* one stop for the whole turn */
            l->owner[first_block] = first;
            add_item(l, t, first_block, "", -1, -1, first_shows);
        }
        /* the turn's other blocks outline the item before them, the turn's first above its first item */
        size_t owner = first;
        for (size_t b = turn->start; b < turn->end && l->items.n > first; b++) {
            if (l->owner[b] == NONE) l->owner[b] = owner;
            else if (!l->items.v[l->owner[b]].key[0]) owner = l->owner[b];
        }
    }
}

/* takes `entries` */
static lane_t *lane_new(const rewind_t *r, json_t *entries) {
    lane_t *l = xcalloc(1, sizeof *l);
    l->entries = entries;
    l->box = tui_container_new();
    ui_tx_replay(r->u, l->box, entries, &l->turns);
    for (size_t i = 0; i < l->box->children.n; i++)
        if (!strcmp(l->box->children.v[i]->vt->name, "message")) ((msgview_t *)l->box->children.v[i])->expand = &r->expanded;
    /* the usage row a replay puts out when the next entry starts belongs to the turn it measures */
    for (size_t t = 1; t < l->turns.n; t++) {
        ui_tx_target_t *turn = &l->turns.v[t];
        while (turn->start + 1 < turn->end) {
            const tui_component_t *c = l->box->children.v[turn->start];
            const msgview_t *v = (const msgview_t *)c;
            if (strcmp(c->vt->name, "message") != 0 || v->kind != MV_NOTICE || !str_eq(v->level, "usage")) break;
            l->turns.v[t - 1].end = ++turn->start;
        }
    }
    if (l->turns.n) l->turns.v[l->turns.n - 1].end = l->box->children.n;
    l->texts = xcalloc(l->turns.n ? l->turns.n : 1, sizeof *l->texts);
    find_items(r, l);
    return l;
}

/* turnSearchText: the turn's text, commands and tool output, lowercase */
static const char *turn_text(lane_t *l, size_t turn) {
    if (l->texts[turn]) return l->texts[turn];
    const ui_tx_target_t *t = &l->turns.v[turn];
    copy_blocks_t blocks = {0};
    char *content, *label;
    copy_blocks(l->entries, t->ents.v, t->ents.n, &blocks);
    copy_turn(l->entries, t->ents.v, t->ents.n, &blocks, &content, &label);
    sb_t b = SB_INIT;
    sb_append(&b, content);
    for (size_t i = 0; i < blocks.n; i++) sb_appendf(&b, "\n%s", blocks.v[i].content);
    l->texts[turn] = str_lower(sb_cstr(&b));
    sb_free(&b);
    copy_blocks_free(&blocks);
    free(content), free(label);
    return l->texts[turn];
}

/* ---------- where branches part ---------- */

static void index_build(page_t *p, const session_t *s) {
    branches_t *x = &p->index;
    p->indexed = true;
    hmap_init(&x->by_id);
    x->n = json_len(s->entries);
    size_t room = x->n ? x->n : 1;
    x->parent = xmalloc(room * sizeof *x->parent);
    x->carries = xcalloc(room, sizeof *x->carries);
    x->kids = xcalloc(room, sizeof *x->kids);
    const json_t *e;
    json_arr_foreach(s->entries, i, e) if (json_get_str(e, "id")) hmap_put(&x->by_id, json_get_str(e, "id"), (void *)(uintptr_t)(i + 1));
    json_arr_foreach(s->entries, i, e) {
        const char *up = json_get_str(e, "parentId");
        size_t parent = up ? (size_t)(uintptr_t)hmap_get(&x->by_id, up) : 0;
        x->parent[i] = parent && parent - 1 < i ? parent - 1 : NONE; /* an entry follows its parent */
        if (!json_get_str(e, "id")) continue;
        if (x->parent[i] == NONE) vec_push(&x->roots, i);
        else vec_push(&x->kids[x->parent[i]], i);
    }
    for (size_t i = x->n; i-- > 0;) {
        x->carries[i] = x->carries[i] || ui_tx_is_transcript_entry(json_at(s->entries, i));
        if (x->carries[i] && x->parent[i] != NONE) x->carries[x->parent[i]] = true;
    }
}

/* forkSiblings: from the entry up through what is journaled between turns to the previous message, every other child at each step
 * that leads to a message; nearest first. The count; `out` may be NULL. */
static size_t fork_siblings(rewind_t *r, const char *entry_id, size_t **out) {
    page_t *p = r->page;
    const session_t *s = r->u->app->session;
    if (!s) return 0;
    if (!p->indexed) index_build(p, s);
    const branches_t *x = &p->index;
    size_t at = (size_t)(uintptr_t)hmap_get(&x->by_id, entry_id), n = 0;
    VEC(size_t) found = {0};
    if (at) at--;
    else return 0;
    for (;;) {
        size_t parent = x->parent[at];
        const size_t *level = parent == NONE ? x->roots.v : x->kids[parent].v;
        size_t count = parent == NONE ? x->roots.n : x->kids[parent].n;
        for (size_t i = 0; i < count; i++) {
            if (level[i] == at || !x->carries[level[i]]) continue;
            n++;
            if (out) vec_push(&found, level[i]);
        }
        if (parent == NONE || ui_tx_is_transcript_entry(json_at(s->entries, parent))) break;
        at = parent;
    }
    if (out) *out = found.v;
    return n;
}

/* the sibling branches of the selected turn, each along its newest child that leads to a message; made once per turn */
static fork_t *columns(rewind_t *r) {
    page_t *p = r->page;
    if (p->selected >= p->main->items.n) return NULL;
    const char *turn_id = p->main->items.v[p->selected].turn_id;
    for (size_t i = 0; i < p->forks.n; i++)
        if (str_eq(p->forks.v[i].turn_id, turn_id)) return &p->forks.v[i];
    fork_t f = {.turn_id = xstrdup(turn_id)};
    size_t *roots = NULL, n = fork_siblings(r, turn_id, &roots);
    const session_t *s = r->u->app->session;
    for (size_t i = 0; i < n; i++) {
        json_t *entries = json_arr();
        char *label = NULL;
        const char *root = json_get_str(json_at(s->entries, roots[i]), "id");
        for (size_t at = roots[i]; at != NONE;) {
            const json_t *e = json_at(s->entries, at);
            if (ui_tx_is_transcript_entry(e)) {
                json_push(entries, json_clone(e));
                if (!label && rewind_is_user_turn(e)) label = rewind_turn_label(e);
            }
            size_t next = NONE;
            for (size_t k = p->index.kids[at].n; k-- > 0 && next == NONE;)
                if (p->index.carries[p->index.kids[at].v[k]]) next = p->index.kids[at].v[k];
            at = next;
        }
        lane_t *l = lane_new(r, entries);
        l->root_id = xstrdup(root);
        l->label = rewind_counted(r, label && *label ? label : root, root);
        vec_push(&f.lanes, l);
        free(label);
    }
    free(roots);
    vec_push(&p->forks, f);
    return &p->forks.v[p->forks.n - 1];
}

/* ---------- the page's state ---------- */

static void changed(rewind_t *r) {
    r->page->rev++;
    tui_component_request_render(&r->base);
}

static void to_main(rewind_t *r, size_t item) {
    page_t *p = r->page;
    p->selected = item;
    p->variant = p->sibling = 0;
}

/* an outline on an item that shows nothing (the empty turn an interrupt leaves last) moves to the nearest that does, above first */
static void settle(rewind_t *r) {
    page_t *p = r->page;
    const lane_t *l = p->main;
    if (p->selected < l->items.n && l->items.v[p->selected].shows) return;
    size_t next = NONE;
    for (size_t i = MIN(p->selected, l->items.n); i-- > 0 && next == NONE;)
        if (l->items.v[i].shows) next = i;
    for (size_t i = p->selected + 1; i < l->items.n && next == NONE; i++)
        if (l->items.v[i].shows) next = i;
    if (next != NONE) to_main(r, next);
}

/* the last item of the turn that holds the entry */
static size_t item_of(const lane_t *l, const char *entry_id) {
    for (size_t i = l->items.n; i-- > 0;) {
        const ui_tx_target_t *t = &l->turns.v[l->items.v[i].turn];
        for (size_t e = 0; e < t->ents.n; e++)
            if (str_eq(json_get_str(json_at(l->entries, t->ents.v[e]), "id"), entry_id)) return i;
    }
    return NONE;
}

/* the whole branch, the outline on the same turn */
static void load_full(rewind_t *r) {
    page_t *p = r->page;
    if (!p->truncated) return;
    lane_t *old = p->main;
    char *turn = p->selected < old->items.n ? xstrdup(old->items.v[p->selected].turn_id) : NULL;
    p->main = lane_new(r, json_clone(r->entries));
    p->truncated = false;
    p->selected = p->main->items.n ? p->main->items.n - 1 : 0;
    for (size_t i = 0; turn && i < p->main->items.n; i++)
        if (str_eq(p->main->items.v[i].turn_id, turn)) {
            p->selected = i;
            break;
        }
    lane_free(old);
    free(turn);
}

static page_t *page(rewind_t *r) {
    if (r->page) return r->page;
    page_t *p = r->page = xcalloc(1, sizeof *p);
    p->rev = 1;
    p->truncated = r->truncated;
    p->main = lane_new(r, r->tail ? json_clone(r->tail) : json_clone(r->entries));
    p->selected = p->main->items.n ? p->main->items.n - 1 : 0;
    if (r->start_at) {
        size_t at = item_of(p->main, r->start_at);
        if (at == NONE && p->truncated) {
            load_full(r);
            at = item_of(p->main, r->start_at);
        }
        if (at != NONE) p->selected = at;
    }
    settle(r);
    return p;
}

static void places_free(places_t *p) {
    for (size_t i = 0; i < p->n; i++) free(p->v[i]);
    vec_free(p);
}

void rewind_page_free(rewind_t *r) {
    page_t *p = r->page;
    if (!p) return;
    lane_free(p->main);
    for (size_t i = 0; i < p->forks.n; i++) {
        for (size_t k = 0; k < p->forks.v[i].lanes.n; k++) lane_free(p->forks.v[i].lanes.v[k]);
        vec_free(&p->forks.v[i].lanes);
        free(p->forks.v[i].turn_id);
    }
    vec_free(&p->forks);
    if (p->indexed) {
        for (size_t i = 0; i < p->index.n; i++) vec_free(&p->index.kids[i]);
        free(p->index.kids), free(p->index.parent), free(p->index.carries);
        vec_free(&p->index.roots);
        hmap_free(&p->index.by_id, NULL);
    }
    places_free(&p->places);
    places_free(&p->old);
    free(p);
    r->page = NULL;
}

/* ---------- the filter ---------- */

/* whether each item of the current path shows and its turn holds every word; the count, `out` per item */
static size_t matches(rewind_t *r, bool **out) {
    lane_t *l = r->page->main;
    char *query = str_lower(ui_input_value(&r->filter));
    strvec_t words = {0};
    for (char *w = strtok(query, " \t\r\n"); w; w = strtok(NULL, " \t\r\n")) strvec_push(&words, w);
    bool *hit = xcalloc(l->items.n ? l->items.n : 1, sizeof *hit), last = false;
    size_t n = 0, turn = NONE;
    for (size_t i = 0; i < l->items.n; i++) {
        if (l->items.v[i].turn != turn) { /* the items of a turn share its text */
            turn = l->items.v[i].turn;
            last = true;
            for (size_t w = 0; w < words.n && last; w++) last = rewind_word_in(turn_text(l, turn), words.v[w]);
        }
        hit[i] = last && l->items.v[i].shows;
        n += hit[i];
    }
    strvec_free(&words);
    free(query);
    *out = hit;
    return n;
}

/* a query that no longer matches the outlined item leaves the newest match above it, else the last */
static void filter_changed(rewind_t *r) {
    if (!blank(ui_input_value(&r->filter))) load_full(r); /* a query searches the whole branch */
    page_t *p = r->page;
    bool *hit;
    size_t n = matches(r, &hit), next = NONE;
    if (n && !(p->selected < p->main->items.n && hit[p->selected])) {
        for (size_t i = MIN(p->selected, p->main->items.n); i-- > 0 && next == NONE;)
            if (hit[i]) next = i;
        for (size_t i = p->main->items.n; i-- > 0 && next == NONE;)
            if (hit[i]) next = i;
        p->selected = next;
    }
    free(hit);
}

static void step_filtered(rewind_t *r, int delta, bool users) {
    page_t *p = r->page;
    bool *hit;
    matches(r, &hit);
    size_t next = NONE;
    for (long i = (long)p->selected + delta; i >= 0 && i < (long)p->main->items.n && next == NONE; i += delta)
        if (hit[i] && (!users || p->main->items.v[i].user)) next = (size_t)i;
    free(hit);
    if (next != NONE) {
        p->selected = next;
    } else if (delta < 0 && p->truncated) {
        load_full(r);
        step_filtered(r, delta, users);
    }
}

/* ---------- keys ---------- */

static void move(rewind_t *r, int delta, bool users) {
    page_t *p = r->page;
    const lane_t *l = p->main;
    for (long i = (long)p->selected + delta; i >= 0 && i < (long)l->items.n; i += delta)
        if (l->items.v[i].shows && (!users || l->items.v[i].user)) {
            to_main(r, (size_t)i);
            return;
        }
    if (delta < 0 && p->truncated) {
        load_full(r);
        move(r, delta, users);
    }
}

static lane_t *active_lane(rewind_t *r) {
    page_t *p = r->page;
    fork_t *f = p->variant ? columns(r) : NULL;
    return f && p->variant <= f->lanes.n ? f->lanes.v[p->variant - 1] : NULL;
}

static void step(rewind_t *r, int delta) {
    page_t *p = r->page;
    const lane_t *l = active_lane(r);
    if (!l) {
        move(r, delta, false);
        return;
    }
    for (long i = (long)p->sibling + delta; i >= 0 && i < (long)l->items.n; i += delta)
        if (l->items.v[i].shows) {
            p->sibling = (size_t)i;
            return;
        }
    if (delta > 0) return;
    p->variant = p->sibling = 0; /* off the top of a sibling branch: to the current path above the fork */
    move(r, -1, false);
}

/* at a fork ← and → slide between its branches only, elsewhere they jump between user turns */
static void slide(rewind_t *r, int delta) {
    page_t *p = r->page;
    fork_t *f = columns(r);
    size_t n = f ? f->lanes.n : 0;
    if (delta < 0 && p->variant) p->variant--;
    else if (delta > 0 && p->variant < n) {
        p->variant++;
        p->sibling = 0;
    } else if (!n) {
        move(r, delta, true);
        return;
    } else return;
}

static void rewind_now(rewind_t *r) {
    page_t *p = r->page;
    const lane_t *l = active_lane(r);
    size_t at = l ? p->sibling : p->selected;
    if (!l) l = p->main;
    if (at >= l->items.n) return;
    if (r->filtering) {
        bool *hit;
        matches(r, &hit);
        bool shown = hit[at];
        free(hit);
        if (!shown) return;
    }
    rewind_finish(r, l->items.v[at].entry_id, l->items.v[at].part);
}

static void unfold(const rewind_t *r, lane_t *l) {
    for (size_t i = 0; i < l->box->children.n; i++)
        if (!strcmp(l->box->children.v[i]->vt->name, "message")) mv_drop_folds((msgview_t *)l->box->children.v[i]);
    find_items(r, l);
}

static void toggle_expanded(rewind_t *r) {
    page_t *p = r->page;
    r->expanded = !r->expanded;
    unfold(r, p->main);
    for (size_t i = 0; i < p->forks.n; i++)
        for (size_t k = 0; k < p->forks.v[i].lanes.n; k++) unfold(r, p->forks.v[i].lanes.v[k]);
    settle(r);
}

static void filter_open(rewind_t *r, bool on) {
    r->filtering = on;
    if (!on) return;
    ui_input_set(&r->filter, "");
    r->page->variant = r->page->sibling = 0;
}

static void filter_key(rewind_t *r, const tui_key_t *k) {
    if (tui_kb(k, "app.tools.expand")) toggle_expanded(r);
    else if (tui_kb(k, "tui.select.up") || tui_key_matches(k, "left")) step_filtered(r, -1, tui_key_matches(k, "left"));
    else if (tui_kb(k, "tui.select.down") || tui_key_matches(k, "right")) step_filtered(r, 1, tui_key_matches(k, "right"));
    else if (tui_key_matches(k, "backspace") && !*ui_input_value(&r->filter)) filter_open(r, false);
    else {
        char *before = xstrdup(ui_input_value(&r->filter));
        if (sheet_line_key(&r->filter, k) && strcmp(before, ui_input_value(&r->filter)) != 0) filter_changed(r);
        free(before);
    }
}

bool rewind_page_key(rewind_t *r, const tui_key_t *k) {
    page(r);
    int64_t until = r->escape_until;
    r->escape_until = 0;
    if (tui_key_matches(k, "escape") && mono_ms() < until) return true;
    const char *text = tui_key_text(k);
    if (tui_kb(k, "tui.select.cancel")) {
        if (!r->filtering) {
            rewind_cancel(r);
            return true;
        }
        filter_open(r, false);
    } else if (tui_kb(k, "tui.select.confirm")) {
        rewind_now(r);
        if (r->done) return true;
    } else if (r->filtering) filter_key(r, k);
    else if (tui_kb(k, "app.tools.expand")) toggle_expanded(r);
    else if (str_eq(text, "f")) filter_open(r, true);
    else if (tui_kb(k, "tui.select.up")) step(r, -1);
    else if (tui_kb(k, "tui.select.down")) step(r, 1);
    else if (tui_key_matches(k, "left")) slide(r, -1);
    else if (tui_key_matches(k, "right")) slide(r, 1);
    else if (str_eq(text, "a") || str_eq(text, "A")) load_full(r);
    else return false;
    changed(r);
    return true;
}

/* ---------- events ---------- */

/* the outline moves to a clicked item, as stepping there would */
static void pick(rewind_t *r, const lane_t *l, size_t item) {
    page_t *p = r->page;
    if (item >= l->items.n) return;
    if (l == p->main) {
        if (p->variant || p->selected != item) to_main(r, item);
        return;
    }
    fork_t *f = columns(r);
    for (size_t i = 0; f && i < f->lanes.n; i++) {
        if (f->lanes.v[i] != l) continue;
        p->variant = i + 1;
        p->sibling = item;
    }
}

/* what a node of a block sent: a click outlines its item; what the turn's own controls ask for is done here where it can be, and
 * the rest (folding, copying) by the block itself */
static bool place_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    place_t *at = ud;
    rewind_t *r = at->r;
    const char *a = ev->type == TUI_EV_ACTION && ev->act ? ev->act : "";
    if (r->done) return true;
    if (!at->own_click && !strcmp(a, PICK)) {
        pick(r, at->lane, at->item);
        changed(r);
        return true;
    }
    size_t len = strlen(a);
    if (len > 5 && !strcmp(a + len - 5, "-turn")) {
        if (at->item >= at->lane->items.n) return true;
        pick(r, at->lane, at->item);
        changed(r);
        if (!strcmp(a, "edit-turn")) rewind_now(r); /* before the prompt, which goes to the composer */
        else if (!strcmp(a, "retry-turn")) rewind_turn(r, "retry", at->lane->items.v[at->item].turn_id);
        else if (!strcmp(a, "fork-turn")) rewind_turn(r, "fork", at->lane->turns.v[at->lane->items.v[at->item].turn].entry_id);
        return true;
    }
    bool took = at->handlers.on_event && at->handlers.on_event(n, ev, at->handlers.ud);
    if (took) changed(r);
    return took;
}

static bool fork_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    rewind_t *r = ud;
    const char *key = tui_node_key(n);
    if (!dock_click(ev, FORK_PICK) || !key || r->done) return false;
    const lane_t *l = r->page->main;
    for (size_t i = 0; i < l->items.n; i++)
        if (str_eq(l->items.v[i].turn_id, key + strlen("fork:"))) {
            pick(r, l, i);
            break;
        }
    changed(r);
    return true;
}

static bool page_event(tui_node_t *n, const tui_event_t *ev, void *ud) {
    UNUSED(n);
    rewind_t *r = ud;
    if (r->done || !r->page) return true;
    if (dock_click(ev, "rewind")) rewind_now(r);
    else if (dock_click(ev, "cancel")) {
        if (r->filtering) filter_open(r, false);
        else rewind_cancel(r);
    } else if (r->filtering && ov_input_event(&r->filter, ev, false)) {
        if (!blank(ui_input_value(&r->filter))) load_full(r); /* an edit in place: the query changes, the outline stays */
    } else return false;
    if (!r->done) changed(r);
    return true;
}

/* ---------- the turns ---------- */

/* markedNode: the node as the page shows it, marked where it stands, a click on it outlining its item */
static void place(rewind_t *r, tui_node_t *n, lane_t *l, size_t item, const char *mark) {
    place_t *at = xcalloc(1, sizeof *at);
    const json_t *acts = json_get(tui_node_props(n), "actions");
    const tui_handlers_t *h = tui_node_handlers(n);
    *at = (place_t){.r = r, .lane = l, .item = item, .own_click = json_get(acts, "click") != NULL};
    if (h) at->handlers = *h;
    vec_push(&r->page->places, at);
    tui_node_set_str(n, "mark", mark);
    if (item < l->items.n && !at->own_click) {
        json_t *with = acts ? json_clone(acts) : json_obj();
        json_set_str(with, "click", PICK);
        tui_node_set(n, "actions", with);
    }
    tui_node_set_handlers(n, &(tui_handlers_t){.on_event = place_event, .ud = at});
    /* Tern follows the mark by itself; where the page opens on the latest turn, one taller than the pane shows its end */
    if (str_eq(mark, "pick")) tui_node_set_reveal(n, (tui_reveal_t){.at = r->start_at ? TUI_REVEAL_START : TUI_REVEAL_END});
}

static size_t part_item(const lane_t *l, size_t block, const tui_node_t *part) {
    if (part_index(part) < 0) return NONE;
    for (size_t i = l->owner[block]; i != NONE && l->items.v[i].block == block; i--) {
        if (str_eq(l->items.v[i].key, tui_node_key(part))) return i;
        if (!i) break;
    }
    return NONE;
}

/* the note before a turn where branches part: how many; a click outlines the turn */
static void fork_marker(rewind_t *r, tui_node_t *out, const char *turn_id) {
    size_t n = fork_siblings(r, turn_id, NULL) + 1;
    if (n < 2) return;
    char *key = xasprintf("fork:%s", turn_id), *title = xasprintf("%zu branches here", n), count[24];
    snprintf(count, sizeof count, "%zu", n);
    tui_node_t *t = msg_spans(out, key, "omp.rewind.fork", msg_span(msg_span(NULL, tui_sym("icon.branch"), "icon"), count, "dim"));
    tui_node_set_str(t, "wrap", "none");
    tui_node_set_str(t, "title", title);
    msg_click(t, FORK_PICK);
    tui_node_set_handlers(t, &(tui_handlers_t){.on_event = fork_event, .ud = r});
    free(key), free(title);
}

/* the lane's blocks from `from` up to `to`, marked for the item `picked` (NONE: none): bare above it, `drop` on what follows */
static void run(rewind_t *r, tui_node_t *out, lane_t *l, size_t from, size_t to, size_t picked, const char *stripped) {
    const item_t *target = picked < l->items.n ? &l->items.v[picked] : NULL;
    bool after = false;
    size_t turn = 0;
    for (size_t b = from; b < to; b++) {
        while (turn < l->turns.n && l->turns.v[turn].start < b) turn++;
        if (!l->root_id && turn < l->turns.n && l->turns.v[turn].start == b && !str_eq(l->turns.v[turn].turn_id, stripped))
            fork_marker(r, out, l->turns.v[turn].turn_id);
        tui_node_t *n = block_node(r, l, b);
        if (!n) continue;
        size_t item = l->owner[b];
        bool here = target && target->block == b, below = false;
        for (size_t c = 0; is_reply(n) && c < tui_node_count(n); c++) {
            size_t part = part_item(l, b, tui_node_at(n, c));
            if (part == NONE) continue;
            place(r, tui_node_at(n, c), l, part, here && part == picked ? "pick" : here && below ? "drop" : NULL);
            below = below || part == picked;
        }
        place(r, n, l, item, here ? (target->key[0] ? NULL : "pick") : after ? "drop" : NULL);
        after = after || here;
        tui_node_add(out, n);
    }
}

static void filtered(rewind_t *r, tui_node_t *out) {
    page_t *p = r->page;
    lane_t *l = p->main;
    bool *hit;
    size_t n = matches(r, &hit), turn = NONE;
    for (size_t i = 0; i < l->items.n; i++) {
        if (!hit[i] || l->items.v[i].turn == turn) continue;
        turn = l->items.v[i].turn;
        for (size_t b = l->turns.v[turn].start; b < l->turns.v[turn].end; b++) {
            tui_node_t *node = block_node(r, l, b);
            if (!node) continue;
            const item_t *sel = p->selected < l->items.n && hit[p->selected] ? &l->items.v[p->selected] : NULL;
            bool here = sel && sel->block == b;
            for (size_t c = 0; is_reply(node) && c < tui_node_count(node); c++) {
                size_t part = part_item(l, b, tui_node_at(node, c));
                if (part != NONE) place(r, tui_node_at(node, c), l, part, here && part == p->selected ? "pick" : NULL);
            }
            place(r, node, l, l->owner[b], here && !sel->key[0] ? "pick" : NULL);
            tui_node_add(out, node);
        }
    }
    free(hit);
    if (n) return;
    char *text = xasprintf("No turns match \"%s\"", ui_input_value(&r->filter));
    msg_spans(out, NULL, "omp.rewind.empty", msg_span(NULL, text, "muted"));
    free(text);
}

/* one branch of the strip, its head `⎇ 2/3 · label` */
static tui_node_t *branch(tui_node_t *strip, const char *key, size_t index, size_t count, const char *label, bool active) {
    tui_node_t *col = msg_node(strip, "col", key, "omp.rewind.branch");
    tui_node_set_str(col, "gap", "lg");
    if (active) tui_node_set_str(col, "tone", "accent");
    char *icon = xasprintf("%s ", tui_sym("icon.branch")), *at = xasprintf("%zu/%zu", index + 1, count), *name = xasprintf("%s%s", tui_sym("sep.dot"), label);
    json_t *head = msg_span(msg_span(NULL, icon, active ? "accent" : "dim"), at, active ? "accent" : "dim");
    tui_node_set_str(msg_spans(col, NULL, "omp.rewind.branch.head", msg_span(head, name, active ? "strong" : "dim")), "wrap", "none");
    free(icon), free(at), free(name);
    return col;
}

static void turns(rewind_t *r, tui_node_t *out) {
    page_t *p = r->page;
    lane_t *l = p->main;
    if (r->filtering) {
        filtered(r, out);
        return;
    }
    if (p->truncated) {
        tui_node_t *row = msg_node(out, "row", "earlier", "omp.rewind.earlier");
        tui_node_set_str(row, "gap", "xs");
        tui_node_set_str(row, "align", "center");
        dock_kbd(row, NULL, "a");
        msg_spans(row, NULL, NULL, msg_span(NULL, "load earlier turns", "muted"));
    }
    fork_t *f = columns(r);
    size_t blocks = l->box->children.n;
    if (!f || !f->lanes.n) {
        run(r, out, l, 0, blocks, p->selected, NULL);
        return;
    }
    /* what the branches share at full width, then the branches side by side */
    const ui_tx_target_t *turn = &l->turns.v[l->items.v[p->selected].turn];
    run(r, out, l, 0, turn->start, NONE, turn->turn_id);
    tui_node_t *strip = msg_node(out, "row", "strip", "omp.rewind.strip");
    tui_node_set_str(strip, "gap", "lg");
    tui_node_set_str(strip, "align", "start");
    char *current = rewind_counted(r, "current", turn->turn_id);
    run(r, branch(strip, "current", 0, f->lanes.n + 1, current, !p->variant), l, turn->start, blocks, p->variant ? NONE : p->selected, turn->turn_id);
    free(current);
    for (size_t i = 0; i < f->lanes.n; i++) {
        lane_t *side = f->lanes.v[i];
        bool active = p->variant == i + 1;
        run(r, branch(strip, side->root_id, i + 1, f->lanes.n + 1, side->label, active), side, 0, side->box->children.n, active ? p->sibling : NONE, NULL);
    }
}

/* ---------- the bar ---------- */

static tui_node_t *hint(tui_node_t *hints, const char *a, const char *b, const char *label) {
    tui_node_t *row = msg_node(hints, "row", NULL, NULL);
    tui_node_set_str(row, "align", "center");
    tui_node_set_str(row, "gap", "xs");
    dock_kbd(row, NULL, a);
    if (b) dock_kbd(row, NULL, b);
    msg_spans(row, NULL, NULL, msg_span(NULL, label, "muted"));
    return row;
}

static void counter(rewind_t *r, tui_node_t *bar) {
    page_t *p = r->page;
    const lane_t *l = active_lane(r);
    char *text;
    bool none = false;
    if (r->filtering) {
        bool *hit;
        size_t n = matches(r, &hit), at = 0;
        none = !n;
        for (size_t i = 0; i <= p->selected && i < p->main->items.n; i++) at += hit[i];
        bool on = p->selected < p->main->items.n && hit[p->selected];
        text = none ? xstrdup("no matches") : on ? xasprintf("%zu/%zu", at, n) : xasprintf("-/%zu", n);
        free(hit);
    } else if (l) text = xasprintf("%zu/%zu", p->sibling + 1, l->items.n);
    else text = xasprintf("%zu/%zu", p->selected + 1, p->main->items.n);
    tui_node_set_str(msg_spans(bar, NULL, NULL, msg_span(NULL, text, none ? "error" : "dim")), "wrap", "none");
    free(text);
}

static void button(tui_node_t *actions, const char *act, const char *label, const char *key, const char *tone) {
    char *title = dock_tooltip(label, key);
    ov_button(actions, act, label, &(ov_button_t){.title = title, .tone = tone, .keycap = key});
    free(title);
}

static void add_bar(rewind_t *r, tui_node_t *out) {
    page_t *p = r->page;
    tui_node_t *bar = msg_node(out, "row", NULL, "omp.rewind.bar");
    tui_node_set_str(bar, "align", "center");
    tui_node_set_str(bar, "gap", "md");
    tui_node_set_bool(bar, "wrap", true);
    char *icon = xasprintf("%s ", tui_sym("icon.rewind"));
    tui_node_set_str(msg_spans(bar, NULL, NULL, msg_span(msg_span(NULL, icon, "accent"), "Rewind", "strong")), "wrap", "none");
    free(icon);
    if (r->filtering) {
        tui_node_t *in = ov_input(bar, NULL, &r->filter, "words\xe2\x80\xa6", false);
        tui_node_set_str(in, "prompt", "filter: ");
        tui_node_set_bool(in, "sendable", false);
    }
    counter(r, bar);
    const fork_t *f = r->filtering ? NULL : columns(r);
    tui_node_t *hints = ov_hints(bar, NULL);
    hint(hints, dock_key("tui.select.up", "up"), dock_key("tui.select.down", "down"), "step");
    hint(hints, "left", "right", f && f->lanes.n ? "branches" : "user turns");
    if (!r->filtering) hint(hints, "f", NULL, "filter");
    if (!r->filtering && p->truncated) hint(hints, "a", NULL, "earlier turns");
    tui_node_t *actions = ov_actions(bar);
    button(actions, "cancel", r->filtering ? "Show all" : "Cancel", dock_key("tui.select.cancel", "escape"), NULL);
    button(actions, "rewind", "Rewind here", dock_key("tui.select.confirm", "enter"), "accent");
}

/* ---------- the page ---------- */

uint64_t rewind_version(tui_component_t *c, int width) {
    UNUSED(width);
    rewind_t *r = (rewind_t *)c;
    return tui_native_rendering() ? page(r)->rev : 0;
}

tui_node_t *rewind_describe(tui_component_t *c) {
    rewind_t *r = (rewind_t *)c;
    if (!tui_native_rendering()) return NULL;
    page_t *p = page(r);
    places_free(&p->old); /* the nodes on the page still name those in `places` until this description is folded in */
    p->old = p->places;
    memset(&p->places, 0, sizeof p->places);
    tui_node_t *n = msg_node(NULL, "overlay", NULL, "omp.app.screen");
    json_t *opts = json_obj();
    json_set_str(opts, "role", "omp.rewind");
    json_set_int(opts, "dock", 1);
    tui_node_set_str(n, "size", "full");
    tui_node_set(n, "page", opts);
    ov_handle(n, c, page_event);
    turns(r, n);
    add_bar(r, n);
    return n;
}

/* the bar has the keys */
tui_node_t *rewind_focus(tui_component_t *c) { return tui_node_at(c->node, tui_node_count(c->node) - 1); }
