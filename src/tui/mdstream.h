/* mdstream.h - Markdown that is still arriving: what to draw for a prefix of a document so later text only adds to it
 * (port of the native half of omp packages/tui/src/text/markdown/stream.ts). */
#ifndef OMC_TUI_MDSTREAM_H
#define OMC_TUI_MDSTREAM_H

#include "core/core.h"

/* endsInsideOpenFence: the end of the text lies inside an open code fence */
bool tui_md_in_open_fence(const char *s, size_t n);
/* holdPartialTableRow: the length of the text without the table row still being written at its end */
size_t tui_md_hold_table_row(const char *s, size_t n);
/* speculativeStreamingSource: the text with an open link or math span in its last block closed the way it is heading;
 * NULL when nothing is open, else owned */
char *tui_md_speculative(const char *s, size_t n, size_t *out_n);

#endif
