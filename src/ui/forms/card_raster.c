/* card_raster.c - see card_raster.h */
#include "ui/forms/card_raster.h"

#include "tui/color.h"

#include <math.h>

#define CORNER 2.4 /* a card's corner radius, in cell widths */
#define SUB_X 2    /* samples per cell across and down for an edge's coverage */
#define SUB_Y 3
#define SAMPLES (SUB_X * SUB_Y)
#define AMBIENT 0.3 /* light every surface gets, whatever its angle */
#define FOCAL 2.2   /* how far the eye sits in front of the screen, in canvas sizes: the perspective's strength */

/* A drawn cell. A wide glyph's lead is `wide`; the cell after it is `cont` when it shows the glyph's rest. */
typedef struct card_cell {
    const char *ch; /* NULL: no card covers it */
    size_t len;
    card_rgb_t rgb;
    bool bold, wide, cont;
} cell_t;

typedef struct {
    double x, y, z;
} vec3_t;

static card_rgb_t mix(card_rgb_t a, card_rgb_t b, double t) {
    return (card_rgb_t){a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}

const char *card_ink(double ink, int x, int y) {
    static const char *const RAMP[] = {" ", ".", ",", ":", ";", "-", "~", "=", "+", "*", "#", "%", "@"}; /* faint to dense */
    static const int BAYER[] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};                  /* a 4x4 ordered dither */
    double level = fmax(0, fmin(1, ink)) * (ARRAY_LEN(RAMP) - 1);
    int step = (int)floor(level);
    if (level - step > (BAYER[(y & 3) * 4 + (x & 3)] + 0.5) / 16) step++;
    return RAMP[MIN((int)ARRAY_LEN(RAMP) - 1, step)];
}

/* tips about x, then turns about y, then rolls about z (y points down the screen, z into it) */
static vec3_t turn(const card_pose_t *p, vec3_t v) {
    double rad = M_PI / 180, sp = sin(p->pitch * rad), cp = cos(p->pitch * rad), sy = sin(p->yaw * rad), cy = cos(p->yaw * rad),
           sr = sin(p->roll * rad), cr = cos(p->roll * rad);
    double y1 = v.y * cp - v.z * sp, z1 = v.y * sp + v.z * cp;
    double x2 = v.x * cy + z1 * sy, z2 = -v.x * sy + z1 * cy;
    return (vec3_t){x2 * cr - y1 * sr, x2 * sr + y1 * cr, z2};
}

/* whether (u, v) lies in the rounded rectangle of half sizes a x b and corner radius r */
static bool inside(double u, double v, double a, double b, double r) {
    double qx = fabs(u) - (a - r), qy = fabs(v) - (b - r);
    if (qx <= 0 || qy <= 0) return qx <= r && qy <= r;
    return qx * qx + qy * qy <= r * r;
}

void card_canvas_init(card_canvas_t *c, int width, int height) {
    *c = (card_canvas_t){.width = width, .height = height, .cells = xcalloc((size_t)width * (size_t)height + 1, sizeof(cell_t))};
    double across = width, down = height * CARD_ASPECT, size = fmax(across, down);
    c->eye[0] = across / 2, c->eye[1] = down / 2, c->eye[2] = -FOCAL * size;
    /* up and to the left, close in front of the screen: a flat face catches it unevenly, brightest top left */
    c->light[0] = across * 0.3, c->light[1] = down * 0.1, c->light[2] = -0.45 * size;
}

void card_canvas_free(card_canvas_t *c) {
    free(c->cells);
    c->cells = NULL;
}

/* one card being drawn */
typedef struct {
    const card_canvas_t *c;
    const card_surface_t *surface;
    vec3_t o, u, v, n; /* its centre and its face's directions: across, down, out toward the eye */
    double a, b, r, scale, reach;
    /* where the last ray met the card: the point, its face cell, its side */
    vec3_t hit;
    double i, j;
    bool front;
} draw_t;

/* the ray from the eye through the screen point (sx, sy) */
static bool locate(draw_t *d, double sx, double sy) {
    const double *e = d->c->eye;
    double rx = sx - e[0], ry = sy - e[1], rz = -e[2], facing = rx * d->n.x + ry * d->n.y + rz * d->n.z;
    if (fabs(facing) < 1e-9) return false;
    double t = d->reach / facing;
    if (t <= 0) return false;
    double px = e[0] + t * rx - d->o.x, py = e[1] + t * ry - d->o.y, pz = e[2] + t * rz - d->o.z;
    double du = px * d->u.x + py * d->u.y + pz * d->u.z, dv = px * d->v.x + py * d->v.y + pz * d->v.z;
    if (!inside(du, dv, d->a, d->b, d->r)) return false;
    d->hit = (vec3_t){px + d->o.x, py + d->o.y, pz + d->o.z};
    d->i = (du + d->a) / d->scale;
    d->j = (dv + d->b) / (d->scale * CARD_ASPECT);
    d->front = facing < 0;
    return true;
}

