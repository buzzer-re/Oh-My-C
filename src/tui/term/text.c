/* text.c - strings of one paint call and the text helpers painters share (omp packages/tui/src/text/width.ts and the
 * styledText of term/painters/layout.ts). */
#include "tui/term/painters.h"

const char *pt_fmt(tui_paint_t *cx, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *s = xvasprintf(fmt, ap);
    va_end(ap);
    return pt_keep(cx, s);
}

const char *pt_style(tui_paint_t *cx, const char *tokens, const char *s) {
    return pt_keep(cx, tui_style(tui_paint_theme(cx), tokens, s));
}

const char *pt_fg(tui_paint_t *cx, tui_tc_t slot, const char *s) { return pt_keep(cx, tui_fgs(tui_paint_theme(cx), slot, s)); }
const char *pt_bg(tui_paint_t *cx, tui_tc_t slot, const char *s) { return pt_keep(cx, tui_bgs(tui_paint_theme(cx), slot, s)); }

static const char *text_of(tui_paint_t *cx, const json_t *text, bool styled) {
    if (json_is_str(text)) return text->u.str.s;
    if (json_len(text) == 0 || !json_is_arr(text)) return "";
    sb_t b = SB_INIT;
    json_t *span;
    json_arr_foreach(text, i, span) {
        const char *t = json_get_str(span, "t"), *s = styled ? json_get_str(span, "s") : NULL;
        if (!t) continue;
        char *own = s && *s ? tui_style(tui_paint_theme(cx), s, t) : NULL;
        sb_append(&b, own ? own : t);
        free(own);
    }
    return pt_keep(cx, sb_detach(&b));
}

const char *pt_text(tui_paint_t *cx, const json_t *text) { return text_of(cx, text, true); }
const char *pt_plain(tui_paint_t *cx, const json_t *text) { return text_of(cx, text, false); }

const char *pt_cut(tui_paint_t *cx, const char *s, int width, const char *ellipsis) {
    return tui_visible_width(s) <= MAX(0, width) ? s : pt_keep(cx, tui_truncate_to_width(s, width, ellipsis));
}

const char *pt_cut_start(tui_paint_t *cx, const char *s, int width) {
    int w = tui_visible_width(s), keep = MAX(0, width) - 1;
    if (w <= MAX(0, width)) return s;
    if (keep < 0) return "";
    char *tail = tui_slice_cols(s, w - keep, keep);
    const char *out = pt_fmt(cx, PT_ELLIPSIS "%s", tail);
    free(tail);
    return out;
}

const char *pt_cut_middle(tui_paint_t *cx, const char *s, int width) {
    int w = tui_visible_width(s), keep = MAX(0, width) - 1;
    if (w <= MAX(0, width)) return s;
    if (keep < 0) return "";
    int tail_w = (keep + 1) / 2;
    char *head = tui_slice_cols(s, 0, keep - tail_w), *tail = tui_slice_cols(s, w - tail_w, tail_w);
    const char *out = pt_fmt(cx, "%s" PT_ELLIPSIS "%s", head, tail);
    free(head);
    free(tail);
    return out;
}

const char *pt_pad(tui_paint_t *cx, const char *s, int width) {
    int w = tui_visible_width(s);
    if (w == width) return s;
    if (w > width) s = pt_cut(cx, s, width, "");
    return pt_keep(cx, tui_pad_to_width(s, width));
}

const char *pt_repeat(tui_paint_t *cx, const char *s, int n) {
    if (n <= 0) return "";
    sb_t b = SB_INIT;
    sb_repeat(&b, s, n);
    return pt_keep(cx, sb_detach(&b));
}

const char *pt_spaces(tui_paint_t *cx, int n) { return pt_repeat(cx, " ", n); }
const char *pt_tabs(tui_paint_t *cx, const char *s) { return strchr(s, '\t') ? pt_keep(cx, tui_replace_tabs(s)) : s; }

