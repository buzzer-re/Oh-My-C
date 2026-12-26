/* swipe_look.c - the swipe deck in cells (port of omp coding-agent/src/ui/styles/forms/swipe-deck.ts)
 *
 * A box titled `Ask · N of M` (the countdown in parentheses) holding the form's text, what the last card got, the deck, the top
 * card's note (its editor while open), a pip per card, and the keys. The deck is drawn as 3D cards rasterized into characters
 * (card_raster.h): the top card at rest, its face showing the card's pictures as colored characters over its question; the next
 * ones askew under it. A decided card flies off its side, rolling, turning away, stamped with its verdict, while the card under it
 * rises into place; an undone card flies back. While the deck waits its cards sway gently. Once every card is decided the top card
 * holds the tally.
 *
 * The box takes at most 70% of the terminal: the form's text gives way to the deck, a card's text to its pictures. Hidden (alt+h)
 * it is one line. */
#include "ui/forms/swipe_faces.h"

#include "tui/ansi.h"
#include "tui/motion.h"
#include "tui/term/painters.h"
#include "tui/termcaps.h"
#include "ui/tools/tc.h"

#include <math.h>

#define HEIGHT_RATIO 0.7
#define CHROME_ROWS 2 /* the box's top and bottom */
/* rows of the canvas above the top card (a tilted card's corners) and below it (the cards under it) */
#define ABOVE 1
#define BELOW 2
#define MIN_CARD_WIDTH 16
#define MAX_CARD_WIDTH 52
#define CARD_RATIO 0.42 /* a card is at least this many rows per cell across: card-shaped, not a strip */
#define INTRO_ROWS 4    /* rows a card's shape leaves the form's text above the deck (its content may still take them) */
#define STACK_DEPTH 2   /* cards drawn askew under the top one */
/* how long a decided card flies off, an undone one flies back, and a card rises from the stack (ms) */
#define LEAVE_MS 420
#define RETURN_MS 600
#define RISE_MS 900
#define SMOOTH_TICK_MS 50

#define DOT " \xc2\xb7 "
#define PEN "\xe2\x9c\x8e"
#define ELLIPSIS "\xe2\x80\xa6"

static tui_tc_t verdict_slot(deck_verdict_t v) { return v == DECK_YES ? TUI_TC_SUCCESS : v == DECK_NO ? TUI_TC_ERROR : TUI_TC_MUTED; }

/* ---------- lines ---------- */

/* `<key> <label>` after the line's separator; takes `key` over */
static void hint(sb_t *b, char *key, const char *label) {
    char *clean = tc_form_sanitize(label);
    sb_appendf(b, "%s%s %s", b->len ? DOT : "", key, clean);
    free(clean), free(key);
}

/* the keys deciding the top card (sending once every card is decided), noting it and stepping back a card; saving or keeping the
 * note while one is open */
static void deck_keys(const deck_t *d, sb_t *b) {
    if (d->noting) {
        hint(b, ui_editor_key("tui.input.submit"), "save");
        sb_append(b, DOT "blank removes");
        hint(b, ui_editor_key("tui.select.cancel"), "keep");
        return;
    }
    if (d->current < deck_count(d)) {
        const hf_card_t *top = &d->form->cards.v[d->current];
        hint(b, tui_key_hint("left"), top->no);
        hint(b, tui_key_hint("right"), top->yes);
        hint(b, tui_key_hint("up"), "note");
        hint(b, tui_key_hint("s"), "skip");
    } else hint(b, tui_key_hint("enter"), "send");
    if (d->current > 0) hint(b, tui_key_hint("down"), "back");
}

char *deck_key_hints(const deck_t *d) {
    sb_t b = SB_INIT;
    deck_keys(d, &b);
    if (!d->noting) {
        char *hide = ui_editor_key("app.ask.hide");
        hint(&b, ui_editor_key("tui.select.cancel"), "composer");
        if (*hide) hint(&b, hide, "hide");
        else free(hide);
    }
    return sb_detach(&b);
}

/* takes `s` over */
static void push_centred(strvec_t *out, char *s, int width) {
    strvec_push_own(out, xasprintf("%*s%s", MAX(0, (width - tui_visible_width(s)) / 2), "", s));
    free(s);
}

