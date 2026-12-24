/* menu.c - `menu`: a trigger (`text`/icon, caret) and, while `open`, its rows under it in a rounded box: headers dim, `-`
 * separators as rules, check marks, keys at the row's end, details muted under the label, the program's `active` row on the
 * selection band, disabled rows dim (port of omp packages/tui/src/term/painters/menu.ts and widgets/menu.ts).
 *
 * Input. Closed: ⏎/␣/↓ open it (`toggle`). Open: ↑/↓ move the highlight (`select`), ⏎/␣ choose (`action` with the row's id, the
 * new state for check and radio rows), ⎋ closes. A trigger click toggles, a row click chooses. */
#include "tui/term/kinds.h"

static const char *item_id(const json_t *item) { return json_get_str(item, "id"); }

static const char *trigger_text(tui_paint_t *cx, tui_node_t *n) {
    const char *icon = pt_str(n, "icon"), *text = pt_str(n, "text"), *look = pt_str(n, "trigger"), *glyph = icon ? tui_sym_icon(icon) : "";
    if (!text) text = "";
    const char *label = pt_fmt(cx, "%s%s%s", glyph, *glyph && *text ? " " : "", text);
    label = pt_fmt(cx, "[ %s%s ]", *label ? label : PT_ELLIPSIS, json_truthy(pt_prop(n, "caret")) ? " \xe2\x96\xbe" : "");
    if (json_truthy(pt_prop(n, "disabled"))) return pt_fg(cx, TUI_TC_DIM, label);
    if (str_eq(look, "primary")) return pt_style(cx, "strong", pt_fg(cx, TUI_TC_ACCENT, label));
    return str_eq(look, "quiet") ? pt_fg(cx, TUI_TC_MUTED, label) : label;
}

static void item_rows(tui_paint_t *cx, tui_block_t *out, const json_t *item, int width, bool active, const char *side) {
    bool check = json_get(item, "checked") || json_get(item, "radio"), disabled = json_truthy(json_get(item, "disabled"));
    const char *mark = !check ? "" : json_truthy(json_get(item, "checked")) ? "\xe2\x9c\x93 " : "  ";
    const char *icon = json_get_str(item, "icon"), *label = json_get_str(item, "label"), *detail = json_get_str(item, "detail");
    const char *keys = pt_keycaps(cx, json_get(item, "keys"));
    const char *text = pt_fmt(cx, "%s%s%s%s%s", mark, icon ? tui_sym_icon(icon) : "", icon ? " " : "", label ? label : item_id(item),
                              json_get(item, "items") ? " \xe2\x96\xb8" : "");
    int keys_width = tui_visible_width(keys);
    const char *line = pt_cut(cx, text, MAX(0, width - (keys_width ? keys_width + 2 : 0)), NULL);
    if (keys_width) line = pt_fmt(cx, "%s%*s%s", line, MAX(2, width - tui_visible_width(line) - keys_width), "", pt_fg(cx, TUI_TC_DIM, keys));
    line = pt_pad(cx, pt_cut(cx, line, width, NULL), width);
    if (disabled) line = pt_fg(cx, TUI_TC_DIM, line);
    else if (json_truthy(json_get(item, "danger"))) line = pt_fg(cx, TUI_TC_ERROR, line);
    if (active && !disabled) line = pt_bg(cx, TUI_TC_SELECTED_BG, line);
    pt_row(out, pt_fmt(cx, "%s %s %s", side, line, side));
    if (!detail || !*detail) return;
    detail = pt_fmt(cx, "%*s%s", tui_visible_width(mark), "", detail);
    pt_row(out, pt_fmt(cx, "%s %s %s", side, pt_fg(cx, TUI_TC_MUTED, pt_pad(cx, pt_cut(cx, detail, width, NULL), width)), side));
}

