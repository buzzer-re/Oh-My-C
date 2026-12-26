/* pages.h - the setup wizard as pages of a Tern terminal; its state, scenes and the terminal's drawing are in ui/setup.c. */
#ifndef OMC_UI_SETUP_PAGES_H
#define OMC_UI_SETUP_PAGES_H

#include "ui/modelbrowser.h"
#include "ui/overlays/common.h"
#include "ui/overlays/model_browser.h"

/* The page of the wizard (`omp.app.setup`); `*body` is the column its phase goes to. */
tui_node_t *setup_page(tui_node_t **body);

/* splash.tsx: the lockup and "Press ⏎ to begin"; sends `skip` */
void setup_splash(tui_node_t *parent);
/* wizard.tsx SceneFrame: brand, step strip and Exit (`exit`) over the scene's body, which is returned; `steps` the scenes' short names */
tui_node_t *setup_scene(tui_node_t *parent, const char *id, const char *const *steps, int n, int at);
/* "You're all set"; `model` the default one's name, NULL: none; sends `continue` */
void setup_outro(tui_node_t *parent, const char *model);

/* scenes/model.tsx: the searchable list with a preview; sends `save`, `skip` and `clear`, and `select` and `activate` name a model */
void setup_model_sheet(tui_node_t *body, model_rows_t *rows, const ui_model_browser_t *b, const char *current, const char *error);

#endif
