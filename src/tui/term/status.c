/* status.c - `status`: a one-row bar of `seg` children in a left and a right group (port of omp packages/tui/src/term/painters/
 * status.ts).
 *
 * Each group is padded by a space on both ends and its segments are joined by a dim `·` with a space either side; the groups sit
 * at the row's edges with at least one space between them (a lone group starts at the left edge). When the bar is wider than
 * the row, the lowest-priority segment yields (ties: the one nearer the middle). Before a segment drops, the elastic ones on
 * its side (those with `min.w`) give up cells down to their minimum, so a path truncates before its neighbours vanish. */
#include "tui/term/kinds.h"

typedef struct {
    tui_node_t *node;
    bool right;
    double priority;
    int index; /* within its side */
    int min;   /* narrowest it may be cut to; -1: it never shrinks */
    const char *text;
    int width;
} slot_t;

typedef VEC(slot_t) slots_t;

static int extent_cells(const json_t *extent, int width) {
    if (json_is_num(extent)) return (int)(extent->u.num.d * width);
    const char *s = json_sv(extent);
    return s && str_ends(s, "ch") ? atoi(s) : -1;
}

#define SEP_WIDTH 1

static int group_width(const slots_t *s) {
    if (!s->n) return 0;
    int width = 2 + (int)(s->n - 1) * (SEP_WIDTH + 2);
    for (size_t i = 0; i < s->n; i++) width += s->v[i].width;
    return width;
}

/* lower priority first, then the one nearer the middle, the right side before the left */
static bool yields_before(const slot_t *a, const slot_t *b) {
    if (a->priority != b->priority) return a->priority < b->priority;
    if (a->right != b->right) return a->right;
    return a->right ? a->index < b->index : a->index > b->index;
}

static int total(const slots_t *side) { return group_width(&side[0]) + group_width(&side[1]) + (side[0].n && side[1].n ? 1 : 0); }

static void group(tui_paint_t *cx, tui_block_t *out, const slots_t *s, int at, sb_t *row) {
    if (!s->n) return;
    int col = at + 1;
    const char *sep = pt_fmt(cx, " %s ", pt_style(cx, "dim", "\xc2\xb7"));
    sb_putc(row, ' ');
    for (size_t i = 0; i < s->n; i++) {
        if (pt_prop(s->v[i].node, "actions")) tui_block_hit(out, 0, col, s->v[i].width, 1, s->v[i].node, NULL, NULL);
        if (i) sb_append(row, sep);
        sb_append(row, s->v[i].text);
        col += s->v[i].width + SEP_WIDTH + 2;
    }
    sb_append(row, " " TUI_RESET);
}

static void paint_status(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    slots_t side[2] = {{0}, {0}};
    for (size_t i = 0; i < tui_node_count(n); i++) {
        tui_node_t *seg = tui_node_at(n, i);
        if (strcmp(tui_node_kind(seg), "seg")) continue;
        const tui_block_t *b = tui_paint_child(cx, seg, width, -1);
        if (!b->rows.n || !*b->rows.v[0]) continue;
        bool right = str_eq(pt_str(seg, "side"), "right");
        slot_t s = {seg, right, json_get_num(tui_node_props(seg), "priority", 0), (int)side[right].n,
                    extent_cells(json_get(pt_prop(seg, "min"), "w"), width), pt_fmt(cx, "%s", b->rows.v[0]), 0};
        s.width = tui_visible_width(s.text);
        vec_push(&side[right], s);
    }
    while (total(side) > width) {
        slot_t *victim = NULL, *elastic = NULL;
        for (int r = 0; r < 2; r++)
            for (size_t i = 0; i < side[r].n; i++)
                if (!victim || yields_before(&side[r].v[i], victim)) victim = &side[r].v[i];
        if (!victim) break;
        slots_t *s = &side[victim->right];
        for (size_t i = 0; i < s->n; i++) {
            slot_t *e = &s->v[i];
            if (e->min >= 0 && e->width > e->min && (!elastic || yields_before(e, elastic))) elastic = e;
        }
        if (elastic) {
            int target = elastic->width - MIN(elastic->width - elastic->min, total(side) - width);
            const tui_block_t *b = tui_paint_child(cx, elastic->node, target, -1);
            const char *text = b->rows.n ? pt_fmt(cx, "%s", b->rows.v[0]) : "";
            int cut = tui_visible_width(text);
            /* a look that cannot get narrower is rigid from here on */
            if (cut >= elastic->width) {
                elastic->min = -1;
            } else {
                elastic->text = text;
                elastic->width = cut;
            }
            continue;
        }
        size_t at = (size_t)(victim - s->v);
        memmove(s->v + at, s->v + at + 1, (s->n - at - 1) * sizeof *s->v);
        s->n--;
    }
    if (side[0].n || side[1].n) {
        sb_t row = SB_INIT;
        int left = group_width(&side[0]), gap = side[0].n && side[1].n ? MAX(1, width - left - group_width(&side[1])) : 0;
        group(cx, out, &side[0], 0, &row);
        tui_sb_spaces(&row, gap);
        group(cx, out, &side[1], left + gap, &row);
        strvec_push_own(&out->rows, sb_detach(&row));
    }
    vec_free(&side[0]);
    vec_free(&side[1]);
}

void pt_status_init(void) { tui_painter_define("status", paint_status); }
