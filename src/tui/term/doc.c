/* doc.c - `doc`: a Markdown document the user reads (and, natively, edits and comments on). The terminal draws the Markdown and
 * lists the comments under it: each quoted excerpt with its note (port of omp packages/tui/src/term/painters/doc.ts). */
#include "tui/term/kinds.h"

#include "tui/markdown.h"

static void paint_doc(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    const char *text = pt_str(n, "text");
    if (width <= 0) return;
    if (text && text[strspn(text, " \t\r\n")]) {
        tui_md_opts_t opts;
        tui_md_opts_default(&opts);
        opts.theme = tui_paint_theme(cx);
        tui_md_render(text, width, &opts, &out->rows);
    }
    const json_t *comment;
    json_arr_foreach(pt_prop(n, "comments"), i, comment) {
        const char *quote = json_get_str(comment, "quote"), *note = json_get_str(comment, "note");
        pt_row(out, "");
        pt_row(out, pt_cut(cx, pt_fmt(cx, "%s %s", pt_fg(cx, TUI_TC_DIM, tui_sym("md.quoteBorder")),
                                      pt_fg(cx, TUI_TC_MUTED, pt_one_line(cx, quote ? quote : ""))),
                           width, NULL));
        pt_wrap(pt_fmt(cx, "  %s %s", pt_fg(cx, TUI_TC_ACCENT, "\xe2\x9c\x8e"), note ? note : ""), width, &out->rows);
    }
}

void pt_doc_init(void) { tui_painter_define("doc", paint_doc); }
