/* swipe_deck.h - an ask whose form is a `<booldeck>`, answered card by card (port of omp coding-agent/src/ui/forms/html-form/
 * swipe-deck.tsx and swipe-model.ts, and in cells ui/styles/forms/swipe-deck.ts: ui/forms/swipe_look.c) */
#ifndef OMC_UI_FORMS_SWIPE_DECK_H
#define OMC_UI_FORMS_SWIPE_DECK_H

#include "ui/forms/html_form.h"

typedef enum { DECK_UNDECIDED, DECK_YES, DECK_NO, DECK_SKIP } deck_verdict_t;

/* when a motion of the terminal's deck started (the wall clock at its first paint, 0: not painted yet), and whether it ran its
 * course */
typedef struct {
    int64_t began;
    bool settled;
} deck_motion_t;

typedef struct {
    tui_component_t base;
    ui_form_opts_t o;
    hf_form_t *form;
    strvec_t questions;       /* per card */
    deck_verdict_t *verdicts;
    char **notes;             /* saved ones; a blank note is never kept */
    int current;              /* the top card; the number of cards while the tally shows */
    int leaving;              /* the card a key or button just decided, -1: none */
    deck_verdict_t left_with;
    int arriving, over;       /* the card a step back or a pip just brought on top, over the one that was there; -1: none */
    bool noting;              /* the top card's note is open */
    ui_input_t note;
    form_pics_t pics;
    int64_t deadline;
    int remaining, timer;     /* seconds left, -1: no countdown */
    int hold;
    bool closed;
    /* only in cells */
    bool hidden;              /* one line instead of the box */
    int room;                 /* rows the rest of the dock leaves; INT_MAX: as many as it wants */
    deck_motion_t deal, leave, arrive;
    int frame_timer, frame_ms; /* the next frame of a motion; 0: none */
    struct card_content *faces; /* the cards' content (swipe_faces.c), for the width, picture rows and pictures it was laid out for */
    int faces_width, faces_picture_rows, faces_pics;
} deck_t;

tui_component_t *deck_new(hf_form_t *form, const ui_form_opts_t *o); /* takes `form` over */
bool deck_is_dialog(const tui_component_t *c);
json_t *deck_given(tui_component_t *c); /* {data, notes?} of the cards answered or noted so far, NULL when none */
/* its nodes, for the component it is mounted in, as html_form_describe() */
tui_node_t *deck_describe(tui_component_t *c, tui_component_t *slot);

int deck_count(const deck_t *d);
char *deck_progress(const deck_t *d); /* `3 of 10`; owned */
const char *deck_card_label(const deck_t *d, int card, deck_verdict_t v); /* its side's label, or Skip */
const char *deck_label(const deck_t *d, deck_verdict_t v);                /* what a verdict reads as across the deck; `skipped` */
int deck_tally(const deck_t *d, deck_verdict_t v);                        /* how many cards got it */

/* ---------- its cells (forms/swipe_look.c) ---------- */

/* The deck at the wall clock `now`, standing still when `still`. Returns the ms after which a motion wants its next frame, 0: none. */
int deck_paint(deck_t *d, int width, int64_t now, bool still, strvec_t *out);
char *deck_key_hints(const deck_t *d); /* its keys on one line, for the composer under it; owned */
bool deck_fit(deck_t *d, int rows);    /* tui_component_t.fit */

#endif
