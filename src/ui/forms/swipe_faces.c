/* swipe_faces.c - see swipe_faces.h */
#include "ui/forms/swipe_faces.h"

#include "text/regex.h"
#include "tui/color.h"
#include "tui/term/painters.h"
#include "ui/tools/tc.h"

#include <math.h>

/* between a face's edge and its content: the rim and a cell of margin */
#define INSET_X 2
#define INSET_Y 2
#define ELLIPSIS "\xe2\x80\xa6"

int face_content_rows(int height) { return height - 2 * INSET_Y; }
int face_content_width(int width) { return width - 2 * INSET_X; }
int face_height(int rows) { return rows + 2 * INSET_Y; }

card_rgb_t face_rgb(tui_tc_t slot) {
    uint32_t c = tui_theme_rgb(NULL, slot);
    return (card_rgb_t){c >> 16 & 255, c >> 8 & 255, c & 255};
}

face_palette_t face_palette(void) {
    return (face_palette_t){.text = face_rgb(TUI_TC_TEXT), .muted = face_rgb(TUI_TC_MUTED), .code = face_rgb(TUI_TC_MD_CODE_BLOCK),
                            .verdict = {[DECK_YES] = face_rgb(TUI_TC_SUCCESS), [DECK_NO] = face_rgb(TUI_TC_ERROR), [DECK_SKIP] = face_rgb(TUI_TC_MUTED)},
                            .dark = !tui_theme_is_light(NULL)};
}

/* ---------- lines ---------- */

typedef VEC(face_cell_t) line_t; /* an empty cell where the surface shows */

/* lines a face lays out together, centred one by one (prose) or as a whole (lists, code, pictures) */
typedef struct {
    VEC(line_t) lines;
    bool line_centred;
} block_t;

typedef struct {
    card_rgb_t rgb;
    bool bold;
} style_t;

typedef struct card_content {
    VEC(block_t) blocks;
    strvec_t text; /* what their cells point into */
} content_t;

static void content_free(content_t *c) {
    for (size_t b = 0; b < c->blocks.n; b++) {
        for (size_t l = 0; l < c->blocks.v[b].lines.n; l++) vec_free(&c->blocks.v[b].lines.v[l]);
        vec_free(&c->blocks.v[b].lines);
    }
    vec_free(&c->blocks);
    strvec_free(&c->text);
}

/* `s`, which stays as long as the cells, as cells of one style; a wide glyph takes two */
static void glyphs(line_t *line, const char *s, style_t st) {
    for (size_t n = strlen(s), len; n; s += len, n -= len) {
        len = pt_cluster(s, n);
        int width = tui_visible_width_n(s, len);
        if (width == 0) continue;
        face_cell_t c = {.ch = s, .len = len, .rgb = st.rgb, .bold = st.bold, .letter = true};
        vec_push(line, c);
        if (width != 2) continue;
        c = (face_cell_t){.ch = "", .rgb = st.rgb, .letter = true, .cont = true};
        vec_push(line, c);
    }
}

static void clearing(line_t *line, card_rgb_t rgb) {
    face_cell_t pad = {.ch = " ", .len = 1, .rgb = rgb, .letter = true};
    vec_push(line, pad);
}

/* textCells: the glyphs with a cell of clearing on each side, so the surface keeps off the text; takes `s` over */
static void text_line(content_t *c, block_t *b, char *s, style_t st) {
    line_t line = {0};
    strvec_push_own(&c->text, s);
    clearing(&line, st.rgb);
    glyphs(&line, s, st);
    clearing(&line, st.rgb);
    vec_push(&b->lines, line);
}

/* `text` on one line, wrapped to `width` with its clearing; the first line after `lead`, the others under it */
static void prose(content_t *c, block_t *b, const char *text, int width, style_t st, const char *lead) {
    char *clean = tc_form_sanitize(text), *one = hf_one_line(clean);
    int indent = tui_visible_width(lead);
    strvec_t rows = {0};
    tui_wrap_text_with_ansi(one, MAX(1, width - 2 - indent), &rows);
    for (size_t i = 0; i < rows.n; i++) text_line(c, b, i ? xasprintf("%*s%s", indent, "", rows.v[i]) : xasprintf("%s%s", lead, rows.v[i]), st);
    strvec_free(&rows);
    free(clean), free(one);
}

