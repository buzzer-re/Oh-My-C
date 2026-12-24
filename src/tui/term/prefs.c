/* prefs.c - `prefs`: a fullscreen settings window (port of omp packages/tui/src/term/painters/prefs.ts).
 *
 * A rounded frame titled by the page set, the page strip, the page's rows under section headings (a section sidebar beside them
 * when the window is wide), the selected row's warning and hint, a preview, and a footer naming the keys. An open row editor
 * (choice menu, text field, multi-select) replaces the rows; editors the page has no control for arrive as `omp.prefs.editor`
 * children and are drawn in their place. While the program searches (`query`), the strip lists the pages with matches first and
 * the rows are the results, under a banner with the caret of the `omp.prefs.search` child. */
#include "tui/term/prefs.h"

#define ROLE_PREVIEW "omp.prefs.preview.status"  /* the status line's preview, under the Appearance rows */
#define ROLE_EDITOR "omp.prefs.editor"
#define ROLE_MENU_FOOTER "omp.prefs.menu.footer" /* drawn under an open choice menu */
#define ROLE_SEARCH "omp.prefs.search"

#define DEFAULT_HEIGHT 40
#define MENU_ROWS 10    /* rows a choice menu lists before it scrolls */
#define MULTI_ROWS 12   /* the same of a multi-select */
#define MENU_LABELS 32  /* the label column of a menu */

/* ---------- frame ---------- */

static const char *frame_rule(tui_paint_t *cx, int width, const char *left, const char *right) {
    return pt_fg(cx, TUI_TC_BORDER, pt_fmt(cx, "%s%s%s", pt_box(left), pt_repeat(cx, pt_box("horizontal"), MAX(0, width - 2)), pt_box(right)));
}

static const char *frame_top(tui_paint_t *cx, int width, const char *title) {
    int inner = MAX(0, width - 2);
    if (!title || !*title) return frame_rule(cx, width, "topLeft", "topRight");
    const char *line = pt_box("horizontal"), *shown = pt_cut(cx, pt_fmt(cx, " %s ", title), MAX(0, inner - 2), NULL);
    return pt_fmt(cx, "%s%s%s", pt_fg(cx, TUI_TC_BORDER, pt_fmt(cx, "%s%s", pt_box("topLeft"), line)),
                  pt_style(cx, "strong", pt_fg(cx, TUI_TC_ACCENT, shown)),
                  pt_fg(cx, TUI_TC_BORDER, pt_fmt(cx, "%s%s", pt_repeat(cx, line, inner - 1 - tui_visible_width(shown)), pt_box("topRight"))));
}

/* a content row inside the frame, one column of inset each side */
static void frame_row(tui_paint_t *cx, tui_block_t *out, const char *s, int width) {
    const char *side = pt_fg(cx, TUI_TC_BORDER, pt_box("vertical"));
    pt_row(out, pt_fmt(cx, "%s %s %s", side, width > 4 ? pt_pad(cx, pt_cut(cx, s, width - 4, NULL), width - 4) : "", side));
}

/* ---------- shared pieces ---------- */

static const char *cursor_glyph(void) {
    const char *glyph = tui_sym("nav.cursor");
    return *glyph ? glyph : ">";
}

/* `rows` cut to `width`, followed by a scrollbar column when `total` rows overflow them */
static void scrolled(tui_paint_t *cx, const strvec_t *rows, int total, int offset, int width, tui_tc_t track, strvec_t *out) {
    int height = (int)rows->n, content = MAX(0, width - (total > height)), top = 0, thumb = height;
    if (total > height) {
        int range = total - height, at = MAX(0, MIN(offset, range));
        thumb = MAX(1, MIN(height * height / total, height));
        top = (2 * at * (height - thumb) + range) / (2 * range);
    }
    for (int i = 0; i < height; i++) {
        const char *row = pt_cut(cx, rows->v[i], content, NULL);
        if (total > height)
            row = pt_fmt(cx, "%s%s", pt_pad(cx, row, content),
                         i >= top && i < top + thumb ? pt_fg(cx, TUI_TC_ACCENT, "\xe2\x96\x88") : pt_fg(cx, track, "\xe2\x94\x82"));
        strvec_push(out, row);
    }
}

/* Options as a select list: cursor, label column, muted detail; past `max` rows it scrolls, centred on `selected`. Returns the
 * first option shown. */
