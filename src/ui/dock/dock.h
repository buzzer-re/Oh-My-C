/* dock.h - the dock's slots (port of omp coding-agent/src/ui/dock and ui/styles/dock): each file describes one slot as omp's
 * nodes and draws the same node in a text terminal, with a painter of its role. What only the painter needs is in `term`, and
 * what only a Tern terminal shows is described only for one, as in ui/messages/.
 *
 * What the slots show is in `ui_t.dock` (ui.h). In cells a spinner, a clock or the shimmer is drawn again by dock_clock(); a
 * Tern terminal animates by itself, so there only a countdown and the newest output of a job are looked at again.
 */
#ifndef OMC_UI_DOCK_H
#define OMC_UI_DOCK_H

#include "modes/interactive.h"
#include "ui/messages/messages.h"

/* ---------- the slots ---------- */

tui_component_t *ui_job_lines_new(ui_t *u);
tui_component_t *dock_pending_shell_new(ui_t *u);
tui_component_t *dock_error_banner_new(ui_t *u);
tui_component_t *dock_model_cycle_new(ui_t *u);
tui_component_t *dock_progress_new(ui_t *u);
tui_component_t *dock_pills_new(ui_t *u);
tui_component_t *dock_tray_new(ui_t *u);

/* registers the looks; called before the first slot is described */
void dock_looks_init(void);
void dock_working_look(void);
void dock_status_look(void);
void dock_jobs_look(void);
void dock_queue_look(void);
void dock_error_banner_look(void);
void dock_model_cycle_look(void);
void dock_progress_look(void);

/* ---------- the working row (working.c) ---------- */

/* A working row now (omp WorkingSpec) */
typedef struct {
    ui_row_t kind;
    const char *label;     /* of a turn or a compaction; a retry names its attempt */
    int64_t elapsed;       /* ms since it began, for a retry's countdown */
    int64_t age;           /* ms when the row came up */
    const char *key;       /* the interrupt key's name, NULL: it does not stop this */
    bool stoppable;        /* natively a click stops it even so (a viewed subagent's turn, which Esc leaves) */
    int frame;             /* cells: the spinner's of a retry or a compaction */
    char *trailer;         /* cells, a turn: docked right, styled; may be NULL */
} dock_working_t;
tui_node_t *dock_working_row(ui_t *u, const dock_working_t *w);
tui_node_t *dock_retry_hint(void);

/* ---------- status.c ---------- */

/* the row a compaction in the background shows while nothing else holds the status row; else it has a progress row */
bool dock_background_row(const ui_t *u);
bool dock_background_beside(const ui_t *u);

/* ---------- todo.c ---------- */

char *ui_todo_compact_line(ui_t *u);  /* the HUD folded into the status row under 18 rows, else NULL */
tui_node_t *dock_todo_checklist(void); /* the plan as Tern's HUD pill; NULL without one */

/* ---------- jobs.c ---------- */

void dock_stable_key(const char *id, char out[16]); /* trayKey, stableKey: Bun.hash(id).toString(36) */

/* ---------- tray.c ---------- */

const char *dock_tray_glyph(const char *status); /* TRAY_GLYPHS: failed, queued, running, done, stopped */
/* on_event of what sends the tray's acts (the tray, the Tape, receipts, wait tiles); ud: the ui_t */
bool dock_tray_event(tui_node_t *n, const tui_event_t *ev, void *ud);

/* ---------- shared (dock.c) ---------- */

/* An age as it goes on the wire: how old `started` (mono ms) was when the node came up. Tern counts on from there, so it must
 * not change while the node stays. `what` tells apart what one node shows in turn, 0: it is not up. */
typedef struct {
    int what;
    int64_t started, age;
} dock_age_t;
int64_t dock_age(dock_age_t *a, int what, int64_t started);

/* Draws the UI again while `on`: in cells on the shared spinner clock, natively every `native_ms` (0: never). Call it with every
 * description. */
typedef struct {
    int timer;
    bool native;
} dock_clock_t;
void dock_clock(ui_t *u, dock_clock_t *c, bool on, int native_ms);

const char *dock_key(const char *action, const char *fallback);        /* the action's first key; borrowed */
char *dock_tooltip(const char *what, const char *key);                 /* `Stop  esc` (keyedTitle, formatTooltipKey); owned */
tui_node_t *dock_kbd(tui_node_t *parent, const char *id, const char *key); /* `kbd` with the chord's caps (kbdKeys) */
void dock_line(tui_node_t *text, int grow, int shrink);                /* one row of text that ends in an ellipsis */
char *dock_status_text(const char *s);                                 /* statusText: one line, control characters dropped */
bool dock_click(const tui_event_t *ev, const char *act);               /* `ev` is that action, whatever its ref */

#endif
