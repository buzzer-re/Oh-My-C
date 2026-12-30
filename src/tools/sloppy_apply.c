/* sloppy_apply.c - "sloppy" edit mode, matching and application: pattern parsing, candidate location (raw,
 * normalized, fuzzy and punctuation ladders, block ranges), replacement planning, overlap reconciliation and the
 * per-section apply that rejects failing operations alone.
 * Port of omp crates/edit/src/modes/sloppy/apply.rs (v19.7.0). */
#include "sloppy_int.h"

#include "hashline.h"

/* ======================================================================================
 * normalized text
 * ====================================================================================== */

/* whitespace/punctuation-normalized text with per-normalized-byte maps back to source byte offsets */
typedef struct {
    char *text;
    size_t n;
    size_t *starts, *ends;
} ntext_t;

/* Rust char::is_ascii_whitespace */
static bool ascii_ws(uint32_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == 0x0c; }

static void ntext_init(ntext_t *t, const char *s, size_t len) {
    sb_t b = SB_INIT;
    sizes_t st = {0}, en = {0};
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        int k = utf8_decode(s + i, len - i, &cp);
        size_t start = i, end = i + (size_t)k;
        i = end;
        if (ascii_ws(cp)) continue;
        size_t before = b.len;
        if (cp < 0x80) sb_putc(&b, (char)cp);
        else {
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

static void ntext_free(ntext_t *t) {
    free(t->text);
    free(t->starts);
    free(t->ends);
    memset(t, 0, sizeof *t);
}

static char *norm(const char *s) {
    ntext_t t;
    ntext_init(&t, s, strlen(s));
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

typedef struct {
    size_t a, b;
} range_t;
typedef VEC(range_t) ranges_t;

/* one text operations are located in, normalized at most once however many operations search it */
typedef struct {
    const char *content;
    size_t len;
    bool ready;
    ntext_t normalized;
    /* spans of `content` earlier passes of this call wrote: every operation matches the original file */
    const range_t *written;
    size_t nwritten;
} hay_t;

static const ntext_t *hay_norm(hay_t *h) {
    if (!h->ready) {
        ntext_init(&h->normalized, h->content, h->len);
        h->ready = true;
    }
    return &h->normalized;
}

/* ======================================================================================
 * small helpers
 * ====================================================================================== */

static bool char_boundary(const char *s, size_t len, size_t i) { return i >= len || ((unsigned char)s[i] & 0xC0) != 0x80; }

static size_t line_start(const char *c, size_t off) {
    while (off > 0 && c[off - 1] != '\n') off--;
    return off;
}

static size_t line_end(const char *c, size_t len, size_t off) {
    const char *nl = memchr(c + off, '\n', len - off);
    return nl ? (size_t)(nl - c) : len;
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

static bool blank_range(const char *c, size_t a, size_t b) { return b <= a || sl_blankn(c + a, b - a); }

static bool hws_only(const char *s, size_t a, size_t b) {
    for (size_t i = a; i < b; i++)
        if (s[i] != ' ' && s[i] != '\t') return false;
    return true;
}

static bool starts_hws(const char *s) { return *s == ' ' || *s == '\t'; }

/* trim() == "…" */
static bool trimmed_is_gap(const char *s, size_t len) {
    size_t a = sl_lead_ws(s, len), t = sl_trail_ws(s + a, len - a);
    return len - a - t == SL_GAP_LEN && !memcmp(s + a, SL_GAP, SL_GAP_LEN);
}

static bool contains_n(const char *s, size_t len, char ch) { return memchr(s, ch, len) != NULL; }

/* leading ' ' / '\t' width */
static size_t indent_width(const char *line) {
    size_t n = 0;
    while (line[n] == ' ' || line[n] == '\t') n++;
    return n;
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

static bool is_word(uint32_t cp) { return sl_ident_char(cp); }

static uint32_t cp_before(const char *s, size_t at) {
    if (!at) return 0;
    size_t i = at - 1;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80 && at - i < 4) i--;
    uint32_t cp;
    utf8_decode(s + i, at - i, &cp);
    return cp;
}

static uint32_t cp_at(const char *s, size_t len, size_t at) {
    if (at >= len) return 0;
    uint32_t cp;
    utf8_decode(s + at, len - at, &cp);
    return cp;
}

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
    if (strchr(text, '\n') && str_count(text, "\n") + 1 <= 8) {
        char *shown = sl_defuse_row_start_headers(text), *r = xasprintf("\n%s", shown);
        free(shown);
        return r;
    }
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

/* ======================================================================================
 * patterns (parse_pattern)
 * ====================================================================================== */

typedef struct {
    bool gap;
    char *text, *norm; /* literal */
    size_t capture;    /* gap */
    bool line_bounded;
    bool block; /* a `…` alone on its line between two lines: elides the middle of a block */
    size_t opener_indent, closer_indent;
} ptok_t;
typedef VEC(ptok_t) ptoks_t;

typedef struct {
    ptoks_t tokens;
    bool lead, trail; /* open-ended `…` edges */
    char *fallback;   /* the whole Find normalized (gaps as text), NULL for a literal pattern */
} ppat_t;

static void pattern_free(ppat_t *p) {
    for (size_t i = 0; i < p->tokens.n; i++) {
        free(p->tokens.v[i].text);
        free(p->tokens.v[i].norm);
    }
    vec_free(&p->tokens);
    free(p->fallback);
    memset(p, 0, sizeof *p);
}

static size_t ngaps(const ppat_t *p) {
    size_t n = 0;
    for (size_t i = 0; i < p->tokens.n; i++) n += p->tokens.v[i].gap;
    return n;
}

static bool has_block_gap(const ppat_t *p) {
    for (size_t i = 0; i < p->tokens.n; i++)
        if (p->tokens.v[i].gap && p->tokens.v[i].block) return true;
    return false;
}

static void literal_pattern(const char *pattern, ppat_t *out) {
    memset(out, 0, sizeof *out);
    ptok_t t = {.text = xstrdup(pattern), .norm = norm(pattern)};
    vec_push(&out->tokens, t);
}

/* authored indentation around the `…` line at [ls, le) of `pattern`; false when no line precedes or follows it */
static bool block_gap(const char *pattern, size_t ls, size_t le, size_t *opener, size_t *closer) {
    char *head = xstrndup(pattern, ls);
    strvec_t before = sl_lines(head), after = sl_lines(pattern + le);
    free(head);
    const char *o = NULL, *c = NULL;
    for (size_t i = before.n; i-- > 0 && !o;)
        if (!sl_blank(before.v[i])) o = before.v[i];
    for (size_t i = 0; i < after.n && !c; i++)
        if (!sl_blank(after.v[i])) c = after.v[i];
    bool ok = o && c;
    if (ok) {
        *opener = indent_width(o);
        *closer = indent_width(c);
    }
    strvec_free(&before);
    strvec_free(&after);
    return ok;
}

static void flush_literal(ptoks_t *tokens, sb_t *literal) {
    if (!literal->len) return;
    char *n = norm(sb_cstr(literal));
    if (!*n) {
        free(n);
        sb_clear(literal);
        return;
    }
    ptok_t t = {.text = sb_detach(literal), .norm = n};
    vec_push(tokens, t);
}

static bool parse_pattern(const char *pattern, size_t number, ppat_t *out, serr_t *err) {
    if (!strstr(pattern, SL_GAP)) {
        literal_pattern(pattern, out);
        return true;
    }
    memset(out, 0, sizeof *out);
    sb_t literal = SB_INIT;
    size_t captures = 0, len = strlen(pattern);
    for (size_t i = 0; i < len;) {
        if (!strncmp(pattern + i, SL_GAP, SL_GAP_LEN)) {
            flush_literal(&out->tokens, &literal);
            if (out->tokens.n && out->tokens.v[out->tokens.n - 1].gap) {
                sb_free(&literal);
                pattern_free(out);
                *err = sl_errf(SL_K_MATCH,
                               "Operation %zu has adjacent " SL_GAP ": as an omission it takes one ellipsis, and as "
                               "literal text (such as a `" SL_GAP SL_GAP "`) it is not in the file as typed.",
                               number);
                return false;
            }
            size_t ls = line_start(pattern, i), le = line_end(pattern, len, i + SL_GAP_LEN);
            bool before_blank = blank_range(pattern, ls, i), after_blank = blank_range(pattern, i + SL_GAP_LEN, le);
            ptok_t t = {.gap = true, .capture = captures++, .line_bounded = !before_blank && !after_blank};
            if (before_blank && after_blank) t.block = block_gap(pattern, ls, le, &t.opener_indent, &t.closer_indent);
            vec_push(&out->tokens, t);
            i += SL_GAP_LEN;
            continue;
        }
        size_t k = sl_cp_len(pattern + i);
        sb_appendn(&literal, pattern + i, k);
        i += k;
    }
    flush_literal(&out->tokens, &literal);
    sb_free(&literal);
    size_t lead = 0;
    while (out->tokens.n && out->tokens.v[0].gap) {
        memmove(out->tokens.v, out->tokens.v + 1, (out->tokens.n - 1) * sizeof(ptok_t));
        out->tokens.n--;
        lead++;
    }
    size_t trail = 0;
    while (out->tokens.n && out->tokens.v[out->tokens.n - 1].gap) {
        out->tokens.n--;
        trail++;
    }
    out->lead = lead > 0;
    out->trail = trail > 0;
    /* an edge gap spans nothing inside the match: the newline joining a whole-line `…` to its neighbour belongs to the
     * gap, and the surviving captures renumber from zero */
    if (out->lead && out->tokens.n && !out->tokens.v[0].gap && out->tokens.v[0].text[0] == '\n') {
        char *t = out->tokens.v[0].text;
        const char *rest = t + 1 + (t[1] == '\r');
        char *nt = xstrdup(rest);
        free(t);
        out->tokens.v[0].text = nt;
    }
    if (out->trail && out->tokens.n && !out->tokens.v[out->tokens.n - 1].gap) {
        char *t = out->tokens.v[out->tokens.n - 1].text;
        size_t tl = strlen(t);
        if (tl && t[tl - 1] == '\n') {
            t[--tl] = 0;
            if (tl && t[tl - 1] == '\r') t[--tl] = 0;
        }
    }
    bool any_literal = false, visible = false;
    for (size_t i = 0; i < out->tokens.n; i++) {
        ptok_t *t = &out->tokens.v[i];
        if (t->gap) t->capture -= lead;
        else {
            any_literal = true;
            visible |= visible_identifier(t->norm);
        }
    }
    if (!any_literal || !visible) {
        pattern_free(out);
        *err = any_literal ? sl_errf(SL_K_MATCH,
                                     "Operation %zu pattern is too generic; include a distinctive name or statement.",
                                     number)
                           : sl_errf(SL_K_MATCH, "Operation %zu needs visible current text.", number);
        return false;
    }
    out->fallback = norm(pattern);
    return true;
}

/* ======================================================================================
 * occurrences
 * ====================================================================================== */

typedef struct {
    size_t start, end, distance, punct;
} occ_t;
typedef VEC(occ_t) occs_t;

/* every (overlapping) occurrence, stepping one character past each hit */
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

static char *signature(const char *text, size_t len, bool words) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        int k = utf8_decode(text + i, len - i, &cp);
        if (sl_ident_char(cp) == words) sb_appendn(&b, text + i, (size_t)k);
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

/* levenshtein over code points, or SIZE_MAX above `max` (fuzzy.rs levenshtein_within) */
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
        if (c < 128) d->ascii[c * d->words + word] |= bit;
        else {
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

/* fuzzy occurrences of the normalized `pattern` in `n`: identifier characters kept exactly (the tier forgives
 * whitespace and punctuation only), and never a span whose source crosses more line breaks than `max_breaks` (its
 * edits would take characters from a neighbouring line) */
static occs_t fuzzy_occurrences(const ntext_t *n, const char *source, size_t slen, const char *pattern,
                                size_t max_breaks, bool allow_punct) {
    occs_t none = {0};
    const char *content = n->text;
    size_t clen = n->n;
    /* work limits only: JS measured UTF-16 units; byte lengths are acceptable here */
    if (!clen || clen > 50000) return none;
    size_t pl = strlen(pattern);
    if (pl < 6) return exact_occurrences(content, clen, pattern);
    size_t limit = MIN((size_t)3, MAX((size_t)1, (size_t)((double)pl * 0.12)));
    size_t seed = MIN((size_t)5, MAX((size_t)3, pl > limit ? pl - limit : 0));
    size_t offsets[3] = {0, (pl - seed) / 2, pl - seed};
    char *structural = signature(pattern, pl, false), *words = signature(pattern, pl, true);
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
            if (have && best.distance == 0) break;
            size_t max = have ? MIN(limit, best.distance - 1) : limit;
            size_t end = start + length;
            if (end > clen || !char_boundary(content, clen, end)) continue;
            size_t sa = src_start(n, start, slen), sb = src_end(n, end, slen), breaks = 0;
            for (size_t q = sa; q < sb; q++) breaks += source[q] == '\n';
            if (breaks > max_breaks) continue;
            char *ws = signature(content + start, length, true);
            bool same_words = !strcmp(ws, words);
            free(ws);
            if (!same_words) continue;
            char *sig = signature(content + start, length, false);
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
    free(words);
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

typedef struct {
    size_t start, end;
    strvec_t caps;
    sizes_t tuple;
    bool literal_gaps; /* located through the literal fallback: `@@:rep` ellipses are literal too */
    bool fuzzy;        /* located by the fuzzy tier: the file text differs from the Find's */
} cand_t;
typedef VEC(cand_t) cands_t;

static cand_t cand_literal(size_t start, size_t end) {
    cand_t c = {start, end, {0}, {0}, false, false};
    return c;
}

static void cand_free(cand_t *c) {
    strvec_free(&c->caps);
    vec_free(&c->tuple);
}

static void cands_free(cands_t *v) {
    for (size_t i = 0; i < v->n; i++) cand_free(&v->v[i]);
    vec_free(v);
}

static bool caps_equal(const strvec_t *a, const strvec_t *b) {
    if (a->n != b->n) return false;
    for (size_t i = 0; i < a->n; i++)
        if (strcmp(a->v[i], b->v[i])) return false;
    return true;
}

static int cmp_cand(const void *a, const void *b) {
    const cand_t *x = a, *y = b;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    if (x->end != y->end) return x->end < y->end ? -1 : 1;
    for (size_t i = 0; i < x->tuple.n && i < y->tuple.n; i++)
        if (x->tuple.v[i] != y->tuple.v[i]) return x->tuple.v[i] < y->tuple.v[i] ? -1 : 1;
    return x->tuple.n < y->tuple.n ? -1 : x->tuple.n > y->tuple.n;
}

enum { MODE_RAW, MODE_NORMALIZED, MODE_FUZZY };

static bool starts_in_comment_opener(const char *content, size_t offset) {
    const char *tail = content + offset;
    if (*tail != '*' && *tail != '/') return false;
    size_t ls = line_start(content, offset), a = ls;
    while (a < offset && ascii_ws((unsigned char)content[a])) a++;
    if (a == offset) return str_starts(tail, "/*");
    if (*tail != '*' || content[a] != '/') return false;
    for (size_t i = a + 1; i < offset; i++)
        if (content[i] != '*') return false;
    return true;
}

typedef struct {
    const char *content;
    size_t clen;
    const ntext_t *n;
    const ppat_t *p;
    int mode;
    bool allow_punct, strict_blocks;
    const size_t *lits; /* token indices of the literals */
    size_t nlits;
    occs_t *occ; /* per literal */
} search_t;

static size_t s_start(const search_t *s, size_t off) { return s->mode == MODE_RAW ? off : src_start(s->n, off, s->clen); }
static size_t s_end(const search_t *s, size_t off) { return s->mode == MODE_RAW ? off : src_end(s->n, off, s->clen); }

/* source range of an occurrence's text without surrounding whitespace */
static void visible_span(const search_t *s, occ_t o, size_t *a, size_t *b) {
    if (s->mode == MODE_RAW) {
        size_t len = o.end - o.start;
        *a = o.start + sl_lead_ws(s->content + o.start, len);
        *b = o.start + len - sl_trail_ws(s->content + o.start, len);
        return;
    }
    *a = s_start(s, o.start);
    *b = s_end(s, o.end);
}

/* whether `closer` is the closing line a block range (first line, `…`, last line) asks for: it starts its file line,
 * ends it when it is the whole last line of the Find, and sits against the opening line as authored */
static bool closes_block(const search_t *s, size_t token_index, const ptok_t *gap, occ_t opener, occ_t closer) {
    const char *c = s->content;
    size_t cs, ce;
    visible_span(s, closer, &cs, &ce);
    size_t cl = line_start(c, cs);
    if (!hws_only(c, cl, cs)) return false;
    const ptok_t *tok = &s->p->tokens.v[token_index];
    bool ends_find = token_index + 1 == s->p->tokens.n && !s->p->trail;
    if (ends_find) {
        char *t = sl_trimn(tok->text, strlen(tok->text));
        bool one_line = !strchr(t, '\n');
        free(t);
        if (one_line && !blank_range(c, ce, line_end(c, s->clen, ce))) return false;
    }
    size_t oa, oe;
    visible_span(s, opener, &oa, &oe);
    size_t opener_indent = indent_width(c + line_start(c, oe)), closer_indent = cs - cl;
    int authored = (gap->closer_indent > gap->opener_indent) - (gap->closer_indent < gap->opener_indent);
    int actual = (closer_indent > opener_indent) - (closer_indent < opener_indent);
    return authored == actual || (gap->closer_indent > 0 && gap->closer_indent == closer_indent);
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

/* the position in `lits` of a token index */
static size_t lit_pos(const search_t *s, size_t token) {
    for (size_t k = 0; k < s->nlits; k++)
        if (s->lits[k] == token) return k;
    return 0;
}

/* whether occurrence `o` may follow `prev` for the literal at position k */
static bool may_follow(const search_t *s, size_t k, occ_t prev, occ_t o) {
    size_t from = s->lits[k - 1] + 1, to = s->lits[k];
    bool has_gap = false, bounded = false;
    const ptok_t *block = NULL;
    for (size_t i = from; i < to; i++) {
        const ptok_t *t = &s->p->tokens.v[i];
        if (!t->gap) continue;
        has_gap = true;
        bounded |= t->line_bounded;
        if (t->block && !block) block = t;
    }
    if (has_gap ? o.start < prev.end : o.start != prev.end) return false;
    if (bounded) {
        size_t a = s_end(s, prev.end), b = s_start(s, o.start);
        if (a < b && contains_n(s->content + a, b - a, '\n')) return false;
    }
    if (s->strict_blocks && block && !closes_block(s, to, block, prev, o)) return false;
    return true;
}

/* every way the pattern matches the content in `mode`; *overflow when the work limits ran out */
static cands_t collect_candidates(const char *content, size_t clen, const ntext_t *n, const ppat_t *p, int mode,
                                  bool allow_punct, bool strict_blocks, bool *overflow) {
    cands_t out = {0};
    *overflow = false;
    sizes_t lits = {0};
    for (size_t i = 0; i < p->tokens.n; i++)
        if (!p->tokens.v[i].gap) vec_push(&lits, i);
    occs_t *occ = xcalloc(lits.n ? lits.n : 1, sizeof *occ);
    bool empty = false;
    for (size_t k = 0; k < lits.n && !empty; k++) {
        const ptok_t *t = &p->tokens.v[lits.v[k]];
        occs_t v = mode == MODE_RAW          ? exact_occurrences(content, clen, t->text)
                   : mode == MODE_NORMALIZED ? exact_occurrences(n->text, n->n, t->norm)
                                             : fuzzy_occurrences(n, content, clen, t->norm, str_count(t->text, "\n"),
                                                                 allow_punct);
        const char *ts = t->text;
        while (*ts && ascii_ws((unsigned char)*ts)) ts++;
        if (mode != MODE_RAW && ts[0] == '*' && (ts[1] == ' ' || ts[1] == '\t')) {
            size_t w = 0;
            for (size_t i = 0; i < v.n; i++)
                if (!starts_in_comment_opener(content, src_start(n, v.v[i].start, clen))) v.v[w++] = v.v[i];
            v.n = w;
        }
        occ[k] = v;
        empty = !v.n;
    }
    if (empty || !lits.n) goto done;
    search_t s = {content, clen, n, p, mode, allow_punct, strict_blocks, lits.v, lits.n, occ};
    size_t L = lits.n, combinations = 0;
    size_t *it = xcalloc(L + 1, sizeof *it);
    occ_t *chosen = xcalloc(L, sizeof *chosen);
    size_t total_caps = ngaps(p);
    /* depth-first over one occurrence per literal, iteratively (patterns are model input) */
    long k = 0;
    it[0] = 0;
    bool entering = true; /* each new level is a visit, which first checks the work limits */
    for (;;) {
        if (entering && (out.n >= SL_MAX_CANDIDATES || combinations >= SL_MAX_COMBINATIONS)) {
            *overflow = true;
            break;
        }
        entering = false;
        if ((size_t)k == L) {
            size_t edits = 0;
            for (size_t q = 0; q < L; q++) edits += chosen[q].punct;
            if (!(allow_punct && edits > 1)) {
                combinations++;
                cand_t c = {s_start(&s, chosen[0].start), s_end(&s, chosen[L - 1].end), {0}, {0}, false, false};
                for (size_t q = 0; q < total_caps; q++) strvec_push(&c.caps, "");
                bool ok = true;
                for (size_t ti = 0; ti < p->tokens.n && ok; ti++) {
                    const ptok_t *t = &p->tokens.v[ti];
                    if (!t->gap) continue;
                    long bi = preceding_literal(&p->tokens, ti), ai = following_literal(&p->tokens, ti + 1);
                    if (bi < 0 || ai < 0) {
                        ok = false;
                        break;
                    }
                    size_t a = s_end(&s, chosen[lit_pos(&s, (size_t)bi)].end);
                    size_t b = s_start(&s, chosen[lit_pos(&s, (size_t)ai)].start);
                    free(c.caps.v[t->capture]);
                    c.caps.v[t->capture] = substr(content, a, b);
                }
                for (size_t q = 0; q < L && ok; q++) {
                    vec_push(&c.tuple, chosen[q].start);
                    c.fuzzy |= chosen[q].distance > 0;
                }
                bool dup = !ok;
                for (size_t q = 0; q < out.n && !dup; q++)
                    dup = out.v[q].start == c.start && out.v[q].end == c.end && caps_equal(&out.v[q].caps, &c.caps);
                if (dup) cand_free(&c);
                else vec_push(&out, c);
            }
            if (--k < 0) break;
            continue;
        }
        const occs_t *v = &occ[k];
        while (it[k] < v->n && k > 0 && !may_follow(&s, (size_t)k, chosen[k - 1], v->v[it[k]])) it[k]++;
        if (it[k] >= v->n) {
            if (--k < 0) break;
            continue;
        }
        chosen[k] = v->v[it[k]++];
        k++;
        if ((size_t)k < L) it[k] = 0;
        entering = true;
    }
    free(it);
    free(chosen);
    if (out.n) xqsort(out.v, out.n, sizeof(cand_t), cmp_cand);
    /* for each opening, retain the nearest closing span and all distinct captures at that span */
    {
        size_t w = 0;
        bool have = false;
        size_t ns = 0, ne = 0;
        for (size_t i = 0; i < out.n; i++) {
            bool keep;
            if (have && out.v[i].start == ns) keep = out.v[i].end == ne;
            else {
                have = true;
                ns = out.v[i].start;
                ne = out.v[i].end;
                keep = true;
            }
            if (keep) out.v[w++] = out.v[i];
            else cand_free(&out.v[i]);
        }
        out.n = w;
    }
done:
    for (size_t i = 0; i < lits.n; i++) vec_free(&occ[i]);
    free(occ);
    vec_free(&lits);
    return out;
}

/* ======================================================================================
 * failures
 * ====================================================================================== */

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
        ntext_init(&r.n, lines.v[i], strlen(lines.v[i]));
        if (r.n.n) {
            size_t cn;
            uint32_t *cc = decode_n(r.n.text, r.n.n, &cn);
            size_t denom = MAX(MAX(pn, cn), (size_t)1); /* in characters (omp ca70cdcaf3) */
            r.score = (double)pdist_distance(&d, cc, cn) / (double)denom;
            free(cc);
            r.line = lines.v[i];
            r.len = strlen(lines.v[i]);
            r.offset = offset;
            /* stable insert by score, keep the best three */
            size_t at = nr;
            while (at > 0 && ranked[at - 1].score > r.score) at--;
            if (at < 3) {
                if (nr == 3) ntext_free(&ranked[2].n);
                else nr++;
                memmove(ranked + at + 1, ranked + at, (nr - 1 - at) * sizeof(ranked_t));
                ranked[at] = r;
            } else ntext_free(&r.n);
        } else ntext_free(&r.n);
        offset += strlen(lines.v[i]) + 1;
    }
    closest_t best;
    if (!nr) best = (closest_t){xstrdup(pattern), 0, 1.0};
    else {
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
                    size_t cn;
                    uint32_t *cc = decode_n(n->text + start, width, &cn);
                    size_t denom = MAX(MAX(pn, cn), (size_t)1);
                    double score = (double)pdist_distance(&d, cc, cn) / (double)denom;
                    free(cc);
                    if (score >= best.score) continue;
                    size_t rs = src_start(n, start, 0), re = src_end(n, end, ranked[r].len);
                    free(best.text);
                    best = (closest_t){substr(ranked[r].line, rs, re), ranked[r].offset + rs, score};
                }
            }
    }
    for (size_t r = 0; r < nr; r++) ntext_free(&ranked[r].n);
    strvec_free(&lines);
    pdist_free(&d);
    return best;
}

/* one normalized line as code points */
typedef struct {
    ntext_t n;
    uint32_t *cp;
    size_t ncp;
} cline_t;

static cline_t cline_new(const char *line) {
    cline_t c;
    ntext_init(&c.n, line, strlen(line));
    c.cp = decode_n(c.n.text, c.n.n, &c.ncp);
    return c;
}

static void cline_free(cline_t *c) {
    ntext_free(&c->n);
    free(c->cp);
}

/* byte length of the first `count` code points of a normalized line */
static size_t cline_bytes(const cline_t *c, size_t count) {
    size_t i = 0;
    uint32_t cp;
    while (count-- && i < c->n.n) i += (size_t)utf8_decode(c->n.text + i, c->n.n - i, &cp);
    return i;
}

/* closest_fragment for text spanning lines: the run of lines each close to its counterpart, with their mean score. Text may
 * start or end inside a line, so the outer lines give only the part it covers. Without one such run, or with two equally
 * close, only the offset nearest the first line is useful (empty text, score 1) */
static closest_t closest_lines(const char *content, const char *pattern) {
    strvec_t want = sl_split(pattern), lines = sl_split(content);
    size_t nw = want.n, last = nw - 1;
    cline_t *w = xcalloc(nw, sizeof *w), *c = xcalloc(lines.n, sizeof *c);
    pdist_t *d = xcalloc(nw, sizeof *d);
    size_t *at = xcalloc(lines.n + 1, sizeof *at);
    for (size_t i = 0; i < nw; i++) {
        w[i] = cline_new(want.v[i]);
        pdist_init(&d[i], w[i].cp, w[i].ncp);
    }
    for (size_t i = 0; i < lines.n; i++) {
        c[i] = cline_new(lines.v[i]);
        at[i + 1] = at[i] + strlen(lines.v[i]) + 1;
    }
#define LINE_SCORE(i, cps, n) ((double)pdist_distance(&d[i], cps, n) / (double)MAX(MAX(w[i].ncp, (size_t)(n)), (size_t)1))
    bool have = false, tied = false;
    size_t bs = 0, be = 0;
    double bt = 0;
    for (size_t r = 0; r + nw <= lines.n; r++) {
        double total = 0;
        size_t start = at[r], end = at[r + last] + strlen(lines.v[r + last]);
        bool close = true;
        for (size_t i = 0; i < nw && close; i++) {
            cline_t *l = &c[r + i];
            double score = LINE_SCORE(i, l->cp, l->ncp);
            size_t extra = l->ncp > w[i].ncp ? l->ncp - w[i].ncp : 0;
            if (extra && i == 0) {
                double part = LINE_SCORE(i, l->cp + extra, l->ncp - extra);
                if (part < score) {
                    score = part;
                    start = at[r] + src_start(&l->n, cline_bytes(l, extra), 0);
                }
            } else if (extra && i == last) {
                double part = LINE_SCORE(i, l->cp, w[i].ncp);
                if (part < score) {
                    score = part;
                    end = at[r + i] + src_end(&l->n, cline_bytes(l, w[i].ncp), strlen(lines.v[r + i]));
                }
            }
            close = score < 0.35;
            total += score;
        }
        if (!close || (have && total > bt)) continue;
        tied = have && total == bt;
        if (!tied) have = true, bs = start, be = end, bt = total;
    }
#undef LINE_SCORE
    closest_t best;
    if (have && !tied) best = (closest_t){substr(content, bs, be), bs, bt / (double)nw};
    else {
        size_t first = 0;
        while (first < last && !w[first].n.n) first++;
        best = closest_fragment(content, w[first].n.text);
        free(best.text);
        best.text = xstrdup("");
        best.score = 1;
    }
    for (size_t i = 0; i < nw; i++) {
        cline_free(&w[i]);
        pdist_free(&d[i]);
    }
    for (size_t i = 0; i < lines.n; i++) cline_free(&c[i]);
    free(w), free(c), free(d), free(at);
    strvec_free(&want);
    strvec_free(&lines);
    return best;
}

static serr_t no_match_error(hay_t *h, const ppat_t *p, const sop_t *op, size_t number, const char *path) {
    const char *content = h->content;
    const ntext_t *n = hay_norm(h);
    size_t nl = 0;
    for (size_t i = 0; i < p->tokens.n; i++) nl += !p->tokens.v[i].gap;
    const char **texts = xcalloc(nl ? nl : 1, sizeof *texts), **needles = xcalloc(nl ? nl : 1, sizeof *needles);
    for (size_t i = 0, k = 0; i < p->tokens.n; i++)
        if (!p->tokens.v[i].gap) {
            texts[k] = p->tokens.v[i].text;
            needles[k++] = p->tokens.v[i].norm;
        }
    if (!nl) {
        texts[0] = needles[0] = op->pattern;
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
        } else if (has_block_gap(p)) {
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
            failed = xstrdup("could not align: every fragment occurs in order, but not as one span the old side "
                             "describes (a " SL_GAP " inside a line never crosses lines)");
        }
    }
    const char *literal = texts[index];
    const occs_t *occ = found[index].n ? &found[0] : &found[index];
    char *frag = shown_fragment(literal);
    char *reason = xasprintf("Failed fragment: %s %s.", frag, failed);
    free(frag);
    free(failed);
    char *first = op->all ? xasprintf("Operation %zu (@@:repn) found 0 matches in %s. %s", number, path, reason)
                          : xasprintf("Operation %zu did not match %s. %s", number, path, reason);
    free(reason);
    /* the newline joining a fragment to a `…` stays out of the comparison */
    size_t cl = strlen(literal), cs = 0;
    while (cs < cl && literal[cs] == '\n') cs++;
    while (cl > cs && literal[cl - 1] == '\n') cl--;
    char *core = xstrndup(literal + cs, cl - cs);
    closest_t closest;
    if (strchr(core, '\n')) closest = closest_lines(content, core);
    else {
        ntext_t cn;
        ntext_init(&cn, core, strlen(core));
        closest = closest_fragment(content, cn.text);
        ntext_free(&cn);
    }
    size_t offset = occ->n ? src_start(n, occ->v[0].start, 0) : closest.offset;
    char *correction;
    if (!occ->n && closest.score < 0.35 && *closest.text) {
        /* replacen(core, closest, 1) */
        const char *hit = strstr(op->pattern, core);
        char *corrected = !*core ? xasprintf("%s%s", closest.text, op->pattern)
                          : hit     ? xasprintf("%.*s%s%s", (int)(hit - op->pattern), op->pattern, closest.text,
                                                hit + strlen(core))
                                    : xstrdup(op->pattern);
        char *payload = sl_operation_payload(op, path, op->all, corrected);
        correction = xasprintf("Copy-ready corrected operation:\n%s", payload);
        free(payload);
        free(corrected);
    } else
        correction = xstrdup("No copy-ready correction — the closest current text is only a fuzzy match. Re-read the "
                             "region above and rebuild the old side from the exact current text.");
    char *preview = numbered_preview(content, offset);
    char *msg = xasprintf("%s\nCurrent file content near the closest match (no re-read needed):\n%s\n%s", first, preview,
                          correction);
    free(preview);
    free(correction);
    free(first);
    free(closest.text);
    free(core);
    for (size_t i = 0; i < nl; i++) vec_free(&found[i]);
    free(found);
    free(texts);
    free(needles);
    return sl_err(SL_K_MATCH, msg);
}

/* ======================================================================================
 * locating
 * ====================================================================================== */

static bool same_rewrite_for_all(const sop_t *op, const cands_t *c) {
    if (op->rw != SL_REPLACE) return false;
    size_t gaps = str_count(op->text, SL_GAP);
    for (size_t i = 0; i < gaps && i < c->v[0].caps.n; i++)
        for (size_t k = 0; k < c->n; k++)
            if (strcmp(c->v[k].caps.v[i], c->v[0].caps.v[i])) return false;
    return true;
}

/* for a @@:repn whose old side is one bare identifier, drop the matches inside a longer identifier */
static void retain_whole_words(const char *content, size_t clen, const char *find, cands_t *c) {
    size_t fl = strlen(find), a = sl_lead_ws(find, fl);
    size_t b = fl - sl_trail_ws(find + a, fl - a);
    if (a >= b) return;
    uint32_t cp;
    size_t i = a + (size_t)utf8_decode(find + a, b - a, &cp);
    if (!(sl_alpha(cp) || cp == '_' || cp == '$')) return;
    while (i < b) {
        i += (size_t)utf8_decode(find + i, b - i, &cp);
        if (!is_word(cp)) return;
    }
    size_t w = 0;
    for (size_t k = 0; k < c->n; k++) {
        cand_t *x = &c->v[k];
        size_t len = x->end - x->start;
        size_t s = x->start + sl_lead_ws(content + x->start, len);
        size_t e = x->start + len - sl_trail_ws(content + x->start, len);
        bool keep = !is_word(cp_before(content, s)) && !(e < clen && is_word(cp_at(content, clen, e)));
        if (keep) c->v[w++] = *x;
        else cand_free(x);
    }
    c->n = w;
}

/* whether [start, end) spans whole lines: only blanks share its first line before it and its last line after it */
static bool covers_whole_lines(const char *content, size_t clen, size_t start, size_t end) {
    size_t aa = end, ab = end;
    if (!(end > start && content[end - 1] == '\n')) ab = line_end(content, clen, end);
    return blank_range(content, line_start(content, start), start) && blank_range(content, aa, ab);
}

/* the leading blanks of a text's first line, as a length */
static size_t indentation_len(const char *s) { return indent_width(s); }

/* the one match among several that `find` states as typed: the only one spanning whole lines, else the only one (of
 * the whole-line matches, when there are any) at the indentation `find` was typed with; -1 when none */
static long preferred_candidate(const char *content, size_t clen, const char *find, const cands_t *c) {
    sizes_t whole = {0};
    for (size_t i = 0; i < c->n; i++)
        if (covers_whole_lines(content, clen, c->v[i].start, c->v[i].end)) vec_push(&whole, i);
    long r = -1;
    if (whole.n == 1) r = (long)whole.v[0];
    else {
        size_t tl = indentation_len(find), hits = 0;
        long only = -1;
        size_t pool = whole.n ? whole.n : c->n;
        for (size_t q = 0; q < pool; q++) {
            size_t i = whole.n ? whole.v[q] : q;
            const char *line = content + line_start(content, c->v[i].start);
            size_t il = indentation_len(line);
            if (il == tl && !memcmp(line, find, tl)) {
                hits++;
                only = (long)i;
            }
        }
        if (hits == 1) r = only;
    }
    vec_free(&whole);
    return r;
}

static char *operation_payload(const sop_t *op, const char *path, bool all) {
    return sl_operation_payload(op, path, all, NULL);
}

static bool resolve_candidates(hay_t *h, const ppat_t *p, const sop_t *op, size_t number, const char *path,
                               cands_t *c, serr_t *err) {
    const char *content = h->content;
    size_t clen = h->len, located = c->n;
    {
        size_t w = 0;
        for (size_t i = 0; i < c->n; i++) {
            bool hit = false;
            for (size_t k = 0; k < h->nwritten && !hit; k++)
                hit = c->v[i].start < h->written[k].b && c->v[i].end > h->written[k].a;
            if (hit) cand_free(&c->v[i]);
            else c->v[w++] = c->v[i];
        }
        c->n = w;
    }
    if (located > 0 && !c->n) {
        *err = sl_errf(SL_K_MATCH,
                       "Operation %zu matches only text an earlier operation of this call wrote, and every operation "
                       "matches the original file. Combine the overlapping operations into one, or send this one in "
                       "a separate call.",
                       number);
        return false;
    }
    if (op->all) {
        retain_whole_words(content, clen, op->pattern, c);
        if (c->n) return true;
    }
    if (c->n == 1) return true;
    if (c->n > 1 && !sl_blank(op->pattern)) {
        long chosen = preferred_candidate(content, clen, op->pattern, c);
        if (chosen >= 0) {
            cand_t keep = c->v[chosen];
            for (size_t i = 0; i < c->n; i++)
                if ((long)i != chosen) cand_free(&c->v[i]);
            c->v[0] = keep;
            c->n = 1;
            return true;
        }
    }
    if (!c->n) {
        *err = no_match_error(h, p, op, number, path);
        return false;
    }
    sb_t retries = SB_INIT;
    for (size_t i = 0; i < c->n && i < 2; i++) {
        const cand_t *x = &c->v[i];
        /* matches are substrings: name the longer line a Find covers only part of */
        size_t ls = line_start(content, x->start), le = line_end(content, clen, x->end);
        char *part = xstrdup("");
        if (!covers_whole_lines(content, clen, x->start, x->end)) {
            while (le > ls && content[le - 1] == '\r') le--;
            char *line = substr(content, ls, le), *f = display_fragment(line);
            free(part);
            part = xasprintf(" (part of the line %s)", f);
            free(f);
            free(line);
        }
        char *preview = numbered_preview(content, x->start);
        if (i) sb_append(&retries, "\n\n");
        sb_appendf(&retries, "Near line %zu%s:\n%s", line_number_at(content, x->start), part, preview);
        free(preview);
        free(part);
    }
    char *all_retry = xstrdup("");
    if (same_rewrite_for_all(op, c)) {
        char *payload = operation_payload(op, path, true);
        free(all_retry);
        all_retry = xasprintf("\n\nAll candidates receive the same rewrite; retry every match:\n%s", payload);
        free(payload);
    }
    *err = sl_errf(SL_K_MATCH,
                   "Operation %zu is ambiguous: %zu ordered tuples match.\n\nAdd context that only the intended match "
                   "has. Current matches:\n\n%s%s",
                   number, c->n, sb_cstr(&retries), all_retry);
    sb_free(&retries);
    free(all_retry);
    return false;
}

static bool locate(hay_t *h, const ppat_t *p, const sop_t *op, size_t number, const char *path, cands_t *out,
                   serr_t *err) {
    const char *content = h->content;
    size_t clen = h->len;
    const char *old = op->pattern;
    size_t ol = strlen(old);
    memset(out, 0, sizeof *out);
    if (sl_blank(old)) {
        /* match whole blank rows, never zero-width positions within visible lines */
        for (size_t start = 0; start < clen; start = line_end(content, clen, start) + 1) {
            if (strncmp(content + start, old, ol)) continue;
            if (start + ol == clen || content[start + ol] == '\n') vec_push(out, cand_literal(start, start + ol));
        }
        if (!out->n) {
            *err = sl_errf(SL_K_MATCH, "Operation %zu found 0 matching blank rows in %s.", number, path);
            return false;
        }
        return resolve_candidates(h, p, op, number, path, out, err);
    }
    if (op->all && !strstr(old, SL_GAP)) {
        /* match_indices: non-overlapping */
        for (const char *q = strstr(content, old); q; q = strstr(q + ol, old))
            vec_push(out, cand_literal((size_t)(q - content), (size_t)(q - content) + ol));
        if (out->n) return resolve_candidates(h, p, op, number, path, out, err);
    }
    const ntext_t *n = hay_norm(h);
    bool has_block = has_block_gap(p);
    /* a three-line range names its closing line; never turn it back into an unrestricted gap after the closing-line
     * checks reject every match, unless that line is distinctive text the file holds once */
    bool short_block = false;
    if (has_block && p->tokens.n == 3 && !p->tokens.v[0].gap && p->tokens.v[1].gap && !p->tokens.v[2].gap && !p->lead &&
        !p->trail) {
        char *a = sl_trimn(p->tokens.v[0].text, strlen(p->tokens.v[0].text));
        char *b = sl_trimn(p->tokens.v[2].text, strlen(p->tokens.v[2].text));
        short_block = !strchr(a, '\n') && !strchr(b, '\n');
        free(a);
        free(b);
    }
    bool unique_closer = false;
    if (short_block) {
        const char *closer = p->tokens.v[p->tokens.n - 1].norm;
        if (strlen(closer) >= 8 && visible_identifier(closer)) {
            occs_t o = exact_occurrences(n->text, n->n, closer);
            unique_closer = o.n == 1;
            vec_free(&o);
        }
    }
    cands_t result = {0};
    for (int pass = 0; pass < 2; pass++) {
        bool strict = pass == 0;
        if (strict && !has_block) continue;
        cands_free(&result);
        bool overflow;
        cands_t raw = collect_candidates(content, clen, n, p, MODE_RAW, false, strict, &overflow);
        if (overflow) {
            cands_free(&raw);
            goto too_broad;
        }
        if (!raw.n && !short_block && p->fallback) {
            occs_t exact = exact_occurrences(n->text, n->n, p->fallback);
            if (exact.n && (op->all || exact.n == 1)) {
                for (size_t i = 0; i < exact.n; i++) {
                    cand_t c = cand_literal(src_start(n, exact.v[i].start, 0), src_end(n, exact.v[i].end, clen));
                    vec_push(&c.tuple, exact.v[i].start);
                    c.literal_gaps = true;
                    vec_push(out, c);
                }
                vec_free(&exact);
                cands_free(&raw);
                return resolve_candidates(h, p, op, number, path, out, err);
            }
            vec_free(&exact);
        }
        if (raw.n) {
            result = raw;
            overflow = false;
        } else {
            cands_free(&raw);
            result = collect_candidates(content, clen, n, p, MODE_NORMALIZED, false, strict, &overflow);
        }
        if (!result.n && !overflow) {
            cands_free(&result);
            result = collect_candidates(content, clen, n, p, MODE_FUZZY, false, strict, &overflow);
            if (!result.n && !overflow && !op->all) {
                bool po;
                cands_t punct = collect_candidates(content, clen, n, p, MODE_FUZZY, true, strict, &po);
                if (!po && punct.n == 1) {
                    cands_free(&result);
                    result = punct;
                } else cands_free(&punct);
            }
        }
        if (overflow) {
            cands_free(&result);
            goto too_broad;
        }
        if ((short_block && !unique_closer) || result.n) break;
    }
    *out = result;
    return resolve_candidates(h, p, op, number, path, out, err);
too_broad:
    *err = sl_errf(SL_K_MATCH, "Operation %zu pattern is too broad; add another distinctive " SL_GAP " fragment.",
                   number);
    return false;
}

/* a Find whose `…` the file holds verbatim (prose ellipses, a CJK `……`) quotes them: it matches literally and
 * `@@:rep` ellipses stay literal. -1 when it does not apply, 1 located, 0 failed (*err) */
static int verbatim_ellipses(hay_t *h, const sop_t *op, size_t number, const char *path, ppat_t *pat, cands_t *out,
                             serr_t *err) {
    const char *old = op->pattern;
    if (!strstr(old, SL_GAP)) return -1;
    strvec_t lines = sl_lines(old);
    bool whole_line = false;
    for (size_t i = 0; i < lines.n && !whole_line; i++) {
        if (!strstr(lines.v[i], SL_GAP)) continue;
        size_t l = strlen(lines.v[i]), a = sl_lead_ws(lines.v[i], l);
        size_t b = l - sl_trail_ws(lines.v[i] + a, l - a);
        while (b - a >= SL_GAP_LEN && !strncmp(lines.v[i] + a, SL_GAP, SL_GAP_LEN)) a += SL_GAP_LEN;
        whole_line = a >= b;
    }
    strvec_free(&lines);
    if (whole_line) return -1;
    occs_t occ = exact_occurrences(h->content, h->len, old);
    if (!occ.n) return -1;
    literal_pattern(old, pat);
    memset(out, 0, sizeof *out);
    for (size_t i = 0; i < occ.n; i++) {
        cand_t c = cand_literal(occ.v[i].start, occ.v[i].end);
        vec_push(&c.tuple, occ.v[i].start);
        c.literal_gaps = true;
        vec_push(out, c);
    }
    vec_free(&occ);
    if (resolve_candidates(h, pat, op, number, path, out, err)) return 1;
    pattern_free(pat);
    cands_free(out);
    return 0;
}

/* parse the operation's Find and locate it */
static bool locate_operation(hay_t *h, const sop_t *op, size_t number, const char *path, ppat_t *pat, cands_t *out,
                             serr_t *err) {
    int v = verbatim_ellipses(h, op, number, path, pat, out, err);
    if (v >= 0) return v == 1;
    if (!parse_pattern(op->pattern, number, pat, err)) return false;
    if (locate(h, pat, op, number, path, out, err)) return true;
    pattern_free(pat);
    cands_free(out);
    return false;
}

/* the operation without unified-diff row prefixes, when it is shaped like a diff hunk: every Find row starts with `-`
 * or a space, every replacement row with `+` or a space (blank rows aside), and some row carries a `-` or `+` */
static int shaped(const char *text, char marker) {
    bool marked = false;
    for (const char *p = text;;) {
        if (*p && *p != '\n' && *p != ' ') {
            if (*p == marker) marked = true;
            else return -1;
        }
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    return marked;
}

static char *strip_prefixes(const char *text) {
    sb_t b = SB_INIT;
    for (const char *p = text;;) {
        const char *nl = strchr(p, '\n');
        size_t l = nl ? (size_t)(nl - p) : strlen(p);
        if (l) sb_appendn(&b, p + 1, l - 1);
        if (!nl) break;
        sb_putc(&b, '\n');
        p = nl + 1;
    }
    return sb_detach(&b);
}

static bool diff_unprefixed(const sop_t *op, sop_t *out) {
    if (op->rw != SL_REPLACE) return false;
    int fm = shaped(op->pattern, '-');
    if (fm < 0) return false;
    int rm = 0;
    if (!op->del) {
        rm = shaped(op->text, '+');
        if (rm < 0) return false;
    }
    if (!fm && !rm) return false;
    char *pattern = strip_prefixes(op->pattern);
    if (sl_blank(pattern)) {
        free(pattern);
        return false;
    }
    *out = (sop_t){pattern, op->del ? xstrdup("") : strip_prefixes(op->text), SL_REPLACE, op->all, op->del};
    return true;
}

/* ======================================================================================
 * rewriting
 * ====================================================================================== */

/* drop replacement ellipses that re-emit the old side's open edges: an edge gap captured nothing */
static char *strip_edge_gaps(const char *rewrite, bool lead, bool trail, size_t inner) {
    char *text = xstrdup(rewrite);
    if (lead) {
        size_t len = strlen(text), at = sl_lead_ws(text, len);
        if (!strncmp(text + at, SL_GAP, SL_GAP_LEN)) {
            size_t after = at + SL_GAP_LEN, le = line_end(text, len, after);
            char *stripped;
            if (blank_range(text, after, le)) {
                size_t ls = line_start(text, at);
                stripped = xasprintf("%.*s%s", (int)ls, text, text + MIN(le + 1, len));
            } else
                stripped = xasprintf("%.*s%s", (int)at, text, text + after);
            if (sl_blank(stripped)) free(stripped); /* a rewrite of nothing but edge ellipses: render_rewrite rejects */
            else {
                free(text);
                text = stripped;
            }
        }
    }
    if (trail && str_count(text, SL_GAP) > inner) {
        size_t len = strlen(text), end = len - sl_trail_ws(text, len);
        if (end >= SL_GAP_LEN && !strncmp(text + end - SL_GAP_LEN, SL_GAP, SL_GAP_LEN)) {
            size_t at = end - SL_GAP_LEN, ls = line_start(text, at), cut;
            if (blank_range(text, ls, at)) {
                cut = ls;
                if (ls && text[ls - 1] == '\n') {
                    cut = ls - 1;
                    if (cut && text[cut - 1] == '\r') cut--;
                }
            } else
                cut = at;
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

static bool render_rewrite(const char *rewrite0, const strvec_t *caps, bool lead, bool trail, size_t number, char **out,
                           serr_t *err) {
    char *rewrite = strip_edge_gaps(rewrite0, lead, trail, caps->n);
    size_t len = strlen(rewrite), marker = 0;
    sb_t r = SB_INIT;
    for (size_t i = 0; i < len;) {
        if (!strncmp(rewrite + i, SL_GAP, SL_GAP_LEN)) {
            size_t ls = line_start(rewrite, i), le = line_end(rewrite, len, i + SL_GAP_LEN);
            bool whole = trimmed_is_gap(rewrite + ls, le - ls);
            if (marker >= caps->n) {
                if (whole) {
                    sb_free(&r);
                    free(rewrite);
                    *err = sl_errf(SL_K_MATCH,
                                   "Operation %zu: the new side has a whole-line " SL_GAP " with no old-side gap to "
                                   "re-emit. Spell out the elided lines or include a matching gap on the old side.",
                                   number);
                    return false;
                }
                sb_append(&r, SL_GAP);
            } else {
                const char *capture = caps->v[marker];
                bool open_ended = whole || blank_range(rewrite, i + SL_GAP_LEN, le);
                if (strchr(capture, '\n') && !open_ended) sb_append(&r, SL_GAP);
                else {
                    sb_append(&r, capture);
                    marker++;
                }
            }
            i += SL_GAP_LEN;
            continue;
        }
        size_t k = sl_cp_len(rewrite + i);
        sb_appendn(&r, rewrite + i, k);
        i += k;
    }
    free(rewrite);
    *out = sb_detach(&r);
    return true;
}

static void full_line_deletion(const char *content, size_t clen, size_t start, size_t end, size_t *os, size_t *oe) {
    size_t ls = line_start(content, start);
    const char *nl = memchr(content + end, '\n', clen - end);
    size_t le = nl ? (size_t)(nl - content) : clen;
    if (!hws_only(content, ls, start) || !hws_only(content, end, le)) {
        *os = start;
        *oe = end;
        return;
    }
    *os = ls;
    *oe = nl ? le + 1 : le;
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
                          long match_count) {
    noop_record(noop);
    char *base;
    if (noop->escalated)
        base = xasprintf("STOP: identical no-op repeated %u times for %s. Re-read current code and send a changed "
                         "payload, or move on.",
                         noop->count, path);
    else if (operation && match_count >= 0)
        base = xasprintf("Operation %zu (@@:repn) matched %ld occurrences but all make no change to %s.", operation,
                         match_count, path);
    else if (operation) base = xasprintf("Operation %zu makes no change to %s.", operation, path);
    else base = xasprintf("Edits to %s made no change.", path);
    char *grounding = xstrdup("");
    if (pcontent) {
        char *preview = numbered_preview(pcontent, poffset);
        free(grounding);
        grounding = xasprintf("\nYour rewrite normalized to text identical to these lines. Indentation-only changes are "
                              "applied verbatim; adjust the authored @@:rep if another whitespace change was "
                              "intended.\nCurrent file content near the closest match (no re-read needed):\n%s",
                              preview);
        free(preview);
    }
    char *msg = xasprintf("%s%s", base, grounding);
    free(base);
    free(grounding);
    return sl_err(SL_K_NOCHANGE, msg);
}

typedef struct {
    size_t start, end;
    char *repl;
    size_t op, seq;
} pedit_t;
typedef VEC(pedit_t) pedits_t;

static void pedits_free(pedits_t *v) {
    for (size_t i = 0; i < v->n; i++) free(v->v[i].repl);
    vec_free(v);
}

/* one edit standing for two overlapping ones, when they are compatible: they project to the same text, or (with
 * `absorb`) one is a deletion and the other an edit inside it, which then replaces the deleted span */
static bool reconcile_overlap(const char *content, const pedit_t *l, const pedit_t *r, bool absorb, pedit_t *out) {
    if (absorb)
        for (int k = 0; k < 2; k++) {
            const pedit_t *outer = k ? r : l, *inner = k ? l : r;
            if (*outer->repl || !*inner->repl || inner->start < outer->start || inner->end > outer->end) continue;
            size_t il = strlen(inner->repl);
            bool nl = outer->end > 0 && content[outer->end - 1] == '\n' && !(il && inner->repl[il - 1] == '\n');
            *out = (pedit_t){outer->start, outer->end, nl ? xasprintf("%s\n", inner->repl) : xstrdup(inner->repl),
                             inner->op, 0};
            return true;
        }
    size_t start = MIN(l->start, r->start), end = MAX(l->end, r->end);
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
    *out = (pedit_t){start, end, pl, l->op, 0};
    return true;
}

/* where lines land beside a match: at the start of its first line, or at the end of its last line (ahead of that
 * line's newline, so the file keeps its EOF convention) */
static size_t insertion_offset(const char *content, size_t clen, const cand_t *c, sl_rw_t at) {
    if (at == SL_BEFORE) return line_start(content, c->start);
    if (c->end > 0 && content[c->end - 1] == '\n') return c->end - 1;
    return line_end(content, clen, c->end);
}

typedef struct {
    size_t op;
    char *text;
} onote_t;
typedef VEC(onote_t) onotes_t;

static void onotes_free(onotes_t *v) {
    for (size_t i = 0; i < v->n; i++) free(v->v[i].text);
    vec_free(v);
}

typedef struct {
    size_t op;
    serr_t err;
} orej_t;
typedef VEC(orej_t) orejs_t;

static void orejs_free(orejs_t *v) {
    for (size_t i = 0; i < v->n; i++) sl_err_free(&v->v[i].err);
    vec_free(v);
}

typedef struct {
    pedits_t edits;
    onotes_t notes;
    size_t last_match;
    orejs_t rejected;
    onotes_t applied; /* operations the file already shows applied */
} plan_t;

static void plan_free(plan_t *p) {
    pedits_free(&p->edits);
    onotes_free(&p->notes);
    orejs_free(&p->rejected);
    onotes_free(&p->applied);
}

static void note(onotes_t *v, size_t op, char *text) {
    onote_t n = {op, text};
    vec_push(v, n);
}

/* why the file already shows the operation's edit: its Find is gone and its Replace occurs once */
static char *already_applied(hay_t *h, const sop_t *op, size_t number, const char *path) {
    if (op->rw != SL_REPLACE || op->all || op->del || strstr(op->pattern, SL_GAP) || strstr(op->text, SL_GAP))
        return NULL;
    const ntext_t *n = hay_norm(h);
    char *replacement = norm(op->text), *find = norm(op->pattern);
    char *r = NULL;
    occs_t fo = exact_occurrences(n->text, n->n, find);
    if (strlen(replacement) >= 12 && visible_identifier(replacement) && !strstr(find, replacement) && !fo.n) {
        occs_t ro = exact_occurrences(n->text, n->n, replacement);
        if (ro.n == 1) {
            size_t line = line_number_at(h->content, src_start(n, ro.v[0].start, 0));
            r = xasprintf("Operation %zu is already applied: its old text is not in %s, and its new text is, at line "
                          "%zu. Nothing changed for it.",
                          number, path, line);
        }
        vec_free(&ro);
    }
    vec_free(&fo);
    free(replacement);
    free(find);
    return r;
}

static void push_edit(pedits_t *v, size_t start, size_t end, char *repl, size_t op) {
    pedit_t e = {start, end, repl, op, v->n};
    vec_push(v, e);
}

/* plan the edits of the located operation into `plan`; on failure `plan` may hold part of its edits */
static bool plan_operation(hay_t *h, size_t index, const sop_t *op, const ppat_t *pat, cands_t *cands,
                           const char *path, noop_t *noop, plan_t *plan, serr_t *err) {
    const char *content = h->content;
    size_t clen = h->len, number = index + 1;
    if (op->all)
        for (size_t i = 0; i + 1 < cands->n; i++) /* sort by descending start */
            for (size_t k = i + 1; k < cands->n; k++)
                if (cands->v[k].start > cands->v[i].start) {
                    cand_t t = cands->v[i];
                    cands->v[i] = cands->v[k];
                    cands->v[k] = t;
                }
    if (op->rw != SL_REPLACE) {
        size_t tl = strlen(op->text);
        int bl = (int)(tl && op->text[tl - 1] == '\n' ? tl - 1 : tl);
        for (size_t i = 0; i < cands->n; i++) {
            size_t off = insertion_offset(content, clen, &cands->v[i], op->rw);
            push_edit(&plan->edits, off, off,
                      op->rw == SL_BEFORE ? xasprintf("%.*s\n", bl, op->text) : xasprintf("\n%.*s", bl, op->text),
                      number);
            plan->last_match = cands->v[i].start;
        }
    } else {
        size_t changes = 0, deleted_lines = 0;
        sizes_t trimmed = {0}, partial = {0};
        bool restates = !op->del && !strcmp(op->text, op->pattern);
        for (size_t i = 0; i < cands->n; i++) {
            const cand_t *c = &cands->v[i];
            char *replacement;
            if (!c->literal_gaps && strstr(op->text, SL_GAP)) {
                if (!render_rewrite(op->text, &c->caps, pat->lead, pat->trail, number, &replacement, err)) {
                    vec_free(&trimmed);
                    vec_free(&partial);
                    return false;
                }
            } else replacement = xstrdup(op->text);
            size_t start, end;
            if (op->del) full_line_deletion(content, clen, c->start, c->end, &start, &end);
            else {
                start = c->start;
                end = c->end;
                /* the old side starts at the first visible character: an indented new side states the line's
                 * indentation rather than appending to it */
                if (starts_hws(replacement) && !pat->lead) {
                    size_t line = line_start(content, start);
                    if (hws_only(content, line, start) && (!starts_hws(op->pattern) || !starts_hws(content + start)))
                        start = line;
                }
            }
            plan->last_match = c->start;
            if (restates || (strlen(replacement) == end - start && !memcmp(content + start, replacement, end - start))) {
                free(replacement);
                continue;
            }
            push_edit(&plan->edits, start, end, replacement, number);
            changes++;
            if (!op->del && !op->all && !covers_whole_lines(content, clen, c->start, c->end))
                vec_push(&partial, line_number_at(content, c->start));
            if (op->del) {
                bool whole = (start == 0 || content[start - 1] == '\n') && (end == clen || content[end - 1] == '\n');
                if (whole) {
                    deleted_lines++;
                    for (size_t q = c->start; q < c->end; q++) deleted_lines += content[q] == '\n';
                } else vec_push(&trimmed, line_number_at(content, start));
            }
        }
        if (deleted_lines) note(&plan->notes, number, xasprintf("Note: operation %zu deleted %zu line(s).", number, deleted_lines));
        if (trimmed.n) {
            sb_t l = SB_INIT;
            for (size_t i = 0; i < trimmed.n; i++) sb_appendf(&l, "%s%zu", i ? ", " : "", trimmed.v[i]);
            note(&plan->notes, number,
                 xasprintf("Note: operation %zu matched only part of line %s, so it deleted that text and kept the rest "
                           "of the line.",
                           number, sb_cstr(&l)));
            sb_free(&l);
        }
        vec_free(&trimmed);
        if (!changes) {
            vec_free(&partial);
            *err = no_op_error(path, noop, number, content, cands->v[0].start, op->all ? (long)cands->n : -1);
            return false;
        }
        if (partial.n) {
            sb_t l = SB_INIT;
            for (size_t i = 0; i < partial.n; i++) sb_appendf(&l, "%s%zu", i ? ", " : "", partial.v[i]);
            note(&plan->notes, number,
                 xasprintf("Note: operation %zu replaced only part of line %s; the rest of that line is unchanged.",
                           number, sb_cstr(&l)));
            sb_free(&l);
        }
        vec_free(&partial);
    }
    for (size_t i = 0; i < cands->n; i++)
        if (cands->v[i].fuzzy) {
            const cand_t *c = &cands->v[i];
            char *shown = substr(content, c->start, c->end), *f = display_fragment(shown);
            note(&plan->notes, number,
                 xasprintf("Note: operation %zu matched line %zu only approximately; the file read %s, not the Find's "
                           "text.",
                           number, line_number_at(content, c->start), f));
            free(f);
            free(shown);
            break;
        }
    return true;
}

/* locate the operations at `indices` against `content` and plan their edits; a failing operation is rejected alone */
static void plan_operations(const char *content, const sops_t *ops, const size_t *indices, size_t nidx,
                            const char *path, noop_t *noop, const range_t *written, size_t nwritten, plan_t *plan) {
    hay_t h = {content, strlen(content), false, {0}, written, nwritten};
    memset(plan, 0, sizeof *plan);
    for (size_t q = 0; q < nidx; q++) {
        size_t index = indices[q], number = index + 1;
        const sop_t *op = &ops->v[index];
        sop_t unprefixed;
        bool owned = false;
        ppat_t pat;
        cands_t cands;
        serr_t err = {0};
        bool located = locate_operation(&h, op, number, path, &pat, &cands, &err);
        bool exact = located;
        for (size_t i = 0; located && i < cands.n; i++) exact &= !cands.v[i].fuzzy;
        /* a diff-shaped operation whose prefixed rows the file does not hold exactly may drop its prefixes */
        if (!exact && diff_unprefixed(op, &unprefixed)) {
            ppat_t p2;
            cands_t c2;
            serr_t e2 = {0};
            if (locate_operation(&h, &unprefixed, number, path, &p2, &c2, &e2)) {
                if (located) {
                    pattern_free(&pat);
                    cands_free(&cands);
                } else sl_err_free(&err);
                pat = p2;
                cands = c2;
                located = true;
                op = &unprefixed;
                owned = true;
            } else {
                sl_err_free(&e2);
                sl_op_free(&unprefixed);
            }
        }
        if (!located) {
            char *msg = already_applied(&h, op, number, path);
            if (msg) {
                note(&plan->applied, number, msg);
                sl_err_free(&err);
            } else {
                orej_t r = {number, err};
                vec_push(&plan->rejected, r);
            }
            if (owned) sl_op_free(&unprefixed);
            continue;
        }
        size_t edits = plan->edits.n, last = plan->last_match;
        if (!plan_operation(&h, index, op, &pat, &cands, path, noop, plan, &err)) {
            while (plan->edits.n > edits) free(plan->edits.v[--plan->edits.n].repl);
            plan->last_match = last;
            orej_t r = {number, err};
            vec_push(&plan->rejected, r);
        }
        pattern_free(&pat);
        cands_free(&cands);
        if (owned) sl_op_free(&unprefixed);
    }
    if (h.ready) ntext_free(&h.normalized);
}

static int cmp_edit(const void *a, const void *b) {
    const pedit_t *x = a, *y = b;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    if (x->end != y->end) return x->end < y->end ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

/* deferred operations: later operation number -> the earlier one it overlapped */
typedef struct {
    size_t later, earlier;
} defer_t;
typedef VEC(defer_t) defers_t;

static size_t deferred_earlier(const defers_t *d, size_t op) {
    for (size_t i = 0; i < d->n; i++)
        if (d->v[i].later == op) return d->v[i].earlier;
    return 0;
}

/* merge position-sorted edits into disjoint splices, skipping deferred operations; false with the operation numbers
 * of the first overlap that does not merge */
static bool merge_edits(const char *content, const pedits_t *edits, const defers_t *deferred, size_t nops,
                        pedits_t *out, size_t *earlier, size_t *later) {
    memset(out, 0, sizeof *out);
    size_t *planned = xcalloc(nops + 2, sizeof *planned);
    for (size_t i = 0; i < edits->n; i++) planned[edits->v[i].op]++;
    for (size_t i = 0; i < edits->n; i++) {
        const pedit_t *cur = &edits->v[i];
        if (deferred_earlier(deferred, cur->op)) continue;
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
        bool absorb = planned[prev->op] == 1 && planned[cur->op] == 1;
        pedit_t merged;
        if (reconcile_overlap(content, prev, cur, absorb, &merged)) {
            free(prev->repl);
            merged.seq = prev->seq;
            *prev = merged;
        } else if (prev->op != cur->op) {
            *earlier = MIN(prev->op, cur->op);
            *later = MAX(prev->op, cur->op);
            free(planned);
            pedits_free(out);
            return false;
        }
    }
    free(planned);
    return true;
}

/* join failures with blank lines, dropping repeats and keeping the first's class */
static bool join_failures(serr_t *errs, size_t n, serr_t *out) {
    if (!n) return false;
    strvec_t msgs = {0};
    for (size_t i = 0; i < n; i++)
        if (!strvec_contains(&msgs, errs[i].msg)) strvec_push(&msgs, errs[i].msg);
    const char *kind = str_eq(errs[0].kind, SL_K_NOCHANGE) ? SL_K_NOCHANGE : SL_K_MATCH;
    *out = sl_err(kind, strvec_join(&msgs, "\n\n"));
    strvec_free(&msgs);
    for (size_t i = 0; i < n; i++) sl_err_free(&errs[i]);
    return true;
}

static char *overlap_note(size_t later, size_t earlier) {
    return xasprintf("Note: operation %zu overlaps operation %zu, so it was located in the file as operation %zu left "
                     "it.",
                     later, earlier, earlier);
}

/* `e` led by the note that its operation was located in what `earlier` (0: none) left */
static serr_t with_overlap_note(serr_t e, size_t number, size_t earlier) {
    if (!earlier) return e;
    char *on = overlap_note(number, earlier), *m = xasprintf("%s\n%s", on, e.msg);
    free(on);
    return sl_remessage(e, m);
}

/* locate every operation and splice the edits of those that apply. An operation whose edits overlap an earlier
 * operation's without reconciling is withheld and located again in that pass's result; a failing operation is
 * rejected alone and, once others changed the text, located again in the final text so its failure quotes the file
 * as written. Returns -1 (parse failure, *err), 0 changed (*out_text, *err may be set), 1 unchanged (*err). */
static int apply_operations(const char *content, const char *input, const char *path, void *store,
                            const char *canonical, strvec_t *notes_out, char **out_text, serr_t *err) {
    sops_t ops;
    if (!sl_parse_ops(input, path, &ops, err)) return -1;
    size_t nops = ops.n;
    noop_t noop = {store, canonical, input, false, 0, false};
    char *text = xstrdup(content);
    onotes_t notes = {0};
    serr_t *rejected = xcalloc(nops + 1, sizeof *rejected); /* by operation number */
    size_t *overlaps = xcalloc(nops + 1, sizeof *overlaps); /* the earlier operation a rejected one overlapped, 0: none */
    char **already = xcalloc(nops + 1, sizeof *already);
    bool have_last = false;
    size_t last_match = 0;
    sizes_t pending = {0};
    for (size_t i = 0; i < nops; i++) vec_push(&pending, i);
    defers_t overlapped = {0};
    ranges_t written = {0};
    while (pending.n) {
        plan_t plan;
        plan_operations(text, &ops, pending.v, pending.n, path, &noop, written.v, written.n, &plan);
        for (size_t i = 0; i < plan.rejected.n; i++) {
            size_t number = plan.rejected.v[i].op;
            sl_err_free(&rejected[number]);
            rejected[number] = plan.rejected.v[i].err;
            overlaps[number] = deferred_earlier(&overlapped, number);
            plan.rejected.v[i].err.msg = NULL;
        }
        for (size_t i = 0; i < plan.applied.n; i++) {
            free(already[plan.applied.v[i].op]);
            already[plan.applied.v[i].op] = plan.applied.v[i].text;
            plan.applied.v[i].text = NULL;
        }
        if (!have_last) {
            have_last = true;
            last_match = plan.last_match;
        }
        if (plan.edits.n) xqsort(plan.edits.v, plan.edits.n, sizeof(pedit_t), cmp_edit);
        defers_t deferred = {0};
        pedits_t merged;
        size_t earlier, later;
        while (!merge_edits(text, &plan.edits, &deferred, nops, &merged, &earlier, &later)) {
            defer_t d = {later, earlier};
            vec_push(&deferred, d);
            for (size_t at = deferred.n - 1; at > 0 && deferred.v[at - 1].later > later; at--) {
                deferred.v[at] = deferred.v[at - 1];
                deferred.v[at - 1] = d;
            }
        }
        /* move the spans earlier passes wrote, then add this pass's */
        ranges_t moved = {0};
        for (size_t i = 0; i < written.n; i++) {
            range_t r = written.v[i];
            long da = 0, db = 0;
            for (size_t k = 0; k < merged.n; k++) {
                long g = (long)strlen(merged.v[k].repl) - (long)(merged.v[k].end - merged.v[k].start);
                if (merged.v[k].end <= r.a) da += g;
                if (merged.v[k].end <= r.b) db += g;
            }
            range_t m = {(size_t)MAX(0L, (long)r.a + da), (size_t)MAX(0L, (long)r.b + db)};
            vec_push(&moved, m);
        }
        long delta = 0;
        for (size_t k = 0; k < merged.n; k++) {
            size_t rl = strlen(merged.v[k].repl);
            size_t start = (size_t)MAX(0L, (long)merged.v[k].start + delta);
            range_t m = {start, start + rl};
            vec_push(&moved, m);
            delta += (long)rl - (long)(merged.v[k].end - merged.v[k].start);
        }
        vec_free(&written);
        written = moved;
        {
            sb_t b = SB_INIT;
            size_t cur = 0;
            for (size_t k = 0; k < merged.n; k++) {
                sb_appendn(&b, text + cur, merged.v[k].start - cur);
                sb_append(&b, merged.v[k].repl);
                cur = merged.v[k].end;
            }
            sb_append(&b, text + cur);
            free(text);
            text = sb_detach(&b);
        }
        for (size_t i = 0; i < plan.notes.n; i++)
            if (!deferred_earlier(&deferred, plan.notes.v[i].op) && !rejected[plan.notes.v[i].op].msg) {
                note(&notes, plan.notes.v[i].op, plan.notes.v[i].text);
                plan.notes.v[i].text = NULL;
            }
        for (size_t i = 0; i < overlapped.n; i++)
            if (!deferred_earlier(&deferred, overlapped.v[i].later) && !rejected[overlapped.v[i].later].msg)
                note(&notes, overlapped.v[i].later, overlap_note(overlapped.v[i].later, overlapped.v[i].earlier));
        pending.n = 0;
        for (size_t i = 0; i < deferred.n; i++) vec_push(&pending, deferred.v[i].later - 1);
        vec_free(&overlapped);
        overlapped = deferred;
        pedits_free(&merged);
        plan_free(&plan);
    }
    vec_free(&pending);
    vec_free(&overlapped);
    vec_free(&written);
    int rc;
    if (!strcmp(text, content)) {
        serr_t *list = xcalloc(nops + 1, sizeof *list);
        size_t n = 0;
        for (size_t num = 1; num <= nops; num++) {
            if (already[num]) {
                sl_err_free(&rejected[num]);
                rejected[num] = sl_err(SL_K_NOCHANGE, already[num]);
                overlaps[num] = 0;
                already[num] = NULL;
            }
            if (rejected[num].msg) {
                list[n++] = with_overlap_note(rejected[num], num, overlaps[num]);
                rejected[num].msg = NULL;
            }
        }
        if (!join_failures(list, n, err)) *err = no_op_error(path, &noop, 0, content, last_match, -1);
        free(list);
        free(text);
        rc = 1;
    } else {
        /* re-locate each failure in the final text so its report quotes the file as written; a rejected operation
         * that would now apply keeps the failure it hit */
        serr_t *list = xcalloc(nops + 1, sizeof *list);
        size_t n = 0;
        for (size_t num = 1; num <= nops; num++) {
            if (!rejected[num].msg) continue;
            size_t idx = num - 1;
            plan_t again;
            plan_operations(text, &ops, &idx, 1, path, &noop, NULL, 0, &again);
            if (again.rejected.n) {
                sl_err_free(&rejected[num]);
                rejected[num] = again.rejected.v[again.rejected.n - 1].err;
                again.rejected.v[again.rejected.n - 1].err.msg = NULL;
            }
            plan_free(&again);
            list[n++] = with_overlap_note(rejected[num], num, overlaps[num]);
            rejected[num].msg = NULL;
        }
        if (!join_failures(list, n, err)) err->msg = NULL;
        free(list);
        if (store) hl_reset_noop(store, canonical);
        for (size_t i = 0; i < notes.n; i++) {
            strvec_push_own(notes_out, notes.v[i].text);
            notes.v[i].text = NULL;
        }
        for (size_t num = 1; num <= nops; num++)
            if (already[num]) {
                const char *m = already[num];
                strvec_push_own(notes_out, str_starts(m, "Operation") ? xasprintf("Note: operation%s", m + 9)
                                                                       : xasprintf("Note: %s", m));
            }
        *out_text = text;
        rc = 0;
    }
    for (size_t num = 0; num <= nops; num++) {
        sl_err_free(&rejected[num]);
        free(already[num]);
    }
    free(rejected);
    free(overlaps);
    free(already);
    onotes_free(&notes);
    sl_ops_free(&ops);
    return rc;
}

sloppy_outcome_t sloppy_apply(const char *text, const char *body, const char *path, void *store, const char *canonical,
                              bool section, strvec_t *notes, char **out_text, char **err, const char **err_kind) {
    *out_text = NULL;
    *err = NULL;
    serr_t e = {0};
    int rc = apply_operations(text, body, path, store, canonical, notes, out_text, &e);
    if (rc < 0 && !section) {
        /* the section does not parse, so none of its operations may apply */
        char *m = xasprintf(SL_PARSE_FAILURE_NOTICE "\n%s", e.msg);
        e = sl_remessage(e, m);
        *err = e.msg;
        *err_kind = e.kind;
        return SLOPPY_FAILED;
    }
    *err = e.msg;
    if (e.msg) *err_kind = e.kind;
    return rc == 0 ? SLOPPY_CHANGED : SLOPPY_UNCHANGED;
}
