/* sloppy_apply.c - "sloppy" edit mode, matching and application: pattern parsing, candidate location (raw, normalized,
 * fuzzy, punctuation ladders), echo and selection recoveries, Block selectors, rewrite planning, overlap
 * reconciliation and sequencing, and the per-section apply that rejects failing operations alone.
 * Port of omp crates/edit/src/modes/sloppy/apply.rs (v19.4.8). Block selectors resolve the syntax block with a
 * bracket/indentation scanner instead of upstream's tree-sitter (omp_ast::block::standalone_block_at). */
#include "sloppy_int.h"

#include "hashline.h"

#include <ctype.h>
#include <errno.h>

/* ======================================================================================
 * normalized text
 * ====================================================================================== */

/* Rust char::is_ascii_whitespace */
static bool ascii_ws(uint32_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == 0x0c; }

void sl_ntext(ntext_t *t, const char *s) {
    sb_t b = SB_INIT;
    size_t len = strlen(s);
    sizes_t st = {0}, en = {0};
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        int k = utf8_decode(s + i, len - i, &cp);
        size_t start = i, end = i + (size_t)k;
        i = end;
        if (ascii_ws(cp)) continue;
        size_t before = b.len;
        if (cp < 0x80) {
            sb_putc(&b, (char)cp);
        } else {
            char *one = xstrndup(s + start, (size_t)k);
            char *nm = fz_normalize_unicode(one);
            sb_append(&b, nm);
            free(one);
            free(nm);
        }
        for (size_t q = before; q < b.len; q++) {
            vec_push(&st, start);
            vec_push(&en, end);
        }
    }
    t->n = b.len;
    t->text = sb_detach(&b);
    t->starts = st.v;
    t->ends = en.v;
}

void sl_ntext_free(ntext_t *t) {
    free(t->text);
    free(t->starts);
    free(t->ends);
    memset(t, 0, sizeof *t);
}

char *sl_norm(const char *s) {
    ntext_t t;
    sl_ntext(&t, s);
    free(t.starts);
    free(t.ends);
    return t.text;
}

static size_t src_start(const ntext_t *n, size_t offset, size_t fallback) {
    return offset < n->n ? n->starts[offset] : fallback;
}

static size_t src_end(const ntext_t *n, size_t offset, size_t fallback) {
    if (!offset) return 0;
    return offset - 1 < n->n ? n->ends[offset - 1] : fallback;
}

void sl_hay_init(hay_t *h, const char *content, bool quick) {
    memset(h, 0, sizeof *h);
    h->content = content;
    h->quick = quick;
}

const ntext_t *sl_hay_norm(hay_t *h) {
    if (!h->normalized_ready) {
        sl_ntext(&h->normalized, h->content);
        h->normalized_ready = true;
    }
    return &h->normalized;
}

void sl_hay_free(hay_t *h) {
    if (h->normalized_ready) sl_ntext_free(&h->normalized);
    h->normalized_ready = false;
}

/* ======================================================================================
 * small helpers
 * ====================================================================================== */

static bool char_boundary(const char *s, size_t len, size_t i) { return i >= len || ((unsigned char)s[i] & 0xC0) != 0x80; }

static size_t line_start_of(const char *c, size_t off) {
    while (off > 0 && c[off - 1] != '\n') off--;
    return off;
}

static size_t line_end_of(const char *c, size_t off) {
    const char *nl = strchr(c + off, '\n');
    return nl ? (size_t)(nl - c) : strlen(c);
}

static char *substr(const char *s, size_t a, size_t b) { return xstrndup(s + a, b > a ? b - a : 0); }

static uint32_t *decode_n(const char *s, size_t len, size_t *n) {
    uint32_t *v = xmalloc((len + 1) * sizeof(uint32_t));
    size_t k = 0;
    for (size_t i = 0; i < len;) {
        i += (size_t)utf8_decode(s + i, len - i, &v[k]);
        k++;
    }
    *n = k;
    return v;
}

static char *join_strs(char *const *v, size_t n, const char *sep) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < n; i++) {
        if (i) sb_append(&b, sep);
        sb_append(&b, v[i]);
    }
    return sb_detach(&b);
}

/* Rust trim_ascii_start */
static const char *trim_ascii_start(const char *s) {
    while (*s && ascii_ws((unsigned char)*s)) s++;
    return s;
}

static bool line_blank_range(const char *c, size_t a, size_t b) { return sl_blankn(c + a, b - a); }

static bool trimmed_eq_gap(const char *line) {
    char *t = sl_trim(line);
    bool r = !strcmp(t, SL_GAP);
    free(t);
    return r;
}

/* ======================================================================================
 * patterns (parse_pattern)
 * ====================================================================================== */

static size_t indent_width(const char *line) {
    size_t n = 0;
    while (line[n] == ' ' || line[n] == '\t') n++;
    return n;
}

void sl_pattern_free(ppat_t *p) {
    for (size_t i = 0; i < p->tokens.n; i++) {
        free(p->tokens.v[i].text);
        free(p->tokens.v[i].norm);
    }
    vec_free(&p->tokens);
    for (size_t i = 0; i < p->pairs.n; i++) vec_free(&p->pairs.v[i].caps);
    vec_free(&p->pairs);
    vec_free(&p->selected_caps);
    vec_free(&p->sel_ranges);
    free(p->fb_norm);
    memset(p, 0, sizeof *p);
}

/* authored indentation around the `…` line at line_start..line_end; false when no line precedes or follows it */
static bool block_gap(const char *pattern, size_t line_start, size_t line_end, size_t *opener, size_t *closer) {
    strvec_t before = {0};
    {
        char *head = xstrndup(pattern, line_start);
        before = sl_lines(head);
        free(head);
    }
    bool found = false;
    for (size_t i = before.n; i-- > 0;)
        if (!sl_blank(before.v[i])) {
            *opener = indent_width(before.v[i]);
            found = true;
            break;
        }
    strvec_free(&before);
    if (!found) return false;
    strvec_t after = sl_lines(pattern + line_end);
    found = false;
    for (size_t i = 0; i < after.n && !found; i++)
        if (!sl_blank(after.v[i])) {
            *closer = indent_width(after.v[i]);
            found = true;
        }
    strvec_free(&after);
    return found;
}

static bool visible_identifier(const char *text) {
    size_t n = strlen(text);
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        i += (size_t)utf8_decode(text + i, n - i, &cp);
        if (sl_ident_char(cp)) return true;
    }
    return false;
}

static bool literal_pattern(const char *text, size_t number, ppat_t *out, serr_t *err) {
    memset(out, 0, sizeof *out);
    char *norm = sl_norm(text);
    if (!*norm) {
        free(norm);
        *err = sl_errf(SL_K_MATCH, "Operation %zu has no visible current text.", number);
        return false;
    }
    ptok_t t;
    memset(&t, 0, sizeof t);
    t.text = xstrdup(text);
    t.norm = norm;
    vec_push(&out->tokens, t);
    out->sel_start = 0;
    out->sel_end = 1;
    return true;
}

static void flush_literal(ptoks_t *tokens, sb_t *literal) {
    if (!literal->len) return;
    char *norm = sl_norm(sb_cstr(literal));
    if (!*norm) {
        free(norm);
        sb_clear(literal);
        return;
    }
    ptok_t t;
    memset(&t, 0, sizeof t);
    t.text = sb_detach(literal);
    t.norm = norm;
    vec_push(tokens, t);
}

/* normalized length of the marker-free pattern prefix before raw offset `raw` */
static size_t fallback_offset(const char *pattern, size_t raw) {
    char *head = xstrndup(pattern, raw);
    char *stripped = sl_strip_markers(head);
    char *n = sl_norm(stripped);
    size_t r = strlen(n);
    free(head);
    free(stripped);
    free(n);
    return r;
}

bool sl_parse_pattern(const char *pattern, size_t number, ppat_t *out, serr_t *err) {
    memset(out, 0, sizeof *out);
    if (sl_blank(pattern)) {
        *err = sl_errf(SL_K_MATCH, "Operation %zu has an empty pattern.", number);
        return false;
    }
    size_t opens = str_count(pattern, SL_SEL_OPEN), closes = str_count(pattern, SL_SEL_CLOSE);
    if (opens > closes) {
        *err = sl_errf(SL_K_MATCH, "Operation %zu has an unclosed selection marker " SL_SEL_OPEN "; add closing " SL_SEL_CLOSE ".",
                       number);
        return false;
    }
    if (closes > opens) {
        *err = sl_errf(SL_K_MATCH,
                       "Operation %zu has an unmatched closing selection marker " SL_SEL_CLOSE "; add opening " SL_SEL_OPEN ".",
                       number);
        return false;
    }
    bool has_gap = strstr(pattern, SL_GAP) != NULL, has_sel = strstr(pattern, SL_SEL_OPEN) != NULL;
    if (!has_gap && !has_sel) return literal_pattern(pattern, number, out, err);

    ptoks_t tokens = {0};
    sb_t literal = SB_INIT;
    size_t capture_count = 0, len = strlen(pattern), gl = strlen(SL_GAP);
    sizes_t boundaries = {0}, raw_offsets = {0};
    VEC(bool) line_starts = {0};
    size_t index = 0;
    while (index < len) {
        const char *rest = pattern + index;
        if (str_starts(rest, SL_GAP)) {
            flush_literal(&tokens, &literal);
            if (tokens.n && tokens.v[tokens.n - 1].gap) {
                *err = sl_errf(SL_K_MATCH, "Operation %zu has adjacent " SL_GAP "; use one ellipsis.", number);
                goto fail;
            }
            size_t ls = line_start_of(pattern, index);
            size_t le = line_end_of(pattern, index + gl);
            char *b0 = substr(pattern, ls, index), *a0 = substr(pattern, index + gl, le);
            char *b = sl_strip_markers(b0), *a = sl_strip_markers(a0);
            ptok_t t;
            memset(&t, 0, sizeof t);
            t.gap = true;
            t.capture = capture_count;
            t.line_bounded = !sl_blank(b) && !sl_blank(a);
            if (sl_blank(b) && sl_blank(a)) t.has_block = block_gap(pattern, ls, le, &t.opener_indent, &t.closer_indent);
            free(b0);
            free(a0);
            free(b);
            free(a);
            vec_push(&tokens, t);
            capture_count++;
            index += gl;
            continue;
        }
        bool opening = str_starts(rest, SL_SEL_OPEN);
        if (opening || str_starts(rest, SL_SEL_CLOSE)) {
            flush_literal(&tokens, &literal);
            vec_push(&boundaries, tokens.n);
            vec_push(&raw_offsets, index);
            size_t ls = line_start_of(pattern, index);
            bool at_line_start = opening && sl_blankn(pattern + ls, index - ls);
            vec_push(&line_starts, at_line_start);
            index += strlen(opening ? SL_SEL_OPEN : SL_SEL_CLOSE);
            continue;
        }
        size_t k = sl_cp_len(rest);
        sb_appendn(&literal, rest, k);
        index += k;
    }
    flush_literal(&tokens, &literal);

    size_t lead = 0, trail = 0;
    while (lead < tokens.n && tokens.v[lead].gap) lead++;
    for (size_t i = 0; i < lead; i++) {
        free(tokens.v[i].text);
        free(tokens.v[i].norm);
    }
    if (lead) memmove(tokens.v, tokens.v + lead, (tokens.n - lead) * sizeof(ptok_t));
    tokens.n -= lead;
    while (tokens.n && tokens.v[tokens.n - 1].gap) {
        tokens.n--;
        trail++;
    }
    out->edge_lead = lead > 0;
    out->edge_trail = trail > 0;
    /* an edge gap spans nothing inside the match: the newline joining a whole-line `…` to its neighbour belongs to the
     * gap, and the surviving captures renumber from zero */
    if (out->edge_lead && tokens.n && !tokens.v[0].gap && tokens.v[0].text[0] == '\n') {
        char *t = tokens.v[0].text;
        const char *r = t + 1;
        if (*r == '\r') r++;
        tokens.v[0].text = xstrdup(r);
        free(t);
    }
    if (out->edge_trail && tokens.n && !tokens.v[tokens.n - 1].gap) {
        char *t = tokens.v[tokens.n - 1].text;
        size_t n = strlen(t);
        if (n && t[n - 1] == '\n') {
            n--;
            if (n && t[n - 1] == '\r') n--;
            t[n] = 0;
        }
    }
    for (size_t i = 0; i < tokens.n; i++)
        if (tokens.v[i].gap) tokens.v[i].capture -= lead;
    for (size_t i = 0; i < boundaries.n; i++) boundaries.v[i] = MIN(boundaries.v[i] >= lead ? boundaries.v[i] - lead : 0, tokens.n);
    out->tokens = tokens;
    memset(&tokens, 0, sizeof tokens);
    bool any_literal = false, any_visible = false;
    for (size_t i = 0; i < out->tokens.n; i++)
        if (!out->tokens.v[i].gap) {
            any_literal = true;
            any_visible |= visible_identifier(out->tokens.v[i].norm);
        }
    if (!any_literal) {
        *err = sl_errf(SL_K_MATCH, "Operation %zu needs visible current text.", number);
        goto fail;
    }
    if (!any_visible) {
        *err = sl_errf(SL_K_MATCH, "Operation %zu pattern is too generic; include a distinctive name or statement.", number);
        goto fail;
    }
    {
        bool empty_double = boundaries.n == 2 && boundaries.v[0] == boundaries.v[1];
        bool insertion = boundaries.n == 1 || empty_double;
        bool explicit_single = boundaries.n == 2 && !empty_double;
        out->sel_start = insertion || explicit_single ? boundaries.v[0] : 0;
        out->sel_end = insertion ? out->sel_start : explicit_single ? boundaries.v[1] : out->tokens.n;
        out->insertion = insertion;
        if (boundaries.n && boundaries.n % 2 == 0)
            for (size_t pi = 0; pi < boundaries.n / 2; pi++) {
                spair_t pr;
                memset(&pr, 0, sizeof pr);
                pr.start = boundaries.v[pi * 2];
                pr.end = boundaries.v[pi * 2 + 1];
                bool gap_only = pr.start < pr.end;
                for (size_t k = pr.start; k < pr.end && k < out->tokens.n; k++) {
                    if (out->tokens.v[k].gap) vec_push(&pr.caps, out->tokens.v[k].capture);
                    else gap_only = false;
                }
                pr.line_insertion = pr.start == pr.end && pi * 2 < line_starts.n && line_starts.v[pi * 2];
                pr.gap_only = gap_only;
                vec_push(&out->pairs, pr);
            }
        if (out->pairs.n > 1)
            for (size_t i = 0; i < out->pairs.n; i++) {
                span_t s = {out->pairs.v[i].start, out->pairs.v[i].end};
                vec_push(&out->sel_ranges, s);
            }
        for (size_t k = out->sel_start; k < out->sel_end && k < out->tokens.n; k++)
            if (out->tokens.v[k].gap) vec_push(&out->selected_caps, out->tokens.v[k].capture);
        if (!out->sel_ranges.n && has_gap) {
            char *fb = sl_strip_markers(pattern);
            out->fb_norm = sl_norm(fb);
            free(fb);
            out->has_fallback = true;
            out->fb_insertion = insertion;
            size_t nl = strlen(out->fb_norm);
            out->fb_start = insertion || explicit_single ? fallback_offset(pattern, raw_offsets.v[0]) : 0;
            out->fb_end = insertion         ? fallback_offset(pattern, raw_offsets.v[0])
                          : explicit_single ? fallback_offset(pattern, raw_offsets.v[1])
                                            : nl;
        }
        out->line_insertion = insertion && line_starts.n && line_starts.v[0];
    }
    vec_free(&boundaries);
    vec_free(&raw_offsets);
    vec_free(&line_starts);
    sb_free(&literal);
    return true;
fail:
    for (size_t i = 0; i < tokens.n; i++) {
        free(tokens.v[i].text);
        free(tokens.v[i].norm);
    }
    vec_free(&tokens);
    vec_free(&boundaries);
    vec_free(&raw_offsets);
    vec_free(&line_starts);
    sb_free(&literal);
    sl_pattern_free(out);
    return false;
}

/* ======================================================================================
 * occurrences
 * ====================================================================================== */

typedef struct {
    size_t start, end, distance, punct;
} occ_t;
typedef VEC(occ_t) occs_t;

static occs_t exact_occurrences(const char *content, size_t clen, const char *pattern) {
    occs_t r = {0};
    size_t pl = strlen(pattern);
    if (!pl) return r;
    size_t from = 0;
    while (from + pl <= clen) {
        const char *hit = strstr(content + from, pattern);
        if (!hit) break;
        size_t start = (size_t)(hit - content);
        occ_t o = {start, start + pl, 0, 0};
        vec_push(&r, o);
        from = start + sl_cp_len(content + start);
    }
    return r;
}

static char *operator_signature(const char *text, size_t len) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        int k = utf8_decode(text + i, len - i, &cp);
        if (!sl_ident_char(cp)) sb_appendn(&b, text + i, (size_t)k);
        i += (size_t)k;
    }
    return sb_detach(&b);
}

static bool differs_by_one_punctuation_insertion(const char *left, const char *right) {
    size_t ln, rn;
    uint32_t *l = decode_n(left, strlen(left), &ln), *r = decode_n(right, strlen(right), &rn);
    bool res = false;
    if ((ln > rn ? ln - rn : rn - ln) == 1) {
        uint32_t *shorter = ln < rn ? l : r, *longer = ln < rn ? r : l;
        size_t sn = MIN(ln, rn), ln2 = MAX(ln, rn), si = 0;
        bool inserted = false, fail = false;
        uint32_t ins = 0;
        for (size_t i = 0; i < ln2 && !fail; i++) {
            if (si < sn && shorter[si] == longer[i]) {
                si++;
                continue;
            }
            if (inserted) fail = true;
            inserted = true;
            ins = longer[i];
        }
        res = !fail && inserted && ins != '{' && ins != '}' && ins != '(' && ins != ')' && ins != '[' && ins != ']';
    }
    free(l);
    free(r);
    return res;
}

/* levenshtein over code points, or SIZE_MAX above `max` (2·max+1 diagonals) */
static size_t levenshtein_within(const uint32_t *a, size_t an, const uint32_t *b, size_t bn, size_t max) {
    if (an == bn && !memcmp(a, b, an * sizeof(uint32_t))) return 0;
    size_t shared = 0;
    while (shared < an && shared < bn && a[shared] == b[shared]) shared++;
    a += shared;
    b += shared;
    an -= shared;
    bn -= shared;
    size_t tail = 0;
    while (tail < an && tail < bn && a[an - 1 - tail] == b[bn - 1 - tail]) tail++;
    an -= tail;
    bn -= tail;
    const uint32_t *longer = an >= bn ? a : b, *shorter = an >= bn ? b : a;
    size_t rows = MAX(an, bn), columns = MIN(an, bn);
    if (rows - columns > max) return SIZE_MAX;
    if (!columns) return rows;
    max = MIN(max, rows);
    size_t over = max + 1;
    size_t *previous = xmalloc((columns + 1) * sizeof(size_t)), *current = xmalloc((columns + 1) * sizeof(size_t));
    for (size_t c = 0; c <= columns; c++) {
        previous[c] = MIN(c, over);
        current[c] = over;
    }
    size_t result = SIZE_MAX;
    bool gave_up = false;
    for (size_t row = 1; row <= rows; row++) {
        size_t low = row > max ? row - max : 1;
        if (low < 1) low = 1;
        size_t high = MIN(row + max, columns);
        current[0] = MIN(row, over);
        if (low > 1) current[low - 1] = over;
        size_t row_min = current[0];
        uint32_t ch = longer[row - 1];
        for (size_t c = low; c <= high; c++) {
            size_t sub = previous[c - 1] + (ch != shorter[c - 1]);
            size_t v = MIN(MIN(sub, previous[c] + 1), MIN(current[c - 1] + 1, over));
            current[c] = v;
            row_min = MIN(row_min, v);
        }
        if (high < columns) current[high + 1] = over;
        if (row_min > max) {
            gave_up = true;
            break;
        }
        size_t *t = previous;
        previous = current;
        current = t;
    }
    if (!gave_up && previous[columns] <= max) result = previous[columns];
    free(previous);
    free(current);
    return result;
}

