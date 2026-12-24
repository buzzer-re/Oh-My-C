/* kbd.c - `kbd`: a key combination (`ctrl+o`), dimmed (port of omp packages/tui/src/term/painters/kbd.ts). */
#include "tui/term/kinds.h"

static void paint_kbd(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    sb_t b = SB_INIT;
    const json_t *key;
    json_arr_foreach(pt_prop(n, "keys"), i, key) sb_appendf(&b, "%s%s", i ? "+" : "", json_is_str(key) ? json_sv(key) : "");
    const char *keys = pt_keep(cx, sb_detach(&b));
    if (*keys) pt_line(cx, out, pt_style(cx, "dim", keys));
}

void pt_kbd_init(void) { tui_painter_define("kbd", paint_kbd); }
