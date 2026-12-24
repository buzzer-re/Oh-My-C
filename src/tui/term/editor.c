/* editor.c - `editor` and `input`: an editable text field as a terminal draws it (port of omp packages/tui/src/term/painters/
 * editor.ts and input.ts).
 *
 * The text wraps by words to the painted width (a word wider than a row breaks by characters; whitespace at a soft break is
 * swallowed by the row it ends). The caret is drawn over the character it sits on, or after the last one of a row as a thin
 * bar; the selection is drawn inverse, a selected newline as one inverse blank. `decor` ranges take their span styles, `ghost`
 * text follows an end-of-text caret dimmed, the placeholder fills an empty field flush right. `maxLines` (or a fixed height)
 * shows a window of rows around the caret. Rows come back unpadded; the block's cursor is set while the field has the focus.
 * An `input` never wraps: narrower than its text it shows the columns around the caret. */
#include "tui/term/field.h"

#include <limits.h>

#include "tui/color.h"
#include "tui/term.h"
#include "tui/termcaps.h"

#define BAR "\xe2\x96\x8f"
#define INVERSE_ON "\x1b[7m"
#define INVERSE_OFF "\x1b[27m"
#define UNDERLINE_ON "\x1b[4m"
#define UNDERLINE_OFF "\x1b[24m"

/* ---------- field state ---------- */

pt_field_t *pt_field(tui_node_t *n) {
    pt_state_t *s = pt_state(n);
    if (!s->field) {
        s->field = xcalloc(1, sizeof *s->field);
        s->field->anchor = -1;
    }
    return s->field;
}

void pt_field_free(struct pt_field *f) {
    if (!f) return;
    free(f->text);
    vec_free(&f->rows);
    strvec_free(&f->ring);
    free(f);
}

const char *pt_field_text(const tui_node_t *n) {
    const char *text = pt_str(n, "text");
    return text ? text : "";
}

size_t pt_field_caret(const tui_node_t *n) {
    const char *text = pt_field_text(n);
    const json_t *cursor = pt_prop(n, "cursor");
    return json_is_num(cursor) ? pt_byte_at(text, json_d2i(cursor->u.num.d)) : strlen(text);
}

uint64_t pt_field_state(const tui_node_t *n) {
    const char *text = pt_field_text(n), *mode = pt_str(n, "mode");
    uint64_t parts[] = {hash_fnv1a(text, strlen(text)), strlen(text), pt_field_caret(n), mode ? hash_fnv1a(mode, strlen(mode)) : 0,
                        (uint64_t)json_get_int(tui_node_props(n), "anchor", -1)};
    return hash_fnv1a(parts, sizeof parts);
}

int64_t pt_field_anchor(const tui_node_t *n) {
    const pt_field_t *f = pt_field((tui_node_t *)n);
    return f->anchor >= 0 && f->anchor_of == pt_field_state(n) ? f->anchor : -1;
}

int64_t tui_field_anchor(const tui_node_t *n) {
    int64_t at = pt_field_anchor(n);
    return at < 0 ? -1 : pt_utf16_at(pt_field_text(n), (size_t)at);
}

void tui_field_deselect(tui_node_t *n, int64_t len) {
    if (pt_field_anchor(n) < 0) return;
    const char *text = pt_field_text(n);
    if (len >= 0 && len != pt_utf16_at(text, strlen(text))) return;
    pt_field(n)->anchor = -1;
    tui_node_touch(n);
}

/* ---------- layout ---------- */

int pt_cluster_width(const char *s, size_t n) { return *s == '\t' ? TUI_TAB_WIDTH : tui_visible_width_n(s, n); }

bool pt_blank_at(const char *s, size_t n) {
    uint32_t cp;
    if (n == 0) return false;
    utf8_decode(s, n, &cp);
    return cp == ' ' || (cp >= '\t' && cp <= '\r') || cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 ||
           cp == 0x2029 || cp == 0x202F || cp == 0x205F || cp == 0x3000 || cp == 0xFEFF;
}

typedef struct {
    size_t at;
    int width;
    bool blank;
} cell_t;

