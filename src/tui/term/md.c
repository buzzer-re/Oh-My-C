/* md.c - `md`: Markdown prose at the block's width. A streaming node (`stream`) draws its growing source the way the finished
 * text will look: open links and math close speculatively. Its finished blocks are the block's stable head, so the main region
 * can move them into history early (port of omp packages/tui/src/term/painters/md.ts). Links of a scheme the program routes
 * itself are not ported: omc has no extension link schemes. */
#include "tui/term/kinds.h"

#include "tui/markdown.h"
#include "tui/mdstream.h"

static void paint_md(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *text = pt_str(n, "text");
    int width = tui_paint_width(cx);
    if (!text || !text[strspn(text, " \t\r\n")] || width <= 0) return;
    tui_md_opts_t opts;
    tui_md_opts_default(&opts);
    opts.theme = tui_paint_theme(cx);
    if (!pt_flag(n, "stream")) {
        tui_md_render(text, width, &opts, &out->rows);
        return;
    }
    char *held = xstrdup(text);
    tui_md_hold_pending_bullet(held);
    size_t len;
    char *closed = tui_md_speculative(held, strlen(held), &len);
    const char *source = closed ? closed : held;
    tui_md_render(source, width, &opts, &out->rows);
    out->stable = tui_md_stable_rows(source, width, &opts, &out->rows);
    free(closed);
    free(held);
}

void pt_md_init(void) { tui_painter_define("md", paint_md); }
