/* button.c - `button`: a bracketed label (icon, text, keycaps) in the variant's color: primary bold accent, danger red, quiet
 * muted, a pressed toggle on the selection band; disabled and busy buttons are dim. ⏎/␣ on a focused one and a click run its
 * `actions.click` (else `click`) (port of omp packages/tui/src/term/painters/button.ts and widgets/button.ts). */
#include "tui/term/kinds.h"

#include <ctype.h>

const char *pt_keycaps(tui_paint_t *cx, const json_t *keys) {
    static const char *const GLYPHS[][2] = {
        {"enter", "\xe2\x8f\x8e"}, {"escape", "\xe2\x8e\x8b"}, {"esc", "\xe2\x8e\x8b"},       {"tab", "\xe2\x87\xa5"},   {"space", "\xe2\x90\xa3"},
        {"backspace", "\xe2\x8c\xab"}, {"up", "\xe2\x86\x91"}, {"down", "\xe2\x86\x93"},      {"left", "\xe2\x86\x90"},  {"right", "\xe2\x86\x92"},
        {"ctrl", "^"},             {"alt", "\xe2\x8c\xa5"},    {"shift", "\xe2\x87\xa7"},     {"super", "\xe2\x8c\x98"}};
    sb_t b = SB_INIT;
    size_t n = json_is_str(keys) ? 1 : json_is_arr(keys) ? json_len(keys) : 0;
    for (size_t i = 0; i < n; i++) {
        const char *key = json_sv(json_is_str(keys) ? keys : json_at(keys, i)), *glyph = NULL;
        if (!key) continue;
        for (size_t k = 0; k < ARRAY_LEN(GLYPHS); k++)
            if (!strcmp(key, GLYPHS[k][0])) glyph = GLYPHS[k][1];
        if (glyph) sb_append(&b, glyph);
        else if (strlen(key) == 1) sb_putc(&b, (char)toupper((unsigned char)*key));
        else sb_append(&b, key);
    }
    return pt_keep(cx, sb_detach(&b));
}

const char *pt_click_action(const tui_node_t *n) {
    const char *act = json_get_str(pt_prop(n, "actions"), "click");
    return act ? act : "click";
}

bool pt_button_inert(const tui_node_t *n) { return json_truthy(pt_prop(n, "disabled")) || json_truthy(pt_prop(n, "busy")); }

const char *pt_button_label(tui_paint_t *cx, const tui_node_t *n, bool focused) {
    const char *icon = pt_str(n, "icon"), *text = pt_str(n, "text"), *variant = pt_str(n, "variant");
    const char *parts[3] = {icon ? tui_sym_icon(icon) : "", text ? text : "", pt_keycaps(cx, pt_prop(n, "keys"))};
    if (json_truthy(pt_prop(n, "busy"))) parts[0] = pt_spinner_still(cx);
    sb_t b = SB_INIT;
    sb_putc(&b, '[');
    for (size_t i = 0; i < ARRAY_LEN(parts); i++)
        if (*parts[i]) sb_appendf(&b, " %s", parts[i]);
    sb_append(&b, b.len > 1 ? " ]" : "  ]");
    const char *label = pt_keep(cx, sb_detach(&b));
    if (pt_button_inert(n)) return pt_fg(cx, TUI_TC_DIM, label);
    if (str_eq(variant, "primary")) label = pt_style(cx, "strong", pt_fg(cx, TUI_TC_ACCENT, label));
    else if (str_eq(variant, "danger")) label = pt_fg(cx, TUI_TC_ERROR, label);
    else if (str_eq(variant, "quiet")) label = pt_fg(cx, TUI_TC_MUTED, label);
    return json_truthy(pt_prop(n, "on")) || focused ? pt_bg(cx, TUI_TC_SELECTED_BG, label) : label;
}

static void paint_button(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    if (tui_paint_width(cx) <= 0) return;
    const char *row = pt_cut(cx, pt_button_label(cx, n, tui_paint_focused(cx, n)), tui_paint_width(cx), NULL);
    pt_row(out, row);
    if (!pt_button_inert(n)) tui_block_hit(out, 0, 0, tui_visible_width(row), 1, n, NULL, pt_click_action(n));
}

static bool button_key(tui_node_t *n, const tui_key_t *k, tui_surface_t *s, int page_rows) {
    if (!tui_key_matches(k, "space") && !tui_kb(k, "tui.select.confirm")) return false;
    if (!pt_button_inert(n)) pt_emit(n, (tui_event_t){.type = TUI_EV_ACTION, .act = pt_click_action(n)});
    return true;
}

void pt_button_init(void) {
    tui_painter_define("button", paint_button);
    tui_widget_define("button", &(tui_widget_t){.key = button_key});
}
