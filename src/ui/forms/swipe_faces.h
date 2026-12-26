/* swipe_faces.h - what the swipe deck's terminal cards show (port of omp coding-agent/src/ui/styles/forms/swipe-faces.ts): a card's
 * pictures and diagrams as colored characters, then its question in bold over the rest of its text, centred on the face; the stamp
 * of the verdict a card got; the tally once every card is decided. */
#ifndef OMC_UI_FORMS_SWIPE_FACES_H
#define OMC_UI_FORMS_SWIPE_FACES_H

#include "ui/forms/card_raster.h"
#include "ui/forms/swipe_deck.h"

/* rows and columns of a face its content can use, and the rows of a face whose content takes `rows` */
int face_content_rows(int height);
int face_content_width(int width);
int face_height(int rows);

typedef struct {
    card_rgb_t text, muted, code, verdict[DECK_SKIP + 1];
    bool dark;
} face_palette_t;
face_palette_t face_palette(void); /* the theme's */

card_rgb_t face_rgb(tui_tc_t slot);

/* where a card's content is drawn */
typedef struct {
    int width;        /* of the content */
    int picture_rows; /* a picture may take */
    face_palette_t palette;
} card_layout_t;

int card_rows(deck_t *d, int card, const card_layout_t *l); /* its content takes laid out like that */
/* Faces of width x height cells, to be freed with card_face_free(). card_face()'s cells also point into the card's content, which
 * stays until another layout is asked for. */
card_face_t card_face(deck_t *d, int card, int width, int height, const card_layout_t *l);
card_face_t deck_done_face(const deck_t *d, int width, int height, const face_palette_t *p); /* the tally by verdict and the keys left */
/* `label` boxed in the verdict's color in the face's top left (yes), top right (no) or across its top (skip) */
void card_stamp(card_face_t *f, deck_verdict_t v, const char *label, const face_palette_t *p);
void card_face_free(card_face_t *f);

void deck_faces_free(deck_t *d); /* the cards' content; it is laid out again when it is needed */

#endif
