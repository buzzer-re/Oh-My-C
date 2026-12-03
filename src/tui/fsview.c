/* fsview.c - the fullscreen transcript pointer and find bar (see fsview.h). A selection endpoint is a document row with
 * that row's text when it was made: a row whose text changed under it (a reflow, a removed block) drops the selection,
 * as omp's node-anchored spans do. */
#include "tui/fsview.h"
#include "tui/ansi.h"
#include "tui/theme.h"
#include "tui/color.h"

#include <ctype.h>
#include <math.h>

/* ---------- cells (transcript-cells.ts) ---------- */

typedef struct {
    size_t start, end; /* byte offsets in the plain text */
    int col, width;
} cell_t;

typedef struct {
    char *text;
    VEC(cell_t) cells;
} tline_t;

static bool is_image_row(const char *row) {
    return strstr(row, "\xf4\x8e\xbb\xae") || strstr(row, "\x1b]1337;") || strstr(row, "\x1bP") || strstr(row, "\x1b_G");
}

static void tline_free(tline_t *l) {
    free(l->text);
    vec_free(&l->cells);
}

/* the window's row width: painted rows are padded to it (omc's renderer leaves the padding out of the row); an empty
 * row stands for omp's separator rows between blocks, which have no cells */
static int g_pad;

static int pad_of(const char *row) { return row && *row ? g_pad : 0; }

/* transcriptLine: the row's visible text and its cells */
static tline_t tline_of(const char *row) {
    tline_t l = {0};
    if (!row || is_image_row(row)) {
        l.text = xstrdup("");
        return l;
    }
    char *raw = tui_strip_ansi(row);
    int rw = tui_visible_width(raw), pad = pad_of(row);
    char *plain = rw < pad ? xasprintf("%s%*s", raw, pad - rw, "") : xstrdup(raw);
    free(raw);
    size_t n = strlen(plain);
    int col = 0;
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        int k = utf8_decode(plain + i, n - i, &cp);
        int w = tui_cp_width_at(cp, plain + i + k, n - i - (size_t)k);
        if (w <= 0 && l.cells.n) l.cells.v[l.cells.n - 1].end = i + (size_t)k; /* combining marks join their base */
        else {
            cell_t c = {i, i + (size_t)k, col, w < 0 ? 0 : w};
            vec_push(&l.cells, c);
            col += c.width;
        }
        i += (size_t)k;
    }
    l.text = plain;
    return l;
}

/* plainTranscriptText */
static char *plain_of(const char *row) {
    if (!row || is_image_row(row)) return xstrdup("");
    char *raw = tui_strip_ansi(row);
    int rw = tui_visible_width(raw), pad = pad_of(row);
    if (rw >= pad) return raw;
    char *p = xasprintf("%s%*s", raw, pad - rw, "");
    free(raw);
    return p;
}

static int tline_width(const tline_t *l) {
    return l->cells.n ? l->cells.v[l->cells.n - 1].col + l->cells.v[l->cells.n - 1].width : 0;
}

/* styleTranscriptCells: every grapheme intersecting [start, end) wrapped in open/close, the row's own SGR kept (the
 * attribute `attr` reopened after a close while the row itself has it on) */
static char *style_cells(const char *row0, int start, int end, const char *open, const char *close, int attr) {
    if (end <= start) return xstrdup(row0);
    int rw = tui_visible_width(row0), pad = MIN(end, pad_of(row0));
    char *row = rw < pad ? xasprintf("%s%*s", row0, pad - rw, "") : xstrdup(row0);
    sb_t b = SB_INIT;
    size_t n = strlen(row);
    int col = 0;
    bool in = false, own = false;
    for (size_t i = 0; i < n;) {
        if (row[i] == '\x1b') {
            size_t l = tui_esc_len(row + i, n - i);
            if (!l) l = 1;
            sb_appendn(&b, row + i, l);
            if (l >= 3 && row[i + 1] == '[' && row[i + l - 1] == 'm') { /* SGR: track the row's own attribute */
                char *params = xstrndup(row + i + 2, l - 3);
                if (!*params) own = false;
                strvec_t ps = str_split(params, ";");
                for (size_t p = 0; p < ps.n; p++) {
                    int v = atoi(ps.v[p]);
                    if (!*ps.v[p] || v == 0) own = false;
                    else if (v == attr) own = true;
                    else if (v == attr + 20) own = false;
                }
                strvec_free(&ps);
                free(params);
                if (in) sb_append(&b, open); /* a reset inside the run must not end it */
            }
            i += l;
            continue;
        }
        uint32_t cp;
        int k = utf8_decode(row + i, n - i, &cp);
        int w = tui_cp_width_at(cp, row + i + k, n - i - (size_t)k);
        if (w < 0) w = 0;
        bool hit = w > 0 ? col + w > start && col < end : in;
        if (hit && !in) sb_append(&b, open), in = true;
        else if (!hit && in) {
            sb_append(&b, close);
            if (own) sb_append(&b, open);
            in = false;
        }
        sb_appendn(&b, row + i, (size_t)k);
        col += w;
        i += (size_t)k;
    }
    if (in) {
        sb_append(&b, close);
        if (own) sb_append(&b, open);
    }
    free(row);
    return sb_detach(&b);
}

