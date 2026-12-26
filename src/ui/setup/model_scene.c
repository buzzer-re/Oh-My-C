/* model_scene.c - setup's default model as a sheet of a Tern terminal (port of the native tree of omp coding-agent/src/ui/setup/scenes/
 * model.tsx). omc's models are known when the scene opens: it neither discovers more meanwhile nor has a discovery to retry. */
#include "ui/setup/pages.h"

void setup_model_sheet(tui_node_t *body, model_rows_t *rows, const ui_model_browser_t *b, const char *current, const char *error) {
    static const char *const FIXED[][2] = {{"title", "Choose your default model"}, {"icon", "cpu"}, {"noun", "models"}, {"size", "lg"}, {"layout", "rows"}, {"preview", "side"},
                                           {"placeholder", "Search models\xe2\x80\xa6"},
                                           {"empty", "No models yet. Skip this step and run /login to sign in to a provider."}};
    tui_node_t *n = msg_node(msg_node(body, "col", NULL, NULL), "picker", "picker", "omp.setup.sheet");
    for (size_t i = 0; i < ARRAY_LEN(FIXED); i++) tui_node_set_str(n, FIXED[i][0], FIXED[i][1]);
    char *failed = error ? xasprintf("Couldn't save the default model: %s", error) : NULL;
    tui_node_set(n, "subtitle", failed ? msg_span(NULL, failed, "error") : json_str("Used by new sessions. Change it with /model."));
    tui_node_set_str(n, "state", "ready");
    free(failed);

    const ui_model_item_t *sel = ui_model_browser_selected(b);
    json_t *actions = json_arr(), *skip = ov_action("skip", "Skip", dock_key("tui.select.cancel", "escape"));
    json_t *save = ov_action("save", "Set as default", dock_key("tui.select.confirm", "enter"));
    json_set_bool(skip, "end", true);
    json_set_bool(save, "primary", true);
    if (!sel) json_set_str(save, "disabled", "No model highlighted");
    json_push(actions, skip);
    json_push(actions, save);
    tui_node_set(n, "actions", actions);

    char *query = str_trim(b->query ? b->query : "");
    model_rows_items(rows, b, b->items.v, b->items.n);
    model_rows_describe(n, rows, b, (model_grouping_t){.providers = !*query, .rest = *query ? "Matches" : "All models"}, current);
    free(query);
    if (error) tui_node_set_str(msg_spans(n, NULL, NULL, msg_span(NULL, error, "error")), "wrap", "word");
    if (sel) model_preview(n, b, sel, current);
}
