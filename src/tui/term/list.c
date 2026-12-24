/* list.c - `list` and its `item`s. An item is `icon label  detail … value` on one row (label and detail cut, the value at the
 * row's end). A list stacks its items: a selectable one (with a `selected` prop) marks the selected item with a pointer and
 * indents the rest, a plain one bullets them. `max` keeps the first items under a `… N more` row; `empty` shows when there
 * are none (port of omp packages/tui/src/term/painters/list.ts). */
#include "tui/term/kinds.h"

static void paint_item(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    if (width <= 0) return;
    const char *icon = pt_str(n, "icon"), *glyph = icon ? tui_sym_icon(icon) : "";
    const char *label = pt_style(cx, pt_str(n, "tone"), pt_text(cx, pt_prop(n, "label")));
    if (json_truthy(pt_prop(n, "disabled"))) label = pt_style(cx, "dim", label);
    const char *detail = pt_text(cx, pt_prop(n, "detail")), *value = pt_text(cx, pt_prop(n, "value"));
    const char *head = *glyph ? pt_fmt(cx, "%s %s", glyph, label) : label;
    if (*detail) head = pt_fmt(cx, "%s  %s", head, pt_style(cx, "muted", detail));
    int value_width = tui_visible_width(value), room = width - value_width - 2;
    if (!*value || room <= 0) pt_row(out, pt_cut(cx, head, width, NULL));
    else pt_row(out, pt_fmt(cx, "%s  %s", pt_pad(cx, pt_cut(cx, head, room, NULL), room), value));
}

static void paint_list(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    size_t count = tui_node_count(n), shown = count;
    if (count == 0) {
        const char *empty = pt_text(cx, pt_prop(n, "empty"));
        if (*empty) pt_row(out, pt_cut(cx, pt_style(cx, "muted", empty), width, NULL));
        return;
    }
    const json_t *selected = pt_prop(n, "selected"), *max = pt_prop(n, "max");
    if (json_is_obj(max)) max = json_get(max, "lines");
    if (json_is_num(max) && (double)count > max->u.num.d) shown = (size_t)MAX(0, json_d2i(max->u.num.d) - 1);
    for (size_t i = 0; i < shown; i++) {
        tui_node_t *item = tui_node_at(n, i);
        const char *key = tui_node_key(item);
        bool on = selected && key && str_eq(key, json_sv(selected));
        const char *marker = !selected ? pt_style(cx, "dim", "\xe2\x80\xa2") : on ? pt_style(cx, "accent", "\xe2\x9d\xaf") : " ";
        const tui_block_t *b = tui_paint_child(cx, item, MAX(0, width - 2), -1);
        int start = (int)out->rows.n;
        for (size_t r = 0; r < b->rows.n; r++)
            pt_row(out, pt_fmt(cx, "%s %s", r == 0 ? marker : " ", on ? pt_style(cx, "strong", b->rows.v[r]) : b->rows.v[r]));
        if (b->rows.n) tui_block_hit(out, start, 0, width, (int)b->rows.n, n, key, NULL);
    }
    if (count > shown) pt_row(out, pt_cut(cx, pt_style(cx, "muted", pt_fmt(cx, PT_ELLIPSIS " %zu more", count - shown)), width, ""));
}

void pt_list_init(void) {
    tui_painter_define("item", paint_item);
    tui_painter_define("list", paint_list);
}