static void picture_lines(deck_t *d, const hf_block_t *b, int width, int rows, strvec_t *out) {
    const media_t *m = form_pics_of(&d->pics, b);
    char *alt = tc_form_sanitize(b->alt), *text, *cut;
    if (m && m->state == MEDIA_READY && m->b64 && tui_image_protocol()) {
        tui_image_opts_t io = {.max_rows = rows, .natural = true};
        char sgr[32];
        snprintf(sgr, sizeof sgr, "%s", tui_fg_seq(NULL, TUI_TC_MUTED));
        tui_image_render(m->b64, m->mime, m->key, *alt ? alt : m->mime, width + 2, &io, sgr, out); /* it keeps two cells free */
        free(alt);
        return;
    }
    bool ready = m && m->state == MEDIA_READY;
    if (ready && m->b64) text = xasprintf("[Image: %s]", *alt ? alt : m->mime);
    else if (ready) text = xasprintf("[Image: %s [%s]]", b->kind == HF_B_SVG ? "svg" : alt, m->mime);
    else if (m && m->state == MEDIA_FAILED) {
        char *why = tc_form_sanitize(m->reason);
        text = xasprintf("\xe2\x96\xa3 %s \xe2\x80\x94 couldn't load: %s", alt, why);
        free(why);
    } else text = xasprintf("\xe2\x96\xa3 %s \xe2\x80\x94 loading\xe2\x80\xa6", alt);
    cut = tc_form_trunc(text, width, ready ? ELLIPSIS : "");
    strvec_push_own(out, tui_fgs(NULL, ready ? TUI_TC_MUTED : TUI_TC_DIM, cut));
    free(alt), free(text), free(cut);
}

/* the form's text around the deck: section titles and context blocks */
static void intro_lines(deck_t *d, int width, int picture_rows, strvec_t *out) {
    for (size_t s = 0; s < d->form->sections.n; s++) {
        const hf_section_t *sec = &d->form->sections.v[s];
        if (sec->title.n) tc_form_title(&sec->title, width, out);
        for (size_t b = 0; b < sec->blocks.n; b++) {
            const hf_block_t *blk = &sec->blocks.v[b];
            if (blk->kind == HF_B_IMAGE || blk->kind == HF_B_SVG) picture_lines(d, blk, width, picture_rows, out);
            else if (blk->kind != HF_B_FIELD) tc_form_block_lines(blk, width, out);
        }
    }
}

/* what the card before the top one got, with a pen when it has a note, over its question; blank while that card is undecided */
static char *last_verdict(const deck_t *d, int width) {
    static const char *const GLYPH[] = {[DECK_YES] = "\xe2\x99\xa5", [DECK_NO] = "\xe2\x9c\x95", [DECK_SKIP] = "\xc2\xbb"};
    int last = d->current - 1;
    deck_verdict_t v = last < 0 ? DECK_UNDECIDED : d->verdicts[last];
    if (!v) return xstrdup("");
    char *label = tc_form_sanitize(v == DECK_SKIP ? "Skipped" : deck_card_label(d, last, v)), *q = tc_form_sanitize(d->questions.v[last]);
    char *mark = xasprintf("%s %s", GLYPH[v], label), *head = tui_fgs(NULL, verdict_slot(v), mark), *pen = tui_fgs(NULL, TUI_TC_ACCENT, PEN),
         *dim = tui_fgs(NULL, TUI_TC_DIM, q), *row = xasprintf("%s%s%s  %s", head, d->notes[last] ? " " : "", d->notes[last] ? pen : "", dim),
         *cut = tui_truncate_to_width(row, width, ELLIPSIS);
    free(label), free(q), free(mark), free(head), free(pen), free(dim), free(row);
    return cut;
}

/* caretField: `prompt` then the line with the caret cell inverted, scrolled so that the caret stays within `width` */
static char *caret_field(const char *prompt, const ui_input_t *in, int width) {
    char *text = xstrdup(ui_input_value(in));
    for (char *p = text; *p; p++)
        if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    int room = width - tui_visible_width(prompt);
    size_t len = strlen(text), at = MIN(in->cur, len), n = at < len ? pt_cluster(text + at, len - at) : 0, from = 0;
    int caret = n ? tui_visible_width_n(text + at, n) : 1;
    while (from < at && tui_visible_width_n(text + from, at - from) + caret > room) from += pt_cluster(text + from, at - from);
    char *tail = tui_slice_cols(text + at + n, 0, MAX(0, room - tui_visible_width_n(text + from, at - from) - caret));
    char *row = xasprintf("%s%.*s\x1b[7m%.*s\x1b[27m%s", prompt, (int)(at - from), text + from, n ? (int)n : 1, n ? text + at : " ", tail);
    free(text), free(tail);
    return row;
}

