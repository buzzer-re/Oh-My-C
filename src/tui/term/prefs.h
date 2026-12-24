/* prefs.h - the terminal's model of a `prefs` page, shared by its painter (prefs.c) and its widget (w_prefs.c) so that drawing and
 * keys agree (port of omp packages/tui/src/term/painters/prefs-model.ts).
 *
 * The `term` prop may hold: `title` (the frame's, else `title`), `values` {row id: shown value}, `headless` [section ids drawn
 * without a heading], `sidebar` (width of the split layout's sidebar), `order` [row ids of the search results], `sectionFocus`
 * (the keyboard is on the section headings), `selected` (the row while `focus` names a section), `menuPreview` {rows, line},
 * `hints` {row id: hint}, `error` (of the open text editor), `page` (what the strip highlights while searching), `hint` (the
 * footer). omp's `term.body`, a node drawn as the page, is not ported: a JSON prop holds no node. */
#ifndef OMC_TUI_TERM_PREFS_H
#define OMC_TUI_TERM_PREFS_H

#include "tui/term/kinds.h"

/* one entry of the drawn list: a section heading, or a settings row; strings borrowed from the node's props */
typedef struct {
    const char *id;     /* the row's; NULL for a heading */
    const char *label;
    const char *page;   /* of a search result */
    const json_t *row;  /* NULL for a heading */
} prefs_item_t;
typedef VEC(prefs_item_t) prefs_items_t;

/* a run of rows under one heading; `name` "" for leading rows without one */
typedef struct {
    const char *name;
    int first, last;
} prefs_run_t;
typedef VEC(prefs_run_t) prefs_runs_t;

bool prefs_searching(const tui_node_t *n);
const char *prefs_page_icon(const char *icon);
/* headings and rows in order; without `cx` the headings of search results have no label */
void prefs_items(const tui_node_t *n, tui_paint_t *cx, prefs_items_t *out);
void prefs_runs(const prefs_items_t *items, prefs_runs_t *out);
/* the run holding item `index` */
int prefs_run_at(const prefs_runs_t *runs, int index);
/* the selected row's id: the focused row, else the row the program names while sections hold the focus; NULL without rows */
const char *prefs_selected(const tui_node_t *n, const prefs_items_t *items);
int prefs_index_of(const prefs_items_t *items, const char *id); /* the row's index in the list, -1 */
const json_t *prefs_row(const tui_node_t *n, const char *id);   /* the row of any section */
const json_t *prefs_editing_row(const tui_node_t *n);           /* the row whose control is open */

typedef struct {
    const char *value, *label, *detail;
} prefs_option_t;
typedef VEC(prefs_option_t) prefs_options_t;
/* what a row's open editor lists: a choice's or multi's options, or a number's labelled steps, low to high */
void prefs_options(const json_t *control, prefs_options_t *out);

#endif
