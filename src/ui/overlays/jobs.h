/* jobs.h - background jobs over the session: the tree every listing orders them by (job_tree.c), and the sheet of a Tern terminal
 * (jobs_panel.c). */
#ifndef OMC_UI_OVERLAYS_JOBS_H
#define OMC_UI_OVERLAYS_JOBS_H

#include "ui/overlays/common.h"

/* one row of the tree: a job (with `agent`, the subagent it runs), or a subagent without a listed job of its own */
typedef struct {
    const json_t *job, *agent; /* borrowed from the tree's data */
    int depth;
    bool last, parent;
    bool rails[64];
    int nrails;
} job_row_t;
typedef VEC(job_row_t) job_rows_t;

job_rows_t job_tree(const json_t *tree); /* of an agents_job_tree(); vec_free() */
char *job_row_guide(const job_row_t *r);  /* what is drawn before a row's first line (owned) */
char *job_row_indent(const job_row_t *r); /* and before the lines below it (owned) */

/* The jobs sheet, opened on `selected` when it is listed (NULL: the first job); Tern only. */
void ui_jobs_sheet(ui_t *u, const char *selected);

#endif