/* fuzzy.rs PatternDistance: edit distance from one pattern to many texts (Myers / Hyyrö, 64-row blocks) */
typedef struct {
    size_t len, words;
    uint64_t *ascii; /* 128 * words */
    uint32_t *other_cp;
    uint64_t *other; /* n_other * words */
    size_t n_other;
    uint64_t *zeros;
    uint64_t last_bit;
} pdist_t;

static void pdist_init(pdist_t *d, const uint32_t *p, size_t len) {
    memset(d, 0, sizeof *d);
    d->len = len;
    d->words = (len + 63) / 64;
    if (!d->words) d->words = 1;
    d->ascii = xcalloc(128 * d->words, sizeof(uint64_t));
    d->zeros = xcalloc(d->words, sizeof(uint64_t));
    d->other_cp = xmalloc((len + 1) * sizeof(uint32_t));
    d->other = xcalloc((len + 1) * d->words, sizeof(uint64_t));
    for (size_t row = 0; row < len; row++) {
        size_t word = row / 64;
        uint64_t bit = (uint64_t)1 << (row % 64);
        uint32_t c = p[row];
        if (c < 128) {
            d->ascii[c * d->words + word] |= bit;
        } else {
            size_t k = 0;
            while (k < d->n_other && d->other_cp[k] != c) k++;
            if (k == d->n_other) d->other_cp[d->n_other++] = c;
            d->other[k * d->words + word] |= bit;
        }
    }
    d->last_bit = (uint64_t)1 << ((len ? len - 1 : 0) % 64);
}

static void pdist_free(pdist_t *d) {
    free(d->ascii);
    free(d->other_cp);
    free(d->other);
    free(d->zeros);
}

static size_t pdist_distance(const pdist_t *d, const uint32_t *text, size_t tn) {
    if (!d->len) return tn;
    size_t words = d->words;
    uint64_t *pos = xmalloc(words * sizeof(uint64_t)), *neg = xcalloc(words, sizeof(uint64_t));
    for (size_t w = 0; w < words; w++) pos[w] = ~(uint64_t)0;
    size_t score = d->len;
    for (size_t t = 0; t < tn; t++) {
        uint32_t c = text[t];
        const uint64_t *masks = d->zeros;
        if (c < 128) masks = d->ascii + c * words;
        else
            for (size_t k = 0; k < d->n_other; k++)
                if (d->other_cp[k] == c) {
                    masks = d->other + k * words;
                    break;
                }
        bool cp = true, cn = false;
        for (size_t w = 0; w < words; w++) {
            uint64_t vp = pos[w], vn = neg[w];
            uint64_t eq = masks[w];
            uint64_t vert = eq | vn;
            if (cn) eq |= 1;
            uint64_t hz = (((eq & vp) + vp) ^ vp) | eq;
            uint64_t hp = vn | ~(hz | vp);
            uint64_t hn = vp & hz;
            uint64_t high = w + 1 == words ? d->last_bit : (uint64_t)1 << 63;
            bool op = (hp & high) != 0, on = (hn & high) != 0;
            hp = (hp << 1) | (uint64_t)cp;
            hn = (hn << 1) | (uint64_t)cn;
            pos[w] = hn | ~(vert | hp);
            neg[w] = hp & vert;
            cp = op;
            cn = on;
        }
        if (cp) score++;
        else if (cn) score--;
    }
    free(pos);
    free(neg);
    return score;
}

static int cmp_occ_dist(const void *a, const void *b) {
    const occ_t *x = a, *y = b;
    if (x->distance != y->distance) return x->distance < y->distance ? -1 : 1;
    return x->start < y->start ? -1 : x->start > y->start;
}

static int cmp_occ_start(const void *a, const void *b) {
    const occ_t *x = a, *y = b;
    return x->start < y->start ? -1 : x->start > y->start;
}

static occs_t fuzzy_occurrences(const char *content, size_t clen, const char *pattern, bool allow_punct) {
    occs_t none = {0};
    /* work limits only: JS measured UTF-16 units; byte lengths are acceptable here */
    if (!clen || clen > 50000) return none;
    size_t pl = strlen(pattern);
    if (pl < 6) return exact_occurrences(content, clen, pattern);
    size_t limit = MIN((size_t)3, MAX((size_t)1, (size_t)((double)pl * 0.12)));
    size_t seed = MIN((size_t)5, MAX((size_t)3, pl > limit ? pl - limit : 0));
    size_t offsets[3] = {0, (pl - seed) / 2, pl - seed};
    char *structural = operator_signature(pattern, pl);
    uint8_t *starts = xcalloc(clen + 1, 1);
    bool any = false;
    for (int oi = 0; oi < 3; oi++) {
        size_t offset = offsets[oi];
        if (!char_boundary(pattern, pl, offset) || !char_boundary(pattern, pl, offset + seed)) continue;
        char *sd = xstrndup(pattern + offset, seed);
        size_t from = 0;
        while (from + seed <= clen) {
            const char *hit = strstr(content + from, sd);
            if (!hit) break;
            size_t found = (size_t)(hit - content);
            for (long delta = -(long)limit; delta <= (long)limit; delta++) {
                long start = (long)found - (long)offset + delta;
                if (start >= 0 && (size_t)start < clen && char_boundary(content, clen, (size_t)start)) {
                    starts[start] = 1;
                    any = true;
                }
            }
            from = found + sl_cp_len(sd);
        }
        free(sd);
    }
    if (!any && clen <= 10000)
        for (size_t i = 0; i < clen; i++)
            if (char_boundary(content, clen, i)) starts[i] = 1;
    size_t pn;
    uint32_t *pchars = decode_n(pattern, pl, &pn);
    occs_t raw = {0};
    for (size_t start = 0; start < clen; start++) {
        if (!starts[start]) continue;
        bool have = false;
        occ_t best = {0};
        size_t lo = pl > limit ? pl - limit : 0;
        if (lo < 1) lo = 1;
        for (size_t length = lo; length <= pl + limit; length++) {
            size_t max;
            if (have && best.distance == 0) break;
            max = have ? MIN(limit, best.distance - 1) : limit;
            size_t end = start + length;
            if (end > clen || !char_boundary(content, clen, end)) continue;
            char *sig = operator_signature(content + start, length);
            size_t punct = strcmp(sig, structural) != 0;
            bool skip = punct && (!allow_punct || !differs_by_one_punctuation_insertion(structural, sig));
            free(sig);
            if (skip) continue;
            size_t cn;
            uint32_t *cchars = decode_n(content + start, length, &cn);
            size_t dist = levenshtein_within(pchars, pn, cchars, cn, max);
            free(cchars);
            if (dist == SIZE_MAX) continue;
            best = (occ_t){start, end, dist, punct};
            have = true;
        }
        if (have) vec_push(&raw, best);
    }
    free(pchars);
    free(starts);
    free(structural);
    if (raw.n) xqsort(raw.v, raw.n, sizeof(occ_t), cmp_occ_dist);
    occs_t distinct = {0};
    for (size_t i = 0; i < raw.n; i++) {
        bool overlap = false;
        for (size_t k = 0; k < distinct.n && !overlap; k++)
            overlap = raw.v[i].start < distinct.v[k].end && raw.v[i].end > distinct.v[k].start;
        if (!overlap) vec_push(&distinct, raw.v[i]);
    }
    vec_free(&raw);
    if (distinct.n) xqsort(distinct.v, distinct.n, sizeof(occ_t), cmp_occ_start);
    return distinct;
}

/* ======================================================================================
 * candidates
 * ====================================================================================== */

void sl_cand_free(cand_t *c) {
    strvec_free(&c->caps);
    vec_free(&c->spans);
    vec_free(&c->tuple);
}

cand_t sl_cand_clone(const cand_t *c) {
    cand_t r = *c;
    memset(&r.caps, 0, sizeof r.caps);
    memset(&r.spans, 0, sizeof r.spans);
    memset(&r.tuple, 0, sizeof r.tuple);
    for (size_t i = 0; i < c->caps.n; i++) strvec_push(&r.caps, c->caps.v[i]);
    for (size_t i = 0; i < c->spans.n; i++) vec_push(&r.spans, c->spans.v[i]);
    for (size_t i = 0; i < c->tuple.n; i++) vec_push(&r.tuple, c->tuple.v[i]);
    return r;
}

void sl_cands_free(cands_t *v) {
    for (size_t i = 0; i < v->n; i++) sl_cand_free(&v->v[i]);
    vec_free(v);
}

static int cmp_span(const void *a, const void *b) {
    const span_t *x = a, *y = b;
    if (x->a != y->a) return x->a < y->a ? -1 : 1;
    return x->b < y->b ? -1 : x->b > y->b;
}

/* the selection spans are ordered, non-overlapping, distinct-start sub-ranges of [start, end] */
static bool selection_spans_usable(const spans_t *spans, size_t start, size_t end) {
    if (!spans->n) return true;
    span_t *o = xmalloc(spans->n * sizeof(span_t));
    memcpy(o, spans->v, spans->n * sizeof(span_t));
    xqsort(o, spans->n, sizeof(span_t), cmp_span);
    size_t cursor = start;
    bool have_prev = false, ok = true;
    size_t prev = 0;
    for (size_t i = 0; i < spans->n && ok; i++) {
        if (o[i].a < cursor || o[i].a > o[i].b || o[i].b > end || (have_prev && prev == o[i].a)) ok = false;
        have_prev = true;
        prev = o[i].a;
        cursor = o[i].b;
    }
    free(o);
    return ok;
}

static long preceding_literal(const ptoks_t *t, size_t boundary) {
    for (size_t i = boundary; i-- > 0;)
        if (!t->v[i].gap) return (long)i;
    return -1;
}

static long following_literal(const ptoks_t *t, size_t boundary) {
    for (size_t i = boundary; i < t->n; i++)
        if (!t->v[i].gap) return (long)i;
    return -1;
}

enum { MODE_RAW, MODE_NORMALIZED, MODE_FUZZY };

typedef struct {
    const char *content;
    size_t clen;
    const ntext_t *normalized;
    const ppat_t *pattern;
    int mode;
    const sizes_t *lits;
    occs_t *occ;     /* per token index */
    bool allow_punct, strict_blocks;
    occ_t *chosen;   /* per token index */
    bool *has;       /* per token index */
    cands_t cands;
    size_t combinations;
    bool overflow;
} search_t;

static size_t s_start(const search_t *s, size_t off) {
    return s->mode == MODE_RAW ? off : src_start(s->normalized, off, s->clen);
}

static size_t s_end(const search_t *s, size_t off) { return s->mode == MODE_RAW ? off : src_end(s->normalized, off, s->clen); }

static size_t resolve_boundary(const search_t *s, size_t boundary, int kind, bool with_content) {
    const ptoks_t *t = &s->pattern->tokens;
    long pi = preceding_literal(t, boundary), ni = following_literal(t, boundary);
    const occ_t *prev = pi >= 0 && s->has[pi] ? &s->chosen[pi] : NULL;
    const occ_t *next = ni >= 0 && s->has[ni] ? &s->chosen[ni] : NULL;
    bool imm_prev = boundary > 0 && !t->v[boundary - 1].gap;
    bool imm_next = boundary < t->n && !t->v[boundary].gap;
    bool raw = s->mode == MODE_RAW;
    size_t fallback = with_content ? s->clen : s->normalized->n;
#define START_AT(o) (raw ? (o) : src_start(s->normalized, (o), fallback))
#define END_AT(o) (raw ? (o) : src_end(s->normalized, (o), fallback))
    if (kind == 2) {
        if (next) return START_AT(next->start);
        if (prev) {
            size_t offset = END_AT(prev->end);
            if (with_content && offset > 0 && s->content[offset - 1] != '\n') {
                const char *nl = strchr(s->content + offset, '\n');
                if (nl) return (size_t)(nl - s->content) + 1;
            }
            return offset;
        }
    }
    if (kind == 0) {
        if (imm_next && next) return START_AT(next->start);
        if (prev) return END_AT(prev->end);
        if (next) return START_AT(next->start);
    }
    if (imm_prev && prev) return END_AT(prev->end);
    if (next) return START_AT(next->start);
    return prev ? END_AT(prev->end) : 0;
#undef START_AT
#undef END_AT
}

/* a comment continuation must not consume stars from a line-leading opener */
static bool starts_in_comment_opener(const char *content, size_t offset) {
    const char *tail = content + offset;
    if (*tail != '*' && *tail != '/') return false;
    size_t ls = line_start_of(content, offset);
    const char *before = trim_ascii_start(content + ls);
    size_t blen = before < tail ? (size_t)(tail - before) : 0;
    if (!blen) return str_starts(tail, "/*");
    if (*tail != '*' || before[0] != '/') return false;
    for (size_t i = 1; i < blen; i++)
        if (before[i] != '*') return false;
    return true;
}

/* visible span of an occurrence without surrounding whitespace */
static void visible_span(const search_t *s, occ_t o, size_t *a, size_t *b) {
    if (s->mode == MODE_RAW) {
        const char *text = s->content + o.start;
        size_t len = o.end - o.start;
        *a = o.start + sl_lead_ws(text, len);
        *b = o.start + len - sl_trail_ws(text, len);
        return;
    }
    *a = s_start(s, o.start);
    *b = s_end(s, o.end);
}

/* whether `closer` is the closing line a block range asks for, given the occurrence chosen for its opener */
static bool closes_block(const search_t *s, size_t token_index, const ptok_t *gap, occ_t opener, occ_t closer) {
    const char *content = s->content;
    size_t cs, ce;
    visible_span(s, closer, &cs, &ce);
    size_t closer_line = line_start_of(content, cs);
    if (!sl_only_hws(content, closer_line, cs)) return false;
    const ptok_t *lit = &s->pattern->tokens.v[token_index];
    if (lit->gap) return true;
    bool ends_find = token_index + 1 == s->pattern->tokens.n && !s->pattern->edge_trail;
    char *tt = sl_trim(lit->text);
    bool one_line = !strchr(tt, '\n');
    free(tt);
    if (ends_find && one_line) {
        size_t le = line_end_of(content, ce);
        if (!line_blank_range(content, ce, le)) return false;
    }
    size_t os, oe;
    visible_span(s, opener, &os, &oe);
    size_t opener_indent = indent_width(content + line_start_of(content, oe));
    size_t closer_indent = cs - closer_line;
    int authored = gap->closer_indent < gap->opener_indent ? -1 : gap->closer_indent > gap->opener_indent;
    int actual = closer_indent < opener_indent ? -1 : closer_indent > opener_indent;
    return authored == actual || (gap->closer_indent > 0 && gap->closer_indent == closer_indent);
}

static int cmp_cand(const void *a, const void *b) {
    const cand_t *x = a, *y = b;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    if (x->match_start != y->match_start) return x->match_start < y->match_start ? -1 : 1;
    if (x->match_end != y->match_end) return x->match_end < y->match_end ? -1 : 1;
    for (size_t i = 0; i < x->tuple.n && i < y->tuple.n; i++)
        if (x->tuple.v[i] != y->tuple.v[i]) return x->tuple.v[i] < y->tuple.v[i] ? -1 : 1;
    return x->tuple.n < y->tuple.n ? -1 : x->tuple.n > y->tuple.n;
}

/* one complete tuple of literal occurrences: its candidate (kept out of visit's frame, which recurses per literal) */
__attribute__((noinline)) static void visit_leaf(search_t *s) {
    const ppat_t *p = s->pattern;
    if (s->allow_punct) {
        size_t sum = 0;
        for (size_t i = 0; i < s->lits->n; i++) sum += s->chosen[s->lits->v[i]].punct;
        if (sum > 1) return;
    }
    s->combinations++;
    size_t start = resolve_boundary(s, p->sel_start, p->insertion ? 2 : 0, p->line_insertion);
    size_t end = resolve_boundary(s, p->sel_end, p->insertion ? 2 : 1, p->line_insertion);
    occ_t first = s->chosen[s->lits->v[0]], last = s->chosen[s->lits->v[s->lits->n - 1]];
    if (start > end) return;
    size_t ncaps = 0;
    for (size_t i = 0; i < p->tokens.n; i++) ncaps += p->tokens.v[i].gap;
    cand_t c;
    memset(&c, 0, sizeof c);
    for (size_t i = 0; i < ncaps; i++) strvec_push(&c.caps, "");
    for (size_t ti = 0; ti < p->tokens.n; ti++) {
        if (!p->tokens.v[ti].gap) continue;
        long bi = preceding_literal(&p->tokens, ti), ai = following_literal(&p->tokens, ti + 1);
        if (bi < 0 || ai < 0) {
            sl_cand_free(&c);
            return;
        }
        size_t cs = s_end(s, s->chosen[bi].end), ce = s_start(s, s->chosen[ai].start);
        free(c.caps.v[p->tokens.v[ti].capture]);
        c.caps.v[p->tokens.v[ti].capture] = substr(s->content, cs, ce);
    }
    for (size_t i = 0; i < p->pairs.n; i++) {
        const spair_t *pr = &p->pairs.v[i];
        bool ins = pr->start == pr->end;
        span_t sp = {resolve_boundary(s, pr->start, ins ? 2 : 0, pr->line_insertion),
                     resolve_boundary(s, pr->end, ins ? 2 : 1, pr->line_insertion)};
        vec_push(&c.spans, sp);
    }
    if (!selection_spans_usable(&c.spans, start, end)) {
        sl_cand_free(&c);
        return;
    }
    c.start = start;
    c.end = end;
    c.match_start = s_start(s, first.start);
    c.match_end = s_end(s, last.end);
    for (size_t i = 0; i < s->lits->n; i++) vec_push(&c.tuple, s->chosen[s->lits->v[i]].start);
    for (size_t k = 0; k < s->cands.n; k++) {
        cand_t *ex = &s->cands.v[k];
        if (ex->start != c.start || ex->end != c.end) continue;
        bool same = true;
        for (size_t q = 0; q < p->selected_caps.n && same; q++) {
            size_t ci = p->selected_caps.v[q];
            same = !strcmp(ex->caps.v[ci], c.caps.v[ci]);
        }
        if (!same) continue;
        if (c.match_end - c.match_start < ex->match_end - ex->match_start) {
            sl_cand_free(ex);
            *ex = c;
        } else {
            sl_cand_free(&c);
        }
        return;
    }
    vec_push(&s->cands, c);
}

static void visit(search_t *s, size_t position) {
    if (s->overflow) return;
    if (s->cands.n >= SL_MAX_CANDIDATES || s->combinations >= SL_MAX_COMBINATIONS) {
        s->overflow = true;
        return;
    }
    if (position == s->lits->n) {
        visit_leaf(s);
        return;
    }
    const ppat_t *p = s->pattern;
    size_t ti = s->lits->v[position];
    long pi = position ? (long)s->lits->v[position - 1] : -1;
    const occ_t *prev = pi >= 0 && s->has[pi] ? &s->chosen[pi] : NULL;
    size_t gs = pi >= 0 ? (size_t)pi + 1 : ti;
    bool has_gap = false, bounded = false;
    const ptok_t *block = NULL;
    for (size_t k = gs; k < ti; k++)
        if (p->tokens.v[k].gap) {
            has_gap = true;
            bounded |= p->tokens.v[k].line_bounded;
            if (!block && p->tokens.v[k].has_block) block = &p->tokens.v[k];
        }
    occs_t *list = &s->occ[ti];
    for (size_t oi = 0; oi < list->n && !s->overflow; oi++) {
        occ_t o = list->v[oi];
        if (prev && (has_gap ? o.start < prev->end : o.start != prev->end)) continue;
        if (prev && bounded) {
            size_t a = s_end(s, prev->end), b = s_start(s, o.start);
            bool nl = false;
            for (size_t q = a; q < b && !nl; q++) nl = s->content[q] == '\n';
            if (nl) continue;
        }
        if (s->strict_blocks && prev && block && !closes_block(s, ti, block, *prev, o)) continue;
        s->chosen[ti] = o;
        s->has[ti] = true;
        visit(s, position + 1);
        s->has[ti] = false;
    }
}

