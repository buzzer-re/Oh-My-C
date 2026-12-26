/* model_browser.h - what the model screens show of a browser in a Tern terminal: the picker's rows, their order and hits, and a
 * model's preview (port of the picker half of omp ui/overlays/pickers/model-browser-state.ts and of modelPreview in
 * pickers/model-browser.tsx). JSON returned is owned. */
#ifndef OMC_UI_OVERLAYS_MODEL_BROWSER_H
#define OMC_UI_OVERLAYS_MODEL_BROWSER_H

#include "ui/modelbrowser.h"
#include "ui/overlays/select_sheet.h"

/* A catalog may hold thousands of models, and a key changes next to nothing: rows, order and hits are kept, and handed to the
 * node as they are (json_ref). */
typedef struct {
    json_t *items;       /* the catalogue */
    json_t *order, *hits;
    uint64_t rev;        /* the browser's when the latter two were made */
    char *heads;         /* how the order was headed then */
} model_rows_t;
void model_rows_free(model_rows_t *r);
void model_rows_drop_items(model_rows_t *r); /* models, roles or flags changed */

/* the rows of a catalogue of `items`, which `b` need not list */
void model_rows_items(model_rows_t *r, const ui_model_browser_t *b, const ui_model_item_t *items, size_t n);
/* PickerGrouping: `providers`: a group per provider after the Recent block; `rest`: the head of what follows it, NULL: no heads */
typedef struct {
    bool providers;
    const char *rest;
} model_grouping_t;
/* pickerRows: query, columns, items, order, hits, selection, `current` (a selector or NULL) and total */
void model_rows_describe(tui_node_t *picker, model_rows_t *r, const ui_model_browser_t *b, model_grouping_t by, const char *current);
json_t *model_columns(void); /* MODEL_PICKER_COLUMNS */

/* ModelBrowser: the browser as a column of its own (search field, list, the selection's detail), appended to `parent`, for lists
 * that show no roles, no current model and no context warnings */
void model_browser_tree(tui_node_t *parent, const ui_model_browser_t *b);
/* what its field and its list did; true: taken, `*picked` when a model was chosen (it is the selected one) */
bool model_browser_event(ui_model_browser_t *b, const tui_event_t *ev, bool *picked);

/* modelPreview (full): name, id, badges, facts, roles and description, appended to `parent` */
void model_preview(tui_node_t *parent, const ui_model_browser_t *b, const ui_model_item_t *it, const char *current);

#endif
