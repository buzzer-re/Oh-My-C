/* pending_shell.c - `!` and `$` runs started while the agent streams (port of omp ui/dock/pending-shell.tsx): the transcript's own
 * blocks wait here until the turn settles and they move into it. Natively they stand at the transcript's end. */
#include "ui/dock/dock.h"

static tui_node_t *shell_describe(tui_component_t *c) {
    const tui_container_t *runs = (const tui_container_t *)c;
    if (!runs->children.n) return tui_describe_nothing();
    if (!tui_native_rendering()) return NULL; /* their rows, one below the other */
    tui_node_t *n = msg_node(NULL, "col", NULL, NULL);
    for (size_t i = 0; i < runs->children.n; i++) {
        tui_component_t *run = runs->children.v[i];
        tui_node_t *node = run->describe ? run->describe(run) : NULL;
        if (node) tui_node_add(msg_node(n, "col", NULL, "omp.pending-run"), node);
    }
    return n;
}

tui_component_t *dock_pending_shell_new(ui_t *u) {
    tui_container_t *c = tui_container_new();
    c->base.describe = shell_describe;
    return &c->base;
}