/* a line cut to `width` with its clearing */
static void preformatted(content_t *c, block_t *b, const char *text, int width, card_rgb_t rgb) {
    char *clean = tc_form_sanitize(text);
    text_line(c, b, tc_form_trunc(clean, MAX(1, width - 2), ELLIPSIS), (style_t){rgb, false});
    free(clean);
}

/* A picture as `width` x at most `rows` cells, each the average of its patch (a cell is twice as tall as wide) drawn as the ramp
 * character its brightness inks in its color; a mostly transparent patch shows the surface. */
static void picture(block_t *b, const img_t *im, int width, int rows, bool dark) {
    int cols = MIN(width, im->w), lines = (int)floor((double)cols * im->h / im->w / CARD_ASPECT + 0.5);
    if (lines > rows) {
        lines = rows;
        cols = MIN(width, (int)floor((double)rows * CARD_ASPECT * im->w / im->h + 0.5));
    }
    cols = MAX(1, cols);
    lines = MAX(1, lines);
    for (int row = 0; row < lines; row++) {
        line_t line = {0};
        for (int col = 0; col < cols; col++) {
            double red = 0, green = 0, blue = 0, a = 0;
            for (int k = 0; k < 4; k++) {
                int x = MIN(im->w - 1, (int)floor((col + (k & 1 ? 0.75 : 0.25)) * im->w / cols));
                int y = MIN(im->h - 1, (int)floor((row + (k & 2 ? 0.75 : 0.25)) * im->h / lines));
                const uint8_t *px = im->px + ((size_t)y * (size_t)im->w + (size_t)x) * 4;
                double alpha = px[3] / 255.0;
                red += px[0] * alpha, green += px[1] * alpha, blue += px[2] * alpha, a += alpha;
            }
            face_cell_t cell = {0};
            if (a >= 1.4) {
                cell.rgb = (card_rgb_t){red / a, green / a, blue / a};
                double luma = (0.2126 * cell.rgb.r + 0.7152 * cell.rgb.g + 0.0722 * cell.rgb.b) / 255;
                cell.ch = card_ink(pow(dark ? luma : fmax(0, 1 - luma), 0.8), col, row);
                cell.len = 1;
            }
            vec_push(&line, cell);
        }
        vec_push(&b->lines, line);
    }
}

/* ---------- a card's content ---------- */

/* the face block of one of a card's content blocks. omc draws no Mermaid diagram (its source shows, as in omp for one that does
 * not draw) and has no SVG rasterizer, so a drawing shows its title. */
static void add_block(deck_t *d, content_t *c, const hf_block_t *b, bool title, const card_layout_t *l) {
    const face_palette_t *p = &l->palette;
    block_t out = {0};
    char *text;
    switch (b->kind) {
    case HF_B_TEXT:
        out.line_centred = true;
        text = hf_spans_text(&b->spans);
        prose(c, &out, text, l->width, title || b->heading ? (style_t){p->text, true} : (style_t){p->muted, false}, "");
        free(text);
        break;
    case HF_B_LIST:
        for (size_t i = 0; i < b->items.n; i++) {
            char *bullet = b->ordered ? xasprintf("%zu. ", i + 1) : xstrdup("\xe2\x80\xa2 ");
            text = hf_spans_text(&b->items.v[i]);
            prose(c, &out, text, l->width, (style_t){p->muted, false}, bullet);
            free(text), free(bullet);
        }
        break;
    case HF_B_PRE: {
        strvec_t rows = str_split(b->text, "\n");
        for (size_t i = 0; i < rows.n; i++) preformatted(c, &out, rows.v[i], l->width, b->mermaid ? p->muted : p->code);
        strvec_free(&rows);
        break;
    }
    case HF_B_TABLE:
        for (size_t r = 0; r < b->rows.n; r++) {
            sb_t row = SB_INIT;
            for (size_t i = 0; i < b->rows.v[r].n; i++) {
                text = hf_spans_text(&b->rows.v[r].v[i]);
                sb_appendf(&row, "%s%s", i ? "  " : "", text);
                free(text);
            }
            preformatted(c, &out, sb_cstr(&row), l->width, p->muted);
            sb_free(&row);
        }
        break;
    case HF_B_IMAGE:
    case HF_B_SVG: {
        const media_t *m = form_pics_of(&d->pics, b);
        if (m && m->pixels.px) {
            picture(&out, &m->pixels, l->width, l->picture_rows, p->dark);
            break;
        }
        const char *status = m && m->state == MEDIA_FAILED ? " \xe2\x80\x94 couldn't load" : m && m->state == MEDIA_READY ? "" : " \xe2\x80\x94 loading\xe2\x80\xa6";
        out.line_centred = true;
        text = xasprintf("\xe2\x96\xa3 %s%s", b->alt && *b->alt ? b->alt : "picture", status);
        prose(c, &out, text, l->width, (style_t){p->muted, false}, "");
        free(text);
        break;
    }
    case HF_B_FIELD: return;
    }
    vec_push(&c->blocks, out);
}