static int select_list(tui_paint_t *cx, const prefs_options_t *options, int selected, int width, int max, int hover, strvec_t *out) {
    int count = (int)options->n, budget = MAX(1, MIN(count, max)), first, end;
    if (count == 0) {
        strvec_push(out, pt_fg(cx, TUI_TC_MUTED, "  No items"));
        return 0;
    }
    int row_width = MAX(0, width - (count > budget)), lead = tui_visible_width(cursor_glyph()) + 1;
    first = MAX(0, selected - (budget - 1) / 2);
    end = MIN(count, first + budget);
    first = MAX(0, MIN(first, end - budget));
    strvec_t rows = {0};
    for (int i = first; i < first + budget; i++) {
        const prefs_option_t *o = &options->v[i];
        const char *prefix = i == selected ? pt_fmt(cx, "%s ", cursor_glyph()) : pt_spaces(cx, lead);
        const char *label = pt_one_line(cx, pt_tabs(cx, o->label ? o->label : "")), *detail = pt_one_line(cx, o->detail ? o->detail : ""), *row = NULL;
        if (*detail && row_width > 40) {
            int column = MAX(1, MIN(MENU_LABELS, row_width - lead - 4));
            const char *shown = pt_cut(cx, label, MAX(1, column - 2), "");
            int cells = tui_visible_width(shown), gap = MAX(1, column - cells), room = row_width - (lead + cells + gap) - 2;
            if (room > 10) {
                const char *cut = pt_cut(cx, detail, room, "");
                row = i == selected ? pt_fg(cx, TUI_TC_ACCENT, pt_fmt(cx, "%s%s%*s%s", prefix, shown, gap, "", cut))
                                    : pt_fmt(cx, "%s%s%s", prefix, shown, pt_fg(cx, TUI_TC_MUTED, pt_fmt(cx, "%*s%s", gap, "", cut)));
            }
        }
        if (!row) {
            row = pt_fmt(cx, "%s%s", prefix, pt_cut(cx, label, row_width - lead - 2, ""));
            if (i == selected) row = pt_fg(cx, TUI_TC_ACCENT, row);
        }
        if (i == hover && i != selected) row = pt_bg(cx, TUI_TC_SELECTED_BG, row);
        strvec_push(&rows, row);
    }
    scrolled(cx, &rows, count, first, width, TUI_TC_MUTED, out);
    if (count > budget) strvec_push(out, pt_fg(cx, TUI_TC_MUTED, pt_cut(cx, "  Type to search", MAX(1, width - 2), "")));
    strvec_free(&rows);
    return first;
}

/* a one-line field: the text around an inverse caret cell, scrolled to keep the caret shown, padded to `width` */
static const char *input_line(tui_paint_t *cx, const char *text, size_t cursor, int width, const char *prompt) {
    int room = width - tui_visible_width(prompt);
    if (room <= 0) return pt_cut(cx, prompt, width, "");
    const char *shown = cursor >= strlen(text) ? pt_fmt(cx, "%s ", text) : text;
    size_t len = strlen(shown), caret = 0, start = 0;
    while (caret < cursor && caret < len) caret += pt_cluster(shown + caret, len - caret);
    size_t under = pt_cluster(shown + caret, len - caret);
    while (start < caret && tui_visible_width_n(shown + start, caret + under - start) > room) start += pt_cluster(shown + start, len - start);
    int cells = tui_visible_width_n(shown + start, caret + under - start);
    const char *tail = pt_pad(cx, pt_cut(cx, shown + caret + under, MAX(0, room - cells), ""), MAX(0, room - cells));
    return pt_fmt(cx, "%s%.*s\x1b[7m%.*s\x1b[27m%s", prompt, (int)(caret - start), shown + start, (int)under, shown + caret, tail);
}

static size_t caret_in(const char *text, const json_t *cursor) {
    return json_is_num(cursor) ? pt_byte_at(text, json_d2i(cursor->u.num.d)) : strlen(text);
}

/* `a`, `b` and `c` that are not empty, joined */
static const char *joined(tui_paint_t *cx, const char *sep, const char *a, const char *b, const char *c) {
    const char *parts[] = {a, b, c}, *out = "";
    for (size_t i = 0; i < ARRAY_LEN(parts); i++)
        if (*parts[i]) out = pt_fmt(cx, "%s%s%s", out, *out ? sep : "", parts[i]);
    return out;
}

