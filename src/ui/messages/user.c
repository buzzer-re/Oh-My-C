/* user.c - the user's turn (port of ui/transcript/messages/user-message.tsx and ui/styles/messages/user.ts): a head-less
 * `card` in the user's tone with the prompt as Markdown. Mention URLs and `[Image #N, WxH]` markers show as their chips:
 * `marks` for a Tern terminal, `term.chips` for the bubble a text terminal draws, with the attached images under it.
 * Natively a quiet tools row offers Copy, Edit & resend and the time sent, and a long press the turn's actions. */
#include "ui/messages/messages.h"

#include "coding/keywords.h"
#include "img/imgpipe.h"
#include "tui/mention.h"

#include <ctype.h>
#include <inttypes.h>

/* ---------- chips ---------- */

typedef struct {
    size_t from, to; /* in the shown text */
    char *label, *style, *url;
    int image, w, h; /* the chip of attachment #image; its size when the marker names one */
} chip_t;
typedef VEC(chip_t) chips_t;

static void chips_free(chips_t *c) {
    for (size_t i = 0; i < c->n; i++) free(c->v[i].label), free(c->v[i].style), free(c->v[i].url);
    vec_free(c);
}

/* text without mentions: its image markers as chips */
static void show_markers(sb_t *b, const char *s, size_t n, chips_t *chips) {
    for (size_t i = 0; i < n;) {
        chip_t c = {0};
        size_t len;
        if (!ui_image_marker_at(s + i, &c.image, &len) || i + len > n) {
            sb_putc(b, s[i++]);
            continue;
        }
        const char *comma = memchr(s + i, ',', len);
        if (comma) sscanf(comma + 1, " %dx%d", &c.w, &c.h);
        c.label = ui_chip_label(c.image);
        c.from = b->len;
        sb_append(b, c.label);
        c.to = b->len;
        vec_push(chips, c);
        i += len;
    }
}

/* the prompt as it shows (richTextToMarkdownView), with its chips in order */
static char *show_prompt(const char *text, chips_t *chips) {
    mention_chips_t m;
    mention_url_chips(text, ui_mention_chip_host(), NULL, NULL, &m);
    sb_t b = SB_INIT;
    size_t at = 0;
    for (size_t i = 0; i < m.n; i++) {
        show_markers(&b, text + at, m.v[i].from - at, chips);
        chip_t c = {.from = b.len, .label = xstrdup(m.v[i].label), .style = xstrdup(m.v[i].style ? m.v[i].style : ""),
                    .url = m.v[i].url ? xstrdup(m.v[i].url) : NULL};
        sb_append(&b, c.label);
        c.to = b.len;
        vec_push(chips, c);
        at = m.v[i].to;
    }
    show_markers(&b, text + at, strlen(text + at), chips);
    mention_chips_free(&m);
    return sb_detach(&b);
}

/* the picture behind an image chip and its size, or the size alone (atom-hovercard.ts); NULL: nothing is known */
static json_t *image_card(const chip_t *c, const json_t *image) {
    char id[65], size[40];
    int w, h;
    json_t *caption = NULL;
    if (c->w && c->h) {
        snprintf(size, sizeof size, "%d\xc3\x97%d", c->w, c->h);
        json_t *p = json_obj();
        json_set(p, "spans", msg_span(NULL, size, "muted"));
        caption = msg_prop_node("text", p);
    }
    if (!image || !msg_image_blob(image, id, &w, &h)) return caption;
    json_t *p = json_obj(), *max = json_obj(), *kids = json_arr();
    json_set_str(p, "blob", id);
    json_set_str(max, "w", "36ch");
    json_set_str(max, "h", "12lines");
    json_set(p, "max", max);
    if (caption) {
        json_t *dims = json_obj();
        json_set_int(dims, "w", c->w);
        json_set_int(dims, "h", c->h);
        json_set(p, "size", dims);
    }
    json_push(kids, msg_prop_node("image", p));
    if (caption) json_push(kids, caption);
    json_t *cp = json_obj(), *cmax = json_obj();
    json_set_str(cp, "gap", "xs");
    json_set_str(cmax, "w", "38ch");
    json_set(cp, "max", cmax);
    json_t *card = msg_prop_node("col", cp);
    json_set(card, "c", kids);
    return card;
}

