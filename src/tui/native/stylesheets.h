/* stylesheets.h - program stylesheets for native surfaces (port of omp packages/tui/src/native/stylesheets.ts): CSS a
 * component installs once by name, for the `el` nodes it describes. Every surface sends the sheets it has not sent yet
 * before its next frame. Registered with tui_native_stylesheet() (native/backend.h). */
#ifndef OMC_TUI_NATIVE_STYLESHEETS_H
#define OMC_TUI_NATIVE_STYLESHEETS_H

#include "core/core.h"

typedef struct {
    const char *name, *css; /* static */
} tsp_sheet_t;

/* the registered sheets in the order they came; a sheet keeps its place when its CSS is replaced */
size_t tsp_sheets(const tsp_sheet_t **out);

#endif