static const char *confirm_cap(tui_paint_t *cx) { return pt_action_cap(cx, "tui.select.confirm"); }
static const char *cancel_cap(tui_paint_t *cx) { return pt_action_cap(cx, "tui.select.cancel"); }

/* ---------- the settings list ---------- */

/* where a list landed */
typedef struct {
    strvec_t rows;
    int first, shown; /* the items drawn, one per row */
    int sidebar;      /* its width, 0: none; row i of it is run i */
} list_t;

/* the value a row shows at its right */
static const char *row_value(tui_node_t *n, tui_paint_t *cx, const json_t *row) {
    const json_t *own = json_get(pt_term(n, "values"), json_get_str(row, "id")), *control = json_get(row, "control"), *item, *key;
    const char *k = json_get_str(control, "k"), *out = "";
    if (own) return json_is_str(own) ? json_sv(own) : "";
    if (str_eq(k, "switch")) return json_get_bool(control, "on", false) ? "true" : "false";
    if (str_eq(k, "choice") || str_eq(k, "text")) out = json_get_str(control, "value");
    if (str_eq(k, "action")) out = json_get_str(control, "label");
    if (str_eq(k, "number")) {
        sb_t num = SB_INIT;
        json_js_num_sb(&num, json_get_num(control, "value", 0));
        out = json_get_str(json_get(control, "labels"), sb_cstr(&num));
        if (!out) out = pt_fmt(cx, "%s", sb_cstr(&num));
        sb_free(&num);
    }
    if (str_eq(k, "keys"))
        json_arr_foreach(json_get(control, "keys"), i, item) {
            if (i) out = pt_fmt(cx, "%s, ", out);
            json_arr_foreach(item, j, key) out = pt_fmt(cx, "%s%s%s", out, j ? "+" : "", json_is_str(key) ? json_sv(key) : "");
        }
    if (str_eq(k, "multi")) {
        bool ordered = json_get_bool(control, "ordered", false);
        prefs_options_t options = {0};
        prefs_options(control, &options);
        json_arr_foreach(json_get(control, "values"), i, item)
            for (size_t o = 0; o < options.n; o++)
                if (str_eq(options.v[o].value, json_sv(item))) {
                    out = pt_fmt(cx, "%s%s%s", out, *out ? (ordered ? " \xe2\x86\x92 " : ", ") : "", options.v[o].label);
                    break;
                }
        vec_free(&options);
        if (!*out) out = ordered ? "default" : "none";
    }
    return out ? out : "";
}

/* ` ⚠` after the label of a row with a warning */
static const char *warning_mark(tui_paint_t *cx, const json_t *row) {
    const char *warning = json_get_str(row, "warning"), *glyph = tui_sym("status.warning");
    return warning && *warning && *glyph ? pt_fmt(cx, " %s", glyph) : "";
}

/* `dimmed`: outside the active section of a split list */
static const char *item_row(tui_node_t *n, tui_paint_t *cx, const prefs_item_t *item, bool selected, bool dimmed, int label_width, int width) {
    const char *cursor = pt_fg(cx, TUI_TC_ACCENT, pt_fmt(cx, "%s ", cursor_glyph())), *prefix = selected ? cursor : "  ";
    if (!item->row) {
        const char *label = pt_style(cx, "underline", item->label);
        label = dimmed ? pt_fg(cx, TUI_TC_DIM, label) : pt_fg(cx, TUI_TC_MUTED, pt_style(cx, "strong", label));
        return pt_cut(cx, pt_fmt(cx, "%s%s", prefix, label), width, NULL);
    }
    const char *label = item->label ? item->label : "", *mark = warning_mark(cx, item->row);
    int pad = MAX(0, label_width - tui_visible_width(label) - tui_visible_width(mark));
    const char *value = pt_cut(cx, row_value(n, cx, item->row), width - tui_visible_width(prefix) - label_width - 4, "");
    bool hovered = str_eq(pt_state(n)->hover, item->id) && !selected;
    const char *row;
    if (dimmed && !selected) {
        row = pt_fg(cx, TUI_TC_DIM, pt_cut(cx, pt_fmt(cx, "  %s%s%*s  %s", label, mark, pad, "", value), width, NULL));
    } else {
        bool changed = json_get_bool(item->row, "changed", false);
        if (changed) label = pt_fg(cx, TUI_TC_STATUS_LINE_GIT_DIRTY, label);
        else if (selected) label = pt_fg(cx, TUI_TC_ACCENT, label);
        value = pt_fg(cx, changed ? TUI_TC_STATUS_LINE_GIT_DIRTY : selected ? TUI_TC_ACCENT : TUI_TC_MUTED, value);
        if (*mark) mark = pt_fg(cx, TUI_TC_WARNING, mark);
        row = pt_cut(cx, pt_fmt(cx, "%s%s%s%*s  %s", prefix, label, mark, pad, "", value), width, NULL);
    }
    return hovered ? pt_bg(cx, TUI_TC_SELECTED_BG, row) : row;
}

