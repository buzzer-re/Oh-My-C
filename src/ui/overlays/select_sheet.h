/* select_sheet.h - the selector sheet: a `picker` in a column that takes its keys (port of omp
 * ui/overlays/pickers/select-sheet.tsx), and what the pickers share beside it: items, provider marks, search hits. JSON
 * returned is owned. */
#ifndef OMC_UI_OVERLAYS_SELECT_SHEET_H
#define OMC_UI_OVERLAYS_SELECT_SHEET_H

#include "ui/overlays/common.h"

/* The column (returned) and the picker in it, medium, in rows, without preview, with `actions` (taken; NULL: Select and Close).
 * The caller sets the rest on `*picker`. */
tui_node_t *sheet_select(tui_component_t *c, bool (*on_event)(tui_node_t *n, const tui_event_t *ev, void *ud), const char *title,
                         const char *noun, json_t *actions, tui_node_t **picker);
/* What such a picker sent does to the select list the terminal draws. An act of its own is not taken. */
bool sheet_list_event(tui_select_list_t *l, const tui_event_t *ev);

/* appends {id, label, detail} to `items` and returns it for the rest; `detail` may be NULL */
json_t *sheet_item(json_t *items, const char *id, const char *label, const char *detail);
json_t *sheet_column(json_t *columns, const char *id, const char *head, const char *format, int priority); /* `head` NULL, 0: unset */
json_t *sheet_mark(const char *text, const char *seed);
json_t *sheet_provider_mark(const char *provider); /* providerMark: the terminal's logo, its initials without one */
/* editLine: a key or a paste typed into a line; false: no edit. editSearchLine: the same for a list's search, but not what would
 * only pad an empty query */
bool sheet_line_key(ui_input_t *in, const tui_key_t *k);
bool sheet_search_key(ui_input_t *in, const tui_key_t *k);
/* ranges of UTF-16 units in `label`, NULL without any: fuzzyHits (each word of `query`, whole or letter by letter) and
 * tokenHits (each occurrence of the lowercase `tokens`) */
json_t *sheet_fuzzy_hits(const char *label, const char *query);
json_t *sheet_token_hits(const char *label, const strvec_t *tokens);

#endif