/* word-wraps one logical line, `s[base, base + n)` */
static void wrap_line(const char *s, size_t base, size_t n, int width, pt_rows_t *out) {
    VEC(cell_t) all = {0};
    int total = 0;
    for (size_t i = 0; i < n;) {
        size_t len = pt_cluster(s + base + i, n - i);
        cell_t c = {base + i, pt_cluster_width(s + base + i, len), pt_blank_at(s + base + i, len)};
        total += c.width;
        vec_push(&all, c);
        i += len;
    }
    size_t end = base + n;
    if (total <= width) {
        vec_push(out, ((pt_row_t){base, end, end, total, true}));
        vec_free(&all);
        return;
    }
    size_t start = base, word_end = base; /* the row, and its text up to the last non-blank character */
    int row_width = 0, word_width = 0;
#define CLOSE(text_end_, text_width_, end_)                                           \
    do {                                                                              \
        size_t to_ = (end_);                                                          \
        vec_push(out, ((pt_row_t){start, (text_end_), to_, (text_width_), false}));   \
        start = word_end = to_;                                                       \
        row_width = word_width = 0;                                                   \
    } while (0)
    for (size_t i = 0; i < all.n;) {
        /* one token: a run of blanks or of non-blanks */
        bool blank = all.v[i].blank;
        size_t j = i;
        int token = 0;
        while (j < all.n && all.v[j].blank == blank) token += all.v[j++].width;
        size_t token_start = all.v[i].at, token_end = j < all.n ? all.v[j].at : end;
        if (blank) {
            if (row_width + token <= width) {
                row_width += token;
            } else if (j >= all.n) { /* blanks ending the line stay with its last row, past its text */
                vec_push(out, ((pt_row_t){start, word_end, end, word_width, true}));
                vec_free(&all);
                return;
            } else {
                CLOSE(word_end, word_width, token_end);
            }
        } else if (row_width + token <= width) {
            row_width += token;
            word_end = token_end;
            word_width = row_width;
        } else if (token <= width) {
            CLOSE(word_end, word_width, token_start);
            row_width = word_width = token;
            word_end = token_end;
        } else { /* wider than any row: fill what is left of this one, then break by characters */
            for (size_t k = i; k < j; k++) {
                const cell_t *g = &all.v[k];
                if (row_width + g->width > width && row_width > 0) {
                    if (k == i) CLOSE(word_end, word_width, g->at); /* the blanks before the word go to the break */
                    else CLOSE(g->at, row_width, g->at);
                }
                row_width += g->width;
                word_end = k + 1 < all.n ? all.v[k + 1].at : end;
                word_width = row_width;
            }
        }
        i = j;
    }
#undef CLOSE
    vec_push(out, ((pt_row_t){start, end, end, row_width, true}));
    vec_free(&all);
}

const pt_rows_t *pt_field_rows(tui_node_t *n, int width) {
    pt_field_t *f = pt_field(n);
    const char *text = pt_field_text(n);
    if (width == 0) width = f->width ? f->width : INT_MAX;
    if (f->text && f->width == width && strcmp(f->text, text) == 0) return &f->rows;
    free(f->text);
    f->text = xstrdup(text);
    f->width = width;
    f->rows.n = 0;
    for (size_t at = 0;;) {
        size_t len = strcspn(text + at, "\n");
        wrap_line(text, at, len, width, &f->rows);
        at += len;
        if (!text[at]) break;
        at++;
    }
    return &f->rows;
}

size_t pt_row_of(const pt_rows_t *rows, size_t offset) {
    size_t lo = 0, hi = rows->n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (rows->v[mid].start <= offset) lo = mid + 1;
        else hi = mid;
    }
    const pt_row_t *r = lo ? &rows->v[lo - 1] : NULL;
    return r && (offset < r->end || (offset == r->end && r->last)) ? lo - 1 : rows->n - 1;
}

int pt_column_of(const char *text, const pt_row_t *row, size_t offset) {
    size_t to = MIN(MAX(offset, row->start), row->text_end);
    int cells = 0;
    for (size_t i = row->start; i < to;) {
        size_t len = pt_cluster(text + i, to - i);
        cells += pt_cluster_width(text + i, len);
        i += len;
    }
    return cells;
}

size_t pt_offset_at(const char *text, const pt_rows_t *rows, size_t row, int col) {
    const pt_row_t *r = &rows->v[MIN(row, rows->n - 1)];
    int cells = 0;
    size_t last = r->start;
    for (size_t i = r->start; i < r->text_end;) {
        size_t len = pt_cluster(text + i, r->text_end - i);
        int w = pt_cluster_width(text + i, len);
        if (cells + w > col) return i;
        cells += w;
        last = i;
        i += len;
    }
    /* past a row that ends at a hard break the caret stays on its last character */
    return !r->last && r->text_end == r->end && r->text_end > r->start ? last : r->text_end;
}

/* ---------- styles ---------- */

typedef struct {
    const char *open, *close;
    bool hidden, whole;
    size_t from, to;
    const char *label; /* drawn in place of the range, NULL: its characters */
} style_t;
typedef VEC(style_t) styles_t;