const char *pt_one_line(tui_paint_t *cx, const char *s) {
    sb_t b = SB_INIT;
    bool gap = false;
    for (; *s; s++) {
        if (*s == ' ' || (*s >= '\t' && *s <= '\r')) {
            gap = b.len > 0;
            continue;
        }
        if (gap) sb_putc(&b, ' ');
        gap = false;
        sb_putc(&b, *s);
    }
    return pt_keep(cx, sb_detach(&b));
}

void pt_wrap(const char *s, int width, strvec_t *out) {
    if (width > 0) tui_wrap_text_with_ansi(s, width, out);
}

char *pt_sanitize(const char *s) {
    char *plain = tui_strip_ansi(s), *valid = utf8_sanitize(plain, strlen(plain));
    free(plain);
    sb_t b = SB_INIT;
    for (const char *p = valid; *p;) {
        uint32_t cp;
        int k = utf8_decode(p, strlen(p), &cp);
        if (cp == '\t' || cp == '\n' || !(cp < 0x20 || (cp >= 0x7f && cp < 0xa0))) sb_appendn(&b, p, (size_t)k);
        p += k;
    }
    free(valid);
    return sb_detach(&b);
}

size_t pt_cluster(const char *s, size_t n) {
    uint32_t cp;
    if (n == 0) return 0;
    size_t i = (size_t)utf8_decode(s, n, &cp);
    bool flag = cp >= 0x1F1E6 && cp <= 0x1F1FF;
    if (cp < 0x20 || cp == 0x7f) return i;
    while (i < n) {
        uint32_t next;
        int k = utf8_decode(s + i, n - i, &next);
        bool joined = cp == 0x200D && next >= 0x2190; /* an emoji joined to the one before */
        bool modifier = next >= 0x1F3FB && next <= 0x1F3FF;
        bool pair = flag && next >= 0x1F1E6 && next <= 0x1F1FF;
        if (!joined && !modifier && !pair && (next < 0x20 || next == 0x7f || wcwidth_cp(next) > 0)) break;
        flag = false;
        cp = next;
        i += (size_t)k;
    }
    return i;
}

size_t pt_byte_at(const char *s, int64_t utf16) {
    const char *p = s;
    while (utf16 > 0 && *p) {
        uint32_t cp;
        int k = utf8_decode(p, strlen(p), &cp);
        utf16 -= cp > 0xffff ? 2 : 1;
        if (utf16 < 0) break; /* inside a surrogate pair */
        p += k;
    }
    return (size_t)(p - s);
}

int64_t pt_utf16_at(const char *s, size_t byte) {
    int64_t n = 0;
    for (size_t i = 0; i < byte && s[i]; i++)
        if (((unsigned char)s[i] & 0xC0) != 0x80) n += (unsigned char)s[i] >= 0xF0 ? 2 : 1;
    return n;
}

const json_t *pt_prop(const tui_node_t *n, const char *key) { return json_get(tui_node_props(n), key); }
const char *pt_str(const tui_node_t *n, const char *key) { return json_sv(pt_prop(n, key)); }
bool pt_flag(const tui_node_t *n, const char *key) {
    const json_t *v = pt_prop(n, key);
    return json_is_bool(v) && v->u.b;
}
const json_t *pt_term(const tui_node_t *n, const char *key) { return json_get(pt_prop(n, "term"), key); }

void pt_row(tui_block_t *out, const char *s) { strvec_push(&out->rows, s); }

void pt_line(tui_paint_t *cx, tui_block_t *out, const char *s) {
    if (*s) pt_row(out, pt_cut(cx, s, tui_paint_width(cx), NULL));
}

int pt_space_rows(const char *space) {
    if (str_eq(space, "xs") || str_eq(space, "sm")) return 1;
    return str_eq(space, "md") ? 2 : str_eq(space, "lg") ? 3 : 0;
}

const char *pt_box(const char *part) {
    char key[40];
    /* junctions have no rounded form */
    bool sharp = str_starts(part, "tee") || str_eq(part, "cross");
    snprintf(key, sizeof key, "%s.%s", sharp ? "boxSharp" : "boxRound", part);
    return tui_sym(key);
}