/* ---------- words (wordAt: Intl word segments joined by iTerm's path joiners) ---------- */

static bool word_char(uint32_t cp) { return cp >= 0x80 || isalnum((int)cp) || cp == '_'; }

static void word_at(const char *text, size_t offset, size_t *ws, size_t *we) {
    static const char *const JOIN = "/-+\\~_.";
    size_t n = strlen(text), start = 0, end = 0;
    bool prev_word = false, prev_join = false;
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        int k = utf8_decode(text + i, n - i, &cp);
        size_t seg = (size_t)k;
        bool wordlike = word_char(cp);
        if (wordlike) { /* a run of word characters is one segment */
            while (i + seg < n) {
                uint32_t c2;
                int k2 = utf8_decode(text + i + seg, n - i - seg, &c2);
                if (!word_char(c2) || c2 == '_') {
                    if (c2 == '_') { /* ICU keeps `_` inside a word */
                        seg += (size_t)k2;
                        continue;
                    }
                    break;
                }
                seg += (size_t)k2;
            }
        }
        bool joiner = seg == 1 && strchr(JOIN, text[i]) && !wordlike;
        bool word = wordlike || joiner;
        if (!(prev_word && word && (prev_join || joiner))) {
            if (end > offset) break;
            start = i;
        }
        end = i + seg;
        prev_word = word;
        prev_join = joiner;
        i += seg;
    }
    *ws = start;
    *we = end;
}

/* ---------- pointer (transcript-pointer.ts) ---------- */

typedef struct {
    bool set;
    int row; /* document row */
    char *text;
    int start, end;
} span_t;

enum { UNIT_CELL, UNIT_WORD, UNIT_ROW };

typedef VEC(size_t) sizes_t;

typedef struct {
    int first, last;
    size_t col;
} smatch_t;

typedef struct {
    int row;
    size_t from, to;
    int match;
} smark_t;

typedef struct {
    bool open;
    char *text; /* the field */
    size_t cursor;
    char *query;
    char *corpus; /* rows joined by '\n' */
    sizes_t row_start;
    sizes_t row_len;
    size_t rows;
    VEC(smatch_t) matches;
    /* per row marks: [row] -> list of {from, to, match} (bytes in the row's plain text) */
    VEC(smark_t) marks;
    int selected;
    int step;
    int room;
    bool browsing;
    int saved_top;
    int bar_row, prev_col, next_col;
    bool indexed;
} search_t;

struct tui_fsview {
    tui_fsview_host_t h;
    /* the window */
    const strvec_t *doc;
    int total, top, rows, content, width;
    bool scrollbar, anchored, have_view;
    /* selection */
    span_t origin, focus;
    int unit;
    bool active, pressed;
    int press_row, press_col;
    span_t click;
    int64_t click_time;
    int click_count;
    int grab; /* -1 none */
    int thumb_row;
    int pref_col; /* -1 none */
    bool edge;
    int edge_row, edge_col;
    int timer;
    search_t s;
};

static void span_clear(span_t *s) {
    free(s->text);
    memset(s, 0, sizeof *s);
}

static void span_copy(span_t *d, const span_t *s) {
    span_clear(d);
    *d = *s;
    d->text = s->text ? xstrdup(s->text) : NULL;
}

tui_fsview_t *fsv_new(const tui_fsview_host_t *host) {
    tui_fsview_t *v = xcalloc(1, sizeof *v);
    v->h = *host;
    v->grab = -1;
    v->pref_col = -1;
    v->s.selected = -1;
    v->s.saved_top = -1;
    return v;
}

static void stop_edge(tui_fsview_t *v) {
    if (v->timer && v->h.remove_timer) v->h.remove_timer(v->h.ud, v->timer);
    v->timer = 0;
    v->edge = false;
}

void fsv_reset(tui_fsview_t *v) {
    stop_edge(v);
    span_clear(&v->origin);
    span_clear(&v->focus);
    span_clear(&v->click);
    v->pressed = false;
    v->grab = -1;
    v->active = false;
    v->pref_col = -1;
}

static void search_clear(search_t *s) {
    free(s->text), free(s->query), free(s->corpus);
    vec_free(&s->row_start);
    vec_free(&s->row_len);
    vec_free(&s->matches);
    vec_free(&s->marks);
    memset(s, 0, sizeof *s);
    s->selected = -1;
    s->saved_top = -1;
}

void fsv_free(tui_fsview_t *v) {
    if (!v) return;
    fsv_reset(v);
    search_clear(&v->s);
    free(v);
}

static const char *doc_row(const tui_fsview_t *v, int r) {
    return v->doc && r >= 0 && r < v->total && (size_t)r < v->doc->n ? v->doc->v[r] : "";
}

