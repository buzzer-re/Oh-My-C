/* model_frontier.h - the price and intelligence of the listed models as a scatter chart (port of omp
 * modes/view-model/overlays/model-frontier.ts): one point per model, however many providers and thinking variants it is reached
 * through. */
#ifndef OMC_UI_OVERLAYS_MODEL_FRONTIER_H
#define OMC_UI_OVERLAYS_MODEL_FRONTIER_H

#include "tui/node.h"
#include "ui/modelbrowser.h"

typedef struct {
    json_t *points;  /* NULL: not built */
    hmap_t point_of; /* `provider/id` of every route -> the id of its model's point (borrowed from `routes`) */
    hmap_t routes;   /* a point's id -> strvec_t *: its model's routes, the preferred (the id itself) first */
} model_frontier_t;

/* `b`: whose roles the points name */
void model_frontier_build(model_frontier_t *f, const ui_model_browser_t *b, const ai_model_t *const *models, size_t n);
void model_frontier_free(model_frontier_t *f);
/* The `chart` with what every screen sets, appended to `parent`; the point of `selected` (a selector or NULL) is ringed. */
tui_node_t *model_frontier_chart(tui_node_t *parent, const model_frontier_t *f, const char *selected);
/* a click on a point: selects the first of its routes `b` lists; false: it lists none */
bool model_frontier_select(const model_frontier_t *f, ui_model_browser_t *b, const char *point);

#endif
