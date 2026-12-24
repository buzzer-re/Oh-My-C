/* rows.h - rows drawn for a text terminal as a Tern terminal takes them. omp has no counterpart: its components describe
 * themselves, omc's still draw rows (the canvas bridge of tui/node.h). */
#ifndef OMC_TUI_NATIVE_ROWS_H
#define OMC_TUI_NATIVE_ROWS_H

#include "tui/node.h"

/* Makes `rows` self-contained: cut to `width`, styles closed at the end of each, and a TUI_CURSOR_MARKER turned into a
 * reverse-video cell. Tern draws a `rows` node as text without a caret, and its own caret appears only in the `editor` or
 * `input` that has the focus, so the caret has to be part of the text. Returns false when nothing shows in them. */
bool tsp_rows_clean(strvec_t *rows, int width);

/* the row stands for an image (tui_image_render() while the UI is native) */
bool tsp_rows_have_images(const strvec_t *rows);
/* describes `rows` (cleaned) as the children of `col`: a canvas for each run of text rows, `image` nodes between them */
void tsp_rows_describe(tui_node_t *col, const strvec_t *rows, int width);

#endif