/* the escapes a style wraps around its text (text/ansi.ts sgrPair) */
static void style_pair(tui_paint_t *cx, const char *tokens, const char **open, const char **close) {
    const char *s = pt_style(cx, tokens, "\x01"), *at = strchr(s, 1);
    *open = at ? pt_keep(cx, xstrndup(s, (size_t)(at - s))) : "";
    *close = at ? at + 1 : "";
}

static void range_styles(tui_node_t *n, tui_paint_t *cx, const char *text, styles_t *out) {
    const json_t *decor = pt_term(n, "decor"), *range;
    bool term = json_is_arr(decor);
    json_arr_foreach(term ? decor : pt_prop(n, "decor"), i, range) {
        style_t st = {.from = pt_byte_at(text, json_get_int(range, "from", 0)), .to = pt_byte_at(text, json_get_int(range, "to", 0))};
        const char *tokens = json_get_str(range, "s"), *fg = term ? json_get_str(range, "fg") : NULL;
        style_pair(cx, tokens, &st.open, &st.close);
        st.hidden = tokens && !*pt_style(cx, tokens, "x");
        if (fg && *fg == '#') {
            char seq[32];
            st.open = pt_fmt(cx, "%s%s", st.open, tui_rgb_fg(tui_paint_theme(cx), (uint32_t)strtoul(fg + 1, NULL, 16), seq, sizeof seq));
            st.close = pt_fmt(cx, "%s\x1b[39m", st.close);
        }
        const char *href = term ? json_get_str(range, "href") : NULL;
        if (href && *href && tui_hyperlinks_enabled()) {
            sb_t link = SB_INIT;
            tui_hyperlink(&link, href, "");
            sb_truncate(&link, link.len - strlen(TUI_LINK_CLOSE));
            st.open = pt_fmt(cx, "%s%s", st.open, sb_cstr(&link));
            st.close = pt_fmt(cx, TUI_LINK_CLOSE "%s", st.close);
            sb_free(&link);
        }
        if (term) {
            st.whole = json_get_bool(range, "whole", false);
            st.label = json_get_str(range, "label");
        }
        vec_push(out, st);
    }
}

/* ---------- painting ---------- */

/* what one paint of a field knows */
typedef struct {
    const char *text;
    const styles_t *styles;
    const char *base_open, *base_close; /* the field's own text color */
    bool selection;
    size_t sel_from, sel_to;
    const char *caret_mid; /* the caret over a character: "block", "underline", "none" */
    size_t caret;
    const pt_row_t *row;
    bool has_caret, on_text; /* the caret is on this row, on one of its characters */
    size_t carry;            /* the character carrying an end-of-row caret without a cell of its own, SIZE_MAX: none */
} run_t;

typedef struct {
    const style_t *style;
    bool inverse, underline;
} look_t;

static const style_t *style_at(const run_t *r, size_t at) {
    for (size_t i = 0; i < r->styles->n; i++) {
        const style_t *s = &r->styles->v[i];
        if (at < s->from || at >= s->to) continue;
        /* a whole-only range cut by the row's end or by the caret inside it shows plain */
        if (s->whole && (s->from < r->row->start || s->to > r->row->text_end)) continue;
        if (s->whole && r->has_caret && r->caret >= s->from && r->caret < s->to) continue;
        return s;
    }
    return NULL;
}

static bool selected(const run_t *r, size_t at) { return r->selection && at >= r->sel_from && at < r->sel_to; }

static void open_look(sb_t *b, look_t l) {
    if (l.style) sb_append(b, l.style->open);
    if (l.inverse) sb_append(b, INVERSE_ON);
    if (l.underline) sb_append(b, UNDERLINE_ON);
}

static void close_look(sb_t *b, look_t l, const char *base) {
    if (l.underline) sb_append(b, UNDERLINE_OFF);
    if (l.inverse) sb_append(b, INVERSE_OFF);
    if (l.style) sb_appendf(b, "%s%s", l.style->close, base);
}

/* the characters [from, to) with styles, selection and caret; returns their cells */
static int paint_run(const run_t *r, size_t from, size_t to, sb_t *b) {
    int width = 0;
    look_t cur = {0};
    for (size_t i = from; i < to;) {
        size_t len = pt_cluster(r->text + i, to - i);
        bool on_caret = r->on_text && i <= r->caret && r->caret < i + len, sel = selected(r, i);
        look_t l = {style_at(r, i), sel || (on_caret && str_eq(r->caret_mid, "block")) || i == r->carry,
                    !sel && on_caret && str_eq(r->caret_mid, "underline")};
        if (!l.style || !l.style->hidden) {
            if (l.style != cur.style || l.inverse != cur.inverse || l.underline != cur.underline) {
                close_look(b, cur, r->base_open);
                open_look(b, l);
                cur = l;
            }
            if (r->text[i] == '\t') tui_sb_spaces(b, TUI_TAB_WIDTH);
            else sb_appendn(b, r->text + i, len);
            width += pt_cluster_width(r->text + i, len);
        }
        i += len;
    }
    close_look(b, cur, r->base_open);
    return width;
}