/* The rows around the selection. With two sections or more and room for it, the section names stand in a sidebar beside them and
 * the rows outside the active section are washed out. */
static void settings_list(tui_node_t *n, tui_paint_t *cx, const prefs_items_t *items, const char *selected_id, int width, int max_rows, list_t *out) {
    bool searching = prefs_searching(n), section_focus = json_truthy(pt_term(n, "sectionFocus"));
    if (!items->n) {
        strvec_push(&out->rows, pt_fg(cx, TUI_TC_DIM, searching ? "  No matching settings" : "  No settings available"));
        return;
    }
    prefs_runs_t runs = {0};
    prefs_runs(items, &runs);
    int count = (int)items->n, selected = MAX(0, prefs_index_of(items, selected_id)), active = prefs_run_at(&runs, selected), names = 0, labels = 0;
#define RUN_NAME(i) (*runs.v[i].name ? runs.v[i].name : "Other")
    if (!searching && runs.n >= 2) {
        for (size_t i = 0; i < runs.n; i++) names = MAX(names, tui_visible_width(RUN_NAME(i)));
        int sidebar = (int)json_get_int(pt_prop(n, "term"), "sidebar", MIN(22, names) + 4);
        if (width - sidebar - 2 >= 60) out->sidebar = sidebar;
    }
    int height = MIN(max_rows, count), start = MAX(0, MIN(selected - height / 2, count - height));
    int pane = out->sidebar ? width - out->sidebar - 2 : width, row_width = MAX(0, pane - (count > height));
    for (int i = 0; i < count; i++) {
        const prefs_item_t *item = &items->v[i];
        if (item->row) labels = MAX(labels, tui_visible_width(item->label ? item->label : "") + tui_visible_width(warning_mark(cx, item->row)));
    }
    labels = MIN(30, labels);
    const prefs_run_t *run = runs.n ? &runs.v[active] : NULL;
    int heading = run && *run->name ? run->first - 1 : -1, from = heading >= 0 ? heading : run ? run->first : 0, to = run ? run->last : count;
    strvec_t rows = {0}, list = {0};
    for (int i = start; i < start + height; i++) {
        /* the heading carries the section cursor */
        bool on = section_focus ? !out->sidebar && i == heading : i == selected && items->v[i].row;
        strvec_push(&rows, item_row(n, cx, &items->v[i], on, out->sidebar && (i < from || i > to), labels, row_width));
    }
    out->first = start;
    out->shown = height;
    scrolled(cx, &rows, count, start, pane, TUI_TC_DIM, &list);
    for (int i = 0; i < MAX(max_rows, out->sidebar ? (int)runs.n : 0); i++) {
        const char *row = i < (int)list.n ? list.v[i] : "";
        if (out->sidebar) {
            const char *side = pt_spaces(cx, out->sidebar);
            if (i < (int)runs.n) {
                const char *name = pt_cut(cx, RUN_NAME(i), out->sidebar - 4, "");
                const char *lead = section_focus && i == active ? pt_fg(cx, TUI_TC_ACCENT, pt_fmt(cx, "%s ", cursor_glyph())) : "  ";
                name = i == active ? pt_fg(cx, TUI_TC_ACCENT, pt_style(cx, "strong", name)) : pt_fg(cx, TUI_TC_MUTED, name);
                side = pt_pad(cx, pt_fmt(cx, "%s%s", lead, name), out->sidebar);
            }
            row = pt_cut(cx, pt_fmt(cx, "%s%s%s", side, pt_fg(cx, TUI_TC_DIM, "\xe2\x94\x82 "), row), width, NULL);
        }
        strvec_push(&out->rows, row);
    }
#undef RUN_NAME
    strvec_free(&rows);
    strvec_free(&list);
    vec_free(&runs);
}