/* every way `pattern` matches `content` in `mode`; with strict_blocks, the line closing a block range must close it */
static cands_t collect_candidates(const char *content, const ntext_t *normalized, const ppat_t *p, int mode,
                                  bool allow_punct, bool strict_blocks, bool *overflow) {
    cands_t none = {0};
    *overflow = false;
    size_t clen = strlen(content);
    sizes_t lits = {0};
    for (size_t i = 0; i < p->tokens.n; i++)
        if (!p->tokens.v[i].gap) vec_push(&lits, i);
    occs_t *occ = xcalloc(p->tokens.n + 1, sizeof(occs_t));
    bool empty = false;
    for (size_t li = 0; li < lits.n && !empty; li++) {
        const ptok_t *t = &p->tokens.v[lits.v[li]];
        occs_t v = mode == MODE_RAW          ? exact_occurrences(content, clen, t->text)
                   : mode == MODE_NORMALIZED ? exact_occurrences(normalized->text, normalized->n, t->norm)
                                             : fuzzy_occurrences(normalized->text, normalized->n, t->norm, allow_punct);
        const char *ts = trim_ascii_start(t->text);
        if (mode != MODE_RAW && ts[0] == '*' && (ts[1] == ' ' || ts[1] == '\t')) {
            size_t w = 0;
            for (size_t k = 0; k < v.n; k++)
                if (!starts_in_comment_opener(content, src_start(normalized, v.v[k].start, clen))) v.v[w++] = v.v[k];
            v.n = w;
        }
        if (!v.n) empty = true;
        occ[lits.v[li]] = v;
    }
    cands_t result = none;
    /* the search recurses once per literal: a pattern with thousands of `…`-separated fragments is too broad */
    if (lits.n > 4096) {
        empty = true;
        *overflow = true;
    }
    if (!empty && lits.n) {
        search_t s;
        memset(&s, 0, sizeof s);
        s.content = content;
        s.clen = clen;
        s.normalized = normalized;
        s.pattern = p;
        s.mode = mode;
        s.lits = &lits;
        s.occ = occ;
        s.allow_punct = allow_punct;
        s.strict_blocks = strict_blocks;
        s.chosen = xcalloc(p->tokens.n + 1, sizeof(occ_t));
        s.has = xcalloc(p->tokens.n + 1, sizeof(bool));
        visit(&s, 0);
        /* drop a candidate when another with the same match start ends earlier */
        bool *drop = xcalloc(s.cands.n + 1, sizeof(bool));
        for (size_t i = 0; i < s.cands.n; i++)
            for (size_t k = 0; k < s.cands.n && !drop[i]; k++)
                drop[i] = s.cands.v[k].match_start == s.cands.v[i].match_start &&
                          s.cands.v[k].match_end < s.cands.v[i].match_end;
        size_t w = 0;
        for (size_t i = 0; i < s.cands.n; i++) {
            if (drop[i]) sl_cand_free(&s.cands.v[i]);
            else s.cands.v[w++] = s.cands.v[i];
        }
        s.cands.n = w;
        free(drop);
        if (s.cands.n) xqsort(s.cands.v, s.cands.n, sizeof(cand_t), cmp_cand);
        result = s.cands;
        *overflow = s.overflow;
        free(s.chosen);
        free(s.has);
    }
    for (size_t i = 0; i < p->tokens.n; i++) vec_free(&occ[i]);
    free(occ);
    vec_free(&lits);
    return result;
}

/* ======================================================================================
 * failures
 * ====================================================================================== */

static size_t line_number_at(const char *content, size_t offset) {
    size_t n = 1, len = strlen(content);
    offset = MIN(offset, len);
    for (size_t i = 0; i < offset; i++) n += content[i] == '\n';
    return n;
}

static char *numbered_preview(const char *content, size_t offset) {
    strvec_t lines = sl_split(content);
    size_t anchor = line_number_at(content, offset) - 1;
    size_t start = anchor > 4 ? anchor - 4 : 0;
    if (lines.n - MIN(start, lines.n) < 10) start = lines.n > 10 ? lines.n - 10 : 0;
    sb_t b = SB_INIT;
    for (size_t i = start; i < lines.n && i < start + 10; i++) {
        if (i > start) sb_putc(&b, '\n');
        sb_appendf(&b, "%zu: %s", i + 1, lines.v[i]);
    }
    strvec_free(&lines);
    return sb_detach(&b);
}

static char *display_fragment(const char *text) {
    if (strchr(text, '\n') && str_count(text, "\n") + 1 <= 8) return xasprintf("\n%s", text);
    /* split_whitespace joined by single spaces */
    sb_t c = SB_INIT;
    size_t n = strlen(text);
    bool in_word = false;
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        int k = utf8_decode(text + i, n - i, &cp);
        if (sl_ws(cp)) in_word = false;
        else {
            if (!in_word && c.len) sb_putc(&c, ' ');
            in_word = true;
            sb_appendn(&c, text + i, (size_t)k);
        }
        i += (size_t)k;
    }
    char *compact = sb_detach(&c);
    if (utf8_strlen(compact) > 80) {
        sb_t t = SB_INIT;
        size_t i = 0;
        for (int chars = 0; chars < 77 && compact[i]; chars++) {
            size_t k = sl_cp_len(compact + i);
            sb_appendn(&t, compact + i, k);
            i += k;
        }
        sb_append(&t, SL_GAP);
        free(compact);
        compact = sb_detach(&t);
    }
    char *q = json_quote(compact);
    free(compact);
    return q;
}

typedef struct {
    char *text;
    size_t offset;
    double score;
} closest_t;

static closest_t closest_fragment(const char *content, const char *pattern) {
    size_t pl = strlen(pattern);
    size_t pn;
    uint32_t *pc = decode_n(pattern, pl, &pn);
    pdist_t d;
    pdist_init(&d, pc, pn);
    free(pc);
    typedef struct {
        const char *line;
        size_t len, offset;
        ntext_t n;
        double score;
    } ranked_t;
    ranked_t ranked[4];
    size_t nr = 0, offset = 0;
    strvec_t lines = sl_split(content);
    for (size_t i = 0; i < lines.n; i++) {
        ranked_t r;
        sl_ntext(&r.n, lines.v[i]);
        if (r.n.n) {
            size_t denom = MAX(MAX(pl, r.n.n), (size_t)1);
            size_t cn;
            uint32_t *cc = decode_n(r.n.text, r.n.n, &cn);
            r.score = (double)pdist_distance(&d, cc, cn) / (double)denom;
            free(cc);
            r.line = lines.v[i];
            r.len = strlen(lines.v[i]);
            r.offset = offset;
            /* stable insert by score, keep the best three */
            size_t at = nr;
            while (at > 0 && ranked[at - 1].score > r.score) at--;
            if (at < 3) {
                if (nr == 3) sl_ntext_free(&ranked[2].n);
                else nr++;
                memmove(ranked + at + 1, ranked + at, (nr - 1 - at) * sizeof(ranked_t));
                ranked[at] = r;
            } else {
                sl_ntext_free(&r.n);
            }
        } else {
            sl_ntext_free(&r.n);
        }
        offset += strlen(lines.v[i]) + 1;
    }
    closest_t best;
    if (!nr) {
        best = (closest_t){xstrdup(pattern), 0, 1.0};
    } else {
        best = (closest_t){xstrdup(ranked[0].line), ranked[0].offset, ranked[0].score};
        if (pl <= 160)
            for (size_t r = 0; r < nr; r++) {
                const ntext_t *n = &ranked[r].n;
                size_t width = MIN(pl, n->n);
                size_t tail = n->n > width ? n->n - width : 0;
                bool tail_ok = char_boundary(n->text, n->n, tail);
                for (size_t start = 0; start <= n->n; start++) {
                    bool is_char = start < n->n && char_boundary(n->text, n->n, start);
                    bool is_tail = start == tail && tail_ok;
                    if (!is_char && !is_tail) continue;
                    size_t end = start + width;
                    if (end > n->n || !char_boundary(n->text, n->n, end)) continue;
                    char *cand = xstrndup(n->text + start, width);
                    size_t denom = MAX(MAX(pl, width), (size_t)1);
                    size_t cn;
                    uint32_t *cc = decode_n(cand, width, &cn);
                    double score = (double)pdist_distance(&d, cc, cn) / (double)denom;
                    free(cc);
                    free(cand);
                    if (score >= best.score) continue;
                    size_t rs = src_start(n, start, 0), re = src_end(n, end, ranked[r].len);
                    free(best.text);
                    best = (closest_t){substr(ranked[r].line, rs, re), ranked[r].offset + rs, score};
                }
            }
    }
    for (size_t r = 0; r < nr; r++) sl_ntext_free(&ranked[r].n);
    strvec_free(&lines);
    pdist_free(&d);
    return best;
}

/* a fragment as a failure shows it: a fragment keeps the newline joining it to a `…`; never show it */
static char *shown_fragment(const char *text) {
    size_t a = 0, b = strlen(text);
    while (a < b && (text[a] == '\n' || text[a] == '\r')) a++;
    while (b > a && (text[b - 1] == '\n' || text[b - 1] == '\r')) b--;
    char *t = xstrndup(text + a, b - a);
    char *r = display_fragment(t);
    free(t);
    return r;
}

static serr_t no_match_error(hay_t *h, const ppat_t *p, const sop_t *op, size_t number, const char *path) {
    const char *content = h->content;
    const ntext_t *n = sl_hay_norm(h);
    /* the pattern's literal fragments: raw text and normalized */
    size_t nl = 0;
    bool block_gap = false;
    for (size_t i = 0; i < p->tokens.n; i++) {
        nl += !p->tokens.v[i].gap;
        block_gap |= p->tokens.v[i].gap && p->tokens.v[i].has_block;
    }
    const char **texts = xcalloc(nl ? nl : 1, sizeof *texts), **needles = xcalloc(nl ? nl : 1, sizeof *needles);
    for (size_t i = 0, k = 0; i < p->tokens.n; i++)
        if (!p->tokens.v[i].gap) {
            texts[k] = p->tokens.v[i].text;
            needles[k++] = p->tokens.v[i].norm;
        }
    if (!nl) {
        texts[0] = needles[0] = op->pattern_text;
        nl = 1;
    }
    occs_t *found = xcalloc(nl, sizeof *found);
    size_t missing_at = SIZE_MAX;
    for (size_t i = 0; i < nl; i++) {
        found[i] = exact_occurrences(n->text, n->n, needles[i]);
        if (!found[i].n && missing_at == SIZE_MAX) missing_at = i;
    }
    /* name the fragment that fails: the first one the file lacks, else the first one that never follows the fragment
     * before it, else the last one, which the matcher would not take as the span's end */
    size_t index, last = nl - 1;
    char *failed;
    if (missing_at != SIZE_MAX) {
        index = missing_at;
        failed = xstrdup("has 0 occurrences");
    } else {
        size_t floor = 0, stuck = SIZE_MAX;
        for (size_t i = 0; i < nl && stuck == SIZE_MAX; i++) {
            size_t k = 0;
            while (k < found[i].n && found[i].v[k].start < floor) k++;
            if (k < found[i].n) floor = found[i].v[k].end;
            else stuck = i;
        }
        if (stuck != SIZE_MAX) {
            index = stuck;
            char *s = shown_fragment(texts[stuck - 1]);
            failed = xasprintf("never follows %s", s);
            free(s);
        } else if (nl == 1) {
            index = 0;
            failed = xstrdup("could not align");
        } else if (block_gap) {
            index = last;
            char *s = shown_fragment(texts[0]);
            char *repeats = found[last].n == 1
                                ? xstrdup("")
                                : xasprintf(", and its %zu occurrences leave the range's end open", found[last].n);
            failed = xasprintf("could not align: after %s, it is never the whole line closing the block that line "
                               "opens%s",
                               s, repeats);
            free(repeats);
            free(s);
        } else {
            index = last;
            failed = xstrdup("could not align: every fragment occurs in order, but not as one span this Find describes "
                             "(a … inside a line never crosses lines)");
        }
    }
    const char *literal = texts[index], *needle = needles[index];
    const occs_t *occ = found[index].n ? &found[0] : &found[index];
    char *frag = shown_fragment(literal);
    char *reason = xasprintf("Failed fragment: %s %s.", frag, failed);
    free(frag);
    free(failed);
    char *first = op->all ? xasprintf("Operation %zu (all) found 0 matches in %s. %s", number, path, reason)
                          : xasprintf("Operation %zu did not match %s. %s", number, path, reason);
    free(reason);
    if (h->quick) {
        for (size_t i = 0; i < nl; i++) vec_free(&found[i]);
        free(found);
        free(texts);
        free(needles);
        return sl_err(SL_K_MATCH, first);
    }
    closest_t closest = closest_fragment(content, needle);
    size_t offset = occ->n ? src_start(n, occ->v[0].start, 0) : closest.offset;
    char *missing = xstrdup("");
    if (sl_has_marker_lines(op->source_pattern_text)) {
        strvec_t lines = sl_missing_unmarked_lines(content, op->source_pattern_text);
        if (lines.n) {
            sb_t l = SB_INIT;
            for (size_t i = 0; i < lines.n && i < 3; i++) {
                char *f = display_fragment(lines.v[i]);
                if (i) sb_append(&l, ", ");
                sb_append(&l, f);
                free(f);
            }
            free(missing);
            missing = xasprintf("\nUnmarked MATCH lines must already exist in the file; %s%s %s not. Copy real lines "
                                "from the file, and mark new lines to insert with ＋.",
                                sb_cstr(&l), lines.n > 3 ? ", …" : "", lines.n == 1 ? "does" : "do");
            sb_free(&l);
        }
        strvec_free(&lines);
    }
    char *correction;
    if (!occ->n && closest.score < 0.35 && *closest.text) {
        /* replacen(literal, closest, 1) */
        const char *hit = strstr(op->pattern_text, literal);
        char *corrected = hit ? xasprintf("%.*s%s%s", (int)(hit - op->pattern_text), op->pattern_text, closest.text,
                                          hit + strlen(literal))
                              : xstrdup(op->pattern_text);
        if (!*literal) {
            free(corrected);
            corrected = xasprintf("%s%s", closest.text, op->pattern_text);
        }
        char *payload = sl_operation_payload(op, path, op->all, corrected);
        correction = xasprintf("Copy-ready corrected operation:\n%s", payload);
        free(payload);
        free(corrected);
    } else {
        correction = xstrdup("No copy-ready correction — the closest current text is only a fuzzy match. Re-read the "
                             "region above and rebuild *** Find from the exact current text.");
    }
    char *preview = numbered_preview(content, offset);
    char *msg = xasprintf("%s%s\nCurrent file content near the closest match (no re-read needed):\n%s\n%s", first, missing,
                          preview, correction);
    free(preview);
    free(correction);
    free(missing);
    free(first);
    free(closest.text);
    for (size_t i = 0; i < nl; i++) vec_free(&found[i]);
    free(found);
    free(texts);
    free(needles);
    return sl_err(SL_K_MATCH, msg);
}

static bool caps_equal_across(const cands_t *c, size_t index) {
    for (size_t i = 0; i < c->n; i++)
        if (strcmp(c->v[i].caps.v[index], c->v[0].caps.v[index]) != 0) return false;
    return true;
}

static bool same_rewrite_for_all(const ppat_t *p, const sop_t *op, const cands_t *c) {
    switch (op->rw.kind) {
    case RW_INSERT:
    case RW_CUT:
    case RW_PASTE: return true;
    case RW_EXPLICIT: {
        size_t gaps = str_count(op->rw.text, SL_GAP);
        for (size_t i = 0; i < p->selected_caps.n && i < gaps; i++)
            if (!caps_equal_across(c, p->selected_caps.v[i])) return false;
        return true;
    }
    default:
        for (size_t r = 0; r < op->rw.repl.n; r++) {
            if (r >= p->pairs.n) return false;
            const spair_t *pr = &p->pairs.v[r];
            size_t gaps = str_count(op->rw.repl.v[r], SL_GAP);
            for (size_t i = 0; i < pr->caps.n && i < gaps; i++)
                if (!caps_equal_across(c, pr->caps.v[i])) return false;
        }
        return true;
    }
}

/* for an `all` operation whose Find is one bare identifier, drop the matches inside a longer identifier */
static void retain_whole_words(const char *content, const char *find, cands_t *c) {
    char *t = sl_trim(find);
    size_t n = strlen(t);
    bool ident = n > 0;
    for (size_t i = 0; i < n && ident;) {
        uint32_t cp;
        int k = utf8_decode(t + i, n - i, &cp);
        ident = i == 0 ? (sl_alpha(cp) || cp == '_' || cp == '$') : sl_ident_char(cp);
        i += (size_t)k;
    }
    free(t);
    if (!ident) return;
    size_t w = 0;
    for (size_t i = 0; i < c->n; i++) {
        cand_t *x = &c->v[i];
        size_t len = x->match_end - x->match_start;
        const char *m = content + x->match_start;
        size_t lead = sl_lead_ws(m, len);
        size_t start = x->match_start + lead;
        size_t end = x->match_start + (lead == len ? 0 : len - sl_trail_ws(m, len));
        if (lead == len) end = x->match_start;
        uint32_t before = start ? sl_last_cp(content, start) : 0, after = sl_first_cp(content + end);
        bool keep = !(start && sl_ident_char(before)) && !(after && sl_ident_char(after));
        if (keep) c->v[w++] = *x;
        else sl_cand_free(x);
    }
    c->n = w;
}

static void full_line_deletion(const char *content, size_t start, size_t end, size_t *os, size_t *oe);

/* removing either range leaves identical bytes */
static bool same_deletion(const char *content, span_t x, span_t y) {
    if (x.b - x.a != y.b - y.a) return false;
    size_t l1 = MAX(x.a, y.a) - MIN(x.a, y.a), l2 = MAX(x.b, y.b) - MIN(x.b, y.b);
    return l1 == l2 && !memcmp(content + MIN(x.a, y.a), content + MIN(x.b, y.b), l1);
}

static void keep_first(cands_t *c) {
    for (size_t i = 1; i < c->n; i++) sl_cand_free(&c->v[i]);
    c->n = MIN(c->n, (size_t)1);
}

