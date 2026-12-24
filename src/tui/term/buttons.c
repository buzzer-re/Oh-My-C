/* buttons.c - `buttons`: its `button`/`menu` children side by side (one cell apart, two in a toolbar), cut at the width, the
 * child under the keyboard on the selection band. ←/→ and Tab/Shift+Tab move it, ⏎/␣ run its click action (port of omp
 * packages/tui/src/term/painters/buttons.ts and widgets/buttons.ts). */
#include "tui/term/kinds.h"

static bool is_button(const tui_node_t *n) { return strcmp(tui_node_kind(n), "button") == 0; }

static void paint_buttons(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx), focus = tui_paint_focused(cx, n) ? pt_state(n)->focus : -1, col = 0;
    if (width <= 0) return;
    const char *gap = str_eq(pt_str(n, "variant"), "toolbar") ? "  " : " ";
    sb_t row = SB_INIT;
    for (size_t i = 0; i < tui_node_count(n); i++) {
        tui_node_t *child = tui_node_at(n, i);
        const char *text;
        if (is_button(child)) {
            text = pt_button_label(cx, child, (int)i == focus);
        } else {
            const tui_block_t *b = tui_paint_child(cx, child, MAX(1, width - col), -1);
            text = b->rows.n ? pt_fmt(cx, "%s", b->rows.v[0]) : "";
        }
        if (!*text) continue;
        if (row.len) {
            sb_append(&row, gap);
            col += (int)strlen(gap);
        }
        sb_append(&row, text);
        int cells = tui_visible_width(text);
        if (is_button(child) && col < width) tui_block_hit(out, 0, col, cells, 1, child, NULL, pt_click_action(child));
        col += cells;
    }
    strvec_push_own(&out->rows, tui_truncate_to_width(sb_cstr(&row), width, NULL));
    sb_free(&row);
}

static bool buttons_key(tui_node_t *n, const tui_key_t *k, tui_surface_t *s, int page_rows) {
    VEC(tui_node_t *) buttons = {0};
    for (size_t i = 0; i < tui_node_count(n); i++)
        if (is_button(tui_node_at(n, i))) vec_push(&buttons, tui_node_at(n, i));
    int count = (int)buttons.n, at = MIN(pt_state(n)->focus, count - 1), step = 0;
    tui_node_t *button = count ? buttons.v[at] : NULL;
    vec_free(&buttons);
    if (!button) return false;
    if (tui_kb(k, "tui.select.confirm") || tui_key_matches(k, "space")) {
        if (!pt_button_inert(button)) pt_emit(n, (tui_event_t){.type = TUI_EV_ACTION, .act = pt_click_action(button)});
        return true;
    }
    if (tui_key_matches(k, "left") || tui_key_matches(k, "shift+tab")) step = count - 1;
    else if (tui_key_matches(k, "right") || tui_key_matches(k, "tab")) step = 1;
    else return false;
    pt_state_set_int(n, &pt_state(n)->focus, (at + step) % count);
    return true;
}

void pt_buttons_init(void) {
    tui_painter_define("buttons", paint_buttons);
    tui_widget_define("buttons", &(tui_widget_t){.key = buttons_key});
}