/* the top card's note under the deck, lined up with the card: its editor while open, else the saved note */
static void note_rows(const deck_t *d, int left, int width, strvec_t *out) {
    const char *saved = d->current < deck_count(d) ? d->notes[d->current] : NULL;
    if (!d->noting && !saved) return;
    char *pen = tui_fgs(NULL, TUI_TC_ACCENT, PEN), *prompt = xasprintf("%s ", pen);
    if (d->noting) {
        char *row = caret_field(prompt, &d->note, width);
        strvec_push_own(out, xasprintf("%*s%s", left, "", row));
        free(row);
    } else {
        char *clean = tc_form_sanitize(saved), *flat = hf_one_line(clean), *cut = tc_form_trunc(flat, MAX(1, width - 2), ELLIPSIS),
             *row = tui_fgs(NULL, TUI_TC_MUTED, cut);
        strvec_push_own(out, xasprintf("%*s%s%s", left, "", prompt, row));
        free(clean), free(flat), free(cut), free(row);
    }
    free(pen), free(prompt);
}

/* a pip per card: the top card, the decided ones in their verdict's color, the undecided ones; `N of M` when they do not fit */
static char *pip_row(const deck_t *d, int width) {
    int n = deck_count(d);
    if (n * 2 - 1 > width) {
        char *t = deck_progress(d), *r = tui_fgs(NULL, TUI_TC_MUTED, t);
        free(t);
        return r;
    }
    sb_t b = SB_INIT;
    for (int i = 0; i < n; i++) {
        deck_verdict_t v = d->verdicts[i];
        if (i) sb_putc(&b, ' ');
        if (i == d->current) tui_fg(&b, NULL, TUI_TC_ACCENT, "\xe2\x97\x89");
        else tui_fg(&b, NULL, v ? verdict_slot(v) : TUI_TC_DIM, v ? "\xe2\x97\x8f" : "\xe2\x97\x8b");
    }
    return sb_detach(&b);
}

/* ---------- motion ---------- */

/* one frame: its clock and the soonest next one it asked for */
typedef struct {
    int64_t now;
    bool still;
    int tick;
} frame_t;

/* How far a motion of `length` ms ran, 0 to 1; 1 without one, standing still and once it ran its course. Only a running motion asks
 * for smooth frames (20 a second); the idle sway makes do with the spinner's. */
static double progress(frame_t *f, deck_motion_t *m, int length) {
    if (!m || m->settled || f->still) return 1;
    f->tick = SMOOTH_TICK_MS;
    if (!m->began) m->began = f->now;
    int64_t ran = MAX(0, f->now - m->began);
    if (ran < length) return (double)ran / length;
    m->settled = true;
    return 1;
}

/* ease out: fast, then settling slowly into place */
static double settle(double t) { return 1 - (1 - t) * (1 - t) * (1 - t); }

/* The idle wobble: each sway's reach (degrees; rows for y) and period (ms). The periods share no beat, so the motion never visibly
 * repeats, and the reaches are small enough that a resting card's letters keep their rows: the rim, the light on the face and the
 * stack under it move, the text stays put. `phase` sets each card's sway apart. */
static card_pose_t wobble(const frame_t *f, card_pose_t p, double phase) {
#define SWAY(reach, period, shift) ((reach) * sin((double)f->now / (period) * 2 * M_PI + phase * (shift)))
    if (f->still) return p;
    p.y += SWAY(0.15, 3700, 1);
    p.roll += SWAY(1.2, 6300, 1.3);
    p.yaw += SWAY(4, 4100, 0.7);
    p.pitch += SWAY(2.5, 5200, 1.9);
    return p;
#undef SWAY
}

/* `a` toward `b` by `t` */
static card_pose_t between(card_pose_t a, card_pose_t b, double t) {
#define MIX(k) (a.k + (b.k - a.k) * t)
    return (card_pose_t){MIX(x), MIX(y), MIX(scale), MIX(roll), MIX(yaw), MIX(pitch)};
#undef MIX
}

/* where the cards of a canvas `width` wide go, for a card face `card_width` cells across and `card_height` rows down */
typedef struct {
    card_pose_t rest;
    int width, card_width, card_height;
} stage_t;

/* the `depth`th card under the top one: lower, smaller, askew (the first one way, the second the other) */
static card_pose_t under(const stage_t *s, int depth) {
    return (card_pose_t){s->rest.x + depth * 0.5, s->rest.y + depth * 0.8, 1 - 0.035 * depth, depth == 1 ? 5 : -4, 0, 0};
}