bool sl_locate(hay_t *h, const ppat_t *p, const sop_t *op, size_t number, const char *path, const span_t *excl,
               size_t nexcl, cands_t *out, serr_t *err) {
    const char *content = h->content;
    const ntext_t *n = sl_hay_norm(h);
    memset(out, 0, sizeof *out);
    bool marker_op = sl_has_marker_lines(op->source_pattern_text);
    bool has_block = false;
    for (size_t i = 0; i < p->tokens.n; i++) has_block |= p->tokens.v[i].gap && p->tokens.v[i].has_block;
    /* A three-line range names its closing line. Never turn it back into an unrestricted gap after the closing-line
     * checks reject every match, unless that line is distinctive text the file holds once: then no nested or continued
     * closer can stand in for it, wherever in its line the Find quoted it. A bare `}` never qualifies, even when
     * `} else {` is its only occurrence. */
    bool short_block = false, unique_closer = false;
    if (has_block && !marker_op && !p->pairs.n && p->tokens.n == 3 && !p->tokens.v[0].gap && p->tokens.v[1].gap &&
        !p->tokens.v[2].gap && !p->edge_lead && !p->edge_trail) {
        char *a = sl_trim(p->tokens.v[0].text), *b = sl_trim(p->tokens.v[2].text);
        short_block = !strchr(a, '\n') && !strchr(b, '\n');
        free(a);
        free(b);
    }
    if (short_block) {
        const char *closer = p->tokens.v[2].norm;
        if (strlen(closer) >= 8 && visible_identifier(closer)) {
            occs_t occ = exact_occurrences(n->text, n->n, closer);
            unique_closer = occ.n == 1;
            vec_free(&occ);
        }
    }
    cands_t result = {0};
    bool overflow = false;
#define TOO_BROAD()                                                                                                    \
    do {                                                                                                               \
        sl_cands_free(&result);                                                                                        \
        *err = sl_errf(SL_K_MATCH, "Operation %zu pattern is too broad; add another distinctive " SL_GAP " fragment.", \
                       number);                                                                                        \
        return false;                                                                                                  \
    } while (0)
    for (int strict = 1; strict >= 0; strict--) {
        if (strict && !has_block) continue;
        sl_cands_free(&result);
        cands_t raw = collect_candidates(content, n, p, MODE_RAW, false, strict, &overflow);
        if (overflow) {
            sl_cands_free(&raw);
            TOO_BROAD();
        }
        if (!raw.n && !short_block && p->has_fallback) {
            occs_t exact = exact_occurrences(n->text, n->n, p->fb_norm);
            if (exact.n && (op->all || exact.n == 1)) {
                size_t fbl = strlen(p->fb_norm);
                for (size_t i = 0; i < exact.n; i++) {
                    occ_t o = exact.v[i];
                    cand_t c;
                    memset(&c, 0, sizeof c);
                    c.match_start = src_start(n, o.start, 0);
                    c.match_end = src_end(n, o.end, strlen(content));
                    size_t fs = o.start + p->fb_start, fe = o.start + p->fb_end;
                    c.start = p->fb_start == fbl ? c.match_end : src_start(n, fs, c.match_end);
                    c.end = p->fb_end == fbl     ? c.match_end
                            : p->fb_insertion   ? src_start(n, fe, c.match_end)
                                                : src_end(n, fe, c.match_end);
                    if (p->pairs.n == 1) {
                        span_t sp = {c.start, c.end};
                        vec_push(&c.spans, sp);
                    }
                    vec_push(&c.tuple, o.start);
                    c.literal_gaps = true;
                    vec_push(out, c);
                    if (!op->all) break;
                }
                vec_free(&exact);
                sl_cands_free(&raw);
                return true;
            }
            vec_free(&exact);
        }
        if (!raw.n) {
            sl_cands_free(&raw);
            result = collect_candidates(content, n, p, MODE_NORMALIZED, false, strict, &overflow);
        } else {
            result = raw;
        }
        if (!result.n && !overflow && !marker_op) {
            sl_cands_free(&result);
            result = collect_candidates(content, n, p, MODE_FUZZY, false, strict, &overflow);
            if (!result.n && !overflow && !op->all) {
                bool pov;
                cands_t punct = collect_candidates(content, n, p, MODE_FUZZY, true, strict, &pov);
                if (!pov && punct.n == 1) {
                    sl_cands_free(&result);
                    result = punct;
                } else {
                    sl_cands_free(&punct);
                }
            }
        }
        if (overflow) TOO_BROAD();
        if ((short_block && !unique_closer) || result.n) break;
    }
#undef TOO_BROAD
    if (nexcl && result.n > 1) {
        bool *freed = xcalloc(result.n, sizeof(bool));
        size_t free_n = 0;
        for (size_t i = 0; i < result.n; i++) {
            bool hit = false;
            for (size_t k = 0; k < nexcl && !hit; k++)
                hit = result.v[i].match_start < excl[k].b && excl[k].a < result.v[i].match_end;
            freed[i] = !hit;
            free_n += !hit;
        }
        if (free_n) {
            size_t w = 0;
            for (size_t i = 0; i < result.n; i++) {
                if (freed[i]) result.v[w++] = result.v[i];
                else sl_cand_free(&result.v[i]);
            }
            result.n = w;
        }
        free(freed);
    }
    if (op->all) {
        /* only an authored rename requests identifier boundaries */
        if (!op->desired_state) retain_whole_words(content, op->pattern_text, &result);
        if (result.n) {
            *out = result;
            return true;
        }
    }
    if (result.n == 1) {
        *out = result;
        return true;
    }
    if (!result.n) {
        vec_free(&result);
        *err = no_match_error(h, p, op, number, path);
        return false;
    }
    bool deletion = op->rw.kind == RW_EXPLICIT   ? sl_blank(op->rw.text) && !p->insertion
                    : op->rw.kind == RW_INLINE ? true
                                               : false;
    if (op->rw.kind == RW_INLINE)
        for (size_t i = 0; i < op->rw.repl.n; i++) deletion &= !*op->rw.repl.v[i];
    if (deletion && result.n <= 4 && !op->desired_state) {
        /* compare the actual removal, including blank-line cleanup */
        bool special = false;
        for (size_t i = 0; i < p->pairs.n; i++) special |= p->pairs.v[i].gap_only || p->pairs.v[i].line_insertion;
        if (p->pairs.n <= 1 && !special) {
            span_t first;
            full_line_deletion(content, result.v[0].start, result.v[0].end, &first.a, &first.b);
            bool all_same = true;
            for (size_t i = 1; i < result.n && all_same; i++) {
                span_t o;
                full_line_deletion(content, result.v[i].start, result.v[i].end, &o.a, &o.b);
                all_same = same_deletion(content, first, o);
            }
            if (all_same) {
                keep_first(&result);
                *out = result;
                return true;
            }
        }
    } else if (!deletion && result.n <= 4 && !op->desired_state && (op->rw.kind == RW_EXPLICIT || op->rw.kind == RW_INLINE)) {
        strvec_t outcomes = {0};
        for (size_t i = 0; i < result.n; i++) {
            const cand_t *c = &result.v[i];
            char *o;
            if (op->rw.kind == RW_EXPLICIT) {
                o = xasprintf("%.*s%s%s", (int)c->start, content, op->rw.text, content + c->end);
            } else {
                /* replace spans from the last start backwards */
                size_t ns = MIN(c->spans.n, op->rw.repl.n);
                sizes_t order = {0};
                for (size_t k = 0; k < ns; k++) vec_push(&order, k);
                for (size_t a = 1; a < order.n; a++)
                    for (size_t b = a; b > 0 && c->spans.v[order.v[b - 1]].a < c->spans.v[order.v[b]].a; b--) {
                        size_t t = order.v[b];
                        order.v[b] = order.v[b - 1];
                        order.v[b - 1] = t;
                    }
                o = xstrdup(content);
                for (size_t k = 0; k < order.n; k++) {
                    span_t sp = c->spans.v[order.v[k]];
                    char *x = xasprintf("%.*s%s%s", (int)sp.a, o, op->rw.repl.v[order.v[k]], o + sp.b);
                    free(o);
                    o = x;
                }
                vec_free(&order);
            }
            char *no = sl_norm(o);
            free(o);
            if (!strvec_contains(&outcomes, no)) strvec_push(&outcomes, no);
            free(no);
        }
        bool one = outcomes.n == 1;
        strvec_free(&outcomes);
        if (one) {
            keep_first(&result);
            *out = result;
            return true;
        }
    }
    sb_t retries = SB_INIT;
    for (size_t i = 0; i < result.n && i < 2; i++) {
        char *payload = sl_operation_payload(op, path, false, NULL);
        if (i) sb_append(&retries, "\n\n");
        sb_appendf(&retries, "Near line %zu:\n%s", line_number_at(content, result.v[i].start), payload);
        free(payload);
    }
    char *all_retry = xstrdup("");
    if (same_rewrite_for_all(p, op, &result)) {
        char *payload = sl_operation_payload(op, path, true, NULL);
        free(all_retry);
        all_retry = xasprintf("\n\nAll candidates receive the same rewrite; retry every match:\n%s", payload);
        free(payload);
    }
    *err = sl_errf(SL_K_MATCH,
                   "Operation %zu is ambiguous: %zu ordered tuples match.\n\nAdd context that only the intended match "
                   "has — one of these:\n\n%s%s",
                   number, result.n, sb_cstr(&retries), all_retry);
    sb_free(&retries);
    free(all_retry);
    sl_cands_free(&result);
    return false;
}

char *sl_closest_desired_block(const char *content, const char *stated_text) {
    char *stated = sl_norm(stated_text);
    size_t sl = strlen(stated);
    char *result = NULL;
    if (sl < 12 || sl > 1000) goto out;
    size_t count = str_count(stated_text, "\n") + 1;
    strvec_t lines = sl_split(content);
    if (lines.n < count) {
        strvec_free(&lines);
        goto out;
    }
    sb_t normalized = SB_INIT;
    sizes_t ls = {0};
    for (size_t i = 0; i < lines.n; i++) {
        vec_push(&ls, normalized.len);
        char *nl = sl_norm(lines.v[i]);
        sb_append(&normalized, nl);
        free(nl);
    }
    vec_push(&ls, normalized.len);
    size_t sn;
    uint32_t *sc = decode_n(stated, sl, &sn);
    pdist_t d;
    pdist_init(&d, sc, sn);
    free(sc);
    size_t windows = lines.n - count + 1;
    double *scores = xmalloc(windows * sizeof(double));
    const char *nt = sb_cstr(&normalized);
    for (size_t index = 0; index < windows; index++) {
        size_t a = ls.v[index], b = ls.v[index + count], cl = b - a;
        const char *cur = nt + a;
        size_t mx = MAX(MAX(sl, cl), (size_t)1);
        bool affix = (cl <= sl && !memcmp(stated, cur, cl)) || (sl <= cl && !memcmp(cur, stated, sl)) ||
                     (cl <= sl && !memcmp(stated + sl - cl, cur, cl)) || (sl <= cl && !memcmp(cur + cl - sl, stated, sl));
        double diff = (double)(cl > sl ? cl - sl : sl - cl) / (double)mx;
        if (!cl || affix || diff > 0.35) scores[index] = 1.0;
        else {
            size_t cn;
            uint32_t *cc = decode_n(cur, cl, &cn);
            scores[index] = (double)pdist_distance(&d, cc, cn) / (double)mx;
            free(cc);
        }
    }
    size_t best = 0;
    for (size_t i = 1; i < windows; i++)
        if (scores[i] < scores[best]) best = i;
    bool ok = !(scores[best] == 0.0 || scores[best] > 0.35);
    for (size_t i = 0; i < windows && ok; i++) {
        size_t dist = i > best ? i - best : best - i;
        if (dist >= count && scores[i] - scores[best] < 0.1) ok = false;
    }
    if (ok) result = join_strs(lines.v + best, count, "\n");
    free(scores);
    pdist_free(&d);
    vec_free(&ls);
    sb_free(&normalized);
    strvec_free(&lines);
out:
    free(stated);
    return result;
}

bool sl_is_diff_shaped(const char *pattern) {
    if (strstr(pattern, SL_SEL_OPEN)) return false;
    strvec_t lines = sl_lines(pattern);
    bool marker = false, minus = false, other = false;
    for (size_t i = 0; i < lines.n; i++) {
        const char *l = lines.v[i];
        const char *ts = sl_trim_start(l);
        marker |= str_starts(ts, "＋") || str_starts(ts, "－");
        minus |= l[0] == '-' && !str_starts(l, "---");
        bool sp = false;
        if (l[0] == ' ' && l[1]) {
            uint32_t c = sl_first_cp(l + 1);
            sp = !sl_ws(c);
        }
        other |= (l[0] == '+' && !str_starts(l, "+++")) || str_starts(sl_trim_start(l), "@@") || sp;
    }
    strvec_free(&lines);
    return !marker && minus && other;
}

static char *diff_build(const strvec_t *lines, bool strip_space) {
    strvec_t out = {0};
    size_t index = 0;
    while (index < lines->n) {
        const char *line = lines->v[index];
        if (str_starts(line, "---") || str_starts(line, "+++")) {
            index++;
            continue;
        }
        if (str_starts(sl_trim_start(line), "@@")) {
            char *t = sl_trim(line);
            bool at = str_starts(t, "@@");
            free(t);
            if (at) {
                strvec_push(&out, SL_GAP);
                index++;
                continue;
            }
        }
        if (line[0] == '-') {
            strvec_t removed = {0}, added = {0};
            while (index < lines->n && lines->v[index][0] == '-' && !str_starts(lines->v[index], "---"))
                strvec_push(&removed, lines->v[index++] + 1);
            while (index < lines->n && lines->v[index][0] == '+' && !str_starts(lines->v[index], "+++"))
                strvec_push(&added, lines->v[index++] + 1);
            char *r = strvec_join(&removed, "\n"), *a = strvec_join(&added, "\n");
            strvec_push_own(&out, xasprintf(SL_SEL_OPEN "%s" SL_SEL_DIV "%s" SL_SEL_CLOSE, r, a));
            free(r);
            free(a);
            strvec_free(&removed);
            strvec_free(&added);
            continue;
        }
        if (line[0] == '+') {
            strvec_t added = {0};
            while (index < lines->n && lines->v[index][0] == '+' && !str_starts(lines->v[index], "+++"))
                strvec_push(&added, lines->v[index++] + 1);
            const char *prev = out.n ? out.v[out.n - 1] : NULL;
            if (prev && strcmp(prev, SL_GAP) != 0 && !strstr(prev, SL_SEL_OPEN) && !sl_blank(prev)) {
                strvec_t both = {0};
                strvec_push(&both, prev);
                for (size_t i = 0; i < added.n; i++) strvec_push(&both, added.v[i]);
                char *a = strvec_join(&both, "\n");
                strvec_free(&both);
                char *n = xasprintf(SL_SEL_OPEN "%s" SL_SEL_DIV "%s" SL_SEL_CLOSE, prev, a);
                free(a);
                free(out.v[out.n - 1]);
                out.v[out.n - 1] = n;
            } else {
                for (size_t i = 0; i < added.n; i++) strvec_push_own(&out, xasprintf("＋%s", added.v[i]));
            }
            strvec_free(&added);
            continue;
        }
        strvec_push(&out, strip_space && line[0] == ' ' ? line + 1 : line);
        index++;
    }
    char *r = strvec_join(&out, "\n");
    strvec_free(&out);
    return r;
}

strvec_t sl_diff_shaped_candidates(const char *pattern) {
    strvec_t r = {0};
    if (!sl_is_diff_shaped(pattern)) return r;
    strvec_t lines = sl_lines(pattern);
    char *spaced = diff_build(&lines, true), *plain = diff_build(&lines, false);
    strvec_push_own(&r, spaced);
    if (strcmp(spaced, plain) != 0) strvec_push_own(&r, plain);
    else free(plain);
    strvec_free(&lines);
    return r;
}

/* ======================================================================================
 * rewrites
 * ====================================================================================== */

/* drop the `*** Replace` ellipses that re-emit `*** Find`'s open edges (owned) */
static char *strip_edge_gaps(const char *rewrite, bool lead, bool trail, size_t inner) {
    char *text = xstrdup(rewrite);
    size_t gl = strlen(SL_GAP);
    if (lead) {
        size_t len = strlen(text), at = sl_lead_ws(text, len);
        if (str_starts(text + at, SL_GAP)) {
            size_t after = at + gl, line_end = line_end_of(text, after);
            char *stripped;
            if (sl_blankn(text + after, line_end - after)) {
                size_t ls = line_start_of(text, at);
                stripped = xasprintf("%.*s%s", (int)ls, text, text + MIN(line_end + 1, len));
            } else {
                stripped = xasprintf("%.*s%s", (int)at, text, text + after);
            }
            /* a rewrite that is nothing but edge ellipses is context elision, not a deletion */
            if (sl_blank(stripped)) free(stripped);
            else {
                free(text);
                text = stripped;
            }
        }
    }
    if (trail && str_count(text, SL_GAP) > inner) {
        size_t end = sl_trim_end_len(text);
        if (end >= gl && !memcmp(text + end - gl, SL_GAP, gl)) {
            size_t at = end - gl, ls = line_start_of(text, at), cut;
            if (sl_blankn(text + ls, at - ls)) {
                if (ls > 0 && text[ls - 1] == '\n') {
                    cut = ls - 1;
                    if (cut > 0 && text[cut - 1] == '\r') cut--;
                } else {
                    cut = ls;
                }
            } else {
                cut = at;
            }
            char *stripped = xstrndup(text, cut);
            if (sl_blank(stripped)) free(stripped);
            else {
                free(text);
                text = stripped;
            }
        }
    }
    return text;
}

static bool render_rewrite(const char *rewrite0, const sizes_t *indices, const strvec_t *caps, bool lead, bool trail,
                           size_t number, char **out, serr_t *err) {
    if (strstr(rewrite0, SL_SEL_OPEN) || strstr(rewrite0, SL_SEL_CLOSE)) {
        *err = sl_errf(SL_K_MATCH,
                       "Operation %zu has selection markers in *** Replace; *** Find is current text, *** Replace is "
                       "final text.",
                       number);
        return false;
    }
    size_t ni = indices ? indices->n : 0;
    char *rewrite = strip_edge_gaps(rewrite0, lead, trail, ni);
    sb_t r = SB_INIT;
    size_t marker = 0, index = 0, len = strlen(rewrite), gl = strlen(SL_GAP);
    while (index < len) {
        if (str_starts(rewrite + index, SL_GAP)) {
            size_t ls = line_start_of(rewrite, index), le = line_end_of(rewrite, index + gl);
            char *line = substr(rewrite, ls, le);
            bool whole = trimmed_eq_gap(line);
            free(line);
            if (marker >= ni) {
                if (whole) {
                    *err = sl_errf(SL_K_MATCH,
                                   "Operation %zu *** Replace has a whole-line " SL_GAP " with no *** Find gap to "
                                   "re-emit. *** Replace is final text written verbatim: type the elided lines out, "
                                   "or add a matching " SL_GAP " gap to *** Find. To write a literal " SL_GAP
                                   " line, use the write tool.",
                                   number);
                    sb_free(&r);
                    free(rewrite);
                    return false;
                }
                sb_append(&r, SL_GAP);
            } else {
                size_t ci = indices->v[marker];
                const char *capture = ci < caps->n ? caps->v[ci] : "";
                bool open_ended = whole || sl_blankn(rewrite + index + gl, le - index - gl);
                if (strchr(capture, '\n') && !open_ended) sb_append(&r, SL_GAP);
                else {
                    sb_append(&r, capture);
                    marker++;
                }
            }
            index += gl;
            continue;
        }
        size_t k = sl_cp_len(rewrite + index);
        sb_appendn(&r, rewrite + index, k);
        index += k;
    }
    free(rewrite);
    *out = sl_decode_literal_markers(sb_cstr(&r));
    sb_free(&r);
    return true;
}

static char *align_boundary_echoes(const char *content, const cand_t *c, const char *replacement) {
    if (!*replacement || (c->start == c->match_start && c->end == c->match_end)) return xstrdup(replacement);
    char *prefix = substr(content, c->match_start, c->start), *suffix = substr(content, c->end, c->match_end);
    ntext_t nr;
    sl_ntext(&nr, replacement);
    char *np = sl_norm(prefix), *ns = sl_norm(suffix);
    size_t npl = strlen(np), nsl = strlen(ns), rl = strlen(replacement);
    bool prefix_echo = npl >= 3 && str_starts(nr.text, np);
    bool suffix_echo = nsl && str_ends(nr.text, ns) && (nsl >= 3 || prefix_echo);
    char *res = NULL;
    if (!prefix_echo && !suffix_echo) goto plain;
    size_t from = 0, to = rl;
    if (prefix_echo) from = str_starts(replacement, prefix) ? strlen(prefix) : src_end(&nr, npl, rl);
    if (suffix_echo) to = str_ends(replacement, suffix) ? rl - strlen(suffix) : src_start(&nr, nr.n - nsl, rl);
    if (from > to) goto plain;
    {
        char *aligned = substr(replacement, from, to);
        size_t pl = strlen(prefix);
        if (pl && sl_ws(sl_last_cp(prefix, pl)) && *aligned && sl_ws(sl_first_cp(aligned))) {
            char *t = xstrdup(sl_trim_start(aligned));
            free(aligned);
            aligned = t;
        }
        size_t al = strlen(aligned);
        if (*suffix && sl_ws(sl_first_cp(suffix)) && al && sl_ws(sl_last_cp(aligned, al))) aligned[sl_trim_end_len(aligned)] = 0;
        res = aligned;
    }
    goto done;
plain:
    res = xstrdup(replacement);
done:
    free(prefix);
    free(suffix);
    free(np);
    free(ns);
    sl_ntext_free(&nr);
    return res;
}

