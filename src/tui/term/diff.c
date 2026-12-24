/* diff.c - `diff`: a file change as gutter-numbered rows, a dim `…` row between hunks. Long lines wrap under their gutter
 * unless `wrap` is false. `text` (unified or compact diff text) stands in for `hunks` (port of omp
 * packages/tui/src/term/painters/diff.ts). */
#include "tui/diff.h"
#include "tui/term/kinds.h"

static void paint_diff(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    const json_t *hunks = pt_prop(n, "hunks");
    json_t *own = NULL;
    if (!json_is_arr(hunks)) {
        const char *text = pt_str(n, "text");
        hunks = own = tui_diff_parse(pt_keep(cx, pt_sanitize(text ? text : "")));
    }
    if (json_len(hunks) && width > 0) {
        const json_t *wrap = pt_prop(n, "wrap");
        bool cut = json_is_bool(wrap) && !wrap->u.b;
        char *text = tui_diff_compact(hunks);
        strvec_t rows = {0};
        tui_diff_rows(text, pt_str(n, "path"), pt_str(n, "lang"), &rows);
        for (size_t i = 0; i < rows.n; i++) {
            if (cut) strvec_push_own(&out->rows, tui_truncate_to_width(rows.v[i], width, NULL));
            else tui_diff_wrap_row(rows.v[i], width, &out->rows);
        }
        strvec_free(&rows);
        free(text);
    }
    json_free(own);
}

void pt_diff_init(void) { tui_painter_define("diff", paint_diff); }