/* the light on a point of the front (`sign` 1) or the back (-1) */
static double shine(const draw_t *d, vec3_t p, double sign) {
    double tx = d->c->light[0] - p.x, ty = d->c->light[1] - p.y, tz = d->c->light[2] - p.z, len = sqrt(tx * tx + ty * ty + tz * tz);
    double toward = sign * (d->n.x * tx + d->n.y * ty + d->n.z * tz) / (len > 0 ? len : 1);
    return AMBIENT + (1 - AMBIENT) * fmax(0, toward);
}

/* `rgb` in that light: faded toward the shade, never below `floor_` */
static card_rgb_t lit(const draw_t *d, card_rgb_t rgb, double light, double floor_) {
    return mix(d->surface->shade, rgb, floor_ + (1 - floor_) * light);
}

/* the cells the card can cover: its corners projected, a cell of margin around, clipped to the canvas */
static void bounds(const draw_t *d, int *left, int *right, int *top, int *bottom) {
    const double *e = d->c->eye;
    double l = INFINITY, r = -INFINITY, t = INFINITY, b = -INFINITY;
    *left = *top = 0, *right = d->c->width, *bottom = d->c->height;
    for (int k = 0; k < 4; k++) {
        double su = k == 0 || k == 3 ? -d->a : d->a, sv = k < 2 ? -d->b : d->b;
        double cx = d->o.x + su * d->u.x + sv * d->v.x, cy = d->o.y + su * d->u.y + sv * d->v.y, cz = d->o.z + su * d->u.z + sv * d->v.z;
        double depth = cz - e[2];
        if (depth <= 0) return; /* a corner at or behind the eye: anything on the canvas may show the card */
        double at = -e[2] / depth, x = e[0] + (cx - e[0]) * at, y = (e[1] + (cy - e[1]) * at) / CARD_ASPECT;
        l = fmin(l, x), r = fmax(r, x), t = fmin(t, y), b = fmax(b, y);
    }
    *left = (int)fmax(0, fmin(d->c->width, floor(l) - 1));
    *right = (int)fmax(0, fmin(d->c->width, ceil(r) + 1));
    *top = (int)fmax(0, fmin(d->c->height, floor(t) - 1));
    *bottom = (int)fmax(0, fmin(d->c->height, ceil(b) + 1));
}

/* the surface at a cell: rim, fill, back, pictures, the clearing under letters */
static bool surface_cell(draw_t *d, const card_face_t *face, int x, int y, cell_t *out) {
    const card_surface_t *s = d->surface;
    int covered = 0;
    double fx = -1, fy = 0; /* the first sample on the card, for an edge its centre misses */
    for (int sy = 0; sy < SUB_Y; sy++)
        for (int sx = 0; sx < SUB_X; sx++) {
            double px = x + (sx + 0.5) / SUB_X, py = (y + (sy + 0.5) / SUB_Y) * CARD_ASPECT;
            if (!locate(d, px, py)) continue;
            if (covered++ == 0) fx = px, fy = py;
        }
    if (!covered) return false;
    if (!locate(d, x + 0.5, (y + 0.5) * CARD_ASPECT)) locate(d, fx, fy);
    double light = shine(d, d->hit, d->front ? 1 : -1), tone = s->dark ? light : 1 - light;
    int i = (int)fmin(face->width - 1, fmax(0, floor(d->i))), j = (int)fmin(face->height - 1, fmax(0, floor(d->j)));
    bool rim = i == 0 || j == 0 || i == face->width - 1 || j == face->height - 1;
    const face_cell_t *glyph = face->cells ? &face->cells[j * face->width + i] : NULL;
    *out = (cell_t){.len = 1};
    if (covered < SAMPLES || rim) {
        out->ch = card_ink((0.45 + 0.45 * tone) * ((double)covered / SAMPLES), x, y);
        out->rgb = lit(d, s->rim, light, 0.45);
    } else if (!d->front) {
        out->ch = (i + j) % 2 == 0 ? "/" : "\\";
        out->rgb = lit(d, s->back, light, 0.35);
    } else if (!glyph || !glyph->ch) {
        out->ch = card_ink(0.12 * tone * tone, x, y);
        out->rgb = lit(d, s->face, light, 0.3);
    } else {
        out->ch = glyph->letter ? " " : glyph->ch;
        out->len = glyph->letter ? 1 : glyph->len;
        out->rgb = lit(d, glyph->rgb, light, 0.7);
    }
    return true;
}

/* where a letter `span` cells wide goes on row `y` near column `x`: there, else the next free place to its right, then left; -1 off
 * the canvas or with no room */
static int free_at(const card_canvas_t *c, const bool *taken, double x, double y, int span) {
    static const int NEAR[] = {0, 1, -1, 2};
    if (!(y >= 0 && y < c->height)) return -1;
    const bool *row = taken + (size_t)y * (size_t)c->width;
    for (size_t k = 0; k < ARRAY_LEN(NEAR); k++) {
        double at = x + NEAR[k];
        if (at < 0 || at + span > c->width) continue;
        if (!row[(int)at] && (span < 2 || !row[(int)at + 1])) return (int)at;
    }
    return -1;
}

