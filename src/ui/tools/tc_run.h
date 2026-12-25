/* tc_run.h - one run of a command or code cell as one box: its input, its output and a foot naming the state with the run
 * time (omp ui/tools/run.tsx). Shared by the shell and eval presenters; their looks draw the box as a framed card. */
#ifndef OMC_UI_TC_RUN_H
#define OMC_UI_TC_RUN_H

#include "tui/node.h"

typedef enum { TC_RUN_RUNNING, TC_RUN_BACKGROUND, TC_RUN_DONE, TC_RUN_FAILED, TC_RUN_CANCELLED, TC_RUN_TIMED_OUT } tc_run_state_t;

typedef struct {
    tc_run_state_t state;
    int64_t exit_code;    /* of a failed run; 0: unknown */
    int64_t elapsed_ms;   /* so far, or in total; -1: no clock */
    strvec_t facts;       /* quiet facts, ` · `-joined; freed by tc_run_foot() */
    const json_t *meta;   /* output meta: its truncation and artifact notices */
} tc_run_foot_t;

/* children in order; a failed or timed-out run tints it */
tui_node_t *tc_run_box(const char *key, tc_run_state_t state);
tui_node_t *tc_run_input(const char *source, const char *role, const char *lang, bool wrap);
/* follows its tail, the last `preview` lines while folded */
tui_node_t *tc_run_output(const char *output, const char *role, int preview, const char *key);
tui_node_t *tc_run_foot(tc_run_foot_t *f);

#endif