static void full_line_deletion(const char *content, size_t start, size_t end, size_t *os, size_t *oe) {
    *os = start;
    *oe = end;
    if (start == end) return;
    size_t len = strlen(content);
    size_t ls = line_start_of(content, start);
    const char *nl = strchr(content + end, '\n');
    size_t le = nl ? (size_t)(nl - content) : len;
    if (!sl_only_hws(content, ls, start) || !sl_only_hws(content, end, le)) return;
    size_t s = ls, e = nl ? le + 1 : le;
    if (ls > 0 && e < len) {
        size_t pe = ls - 1, ps = line_start_of(content, pe);
        size_t ne = line_end_of(content, e);
        bool prev_blank = line_blank_range(content, ps, pe), next_blank = line_blank_range(content, e, ne);
        const char *nt = sl_trim_start(content + e);
        size_t ntl = (size_t)(nt - content);
        bool next_closes = ntl < ne && (*nt == ')' || *nt == ']' || *nt == '}');
        size_t pt = ps + (pe - ps) - sl_trail_ws(content + ps, pe - ps);
        bool prev_opens = pt > ps && (content[pt - 1] == '(' || content[pt - 1] == '{' || content[pt - 1] == '[');
        if (prev_blank && next_blank) e = MIN(ne + 1, len);
        else if (prev_blank && next_closes) s = ps;
        else if (next_blank && prev_opens) e = MIN(ne + 1, len);
    } else if (ls > 0 && e >= len) {
        size_t pe = ls - 1, ps = line_start_of(content, pe);
        if (line_blank_range(content, ps, pe)) s = ps;
    } else if (ls == 0 && e < len) {
        /* at the head of the file the blank line that set the lines apart follows them */
        size_t ne = line_end_of(content, e);
        if (line_blank_range(content, e, ne)) e = MIN(ne + 1, len);
    }
    *os = s;
    *oe = e;
}

static size_t snap_line_insertion_offset(const char *content, size_t offset, bool hop_blank) {
    size_t ls = line_start_of(content, offset);
    if (!sl_only_hws(content, ls, offset)) return offset;
    while (hop_blank && ls > 0) {
        size_t pe = ls - 1, ps = line_start_of(content, pe);
        if (!sl_only_hws(content, ps, pe)) break;
        ls = ps;
    }
    return ls;
}

static char *frame_line_insertion(const char *content, size_t offset, const char *desired, bool blank_separated) {
    if (!*desired) return xstrdup("");
    size_t len = strlen(content);
    if (offset > 0 && offset == len && content[offset - 1] != '\n')
        return desired[0] == '\n' ? xstrdup(desired) : xasprintf("\n%s", desired);
    char *framed = str_ends(desired, "\n") ? xstrdup(desired) : xasprintf("%s\n", desired);
    if (blank_separated && content[offset] != '\n' && !str_ends(framed, "\n\n")) {
        char *f = xasprintf("%s\n", framed);
        free(framed);
        framed = f;
    }
    return framed;
}

static bool rewrite_proves_whole_span(const char *content, const cand_t *c, const char *rewrite) {
    char *nr = sl_norm(rewrite);
    strvec_t contexts = {0};
    for (size_t i = 0; i + 1 < c->spans.n; i++) {
        char *ctx = substr(content, c->spans.v[i].b, c->spans.v[i + 1].a);
        char *n = sl_norm(ctx);
        free(ctx);
        if (*n) strvec_push_own(&contexts, n);
        else free(n);
    }
    bool ok = contexts.n > 0;
    size_t from = 0;
    for (size_t i = 0; i < contexts.n && ok; i++) {
        const char *f = strstr(nr + from, contexts.v[i]);
        if (!f) ok = false;
        else from = (size_t)(f - nr) + strlen(contexts.v[i]);
    }
    strvec_free(&contexts);
    free(nr);
    return ok;
}

static char *rewrite_selection_spans(const char *content, const cand_t *c, const strvec_t *repl) {
    char *rewritten = substr(content, c->start, c->end);
    size_t n = MIN(c->spans.n, repl->n);
    sizes_t order = {0};
    for (size_t k = 0; k < n; k++) vec_push(&order, k);
    for (size_t a = 1; a < order.n; a++)
        for (size_t b = a; b > 0 && c->spans.v[order.v[b - 1]].a < c->spans.v[order.v[b]].a; b--) {
            size_t t = order.v[b];
            order.v[b] = order.v[b - 1];
            order.v[b - 1] = t;
        }
    for (size_t k = 0; k < order.n; k++) {
        span_t sp = c->spans.v[order.v[k]];
        char *x = xasprintf("%.*s%s%s", (int)(sp.a - c->start), rewritten, repl->v[order.v[k]], rewritten + (sp.b - c->start));
        free(rewritten);
        rewritten = x;
    }
    vec_free(&order);
    return rewritten;
}

static bool positional_rewrite_segments(const char *rewrite, size_t count, bool pattern_has_gaps, strvec_t *out) {
    strvec_t lines = sl_split(rewrite);
    bool gap_line = false;
    for (size_t i = 0; i < lines.n && !gap_line; i++) gap_line = trimmed_eq_gap(lines.v[i]);
    memset(out, 0, sizeof *out);
    bool ok = false;
    if (gap_line) {
        if (!pattern_has_gaps) {
            strvec_t groups = {0};
            sb_t g = SB_INIT;
            bool first = true;
            for (size_t i = 0; i < lines.n; i++) {
                if (trimmed_eq_gap(lines.v[i])) {
                    strvec_push_own(&groups, sb_detach(&g));
                    first = true;
                } else {
                    if (!first) sb_putc(&g, '\n');
                    sb_append(&g, lines.v[i]);
                    first = false;
                }
            }
            strvec_push_own(&groups, sb_detach(&g));
            if (groups.n == count) {
                *out = groups;
                ok = true;
            } else {
                strvec_free(&groups);
            }
        }
    } else if (lines.n == count) {
        *out = lines;
        memset(&lines, 0, sizeof lines);
        ok = true;
    } else if (!strchr(rewrite, '\n')) {
        strvec_t segs = str_split(rewrite, SL_GAP);
        if (segs.n == count) {
            *out = segs;
            ok = true;
        } else {
            strvec_free(&segs);
        }
    }
    strvec_free(&lines);
    return ok;
}

/* prepare_inline: the candidate narrowed to one selection, its replacement, and the deleted text (owned, or NULL) */
static bool prepare_inline(const char *content, const cand_t *located, span_t span, const spair_t *sel, const char *rewrite,
                           bool lead, bool trail, size_t number, bool lenient, cand_t *cand, char **replacement,
                           char **deleted, serr_t *err) {
    size_t start = span.a, end = span.b;
    if (sel->gap_only) {
        const char *nl = strchr(content + start, '\n');
        if (nl && (size_t)(nl - content) < end) end = (size_t)(nl - content);
        while (start < end && (content[start] == ' ' || content[start] == '\t')) start++;
        while (end > start && (content[end - 1] == ' ' || content[end - 1] == '\t')) end--;
    }
    if (sel->line_insertion && start == end && lenient) {
        start = snap_line_insertion_offset(content, start, rewrite[0] != '\n');
        end = start;
    }
    *cand = sl_cand_clone(located);
    cand->start = cand->match_start = start;
    cand->end = cand->match_end = end;
    bool stripped_blank = start == end && rewrite[0] == '\n' && start > 0 && content[start - 1] == '\n';
    const char *desired = stripped_blank ? rewrite + 1 : rewrite;
    bool blank_separated = stripped_blank && start >= 2 && content[start - 2] == '\n';
    char *framed = sel->line_insertion ? frame_line_insertion(content, start, desired, blank_separated) : xstrdup(desired);
    bool ok = render_rewrite(framed, &sel->caps, &cand->caps, lead, trail, number, replacement, err);
    free(framed);
    *deleted = NULL;
    if (!ok) {
        sl_cand_free(cand);
        return false;
    }
    if (!**replacement && start != end) {
        *deleted = substr(content, start, end);
        full_line_deletion(content, cand->start, cand->end, &cand->start, &cand->end);
    }
    return true;
}

/* ======================================================================================
 * pattern recoveries
 * ====================================================================================== */

static char *drop_selection_echoes(const char *pattern) {
    sb_t result = SB_INIT;
    size_t run_start = 0, index = 0, len = strlen(pattern), gl = strlen(SL_GAP), ol = strlen(SL_SEL_OPEN),
           cl = strlen(SL_SEL_CLOSE);
    bool changed = false;
    while (index < len) {
        if (str_starts(pattern + index, SL_GAP)) {
            sb_appendn(&result, pattern + run_start, index + gl - run_start);
            index += gl;
            run_start = index;
            continue;
        }
        if (!str_starts(pattern + index, SL_SEL_OPEN)) {
            index += sl_cp_len(pattern + index);
            continue;
        }
        const char *c = strstr(pattern + index + ol, SL_SEL_CLOSE);
        if (!c) {
            sb_free(&result);
            return NULL;
        }
        size_t close = (size_t)(c - pattern);
        char *selected = substr(pattern, index + ol, close);
        char *run = substr(pattern, run_start, index);
        ntext_t nrun;
        sl_ntext(&nrun, run);
        char *old = sl_norm(selected);
        size_t olen = strlen(old);
        if (olen && str_ends(nrun.text, old)) {
            size_t cut = nrun.starts[nrun.n - olen];
            sb_appendn(&result, pattern + run_start, cut);
            changed = true;
        } else {
            sb_append(&result, run);
        }
        sb_appendn(&result, pattern + index, close + cl - index);
        free(selected);
        free(run);
        free(old);
        sl_ntext_free(&nrun);
        index = close + cl;
        run_start = index;
    }
    sb_append(&result, pattern + run_start);
    if (!changed) {
        sb_free(&result);
        return NULL;
    }
    return sb_detach(&result);
}

static strvec_t echo_line_candidates(const char *pattern) {
    strvec_t lines = sl_split(pattern), result = {0};
    for (size_t index = 0; index + 1 < lines.n; index++) {
        const char *previous = lines.v[index], *line = lines.v[index + 1];
        if (!strstr(line, SL_SEL_OPEN) || strstr(previous, SL_SEL_OPEN) || strstr(previous, SL_GAP) || sl_blank(previous))
            continue;
        char *without = sl_strip_markers(line);
        char *a = sl_norm(without), *b = sl_norm(previous);
        if (!strcmp(a, b)) {
            sb_t c = SB_INIT;
            bool first = true;
            for (size_t i = 0; i < lines.n; i++) {
                if (i == index) continue;
                if (!first) sb_putc(&c, '\n');
                sb_append(&c, lines.v[i]);
                first = false;
            }
            strvec_push_own(&result, sb_detach(&c));
        }
        free(without);
        free(a);
        free(b);
    }
    strvec_free(&lines);
    return result;
}

static char *trailing_selection_candidate(const char *pattern) {
    strvec_t lines = sl_split(pattern);
    bool changed = false;
    size_t ol = strlen(SL_SEL_OPEN), cl = strlen(SL_SEL_CLOSE);
    for (size_t i = 0; i < lines.n; i++) {
        const char *line = lines.v[i];
        const char *o = NULL;
        for (const char *p = strstr(line, SL_SEL_OPEN); p; p = strstr(p + 1, SL_SEL_OPEN)) o = p;
        if (!o) continue;
        size_t open = (size_t)(o - line);
        const char *c = strstr(line + open + ol, SL_SEL_CLOSE);
        if (!c) continue;
        size_t close = (size_t)(c - line);
        char *head = xstrndup(line, open);
        bool skip = !sl_blank(line + close + cl) || sl_blank(head) || strstr(head, SL_SEL_OPEN) || strstr(head, SL_GAP);
        if (!skip) {
            char *old = substr(line, open + ol, close);
            ntext_t n;
            sl_ntext(&n, head);
            char *on = sl_norm(old);
            size_t onl = strlen(on);
            const char *f = strstr(n.text, on);
            if (f && onl && !strstr(f + onl, on)) {
                size_t found = (size_t)(f - n.text);
                size_t rs = n.starts[found], re = n.ends[found + onl - 1];
                char *nl = xasprintf("%.*s" SL_SEL_OPEN "%.*s" SL_SEL_CLOSE "%.*s%s", (int)rs, line, (int)(re - rs),
                                     line + rs, (int)(open - re), line + re, line + close + cl);
                free(lines.v[i]);
                lines.v[i] = nl;
                changed = true;
            }
            free(on);
            sl_ntext_free(&n);
            free(old);
        }
        free(head);
    }
    char *r = changed ? strvec_join(&lines, "\n") : NULL;
    strvec_free(&lines);
    return r;
}

static void push_candidate(strvec_t *result, const char *pattern, char *cand) {
    if (cand && strcmp(cand, pattern) != 0 && !strvec_contains(result, cand)) strvec_push(result, cand);
    free(cand);
}

static char *gap_joined_lines(const char *text) {
    strvec_t lines = sl_lines(text), kept = {0};
    for (size_t i = 0; i < lines.n; i++)
        if (!sl_blank(lines.v[i])) strvec_push(&kept, lines.v[i]);
    bool sel = false;
    for (size_t i = 0; i < kept.n && !sel; i++) sel = strstr(kept.v[i], SL_SEL_OPEN) != NULL;
    char *r = kept.n >= 2 && sel ? strvec_join(&kept, "\n" SL_GAP "\n") : NULL;
    strvec_free(&lines);
    strvec_free(&kept);
    return r;
}

static strvec_t recover_pattern_candidates(const char *pattern, bool inline_) {
    strvec_t result = {0};
    push_candidate(&result, pattern, drop_selection_echoes(pattern));
    strvec_t echoes = echo_line_candidates(pattern);
    for (size_t i = 0; i < echoes.n; i++) push_candidate(&result, pattern, xstrdup(echoes.v[i]));
    strvec_free(&echoes);
    char *trailing = trailing_selection_candidate(pattern);
    push_candidate(&result, pattern, trailing ? xstrdup(trailing) : NULL);
    if (!strstr(pattern, SL_GAP) && inline_) push_candidate(&result, pattern, gap_joined_lines(pattern));
    if (trailing && !strstr(trailing, SL_GAP) && inline_) push_candidate(&result, pattern, gap_joined_lines(trailing));
    free(trailing);
    return result;
}

static bool punctuation_text(const char *t) {
    if (!*t) return false;
    size_t n = strlen(t);
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        i += (size_t)utf8_decode(t + i, n - i, &cp);
        if (sl_alnum(cp) || sl_ws(cp) || cp == '_' || cp == '$') return false;
    }
    return true;
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static char *repeat_cp(uint32_t cp, int n) {
    sb_t b = SB_INIT;
    for (int i = 0; i < n; i++) sb_append_utf8(&b, cp);
    return sb_detach(&b);
}

static sops_t punctuation_pair_variants(const sop_t *op) {
    sops_t variants = {0};
    if (op->rw.kind != RW_INLINE) return variants;
    const char *pt = op->pattern_text;
    size_t from = 0, si = 0, ol = strlen(SL_SEL_OPEN), cl = strlen(SL_SEL_CLOSE);
    const char *o;
    while ((o = strstr(pt + from, SL_SEL_OPEN))) {
        size_t ss = (size_t)(o - pt) + ol;
        const char *c = strstr(pt + ss, SL_SEL_CLOSE);
        if (!c) break;
        size_t close = (size_t)(c - pt);
        char *old = substr(pt, ss, close);
        const char *next = si < op->rw.repl.n ? op->rw.repl.v[si] : "";
        if (punctuation_text(old) && punctuation_text(next)) {
            size_t a, b;
            uint32_t *x = decode_n(old, strlen(old), &a), *y = decode_n(next, strlen(next), &b);
            uint32_t *chars = xmalloc((a + b + 1) * sizeof(uint32_t));
            memcpy(chars, x, a * sizeof(uint32_t));
            memcpy(chars + a, y, b * sizeof(uint32_t));
            xqsort(chars, a + b, sizeof(uint32_t), cmp_u32);
            size_t w = 0;
            for (size_t i = 0; i < a + b; i++)
                if (!w || chars[w - 1] != chars[i]) chars[w++] = chars[i];
            if (w == 2) {
                static const int lengths[] = {2, 1, 3};
                for (int li = 0; li < 3; li++)
                    for (int pi = 0; pi < 2; pi++) {
                        uint32_t left = pi ? chars[1] : chars[0], right = pi ? chars[0] : chars[1];
                        char *old_run = repeat_cp(left, lengths[li]), *next_run = repeat_cp(right, lengths[li]);
                        if (!strcmp(old_run, old) && !strcmp(next_run, next)) {
                            free(old_run);
                            free(next_run);
                            continue;
                        }
                        sop_t v = sl_op_clone(op);
                        free(v.pattern_text);
                        v.pattern_text = xasprintf("%.*s%s%s", (int)ss, pt, old_run, pt + close);
                        free(v.rw.repl.v[si]);
                        v.rw.repl.v[si] = next_run;
                        free(old_run);
                        vec_push(&variants, v);
                    }
            }
            free(chars);
            free(x);
            free(y);
        }
        free(old);
        si++;
        from = close + cl;
    }
    return variants;
}

/* the operation with a final `*** Replace` line `all` read as the every-match flag; only an ambiguous operation is
 * reread this way, so the reading replaces an error and never another applied edit */
static bool trailing_all_flag(const sop_t *op, size_t number, sop_t *out) {
    if (op->rw.kind != RW_EXPLICIT || op->all) return false;
    size_t te = sl_trim_end_len(op->rw.text);
    const char *nl = NULL;
    for (size_t i = te; i-- > 0;)
        if (op->rw.text[i] == '\n') {
            nl = op->rw.text + i;
            break;
        }
    if (!nl) return false;
    char *flag = sl_trimn(nl + 1, (size_t)(op->rw.text + te - nl - 1));
    bool is_all = !strcasecmp(flag, "all");
    free(flag);
    if (!is_all) return false;
    *out = sl_op_clone(op);
    out->all = true;
    free(out->rw.text);
    out->rw.text = xstrndup(op->rw.text, (size_t)(nl - op->rw.text));
    free(out->recovery_note);
    out->recovery_note = xasprintf("Note: operation %zu's *** Replace ended with a line `all`; it was read as the "
                                   "every-match flag, not text. Write *** Find all.",
                                   number);
    return true;
}

/* ======================================================================================
 * Block selectors
 * ====================================================================================== */

/* SupportLang::from_path: 0 = none, 1 = brace/default, 2 = indentation, 3 = markdown */
enum { LANG_NONE, LANG_BRACE, LANG_INDENT, LANG_MARKDOWN };