/* The letters, each drawn whole in the cell its centre projects to (the next free one beside it when another letter got there
 * first, so a turn never loses one). */
static void draw_letters(draw_t *d, card_canvas_t *c, const card_face_t *face) {
    const double *e = c->eye;
    bool *taken = xcalloc((size_t)c->width * (size_t)c->height + 1, sizeof *taken);
    for (int j = 0; j < face->height; j++)
        for (int i = 0; i < face->width; i++) {
            const face_cell_t *g = &face->cells[j * face->width + i];
            if (!g->ch || !g->letter || g->cont || (g->len == 1 && *g->ch == ' ')) continue;
            double du = (i + 0.5) * d->scale - d->a, dv = (j + 0.5) * CARD_ASPECT * d->scale - d->b;
            vec3_t p = {d->o.x + du * d->u.x + dv * d->v.x, d->o.y + du * d->u.y + dv * d->v.y, d->o.z + du * d->u.z + dv * d->v.z};
            double depth = p.z - e[2];
            if (depth <= 0) continue;
            double t = -e[2] / depth, y = floor((e[1] + (p.y - e[1]) * t) / CARD_ASPECT);
            bool wide = i + 1 < face->width && g[1].cont;
            int x = free_at(c, taken, floor(e[0] + (p.x - e[0]) * t), y, wide ? 2 : 1);
            if (x < 0) continue;
            size_t at = (size_t)y * (size_t)c->width + (size_t)x;
            card_rgb_t rgb = lit(d, g->rgb, shine(d, p, 1), 0.7);
            taken[at] = true;
            c->cells[at] = (cell_t){.ch = g->ch, .len = g->len, .rgb = rgb, .bold = g->bold, .wide = wide};
            if (!wide) continue;
            taken[at + 1] = true;
            c->cells[at + 1] = (cell_t){.ch = "", .rgb = rgb, .cont = true};
        }
    free(taken);
}

void card_draw(card_canvas_t *c, const card_face_t *face, const card_pose_t *pose, const card_surface_t *surface) {
    draw_t d = {.c = c, .surface = surface, .scale = pose->scale, .o = {pose->x, pose->y * CARD_ASPECT, 0}};
    d.a = face->width * d.scale / 2;
    d.b = face->height * CARD_ASPECT * d.scale / 2;
    d.r = fmin(CORNER * d.scale, fmin(d.a, d.b));
    d.u = turn(pose, (vec3_t){1, 0, 0});
    d.v = turn(pose, (vec3_t){0, 1, 0});
    d.n = turn(pose, (vec3_t){0, 0, -1});
    d.reach = (d.o.x - c->eye[0]) * d.n.x + (d.o.y - c->eye[1]) * d.n.y + (d.o.z - c->eye[2]) * d.n.z;
    int left, right, top, bottom;
    bounds(&d, &left, &right, &top, &bottom);
    for (int y = top; y < bottom; y++)
        for (int x = left; x < right; x++) {
            cell_t cell;
            if (surface_cell(&d, face, x, y, &cell)) c->cells[y * c->width + x] = cell;
        }
    if (d.reach < 0 && face->cells) draw_letters(&d, c, face); /* none on the back */
}

void card_canvas_rows(const card_canvas_t *c, strvec_t *out) {
    for (int y = 0; y < c->height; y++) {
        sb_t row = SB_INIT;
        char color[24] = "", sgr[24];
        bool bold = false;
        for (int x = 0; x < c->width; x++) {
            const cell_t *cell = &c->cells[y * c->width + x];
            if (!cell->ch) {
                sb_putc(&row, ' ');
                continue;
            }
            if (cell->cont) { /* a wide glyph's rest: nothing after its glyph, a blank when the glyph did not show */
                if (x == 0 || !cell[-1].wide) sb_putc(&row, ' ');
                continue;
            }
            bool cut = cell->wide && !(x + 1 < c->width && cell[1].cont);
            if (cell->bold != bold) {
                sb_append(&row, cell->bold ? "\x1b[1m" : "\x1b[22m");
                bold = cell->bold;
            }
            tui_rgb_fg(NULL, (uint32_t)floor(cell->rgb.r + 0.5) << 16 | (uint32_t)floor(cell->rgb.g + 0.5) << 8 | (uint32_t)floor(cell->rgb.b + 0.5),
                       sgr, sizeof sgr);
            if (strcmp(sgr, color)) {
                sb_append(&row, sgr);
                memcpy(color, sgr, sizeof color);
            }
            if (cut) sb_putc(&row, ' ');
            else sb_appendn(&row, cell->ch, cell->len);
        }
        if (bold) sb_append(&row, "\x1b[22m");
        if (*color) sb_append(&row, "\x1b[39m");
        strvec_push_own(out, sb_detach(&row));
    }
}