/* Labeled ranges drawn as their labels on a row: each one whole on it, the caret and selection outside. `grow`: the cells
 * the labels before the caret add. */
static int paint_row_text(const run_t *r, bool labels, sb_t *b, int *grow) {
    int width = 0;
    size_t at = r->row->start;
    *grow = 0;
    for (size_t i = 0; labels && i < r->styles->n; i++) {
        const style_t *s = &r->styles->v[i];
        if (!s->label || s->from >= s->to || s->from < at || s->to > r->row->text_end) continue;
        if (r->has_caret && r->caret >= s->from && r->caret < s->to) continue;
        if (r->selection && r->sel_from < s->to && r->sel_to > s->from) continue;
        width += paint_run(r, at, s->from, b);
        sb_appendf(b, "%s%s%s%s", s->open, s->label, s->close, r->base_open);
        int cells = tui_visible_width(s->label);
        width += cells;
        if (s->to <= r->caret)
            *grow += cells - pt_column_of(r->text, &(pt_row_t){s->from, s->to, s->to, 0, true}, s->to);
        at = s->to;
    }
    return width + paint_run(r, at, r->row->text_end, b);
}

static size_t last_cluster(const char *text, const pt_row_t *row) {
    size_t last = SIZE_MAX;
    for (size_t i = row->start; i < row->text_end; i += pt_cluster(text + i, row->text_end - i)) last = i;
    return last;
}

