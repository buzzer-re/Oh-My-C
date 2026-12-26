/* conversation_graph.h - a conversation's branches drawn in Tern as /resume's fork graph (port of omp
 * ui/overlays/pickers/conversation-graph.tsx): one row per split and branch end, the current branch filled. /tree and the rewind
 * page show it; every row is a point to go to. */
#ifndef OMC_UI_OVERLAYS_CONVERSATION_GRAPH_H
#define OMC_UI_OVERLAYS_CONVERSATION_GRAPH_H

#include "ui/overlays/session_graph.h"

/* The graph's rows of a conversation's (conversationRows). `current_leaf`: the rows on its branch are drawn filled. */
void conversation_graph_rows(const ct_rows_t *rows, const char *current_leaf, graph_rows_t *out);
/* `selected`: the entry id of the highlighted row */
tui_node_t *conversation_graph(tui_node_t *parent, const graph_rows_t *g, const char *selected);
/* the entry of the row that was clicked, NULL: another event, or a split before any entry; `activate`: with a double click */
const char *conversation_graph_event(const graph_rows_t *g, const tui_event_t *ev, bool *activate);

#endif