/* the selected row's warning and hint: one blank row, then exactly three */
static void description_rows(tui_node_t *n, tui_paint_t *cx, const json_t *row, int width, strvec_t *out) {
    strvec_t rows = {0}, part = {0};
    const char *warning = json_get_str(row, "warning"), *glyph = tui_sym("status.warning"), *id = json_get_str(row, "id");
    const char *own = id ? json_get_str(pt_term(n, "hints"), id) : NULL, *hint = own ? own : json_get_str(row, "hint");
    if (warning && *warning) pt_wrap(pt_fmt(cx, "%s%s%s", glyph, *glyph ? " " : "", warning), width - 4, &part);
    for (size_t i = 0; i < part.n; i++) strvec_push(&rows, pt_fg(cx, TUI_TC_WARNING, pt_fmt(cx, "  %s", part.v[i])));
    strvec_free(&part);
    if (hint && *hint) pt_wrap(hint, width - 4, &part);
    for (size_t i = 0; i < part.n; i++) strvec_push(&rows, pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, "  %s", part.v[i])));
    strvec_free(&part);
    strvec_push(out, "");
    for (size_t i = 0; i < 3; i++) {
        const char *s = i < rows.n ? rows.v[i] : "";
        strvec_push(out, i == 2 && rows.n > 3 ? pt_cut(cx, pt_fmt(cx, "%s" PT_ELLIPSIS, s), width, NULL) : s);
    }
    strvec_free(&rows);
}

/* ---------- editors ---------- */

/* where an open editor's options landed */
typedef struct {
    int at, first, count; /* row of the first one drawn, its index, how many are drawn */
} drawn_t;

static void wrap_style(tui_paint_t *cx, const char *style, const char *s, int width, strvec_t *out) { pt_wrap(pt_style(cx, style, s), width, out); }

/* a choice menu (with the program's filter over it), a multi-select or a text field, under the row's label and hint */
static void editor_rows(tui_node_t *n, tui_paint_t *cx, const json_t *row, int width, strvec_t *out, drawn_t *drawn) {
    const json_t *control = json_get(row, "control"), *editing = pt_prop(n, "editing"), *item, *preview = pt_term(n, "menuPreview");
    const char *k = json_get_str(control, "k"), *label = json_get_str(row, "label"), *hint = json_get_str(row, "hint");
    const char *draft = json_get_str(editing, "draft"), *chosen = json_get_str(editing, "option"), *footer;
    const char *back = pt_fmt(cx, "%s to go back", cancel_cap(cx));
    bool multi = str_eq(k, "multi"), previewed = false;
    if (!draft) draft = "";
    size_t caret = caret_in(draft, json_get(editing, "cursor"));

    pt_wrap(pt_style(cx, "strong", pt_fg(cx, TUI_TC_ACCENT, label ? label : "")), width, out);
    if (hint && *hint) {
        strvec_push(out, "");
        wrap_style(cx, "muted", hint, width, out);
    }
    if (str_eq(k, "text")) {
        const char *error = json_sv(pt_term(n, "error"));
        strvec_push(out, "");
        strvec_push(out, input_line(cx, draft, caret, width, "> "));
        strvec_push(out, "");
        if (error && *error) wrap_style(cx, "error", pt_cut(cx, pt_one_line(cx, pt_tabs(cx, error)), 100, NULL), width, out);
        wrap_style(cx, "dim", pt_fmt(cx, "  %s to save \xc2\xb7 %s to cancel \xc2\xb7 Clear field to unset", confirm_cap(cx), cancel_cap(cx)), width, out);
        return;
    }
    json_arr_foreach(multi ? NULL : json_get(preview, "rows"), i, item) previewed |= str_eq(json_sv(item), json_get_str(row, "id"));
    if (previewed) {
        strvec_push(out, "");
        wrap_style(cx, "muted", "Preview:", width, out);
        pt_wrap(pt_text(cx, json_get(preview, "line")), width, out);
    }
    strvec_push(out, "");
    if (!multi && *draft) {
        const char *lead = pt_fmt(cx, " %s ", pt_fg(cx, TUI_TC_ACCENT, tui_sym_icon("search")));
        const char *field = input_line(cx, draft, caret, MAX(4, width - tui_visible_width(lead)), "");
        strvec_push(out, pt_cut(cx, pt_fmt(cx, "%s%s", lead, pt_style(cx, "strong", field)), width, NULL));
    }
    prefs_options_t options = {0};
    int selected = 0, max = multi ? MULTI_ROWS : MENU_ROWS;
    bool ordered = multi && json_get_bool(control, "ordered", false);
    prefs_options(control, &options);
    for (size_t i = options.n; i-- > 0;) {
        prefs_option_t *o = &options.v[i];
        if (str_eq(o->value, chosen)) selected = (int)i;
        if (!multi) continue;
        const char *mark = pt_fg(cx, TUI_TC_DIM, ordered ? " \xc2\xb7 " : " \xe2\x97\x8b ");
        json_arr_foreach(json_get(control, "values"), v, item)
            if (str_eq(json_sv(item), o->value)) {
                mark = pt_fg(cx, TUI_TC_ACCENT, ordered ? pt_fmt(cx, "%2zu.", v + 1) : " \xe2\x97\x8f ");
                break;
            }
        o->label = pt_fmt(cx, "%s %s", mark, o->label ? o->label : "");
    }
    drawn->at = (int)out->n;
    if (!options.n && !multi && *draft) strvec_push(out, pt_fg(cx, TUI_TC_MUTED, "  No matches"));
    else drawn->first = select_list(cx, &options, selected, width, max, pt_state(n)->option_hover, out);
    drawn->count = MIN((int)options.n, max);
    vec_free(&options);
    strvec_push(out, "");
    if (!multi) footer = pt_fmt(cx, "  %s to select \xc2\xb7 %s", confirm_cap(cx), back);
    else if (ordered)
        footer = pt_fmt(cx, "  Click to toggle \xc2\xb7 drag selected items to reorder \xc2\xb7 %s move \xc2\xb7 1-9 place \xc2\xb7 %s",
                        joined(cx, "/", pt_key_cap(cx, "left"), pt_key_cap(cx, "right"), ""), back);
    else footer = pt_fmt(cx, "  %s to toggle \xc2\xb7 %s", joined(cx, "/", "Click", confirm_cap(cx), pt_key_cap(cx, "space")), back);
    wrap_style(cx, "dim", footer, width, out);
}

