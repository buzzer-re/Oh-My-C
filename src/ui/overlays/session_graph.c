/* session_graph.c - see session_graph.h */
#include "ui/overlays/session_graph.h"

#include "core/embed.h"

#define GRAPH_LANES 16  /* lanes the stylesheet positions: a wider graph shows those around the selected row's node */
#define GRAPH_COLORS 10 /* lane colors in the stylesheet, cycled left to right */
/* Tern turns `select` and `activate` into events of their own, so the clicks have names of their own */
#define PICK_ACT "pick-branch"
#define RESUME_ACT "resume-branch"

void graph_rows_free(graph_rows_t *g) {
    for (size_t i = 0; i < g->n; i++) {
        graph_row_t *r = &g->v[i];
        free(r->id), free(r->path), free(r->title), free(r->detail), free(r->age);
        ct_shape_free(&r->shape);
    }
    vec_free(g);
}

bool session_graph_shown(void) { return tui_native_supports("el") && tui_native_feature("styles"); }

static tui_node_t *el(tui_node_t *parent, const char *key, const char *tag, const char *class) {
    tui_node_t *n = msg_node(parent, "el", key, NULL);
    tui_node_set_str(n, "tag", tag);
    tui_node_set_str(n, "class", class);
    return n;
}

static void el_text(tui_node_t *parent, const char *key, const char *class, const char *text) {
    tui_node_set(el(parent, key, "span", class), "text", msg_str(text));
}

/* one piece of a row's lanes; `key` gets the lane's number unless that is negative */
static void part(tui_node_t *lanes, const char *key, int lane, const char *fmt, ...) PRINTF_LIKE(4, 5);
static void part(tui_node_t *lanes, const char *key, int lane, const char *fmt, ...) {
    char name[24], class[64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(class, sizeof class, fmt, ap);
    va_end(ap);
    if (lane < 0) snprintf(name, sizeof name, "%s", key);
    else snprintf(name, sizeof name, "%s%d", key, lane);
    el(lanes, name, "div", class);
}

static int node_lane(const ct_shape_t *s) {
    for (int i = 0; i < s->ncells; i++)
        if (s->cells[i] == CT_NODE) return i;
    return -1;
}

/* laneParts: rails past the row, its node with the line into and out of it, and the forks it opens. Forks into lanes past the
 * right edge draw one dashed curve cut short at it; a node left of the window draws its forks into shown lanes in from the left
 * edge. Lanes keep their colors wherever the window puts them. */
static void lane_parts(tui_node_t *lanes, const graph_row_t *r, const ct_window_t *w) {
    const ct_shape_t *s = &r->shape;
    int node = node_lane(s), at = node - w->start;
    bool node_shown = node >= w->start && node < w->end, cut = false;
    for (int lane = 0; lane < s->ncells; lane++) {
        bool shown = lane >= w->start && lane < w->end;
        ct_cell_t c = s->cells[lane];
        if (c == CT_RAIL || c == CT_CROSS) {
            if (shown) part(lanes, "bar", lane, "sg-bar l%d c%d", lane - w->start, lane % GRAPH_COLORS);
        } else if (c == CT_TEE || c == CT_CORNER) {
            if (lane >= w->end) cut = true;
            else if (node_shown) part(lanes, "fork", lane, "sg-fork l%d w%d c%d", at, lane - node, lane % GRAPH_COLORS);
            else if (shown) part(lanes, "fork", lane, "sg-fork edge w%d c%d", lane - w->start + 1, lane % GRAPH_COLORS);
        }
    }
    if (!node_shown) return;
    if (cut && w->end - 1 > node) part(lanes, "cut", -1, "sg-fork stub l%d w%d c%d", at, w->end - 1 - node, w->end % GRAPH_COLORS);
    if (r->stub && node + 1 < w->end) part(lanes, "stub", -1, "sg-fork stub l%d w1 c%d", at, (node + 1) % GRAPH_COLORS);
    if (s->top) part(lanes, "top", -1, "sg-top l%d c%d", at, node % GRAPH_COLORS);
    if (node < s->nbelow && s->below[node]) part(lanes, "bot", -1, "sg-bot l%d c%d", at, node % GRAPH_COLORS);
    part(lanes, "node", -1, "sg-node l%d c%d%s%s", at, node % GRAPH_COLORS, r->current ? " cur" : "", r->split ? " split" : "");
}

tui_node_t *session_graph(tui_node_t *parent, const graph_rows_t *g, const char *selected, bool pick_splits) {
    tui_native_stylesheet("omp-session-graph", embed_get("assets/tui/session-graph.css", NULL));
    tui_node_t *root = el(parent, "graph-rows", "div", "sg");
    tui_node_set_str(root, "role", "omp.picker.sessions.graph");
    int lanes = 1, focus = 0;
    for (size_t i = g->n; i-- > 0;) {
        const graph_row_t *r = &g->v[i];
        lanes = MAX(lanes, r->shape.ncells + r->stub);
        if (selected && str_eq(r->path, selected)) focus = MAX(0, node_lane(&r->shape));
    }
    ct_window_t w = ct_lane_window(lanes, focus, GRAPH_LANES);
    for (size_t i = 0; i < g->n; i++) {
        const graph_row_t *r = &g->v[i];
        bool pick = !r->split || pick_splits;
        char class[64], *key = xasprintf("session-%s", r->id), *title = r->detail ? xasprintf("%s \xc2\xb7 %s", r->title, r->detail) : NULL;
        snprintf(class, sizeof class, "sg-row c%d%s%s%s", node_lane(&r->shape) % GRAPH_COLORS, r->split ? " split" : "",
                 r->split && pick_splits ? " pick" : "", selected && str_eq(r->path, selected) ? " sel" : "");
        tui_node_t *row = el(root, key, "div", class);
        tui_node_set(row, "title", msg_str(title ? title : r->title));
        if (pick) {
            json_t *acts = json_obj();
            json_set_str(acts, "click", PICK_ACT);
            json_set_str(acts, "dblclick", RESUME_ACT);
            tui_node_set(row, "actions", acts);
        }
        snprintf(class, sizeof class, "sg-lanes n%d", w.end - w.start);
        lane_parts(el(row, "lanes", "div", class), r, &w);
        if (r->badge) el_text(row, "badge", "sg-badge", r->badge);
        tui_node_t *sum = el(row, "sum", "span", "sg-sum");
        el_text(sum, "name", "sg-name", r->title);
        if (r->detail) el_text(sum, "last", "sg-last", r->detail);
        el_text(row, "when", "sg-when", r->age ? r->age : "");
        free(key), free(title);
    }
    return root;
}

const graph_row_t *session_graph_event(const graph_rows_t *g, const tui_event_t *ev, bool *activate) {
    if (ev->type != TUI_EV_ACTION || !ev->act || !ev->key) return NULL;
    *activate = !strcmp(ev->act, RESUME_ACT);
    if (!*activate && strcmp(ev->act, PICK_ACT) != 0) return NULL;
    const char *name = strrchr(ev->key, '/');
    name = name ? name + 1 : ev->key;
    for (size_t i = 0; str_starts(name, "session-") && i < g->n; i++)
        if (!strcmp(g->v[i].id, name + strlen("session-"))) return &g->v[i];
    return NULL;
}
