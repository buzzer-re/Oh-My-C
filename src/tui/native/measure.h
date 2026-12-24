/* measure.h - a rough lower bound on how many terminal rows a described subtree takes (port of omp
 * packages/tui/src/native/measure.ts), for layout decisions the program makes before the terminal lays the content out:
 * whether a sheet fills a narrow pane. Callers compare against a share of the viewport, not an exact fit. */
#ifndef OMC_TUI_NATIVE_MEASURE_H
#define OMC_TUI_NATIVE_MEASURE_H

#include "core/core.h"
#include "core/json.h"

/* how the estimator reads a described node: its kind, the props last sent and its wire children */
typedef struct {
    const char *(*kind)(const void *node);
    const json_t *(*prop)(const void *node, const char *name);
    size_t (*count)(const void *node);
    const void *(*at)(const void *node, size_t i);
} tsp_measured_t;

/* rows of `root` at `cols` cells, never more than `limit` (the count stops there) */
int tsp_estimate_rows(const tsp_measured_t *m, const void *root, int cols, int limit);

#endif
