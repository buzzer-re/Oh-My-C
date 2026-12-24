/* kv.c - `kv`: key/value facts. `grid` (default) aligns values in a column after the widest key and wraps each value beside
 * its key; `inline` flows `key value` pairs separated by ` · ` (port of omp packages/tui/src/term/painters/kv.ts). */
#include "tui/term/kinds.h"

static const char *key_of(tui_paint_t *cx, const json_t *item) {
    const json_t *k = json_get(item, "k");
    return json_is_str(k) ? pt_style(cx, "muted", json_sv(k)) : pt_text(cx, k);
}

static void paint_kv(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const json_t *items = pt_prop(n, "items"), *item;
    int width = tui_paint_width(cx);
    if (!json_len(items) || width <= 0) return;
    if (str_eq(pt_str(n, "layout"), "inline")) {
        const char *sep = pt_style(cx, "dim", " \xc2\xb7 ");
        sb_t b = SB_INIT;
        json_arr_foreach(items, i, item) sb_appendf(&b, "%s%s %s", i ? sep : "", key_of(cx, item), pt_text(cx, json_get(item, "v")));
        pt_wrap(pt_keep(cx, sb_detach(&b)), width, &out->rows);
        return;
    }
    int key_width = 0;
    json_arr_foreach(items, i, item) key_width = MAX(key_width, tui_visible_width(key_of(cx, item)));
    key_width = MIN(key_width, MAX(1, width * 2 / 5)); /* keys never take more than this share of the row */
    int value_width = width - key_width - 2;
    json_arr_foreach(items, i, item) {
        strvec_t keys = {0}, values = {0};
        const char *value = pt_text(cx, json_get(item, "v"));
        pt_wrap(key_of(cx, item), key_width, &keys);
        if (value_width < 1) {
            for (size_t r = 0; r < keys.n; r++) pt_row(out, keys.v[r]);
            pt_wrap(value, width, &out->rows);
        } else {
            if (*value) pt_wrap(value, value_width, &values);
            for (size_t r = 0; r < MAX(1, MAX(keys.n, values.n)); r++) {
                const char *key = r < keys.n ? keys.v[r] : "";
                pt_row(out, r < values.n ? pt_fmt(cx, "%s  %s", pt_pad(cx, key, key_width), values.v[r]) : key);
            }
        }
        strvec_free(&keys);
        strvec_free(&values);
    }
}

void pt_kv_init(void) { tui_painter_define("kv", paint_kv); }
