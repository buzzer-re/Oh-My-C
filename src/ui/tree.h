/* tree.h - the state of the session tree (/tree), shared by its keys and cells (tree.c) and the picker in a Tern terminal
 * (overlays/tree_selector.c); omp ui/overlays/pickers/tree-selector.tsx. */
#ifndef OMC_UI_TREE_H
#define OMC_UI_TREE_H

#include "ui/convtree.h"
#include "ui/overlays.h"
#include "ui/overlays/conversation_graph.h"
#include "ui/ui.h"

#define TREE_NONE ((size_t)-1)

enum { F_BRANCHES, F_DEFAULT, F_NO_TOOLS, F_USER, F_LABELED, F_ALL, F__N };
extern const char *const TREE_FILTERS[F__N];

typedef struct {
    const json_t *e;
    const char *id;
    char *label;  /* owned, NULL = none */
    size_t parent; /* NONE for roots */
    VEC(size_t) kids;
    bool active; /* the current leaf or one of its ancestors */
    size_t size; /* entries at and under it */
    char *search; /* lazily built search text (owned) */
    char *search_label; /* label the search text was built with */
} tnode_t;

typedef struct {
    size_t node;
    size_t parent_node; /* NONE for roots */
    int depth;
    int siblings;  /* branches of the fork a side branch's head leaves; 1 on a line going on at its fork's depth */
    bool last;     /* the last branch of its fork */
    size_t guides; /* offset of the row's `depth` guide flags in the pool: a `│` runs at that level */
} trow_t;

typedef struct tree_sel {
    tui_component_t base;
    VEC(tnode_t) nodes;
    VEC(size_t) roots; /* ordered: the branch the line goes on along first */
    hmap_t by_id;      /* id -> node index + 1 */
    json_t *tool_calls; /* toolCallId -> {name, arguments} */
    size_t leaf;       /* NONE when no leaf */
    /* projection */
    VEC(trow_t) rows;
    VEC(bool) guide_pool;
    size_t *row_of; /* node -> row index */
    VEC(size_t) vis; /* visible row indices */
    ssize_t *vis_of; /* node -> visible index, -1 hidden */
    size_t sel, anchor; /* node indices, NONE */
    size_t *full; /* every entry in the unfiltered tree's order, `total` of them */
    int *full_depth; /* by node: its depth there */
    bool *fork;   /* by node: branches of it show under the filter */
    int filter;
    int entry_filter; /* the entry list's filter app.tree.graph swaps back to */
    /* the Branches tab: the conversation tree's rows, each on the entry Enter switches to */
    ct_rows_t branches;
    size_t *branch_node;    /* branch row -> node */
    size_t *branch_row_of;  /* node -> the node of its branch's graph row (NONE: none) */
    size_t total; /* the entries the unfiltered tree lays out */
    int max_rows;
    ui_input_t search;
    /* label editor */
    bool dirty; /* filter/search changed: rows recompute lazily on the next access (TreeView) */
    bool labeling;
    size_t label_node;
    ui_input_t label_in;
    ui_tree_cb_t cb;
    tui_tc_t assistant_tc;
    /* in a Tern terminal (overlays/tree_selector.c) */
    char *name;       /* the session's, NULL: none */
    json_t *items;    /* the rows as they were sent; NULL: to be made again */
    graph_rows_t graph;
} tree_sel_t;

/* ---------- an entry's row ---------- */

typedef struct {
    char *t;
    int s; /* theme slot, -1 none */
    bool strong;
} part_t;

typedef VEC(part_t) parts_t;
void tree_entry_parts(tree_sel_t *t, const tnode_t *nd, parts_t *out);
void tree_parts_free(parts_t *p);
char *tree_row_text(const char *v); /* on one line, without escapes; tabs stay (owned) */

/* ---------- state ---------- */

void tree_ensure(tree_sel_t *t); /* the rows are those of the filter and the search; call it before reading them */
size_t tree_row_node(const tree_sel_t *t, size_t i); /* the node of visible row `i` */
size_t tree_node(const tree_sel_t *t, const char *id); /* TREE_NONE: no such entry */
size_t tree_graph_row(const tree_sel_t *t, size_t node); /* the node of the graph row of its branch, TREE_NONE: none */
const char *tree_filter_label(const tree_sel_t *t);     /* ` [user]`, "" for the default */

/* ---------- acts ---------- */

void tree_select(tree_sel_t *t, size_t node); /* it, or what shows nearest to it */
void tree_set_filter(tree_sel_t *t, int mode);
void tree_search_changed(tree_sel_t *t);
void tree_edit_label(tree_sel_t *t);
void tree_save_label(tree_sel_t *t);
void tree_confirm(tree_sel_t *t, bool summarize);
void tree_go(tree_sel_t *t, size_t node); /* switches to it, whether it shows or not */
void tree_escape(tree_sel_t *t);          /* clears the search, else cancels */

/* ---------- overlays/tree_selector.c ---------- */

tui_node_t *tree_describe(tui_component_t *c);
tui_node_t *tree_focus(tui_component_t *c);

#endif