static int lang_of(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *name = slash ? slash + 1 : path;
#ifdef _WIN32
    const char *bs = strrchr(name, '\\');
    if (bs) name = bs + 1;
#endif
    if (!strcmp(name, "Makefile") || !strcmp(name, "makefile") || !strcmp(name, "GNUmakefile")) return LANG_INDENT;
    if (!strcmp(name, "Justfile") || !strcmp(name, "justfile")) return LANG_INDENT;
    if (!strcmp(name, "CMakeLists.txt")) return LANG_BRACE;
    if (!strcmp(name, "Dockerfile") || !strcmp(name, "dockerfile") || str_starts(name, "Dockerfile.") ||
        str_starts(name, "dockerfile.") || !strcmp(name, "Containerfile") || !strcmp(name, "containerfile"))
        return LANG_INDENT;
    if (!strcmp(name, ".emacs")) return LANG_BRACE;
    const char *stem = name[0] == '.' ? name + 1 : name;
    static const char *const rc[] = {"zshrc",       "zshenv",       "zprofile",     "zlogin",      "zlogout",
                                     "zsh_aliases", "bashrc",       "bash_profile", "bash_login",  "bash_logout",
                                     "bash_aliases", "profile",     "kshrc",        "mkshrc",      "shrc"};
    for (size_t i = 0; i < ARRAY_LEN(rc); i++)
        if (!strcmp(stem, rc[i])) return LANG_BRACE;
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name) return LANG_NONE;
    const char *ext = dot + 1;
    if (!strcmp(ext, "C") || !strcmp(ext, "H")) return LANG_BRACE;
    static const char *const indent[] = {"py", "py3", "pyi", "yaml", "yml", "mk", "mak", "hs", "star", "bzl", "nix"};
    for (size_t i = 0; i < ARRAY_LEN(indent); i++)
        if (!strcasecmp(ext, indent[i])) return LANG_INDENT;
    static const char *const md[] = {"md", "markdown", "mdx"};
    for (size_t i = 0; i < ARRAY_LEN(md); i++)
        if (!strcasecmp(ext, md[i])) return LANG_MARKDOWN;
    static const char *const brace[] = {
        "astro", "bash",  "bats",  "cgi",   "command", "env",   "fcgi",    "ksh",     "sh",    "tmux",   "tool",
        "zsh",   "c",     "h",     "cmake", "cc",      "hpp",   "cpp",     "c++",     "hh",    "cxx",    "cu",
        "cuh",   "ino",   "cs",    "dart",  "clj",     "cljs",  "cljc",    "edn",     "css",   "scss",   "diff",
        "patch", "el",    "ex",    "exs",   "erl",     "hrl",   "f90",     "f95",     "f03",   "f08",    "go",
        "graphql", "gql", "hcl",   "tf",    "tfvars",  "html",  "htm",     "xhtml",   "ini",   "cfg",    "conf",
        "properties", "java", "cjs", "js",  "mjs",     "jsx",   "json",    "jl",      "kt",    "ktm",    "kts",
        "lua",   "m",     "ml",    "odin",  "php",     "ps1",   "psm1",    "proto",   "r",     "rb",     "rbw",
        "gemspec", "rs",  "scala", "sc",    "sbt",     "sol",   "sql",     "svelte",  "swift", "toml",   "tla",
        "tsx",   "ts",    "cts",   "mts",   "v",       "sv",    "svh",     "vh",      "vue",   "xml",    "xsl",
        "xslt",  "svg",   "plist", "zig"};
    for (size_t i = 0; i < ARRAY_LEN(brace); i++)
        if (!strcasecmp(ext, brace[i])) return LANG_BRACE;
    return LANG_NONE;
}

static bool hash_comments(const char *path) {
    const char *dot = strrchr(path, '.');
    const char *ext = dot ? dot + 1 : "";
    static const char *const hash[] = {"py", "py3", "pyi", "rb", "rbw", "sh", "bash", "zsh", "ksh", "yaml", "yml", "toml",
                                       "r", "ex", "exs", "nix", "cmake", "mk", "mak", "pl", "jl", "star", "bzl", "env",
                                       "ini", "cfg", "conf", "tf", "hcl", "tfvars", "ps1", "psm1"};
    for (size_t i = 0; i < ARRAY_LEN(hash); i++)
        if (!strcasecmp(ext, hash[i])) return true;
    return false;
}

static size_t indent_cols(const char *s) {
    size_t n = 0;
    for (; *s == ' ' || *s == '\t'; s++) n += *s == '\t' ? 4 : 1;
    return n;
}

/* the first content byte of the next nonblank line after the line ending at `nl` ('\n' offset), or 0 */
static char next_line_lead(const char *c, size_t nl) {
    size_t p = nl + 1, len = strlen(c);
    while (p < len) {
        size_t e = line_end_of(c, p);
        const char *t = sl_trim_start(c + p);
        if ((size_t)(t - c) < e) return *t;
        p = e + 1;
    }
    return 0;
}

/* indentation-bounded block from the line at `ls`: the last deeper line, plus a closing `end` / bracket line */
static bool indent_block(const char *c, size_t ls, size_t *end) {
    size_t len = strlen(c), base = indent_cols(c + ls);
    size_t le = line_end_of(c, ls), last = SIZE_MAX, p = le < len ? le + 1 : len;
    while (p < len) {
        size_t e = line_end_of(c, p);
        if (!line_blank_range(c, p, e)) {
            if (indent_cols(c + p) <= base) {
                const char *t = c + p + strspn(c + p, " \t");
                if (*t == '}' || *t == ')' || *t == ']' || str_starts(t, "end")) last = e;
                break;
            }
            last = e;
        }
        if (e >= len) break;
        p = e + 1;
    }
    if (last == SIZE_MAX) return false;
    *end = last - sl_trail_ws(c, last);
    return true;
}

static int md_heading(const char *s) {
    int n = 0;
    while (s[n] == '#') n++;
    return n > 0 && n <= 6 && (s[n] == ' ' || s[n] == 0 || s[n] == '\n') ? n : 0;
}

static bool markdown_block(const char *c, size_t ls, size_t *end) {
    size_t len = strlen(c), last = line_end_of(c, ls);
    int level = md_heading(c + ls);
    size_t p = last < len ? last + 1 : len;
    bool fence = false;
    while (p < len) {
        size_t e = line_end_of(c, p);
        if (!level && line_blank_range(c, p, e)) break;
        if (level) {
            if (str_starts(c + p, "```") || str_starts(c + p, "~~~")) fence = !fence;
            int h = fence ? 0 : md_heading(c + p);
            if (h && h <= level) break;
        }
        if (!line_blank_range(c, p, e)) last = e;
        if (e >= len) break;
        p = e + 1;
    }
    *end = last;
    return true;
}

/* bracket-balanced block from the line at `ls`: the offset after its closing bracket (and a `;`), or SIZE_MAX */
static size_t brace_block(const char *c, size_t ls, bool hashc, bool rust, bool *indent_mode) {
    size_t len = strlen(c), p = ls + strspn(c + ls, " \t");
    long depth = 0;
    bool opened = false, chained = false;
    size_t cand = SIZE_MAX, lines = 0;
    *indent_mode = false;
    while (p <= len) {
        char ch = p < len ? c[p] : '\n';
        if (ch == '\n') {
            if (cand != SIZE_MAX) {
                if (depth > 0) cand = SIZE_MAX; /* `} else {`: the block continues */
                else {
                    const char *r = sl_trim_start(c + cand);
                    size_t rl = p - (size_t)(r - c);
                    if (!rl) {
                        if (p < len && next_line_lead(c, p) == '{') cand = SIZE_MAX; /* Allman braces */
                        else return cand;
                    } else if (*r == ';') {
                        return (size_t)(r - c) + 1;
                    } else if (str_starts(r, "else") || str_starts(r, "catch") || str_starts(r, "finally") ||
                               str_starts(r, "while")) {
                        return p - sl_trail_ws(c, p);
                    } else {
                        return cand;
                    }
                }
            }
            if (!opened) {
                size_t lsx = line_start_of(c, p);
                size_t te = p - sl_trail_ws(c + lsx, p - lsx);
                char last = te > lsx ? c[te - 1] : 0;
                if (last == ';' || last == ',') return SIZE_MAX;
                if (p < len && next_line_lead(c, p) == '{') {
                } else if (!lines) {
                    *indent_mode = true;
                    return SIZE_MAX;
                }
            }
            if (p >= len) return SIZE_MAX;
            if (++lines > 4 && !opened) return SIZE_MAX;
            p++;
            continue;
        }
        if (ch == '/' && !hashc && p + 1 < len && c[p + 1] == '/') {
            p = line_end_of(c, p);
            continue;
        }
        if (ch == '#' && hashc) {
            p = line_end_of(c, p);
            continue;
        }
        if (ch == '/' && !hashc && p + 1 < len && c[p + 1] == '*') {
            const char *e = strstr(c + p + 2, "*/");
            if (!e) return SIZE_MAX;
            size_t ep = (size_t)(e - c) + 2;
            for (size_t q = p; q < ep; q++) lines += c[q] == '\n';
            p = ep;
            continue;
        }
        if (ch == '"' || ch == '`' || ch == '\'') {
            if (ch == '\'' && (rust || !hashc)) {
                /* a char literal ('x', '\n'); a Rust lifetime is no string */
                if (p + 1 < len && c[p + 1] == '\\') {
                    const char *e = strchr(c + p + 2, '\'');
                    if (e && (size_t)(e - c) < line_end_of(c, p)) {
                        p = (size_t)(e - c) + 1;
                        continue;
                    }
                } else if (p + 1 < len) {
                    size_t k = sl_cp_len(c + p + 1);
                    if (p + 1 + k < len && c[p + 1 + k] == '\'') {
                        p += 2 + k;
                        continue;
                    }
                }
                if (rust) {
                    p++;
                    continue;
                }
            }
            bool triple = p + 2 < len && c[p + 1] == ch && c[p + 2] == ch && ch != '`';
            size_t q = p + (triple ? 3 : 1);
            while (q < len) {
                if (c[q] == '\\') {
                    q += 2;
                    continue;
                }
                if (triple ? (c[q] == ch && q + 2 < len && c[q + 1] == ch && c[q + 2] == ch) : c[q] == ch) break;
                if (c[q] == '\n' && ch != '`' && !triple) break;
                q++;
            }
            if (q >= len) return SIZE_MAX;
            if (c[q] == '\n') {
                p = q;
                continue;
            }
            for (size_t k = p; k < q; k++) lines += c[k] == '\n';
            p = q + (triple ? 3 : 1);
            continue;
        }
        if (ch == '(' || ch == '[' || ch == '{') {
            /* a call or member chain right after the close continues the statement: `it.each([...])("name", f);` */
            if (!depth && cand != SIZE_MAX) chained = p == cand || c[cand] == '.' || c[cand] == '?';
            depth++;
            opened = true;
        } else if (ch == ')' || ch == ']' || ch == '}') {
            if (--depth < 0) return SIZE_MAX;
            if (!depth && opened && (cand == SIZE_MAX || chained)) cand = p + 1;
        }
        p++;
    }
    return SIZE_MAX;
}

int sl_standalone_block_at(const char *content, const char *path, size_t line, size_t *start, size_t *end) {
    int lang = lang_of(path);
    if (lang == LANG_NONE || !line || !*content) return lang == LANG_NONE ? -1 : 0;
    size_t len = strlen(content), ls = 0;
    for (size_t row = 1; row < line; row++) {
        const char *nl = strchr(content + ls, '\n');
        if (!nl) return 0;
        ls = (size_t)(nl - content) + 1;
    }
    size_t le = line_end_of(content, ls);
    if (line_blank_range(content, ls, le)) return 0;
    size_t node_end = SIZE_MAX;
    if (lang == LANG_MARKDOWN) {
        if (!markdown_block(content, ls, &node_end)) return 0;
    } else {
        bool indent_mode = false;
        const char *dot = strrchr(path, '.');
        bool rust = dot && !strcmp(dot, ".rs");
        node_end = brace_block(content, ls, hash_comments(path), rust, &indent_mode);
        /* an indentation language's block is its indented body, unless a bracket left open on the opener spans
         * further (`def f(x):` closes its parentheses on the line) */
        bool one_line = node_end != SIZE_MAX && line_end_of(content, node_end) <= le;
        if (lang == LANG_INDENT && (node_end == SIZE_MAX || one_line)) {
            if (!indent_block(content, ls, &node_end)) return 0;
        } else if (node_end == SIZE_MAX && indent_mode) {
            if (!indent_block(content, ls, &node_end)) return 0;
        }
        if (node_end == SIZE_MAX) return 0;
    }
    size_t e = line_end_of(content, node_end > 0 && content[node_end - 1] == '\n' ? node_end - 1 : node_end);
    if (!line_blank_range(content, node_end, e)) return 0;
    if (e <= le) return 0; /* one line */
    *start = ls;
    *end = e;
    (void)len;
    return 1;
}

/* rows of `content` a block selector opens on: its first line prefixes the row's text, and each line after it is the
 * trimmed text of the next row in turn (the last one may be a prefix) */
sizes_t sl_opener_rows(const char *content, const char *selector) {
    strvec_t wanted = sl_lines(selector);
    for (size_t i = 0; i < wanted.n; i++) {
        char *t = sl_trim(wanted.v[i]);
        free(wanted.v[i]);
        wanted.v[i] = t;
    }
    const char *prefix = wanted.n ? wanted.v[0] : "";
    size_t continued = wanted.n ? wanted.n - 1 : 0;
    strvec_t lines = sl_lines(content);
    sizes_t rows = {0};
    for (size_t row = 0; row < lines.n; row++) {
        if (!str_starts(sl_trim_start(lines.v[row]), prefix)) continue;
        bool all = true;
        for (size_t k = 0; k < continued && all; k++) {
            if (row + 1 + k >= lines.n) {
                all = false;
                break;
            }
            char *line = sl_trim(lines.v[row + 1 + k]);
            const char *want = wanted.v[1 + k];
            all = !strcmp(line, want) || (k + 1 == continued && str_starts(line, want));
            free(line);
        }
        if (all) vec_push(&rows, row);
    }
    strvec_free(&lines);
    strvec_free(&wanted);
    return rows;
}

/* A Block opener is literal, case-sensitive and line-local. It never takes the whitespace/fuzzy Find ladder: a near miss
 * could move an entire member. */
static bool locate_block(const char *content, const char *path, const sop_t *op, size_t number, cand_t *out, serr_t *err) {
    if (lang_of(path) == LANG_NONE) {
        *err = sl_errf(SL_K_MATCH,
                       "Operation %zu: block operations need a syntax grammar, and %s has none. Use *** Find with the "
                       "block's first line, …, and its last line.",
                       number, path);
        return false;
    }
    char *prefix = sl_trim(op->pattern_text);
    char *q = json_quote(prefix);
    sizes_t rows = sl_opener_rows(content, op->pattern_text);
    bool ok = false;
    span_t spans[2];
    if (!rows.n) {
        *err = sl_errf(SL_K_MATCH, "Operation %zu: no line starts with %s in %s. Use *** Find for a text range.", number,
                       q, path);
        goto out;
    }
    bool delete = op->rw.kind == RW_EXPLICIT && !*op->rw.text;
    size_t start, end;
    for (size_t k = 0; k < 2; k++) {
        if (k == 1) {
            if (rows.n < 2) break;
            if (!delete || rows.n > 2) {
                *err = sl_errf(SL_K_MATCH,
                               "Operation %zu: more than one line in %s starts with %s. Use a longer opener or *** "
                               "Find with distinctive context.",
                               number, path, q);
                goto out;
            }
        }
        if (sl_standalone_block_at(content, path, rows.v[k] + 1, &spans[k].a, &spans[k].b) != 1) {
            *err = sl_errf(SL_K_MATCH,
                           "Operation %zu: %s:%zu does not open a standalone multiline syntax block. Use *** Find with "
                           "its first line, …, and its last line.",
                           number, path, rows.v[k] + 1);
            goto out;
        }
    }
    if (rows.n >= 2) {
        span_t a = spans[0], b = spans[1];
        if (b.a < a.b || !sl_blankn(content + a.b, b.a - a.b) || a.b - a.a != b.b - b.a ||
            memcmp(content + a.a, content + b.a, a.b - a.a) != 0) {
            *err = sl_errf(SL_K_MATCH,
                           "Operation %zu: more than one line in %s starts with %s. Use a longer opener or *** Find "
                           "with distinctive context.",
                           number, path, q);
            goto out;
        }
        /* A + separator + A → A: take the separator along with the second copy */
        start = spans[0].b;
        end = spans[1].b;
    } else if (delete) {
        full_line_deletion(content, spans[0].a, spans[0].b, &start, &end);
    } else {
        start = spans[0].a;
        end = spans[0].b;
    }
    memset(out, 0, sizeof *out);
    out->start = start;
    out->end = end;
    out->match_start = spans[0].a;
    out->match_end = spans[0].b;
    ok = true;
out:
    vec_free(&rows);
    free(q);
    free(prefix);
    return ok;
}

typedef struct {
    sop_t op;
    ppat_t pat;
    cands_t cands;
} located_t;

static void located_free(located_t *l) {
    sl_op_free(&l->op);
    sl_pattern_free(&l->pat);
    sl_cands_free(&l->cands);
}

static int mode_of_collect(const char *content, const ntext_t *n, const ppat_t *p, int mode) {
    bool ov;
    cands_t c = collect_candidates(content, n, p, mode, false, false, &ov);
    int r = (int)c.n;
    sl_cands_free(&c);
    return r;
}

static bool locate_with_recovery(hay_t *h, const sop_t *op, size_t number, const char *path, const span_t *excl,
                                 size_t nexcl, located_t *out, serr_t *err) {
    memset(out, 0, sizeof *out);
    const char *content = h->content;
    if (op->block) {
        cand_t c;
        if (!locate_block(content, path, op, number, &c, err)) return false;
        if (!literal_pattern(op->pattern_text, number, &out->pat, err)) {
            sl_cand_free(&c);
            return false;
        }
        out->op = sl_op_clone(op);
        vec_push(&out->cands, c);
        return true;
    }
    ppat_t pat;
    if (!sl_parse_pattern(op->pattern_text, number, &pat, err)) return false;
    cands_t cands;
    serr_t original = {0};
    if (sl_locate(h, &pat, op, number, path, excl, nexcl, &cands, &original)) {
        out->op = sl_op_clone(op);
        if (sl_has_marker_lines(op->source_pattern_text)) {
            const ntext_t *n = sl_hay_norm(h);
            out->op.whitespace_matched = !mode_of_collect(content, n, &pat, MODE_RAW) &&
                                         mode_of_collect(content, n, &pat, MODE_NORMALIZED) > 0;
        }
        out->pat = pat;
        out->cands = cands;
        return true;
    }
    if (strstr(original.msg, " is ambiguous: ")) {
        sop_t every;
        if (trailing_all_flag(op, number, &every)) {
            serr_t e = {0};
            if (sl_locate(h, &pat, &every, number, path, excl, nexcl, &cands, &e)) {
                out->op = every;
                out->pat = pat;
                out->cands = cands;
                sl_err_free(&original);
                return true;
            }
            sl_err_free(&e);
            sl_op_free(&every);
        }
    }
    sl_pattern_free(&pat);
    strvec_t rec = recover_pattern_candidates(op->pattern_text, op->rw.kind == RW_INLINE);
    for (size_t i = 0; i < rec.n; i++) {
        serr_t e = {0};
        ppat_t p2;
        if (!sl_parse_pattern(rec.v[i], number, &p2, &e)) {
            sl_err_free(&e);
            continue;
        }
        sop_t recovered = sl_op_clone(op);
        free(recovered.pattern_text);
        recovered.pattern_text = xstrdup(rec.v[i]);
        if (sl_locate(h, &p2, &recovered, number, path, excl, nexcl, &cands, &e)) {
            out->op = recovered;
            out->pat = p2;
            out->cands = cands;
            strvec_free(&rec);
            sl_err_free(&original);
            return true;
        }
        sl_err_free(&e);
        sl_op_free(&recovered);
        sl_pattern_free(&p2);
    }
    strvec_free(&rec);
    sops_t variants = punctuation_pair_variants(op);
    for (size_t i = 0; i < variants.n; i++) {
        sop_t *v = &variants.v[i];
        serr_t e = {0};
        ppat_t p2;
        if (!sl_parse_pattern(v->pattern_text, number, &p2, &e)) {
            sl_err_free(&e);
            continue;
        }
        if (!sl_locate(h, &p2, v, number, path, excl, nexcl, &cands, &e)) {
            sl_err_free(&e);
            sl_pattern_free(&p2);
            continue;
        }
        bool partial_run = false;
        for (size_t k = 0; k < cands.n && !partial_run; k++)
            for (size_t s = 0; s < cands.v[k].spans.n && !partial_run; s++) {
                span_t sp = cands.v[k].spans.v[s];
                if (sp.a >= sp.b) continue;
                size_t cl = sl_cp_len(content + sp.a);
                bool before = sp.a >= cl && !memcmp(content + sp.a - cl, content + sp.a, cl);
                bool after = strlen(content + sp.b) >= cl && !memcmp(content + sp.b, content + sp.a, cl);
                partial_run = before || after;
            }
        if (partial_run) {
            sl_cands_free(&cands);
            sl_pattern_free(&p2);
            continue;
        }
        free(v->recovery_note);
        v->recovery_note = xasprintf("Note: operation %zu's punctuation selection was garbled by its own marker glyphs "
                                     "and was resolved against the file. Include a neighboring character next time "
                                     "(e.g. i" SL_SEL_OPEN "++)" SL_SEL_DIV "--)" SL_SEL_CLOSE ").",
                                     number);
        out->op = *v;
        memset(v, 0, sizeof *v);
        out->pat = p2;
        out->cands = cands;
        sl_ops_free(&variants);
        sl_err_free(&original);
        return true;
    }
    sl_ops_free(&variants);
    *err = original;
    return false;
}

