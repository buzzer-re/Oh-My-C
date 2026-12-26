/* paint.h - how the terminal backend turns a node into rows (port of omp packages/tui/src/term/paint.ts and widgets.ts).
 *
 * Every kind has a painter, and a role may override it, like a CSS class (omp's `ui/styles` looks). A painter reads the
 * node's props, paints children through tui_paint_child() and fills a block. It never writes to the terminal and keeps
 * no cache of its own.
 *
 * Blocks are cached per node and size. omp's cache follows the reactive reads of a painter; here the context notes which
 * inputs were read (theme, clock, focus, hover, motion, images), so a block is painted again only when its subtree
 * changed or one of those inputs moved. Read them only through the context.
 */
#ifndef OMC_TUI_PAINT_H
#define OMC_TUI_PAINT_H

#include "tui/node.h"
#include "tui/theme.h"

/* a rectangle of a block that a mouse event resolves to */
typedef struct {
    int row, col, width, height;
    tui_node_t *node; /* borrowed */
    char *item, *act; /* owned, optional */
} tui_hit_t;

typedef struct {
    strvec_t rows; /* none wider than the width given */
    int cursor_row, cursor_col; /* the focused editor's caret; row -1: none */
    VEC(tui_hit_t) hits;
    int stable;     /* leading rows that can no longer change while the node streams: may enter scrollback early */
    int covering;   /* rows of a dock block drawn over the transcript instead of taking room from it (a popup) */
    int heading;    /* leading rows that name the block: kept when only part of it is shown */
    bool fittable;  /* a dock block that may be given a fixed height when the dock outgrows the screen (a waiting ask) */
} tui_block_t;

typedef struct tui_paint tui_paint_t;         /* the context of one paint call */
typedef struct tui_paint_env tui_paint_env_t; /* theme, clock, focus, hover, images; one per terminal backend */
typedef void (*tui_painter_fn)(tui_node_t *n, tui_paint_t *cx, tui_block_t *out);

/* later registrations replace earlier ones; a prefix role also matches `role.*` below it, the nearest one winning */
void tui_painter_define(const char *kind, tui_painter_fn fn);
void tui_painter_define_role(const char *kind, const char *role, bool prefix, tui_painter_fn fn);
tui_painter_fn tui_painter_for(const tui_node_t *n);

int tui_paint_width(const tui_paint_t *cx);
int tui_paint_height(const tui_paint_t *cx); /* rows allotted by the parent; -1: the natural height */
const tui_theme_t *tui_paint_theme(tui_paint_t *cx);
/* The animation clock in ms: reading it repaints this block on every tick, at 20 Hz when `smooth`, else at the spinner's. */
int64_t tui_paint_now(tui_paint_t *cx, bool smooth);
/* the same clock without asking for ticks: the block is painted again in the first frame of each second that something else draws */
int64_t tui_paint_seconds(tui_paint_t *cx);
bool tui_paint_focused(tui_paint_t *cx, const tui_node_t *n);
/* what the pointer is over inside `n`'s hits; false when it is elsewhere */
bool tui_paint_hovered(tui_paint_t *cx, const tui_node_t *n, const char **item, const char **act);
bool tui_paint_reduce_motion(tui_paint_t *cx);
int tui_paint_spinner_interval(tui_paint_t *cx); /* ms per frame; 0: spinners stand still */
/* Runs `fn` for `n` in this paint call, at another width and, when `still`, with motion off; children are painted under
 * the terminal's own setting. */
void tui_paint_with(tui_paint_t *cx, tui_painter_fn fn, tui_node_t *n, int width, bool still, tui_block_t *out);
bool tui_paint_still(const tui_paint_t *cx); /* motion is off for this painter, whatever the terminal's setting */
/* The child's block at a size (cached; valid until this painter returns). A hidden node has no rows. */
const tui_block_t *tui_paint_child(tui_paint_t *cx, tui_node_t *child, int width, int height);
/* appends a child's block below what `out` has, `col` columns in: rows, cursor, hits, stable, covering and heading */
void tui_block_append(tui_block_t *out, const tui_block_t *child, int col);
/* a mouse target (`item` and `act` copied), and all of a child's, moved down and right */
void tui_block_hit(tui_block_t *out, int row, int col, int width, int height, tui_node_t *n, const char *item, const char *act);
void tui_block_hits(tui_block_t *out, const tui_block_t *child, int row, int col);

/* ---------- the backend's side ---------- */

tui_paint_env_t *tui_paint_env_new(void);
void tui_paint_env_free(tui_paint_env_t *env);
void tui_paint_env_set_now(tui_paint_env_t *env, int64_t now_ms);
void tui_paint_env_set_focus(tui_paint_env_t *env, const tui_node_t *n);
void tui_paint_env_set_hover(tui_paint_env_t *env, const tui_node_t *n, const char *item, const char *act);
void tui_paint_env_set_motion(tui_paint_env_t *env, bool reduce, int spinner_interval_ms);
void tui_paint_env_bump(tui_paint_env_t *env); /* theme, symbols, images or cell size changed: nothing cached holds */
/* A node of a kind without a painter is a programming error and aborts: every kind has one. */
const tui_block_t *tui_paint_node(tui_paint_env_t *env, tui_node_t *n, int width, int height);
/* `n`'s block at a size is in the cache and still right */
bool tui_paint_holds(const tui_paint_env_t *env, const tui_node_t *n, int width, int height);
/* Keeps that block and lets go of what it was painted from, the node's props and children: for a block that is final. Does
 * nothing for one that follows the clock, the focus or the pointer. Once tui_paint_holds() says no, the node has to be described
 * again before it is painted. False: the node is as it was. */
bool tui_paint_strip(tui_paint_env_t *env, tui_node_t *n, int width, int height);
/* the tick the blocks of the last frame asked for, in ms (0: nothing drawn is animated) */
int tui_paint_env_tick(const tui_paint_env_t *env);

/* ---------- widgets (widgets.ts) ---------- */

/* What a focusable kind does with input. It never changes the program's state: it emits the events a Tern terminal would
 * send (tui_node_bubble) and the program updates its props. Both backends use the key and paste side, since Tern leaves
 * editing to the program. */
typedef struct {
    bool (*key)(tui_node_t *n, const tui_key_t *k, tui_surface_t *s, int page_rows);
    bool (*paste)(tui_node_t *n, const char *text, size_t len, tui_surface_t *s);
    /* `row`, `col` relative to the hit */
    bool (*mouse)(tui_node_t *n, const tui_key_t *k, int row, int col, const tui_hit_t *hit, tui_surface_t *s);
} tui_widget_t;

void tui_widget_define(const char *kind, const tui_widget_t *w);
void tui_widget_define_role(const char *kind, const char *role, bool prefix, const tui_widget_t *w);
const tui_widget_t *tui_widget_for(const tui_node_t *n);
/* the other end of the selection raw keys made in an `editor` or `input` (UTF-16), -1: none. Both backends show it as the
 * node's `anchor` prop, over the one the program set. */
int64_t tui_field_anchor(const tui_node_t *n);
/* ends it: a Tern terminal replaced text of `len` UTF-16 units in the field, or undid (-1). An edit of another text than the
 * field has leaves it. */
void tui_field_deselect(tui_node_t *n, int64_t len);

#endif
