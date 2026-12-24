/* checklist.c - `checklist`: a phased todo list (port of omp packages/tui/src/term/painters/checklist.ts).
 *
 * `full`: each phase as `I. Foundation  1/3` (numbered only when there are several) over its items on `├─`/`└─` branches; a
 * folded phase is its dim title row. An item is its box and text in the status color, a done or dropped one struck; a note
 * hangs under it. `hud`: one row, `☑ 4/13` and the active item. `reminder`: the open items after the note. */
#include "tui/term/kinds.h"

typedef VEC(const json_t *) items_t;

static bool closed(const json_t *item) {
    const char *s = json_get_str(item, "status");
    return str_eq(s, "done") || str_eq(s, "dropped");
}

static const char *roman(tui_paint_t *cx, size_t n) {
    static const struct {
        size_t value;
        const char *digits;
    } R[] = {{1000, "M"}, {900, "CM"}, {500, "D"}, {400, "CD"}, {100, "C"}, {90, "XC"}, {50, "L"}, {40, "XL"}, {10, "X"},
             {9, "IX"},   {5, "V"},    {4, "IV"},  {1, "I"}};
    sb_t b = SB_INIT;
    for (size_t i = 0; i < ARRAY_LEN(R); i++)
        for (; n >= R[i].value; n -= R[i].value) sb_append(&b, R[i].digits);
    return pt_keep(cx, sb_detach(&b));
}

static const char *phase_title(tui_paint_t *cx, const json_t *phase, size_t index, bool folded) {
    const json_t *items = json_get(phase, "items"), *item;
    size_t done = 0;
    json_arr_foreach(items, i, item) done += closed(item);
    const char *name = pt_fmt(cx, "%s. %s", roman(cx, index + 1), pt_text(cx, json_get(phase, "title")));
    return pt_fmt(cx, "%s%s", pt_fg(cx, folded ? TUI_TC_DIM : TUI_TC_ACCENT, pt_style(cx, "strong", name)),
                  pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "  %zu/%zu", done, json_len(items))));
}

static const char *item_text(tui_paint_t *cx, const json_t *item) {
    const char *status = json_get_str(item, "status"), *text = pt_text(cx, json_get(item, "text"));
    tui_tc_t color = str_eq(status, "done")      ? TUI_TC_SUCCESS
                     : str_eq(status, "active")  ? TUI_TC_ACCENT
                     : str_eq(status, "dropped") ? TUI_TC_ERROR
                     : str_eq(status, "blocked") ? TUI_TC_WARNING
                                                 : TUI_TC_DIM;
    const char *box = tui_sym(str_eq(status, "done") ? "checkbox.checked" : "checkbox.unchecked");
    return pt_fg(cx, color, pt_fmt(cx, "%s %s", box, closed(item) ? pt_style(cx, "strike", text) : text));
}

/* a tree row wrapped to `width`, its continuation rows hanging under the content behind the guide */
static void branch_row(tui_paint_t *cx, tui_block_t *out, const char *guides, bool last, const char *content, int width) {
    const char *branch = tui_sym(last ? "tree.last" : "tree.branch");
    const char *lead = pt_fmt(cx, "%s%s ", guides, pt_fg(cx, TUI_TC_DIM, branch));
    int lead_width = tui_visible_width(lead), branch_width = tui_visible_width(branch);
    if (width <= lead_width) {
        pt_wrap(pt_fmt(cx, "%s%s", lead, content), width, &out->rows);
        return;
    }
    const char *guide = last ? pt_spaces(cx, branch_width)
                             : pt_fmt(cx, "%s%*s", pt_fg(cx, TUI_TC_DIM, tui_sym("tree.vertical")), MAX(0, branch_width - 1), "");
    strvec_t rows = {0};
    pt_wrap(content, width - lead_width, &rows);
    for (size_t i = 0; i < rows.n; i++) pt_row(out, i ? pt_fmt(cx, "%s%s %s", guides, guide, rows.v[i]) : pt_fmt(cx, "%s%s", lead, rows.v[i]));
    strvec_free(&rows);
}

static void full_rows(tui_paint_t *cx, tui_block_t *out, const items_t *phases, int width) {
    bool multi = phases->n > 1;
    for (size_t p = 0; p < phases->n; p++) {
        bool folded = json_get_bool(phases->v[p], "collapsed", false);
        if (multi) pt_wrap(phase_title(cx, phases->v[p], p, folded), width, &out->rows);
        if (multi && folded) continue;
        const json_t *items = json_get(phases->v[p], "items"), *item;
        VEC(const char *) lines = {0};
        json_arr_foreach(items, i, item) {
            const json_t *note = json_get(item, "note");
            vec_push(&lines, item_text(cx, item));
            if (note)
                vec_push(&lines, pt_fg(cx, str_eq(json_get_str(item, "status"), "blocked") ? TUI_TC_WARNING : TUI_TC_MUTED,
                                       pt_fmt(cx, "  %s", pt_text(cx, note))));
        }
        for (size_t i = 0; i < lines.n; i++) branch_row(cx, out, multi ? "  " : "", i + 1 == lines.n, lines.v[i], width);
        vec_free(&lines);
    }
}

static void paint_checklist(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    items_t phases = {0}, items = {0};
    const json_t *phase, *item;
    json_arr_foreach(pt_prop(n, "phases"), i, phase) {
        if (!json_len(json_get(phase, "items"))) continue;
        vec_push(&phases, phase);
        json_arr_foreach(json_get(phase, "items"), k, item) vec_push(&items, item);
    }
    const char *mode = pt_str(n, "mode");
    if (width <= 0 || !phases.n) {
    } else if (str_eq(mode, "hud")) {
        size_t done = 0;
        const json_t *active = NULL;
        for (size_t i = 0; i < items.n; i++) {
            done += closed(items.v[i]);
            if (!active && str_eq(json_get_str(items.v[i], "status"), "active")) active = items.v[i];
        }
        const char *row = pt_fmt(cx, "%s %s", pt_fg(cx, TUI_TC_ACCENT, tui_sym("checkbox.checked")),
                                 pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "%zu/%zu", done, items.n)));
        if (active) row = pt_fmt(cx, "%s %s", row, pt_fg(cx, TUI_TC_ACCENT, pt_text(cx, json_get(active, "text"))));
        pt_row(out, pt_cut(cx, row, width, NULL));
    } else if (str_eq(mode, "reminder")) {
        if (pt_prop(n, "note")) pt_wrap(pt_fg(cx, TUI_TC_WARNING, pt_text(cx, pt_prop(n, "note"))), width, &out->rows);
        size_t open = 0;
        for (size_t i = 0; i < items.n; i++)
            if (!closed(items.v[i])) items.v[open++] = items.v[i];
        for (size_t i = 0; i < open; i++) branch_row(cx, out, "", i + 1 == open, item_text(cx, items.v[i]), width);
    } else {
        full_rows(cx, out, &phases, width);
    }
    vec_free(&phases);
    vec_free(&items);
}

void pt_checklist_init(void) { tui_painter_define("checklist", paint_checklist); }
