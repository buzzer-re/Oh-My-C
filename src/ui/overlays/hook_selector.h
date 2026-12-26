/* hook_selector.h - the card a hook dialog is in a Tern terminal (the native half of omp ui/overlays/pickers/hook-selector.tsx):
 * its title and detail over a list of options, or a yes/no question whose options are buttons. The selectors keep their state,
 * keys and rows (ui/hooksel.c, ui/planreview.c, modes/debugctl.c). */
#ifndef OMC_UI_OVERLAYS_HOOK_SELECTOR_H
#define OMC_UI_OVERLAYS_HOOK_SELECTOR_H

#include "ui/overlays/common.h"

typedef struct {
    const char *title, *detail;  /* `detail` NULL or "": none */
    const char *const *labels, *const *descs, *const *icons; /* `descs`, `icons` (names): NULL, or NULL and "" for none */
    size_t n;
    const int *shown;            /* the options the query leaves, in order; NULL: all */
    size_t nshown;
    int sel;                     /* place in `shown` */
    const char *query, *help;    /* NULL: none */
    int lines;                   /* the list's height; 0: what the pane leaves (showHookSelector) */
    bool confirm;                /* a question: buttons instead of the list */
} hook_card_t;
/* a click on a card over the composer takes the keys back from it; false: another event */
bool hook_card_focus(ui_t *u, const tui_event_t *ev);
/* `on_event` gets what the card sends (ud: `c`) */
tui_node_t *hook_card(ui_t *u, const hook_card_t *v, tui_component_t *c, bool (*on_event)(tui_node_t *n, const tui_event_t *ev, void *ud));

typedef enum { HOOK_IGNORED, HOOK_PICK, HOOK_CONFIRM, HOOK_CANCEL } hook_did_t;
/* HOOK_PICK: option `*option` was clicked; HOOK_CONFIRM: the highlighted one is taken */
hook_did_t hook_card_event(const tui_event_t *ev, int *option);
/* a question's buttons run right to left: where ←/→ go from `sel` of `n`; false: another key */
bool hook_confirm_key(const tui_key_t *k, int *sel, int n);

#endif