/* spanAt: the span under the pointer at the unit */
static bool span_at(tui_fsview_t *v, int prow, int pcol, int unit, span_t *out) {
    memset(out, 0, sizeof *out);
    if (v->content <= 0) return false;
    int row = v->top + MAX(0, MIN(v->content - 1, prow));
    if (row >= v->total) return false;
    tline_t l = tline_of(doc_row(v, row));
    int width = tline_width(&l);
    int col = MAX(0, MIN(v->width - 1, pcol));
    const cell_t *hit = NULL;
    for (size_t i = 0; i < l.cells.n && !hit; i++)
        if (l.cells.v[i].col + l.cells.v[i].width > col) hit = &l.cells.v[i];
    int start = hit ? hit->col : width, end = hit ? hit->col + hit->width : width;
    if (unit == UNIT_ROW) start = 0, end = width;
    else if (unit == UNIT_WORD && hit) {
        size_t a, z;
        word_at(l.text, hit->start, &a, &z);
        const cell_t *left = NULL, *right = NULL;
        for (size_t i = 0; i < l.cells.n && !left; i++)
            if (l.cells.v[i].end > a) left = &l.cells.v[i];
        for (size_t i = l.cells.n; i > 0 && !right; i--)
            if (l.cells.v[i - 1].start < z) right = &l.cells.v[i - 1];
        if (left && right) start = left->col, end = right->col + right->width;
    }
    out->set = true;
    out->row = row;
    out->text = l.text;
    l.text = NULL;
    out->start = start;
    out->end = end;
    tline_free(&l);
    return true;
}

static bool same_span(const span_t *a, const span_t *b) {
    return a->set && b->set && a->row == b->row && a->start == b->start && a->end == b->end && str_eq(a->text, b->text);
}

/* resolve: the endpoint's row while its text still leads the row */
static int resolve(const tui_fsview_t *v, const span_t *s) {
    if (!s->set || s->row < 0 || s->row >= v->total) return -1;
    char *p = plain_of(doc_row(v, s->row));
    bool ok = str_starts(p, s->text ? s->text : "");
    free(p);
    return ok ? s->row : -1;
}

typedef struct {
    int first, start, last, end;
} bounds_t;

static bool bounds(tui_fsview_t *v, bounds_t *b) {
    if (!v->have_view || !v->origin.set || !v->focus.set) return false;
    int a = resolve(v, &v->origin), z = resolve(v, &v->focus);
    if (a < 0 || z < 0) {
        fsv_reset(v);
        return false;
    }
    if (!v->active) return false;
    if (a < z || (a == z && v->origin.start <= v->focus.start)) *b = (bounds_t){a, v->origin.start, z, v->focus.end};
    else *b = (bounds_t){z, v->focus.start, a, v->origin.end};
    return b->first != b->last || b->start < b->end;
}

static void thumb(const tui_fsview_t *v, int *start, int *size, int *travel, int *max) {
    *max = v->total - v->rows;
    *size = MAX(1, MIN(v->rows - 1, (int)lround((double)v->rows * v->rows / MAX(1, v->total))));
    *travel = v->rows - *size;
    *start = *max > 0 ? (int)lround((double)v->top / *max * *travel) : 0;
}

void fsv_window(tui_fsview_t *v, const strvec_t *doc, int total, int top, int rows, int content, int width, bool scrollbar,
                bool anchored) {
    if (v->have_view && v->width != width) fsv_reset(v);
    bool moved = v->top != top;
    v->doc = doc;
    v->total = total;
    v->top = top;
    v->rows = rows;
    v->content = content;
    v->width = width;
    v->scrollbar = scrollbar;
    v->anchored = anchored;
    v->have_view = true;
    g_pad = width;
    if (!scrollbar) v->grab = -1;
    if (v->edge && moved && v->pressed) { /* the drag keeps extending while the window scrolls under it */
        span_t t;
        if (span_at(v, v->edge_row, v->edge_col, v->unit, &t)) {
            span_clear(&v->focus);
            v->focus = t;
            v->active = v->unit != UNIT_CELL || !same_span(&v->origin, &t) || v->edge_col != v->press_col;
        }
    }
}

static char *glyph(int slot, const char *g) { return tui_fgs(NULL, (tui_tc_t)slot, g); }

void fsv_paint(tui_fsview_t *v, strvec_t *window) {
    bounds_t b;
    if (bounds(v, &b))
        for (int row = MAX(b.first, v->top); row <= MIN(b.last, v->top + v->content - 1); row++) {
            int y = row - v->top;
            if (y < 0 || (size_t)y >= window->n) continue;
            char *s = style_cells(window->v[y], row == b.first ? b.start : 0, row == b.last ? b.end : v->width, "\x1b[7m",
                                  "\x1b[27m", 7);
            free(window->v[y]);
            window->v[y] = s;
        }
    if (!v->scrollbar) return;
    int start, size, travel, max;
    thumb(v, &start, &size, &travel, &max);
    char *track = glyph(TUI_TC_DIM, "\xe2\x94\x82");
    char *handle = v->grab < 0 ? glyph(TUI_TC_MUTED, "\xe2\x94\x83") : glyph(TUI_TC_ACCENT, "\xe2\x96\x88");
    for (int y = 0; y < v->rows && (size_t)y < window->n; y++) {
        char *row = tui_truncate_to_width(window->v[y], v->width, "");
        sb_t sb = SB_INIT;
        sb_append(&sb, row);
        tui_sb_spaces(&sb, v->width - tui_visible_width(row));
        sb_append(&sb, "\x1b[0m");
        sb_append(&sb, y >= start && y < start + size ? handle : track);
        free(row);
        free(window->v[y]);
        window->v[y] = sb_detach(&sb);
    }
    free(track), free(handle);
}