static bool is_picture(const hf_block_t *b) { return b->kind == HF_B_IMAGE || b->kind == HF_B_SVG || b->mermaid; }

void deck_faces_free(deck_t *d) {
    for (int i = 0; d->faces && i < deck_count(d); i++) content_free(&d->faces[i]);
    free(d->faces);
    d->faces = NULL;
}

/* the cards' content laid out like that: pictures and diagrams first, then the text in order, the question bold */
static const content_t *content_of(deck_t *d, int card, const card_layout_t *l) {
    if (d->faces && (d->faces_width != l->width || d->faces_picture_rows != l->picture_rows || d->faces_pics != d->pics.version)) deck_faces_free(d);
    if (!d->faces) {
        d->faces = xcalloc((size_t)deck_count(d), sizeof *d->faces);
        d->faces_width = l->width, d->faces_picture_rows = l->picture_rows, d->faces_pics = d->pics.version;
        for (int i = 0; i < deck_count(d); i++) {
            const hf_card_t *c = &d->form->cards.v[i];
            int title = hf_card_title(c);
            for (int pictures = 1; pictures >= 0; pictures--)
                for (size_t b = 0; b < c->blocks.n; b++)
                    if (is_picture(&c->blocks.v[b]) == pictures) add_block(d, &d->faces[i], &c->blocks.v[b], (int)b == title, l);
        }
    }
    return &d->faces[card];
}

int card_rows(deck_t *d, int card, const card_layout_t *l) {
    const content_t *c = content_of(d, card, l);
    int rows = c->blocks.n ? (int)c->blocks.n - 1 : 0; /* a blank row between each two */
    for (size_t i = 0; i < c->blocks.n; i++) rows += (int)c->blocks.v[i].lines.n;
    return rows;
}

/* ---------- faces ---------- */

/* puts a line's cells on row `y` from column `x` of the content on */
static void place(card_face_t *f, const line_t *line, int x, int y) {
    int cw = face_content_width(f->width);
    if (y >= f->height) return;
    for (int col = 0; col < (int)line->n && x + col < cw; col++) {
        /* a wide glyph the content's edge cuts in two shows as neither half */
        if (x + col == cw - 1 && col + 1 < (int)line->n && line->v[col + 1].cont) break;
        f->cells[y * f->width + INSET_X + x + col] = line->v[col];
    }
}

/* the content centred on a face, cut with an ellipsis when it overflows */
static card_face_t lay(const content_t *c, int width, int height, const face_palette_t *p) {
    card_face_t f = {.width = width, .height = height, .cells = xcalloc((size_t)width * (size_t)height + 1, sizeof(face_cell_t))};
    int cw = face_content_width(width), room = face_content_rows(height), total = c->blocks.n ? (int)c->blocks.n - 1 : 0;
    for (size_t i = 0; i < c->blocks.n; i++) total += (int)c->blocks.v[i].lines.n;
    bool cut = total > room;
    int shown = cut ? MAX(0, room - 1) : total, top = INSET_Y + MAX(0, (room - shown - cut) / 2), row = 0;
    for (size_t i = 0; i < c->blocks.n; i++) {
        const block_t *b = &c->blocks.v[i];
        int block_width = 0;
        for (size_t l = 0; l < b->lines.n; l++) block_width = MAX(block_width, (int)b->lines.v[l].n);
        row += i > 0;
        for (size_t l = 0; l < b->lines.n && row < shown; l++, row++)
            place(&f, &b->lines.v[l], MAX(0, (cw - (b->line_centred ? (int)b->lines.v[l].n : block_width)) / 2), top + row);
    }
    if (cut) {
        line_t more = {0};
        clearing(&more, p->muted);
        glyphs(&more, ELLIPSIS, (style_t){p->muted, false});
        clearing(&more, p->muted);
        place(&f, &more, MAX(0, (cw - (int)more.n) / 2), top + shown);
        vec_free(&more);
    }
    return f;
}

