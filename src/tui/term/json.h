/* json.h - JSON values as tree rows (omp packages/tui/src/term/painters/json.ts), for painters and tool cards. */
#ifndef OMC_TUI_TERM_JSON_H
#define OMC_TUI_TERM_JSON_H

#include "core/json.h"

/* JsonLimits: levels of too-wide containers that open below the root's entries, rows at most, cells of a scalar */
typedef struct {
    int open, rows, scalar;
} tui_json_limits_t;

/* jsonRows: `v`'s tree rows (uncut to any width); the root's keys in `hidden` (NULL-terminated, may be NULL) left out;
 * *cut set when the row limit cut it */
void tui_json_rows(const json_t *v, const tui_json_limits_t *lim, const char *const *hidden, strvec_t *out, bool *cut);

#endif