bool fsv_blur(tui_fsview_t *v) {
    bool changed = (v->pressed && v->active) || v->grab >= 0;
    if (v->pressed || v->grab >= 0) fsv_reset(v);
    span_clear(&v->click);
    return changed;
}

bool fsv_copy(tui_fsview_t *v) {
    bounds_t b;
    if (!v->active || !v->h.copy || !bounds(v, &b)) return false;
    sb_t out = SB_INIT;
    for (int row = b.first; row <= b.last; row++) {
        const char *raw = doc_row(v, row);
        char *piece;
        if (row != b.first && row != b.last) piece = plain_of(raw);
        else {
            tline_t l = tline_of(raw);
            size_t left = 0, right = strlen(l.text);
            if (row == b.first) {
                left = right;
                for (size_t i = 0; i < l.cells.n; i++)
                    if (l.cells.v[i].col + l.cells.v[i].width > b.start) {
                        left = l.cells.v[i].start;
                        break;
                    }
            }
            if (row == b.last) {
                right = 0;
                for (size_t i = l.cells.n; i > 0; i--)
                    if (l.cells.v[i - 1].col < b.end) {
                        right = l.cells.v[i - 1].end;
                        break;
                    }
            }
            piece = right > left ? xstrndup(l.text + left, right - left) : xstrdup("");
            tline_free(&l);
        }
        size_t pl = strlen(piece);
        while (pl && isspace((unsigned char)piece[pl - 1])) piece[--pl] = 0;
        if (row > b.first) sb_putc(&out, '\n');
        sb_append(&out, piece);
        free(piece);
    }
    bool ok = out.len > 0;
    if (ok) v->h.copy(v->h.ud, sb_cstr(&out));
    sb_free(&out);
    return ok;
}

bool fsv_adjust(tui_fsview_t *v, int motion) {
    bounds_t b;
    if (!v->active || v->s.open || !bounds(v, &b)) return false;
    if (motion == FSV_CLEAR) {
        fsv_reset(v);
        if (v->h.render) v->h.render(v->h.ud);
        return true;
    }
    stop_edge(v);
    v->pressed = false;
    span_clear(&v->click);
    int a = resolve(v, &v->origin), row = resolve(v, &v->focus);
    bool reversed = row < a || (row == a && v->focus.start < v->origin.start);
    int anchor = reversed ? v->origin.end : v->origin.start;
    int caret = reversed ? v->focus.start : v->focus.end;
    tline_t l = tline_of(doc_row(v, row));
    int end = tline_width(&l);
    if (motion == FSV_UP || motion == FSV_DOWN) {
        if (v->pref_col < 0) v->pref_col = caret;
        int next = MIN(v->total - 1, MAX(0, row + (motion == FSV_UP ? -1 : 1)));
        if (next == row) {
            tline_free(&l);
            return true;
        }
        row = next;
        tline_free(&l);
        l = tline_of(doc_row(v, row));
        int last = tline_width(&l);
        caret = last;
        for (size_t i = 0; i < l.cells.n; i++)
            if (l.cells.v[i].col + l.cells.v[i].width > v->pref_col) {
                caret = l.cells.v[i].col;
                break;
            }
    } else {
        v->pref_col = -1;
        if (motion == FSV_LINE_START) caret = 0;
        else if (motion == FSV_LINE_END) caret = end;
        else if (motion == FSV_LEFT) {
            if (caret > 0) {
                int c = 0;
                for (size_t i = l.cells.n; i > 0; i--)
                    if (l.cells.v[i - 1].col < caret) {
                        c = l.cells.v[i - 1].col;
                        break;
                    }
                caret = c;
            } else if (row > 0) {
                tline_free(&l);
                l = tline_of(doc_row(v, --row));
                caret = tline_width(&l);
            }
        } else if (caret < end) {
            for (size_t i = 0; i < l.cells.n; i++)
                if (l.cells.v[i].col + l.cells.v[i].width > caret) {
                    caret = l.cells.v[i].col + l.cells.v[i].width;
                    break;
                }
        } else if (row + 1 < v->total) {
            tline_free(&l);
            l = tline_of(doc_row(v, ++row));
            caret = 0;
        }
    }
    v->origin.start = v->origin.end = anchor;
    span_clear(&v->focus);
    v->focus = (span_t){true, row, l.text, caret, caret};
    l.text = NULL;
    tline_free(&l);
    v->active = row != a || anchor != caret;
    if (row < v->top && v->h.scroll_to) v->h.scroll_to(v->h.ud, row);
    else if (row >= v->top + v->content && v->h.scroll_to) v->h.scroll_to(v->h.ud, MIN(v->total - v->rows, MAX(0, row - v->rows + 2)));
    if (v->h.render) v->h.render(v->h.ud);
    return true;
}