/* ---------- strip, banner, footer ---------- */

static size_t result_count(const tui_node_t *n, const char *page) {
    const json_t *section;
    size_t count = 0;
    json_arr_foreach(pt_prop(n, "sections"), i, section)
        if (!page || str_eq(json_get_str(section, "page"), page)) count += json_len(json_get(section, "rows"));
    return count;
}

/* every page, or while searching the pages with results first (with counts), the rest muted; `active` picks the raised one */
static void page_strip(tui_node_t *n, tui_paint_t *cx, const char *active, int width, strvec_t *rows, pt_zones_t *zones) {
    const json_t *pages = pt_prop(n, "pages"), *section, *page;
    size_t count = json_is_arr(pages) ? json_len(pages) : 0, used = 0;
    bool searching = prefs_searching(n);
    pt_tab_t *tabs = xcalloc(count + 1, sizeof *tabs);
    int at = -1;
#define ADD_TAB(page_, muted_, count_)                                                                                      \
    do {                                                                                                                    \
        const char *icon_ = prefs_page_icon(json_get_str(page_, "icon")), *group_ = json_get_str(page_, "group"),           \
                   *id_ = json_get_str(page_, "id"), *label_ = group_ ? group_ : json_get_str(page_, "label");              \
        const char *full_ = pt_fmt(cx, "%s %s", icon_, label_ ? label_ : "");                                               \
        if (count_) full_ = pt_fmt(cx, "%s (%zu)", full_, (size_t)(count_));                                                \
        if (str_eq(id_, active)) at = (int)used;                                                                            \
        tabs[used++] = (pt_tab_t){id_, full_, (count_) ? pt_fmt(cx, "%s %zu", icon_, (size_t)(count_)) : icon_, muted_};    \
    } while (0)
    /* the pages in the order their first results come */
    json_arr_foreach(searching ? pt_prop(n, "sections") : NULL, i, section) {
        const char *id = json_get_str(section, "page");
        bool seen = !id || !*id;
        for (size_t t = 0; t < used; t++) seen |= str_eq(tabs[t].id, id);
        json_arr_foreach(pages, p, page)
            if (!seen && str_eq(json_get_str(page, "id"), id)) {
                ADD_TAB(page, false, result_count(n, id));
                break;
            }
    }
    size_t matched = used;
    json_arr_foreach(pages, p, page) {
        bool seen = false;
        for (size_t t = 0; t < matched; t++) seen |= str_eq(tabs[t].id, json_get_str(page, "id"));
        if (!seen) ADD_TAB(page, searching, (size_t)0);
    }
#undef ADD_TAB
    pt_tab_bar(cx, tabs, used, at, width, pt_state(n)->tab_hover, rows, zones);
    free(tabs);
}

