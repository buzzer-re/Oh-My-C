/* conversation_graph.c - see conversation_graph.h */
#include "ui/overlays/conversation_graph.h"

void conversation_graph_rows(const ct_rows_t *rows, const char *current_leaf, graph_rows_t *out) {
    graph_rows_free(out);
    for (size_t i = 0; i < rows->n; i++) {
        const ct_row_t *r = &rows->v[i];
        graph_row_t g = {.id = r->at ? xstrdup(r->at) : xasprintf("root-%zu", i), .split = r->split, .stub = r->parting > 1};
        g.path = xstrdup(g.id);
        ct_shape_copy(&g.shape, &r->shape);
        g.title = xstrdup(r->label);
        /* a split whose other branches are left off still shows they leave: a stub off its ring and their count */
        char *parting = g.stub ? xasprintf("%d branches", r->parting) : NULL;
        if (r->detail && parting) g.detail = xasprintf("%s \xc2\xb7 %s", r->detail, parting);
        else if (r->detail || parting) g.detail = xstrdup(r->detail ? r->detail : parting);
        free(parting);
        g.current = current_leaf && strvec_contains(&r->keys, current_leaf);
        vec_push(out, g);
    }
}

tui_node_t *conversation_graph(tui_node_t *parent, const graph_rows_t *g, const char *selected) { return session_graph(parent, g, selected, true); }

const char *conversation_graph_event(const graph_rows_t *g, const tui_event_t *ev, bool *activate) {
    const graph_row_t *r = session_graph_event(g, ev, activate);
    return r && !str_starts(r->id, "root-") ? r->id : NULL;
}