static void extend(tui_fsview_t *v, int prow, int pcol) {
    if (!v->have_view || !v->pressed) return;
    span_t t;
    if (!span_at(v, prow, pcol, v->unit, &t)) return;
    span_clear(&v->focus);
    v->focus = t;
    v->active = v->unit != UNIT_CELL || !same_span(&v->origin, &t) || pcol != v->press_col;
}

static void edge_tick(void *arg) {
    tui_fsview_t *v = arg;
    if (!v->edge || !v->have_view) {
        fsv_blur(v);
        return;
    }
    int next = v->top + (v->edge_row <= 0 ? -1 : 1);
    if (next < 0 || next > v->total - v->rows) stop_edge(v);
    else if (v->h.scroll_to) v->h.scroll_to(v->h.ud, next);
}

static void auto_scroll(tui_fsview_t *v, int prow, int pcol) {
    if (!v->content || (prow > 0 && prow < v->content - 1)) {
        stop_edge(v);
        return;
    }
    v->edge = true;
    v->edge_row = prow;
    v->edge_col = pcol;
    if (!v->timer && v->h.add_timer) v->timer = v->h.add_timer(v->h.ud, 50, edge_tick, v);
}

static void scroll_thumb(tui_fsview_t *v, int row) {
    int start, size, travel, max;
    thumb(v, &start, &size, &travel, &max);
    if (travel > 0 && v->h.scroll_to)
        v->h.scroll_to(v->h.ud, (int)lround((double)MIN(travel, MAX(0, row - v->grab)) * max / travel));
}

bool fsv_mouse(tui_fsview_t *v, int b, int col, int row, bool release, bool available) {
    if (!v->have_view) return false;
    int btn = b & 3, mods = b & (4 | 8 | 16);
    bool motion = b & 32, wheel = b & 64;
    bool left = !wheel && btn == 0, none = !wheel && btn == 3;
    bool press = !release && !motion;
    /* capture: an ongoing press or thumb grab takes the report first */
    if (v->pressed || v->grab >= 0) {
        if (press && !wheel) fsv_reset(v); /* a new press without a release supersedes the gesture */
        else if ((left || none) && !press) {
            if (motion && none) fsv_blur(v); /* all-motion report after a lost release */
            else if (v->grab >= 0) {
                if (row != v->thumb_row) {
                    v->thumb_row = row;
                    scroll_thumb(v, row);
                }
                if (release) v->grab = -1;
                if (v->h.render) v->h.render(v->h.ud);
                return true;
            } else {
                extend(v, row, col);
                if (release) {
                    stop_edge(v);
                    v->pressed = false;
                    if (!v->h.copy_on_select || v->h.copy_on_select(v->h.ud)) fsv_copy(v);
                } else {
                    span_clear(&v->click);
                    auto_scroll(v, row, col);
                }
                if (v->h.render) v->h.render(v->h.ud);
                return true;
            }
        }
    }
    if (!available || release || motion) return false;
    if (wheel) { /* 64 up, 65 down */
        int dir = btn & 1 ? 1 : -1;
        int lines = v->h.wheel_lines ? v->h.wheel_lines(v->h.ud, dir) : 1;
        if (v->h.scroll) v->h.scroll(v->h.ud, dir * lines * (mods & 8 ? 5 : 1));
        return true;
    }
    if (!left || mods) return false;
    if (v->scrollbar && col == v->width && row >= 0 && row < v->rows) {
        fsv_reset(v);
        int start, size, travel, max;
        thumb(v, &start, &size, &travel, &max);
        bool grabbed = row >= start && row < start + size;
        v->grab = grabbed ? row - start : size / 2;
        v->thumb_row = row;
        if (!grabbed) scroll_thumb(v, row);
        if (v->h.render) v->h.render(v->h.ud);
        return true;
    }
    /* the indicator jumps to the live tail */
    if (!v->scrollbar && v->rows > 1 && v->anchored && v->top + v->rows < v->total && row == v->rows - 1) {
        fsv_reset(v);
        if (v->h.scroll_to) v->h.scroll_to(v->h.ud, v->total - v->rows);
        return true;
    }
    if (row < 0 || row >= v->content || col < 0 || col >= v->width) {
        bool had = v->active || v->origin.set;
        fsv_reset(v);
        if (had && v->h.render) v->h.render(v->h.ud);
        return row < v->rows; /* a press in the window is the transcript's, below it the dock's */
    }
    v->pref_col = -1;
    span_t word;
    if (!span_at(v, row, col, UNIT_WORD, &word)) return true;
    int64_t now = mono_ms();
    int count = v->click.set && now - v->click_time <= 500 && same_span(&v->click, &word) ? (v->click_count % 3) + 1 : 1;
    span_clear(&v->click);
    v->click = word;
    v->click_time = now;
    v->click_count = count;
    v->unit = count == 2 ? UNIT_WORD : count == 3 ? UNIT_ROW : UNIT_CELL;
    span_t o = {0};
    if (v->unit == UNIT_WORD) span_copy(&o, &word);
    else span_at(v, row, col, v->unit, &o);
    span_copy(&v->origin, &o);
    span_copy(&v->focus, &o);
    span_clear(&o);
    v->pressed = true;
    v->press_row = row;
    v->press_col = col;
    v->active = count > 1;
    if (v->h.render) v->h.render(v->h.ud);
    return true;
}

