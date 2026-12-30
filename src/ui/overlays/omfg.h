/* omfg.h - the panel of `/omfg` in the dock (port of omp coding-agent/src/ui/overlays/panels/omfg-panel.tsx and
 * ui/styles/panels/omfg.ts), described from a view the controller (ui/omfg.c) fills. */
#ifndef OMC_UI_OVERLAYS_OMFG_H
#define OMC_UI_OVERLAYS_OMFG_H

#include "ui/overlays/common.h"

typedef enum { OMFG_WORKS, OMFG_NOT_SAVED, OMFG_FAILED } omfg_end_t;

typedef struct {
    const char *complaint, *message;
    const char *candidate; /* the rule: its draft as it streams, or the rule file */
    const char *error;     /* why it failed */
    bool drafting;         /* the model writes the candidate */
    omfg_end_t end;
} omfg_view_t;

typedef struct { /* the candidate's rows as they were last drawn */
    char *text;
    int width;
    strvec_t rows;
} omfg_rows_t;
void omfg_rows_free(omfg_rows_t *c);

tui_node_t *omfg_panel(const omfg_view_t *v);
void omfg_panel_rows(const omfg_view_t *v, omfg_rows_t *cache, int width, strvec_t *out);

#endif
