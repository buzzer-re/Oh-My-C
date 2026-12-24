/* diff.h - diffs as styled rows (port of omp packages/tui/src/text/diff.ts).
 *
 * omp's compact diff text numbers every line (`+12|added`, `-12|removed`, ` 12|context`), with blank or `…` rows between
 * regions. Rows get a `-12│` gutter, changed rows their color, context syntax highlighting; a one-for-one replacement
 * marks the changed words in inverse. */
#ifndef OMC_TUI_DIFF_H
#define OMC_TUI_DIFF_H

#include "core/json.h"

/* compact diff text as styled rows, one per diff line; `lang` (NULL: that of `path`) highlights the context */
void tui_diff_rows(const char *diff, const char *path, const char *lang, strvec_t *out);
/* one of those rows wrapped to `width`: content wraps beside the gutter, whose rule goes on */
void tui_diff_wrap_row(const char *row, int width, strvec_t *out);

/* TSP hunks, [{oldStart, newStart, lines}], of compact, unified or either diff text (owned) */
json_t *tui_diff_parse_compact(const char *text);
json_t *tui_diff_parse_unified(const char *text);
json_t *tui_diff_parse(const char *text);
char *tui_diff_compact(const json_t *hunks); /* back to compact text, `…` between hunks (owned) */

#endif