/* ---------- search (transcript-search.ts) ---------- */

bool fsv_search_open(const tui_fsview_t *v) { return v->s.open; }

void fsv_search_begin(tui_fsview_t *v, int saved_top) {
    if (v->s.open) return;
    fsv_reset(v);
    search_clear(&v->s);
    v->s.open = true;
    v->s.text = xstrdup("");
    v->s.query = xstrdup("");
    v->s.saved_top = saved_top;
    if (v->h.render) v->h.render(v->h.ud);
}

void fsv_search_browse(tui_fsview_t *v) { v->s.browsing = true; }

static void close_search(tui_fsview_t *v, bool accept, int *top) {
    search_t *s = &v->s;
    int anchor = s->saved_top;
    if (accept && s->selected >= 0 && (size_t)s->selected < s->matches.n) anchor = s->matches.v[s->selected].first;
    *top = anchor;
    search_clear(s);
}

static size_t prev_cp(const char *s, size_t i) {
    if (!i) return 0;
    i--;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--;
    return i;
}

static size_t next_cp(const char *s, size_t i) {
    size_t n = strlen(s);
    if (i >= n) return n;
    i++;
    while (i < n && ((unsigned char)s[i] & 0xC0) == 0x80) i++;
    return i;
}

/* the input widget's editing keys for the one-line field */
static void field_key(search_t *s, const tui_key_t *k) {
    const char *txt = tui_key_text(k);
    size_t n = strlen(s->text);
    if (k->kind == TUI_KEY_PASTE || (k->kind == TUI_KEY_CHAR && txt && *txt)) {
        const char *in = k->kind == TUI_KEY_PASTE ? (k->text ? k->text : "") : txt;
        sb_t ins = SB_INIT; /* singleLine(stripControl(...)) */
        for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
            if (*p == '\n' || *p == '\r' || *p == '\t') sb_putc(&ins, ' ');
            else if (*p >= 0x20 && *p != 0x7f) sb_putc(&ins, (char)*p);
        }
        char *t = xasprintf("%.*s%s%s", (int)s->cursor, s->text, sb_cstr(&ins), s->text + s->cursor);
        s->cursor += ins.len;
        sb_free(&ins);
        free(s->text);
        s->text = t;
    } else if (tui_kb(k, "tui.editor.deleteCharBackward") && s->cursor > 0) {
        size_t p = prev_cp(s->text, s->cursor);
        memmove(s->text + p, s->text + s->cursor, n - s->cursor + 1);
        s->cursor = p;
    } else if (tui_kb(k, "tui.editor.deleteCharForward") && s->cursor < n) {
        size_t q = next_cp(s->text, s->cursor);
        memmove(s->text + s->cursor, s->text + q, n - q + 1);
    } else if (tui_kb(k, "tui.editor.cursorLeft")) s->cursor = prev_cp(s->text, s->cursor);
    else if (tui_kb(k, "tui.editor.cursorRight")) s->cursor = next_cp(s->text, s->cursor);
    else if (tui_kb(k, "tui.editor.cursorLineStart")) s->cursor = 0;
    else if (tui_kb(k, "tui.editor.cursorLineEnd")) s->cursor = n;
    else if (tui_kb(k, "tui.editor.deleteToLineStart")) {
        memmove(s->text, s->text + s->cursor, n - s->cursor + 1);
        s->cursor = 0;
    } else if (tui_kb(k, "tui.editor.deleteToLineEnd"))
        s->text[s->cursor] = 0;
    else if (tui_kb(k, "tui.editor.deleteWordBackward")) {
        size_t p = s->cursor;
        while (p > 0 && s->text[p - 1] == ' ') p--;
        while (p > 0 && s->text[p - 1] != ' ') p--;
        memmove(s->text + p, s->text + s->cursor, n - s->cursor + 1);
        s->cursor = p;
    }
}

int fsv_search_key(tui_fsview_t *v, const tui_key_t *k, int *top) {
    search_t *s = &v->s;
    if (!s->open) return 0;
    if (k->kind == TUI_KEY_MOUSE) {
        int b, x, y;
        char fin = 0;
        if (k->text && sscanf(k->text, "\x1b[<%d;%d;%d%c", &b, &x, &y, &fin) == 4) {
            int row = y - 1, col = x - 1;
            if ((b & 64) && row < s->room) { /* the wheel browses the window */
                fsv_search_browse(v);
                fsv_mouse(v, b, col, row, fin == 'm', true);
                return 1;
            }
            if (row == s->bar_row && fin == 'M' && b == 0) {
                if (col == s->prev_col) s->step--;
                if (col == s->next_col) s->step++;
            }
        }
        if (v->h.render) v->h.render(v->h.ud);
        return 1;
    }
    if (k->kind == TUI_KEY_FOCUS_IN || k->kind == TUI_KEY_FOCUS_OUT || k->kind == TUI_KEY_RESPONSE) return 0;
    if (tui_key_matches(k, "pageup") || tui_key_matches(k, "pagedown")) {
        fsv_search_browse(v);
        if (v->h.scroll) v->h.scroll(v->h.ud, (tui_key_matches(k, "pageup") ? -1 : 1) * MAX(1, s->room - 1));
        return 1;
    }
    if (tui_kb(k, "tui.select.cancel") || tui_key_matches(k, "ctrl+c")) {
        close_search(v, false, top);
        if (v->h.render) v->h.render(v->h.ud);
        return 2;
    }
    if (tui_key_matches(k, "ctrl+enter")) {
        close_search(v, true, top);
        if (v->h.render) v->h.render(v->h.ud);
        return 2;
    }
    if (tui_key_matches(k, "shift+enter") || tui_key_matches(k, "ctrl+shift+g") || tui_kb(k, "tui.select.up")) s->step--;
    else if (tui_kb(k, "tui.select.confirm") || tui_kb(k, "tui.select.down") || tui_key_matches(k, "ctrl+g")) s->step++;
    else field_key(s, k);
    if (v->h.render) v->h.render(v->h.ud);
    return 1;
}