card_face_t card_face(deck_t *d, int card, int width, int height, const card_layout_t *l) {
    return lay(content_of(d, card, l), width, height, &l->palette);
}

/* toUpperCase */
static char *upper(const char *s) {
    sb_t b = SB_INIT;
    for (size_t n = strlen(s), len; n; s += len, n -= len) {
        uint32_t cp;
        char enc[4];
        len = (size_t)utf8_decode(s, n, &cp);
        if (cp == 0xdf) sb_append(&b, "SS");
        else sb_appendn(&b, enc, (size_t)utf8_encode(rx_to_upper(cp), enc));
    }
    return sb_detach(&b);
}

void card_stamp(card_face_t *f, deck_verdict_t v, const char *label, const face_palette_t *p) {
    char *clean = tc_form_sanitize(label), *big = upper(clean), *text = tc_form_trunc(big, MAX(1, face_content_width(f->width) - 6), ELLIPSIS);
    int inner = tui_visible_width(text) + 2, span = inner + 2;
    int left = v == DECK_YES ? INSET_X : v == DECK_NO ? f->width - INSET_X - span : (int)floor((f->width - span) / 2.0);
    const char *side = tui_sym("boxRound.vertical");
    sb_t rule = SB_INIT;
    sb_repeat(&rule, tui_sym("boxRound.horizontal"), inner);
    char *rows[] = {xasprintf("%s%s%s", tui_sym("boxRound.topLeft"), sb_cstr(&rule), tui_sym("boxRound.topRight")),
                    xasprintf("%s %s %s", side, text, side),
                    xasprintf("%s%s%s", tui_sym("boxRound.bottomLeft"), sb_cstr(&rule), tui_sym("boxRound.bottomRight"))};
    for (int i = 0; i < 3; i++) {
        strvec_push_own(&f->text, rows[i]);
        int y = INSET_Y - 1 + i;
        if (y >= f->height - 1) continue;
        line_t line = {0};
        glyphs(&line, rows[i], (style_t){p->verdict[v], true});
        for (int x = 0; x < (int)line.n; x++)
            if (left + x > 0 && left + x < f->width - 1) f->cells[y * f->width + left + x] = line.v[x];
        vec_free(&line);
    }
    sb_free(&rule);
    free(clean), free(big), free(text);
}

card_face_t deck_done_face(const deck_t *d, int width, int height, const face_palette_t *p) {
    content_t c = {0};
    int cw = face_content_width(width);
    block_t head = {.line_centred = true}, tally = {.line_centred = true}, keys = {.line_centred = true};
    prose(&c, &head, "That's every card", cw, (style_t){p->text, true}, "");
    line_t counts = {0};
    clearing(&counts, p->muted);
    for (deck_verdict_t v = DECK_YES; v <= DECK_SKIP; v++) {
        int n = deck_tally(d, v);
        if (!n) continue;
        if (counts.n > 1) glyphs(&counts, " \xc2\xb7 ", (style_t){p->muted, false});
        char *label = xasprintf("%d %s", n, deck_label(d, v)), *clean = tc_form_sanitize(label);
        strvec_push_own(&c.text, clean);
        glyphs(&counts, clean, (style_t){p->verdict[v], true});
        free(label);
    }
    clearing(&counts, p->muted);
    vec_push(&tally.lines, counts);
    char *enter = tui_key_hint("enter"), *down = tui_key_hint("down"), *send = xasprintf("%s send", enter), *back = xasprintf("%s back", down);
    prose(&c, &keys, send, cw, (style_t){p->muted, false}, "");
    prose(&c, &keys, back, cw, (style_t){p->muted, false}, "");
    free(enter), free(down), free(send), free(back);
    vec_push(&c.blocks, head);
    vec_push(&c.blocks, tally);
    vec_push(&c.blocks, keys);
    card_face_t f = lay(&c, width, height, p);
    f.text = c.text;
    c.text = (strvec_t){0};
    content_free(&c);
    return f;
}

void card_face_free(card_face_t *f) {
    free(f->cells);
    strvec_free(&f->text);
}
