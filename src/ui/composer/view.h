/* view.h - the parts of the native composer, a file for each file of omp ui/composer. Nodes and JSON returned are owned. */
#ifndef OMC_UI_COMPOSER_VIEW_H
#define OMC_UI_COMPOSER_VIEW_H

#include "tui/native/backend.h"
#include "ui/composer/composer.h"
#include "ui/dock/dock.h"
#include "ui/messages/messages.h"

/* chips.c (chips.tsx, atom-decor.ts): `text` is the draft, `atoms` what stands for something in it */
tui_node_t *composer_chips(ui_t *u, const char *text, const tui_editor_atoms_t *atoms); /* a card per attachment */
/* the popover over the card that was clicked, NULL: none; typing or moving the caret closes it */
tui_node_t *composer_chip_preview(ui_t *u, const char *text, const tui_editor_atoms_t *atoms);
bool composer_close_preview(ui_t *u); /* false: none was open */
json_t *composer_atom_decor(ui_t *u, const char *text, const tui_editor_atom_t *atom); /* nativeAtomDecoration */

void composer_address(tui_node_t *col, ui_t *u); /* address.c: `omp.composer.to`, while the draft addresses somebody */

/* popup.c (completion-popup.tsx and the mention picker of composer.tsx): the open completion, NULL when none is */
tui_node_t *composer_popup(ui_t *u);
/* the open completion list of any editor: `field` is the keypath of its field from the popup's parent; NULL when none is open */
tui_node_t *composer_completion(ui_t *u, tui_editor_t *ed, const char *field, int max_lines);

/* keywordglow.c (magic-keywords.ts): appends the decorations of the draft's magic keywords to `decor` */
void ui_keywords_decor(const char *text, json_t *decor);
/* attach.c (#syncEditorMaxHeight): rows the draft may take in a pane of `rows` */
int ui_editor_max_lines(int rows, int band_rows);

#endif
