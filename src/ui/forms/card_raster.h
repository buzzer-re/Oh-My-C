/* card_raster.h - cards as 3D objects in a terminal (port of omp coding-agent/src/ui/styles/forms/card-raster.ts)
 *
 * A card is a rounded rectangle in space, posed (moved, scaled, rolled, turned, tipped), seen in perspective and rasterized into
 * character cells. A light in front of the cards shades them with an ASCII ramp: faint characters on the face, dense ones on the
 * rim, fewer at an edge a cell only partly covers. The face shows cells of its own (text, pictures as colored characters) sampled
 * through the pose, and the back a crosshatch.
 *
 * Space is measured in cell widths (a row is CARD_ASPECT of them tall); the screen is the plane z = 0, the eye in front of the
 * canvas's centre. A card at rest (no turns, at the screen plane) therefore maps its face one cell to one cell and its text reads
 * as typed. */
#ifndef OMC_UI_FORMS_CARD_RASTER_H
#define OMC_UI_FORMS_CARD_RASTER_H

#include "core/core.h"

#define CARD_ASPECT 2 /* how many cell widths a row is tall */

typedef struct {
    double r, g, b; /* 0..255 */
} card_rgb_t;

/* One cell of a face. A letter (text) is drawn whole where its centre lands, so a turning card's words break across rows and line
 * up again as it settles, and a blank letter keeps the surface off the text; any other cell (a picture's) is sampled where the
 * face shows. A wide glyph takes two cells: `ch` in the first, `cont` set on the second. */
typedef struct {
    const char *ch; /* borrowed, `len` bytes; NULL: an empty cell, which shows the lit surface */
    size_t len;
    card_rgb_t rgb;
    bool bold, letter, cont;
} face_cell_t;

/* width x height cells, row by row; `cells` NULL: all empty */
typedef struct {
    int width, height;
    face_cell_t *cells;
    strvec_t text; /* what cells point into besides literals and the card's content */
} card_face_t;

/* its centre (canvas cells across, rows down), its size, and its turns in degrees */
typedef struct {
    double x, y;
    double scale;
    double roll;  /* in the screen's plane, clockwise */
    double yaw;   /* about the vertical axis: the right edge comes toward the eye */
    double pitch; /* about the horizontal axis: the top edge comes toward the eye */
} card_pose_t;

typedef struct {
    card_rgb_t shade; /* what every color fades to out of the light */
    card_rgb_t face, rim, back;
    bool dark;        /* a dark terminal: light adds ink. On a light one shade does. */
} card_surface_t;

typedef struct {
    int width, height;
    struct card_cell *cells;
    double eye[3], light[3];
} card_canvas_t;

/* The ramp's character for `ink` (0 none, 1 densest) in the cell `x`, `y`: an ink between two steps dithers between them, so a
 * smooth light reads as a gradient instead of bands. A literal of one character. */
const char *card_ink(double ink, int x, int y);

void card_canvas_init(card_canvas_t *c, int width, int height);
void card_canvas_free(card_canvas_t *c);
/* paints a card showing `face` over what is drawn; the canvas points into the face's text from then on */
void card_draw(card_canvas_t *c, const card_face_t *face, const card_pose_t *pose, const card_surface_t *surface);
void card_canvas_rows(const card_canvas_t *c, strvec_t *out); /* in the theme's color mode; cells no card covers are blank */

#endif