/* a card `out` of the way toward its verdict's side: 0 at rest, 1 off the canvas */
static card_pose_t away(const stage_t *s, deck_verdict_t v, double out) {
    if (v == DECK_SKIP) return (card_pose_t){s->rest.x, s->rest.y - out * (s->card_height + ABOVE + 2), 1 - 0.15 * out, 0, 0, 50 * out};
    int side = v == DECK_YES ? 1 : -1;
    return (card_pose_t){s->rest.x + side * out * (s->width / 2.0 + s->card_width), s->rest.y - out * 2, 1, side * 24 * out, -side * 30 * out, 0};
}

/* ---------- the deck ---------- */

/* a card's face, stamped when it has a verdict; past the last card the tally */
static card_face_t face_of(deck_t *d, int card, const stage_t *s, const card_layout_t *l) {
    if (card >= deck_count(d)) return deck_done_face(d, s->card_width, s->card_height, &l->palette);
    card_face_t f = card_face(d, card, s->card_width, s->card_height, l);
    deck_verdict_t v = d->verdicts[card];
    if (v) card_stamp(&f, v, deck_card_label(d, card, v), &l->palette);
    return f;
}

/* the deck at its current moment: the cards under the top one, the top card, and a card flying off or back */
static void deck_rows(deck_t *d, frame_t *f, const stage_t *s, const card_layout_t *l, int height, strvec_t *out) {
    double shade = l->palette.dark ? 0 : 255;
    card_surface_t top = {.shade = {shade, shade, shade}, .face = face_rgb(TUI_TC_DIM), .rim = face_rgb(d->base.focused ? TUI_TC_ACCENT : TUI_TC_BORDER),
                          .back = face_rgb(TUI_TC_ACCENT), .dark = l->palette.dark},
                   below = top;
    below.rim = face_rgb(TUI_TC_BORDER);
    if (!f->still) f->tick = tui_spinner_animated() ? MIN(tui_spinner_interval(), TUI_DEFAULT_SPINNER_INTERVAL_MS) : TUI_DEFAULT_SPINNER_INTERVAL_MS;
    /* A decision flies its card off while the card under it rises; a step back or a pip flies a card back on; the first card rises
     * as the deck shows. The card rising settles slowly, its letters lining up as it straightens. */
    double rise = progress(f, d->leaving >= 0 ? &d->leave : &d->deal, RISE_MS), back = progress(f, d->arriving >= 0 ? &d->arrive : NULL, RETURN_MS);
    double leave = d->leaving >= 0 ? fmin(1, rise * RISE_MS / LEAVE_MS) : 1;
    bool returning = d->arriving >= 0 && back < 1;
    int at = returning ? d->over : d->current; /* an arriving card flies back onto the card that was on top */
    int left = 0;
    for (int i = 0; i < deck_count(d); i++) left += !d->verdicts[i] && i != at;
    card_canvas_t canvas;
    card_canvas_init(&canvas, s->width, height);
    for (int depth = MIN(STACK_DEPTH, left); depth >= 1; depth--) { /* deepest first */
        card_pose_t pose = wobble(f, under(s, depth), depth * 2.1);
        card_draw(&canvas, &(card_face_t){.width = s->card_width, .height = s->card_height}, &pose, &below);
    }
    card_pose_t rest = wobble(f, s->rest, 0), pose = returning ? rest : between(wobble(f, under(s, 1), 2.1), rest, settle(rise));
    card_face_t face = face_of(d, at, s, l), flying = {0};
    card_draw(&canvas, &face, &pose, &top);
    int flier = leave < 1 ? d->leaving : returning ? d->arriving : -1;
    if (flier >= 0) {
        /* an undecided card a pip brought back drops in from above, as a skipped one leaves */
        deck_verdict_t v = d->verdicts[flier];
        pose = away(s, v ? v : DECK_SKIP, leave < 1 ? leave * leave : 1 - settle(back));
        flying = face_of(d, flier, s, l);
        if (v) top.rim = l->palette.verdict[v];
        card_draw(&canvas, &flying, &pose, &top);
    }
    card_canvas_rows(&canvas, out);
    card_canvas_free(&canvas);
    card_face_free(&face), card_face_free(&flying);
}

static char *title(const deck_t *d) {
    char *at = deck_progress(d), *t = d->remaining >= 0 ? xasprintf("Ask" DOT "%s (%ds)", at, d->remaining) : xasprintf("Ask" DOT "%s", at);
    free(at);
    return t;
}