static void paint_menu(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx), inner = MAX(1, width - 4);
    if (width <= 0) return;
    const char *trigger = pt_cut(cx, trigger_text(cx, n), width, NULL), *line = pt_box("horizontal"), *active = pt_str(n, "active");
    pt_row(out, trigger);
    tui_block_hit(out, 0, 0, tui_visible_width(trigger), 1, n, "", NULL);
    if (!pt_flag(n, "open")) return;
    const char *side = pt_fg(cx, TUI_TC_BORDER, pt_box("vertical")), *rule = pt_repeat(cx, line, inner + 2);
    const json_t *item;
    pt_row(out, pt_fg(cx, TUI_TC_BORDER, pt_fmt(cx, "%s%s%s", pt_box("topLeft"), rule, pt_box("topRight"))));
    json_arr_foreach(pt_prop(n, "items"), i, item) {
        const char *header = json_is_str(item) ? json_sv(item) : json_get_str(item, "header");
        if (json_is_str(item) && !strcmp(header, "-")) {
            pt_row(out, pt_fg(cx, TUI_TC_BORDER, pt_fmt(cx, "%s%s%s", pt_box("teeRight"), rule, pt_box("teeLeft"))));
        } else if (header) {
            pt_row(out, pt_fmt(cx, "%s %s %s", side, pt_fg(cx, TUI_TC_DIM, pt_pad(cx, pt_cut(cx, header, inner, NULL), inner)), side));
        } else if (item_id(item)) {
            int start = (int)out->rows.n;
            item_rows(cx, out, item, inner, str_eq(item_id(item), active), side);
            if (!json_truthy(json_get(item, "disabled")))
                tui_block_hit(out, start, 0, width, (int)out->rows.n - start, n, item_id(item), NULL);
        }
    }
    pt_row(out, pt_fg(cx, TUI_TC_BORDER, pt_fmt(cx, "%s%s%s", pt_box("bottomLeft"), rule, pt_box("bottomRight"))));
    if (width >= 5) return;
    for (size_t i = 0; i < out->rows.n; i++) { /* narrower than the box itself */
        char *cut = tui_truncate_to_width(out->rows.v[i], width, "");
        free(out->rows.v[i]);
        out->rows.v[i] = cut;
    }
}

static void choose(tui_node_t *n, const json_t *item) {
    if (json_truthy(json_get(item, "disabled")) || json_get(item, "items")) return;
    bool radio = json_get(item, "radio") != NULL, check = radio || json_get(item, "checked");
    pt_emit(n, (tui_event_t){.type = TUI_EV_ACTION, .act = item_id(item), .has_on = check, .on = check && (radio || !json_truthy(json_get(item, "checked")))});
}

/* the event carries the new `collapsed`: the state it is open in now */
static void toggle(tui_node_t *n) {
    if (!json_truthy(pt_prop(n, "disabled"))) pt_emit(n, (tui_event_t){.type = TUI_EV_TOGGLE, .on = pt_flag(n, "open")});
}

static bool menu_key(tui_node_t *n, const tui_key_t *k, tui_surface_t *s, int page_rows) {
    bool choosing = tui_kb(k, "tui.select.confirm") || tui_key_matches(k, "space");
    if (!pt_flag(n, "open")) {
        if (!choosing && !tui_kb(k, "tui.select.down")) return false;
        toggle(n);
        return true;
    }
    VEC(const json_t *) rows = {0};
    const json_t *item;
    int at = -1, step = tui_kb(k, "tui.select.up") ? -1 : tui_kb(k, "tui.select.down") ? 1 : 0;
    json_arr_foreach(pt_prop(n, "items"), i, item) {
        if (!item_id(item) || json_truthy(json_get(item, "disabled"))) continue;
        if (str_eq(item_id(item), pt_str(n, "active"))) at = (int)rows.n;
        vec_push(&rows, item);
    }
    int count = (int)rows.n, next = at < 0 ? (step > 0 ? 0 : count - 1) : count ? (at + step + count) % count : 0;
    const json_t *target = !count ? NULL : step ? rows.v[next] : at >= 0 ? rows.v[at] : NULL;
    vec_free(&rows);
    if (step) {
        if (target) pt_emit(n, (tui_event_t){.type = TUI_EV_SELECT, .item = item_id(target)});
    } else if (choosing) {
        if (target) choose(n, target);
    } else if (tui_kb(k, "tui.select.cancel")) {
        toggle(n);
    } else {
        return false;
    }
    return true;
}

static bool menu_mouse(tui_node_t *n, const tui_key_t *k, int row, int col, const tui_hit_t *hit, tui_surface_t *s) {
    pt_mouse_t m = pt_mouse(k);
    if (m.kind != PT_PRESS || m.button != 0) return false;
    if (!hit->item || !*hit->item) {
        toggle(n);
        return true;
    }
    const json_t *item;
    json_arr_foreach(pt_prop(n, "items"), i, item) {
        if (!str_eq(item_id(item), hit->item)) continue;
        choose(n, item);
        break;
    }
    return true;
}

void pt_menu_init(void) {
    tui_painter_define("menu", paint_menu);
    tui_widget_define("menu", &(tui_widget_t){.key = menu_key, .mouse = menu_mouse});
}