/* flattenLine: whitespace runs as one space, trimmed */
static char *flatten_line(const char *s) {
    sb_t b = SB_INIT;
    bool sp = false;
    for (const char *p = s; *p; p++) {
        if (isspace((unsigned char)*p)) sp = b.len > 0;
        else {
            if (sp) sb_putc(&b, ' ');
            sp = false;
            sb_putc(&b, *p);
        }
    }
    return sb_detach(&b);
}

static bool corpus_changed(search_t *s, const strvec_t *doc, int total) {
    sb_t b = SB_INIT;
    sizes_t st = {0}, ln = {0};
    for (int r = 0; r < total; r++) {
        char *p = plain_of(r < (int)doc->n ? doc->v[r] : "");
        if (r) sb_putc(&b, '\n');
        size_t at = b.len;
        sb_append(&b, p);
        vec_push(&st, at);
        vec_push(&ln, strlen(p));
        free(p);
    }
    char *c = sb_detach(&b);
    bool changed = !s->indexed || !s->corpus || strcmp(c, s->corpus) || s->rows != (size_t)total;
    free(s->corpus);
    s->corpus = c;
    vec_free(&s->row_start);
    vec_free(&s->row_len);
    s->row_start = st;
    s->row_len = ln;
    s->rows = (size_t)total;
    s->indexed = true;
    return changed;
}

/* the query as RegExp(words joined by \s+, "giu"): match length at `at`, 0 none */
static size_t match_at(const char *c, size_t n, size_t at, const strvec_t *words) {
    size_t p = at;
    for (size_t w = 0; w < words->n; w++) {
        if (w) { /* \s+ */
            size_t q = p;
            while (q < n && isspace((unsigned char)c[q])) q++;
            if (q == p) return 0;
            p = q;
        }
        size_t wl = strlen(words->v[w]);
        if (p + wl > n || strncasecmp(c + p, words->v[w], wl)) return 0;
        p += wl;
    }
    return p - at;
}

static void find(search_t *s, const char *query) {
    s->matches.n = 0;
    s->marks.n = 0;
    size_t n = strlen(s->corpus);
    if (!*query || strlen(query) > n) return;
    strvec_t words = str_split(query, " ");
    size_t row = 0;
    for (size_t at = 0; at < n;) {
        size_t len = match_at(s->corpus, n, at, &words);
        if (!len) {
            at++;
            continue;
        }
        size_t from = at, to = at + len;
        while (row + 1 < s->row_start.n && s->row_start.v[row + 1] <= from) row++;
        size_t first = row;
        for (; row < s->row_start.n; row++) {
            size_t ls = s->row_start.v[row], ll = s->row_len.v[row];
            size_t a = from > ls ? from - ls : 0, z = MIN(to - ls, ll);
            if (to > ls && z > a) {
                smark_t m = {(int)row, a, z, (int)s->matches.n};
                vec_push(&s->marks, m);
            }
            if (ls + ll >= to) break;
        }
        smatch_t hit = {(int)first, (int)row, from - s->row_start.v[first]};
        vec_push(&s->matches, hit);
        at = to;
    }
    strvec_free(&words);
}

int fsv_search_reveal(tui_fsview_t *v, const strvec_t *doc, int total, int top, int room) {
    search_t *s = &v->s;
    char *query = flatten_line(s->text);
    int prev_first = s->selected >= 0 && (size_t)s->selected < s->matches.n ? s->matches.v[s->selected].first : -1;
    size_t col = s->selected >= 0 && (size_t)s->selected < s->matches.n ? s->matches.v[s->selected].col : 0;
    bool changed = *query && corpus_changed(s, doc, total);
    bool edited = strcmp(query, s->query);
    if (edited || changed) {
        free(s->query);
        s->query = xstrdup(query);
        find(s, query);
        int origin = prev_first >= 0 ? prev_first : top >= 0 ? top : MAX(0, total - room);
        int index = -1;
        for (size_t i = 0; i < s->matches.n && index < 0; i++)
            if (s->matches.v[i].first > origin || (s->matches.v[i].first == origin && s->matches.v[i].col >= col)) index = (int)i;
        s->selected = s->matches.n == 0 ? -1 : MAX(0, index);
    }
    int step = s->step;
    s->step = 0;
    bool resized = room != s->room;
    s->room = room;
    if (step || edited) s->browsing = false;
    int count = (int)s->matches.n;
    free(query);
    if (!count) return edited && !*s->query ? s->saved_top : top;
    if (!step && !edited && (!(changed || resized) || s->browsing)) return top;
    if (step) s->selected = ((s->selected + step) % count + count) % count;
    int first = s->matches.v[s->selected].first, last = s->matches.v[s->selected].last;
    int start = top >= 0 ? top : MAX(0, total - room);
    if (first >= start && last < start + room - (top >= 0 && room > 1 ? 1 : 0)) return top;
    return MAX(0, first - room / 3);
}

