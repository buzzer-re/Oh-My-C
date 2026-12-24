/* tabs.c - `tabs`: a strip of tab buttons, the active one raised on the selection band. When the full labels do not fit one row,
 * tabs farthest from the active one shrink to their short form first; wrapping onto more rows is the last resort. ←/→ and
 * Tab/Shift+Tab step to the neighbouring tab, wrapping and skipping muted ones (port of omp
 * packages/tui/src/term/painters/tabs.ts and widgets/tabs.ts). */
#include "tui/term/kinds.h"

void pt_tab_bar(tui_paint_t *cx, const pt_tab_t *tabs, size_t n, int active, int width, const char *hover, strvec_t *rows, pt_zones_t *zones) {
    int max = MAX(1, width), total = 2 * (int)(n ? n - 1 : 0);
    const char **labels = xcalloc(n + 1, sizeof *labels);
    for (size_t i = 0; i < n; i++) {
        labels[i] = tabs[i].label;
        total += tui_visible_width(labels[i]) + 2;
    }
    /* the farthest first; of two as far, the one before the active tab */
    for (int d = (int)n; d > 0 && total > max; d--)
        for (int side = -1; side <= 1 && total > max; side += 2) {
            int i = active + side * d;
            if (i < 0 || i >= (int)n || !tabs[i].short_label) continue;
            total += tui_visible_width(tabs[i].short_label) - tui_visible_width(labels[i]);
            labels[i] = tabs[i].short_label;
        }
    sb_t line = SB_INIT;
    int used = 0;
#define END_ROW() (strvec_push_own(rows, sb_detach(&line)), used = 0)
    for (size_t i = 0; i < n; i++) {
        const char *text = pt_fmt(cx, " %s ", labels[i]);
        int cells = tui_visible_width(text);
        if (tabs[i].muted) text = pt_fg(cx, TUI_TC_DIM, text);
        else if ((int)i == active) text = pt_style(cx, "strong", pt_bg(cx, TUI_TC_SELECTED_BG, pt_fg(cx, TUI_TC_TEXT, text)));
        else if (str_eq(tabs[i].id, hover)) text = pt_bg(cx, TUI_TC_SELECTED_BG, pt_fg(cx, TUI_TC_TEXT, text));
        else text = pt_fg(cx, TUI_TC_MUTED, text);
        if (cells > max) {
            if (line.len) END_ROW();
            vec_push(zones, ((pt_zone_t){tabs[i].id, (int)rows->n, 0, max}));
            strvec_push(rows, pt_cut(cx, text, max, NULL));
        } else {
            if (used > 0 && used + cells > max) END_ROW();
            vec_push(zones, ((pt_zone_t){tabs[i].id, (int)rows->n, used, used + cells}));
            sb_append(&line, text);
            used += cells;
        }
        if (i + 1 < n) { /* the gap to the next tab wraps like a tab does */
            if (used > 0 && used + 2 > max) END_ROW();
            if (max >= 2) sb_append(&line, "  "), used += 2;
            else strvec_push(rows, " ");
        }
    }
    if (line.len || !rows->n) END_ROW();
#undef END_ROW
    free(labels);
}

/* a `muted` span marks a tab without matches: it is drawn dim as a whole */
static bool muted_label(const json_t *label) {
    const json_t *span;
    json_arr_foreach(label, i, span) {
        for (const char *p = json_get_str(span, "s"); p && *p;) {
            size_t n = strcspn(p, " ");
            if (n == 5 && !strncmp(p, "muted", 5)) return true;
            p += n + (p[n] == ' ');
        }
    }
    return false;
}

static int active_index(const tui_node_t *n) {
    const json_t *item;
    json_arr_foreach(pt_prop(n, "items"), i, item)
        if (str_eq(json_get_str(item, "id"), pt_str(n, "active"))) return (int)i;
    return -1;
}

static void paint_tabs(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    if (tui_paint_width(cx) <= 0) return;
    const json_t *items = pt_prop(n, "items"), *item;
    size_t count = json_is_arr(items) ? json_len(items) : 0;
    pt_tab_t *tabs = xcalloc(count + 1, sizeof *tabs);
    json_arr_foreach(items, i, item) {
        const json_t *label = json_get(item, "label");
        bool muted = muted_label(label);
        tabs[i] = (pt_tab_t){json_get_str(item, "id"), muted ? pt_plain(cx, label) : pt_text(cx, label), NULL, muted};
    }
    pt_zones_t zones = {0};
    pt_tab_bar(cx, tabs, count, active_index(n), tui_paint_width(cx), NULL, &out->rows, &zones);
    for (size_t i = 0; i < zones.n; i++)
        tui_block_hit(out, zones.v[i].row, zones.v[i].start, zones.v[i].end - zones.v[i].start, 1, n, zones.v[i].id, NULL);
    vec_free(&zones);
    free(tabs);
}

static bool tabs_key(tui_node_t *n, const tui_key_t *k, tui_surface_t *s, int page_rows) {
    const json_t *items = pt_prop(n, "items");
    int count = json_is_arr(items) ? (int)json_len(items) : 0, step;
    if (tui_key_matches(k, "right") || tui_key_matches(k, "tab")) step = 1;
    else if (tui_key_matches(k, "left") || tui_key_matches(k, "shift+tab")) step = count - 1;
    else return false;
    if (count == 0) return false;
    int at = MAX(0, active_index(n));
    for (int i = 0; i < count; i++) {
        at = (at + step) % count;
        const json_t *item = json_at(items, (size_t)at);
        if (muted_label(json_get(item, "label"))) continue;
        const char *id = json_get_str(item, "id");
        if (!str_eq(id, pt_str(n, "active"))) pt_emit(n, (tui_event_t){.type = TUI_EV_SELECT, .item = id});
        break;
    }
    return true;
}

void pt_tabs_init(void) {
    tui_painter_define("tabs", paint_tabs);
    tui_widget_define("tabs", &(tui_widget_t){.key = tabs_key});
}
