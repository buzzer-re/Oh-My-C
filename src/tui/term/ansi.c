/* ansi.c - `ansi`: raw terminal output (a command's stdout) as rows (port of omp packages/tui/src/term/painters/ansi.ts).
 *
 * The text is replayed on a small line screen first, so the rows show what a terminal would: `\r` returns to the line start and
 * later text overwrites it, `\b` steps back, `CSI K`/`J` erase, cursor moves (`CSI A/B/C/D/G/E/F`) address earlier lines. SGR
 * and OSC 8 links are kept per cell; other controls are dropped. Collapsed, `preview.lines` clamps the rows (the tail when
 * `follow`), with a dim count of the rows left out. */
#include "tui/term/kinds.h"

/* cursor moves past these make a runaway sequence allocate no more than this */
#define MAX_LINES 100000
#define MAX_COLS 10000

typedef struct {
    const char *ch;     /* in the source; NULL: a blank */
    uint16_t len;
    uint8_t width;      /* 0: the trailing half of a wide character */
    int style, link;    /* into the screen's strings, 0: none */
} cell_t;

typedef VEC(cell_t) line_t;

typedef struct {
    VEC(line_t) lines;
    size_t row, col;
    strvec_t strings; /* styles and link targets, [0] "" */
    int style, link;
} screen_t;

static const cell_t BLANK = {NULL, 0, 1, 0, 0};

static int intern(screen_t *s, char *str) {
    for (size_t i = s->strings.n; i-- > 0;)
        if (!strcmp(s->strings.v[i], str)) {
            free(str);
            return (int)i;
        }
    strvec_push_own(&s->strings, str);
    return (int)s->strings.n - 1;
}

static line_t *cur_line(screen_t *s) {
    s->row = MIN(s->row, MAX_LINES);
    s->col = MIN(s->col, MAX_COLS);
    while (s->lines.n <= s->row) vec_push(&s->lines, (line_t){0});
    return &s->lines.v[s->row];
}

static void put(screen_t *s, const char *ch, size_t len) {
    line_t *l = cur_line(s);
    int width = tui_visible_width_n(ch, len);
    if (width <= 0) return;
    while (l->n < s->col + (size_t)width) vec_push(l, BLANK);
    cell_t *c = l->v + s->col;
    /* overwriting half of a wide character blanks its other half */
    if (c->width == 0 && s->col > 0) c[-1] = BLANK;
    for (size_t i = s->col + (size_t)width; i < l->n && l->v[i].width == 0; i++) l->v[i] = BLANK;
    *c = (cell_t){ch, (uint16_t)MIN(len, 0xffff), (uint8_t)width, s->style, s->link};
    for (int i = 1; i < width; i++) c[i] = (cell_t){NULL, 0, 0, s->style, s->link};
    s->col += (size_t)width;
}

static void csi(screen_t *s, const char *params, char final) {
    line_t *l = cur_line(s);
    int n = atoi(params), given = *params >= '0' && *params <= '9';
    size_t count = (size_t)MIN(MAX(1, n), MAX_LINES);
    switch (final) {
    case 'K':
        if (!given || n == 0) l->n = MIN(l->n, s->col);
        else if (n == 1)
            for (size_t i = 0; i <= s->col && i < l->n; i++) l->v[i] = BLANK;
        else l->n = 0;
        break;
    case 'J':
        if (given && n != 0) break;
        l->n = MIN(l->n, s->col);
        while (s->lines.n > s->row + 1) {
            vec_free(&vec_last(&s->lines));
            s->lines.n--;
        }
        break;
    case 'A': s->row -= MIN(s->row, count); break;
    case 'B': s->row += count; break;
    case 'C': s->col += count; break;
    case 'D': s->col -= MIN(s->col, count); break;
    case 'G': s->col = count - 1; break;
    case 'E': s->row += count, s->col = 0; break;
    case 'F': s->row -= MIN(s->row, count), s->col = 0; break;
    default: break;
    }
}

static bool is_sgr(const char *s, size_t n) { return n >= 3 && s[1] == '[' && s[n - 1] == 'm'; }
static bool is_link(const char *s, size_t n) { return n > 4 && !strncmp(s, "\x1b]8;", 4); }

/* anything beyond SGR, OSC 8 and newlines */
static bool needs_screen(const char *s, size_t n) {
    if (memchr(s, '\r', n) || memchr(s, '\b', n)) return true;
    for (const char *e = s; (e = memchr(e, '\x1b', n - (size_t)(e - s)));) {
        size_t len = tui_esc_len(e, n - (size_t)(e - s));
        if (len && !is_sgr(e, len) && !is_link(e, len)) return true;
        e += len ? len : 1;
    }
    return false;
}