static void paint_field(tui_node_t *n, tui_paint_t *cx, tui_block_t *out, bool wrap) {
    const char *text = pt_field_text(n), *prompt = pt_text(cx, pt_prop(n, "prompt"));
    size_t len = strlen(text), caret = pt_field_caret(n);
    const tui_theme_t *th = tui_paint_theme(cx);
    bool focused = tui_paint_focused(cx, n), editable = !pt_flag(n, "readonly");
    int prompt_width = MIN(tui_visible_width(prompt), MAX(0, tui_paint_width(cx) - 1));
    const json_t *overflow_fact = pt_term(n, "caretOverflow"), *sel = pt_term(n, "selection");
    int overflow = json_is_num(overflow_fact) ? MAX(0, (int)overflow_fact->u.num.d) : 0;
    int room = MAX(1, tui_paint_width(cx) - prompt_width), wrap_width = wrap ? MAX(1, room - overflow) : INT_MAX;
    const pt_rows_t *rows = pt_field_rows(n, wrap_width);
    size_t caret_row = pt_row_of(rows, caret);

    char seq[32];
    styles_t styles = {0};
    range_styles(n, cx, text, &styles);
    run_t r = {.text = text, .styles = &styles, .caret = caret, .base_close = "\x1b[39m", .carry = SIZE_MAX};
    /* the text color, the theme's contrast color where it leaves it to the terminal */
    r.base_open = th->rgb[TUI_TC_TEXT] >= 0 ? tui_fg_seq(th, TUI_TC_TEXT) : tui_rgb_fg(th, tui_theme_rgb(th, TUI_TC_TEXT), seq, sizeof seq);
    int64_t anchor = pt_field_anchor(n);
    if (anchor < 0 && json_is_num(pt_prop(n, "anchor"))) anchor = (int64_t)pt_byte_at(text, json_get_int(tui_node_props(n), "anchor", 0));
    if (json_is_obj(sel)) {
        r.selection = true;
        r.sel_from = pt_byte_at(text, json_get_int(sel, "from", 0));
        r.sel_to = pt_byte_at(text, json_get_int(sel, "to", 0));
    } else if (!sel && anchor >= 0 && (size_t)anchor != caret) {
        r.selection = true;
        r.sel_from = MIN((size_t)anchor, caret);
        r.sel_to = MAX((size_t)anchor, caret);
    }
    const char *caret_end = json_sv(pt_term(n, "caretEnd")), *caret_glyph = json_sv(pt_term(n, "caretGlyph"));
    r.caret_mid = json_sv(pt_term(n, "caret"));
    if (!r.caret_mid) r.caret_mid = "block";
    if (!caret_end) caret_end = "bar";
    if (!editable) r.caret_mid = caret_end = "none";

    /* the visible window: every row, or `maxLines`/the fixed height around the caret */
    int limit = INT_MAX, height = tui_paint_height(cx);
    const json_t *max_lines = pt_prop(n, "maxLines");
    if (json_is_num(max_lines)) limit = (int)MAX(0, json_d2i(max_lines->u.num.d));
    if (height >= 0) limit = MIN(limit, height);
    size_t top = 0, bottom = rows->n;
    if (rows->n > (size_t)limit) {
        top = MIN((size_t)MAX(0, pt_state(n)->scroll), rows->n - (size_t)limit);
        if (caret_row < top) top = caret_row;
        else if (caret_row >= top + (size_t)limit) top = caret_row + 1 - (size_t)limit;
        bottom = top + (size_t)limit;
    }
    const json_t *placeholder = NULL;
    if (!len) placeholder = pt_term(n, "placeholder") ? pt_term(n, "placeholder") : pt_prop(n, "placeholder");
    const char *hint = pt_text(cx, placeholder), *ghost = pt_str(n, "ghost");

    for (size_t i = top; i < bottom; i++) {
        const pt_row_t *row = &rows->v[i];
        sb_t b = SB_INIT;
        int grow;
        r.row = row;
        r.has_caret = i == caret_row;
        r.on_text = r.has_caret && caret < row->text_end;
        r.carry = SIZE_MAX;
        bool at_end = r.has_caret && !r.on_text, labels = true;
        if (prompt_width) sb_append(&b, i == 0 ? pt_cut(cx, prompt, prompt_width, "") : pt_spaces(cx, prompt_width));
        sb_append(&b, r.base_open);
        size_t body = b.len;
        int width = paint_row_text(&r, true, &b, &grow);
        /* a label the row has no room for, the end-of-row caret included, shows the range's own characters */
        if (wrap && (width > wrap_width || (at_end && width + 1 > room))) {
            sb_truncate(&b, body);
            labels = false;
            width = paint_row_text(&r, false, &b, &grow);
        }
        /* the newline ending a selected line shows as one inverse blank */
        if (row->last && selected(&r, row->end) && row->end < len) {
            sb_append(&b, INVERSE_ON " " INVERSE_OFF);
            width++;
        }
        if (at_end && strcmp(caret_end, "none") && !selected(&r, row->end)) {
            if (!strcmp(caret_end, "block")) {
                sb_append(&b, INVERSE_ON " " INVERSE_OFF);
                width++;
            } else if (width + 1 <= room || !wrap) {
                sb_append(&b, caret_glyph ? caret_glyph : BAR);
                width++;
            } else { /* no cell left for the bar: the last character carries the caret */
                r.carry = last_cluster(text, row);
                sb_truncate(&b, body);
                width = paint_row_text(&r, labels, &b, &grow);
            }
        }
        if (r.has_caret && caret >= row->text_end && i + 1 == rows->n) {
            if (*hint) {
                int field_width = MIN(wrap_width, MAX(1, room - overflow)), gap = field_width - width - tui_visible_width(hint);
                if (gap >= 1) sb_appendf(&b, "%*s%s%s", gap, "", hint, r.base_open);
            } else if (ghost && *ghost) {
                const char *cut = pt_cut(cx, ghost, MAX(0, wrap_width - width), "");
                if (*cut) sb_appendf(&b, "%s%s", pt_style(cx, "dim", cut), r.base_open);
            }
        }
        sb_append(&b, r.base_close);
        strvec_push_own(&out->rows, sb_detach(&b));
        /* a caret glyph stands in for the hardware cursor */
        if (r.has_caret && focused && !caret_glyph) {
            out->cursor_row = (int)(i - top);
            out->cursor_col = prompt_width + pt_column_of(text, row, caret) + (labels ? grow : 0);
        }
    }
    vec_free(&styles);
}

static void paint_editor(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) { paint_field(n, cx, out, true); }

static void paint_input(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    paint_field(n, cx, out, false);
    if (!out->rows.n || tui_visible_width(out->rows.v[0]) <= width) return;
    /* the columns around the caret, one cell right of it kept for an end-of-text bar */
    int caret = pt_column_of(pt_field_text(n), &pt_field_rows(n, 0)->v[0], pt_field_caret(n)), start = MAX(0, caret + 1 - width);
    char *row = tui_slice_cols(out->rows.v[0], start, width);
    strvec_free(&out->rows);
    strvec_push_own(&out->rows, row);
    if (out->cursor_row >= 0) out->cursor_col -= start;
}

void pt_editor_init(void) {
    tui_painter_define("editor", paint_editor);
    tui_painter_define("input", paint_input);
}
