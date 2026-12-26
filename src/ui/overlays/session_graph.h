/* session_graph.h - branches drawn in Tern as a git-style commit graph (port of omp ui/overlays/pickers/session-graph.tsx): `el` rows styled by session-graph.css, one lane per branch in Tern's git palette, a ringed node per row
 * (filled for the current one) and each fork's curve out of its parent's node into the lane it opens. */
#ifndef OMC_UI_OVERLAYS_SESSION_GRAPH_H
#define OMC_UI_OVERLAYS_SESSION_GRAPH_H

#include "ui/convtree.h"
#include "ui/overlays/common.h"

typedef struct {
    char *id, *path;  /* `path`: what a click picks */
    ct_shape_t shape;
    bool split;       /* a split of the conversation, drawn hollow; else a branch's end */
    bool stub;        /* a short dashed fork off the node: branches leave here that the graph does not draw */
    bool current;
    char *title, *detail; /* `detail` NULL: none */
    const char *badge;    /* what made a session a fork; NULL: none */
    char *age;            /* NULL: none */
} graph_row_t;
typedef VEC(graph_row_t) graph_rows_t;
void graph_rows_free(graph_rows_t *g);

/* Tern draws `el` and takes stylesheets (conversationGraphShown) */
bool session_graph_shown(void);
/* `pick_splits`: splits take clicks too */
tui_node_t *session_graph(tui_node_t *parent, const graph_rows_t *g, const char *selected, bool pick_splits);
/* the row that was clicked, NULL: another event; `activate`: with a double click */
const graph_row_t *session_graph_event(const graph_rows_t *g, const tui_event_t *ev, bool *activate);

#endif