static size_t normalized_index_at(const ntext_t *n, size_t raw) {
    size_t lo = 0, hi = n->n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (n->starts[mid] < raw) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static bool duplicate_collapse_span(hay_t *h, const cand_t *c, const char *replacement, span_t *out) {
    const size_t MIN_OVERLAP = 8;
    char *rewrite = sl_norm(replacement);
    size_t rl = strlen(rewrite);
    bool found = false;
    if (rl < MIN_OVERLAP || rl > 5000) goto out;
    const char *content = h->content;
    const ntext_t *n = sl_hay_norm(h);
    size_t ms = normalized_index_at(n, c->start), me = normalized_index_at(n, c->end);
    for (size_t overlap = MIN(rl, ms); overlap >= MIN_OVERLAP && !found; overlap--) {
        size_t a = ms - overlap;
        if (!char_boundary(n->text, n->n, a) || !char_boundary(n->text, n->n, ms)) continue;
        if (memcmp(n->text + a, rewrite, overlap) != 0) continue;
        size_t start = a < n->n ? n->starts[a] : c->start;
        size_t ls = line_start_of(content, start);
        if (sl_only_hws(content, ls, start)) start = ls;
        *out = (span_t){start, c->end};
        found = true;
    }
    size_t room = n->n > me ? n->n - me : 0;
    for (size_t overlap = MIN(rl, room); overlap >= MIN_OVERLAP && !found; overlap--) {
        if (!char_boundary(n->text, n->n, me) || !char_boundary(n->text, n->n, me + overlap)) continue;
        if (memcmp(n->text + me, rewrite + rl - overlap, overlap) != 0) continue;
        size_t end = me + overlap - 1 < n->n ? n->ends[me + overlap - 1] : c->end;
        size_t le = line_end_of(content, end);
        if (sl_only_hws(content, end, le)) end = le;
        *out = (span_t){c->start, end};
        found = true;
    }
out:
    free(rewrite);
    return found;
}

static bool resolve_references(const char *rewrite, char **removed, size_t nremoved, char **out, serr_t *err) {
    strvec_t lines = sl_split(rewrite), res = {0};
    bool ok = true;
    for (size_t i = 0; i < lines.n && ok; i++) {
        char *t = sl_trim(lines.v[i]);
        const char *num = str_starts(t, SL_PUT) ? t + strlen(SL_PUT) : NULL;
        if (num && *num == '+') num++;
        bool digits = num && *num;
        for (const char *p = num; digits && *p; p++) digits = isdigit((unsigned char)*p);
        if (digits) {
            errno = 0;
            unsigned long long v = strtoull(num, NULL, 10);
            if (errno == ERANGE) digits = false;
            else {
                size_t idx = v ? (size_t)v - 1 : 0;
                if (idx < nremoved && removed[idx]) strvec_push(&res, removed[idx]);
                else {
                    *err = sl_errf(SL_K_MATCH, SL_PUT "%llu must reference an earlier deletion operation.", v);
                    ok = false;
                }
            }
        }
        if (!digits) strvec_push(&res, lines.v[i]);
        free(t);
    }
    if (ok) *out = strvec_join(&res, "\n");
    strvec_free(&lines);
    strvec_free(&res);
    return ok;
}

/* ======================================================================================
 * no-ops, planning, merging
 * ====================================================================================== */

/* records one apply's no-op in the store at most once, so a payload never counts as a repeat of itself */
typedef struct {
    void *store;
    const char *canonical, *payload;
    bool recorded;
    uint32_t count;
    bool escalated;
} noop_t;

static void noop_record(noop_t *n) {
    if (n->recorded) return;
    n->recorded = true;
    n->count = 1;
    n->escalated = false;
    if (n->store) n->count = hl_record_noop(n->store, n->canonical, n->payload, &n->escalated);
}

static serr_t no_op_error(const char *path, noop_t *noop, size_t operation, const char *pcontent, size_t poffset,
                          long match_count, const char *hint) {
    noop_record(noop);
    char *base;
    if (noop->escalated)
        base = xasprintf("STOP: identical no-op repeated %u times for %s. Re-read current code and send a changed "
                         "payload, or move on.",
                         noop->count, path);
    else if (operation && match_count >= 0)
        base = xasprintf("Operation %zu (all) matched %ld occurrences but all make no change to %s.", operation,
                         match_count, path);
    else if (operation)
        base = xasprintf("Operation %zu makes no change to %s.", operation, path);
    else
        base = xasprintf("Edits to %s made no change.", path);
    char *grounding = xstrdup("");
    if (pcontent) {
        char *preview = numbered_preview(pcontent, poffset);
        free(grounding);
        grounding = xasprintf("\nYour rewrite normalized to text identical to these lines. Indentation-only changes are "
                              "applied verbatim; adjust the authored *** Replace if another whitespace change was "
                              "intended.\nCurrent file content near the closest match (no re-read needed):\n%s",
                              preview);
        free(preview);
    }
    char *msg = xasprintf("%s%s%s%s", base, grounding, hint ? "\n" : "", hint ? hint : "");
    free(base);
    free(grounding);
    return sl_err(SL_K_NOCHANGE, msg);
}

typedef struct {
    size_t start, end;
    char *repl;
    size_t op;
} pedit_t;
typedef VEC(pedit_t) pedits_t;

static void pedits_free(pedits_t *v) {
    for (size_t i = 0; i < v->n; i++) free(v->v[i].repl);
    vec_free(v);
}

static void push_edit(pedits_t *v, size_t start, size_t end, char *repl_owned, size_t op) {
    pedit_t e = {start, end, repl_owned, op};
    vec_push(v, e);
}

/* one edit standing for two overlapping ones, when compatible */
static bool reconcile_overlap(const char *content, const pedit_t *l, const pedit_t *r, bool absorb, pedit_t *out) {
    size_t start = MIN(l->start, r->start), end = MAX(l->end, r->end);
    if (absorb)
        for (int k = 0; k < 2; k++) {
            const pedit_t *outer = k ? r : l, *inner = k ? l : r;
            if (!*outer->repl && *inner->repl && inner->start >= outer->start && inner->end <= outer->end) {
                bool nl = outer->end > 0 && content[outer->end - 1] == '\n' && !str_ends(inner->repl, "\n");
                *out = (pedit_t){outer->start, outer->end, nl ? xasprintf("%s\n", inner->repl) : xstrdup(inner->repl),
                                 inner->op};
                return true;
            }
        }
    char *pl = xasprintf("%.*s%s%.*s", (int)(l->start - start), content + start, l->repl, (int)(end - l->end),
                         content + l->end);
    char *pr = xasprintf("%.*s%s%.*s", (int)(r->start - start), content + start, r->repl, (int)(end - r->end),
                         content + r->end);
    bool same = !strcmp(pl, pr);
    free(pr);
    if (!same) {
        free(pl);
        return false;
    }
    *out = (pedit_t){start, end, pl, l->op};
    return true;
}

/* where lines land beside a candidate's match: the start of its first line, or the end of its last line */
static size_t insertion_offset(const char *content, const cand_t *c, place_t at) {
    if (at == AT_BEFORE) return line_start_of(content, c->match_start);
    size_t end = c->match_end;
    if (end > 0 && content[end - 1] == '\n') return end - 1;
    return line_end_of(content, end);
}

/* text that puts the moved lines at `offset`; a paragraph keeps a blank line towards each neighbour that is code */
static char *frame_paste(const char *content, size_t offset, const char *moved, place_t at, bool paragraph) {
    char *head = xstrndup(content, offset);
    strvec_t hl = sl_lines(head), tl = sl_lines(content + offset);
    free(head);
    const char *above = hl.n ? hl.v[hl.n - 1] : NULL;
    const char *below = at == AT_BEFORE ? (tl.n ? tl.v[0] : NULL) : (tl.n > 1 ? tl.v[1] : NULL);
    bool apart_above = false, apart_below = false;
    if (paragraph && above && !sl_blank(above)) {
        size_t te = sl_trim_end_len(above);
        char last = te ? above[te - 1] : 0;
        apart_above = last != '(' && last != '[' && last != '{';
    }
    if (paragraph && below && !sl_blank(below)) {
        char first = *sl_trim_start(below);
        apart_below = first != ')' && first != ']' && first != '}';
    }
    char *r = at == AT_BEFORE ? xasprintf("%s%s\n%s", apart_above ? "\n" : "", moved, apart_below ? "\n" : "")
                              : xasprintf("\n%s%s%s", apart_above ? "\n" : "", moved, apart_below ? "\n" : "");
    strvec_free(&hl);
    strvec_free(&tl);
    return r;
}

typedef struct {
    size_t op;
    char *note;
} onote_t;
typedef VEC(onote_t) onotes_t;

static void onotes_free(onotes_t *v) {
    for (size_t i = 0; i < v->n; i++) free(v->v[i].note);
    vec_free(v);
}

/* edits and advisories from locating operations against one base text */
typedef struct {
    pedits_t edits;
    onotes_t notes;
    char **deletions; /* per operation number (1-based), owned or NULL */
    size_t last_match;
    srejs_t rejected;
    onotes_t applied; /* operations the file already shows applied, with the line saying so */
} plan_t;

static void plan_free(plan_t *p, size_t nops) {
    pedits_t *e = &p->edits;
    pedits_free(e);
    onotes_free(&p->notes);
    if (p->deletions)
        for (size_t i = 0; i <= nops; i++) free(p->deletions[i]);
    free(p->deletions);
    sl_rejs_free(&p->rejected);
    onotes_free(&p->applied);
}

typedef struct {
    const char *path;
    noop_t *noop;
    const sops_t *ops;
    char **removed; /* per operation index */
} pctx_t;

static void set_deletion(plan_t *p, size_t number, char *note) {
    free(p->deletions[number]);
    p->deletions[number] = note;
}

static bool plan_operation(hay_t *h, pctx_t *x, size_t index, const sop_t *op, const ppat_t *pat, cands_t *cands,
                           plan_t *plan, serr_t *err) {
    const char *content = h->content;
    size_t number = index + 1, clen = strlen(content);
    if (op->whitespace_matched) {
        onote_t n = {number, xasprintf("Note: operation %zu's *** Find differed from the file in whitespace only and was "
                                       "matched leniently. Inserted lines are written exactly as authored — verify "
                                       "their indentation.",
                                       number)};
        vec_push(&plan->notes, n);
    }
    if (op->all)
        for (size_t a = 1; a < cands->n; a++)
            for (size_t b = a; b > 0 && cands->v[b - 1].start < cands->v[b].start; b--) {
                cand_t t = cands->v[b];
                cands->v[b] = cands->v[b - 1];
                cands->v[b - 1] = t;
            }
    switch (op->rw.kind) {
    case RW_CUT: plan->last_match = cands->v[0].match_start; return true;
    case RW_PASTE: {
        const cand_t *anchor = &cands->v[0];
        size_t cut = op->rw.cut;
        located_t src;
        if (!locate_with_recovery(h, &x->ops->v[cut - 1], cut, x->path, NULL, 0, &src, err)) return false;
        /* a cut takes whole lines, however much of them its Find quoted */
        size_t ls = insertion_offset(content, &src.cands.v[0], AT_BEFORE);
        size_t le = insertion_offset(content, &src.cands.v[0], AT_AFTER);
        located_free(&src);
        char *moved = substr(content, ls, le);
        size_t start, end;
        full_line_deletion(content, ls, le, &start, &end);
        bool paragraph = start < ls || end > MIN(le + 1, clen);
        size_t offset = insertion_offset(content, anchor, op->rw.at);
        if ((anchor->match_start < le && ls < anchor->match_end) || (offset > start && offset < end)) {
            *err = sl_errf(SL_K_MATCH,
                           "Operation %zu: the %s anchor lies inside the block operation %zu cuts. Anchor on a line "
                           "outside that block.",
                           number, sl_place_paste_header(op->rw.at), cut);
            free(moved);
            return false;
        }
        push_edit(&plan->edits, start, end, xstrdup(""), number);
        push_edit(&plan->edits, offset, offset, frame_paste(content, offset, moved, op->rw.at, paragraph), number);
        free(moved);
        plan->last_match = anchor->match_start;
        return true;
    }
    case RW_INSERT: {
        size_t tl = strlen(op->rw.text);
        int bl = (int)(tl && op->rw.text[tl - 1] == '\n' ? tl - 1 : tl);
        for (size_t i = 0; i < cands->n; i++) {
            size_t offset = insertion_offset(content, &cands->v[i], op->rw.at);
            char *r = op->rw.at == AT_BEFORE ? xasprintf("%.*s\n", bl, op->rw.text) : xasprintf("\n%.*s", bl, op->rw.text);
            push_edit(&plan->edits, offset, offset, r, number);
            plan->last_match = cands->v[i].match_start;
        }
        return true;
    }
    case RW_INLINE: {
        strvec_t repl = {0};
        for (size_t i = 0; i < op->rw.repl.n; i++) {
            char *r;
            if (!resolve_references(op->rw.repl.v[i], x->removed, x->ops->n, &r, err)) {
                strvec_free(&repl);
                return false;
            }
            strvec_push_own(&repl, r);
        }
        if (pat->pairs.n != repl.n) {
            *err = sl_errf(SL_K_MATCH, "Operation %zu inline replacements do not align with its selections.", number);
            strvec_free(&repl);
            return false;
        }
        size_t changes = 0;
        for (size_t ci = 0; ci < cands->n; ci++) {
            const cand_t *c = &cands->v[ci];
            sizes_t order = {0};
            for (size_t k = 0; k < c->spans.n; k++) vec_push(&order, k);
            for (size_t a = 1; a < order.n; a++)
                for (size_t b = a; b > 0 && c->spans.v[order.v[b - 1]].a < c->spans.v[order.v[b]].a; b--) {
                    size_t t = order.v[b];
                    order.v[b] = order.v[b - 1];
                    order.v[b - 1] = t;
                }
            for (size_t k = 0; k < order.n; k++) {
                size_t si = order.v[k];
                const spair_t *pair = &pat->pairs.v[si];
                bool lead = !c->literal_gaps && pat->edge_lead && pair->start == 0;
                bool trail = !c->literal_gaps && pat->edge_trail && pair->end == pat->tokens.n;
                cand_t prepared;
                char *replacement, *deleted;
                if (!prepare_inline(content, c, c->spans.v[si], pair, repl.v[si], lead, trail, number, op->whitespace_matched,
                                    &prepared, &replacement, &deleted, err)) {
                    vec_free(&order);
                    strvec_free(&repl);
                    return false;
                }
                bool same = prepared.end - prepared.start == strlen(replacement) &&
                            !memcmp(content + prepared.start, replacement, strlen(replacement));
                if (same) {
                    free(replacement);
                    free(deleted);
                    sl_cand_free(&prepared);
                    continue;
                }
                if (cands->n == 1 && pat->pairs.n == 1 && deleted) {
                    free(x->removed[index]);
                    x->removed[index] = deleted;
                    deleted = NULL;
                }
                free(deleted);
                push_edit(&plan->edits, prepared.start, prepared.end, replacement, number);
                sl_cand_free(&prepared);
                changes++;
            }
            vec_free(&order);
            plan->last_match = c->match_start;
        }
        strvec_free(&repl);
        if (!changes) {
            *err = no_op_error(x->path, x->noop, number, content, cands->v[0].match_start, op->all ? (long)cands->n : -1,
                               "The stated text equals the current text and never changes the file. Restate the edit "
                               "with the actual change; do not drop the operation.");
            return false;
        }
        return true;
    }
    default: break;
    }
    /* RW_EXPLICIT */
    if (op->block) {
        const cand_t *c = &cands->v[0];
        if (c->end - c->start == strlen(op->rw.text) && !memcmp(content + c->start, op->rw.text, c->end - c->start)) {
            *err = no_op_error(x->path, x->noop, number, content, c->start, -1, NULL);
            return false;
        }
        push_edit(&plan->edits, c->start, c->end, xstrdup(op->rw.text), number);
        plan->last_match = c->start;
        return true;
    }
    char *resolved;
    if (!resolve_references(op->rw.text, x->removed, x->ops->n, &resolved, err)) return false;
    char *base = sl_blank(resolved) ? xstrdup(pat->insertion ? "\n" : "") : xstrdup(resolved);
    free(resolved);
    bool ok = true;
    bool has_gaps = false;
    for (size_t i = 0; i < pat->tokens.n; i++) has_gaps |= pat->tokens.v[i].gap;
    strvec_t segments;
    if (pat->sel_ranges.n > 1 && positional_rewrite_segments(base, pat->sel_ranges.n, has_gaps, &segments)) {
        size_t changes = 0;
        for (size_t ci = 0; ci < cands->n; ci++) {
            const cand_t *c = &cands->v[ci];
            size_t n = MIN(c->spans.n, segments.n);
            for (size_t k = n; k-- > 0;) {
                span_t sp = c->spans.v[k];
                if (sp.b - sp.a == strlen(segments.v[k]) && !memcmp(content + sp.a, segments.v[k], sp.b - sp.a)) continue;
                push_edit(&plan->edits, sp.a, sp.b, xstrdup(segments.v[k]), number);
                changes++;
            }
            plan->last_match = c->match_start;
        }
        strvec_free(&segments);
        if (!changes) {
            *err = no_op_error(x->path, x->noop, number, content, cands->v[0].match_start, op->all ? (long)cands->n : -1,
                               NULL);
            ok = false;
        }
        free(base);
        return ok;
    }
    if (pat->sel_ranges.n > 1) {
        bool proven = true;
        for (size_t ci = 0; ci < cands->n && proven; ci++) proven = rewrite_proves_whole_span(content, &cands->v[ci], base);
        if (!proven) {
            /* split_whitespace joined by single spaces */
            strvec_t words = {0};
            {
                size_t n = strlen(base), s = SIZE_MAX;
                for (size_t i = 0; i <= n;) {
                    uint32_t cp = 0;
                    int k = i < n ? utf8_decode(base + i, n - i, &cp) : 1;
                    bool ws = i >= n || sl_ws(cp);
                    if (!ws && s == SIZE_MAX) s = i;
                    if (ws && s != SIZE_MAX) {
                        strvec_push_own(&words, xstrndup(base + s, i - s));
                        s = SIZE_MAX;
                    }
                    i += (size_t)k;
                }
            }
            char *one_line = strvec_join(&words, " ");
            strvec_free(&words);
            strvec_t repeated = {0};
            for (size_t i = 0; i < pat->sel_ranges.n; i++) strvec_push(&repeated, one_line);
            char *header = sl_find_opener(x->path, op->all);
            char *rj = strvec_join(&repeated, "\n");
            char *whole = rewrite_selection_spans(content, &cands->v[0], &repeated);
            *err = sl_errf(SL_K_MATCH,
                           "Operation %zu has %zu selections, but *** Replace proves neither positional substitution "
                           "nor whole-span replacement.\nCopy-ready per-selection interpretation:\n%s\n%s\n*** "
                           "Replace\n%s\nCopy-ready whole-span interpretation:\n%s\n%s\n*** Replace\n%s",
                           number, pat->sel_ranges.n, header, op->pattern_text, rj, header, op->pattern_text, whole);
            free(whole);
            free(rj);
            free(header);
            strvec_free(&repeated);
            free(one_line);
            free(base);
            return false;
        }
    }
    size_t changes = 0;
    for (size_t ci = 0; ci < cands->n && ok; ci++) {
        cand_t c = sl_cand_clone(&cands->v[ci]);
        if (op->whitespace_matched && pat->line_insertion && c.start == c.end) {
            size_t snapped = snap_line_insertion_offset(content, c.start, base[0] != '\n');
            c.start = c.end = snapped;
        }
        char *rewrite = pat->line_insertion ? frame_line_insertion(content, c.start, base, false) : xstrdup(base);
        /* a Find quoted from its line's first visible character carries no indentation, so an indented Replace
         * states that line's whole indentation */
        if (c.start == c.match_start && (rewrite[0] == ' ' || rewrite[0] == '\t') && op->pattern_text[0] != ' ' &&
            op->pattern_text[0] != '\t' && !pat->edge_lead && !pat->pairs.n) {
            size_t ls = line_start_of(content, c.start);
            if (sl_only_hws(content, ls, c.start)) c.start = c.match_start = ls;
        }
        char *rendered;
        bool lead = !c.literal_gaps && pat->edge_lead, trail = !c.literal_gaps && pat->edge_trail;
        if (!render_rewrite(rewrite, c.caps.n ? &pat->selected_caps : NULL, &c.caps, lead, trail, number, &rendered, err)) {
            free(rewrite);
            sl_cand_free(&c);
            ok = false;
            break;
        }
        free(rewrite);
        char *replacement = align_boundary_echoes(content, &c, rendered);
        free(rendered);
        char *deleted = NULL;
        if (!*replacement) {
            deleted = substr(content, c.start, c.end);
            full_line_deletion(content, c.start, c.end, &c.start, &c.end);
        }
        if (cands->n == 1 && deleted) {
            free(x->removed[index]);
            x->removed[index] = xstrdup(deleted);
        }
        if (deleted) {
            strvec_t dl = sl_lines(deleted);
            size_t lines = 0;
            for (size_t i = 0; i < dl.n; i++) lines += !sl_blank(dl.v[i]);
            strvec_free(&dl);
            set_deletion(plan, number,
                         op->assumed_deletion
                             ? xasprintf("Note: operation %zu had no *** Replace and was applied as a move deletion (a "
                                         "later operation re-emits its block).",
                                         number)
                             : xasprintf("Note: operation %zu deleted %zu line(s); an empty *** Replace means deletion — "
                                         "resend with the final text if you meant to replace.",
                                         number, lines));
            free(deleted);
        }
        plan->last_match = c.match_start;
        size_t rl = strlen(replacement);
        bool same = c.end - c.start == rl && !memcmp(content + c.start, replacement, rl);
        if (!same && op->desired_state) {
            char *cur = substr(content, c.start, c.end);
            char *a = sl_norm(replacement), *b = sl_norm(cur);
            same = !strcmp(a, b);
            free(a);
            free(b);
            free(cur);
        }
        if (same) {
            span_t dup;
            if (op->all) {
            } else if (duplicate_collapse_span(h, &c, replacement, &dup)) {
                push_edit(&plan->edits, dup.a, dup.b, replacement, number);
                replacement = NULL;
                changes++;
            } else if (op->desired_state) {
                onote_t n = {number, xasprintf("Note: operation %zu already matches the file; no change was needed there.",
                                               number)};
                vec_push(&plan->notes, n);
                changes++;
            } else {
                *err = no_op_error(x->path, x->noop, number, content, c.match_start, -1, NULL);
                ok = false;
            }
            free(replacement);
            sl_cand_free(&c);
            continue;
        }
        push_edit(&plan->edits, c.start, c.end, replacement, number);
        sl_cand_free(&c);
        changes++;
    }
    if (ok && op->all && !changes) {
        *err = no_op_error(x->path, x->noop, number, content, cands->v[0].match_start, (long)cands->n, NULL);
        ok = false;
    }
    free(base);
    return ok;
}

/* Why the file already shows `op`'s edit: its Find is gone and its Replace occurs once, the way a re-sent edit that
 * landed before leaves it. NULL when the Replace is too short or generic to tell, or merely part of a stale Find. */
static char *already_applied(hay_t *h, const sop_t *op, size_t number, const char *path) {
    if (op->rw.kind != RW_EXPLICIT || op->block || op->all || op->desired_state ||
        sl_has_marker_lines(op->source_pattern_text))
        return NULL;
    static const char *const markers[] = {SL_GAP, SL_SEL_OPEN, SL_SEL_DIV, SL_SEL_CLOSE};
    for (size_t i = 0; i < ARRAY_LEN(markers); i++)
        if (strstr(op->rw.text, markers[i]) || strstr(op->pattern_text, markers[i])) return NULL;
    const ntext_t *n = sl_hay_norm(h);
    char *replacement = sl_norm(op->rw.text), *find = sl_norm(op->pattern_text);
    char *r = NULL;
    if (strlen(replacement) >= 12 && visible_identifier(replacement) && !strstr(find, replacement)) {
        occs_t stale = exact_occurrences(n->text, n->n, find);
        if (!stale.n) {
            occs_t only = exact_occurrences(n->text, n->n, replacement);
            if (only.n == 1)
                r = xasprintf("Operation %zu is already applied: its *** Find text is not in %s, and its *** Replace "
                              "text is, at line %zu. Nothing changed for it.",
                              number, path, line_number_at(h->content, src_start(n, only.v[0].start, 0)));
            vec_free(&only);
        }
        vec_free(&stale);
    }
    free(replacement);
    free(find);
    return r;
}

/* locate the operations at `indices` against `content` and plan their edits; an ambiguous operation is retried once
 * after the others, excluding the spans they claimed; a failing operation is rejected alone */
static void plan_operations(const char *content, pctx_t *x, const sizes_t *indices, plan_t *plan) {
    hay_t h;
    sl_hay_init(&h, content, false);
    memset(plan, 0, sizeof *plan);
    plan->deletions = xcalloc(x->ops->n + 1, sizeof(char *));
    sizes_t queue = {0};
    for (size_t i = 0; i < indices->n; i++) vec_push(&queue, indices->v[i]);
    bool *retried = xcalloc(x->ops->n + 1, sizeof(bool));
    for (size_t cursor = 0; cursor < queue.n; cursor++) {
        size_t index = queue.v[cursor], number = index + 1;
        /* paste resolves its source and destination against the same file version; a cut alone never removes */
        if (x->ops->v[index].rw.kind == RW_CUT) continue;
        spans_t excl = {0};
        if (retried[index])
            for (size_t i = 0; i < plan->edits.n; i++) {
                span_t s = {plan->edits.v[i].start, plan->edits.v[i].end};
                vec_push(&excl, s);
            }
        located_t loc;
        serr_t e = {0};
        bool found = locate_with_recovery(&h, &x->ops->v[index], number, x->path, excl.v, excl.n, &loc, &e);
        vec_free(&excl);
        if (!found) {
            if (!retried[index] && strstr(e.msg, " is ambiguous: ")) {
                retried[index] = true;
                vec_push(&queue, index);
                sl_err_free(&e);
                continue;
            }
            char *applied = already_applied(&h, &x->ops->v[index], number, x->path);
            if (applied) {
                sl_err_free(&e);
                onote_t a = {number, applied};
                vec_push(&plan->applied, a);
                continue;
            }
            srej_t r = {number, e};
            vec_push(&plan->rejected, r);
            continue;
        }
        size_t edits = plan->edits.n, notes = plan->notes.n, last = plan->last_match;
        if (loc.op.recovery_note) {
            onote_t n = {number, xstrdup(loc.op.recovery_note)};
            vec_push(&plan->notes, n);
        }
        if (!plan_operation(&h, x, index, &loc.op, &loc.pat, &loc.cands, plan, &e)) {
            while (plan->edits.n > edits) free(plan->edits.v[--plan->edits.n].repl);
            while (plan->notes.n > notes) free(plan->notes.v[--plan->notes.n].note);
            plan->last_match = last;
            set_deletion(plan, number, NULL);
            free(x->removed[index]);
            x->removed[index] = NULL;
            srej_t r = {number, e};
            vec_push(&plan->rejected, r);
        }
        located_free(&loc);
    }
    free(retried);
    vec_free(&queue);
    sl_hay_free(&h);
}

static int cmp_edit(const void *a, const void *b) {
    const pedit_t *x = a, *y = b;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    if (x->end != y->end) return x->end < y->end ? -1 : 1;
    return 0;
}

/* stable sort of edits by (start, end) */
static void sort_edits(pedits_t *v) {
    for (size_t a = 1; a < v->n; a++)
        for (size_t b = a; b > 0 && cmp_edit(&v->v[b - 1], &v->v[b]) > 0; b--) {
            pedit_t t = v->v[b];
            v->v[b] = v->v[b - 1];
            v->v[b - 1] = t;
        }
}

/* merge position-sorted edits into disjoint splices, skipping deferred operations; false with *earlier / *later when
 * an overlap does not merge */
static bool merge_edits(const char *content, const pedits_t *edits, const size_t *deferred, size_t nops, pedits_t *out,
                        size_t *earlier, size_t *later) {
    size_t *planned = xcalloc(nops + 2, sizeof(size_t));
    for (size_t i = 0; i < edits->n; i++) planned[edits->v[i].op]++;
    memset(out, 0, sizeof *out);
    bool ok = true;
    for (size_t i = 0; i < edits->n && ok; i++) {
        const pedit_t *cur = &edits->v[i];
        if (deferred[cur->op]) continue;
        if (!out->n) {
            push_edit(out, cur->start, cur->end, xstrdup(cur->repl), cur->op);
            continue;
        }
        pedit_t *prev = &out->v[out->n - 1];
        bool overlaps = cur->start < prev->end ||
                        (cur->start == prev->start && cur->end == cur->start && prev->end == prev->start);
        if (!overlaps) {
            push_edit(out, cur->start, cur->end, xstrdup(cur->repl), cur->op);
            continue;
        }
        /* an operation with several edits (every match, or a move) is not one replacement a deletion can absorb */
        bool absorb = planned[prev->op] == 1 && planned[cur->op] == 1;
        pedit_t rec;
        if (reconcile_overlap(content, prev, cur, absorb, &rec)) {
            free(prev->repl);
            *prev = rec;
        } else if (prev->op != cur->op) {
            *earlier = MIN(prev->op, cur->op);
            *later = MAX(prev->op, cur->op);
            ok = false;
        }
    }
    free(planned);
    if (!ok) pedits_free(out);
    return ok;
}

/* failures joined with blank lines, repeats dropped, the first's class kept */
static bool join_failures(serr_t *errs, size_t n, serr_t *out) {
    if (!n) return false;
    strvec_t msgs = {0};
    for (size_t i = 0; i < n; i++)
        if (!strvec_contains(&msgs, errs[i].msg)) strvec_push(&msgs, errs[i].msg);
    *out = sl_err(!strcmp(errs[0].kind, SL_K_NOCHANGE) ? SL_K_NOCHANGE : SL_K_MATCH, strvec_join(&msgs, "\n\n"));
    strvec_free(&msgs);
    return true;
}

#define RESTATED_FIND                                                                                                  \
    "Its *** Replace repeats its *** Find exactly, so it was not located. To add lines next to that text, use *** "    \
    "Insert After or *** Insert Before with only the new lines; otherwise drop the operation."

/* a plain literal pair that replaces its Find with the very same text */
static bool restates_find(const sop_t *op) {
    if (op->rw.kind != RW_EXPLICIT) return false;
    const char *text = op->rw.text;
    return !op->block && !op->desired_state && !op->assumed_deletion && !op->recovery_note && !sl_blank(text) &&
           !strcmp(text, op->pattern_text) && !strcmp(op->pattern_text, op->source_pattern_text) &&
           !sl_has_marker_lines(op->source_pattern_text) && !strstr(text, SL_GAP) && !strstr(text, SL_SEL_OPEN) &&
           !strstr(text, SL_SEL_DIV) && !strstr(text, SL_SEL_CLOSE);
}

static char *overlap_note(size_t later, size_t earlier) {
    return xasprintf("Note: operation %zu overlaps operation %zu, so it was located in the file as operation %zu left it.",
                     later, earlier, earlier);
}

/* rejected operations keyed by number (later inserts replace earlier ones) */
static void rej_put(serr_t *slots, bool *has, size_t number, serr_t e) {
    if (has[number]) sl_err_free(&slots[number]);
    slots[number] = e;
    has[number] = true;
}

sloppy_outcome_t sloppy_apply(const char *content, const char *body, const char *path, void *store, const char *canonical,
                              bool section, strvec_t *notes_out, char **out_text, char **err_out, const char **err_kind) {
    *out_text = NULL;
    *err_out = NULL;
    psection_t ps;
    serr_t perr = {0};
    if (!sl_parse_section(body, content, path, false, &ps, &perr)) {
        /* one file of a multi-file payload: a section that does not parse is rejected like a file whose every
         * operation failed, so the payload's other files still apply */
        if (section) {
            *err_out = perr.msg;
            *err_kind = perr.kind;
            return SLOPPY_UNCHANGED;
        }
        serr_t e = sl_remessage(perr, xasprintf(SL_PARSE_FAILURE_NOTICE "\n%s", perr.msg));
        *err_out = e.msg;
        *err_kind = e.kind;
        return SLOPPY_FAILED;
    }
    size_t nops = ps.ops.n;
    /* operations the file already shows applied: notes beside other edits, the failure when nothing else changes */
    char **already = xcalloc(nops + 2, sizeof(char *));
    noop_t noop = {store, canonical, body, false, 0, false};
    char **removed = xcalloc(nops + 1, sizeof(char *));
    pctx_t x = {path, &noop, &ps.ops, removed};
    serr_t *rej = xcalloc(nops + 2, sizeof(serr_t));
    bool *has = xcalloc(nops + 2, sizeof(bool));
    for (size_t i = 0; i < ps.rejected.n; i++) {
        rej_put(rej, has, ps.rejected.v[i].number, ps.rejected.v[i].err);
        ps.rejected.v[i].err.msg = NULL;
    }
    /* a Replace that restates its Find byte for byte changes nothing wherever it lands */
    for (size_t i = 0; i < nops; i++)
        if (!has[i + 1] && restates_find(&ps.ops.v[i])) {
            const char *at = strstr(content, ps.ops.v[i].pattern_text);
            rej_put(rej, has, i + 1,
                    no_op_error(path, &noop, i + 1, at ? content : NULL, at ? (size_t)(at - content) : 0, -1, RESTATED_FIND));
        }
    bool *settled = xcalloc(nops + 2, sizeof(bool));
    memcpy(settled, has, (nops + 2) * sizeof(bool));
    char *text = xstrdup(content);
    onotes_t notes = {0};
    char **deletions = xcalloc(nops + 1, sizeof(char *));
    bool have_last = false;
    size_t last_match = 0;
    sizes_t pending = {0};
    for (size_t i = 0; i < nops; i++)
        if (!settled[i + 1]) vec_push(&pending, i);
    size_t *overlapped = xcalloc(nops + 2, sizeof(size_t)); /* withheld operation number -> earlier one */
    while (pending.n) {
        plan_t plan;
        plan_operations(text, &x, &pending, &plan);
        for (size_t i = 0; i < plan.rejected.n; i++) {
            size_t number = plan.rejected.v[i].number;
            serr_t e = plan.rejected.v[i].err;
            plan.rejected.v[i].err.msg = NULL;
            if (overlapped[number]) {
                char *note = overlap_note(number, overlapped[number]);
                e = sl_remessage(e, xasprintf("%s\n%s", note, e.msg));
                free(note);
            }
            rej_put(rej, has, number, e);
        }
        for (size_t i = 0; i < plan.applied.n; i++) {
            size_t number = plan.applied.v[i].op;
            free(already[number]);
            already[number] = plan.applied.v[i].note;
            plan.applied.v[i].note = NULL;
        }
        if (!have_last) {
            last_match = plan.last_match;
            have_last = true;
        }
        sort_edits(&plan.edits);
        size_t *deferred = xcalloc(nops + 2, sizeof(size_t));
        pedits_t merged;
        size_t earlier, later;
        while (!merge_edits(text, &plan.edits, deferred, nops, &merged, &earlier, &later)) deferred[later] = earlier;
        for (size_t i = merged.n; i-- > 0;) {
            pedit_t *e = &merged.v[i];
            char *t = xasprintf("%.*s%s%s", (int)e->start, text, e->repl, text + e->end);
            free(text);
            text = t;
        }
        pedits_free(&merged);
        for (size_t i = 0; i < plan.notes.n; i++)
            if (!deferred[plan.notes.v[i].op]) {
                vec_push(&notes, plan.notes.v[i]);
                plan.notes.v[i].note = NULL;
            }
        for (size_t n = 1; n <= nops; n++)
            if (plan.deletions[n] && !deferred[n]) {
                free(deletions[n]);
                deletions[n] = plan.deletions[n];
                plan.deletions[n] = NULL;
            }
        for (size_t n = 1; n <= nops; n++)
            if (overlapped[n] && !deferred[n]) {
                onote_t o = {n, overlap_note(n, overlapped[n])};
                vec_push(&notes, o);
            }
        pending.n = 0;
        for (size_t n = 1; n <= nops; n++)
            if (deferred[n]) vec_push(&pending, n - 1);
        free(overlapped);
        overlapped = deferred;
        plan_free(&plan, nops);
    }
    sloppy_outcome_t oc;
    bool unchanged = !strcmp(text, content);
    if (unchanged)
        for (size_t n = 1; n <= nops; n++)
            if (already[n]) rej_put(rej, has, n, sl_err(SL_K_NOCHANGE, xstrdup(already[n])));
    VEC(serr_t) failures = {0};
    for (size_t n = 1; n <= nops; n++)
        if (has[n]) vec_push(&failures, rej[n]);
    if (unchanged) {
        serr_t e;
        if (!join_failures(failures.v, failures.n, &e))
            e = no_op_error(path, &noop, 0, content, have_last ? last_match : 0, -1, NULL);
        *err_out = e.msg;
        *err_kind = e.kind;
        oc = SLOPPY_UNCHANGED;
        free(text);
    } else {
        /* re-locate each failure in the final text so its report quotes the file as written; a rejected operation that
         * would now apply keeps the failure it hit */
        for (size_t i = 0; i < failures.n; i++) {
            size_t number = 0;
            for (size_t n = 1, k = 0; n <= nops; n++)
                if (has[n] && k++ == i) number = n;
            if (settled[number]) continue;
            char **rm = xcalloc(nops + 1, sizeof(char *));
            for (size_t k = 0; k < nops; k++) rm[k] = removed[k] ? xstrdup(removed[k]) : NULL;
            pctx_t y = {path, &noop, &ps.ops, rm};
            sizes_t one = {0};
            vec_push(&one, number - 1);
            plan_t plan;
            plan_operations(text, &y, &one, &plan);
            if (plan.rejected.n) {
                failures.v[i] = plan.rejected.v[plan.rejected.n - 1].err;
                plan.rejected.v[plan.rejected.n - 1].err.msg = NULL;
                sl_err_free(&rej[number]);
                rej[number] = failures.v[i];
            }
            plan_free(&plan, nops);
            vec_free(&one);
            for (size_t k = 0; k < nops; k++) free(rm[k]);
            free(rm);
        }
        serr_t e;
        if (join_failures(failures.v, failures.n, &e)) {
            *err_out = e.msg;
            *err_kind = e.kind;
        }
        if (store) hl_reset_noop(store, canonical);
        for (size_t i = 0; i < ps.notes.n; i++) strvec_push(notes_out, ps.notes.v[i]);
        for (size_t i = 0; i < notes.n; i++) strvec_push(notes_out, notes.v[i].note);
        for (size_t n = 1; n <= nops; n++)
            if (deletions[n]) strvec_push(notes_out, deletions[n]);
        for (size_t n = 1; n <= nops; n++) {
            if (!already[n]) continue;
            const char *word = strstr(already[n], "Operation");
            if (word)
                strvec_push_own(notes_out, xasprintf("Note: %.*soperation%s", (int)(word - already[n]), already[n],
                                                     word + strlen("Operation")));
            else
                strvec_push_own(notes_out, xasprintf("Note: %s", already[n]));
        }
        *out_text = text;
        oc = SLOPPY_CHANGED;
    }
    vec_free(&failures);
    for (size_t n = 0; n <= nops + 1; n++)
        if (has[n]) sl_err_free(&rej[n]);
    free(rej);
    free(has);
    free(settled);
    free(overlapped);
    onotes_free(&notes);
    for (size_t n = 0; n <= nops; n++) free(deletions[n]);
    free(deletions);
    for (size_t n = 0; n <= nops + 1; n++) free(already[n]);
    free(already);
    vec_free(&pending);
    for (size_t i = 0; i < nops; i++) free(removed[i]);
    free(removed);
    sl_psection_free(&ps);
    return oc;
}