static const char *search_banner(tui_node_t *n, tui_paint_t *cx, const tui_node_t *field, int width) {
    size_t count = result_count(n, NULL);
    const char *query = pt_str(n, "query"), *lead = pt_fmt(cx, " %s ", pt_fg(cx, TUI_TC_ACCENT, tui_sym_icon("search")));
    const char *matches = count == 1 ? "1 match" : pt_fmt(cx, "%zu matches", count);
    int input = MAX(4, width - tui_visible_width(lead) - (tui_visible_width(matches) + 1) - 1);
    const char *line = input_line(cx, query, caret_in(query, field ? pt_prop(field, "cursor") : NULL), input, "");
    return pt_cut(cx, pt_fmt(cx, "%s%s %s ", lead, pt_style(cx, "strong", line), pt_fg(cx, count ? TUI_TC_DIM : TUI_TC_WARNING, matches)), width, NULL);
}

static const char *footer_hint(tui_node_t *n, tui_paint_t *cx, size_t runs) {
    const char *dot = " \xc2\xb7 ", *own = json_sv(pt_term(n, "hint")), *confirm = confirm_cap(cx), *cancel = cancel_cap(cx), *tab = pt_key_cap(cx, "tab");
    const char *pages = pt_fmt(cx, "%s to switch tabs", joined(cx, "/", pt_key_cap(cx, "left"), pt_key_cap(cx, "right"), ""));
    const char *close = pt_fmt(cx, "%s to close", cancel);
    if (own) return own;
    if (prefs_searching(n)) return pt_fmt(cx, "%s to change%s%s to jump tabs%s%s to exit search", confirm, dot, tab, dot, cancel);
    if (json_truthy(pt_term(n, "sectionFocus"))) {
        const char *jump = joined(cx, "/", pt_action_cap(cx, "tui.select.up"), pt_action_cap(cx, "tui.select.down"), "");
        const char *settings = joined(cx, "/", tab, confirm, "");
        if (*jump) jump = pt_fmt(cx, "%s to jump sections", jump);
        if (*settings) settings = pt_fmt(cx, "%s to settings", settings);
        return joined(cx, dot, joined(cx, dot, jump, settings, ""), pages, close);
    }
    const char *nav = runs >= 2 ? pt_fmt(cx, "%s to jump sections%s%s", tab, dot, pages) : pt_fmt(cx, "%s to switch tabs", tab);
    return pt_fmt(cx, "%s to change%s%s%sType to search%s%s", joined(cx, "/", confirm, pt_key_cap(cx, "space"), ""), dot, nav, dot, dot, close);
}

/* ---------- the window ---------- */

static tui_node_t *child_of(tui_node_t *n, const char *role) {
    for (size_t i = 0; i < tui_node_count(n); i++)
        if (str_eq(pt_str(tui_node_at(n, i), "role"), role)) return tui_node_at(n, i);
    return NULL;
}

static void child_rows(tui_paint_t *cx, tui_node_t *child, int width, strvec_t *out) {
    const tui_block_t *b = tui_paint_child(cx, child, width, -1);
    for (size_t i = 0; i < b->rows.n; i++) strvec_push(out, b->rows.v[i]);
}