static char *hidden_row(const deck_t *d, const char *head, int width) {
    if (d->current >= deck_count(d)) return form_hidden_row(head, "every card decided", width);
    int left = 0;
    for (int i = 0; i < deck_count(d); i++) left += !d->verdicts[i] && i != d->current;
    char *q = tc_form_sanitize(d->questions.v[d->current]), *more = left ? xasprintf("%s (+%d more)", q, left) : xstrdup(q),
         *row = form_hidden_row(head, more, width);
    free(q), free(more);
    return row;
}

/* moves the lines of `from` into the box */
static void box(strvec_t *out, strvec_t *from, int width) {
    for (size_t i = 0; i < from->n; i++) strvec_push_own(out, ui_box_row(from->v[i], width));
    strvec_free(from);
}

int deck_paint(deck_t *d, int width, int64_t now, bool still, strvec_t *out) {
    frame_t f = {now, still, 0};
    if (width < 12) return 0;
    char *head = title(d);
    if (d->hidden) {
        strvec_push_own(out, hidden_row(d, head, width));
        free(head);
        return 0;
    }
    int inner = width - 4, terminal = d->o.tui ? tui_term(d->o.tui)->rows : d->o.term_rows > 0 ? d->o.term_rows : 40;
    int limit = MAX(1, MIN((int)floor(terminal * HEIGHT_RATIO), d->room) - CHROME_ROWS);
    int picture_rows = form_picture_rows(d->o.tui);
    /* a card as wide as the box allows; its note lines up under it */
    int card_width = MIN(inner, MAX(MIN_CARD_WIDTH, MIN(MAX_CARD_WIDTH, inner - 6))), card_left = (inner - card_width) / 2;
    strvec_t intro = {0}, below = {0}, deck = {0};
    sb_t keys = SB_INIT;
    note_rows(d, card_left, card_width, &below);
    push_centred(&below, pip_row(d, inner), inner);
    deck_keys(d, &keys);
    char *cut = tc_form_trunc(sb_cstr(&keys), inner, ELLIPSIS), *notice = d->o.skip_notice ? d->o.skip_notice(d->o.hook_ud) : NULL;
    push_centred(&below, tui_fgs(NULL, TUI_TC_DIM, cut), inner);
    if (notice) {
        char *text = xasprintf("%s %s", tui_sym("status.warning"), notice), *warning = tui_fgs(NULL, TUI_TC_WARNING, text);
        tui_wrap_text_with_ansi(warning, inner, &below);
        free(text), free(warning);
    }
    intro_lines(d, inner, picture_rows, &intro);
    /* A card as tall as the tallest card's content needs (every card the same size, so the deck stays put), card-shaped at least
     * while that leaves the form's text a few rows, and within the box. */
    int tallest = MAX(1, limit - 1 - (int)below.n - ABOVE - BELOW), content = 3;
    card_layout_t layout = {.width = face_content_width(card_width), .picture_rows = MAX(1, MIN(picture_rows, face_content_rows(tallest) - 2)),
                            .palette = face_palette()};
    for (int i = 0; i < deck_count(d); i++) content = MAX(content, card_rows(d, i, &layout));
    int shaped = MIN((int)floor(card_width * CARD_RATIO + 0.5), tallest - MIN((int)intro.n + 1, INTRO_ROWS));
    int card_height = MIN(tallest, MAX(shaped, face_height(content)));
    stage_t stage = {.rest = {.x = card_left + card_width / 2.0, .y = ABOVE + card_height / 2.0, .scale = 1}, .width = inner, .card_width = card_width,
                     .card_height = card_height};
    deck_rows(d, &f, &stage, &layout, ABOVE + card_height + BELOW, &deck);
    /* the form's text takes what the deck leaves, a blank row parting it from the deck */
    int room = limit - 1 - (int)deck.n - (int)below.n;
    if (room < 2 || !intro.n) strvec_free(&intro);
    else {
        if ((int)intro.n >= room) {
            while ((int)intro.n > room - 2) free(vec_pop(&intro));
            strvec_push_own(&intro, tui_fgs(NULL, TUI_TC_DIM, ELLIPSIS));
        }
        strvec_push(&intro, "");
    }
    strvec_push_own(&intro, last_verdict(d, inner));
    strvec_push_own(out, ui_box_top(width, head));
    box(out, &intro, width);
    box(out, &deck, width);
    box(out, &below, width);
    strvec_push_own(out, ui_box_bottom(width));
    sb_free(&keys);
    free(head), free(cut), free(notice);
    return f.tick;
}
