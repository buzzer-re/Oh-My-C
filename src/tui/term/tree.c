/* tree.c - `tree`: nested nodes drawn with branch connectors (`├─`, `└─`, `│`). A node with children shows `▾` when open (they
 * follow) and `▸` when folded (port of omp packages/tui/src/term/painters/tree.ts). */
#include "tui/term/kinds.h"

static void tree_rows(tui_paint_t *cx, tui_block_t *out, const json_t *nodes, const char *indent, int depth) {
    const json_t *node;
    if (depth > 200) return;
    json_arr_foreach(nodes, i, node) {
        bool last = i + 1 == json_len(nodes), open = json_truthy(json_get(node, "open"));
        const json_t *kids = json_get(node, "children");
        const char *branch = pt_fg(cx, TUI_TC_DIM, tui_sym(last ? "tree.last" : "tree.branch")), *icon = json_get_str(node, "icon");
        const char *fold = json_len(kids) ? pt_fmt(cx, "%s ", pt_fg(cx, TUI_TC_DIM, open ? "\xe2\x96\xbe" : "\xe2\x96\xb8")) : "";
        pt_row(out, pt_cut(cx, pt_fmt(cx, "%s%s %s%s%s%s", indent, branch, fold, icon ? tui_sym_icon(icon) : "", icon ? " " : "",
                                      pt_text(cx, json_get(node, "label"))),
                           tui_paint_width(cx), NULL));
        if (json_len(kids) && open)
            tree_rows(cx, out, kids, last ? pt_fmt(cx, "%s   ", indent) : pt_fmt(cx, "%s%s  ", indent, pt_fg(cx, TUI_TC_DIM, tui_sym("tree.vertical"))),
                      depth + 1);
    }
}

static void paint_tree(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    if (tui_paint_width(cx) > 0) tree_rows(cx, out, pt_prop(n, "nodes"), "", 0);
}

void pt_tree_init(void) { tui_painter_define("tree", paint_tree); }
