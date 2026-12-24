/* stylesheets.c - see stylesheets.h (omp packages/tui/src/native/stylesheets.ts) */
#include "tui/native/stylesheets.h"

#include "tui/native/backend.h"

static VEC(tsp_sheet_t) sheets;

void tui_native_stylesheet(const char *name, const char *css) {
    for (size_t i = 0; i < sheets.n; i++)
        if (strcmp(sheets.v[i].name, name) == 0) {
            sheets.v[i].css = css;
            return;
        }
    vec_push(&sheets, ((tsp_sheet_t){name, css}));
}

size_t tsp_sheets(const tsp_sheet_t **out) {
    *out = sheets.v;
    return sheets.n;
}