static json_t *mark_new(const char *shown, size_t from, size_t to, const char *style) {
    json_t *m = json_obj();
    json_set(m, "t", json_strn(shown + from, to - from));
    json_set_str(m, "s", style);
    json_set_int(m, "from", pt_utf16_at(shown, from));
    json_set_int(m, "to", pt_utf16_at(shown, to));
    return m;
}

/* The prompt's marks in order: its chips, and an accent shimmer on each magic keyword of its prose (keywordMarks). */
static json_t *prompt_marks(const char *shown, const chips_t *chips, const json_t *images, bool keywords) {
    json_t *marks = json_arr();
    keyword_range_t *kw = NULL;
    size_t nkw = keywords ? keywords_ranges(shown, &kw) : 0, k = 0;
    for (size_t i = 0; i <= chips->n; i++) {
        const chip_t *c = i < chips->n ? &chips->v[i] : NULL;
        for (; k < nkw && (!c || kw[k].start < c->to); k++) {
            if (c && kw[k].end > c->from) continue; /* a coinciding label is no keyword */
            json_t *m = mark_new(shown, kw[k].start, kw[k].end, "accent");
            json_set_str(m, "fx", "shimmer");
            json_push(marks, m);
        }
        if (!c) break;
        json_t *m = mark_new(shown, c->from, c->to, c->image ? "accent strong" : c->style);
        if (c->image) {
            char *sgr = ui_attachment_sgr(c->image), hex[8];
            int r = 0, g = 0, b = 0;
            sscanf(sgr, "\x1b[38;2;%d;%d;%dm", &r, &g, &b);
            snprintf(hex, sizeof hex, "#%02x%02x%02x", r & 255, g & 255, b & 255);
            json_set_str(m, "fg", hex);
            free(sgr);
            json_t *card = image_card(c, json_at(images, (size_t)c->image - 1));
            if (card) json_set(m, "hovercard", card);
        } else if (c->url) {
            json_set_str(m, "href", c->url);
        }
        json_push(marks, m);
    }
    free(kw);
    if (json_len(marks)) return marks;
    json_free(marks);
    return NULL;
}

/* the Markdown source of the bubble: the punctuation in a chip's label is none (`__init__.py` is no bold `init`) */
static char *shield_chips(const char *shown, const chips_t *chips) {
    sb_t b = SB_INIT;
    size_t at = 0;
    for (size_t i = 0; i < chips->n; i++) {
        const chip_t *c = &chips->v[i];
        if (c->image) continue;
        sb_appendn(&b, shown + at, c->from - at);
        for (at = c->from; at < c->to; at++) {
            if (ispunct((unsigned char)shown[at])) sb_putc(&b, '\\');
            sb_putc(&b, shown[at]);
        }
    }
    sb_append(&b, shown + at);
    return sb_detach(&b);
}

tui_node_t *msg_prompt(tui_node_t *parent, const char *text, bool synthetic, const json_t *images) {
    chips_t chips = {0};
    char *shown = show_prompt(text, &chips);
    tui_node_t *md = msg_md(parent, NULL, shown);
    json_t *term = json_obj();
    if (synthetic) json_set_bool(term, "synthetic", true);
    if (strcmp(shown, text) != 0) json_set_bool(term, "markers", true);
    json_t *pills = NULL;
    for (size_t i = 0; i < chips.n; i++)
        if (!chips.v[i].image) pills = msg_span(pills, chips.v[i].label, chips.v[i].style);
    if (pills) json_set(term, "chips", pills);
    if (pills && !tui_native_rendering()) json_set(term, "source", json_str_own(shield_chips(shown, &chips)));
    tui_node_set(md, "term", term);
    if (tui_native_rendering()) tui_node_set(md, "marks", prompt_marks(shown, &chips, images, !synthetic));
    chips_free(&chips);
    free(shown);
    return md;
}

/* ---------- the card ---------- */

/* what a copy of the prompt holds (richTextToPlainCopy): the text without its image markers */
static char *plain_copy(const char *text) {
    sb_t b = SB_INIT;
    int num;
    size_t len;
    for (const char *p = text; *p;) {
        if (ui_image_marker_at(p, &num, &len)) p += len;
        else sb_putc(&b, *p++);
    }
    return sb_detach(&b);
}

