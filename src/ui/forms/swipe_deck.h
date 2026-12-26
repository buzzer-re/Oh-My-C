/* swipe_deck.h - an ask whose form is a `<booldeck>`, answered card by card (port of omp coding-agent/src/ui/forms/html-form/
 * swipe-deck.tsx and swipe-model.ts) */
#ifndef OMC_UI_FORMS_SWIPE_DECK_H
#define OMC_UI_FORMS_SWIPE_DECK_H

#include "ui/forms/html_form.h"

tui_component_t *deck_new(hf_form_t *form, const ui_form_opts_t *o); /* takes `form` over */
bool deck_is_dialog(const tui_component_t *c);
json_t *deck_given(tui_component_t *c); /* {data, notes?} of the cards answered or noted so far, NULL when none */
/* its nodes, for the component it is mounted in, as html_form_describe() */
tui_node_t *deck_describe(tui_component_t *c, tui_component_t *slot);

#endif
