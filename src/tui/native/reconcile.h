/* reconcile.h - the native reconciler: a node tree -> minimal frame ops (port of omp
 * packages/tui/src/native/reconcile.ts).
 *
 * Every described node keeps a record: its wire id, the props last sent and the node revisions last seen. A pass compares
 * revisions on the way down, so an unchanged subtree is skipped without walking it.
 *
 * - Ids come from keypaths: the structural parent's id, `/`, then the node's key or child index (`^` before it when
 *   hoisted). An id still in use (a deferred delete, a moved node) gets a `~n` suffix. A record keeps its id while its node
 *   lives, wherever it moves.
 * - Children match by node first; a node replacing a retired one at the slot it was last placed at with the same kind takes
 *   over its record, whatever id the record was born with. Matched children that left the longest stable run are moved
 *   before their next sibling; new ones are added whole.
 * - Deletes wait for the end of the frame, so nodes moved out of a deleted subtree survive.
 * - `overlay` and `picker` nodes in main and dock are hoisted into layer, ahead of its own nodes, in document order.
 * - A settled top-level main node gets `settle` and keeps only a fingerprint of what was sent. When it changes after all it
 *   is described again under its id, unless it describes the same.
 * - `canvas` nodes become `rows` painted at the surface width. Like omp, a new width alone does not repaint a settled one:
 *   touch the node (tui_node_touch) when it should follow.
 *
 * An overlay or picker anchor is `{"node": <keypath>, "side"}` or `{"caret": <keypath>, "query"?}`, the keypath relative to
 * its structural parent; `node` may also be a number, the tui_node_id() of a node anywhere on the surface.
 */
#ifndef OMC_TUI_NATIVE_RECONCILE_H
#define OMC_TUI_NATIVE_RECONCILE_H

#include "core/core.h"
#include "core/json.h"
#include "tui/node.h"

typedef struct tsp_recon tsp_recon_t;

/* What a region shows: the children [from, to) of `node`, each replaced by map(child) when given. */
typedef struct {
    tui_node_t *node;
    size_t from, to; /* `to` past the end: up to the last child */
    tui_node_t *(*map)(tui_node_t *n);
} tsp_view_t;

typedef struct {
    void (*views)(void *ud, tsp_view_t out[TUI_REGIONS]);
    tui_node_t *(*focused)(void *ud);
    int (*cols)(void *ud);
    int (*rows)(void *ud);
    bool (*feature)(void *ud, const char *name);
    void *ud;
} tsp_recon_env_t;

typedef enum {
    TSP_OP_ADD, TSP_OP_SET, TSP_OP_TEXT, TSP_OP_SPLICE, TSP_OP_MOVE, TSP_OP_DEL, TSP_OP_SETTLE, TSP_OP_FOCUS, TSP_OP_REVEAL,
    TSP_OP_SCROLL
} tsp_op_kind_t;

typedef struct {
    tsp_op_kind_t kind;
    char *id;              /* focus: NULL for nothing */
    char *parent, *before; /* add, move; `before` NULL: last */
    char *rest;            /* the elements after those as JSON, NULL when there are none */
    size_t rest_len;
} tsp_op_t;
typedef VEC(tsp_op_t) tsp_ops_t;

void tsp_op_write(sb_t *b, const tsp_op_t *op); /* `["set","main/0",{...}]` */
void tsp_op_free(tsp_op_t *op);
void tsp_ops_free(tsp_ops_t *ops);

/* `root`: the surface's wire id, which the regions hang off */
tsp_recon_t *tsp_recon_new(const char *root, const tsp_recon_env_t *env);
void tsp_recon_free(tsp_recon_t *r);

/* whether a frame would have something to look at */
bool tsp_recon_dirty(const tsp_recon_t *r);
/* moves with every change the surface shows: whether input changed anything */
uint64_t tsp_recon_stamp(const tsp_recon_t *r);
/* Appends the ops that bring the terminal's document to the tree's current state, and the blobs they name. */
void tsp_recon_frame(tsp_recon_t *r, tsp_ops_t *ops, strvec_t *blobs);

/* the wire id `n` is described under, NULL when it is not (borrowed) */
const char *tsp_recon_id(const tsp_recon_t *r, const tui_node_t *n);
/* the node a wire id names, NULL for unknown ids and nodes that are gone */
tui_node_t *tsp_recon_node(const tsp_recon_t *r, const char *id);
/* a described id lost its node while the frame replacing it is pending */
bool tsp_recon_awaits_rebind(const tsp_recon_t *r, const char *id);
/* The key (or index) of the child of `id` that wire id `item` names (a list's selection), owned; `item` itself when it
 * names no child (a picker's item ids). */
char *tsp_recon_item_key(const tsp_recon_t *r, const char *id, const char *item);

/* forget everything sent (the terminal lost the surface): the next frame describes it all again */
void tsp_recon_reset(tsp_recon_t *r);
/* the same over a document the terminal still holds in an unknown state: the next frame deletes the regions first */
void tsp_recon_resync(tsp_recon_t *r);
/* the terminal dropped dock and layer (`x keep:true`): the next frame adds them again */
void tsp_recon_drop_live(tsp_recon_t *r);
/* main shows another document: its next pass describes it under fresh ids, so the terminal starts at its end */
void tsp_recon_renew(tsp_recon_t *r);
/* describe the settled block holding `n` again though it looks the same */
void tsp_recon_redescribe(tsp_recon_t *r, const tui_node_t *n);
/* The terminal evicted settled main blocks: never describe or name them again. Those it evicted while the surface was
 * `covered` made room for what covers it: the next pass, once it shows again, describes them anew. With `gone` (frames are
 * still queued): the ids lost with them, each with the id of the next sibling that stays (owned, or NULL). */
void tsp_recon_forget(tsp_recon_t *r, const strvec_t *ids, bool covered, hmap_t *gone);
/* describe the evicted blocks main still holds again: it was cut short enough to fit */
void tsp_recon_restore_evicted(tsp_recon_t *r);

#endif