static bool on_user(tui_node_t *n, const tui_event_t *ev, void *ud) {
    const msgview_t *v = ud;
    if (ev->type != TUI_EV_ACTION || !g_ui) return false;
    char *text = str_eq(ev->act, "copy-message") ? plain_copy(v->text) : NULL;
    ui_transcript_action(g_ui, ev->act, "user", v->at, text);
    free(text);
    return true;
}

static void user_tools(tui_node_t *card, int64_t at, bool copy_only) {
    tui_node_t *row = msg_node(card, "row", "tools", "omp.user.tools");
    tui_node_set_str(row, "gap", "xs");
    tui_node_set_str(row, "align", "center");
    msg_tool(row, "copy", "omp.user.tool", "copy", "copy-message", "Copy message", "Copy message");
    if (!copy_only)
        msg_tool(row, "edit", "omp.user.tool", "edit", "edit-turn",
                 "Edit & resend: rewind to before this message and put it in the composer", "Edit & resend");
    if (!at) return;
    msg_text(row, "dot", NULL, "\xc2\xb7");
    char *time = msg_time(at, false), *full = msg_time(at, true);
    tui_node_t *t = msg_spans(row, NULL, "omp.user.time", msg_span(NULL, time, "dim mono"));
    tui_node_set_str(t, "title", full);
    free(time);
    free(full);
}

/* a picture of a text terminal: ud is the image block, which its view keeps as long as the node */
static void paint_picture(tui_node_t *n, int width, strvec_t *out, void *ud) {
    const json_t *img = ud;
    const char *data = json_get_str(img, "data");
    char *key = xasprintf("user:%016" PRIx64, img_hash(data, strlen(data))); /* by content: views rebuild */
    ui_image_rows(data, json_get_str(img, "mimeType"), key, width, 0, out);
    free(key);
}

static void user_images(tui_node_t *card, const json_t *images) {
    tui_node_t *row = msg_node(card, "row", NULL, "omp.user.images");
    tui_node_set_str(row, "gap", "sm");
    tui_node_set_bool(row, "wrap", true);
    tui_node_set_str(row, "align", "start");
    json_t *img;
    json_arr_foreach(images, i, img) {
        char name[24];
        snprintf(name, sizeof name, "#%zu", i + 1);
        if (tui_native_rendering()) msg_image(row, name, img, name, name);
        else tui_node_add(row, tui_node_canvas(&(tui_canvas_t){.paint = paint_picture, .ud = img}));
    }
}

tui_node_t *msg_user(msgview_t *v) {
    bool act = tui_native_rendering() && !v->synthetic;
    tui_node_t *card = msg_node(NULL, "card", NULL, v->synthetic ? "omp.user.synthetic" : "omp.user");
    tui_node_set_str(card, "tone", v->synthetic ? "muted" : "user");
    if (act) {
        if (v->at) msg_hold_menu(card, true, v->copy_only);
        user_tools(card, v->at, v->copy_only);
        tui_node_set_handlers(card, &(tui_handlers_t){.on_event = on_user, .ud = v});
    }
    /* terminal.showImages hides them, and a terminal without images keeps the bubble alone (omp ef7537bba6) */
    if (v->images && !v->synthetic && ui_inline_images()) user_images(card, v->images);
    msg_prompt(card, v->text, v->synthetic, v->images);
    return card;
}

/* ---------- the look ---------- */

/* a mention chip as the bubble draws it: bold, its kind's color, on the custom-message tint */
static char *mention_pill(const char *label, const char *style) {
    strvec_t tok = str_split(style ? style : "", " ");
    int slot = tok.n ? tui_theme_slot_from_name(tok.v[0]) : -1;
    strvec_free(&tok);
    return xasprintf("\x1b[1m%s%s%s\x1b[0m", slot >= 0 ? tui_fg_seq(TH(), (tui_tc_t)slot) : "",
                     tui_bg_seq(TH(), TUI_TC_CUSTOM_MESSAGE_BG), label);
}

