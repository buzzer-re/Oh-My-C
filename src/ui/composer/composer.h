/* composer.h - the prompt field as nodes for a Tern terminal (omp ui/composer/composer.tsx, ui/status/composer-facts.tsx and the
 * slots of modes/interactive/frame.tsx). In any other terminal the editor and the status line draw their rows as before. */
#ifndef OMC_UI_COMPOSER_H
#define OMC_UI_COMPOSER_H

#include "tui/node.h"
#include "ui/ui.h"

/* What the composer's column takes from the session's facts (omp ComposerSlots): owned nodes, NULL where nothing shows. The
 * keys, roles and order inside are omp's; the composer places them. */
typedef struct {
    tui_node_t *context;  /* `omp.composer.context`: the meter over the field */
    tui_node_t *model;    /* `omp.composer.model` */
    tui_node_t *effort;   /* `omp.composer.effort`, unless the model chip carries the level */
    tui_node_t *rate;     /* `omp.composer.rate` */
    tui_node_t *extras;   /* `omp.composer.extras`; NULL: the composer puts a spacer */
    tui_node_t *usage;    /* `omp.composer.usage` */
    json_t *host_chips;   /* the bar's `hostChips` */
} composer_slots_t;

/* ui/status: fills `s` (zeroed). Called for every description of the composer, so on every keystroke: cheap. */
void composer_facts(ui_t *u, composer_slots_t *s);
/* ui/status: a click on one of the bar's controls (`status.*`, `thinking.*`, `session.move`); false: not one of them */
bool composer_bar_action(ui_t *u, const char *act, const char *value);

/* address.c: a draft that starts with agents' mentions goes to them (Tern only) */
void ui_composer_address(ui_t *u, const strvec_t *ids);     /* address the draft to these agents, keeping its message */
bool composer_clear_address(ui_t *u);                       /* Esc: the message stays; false: it had no address */
/* an expanded draft on Enter with its attachments (borrowed); false: it addresses nobody */
bool composer_send_addressed(ui_t *u, const char *text, const json_t *attachments);

void composer_editors_end(void); /* the UI goes: what a paste's editor still saves is dropped */

/* ui/composer: makes the prompt's editor describe itself natively; once, after ui_chrome_setup() */
void composer_attach(ui_t *u);

#endif