/* the target of an OSC 8 sequence, "" closes the link */
static char *link_target(const char *s, size_t n) {
    const char *end = s + n - (s[n - 1] == '\\' ? 2 : 1), *p = memchr(s + 4, ';', (size_t)(end - s) - 4);
    return p ? xstrndup(p + 1, (size_t)(end - p - 1)) : xstrdup("");
}

/* a screen line as styled text, trailing blanks dropped */
static char *serialize(const screen_t *s, const line_t *l) {
    size_t end = l->n;
    while (end > 0 && !l->v[end - 1].ch && l->v[end - 1].width) end--;
    sb_t b = SB_INIT;
    int style = 0, link = 0;
    for (size_t i = 0; i < end; i++) {
        const cell_t *c = &l->v[i];
        if (c->width == 0) continue;
        if (c->style != style) sb_appendf(&b, TUI_RESET "%s", s->strings.v[style = c->style]);
        if (c->link != link) sb_appendf(&b, "\x1b]8;;%s\x1b\\", s->strings.v[link = c->link]);
        if (c->ch) sb_appendn(&b, c->ch, c->len);
        else sb_putc(&b, ' ');
    }
    if (link) sb_append(&b, "\x1b]8;;\x1b\\");
    if (style) sb_append(&b, TUI_RESET);
    return sb_detach(&b);
}

void pt_ansi_lines(const char *text, strvec_t *out) {
    char *lf = str_replace(text, "\r\n", "\n"), *src = tui_replace_tabs(lf);
    size_t n = strlen(src);
    free(lf);
    if (!needs_screen(src, n)) {
        strvec_t lines = str_split(src, "\n");
        for (size_t i = 0; i < lines.n; i++) strvec_push_own(out, lines.v[i]);
        vec_free(&lines);
        free(src);
        return;
    }
    screen_t s = {0};
    strvec_push(&s.strings, "");
    tui_sgr_t sgr;
    tui_sgr_reset(&sgr);
    cur_line(&s);
    for (size_t i = 0; i < n;) {
        const char *p = src + i;
        size_t len = *p == '\x1b' ? tui_esc_len(p, n - i) : 0;
        if (len) {
            if (is_sgr(p, len)) {
                sb_t open = SB_INIT;
                tui_sgr_feed(&sgr, p, len);
                tui_sgr_emit(&sgr, &open);
                s.style = intern(&s, sb_detach(&open));
            } else if (is_link(p, len)) {
                s.link = intern(&s, link_target(p, len));
            } else if (p[1] == '[') {
                csi(&s, p + 2, p[len - 1]);
            }
        } else if (*p == '\n') {
            s.row++;
            s.col = 0;
            cur_line(&s);
            len = 1;
        } else if (*p == '\r') {
            s.col = 0;
            len = 1;
        } else if (*p == '\b') {
            s.col -= s.col > 0;
            len = 1;
        } else if ((unsigned char)*p < 0x20 || *p == 0x7f) {
            len = 1;
        } else {
            len = pt_cluster(p, n - i);
            put(&s, p, len);
        }
        i += len;
    }
    for (size_t i = 0; i < s.lines.n; i++) {
        strvec_push_own(out, serialize(&s, &s.lines.v[i]));
        vec_free(&s.lines.v[i]);
    }
    vec_free(&s.lines);
    strvec_free(&s.strings);
    free(src);
}

static void paint_ansi(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    const char *text = pt_str(n, "text");
    if (!text || !*text) return;
    size_t len = strlen(text);
    while (len && text[len - 1] == '\n') len--;
    strvec_t lines = {0}, rows = {0};
    pt_ansi_lines(pt_keep(cx, xstrndup(text, len)), &lines);
    for (size_t i = 0; i < lines.n; i++) {
        if (*lines.v[i]) pt_wrap(lines.v[i], tui_paint_width(cx), &rows);
        else strvec_push(&rows, "");
    }
    const json_t *preview = pt_prop(n, "preview");
    size_t keep = json_is_obj(preview) ? (size_t)MAX(0, json_get_int(preview, "lines", 0)) : rows.n;
    bool follow = pt_flag(n, "follow");
    size_t hidden = rows.n > keep ? rows.n - keep : 0, from = follow ? hidden : 0;
    const char *note = hidden ? pt_fg(cx, TUI_TC_DIM, pt_fmt(cx, PT_ELLIPSIS " %zu more lines", hidden)) : NULL;
    if (note && follow) pt_row(out, note);
    for (size_t i = from; i < rows.n - (follow ? 0 : hidden); i++) pt_row(out, rows.v[i]);
    if (note && !follow) pt_row(out, note);
    strvec_free(&rows);
    strvec_free(&lines);
}

void pt_ansi_init(void) { tui_painter_define("ansi", paint_ansi); }