/* whether the row still says something: padding keeps the chip's color, as in omp */
static bool prose_follows(const char *q) {
    while (*q) {
        if (*q == '\x1b') {
            while (*q && !isalpha((unsigned char)*q)) q++;
            if (*q) q++;
        } else if (*q++ != ' ') {
            return true;
        }
    }
    return false;
}

static void paint_image_chips(strvec_t *rows, size_t first, const char *resume) {
    for (int n = 1; n <= 64; n++) {
        char *label = ui_chip_label(n), *color = ui_attachment_sgr(n);
        size_t len = strlen(label);
        for (size_t i = first; i < rows->n; i++) {
            if (!strstr(rows->v[i], label)) continue;
            sb_t b = SB_INIT;
            for (const char *p = rows->v[i];;) {
                const char *hit = strstr(p, label);
                if (!hit) {
                    sb_append(&b, p);
                    break;
                }
                sb_appendn(&b, p, (size_t)(hit - p));
                p = hit + len;
                sb_appendf(&b, "%s\x1b[1m%s\x1b[22m%s", color, label, prose_follows(p) ? resume : "");
            }
            free(rows->v[i]);
            rows->v[i] = sb_detach(&b);
        }
        free(color);
        free(label);
    }
}

void msg_bubble_rows(const tui_node_t *md, int width, strvec_t *o) {
    char sgr[48];
    const json_t *synthetic = pt_term(md, "synthetic"), *source = pt_term(md, "source"), *pill;
    if (synthetic) snprintf(sgr, sizeof sgr, "%s", tui_fg_seq(TH(), TUI_TC_DIM));
    else msg_fg_on_bg(TUI_TC_USER_MESSAGE_TEXT, TUI_TC_USER_MESSAGE_BG, sgr);
    tui_markdown_t *m = tui_markdown_new(source ? json_sv(source) : pt_str(md, "text"), 1, 1);
    m->opts.text_sgr = sgr;
    m->opts.bg_slot = TUI_TC_USER_MESSAGE_BG;
    size_t first = o->n;
    tui_component_render(&m->base, width, o);
    tui_component_destroy(&m->base);
    if (synthetic) return;
    /* magic keywords glow in the sent bubble, statically; code spans keep their own color */
    for (size_t i = first; i < o->n; i++) {
        char *g = ui_keywords_paint(o->v[i], sgr, 0, sgr);
        if (!g) continue;
        free(o->v[i]);
        o->v[i] = g;
    }
    json_arr_foreach(pt_term(md, "chips"), k, pill) {
        const char *label = json_get_str(pill, "t");
        bool seen = false;
        for (size_t j = 0; j < k && !seen; j++) seen = str_eq(json_get_str(json_at(pt_term(md, "chips"), j), "t"), label);
        if (seen) continue;
        char *styled = mention_pill(label, json_get_str(pill, "s"));
        char *with = xasprintf("%s%s%s", styled, sgr, tui_bg_seq(TH(), TUI_TC_USER_MESSAGE_BG));
        for (size_t i = first; i < o->n; i++) {
            if (!strstr(o->v[i], label)) continue;
            char *r = str_replace(o->v[i], label, with);
            free(o->v[i]);
            o->v[i] = r;
        }
        free(with);
        free(styled);
    }
    if (pt_term(md, "markers")) paint_image_chips(o, first, sgr);
}

static void paint_user(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    const tui_node_t *images = NULL;
    for (size_t i = 0; i < tui_node_count(n); i++) {
        tui_node_t *c = tui_node_at(n, i);
        if (!strcmp(tui_node_kind(c), "md")) msg_bubble_rows(c, width, &out->rows);
        else if (str_eq(tui_node_role(c), "omp.user.images")) images = c;
    }
    /* under the bubble, one under another: a `row` sizes its children by visible width, and an image row is all escapes */
    for (size_t i = 0; images && i < tui_node_count(images); i++) {
        pt_row(out, "");
        const tui_block_t *b = tui_paint_child(cx, tui_node_at(images, i), width, -1);
        for (size_t r = 0; r < b->rows.n; r++) pt_row(out, b->rows.v[r]);
    }
}

void msg_user_look(void) { tui_painter_define_role("card", "omp.user", true, paint_user); }