static void paint_prefs(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx), inner = MAX(1, width - 4);
    int height = MAX(14, tui_paint_height(cx) >= 0 ? tui_paint_height(cx) : DEFAULT_HEIGHT);
    bool searching = prefs_searching(n);
    tui_node_t *preview = searching ? NULL : child_of(n, ROLE_PREVIEW), *editor = child_of(n, ROLE_EDITOR), *under;
    prefs_items_t items = {0};
    prefs_runs_t runs = {0};
    prefs_items(n, cx, &items);
    if (!searching) prefs_runs(&items, &runs);
    const char *selected = prefs_selected(n, &items), *active = pt_str(n, "page"), *title = json_sv(pt_term(n, "title"));
    int at = prefs_index_of(&items, selected);
    if (searching) { /* the page of the selected result */
        const char *page = json_sv(pt_term(n, "page"));
        active = page ? page : at >= 0 && items.v[at].page ? items.v[at].page : active;
    }
    strvec_t strip = {0}, content = {0}, below = {0};
    pt_zones_t zones = {0};
    page_strip(n, cx, active, inner, &strip, &zones);
    if (preview) {
        strvec_push(&below, "");
        strvec_push(&below, pt_fg(cx, TUI_TC_MUTED, "Preview:"));
        child_rows(cx, preview, inner, &below);
    }
    int top = 2 + (int)strip.n + searching, rows = MAX(7, height - top - 3 - (int)below.n);

    /* the whole window first: pointer motion anywhere clears the highlights */
    tui_block_hit(out, 0, 0, width, height, n, "window", NULL);
    const json_t *row = prefs_editing_row(n);
    if (editor || row) tui_block_hit(out, top, 2, inner, rows, n, "editor", NULL);
    if (editor) {
        child_rows(cx, editor, inner, &content);
    } else if (row) {
        const json_t *control = json_get(row, "control");
        const char *k = json_get_str(control, "k");
        drawn_t drawn = {0};
        prefs_options_t options = {0};
        editor_rows(n, cx, row, inner, &content, &drawn);
        if (!str_eq(k, "text") && !str_eq(k, "multi") && (under = child_of(n, ROLE_MENU_FOOTER))) {
            strvec_push(&content, "");
            child_rows(cx, under, inner, &content);
        }
        prefs_options(control, &options);
        for (int i = 0; i < drawn.count; i++)
            tui_block_hit(out, top + drawn.at + i, 2, inner, 1, n, pt_fmt(cx, "opt:%s", options.v[drawn.first + i].value), NULL);
        vec_free(&options);
    } else {
        list_t list = {0};
        settings_list(n, cx, &items, selected, inner, MAX(3, rows - 4), &list);
        content = list.rows;
        tui_block_hit(out, top, 2, inner, rows, n, "content", NULL);
        for (size_t i = 0; list.sidebar && i < runs.n; i++)
            tui_block_hit(out, top + (int)i, 2, list.sidebar, 1, n, pt_fmt(cx, "jump:%s", items.v[runs.v[i].first].id), NULL);
        for (int i = 0; i < list.shown; i++)
            if (items.v[list.first + i].row)
                tui_block_hit(out, top + i, 2 + list.sidebar, inner - list.sidebar, 1, n, pt_fmt(cx, "row:%s", items.v[list.first + i].id), NULL);
        if (items.n) description_rows(n, cx, at >= 0 ? items.v[at].row : NULL, inner, &content);
    }

    pt_row(out, frame_top(cx, width, title ? title : pt_str(n, "title")));
    for (size_t i = 0; i < strip.n; i++) frame_row(cx, out, strip.v[i], width);
    for (size_t i = 0; i < zones.n; i++)
        tui_block_hit(out, 1 + zones.v[i].row, 2 + zones.v[i].start, zones.v[i].end - zones.v[i].start, 1, n, pt_fmt(cx, "tab:%s", zones.v[i].id), NULL);
    pt_row(out, frame_rule(cx, width, "teeRight", "teeLeft"));
    if (searching) frame_row(cx, out, search_banner(n, cx, child_of(n, ROLE_SEARCH), inner), width);
    for (int i = 0; i < rows; i++) frame_row(cx, out, i < (int)content.n ? content.v[i] : "", width);
    for (size_t i = 0; i < below.n; i++) frame_row(cx, out, below.v[i], width);
    pt_row(out, frame_rule(cx, width, "teeRight", "teeLeft"));
    frame_row(cx, out, pt_fg(cx, TUI_TC_DIM, footer_hint(n, cx, runs.n)), width);
    pt_row(out, frame_rule(cx, width, "bottomLeft", "bottomRight"));
    strvec_free(&strip);
    strvec_free(&content);
    strvec_free(&below);
    vec_free(&zones);
    vec_free(&items);
    vec_free(&runs);
}

void pt_prefs_init(void) { tui_painter_define("prefs", paint_prefs); }