char *fsv_search_highlight(tui_fsview_t *v, int r, const char *raw) {
    search_t *s = &v->s;
    char *out = xstrdup(raw);
    bool any = false;
    for (size_t i = 0; i < s->marks.n; i++) any = any || s->marks.v[i].row == r;
    if (!any) return out;
    tline_t l = tline_of(raw);
    size_t cell = 0;
    for (size_t i = 0; i < s->marks.n; i++) {
        if (s->marks.v[i].row != r) continue;
        size_t from = s->marks.v[i].from, to = s->marks.v[i].to;
        while (cell < l.cells.n && l.cells.v[cell].end <= from) cell++;
        if (cell >= l.cells.n) break;
        const cell_t *a = &l.cells.v[cell], *z = a;
        while (cell + 1 < l.cells.n && l.cells.v[cell + 1].start < to) z = &l.cells.v[++cell];
        bool current = s->marks.v[i].match == s->selected;
        char *t = style_cells(out, a->col, z->col + z->width, current ? "\x1b[7m" : "\x1b[4m", current ? "\x1b[27m" : "\x1b[24m",
                              current ? 7 : 4);
        free(out);
        out = t;
    }
    tline_free(&l);
    return out;
}

/* widgetKeys(action)[0]: the first key bound to a tui.select action */
static const char *first_key(const char *action, const char *dflt) {
    const strvec_t *keys = tui_keybindings_get(tui_keybindings_global(), action);
    return keys && keys->n ? keys->v[0] : dflt;
}

char *fsv_search_bar(tui_fsview_t *v, int width, int row) {
    search_t *s = &v->s;
    char *count = !*s->query ? xstrdup("") : s->matches.n ? xasprintf("%d/%zu", s->selected + 1, s->matches.n) : xstrdup("No matches");
    const char *prefix = width >= 15 ? "Find: " : width >= 2 ? "/" : "";
    int available = width - (int)strlen(prefix) - 1;
    char *hint = xasprintf("  %s next \xc2\xb7 ctrl+enter keep \xc2\xb7 %s cancel", first_key("tui.select.confirm", "ctrl+g"),
                           first_key("tui.select.cancel", "ctrl+c"));
    int cl = (int)strlen(count);
    const char *help = available >= cl + tui_visible_width(hint) + 22 ? hint : "";
    const char *controls = available >= cl + tui_visible_width(help) + 6 ? " \xe2\x86\x91 \xe2\x86\x93" : "";
    char *suffix_raw = xasprintf("%s%s%s%s", *count ? " " : "", count, help, controls);
    char *suffix = tui_truncate_to_width(suffix_raw, MAX(0, available), "");
    int field_width = width - (int)strlen(prefix) - tui_visible_width(suffix);
    /* the input field: text, the caret (inverse on a character, the bar at the end), padded */
    sb_t f = SB_INIT;
    const char *t = s->text;
    size_t c = s->cursor;
    sb_appendn(&f, t, c);
    sb_append(&f, TUI_CURSOR_MARKER);
    if (t[c]) {
        size_t q = next_cp(t, c);
        sb_appendf(&f, "\x1b[7m%.*s\x1b[27m%s", (int)(q - c), t + c, t + q);
    } else
        sb_append(&f, "\xe2\x96\x8f");
    char *field = sb_detach(&f);
    char *fieldc = tui_truncate_to_width(field, MAX(1, field_width), "");
    char rgb[32]; /* the theme's text color, as the composer draws typed text */
    char *colored = xasprintf("%s%s\x1b[39m", tui_rgb_fg(tui_theme(), tui_theme_rgb(tui_theme(), TUI_TC_TEXT), rgb, sizeof rgb), fieldc);
    sb_t b = SB_INIT;
    sb_append(&b, prefix);
    sb_append(&b, colored);
    tui_sb_spaces(&b, field_width - tui_visible_width(fieldc));
    char *ds = tui_fgs(NULL, TUI_TC_DIM, suffix);
    sb_append(&b, ds);
    s->bar_row = row;
    s->next_col = *controls ? width - 1 : -1;
    s->prev_col = *controls ? width - 3 : -1;
    free(count), free(hint), free(suffix_raw), free(suffix), free(field), free(fieldc), free(colored), free(ds);
    return sb_detach(&b);
}
