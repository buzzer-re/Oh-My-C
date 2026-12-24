/* node.h - the retained UI tree both backends render (port of omp packages/tui/src/node.ts, surface.ts, events.ts and
 * dispatch.ts).
 *
 * A node is a TSP kind (or `canvas`) with JSON props and children. The terminal backend paints it with the painter of its
 * role or kind (tui/paint.h); the native backend describes it to a Tern terminal as it is (tui/native/).
 *
 * omp's nodes are reactive. Here a component describes itself again when its state changes and folds the description
 * into the retained tree with tui_node_patch(): nodes keep their identity (hence their wire ids, caches and running
 * animations), and only what differs is marked changed.
 *
 * Text offsets in props and events are UTF-16 code units, as on the wire. UI thread only.
 */
#ifndef OMC_TUI_NODE_H
#define OMC_TUI_NODE_H

#include "core/core.h"
#include "core/json.h"
#include "tui/keys.h"

typedef struct tui_node tui_node_t;
typedef struct tui_surface tui_surface_t;

/* ---------- events (events.ts) ---------- */

typedef enum {
    TUI_EV_TOGGLE,       /* on: collapsed; item: a tree item or menu item, when given */
    TUI_EV_SELECT,       /* item */
    TUI_EV_ACTIVATE,     /* item */
    TUI_EV_RANGE,        /* from, to: entries a windowed picker asks for */
    TUI_EV_ACTION,       /* act, value, mods, on: a menu check row's new state (has_on) */
    TUI_EV_CHANGE,       /* item, json: the typed value, JSON null resets to the default */
    TUI_EV_EDIT,         /* from, to, text, cursor, len, paste */
    TUI_EV_UNDO,
    TUI_EV_SEND,         /* text */
    TUI_EV_HOLD,         /* item: the held key as listed, on */
    TUI_EV_FOCUS,
    TUI_EV_DOC_CHANGE,   /* text: the full new source */
    TUI_EV_COMMENT,      /* text: the quote, from: its offset, value: the note */
    TUI_EV_COMMENT_NOTE, /* item: the comment, value: the note */
    TUI_EV_UNCOMMENT,    /* item: the comment */
    TUI_EV_EDITING,      /* on */
} tui_ev_type_t;

/* Borrowed for the call. `key` is the keypath of the node the event names, below its region. */
typedef struct {
    tui_ev_type_t type;
    const char *key, *item, *act, *value, *text;
    size_t text_len;
    int64_t from, to, cursor, len;
    const strvec_t *mods;
    const json_t *json;
    bool on, has_on, paste;
} tui_event_t;

/* `on_event` returns true when it took the event, else the event goes on to the parent; keys and pastes likewise. */
typedef struct {
    bool (*on_event)(tui_node_t *n, const tui_event_t *ev, void *ud);
    bool (*on_key)(tui_node_t *n, const tui_key_t *k, void *ud);
    bool (*on_paste)(tui_node_t *n, const char *text, size_t len, void *ud);
    void *ud;
} tui_handlers_t;

/* ---------- nodes (node.ts) ---------- */

typedef enum { TUI_REVEAL_NONE, TUI_REVEAL_START, TUI_REVEAL_END, TUI_REVEAL_NEAREST } tui_reveal_at_t;
/* `n` 0: revealed once, when added; else revealed again whenever it changes */
typedef struct {
    tui_reveal_at_t at;
    int64_t n;
} tui_reveal_t;
/* `by`: "line-up", "line-down", "page-up", "page-down", "start", "end" (static string); applied whenever `n` changes */
typedef struct {
    const char *by;
    int64_t n;
} tui_scroll_req_t;

/* Terminal drawing TSP cannot express, and the bridge for components not described yet: the native backend sends the
 * same rows as a `rows` node. `paint` appends owned rows, none wider than `width`. A canvas narrower than the terminal
 * names its width in a `cols` prop (natively only: a terminal's painters give it its room). */
typedef struct {
    void (*paint)(tui_node_t *n, int width, strvec_t *out, void *ud);
    bool (*mouse)(tui_node_t *n, const tui_key_t *k, int row, int col, void *ud); /* optional; zero-based canvas cell */
    void (*free_ud)(void *ud);
    void *ud;
} tui_canvas_t;

/* A new node with one reference, no props and no children. `kind` is a TSP kind or "canvas". */
tui_node_t *tui_node_new(const char *kind);
tui_node_t *tui_node_canvas(const tui_canvas_t *canvas);
tui_node_t *tui_node_ref(tui_node_t *n);
void tui_node_unref(tui_node_t *n); /* the last reference disposes it and releases its children */

const char *tui_node_kind(const tui_node_t *n);
uint64_t tui_node_id(const tui_node_t *n); /* unique per instance */
tui_node_t *tui_node_parent(const tui_node_t *n);
const tui_canvas_t *tui_node_canvas_of(const tui_node_t *n); /* NULL unless a canvas */

/* Props as sent, except `term` (facts only the terminal's painters read), which never reaches the wire. Setters take
 * ownership, compare with what is there and mark the node changed only when it differs. NULL removes a prop. */
const json_t *tui_node_props(const tui_node_t *n); /* always an object */
void tui_node_set_props(tui_node_t *n, json_t *props);
void tui_node_set(tui_node_t *n, const char *prop, json_t *val);
void tui_node_set_str(tui_node_t *n, const char *prop, const char *s);
void tui_node_set_int(tui_node_t *n, const char *prop, int64_t v);
void tui_node_set_bool(tui_node_t *n, const char *prop, bool v);
/* appends to a text kind's `text` without copying what is there: a streaming answer goes out as an `append` */
void tui_node_append_text(tui_node_t *n, const char *s, size_t len);
const char *tui_node_role(const tui_node_t *n); /* `role`, else `term.role`; NULL when unset */
bool tui_node_hidden(const tui_node_t *n);

/* identity among siblings; NULL: the child index */
void tui_node_set_key(tui_node_t *n, const char *key);
const char *tui_node_key(const tui_node_t *n);
void tui_node_set_reveal(tui_node_t *n, tui_reveal_t r);
tui_reveal_t tui_node_reveal(const tui_node_t *n);
void tui_node_set_scroll(tui_node_t *n, tui_scroll_req_t s);
tui_scroll_req_t tui_node_scroll(const tui_node_t *n);
void tui_node_set_handlers(tui_node_t *n, const tui_handlers_t *h); /* copied */
const tui_handlers_t *tui_node_handlers(const tui_node_t *n);

/* Children. Adding takes over the caller's reference; a node has one parent at a time (adding moves it). */
size_t tui_node_count(const tui_node_t *n);
tui_node_t *tui_node_at(const tui_node_t *n, size_t i);
void tui_node_add(tui_node_t *n, tui_node_t *child);
void tui_node_insert(tui_node_t *n, size_t at, tui_node_t *child);
void tui_node_remove(tui_node_t *n, tui_node_t *child); /* drops the parent's reference */
void tui_node_clear(tui_node_t *n);

/* Folds the new description `fresh` (consumed) into `n`, which must be of the same kind: props, handlers, key, reveal and
 * scroll are taken over; children are matched by key, unkeyed ones by index, and patched in turn when their kinds
 * agree, else replaced. A canvas takes over the new paint function and counts as changed. */
void tui_node_patch(tui_node_t *n, tui_node_t *fresh);
/* something a canvas draws from changed */
void tui_node_touch(tui_node_t *n);

/* Change tracking. `rev` moves when the node's own props, children, key, reveal or scroll change; `tree_rev` also when
 * anything below it does. */
uint64_t tui_node_rev(const tui_node_t *n);
uint64_t tui_node_tree_rev(const tui_node_t *n);

/* Per-node state of a backend, freed with the node (paint cache, reconciler record, widget state). `slot` is a static
 * address that names the owner. */
void *tui_node_slot(const tui_node_t *n, const void *slot);
void tui_node_set_slot(tui_node_t *n, const void *slot, void *val, void (*free_val)(void *));

/* A main-region block is final: it will not change again. The terminal backend may commit it to scrollback, the native one
 * sends `settle`. A later change is still honoured (history is replayed, the block is sent again). */
void tui_node_settle(tui_node_t *n);
bool tui_node_settled(const tui_node_t *n);
bool tui_node_is_modal_overlay(const tui_node_t *n);

/* ---------- surface (surface.ts) ---------- */

typedef enum { TUI_REGION_MAIN, TUI_REGION_DOCK, TUI_REGION_LAYER, TUI_REGIONS } tui_region_t;

tui_surface_t *tui_surface_new(void);
void tui_surface_free(tui_surface_t *s);
/* a `col` whose children are the region's nodes; it is never painted or described itself */
tui_node_t *tui_surface_region(const tui_surface_t *s, tui_region_t r);
void tui_surface_focus(tui_surface_t *s, tui_node_t *n); /* NULL: nothing has the keys */
tui_node_t *tui_surface_focused(const tui_surface_t *s); /* NULL once the node left the surface */
/* natively: draw the regions on a temporary screen while the terminal keeps the inline document under it */
void tui_surface_set_cover_inline(tui_surface_t *s, bool on);
bool tui_surface_cover_inline(const tui_surface_t *s);
/* called once when an unchanged surface changes (tree, focus, cover); the backend asks for a frame */
void tui_surface_on_change(tui_surface_t *s, void (*fn)(void *ud), void *ud);
void tui_surface_clear_changed(tui_surface_t *s);

/* ---------- dispatch (dispatch.ts) ---------- */

/* `n`'s keypath below its region (key or child index per level, joined by `/`); owned */
char *tui_node_keypath(const tui_node_t *n);
/* deliver to `n`, then to the nearest ancestor that takes it; true when one did */
bool tui_node_bubble(tui_node_t *n, const tui_event_t *ev);
bool tui_node_bubble_key(tui_node_t *n, const tui_key_t *k);
bool tui_node_bubble_paste(tui_node_t *n, const char *text, size_t len);
/* `act=ref` split into its name (owned) and ref; *ref is "" without one, and points into `ev` */
char *tui_event_act(const tui_event_t *ev, const char **ref);

#endif
