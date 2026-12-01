/* thinkloop.c - stream-level loop guard (see thinkloop.h). Lengths are measured in bytes where omp counts UTF-16
 * units; ASCII reasoning (the common case) matches exactly. */
#include "coding/thinkloop.h"

#include "config/settings.h"
#include "text/regex.h"
#include "text/rxbt.h"

#include <ctype.h>
#include <pthread.h>

#define EXACT_TAIL_WINDOW 4096
#define EXACT_MAX_UNIT 1024
#define EXACT_CHECK_STRIDE 128
#define EXACT_SHORT_MAX_UNIT 60
#define EXACT_SHORT_MIN_REPEATED_CHARS 180
#define EXACT_LONG_MIN_REPEATED_CHARS 1024
#define EXACT_PUNCTUATION_MIN_REPEATED_CHARS EXACT_LONG_MIN_REPEATED_CHARS
#define SEGMENT_CHAR_CAP 700
#define SEGMENT_MIN_NORM_CHARS 60
#define SEGMENT_WINDOW 16
#define SEGMENT_SIMILARITY 0.8
#define SEGMENT_MIN_COUNT 8
#define SEGMENT_MIN_CLUSTER 4
#define LEX_NOVELTY_WINDOW 8
#define LEX_STALL_NOVELTY_FLOOR 0.2
#define LEX_STALL_MIN_RUN 8
#define GEMINI_HEADER_RUNAWAY_THRESHOLD 64

/* ---------- string sets ---------- */

typedef struct {
    hmap_t m;
} sset_t;

static void sset_init(sset_t *s) { hmap_init(&s->m); }
static void sset_add(sset_t *s, const char *k) { hmap_put(&s->m, k, (void *)1); }
static bool sset_has(const sset_t *s, const char *k) { return hmap_has(&s->m, k); }
static size_t sset_len(const sset_t *s) { return s->m.n; }
static void sset_free(sset_t *s) { hmap_free(&s->m, NULL); }

static sset_t *sset_new(void) {
    sset_t *s = xcalloc(1, sizeof *s);
    sset_init(s);
    return s;
}

static void sset_destroy(sset_t *s) {
    if (!s) return;
    sset_free(s);
    free(s);
}

/* ---------- regex helpers ---------- */

static rxbt_t *g_code_line, *g_heading, *g_bold_title;
static rx_t *g_anchor, *g_letter, *g_numsp;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void rx_init(void) {
    g_code_line = rxbt_compile("^(?:[ \\t]*```.*|(?: {2,}|\\t)(?![ \\t]*(?:[-*+]|\\d+[.)])[ \\t]).*|.*[{}\\[\\](;,>][ \\t]*)$",
                               RX_MULTILINE, NULL);
    g_heading = rxbt_compile("^[ \\t]*#{1,6}[ \\t].*$", RX_MULTILINE, NULL);
    g_bold_title = rxbt_compile("^[ \\t]*\\*{2,3}.+?\\*{2,3}[ \\t]*$", RX_MULTILINE, NULL);
    g_anchor = rx_compile("`[^`]+`|\\b\\w{2,}\\.[a-zA-Z]\\w{0,4}\\b|[\\w-]+(?:/[\\w-]+){2,}|\\b\\w+_\\w+\\b|\\b[a-z]+[A-Z]\\w*\\b|"
                          "\\b[A-Z][a-z]+[A-Z]\\w*\\b",
                          0, NULL);
    g_letter = rx_compile("\\p{L}", 0, NULL);
    g_numsp = rx_compile("^[\\p{N}\\s]*$", 0, NULL);
}

/* String.replace(re /gm, "") */
static char *bt_strip(rxbt_t *r, const char *s) {
    if (!r) return xstrdup(s);
    size_t len = strlen(s), pos = 0, last = 0;
    ptrdiff_t caps[2];
    sb_t b = SB_INIT;
    while (pos <= len && rxbt_search(r, s, len, pos, caps, 2)) {
        size_t ms = (size_t)caps[0], me = (size_t)caps[1];
        sb_appendn(&b, s + last, ms - last);
        last = me;
        pos = me > ms ? me : me + 1;
    }
    sb_appendn(&b, s + last, len - last);
    return sb_detach(&b);
}

/* ---------- exact suffix cycles ---------- */

static bool has_letter_or_emoji(const char *u, size_t n) {
    size_t s0, e0;
    if (g_letter && rx_find(g_letter, u, n, 0, &s0, &e0)) return true;
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        int k = utf8_decode(u + i, n - i, &cp);
        if ((cp >= 0x1F000 && cp <= 0x1FAFF) || (cp >= 0x2600 && cp <= 0x27BF)) return true; /* Extended_Pictographic (approx.) */
        i += (size_t)k;
    }
    return false;
}

static size_t cps(const char *s, size_t n) {
    size_t c = 0;
    for (size_t i = 0; i < n; i++)
        if (((unsigned char)s[i] & 0xC0) != 0x80) c++;
    return c;
}

static char *exact_cycle(const char *t, size_t n) {
    if (n < EXACT_SHORT_MIN_REPEATED_CHARS) return NULL;
    size_t last = n - 1, max_unit = MIN((size_t)EXACT_MAX_UNIT, n / 3);
    static __thread uint16_t z[EXACT_MAX_UNIT + 1];
    size_t left = 0, right = 0;
    for (size_t i = 1; i <= max_unit; i++) {
        size_t zi = i <= right ? MIN(right - i + 1, (size_t)z[i - left]) : 0;
        while (i + zi < n && t[last - zi] == t[last - i - zi]) zi++;
        z[i] = (uint16_t)MIN(zi, (size_t)65535);
        if (i + zi - 1 > right) {
            left = i;
            right = i + zi - 1;
        }
    }
    for (size_t len = 2; len <= max_unit; len++) {
        size_t count = 1 + z[len] / len, min_count = len <= EXACT_SHORT_MAX_UNIT ? 4 : 3;
        if (count < min_count) continue;
        const char *unit = t + n - len;
        if (has_letter_or_emoji(unit, len)) {
            size_t min_chars = len <= EXACT_SHORT_MAX_UNIT && !memchr(unit, '\n', len) ? EXACT_SHORT_MIN_REPEATED_CHARS
                                                                                        : EXACT_LONG_MIN_REPEATED_CHARS;
            if (len * count >= min_chars)
                return xasprintf("repeated an exact %zu-character cycle %zu× back-to-back", cps(unit, len), count);
            continue;
        }
        if (g_numsp && rx_is_match(g_numsp, unit, len, 0)) continue;
        if (len * count >= EXACT_PUNCTUATION_MIN_REPEATED_CHARS)
            return xasprintf("repeated an exact %zu-character cycle %zu× back-to-back", cps(unit, len), count);
    }
    return NULL;
}

/* ---------- detector ---------- */

struct tl_detector {
    bool semantic;
    sb_t tail;
    size_t scanned;
    sb_t pending;
    sset_t *window[SEGMENT_WINDOW];
    size_t nwindow;
    size_t count;
    sset_t *words[LEX_NOVELTY_WINDOW];
    size_t nwords;
    int lex_run;
    sset_t *anchors[LEX_NOVELTY_WINDOW];
    size_t nanchors;
};

tl_detector_t *tl_detector_new(bool semantic) {
    pthread_once(&g_once, rx_init);
    tl_detector_t *d = xcalloc(1, sizeof *d);
    d->semantic = semantic;
    return d;
}

void tl_detector_free(tl_detector_t *d) {
    if (!d) return;
    sb_free(&d->tail);
    sb_free(&d->pending);
    for (size_t i = 0; i < d->nwindow; i++) sset_destroy(d->window[i]);
    for (size_t i = 0; i < d->nwords; i++) sset_destroy(d->words[i]);
    for (size_t i = 0; i < d->nanchors; i++) sset_destroy(d->anchors[i]);
    free(d);
}

static void push_bounded(sset_t **arr, size_t *n, size_t cap, sset_t *s) {
    if (*n == cap) {
        sset_destroy(arr[0]);
        memmove(arr, arr + 1, (cap - 1) * sizeof *arr);
        (*n)--;
    }
    arr[(*n)++] = s;
}

/* normalizeSegment: lowercase, unwrap code spans, keep [a-z0-9] runs that contain a letter */
/* SEGMENT_TOKEN: group 1 is a run of a script written without spaces between words (Han, kana, Thai, Lao, Khmer,
 * Myanmar, plus the katakana prolonged-sound mark); otherwise a letter/mark/digit run in any other script */
#define UNSPACED_SCRIPTS                                                                                               \
    "\\p{Han}\\p{Hiragana}\\p{Katakana}\\p{Thai}\\x{0E80}-\\x{0EFF}\\x{1780}-\\x{17FF}\\x{19E0}-\\x{19FF}"             \
    "\\x{1000}-\\x{109F}\\x{A9E0}-\\x{A9FF}\\x{AA60}-\\x{AA7F}\\x{30FC}"
static rx_t *g_seg_rx, *g_letter_rx;
static pthread_once_t g_seg_once = PTHREAD_ONCE_INIT;
static void seg_rx_init(void) {
    g_seg_rx = rx_compile("([" UNSPACED_SCRIPTS "]+)|[[\\p{L}\\p{M}\\p{N}]--[" UNSPACED_SCRIPTS "]]+", 0, NULL);
    g_letter_rx = rx_compile("\\p{L}", 0, NULL);
}

/* normalizeSegment: lowercased, tokenized into space-joined words, pure numbers dropped. Space-delimited scripts split
 * on word boundaries; runs of unspaced scripts (CJK, Thai, …) become overlapping character bigrams, the word-sized
 * unit the novelty and trigram signals compare. Lowercasing is ASCII-only here. */
static char *normalize_segment(const char *seg) {
    pthread_once(&g_seg_once, seg_rx_init);
    char *low = xstrdup(seg);
    for (char *p = low; *p; p++) *p = (char)tolower((unsigned char)*p);
    sb_t out = SB_INIT;
    size_t len = strlen(low), pos = 0;
    rx_match_t mt;
    while (g_seg_rx && pos < len && rx_search(g_seg_rx, low, len, pos, &mt)) {
        if (mt.end <= mt.start) {
            pos = mt.end + 1;
            continue;
        }
        if (mt.ngroups > 1 && mt.groups[1].start >= 0) {
            /* character bigrams; a single character stands alone */
            const char *r = low + mt.groups[1].start;
            size_t rn = (size_t)(mt.groups[1].end - mt.groups[1].start), prev = 0, prev_len = 0;
            int count = 0;
            for (size_t i = 0; i < rn;) {
                uint32_t cp;
                int nb = utf8_decode(r + i, rn - i, &cp);
                if (count) {
                    if (out.len) sb_putc(&out, ' ');
                    sb_appendn(&out, r + prev, prev_len + (size_t)nb);
                }
                prev = i, prev_len = (size_t)nb;
                i += (size_t)nb;
                count++;
            }
            if (count == 1) {
                if (out.len) sb_putc(&out, ' ');
                sb_appendn(&out, r, rn);
            }
        } else if (rx_is_match(g_letter_rx, low + mt.start, mt.end - mt.start, 0)) {
            if (out.len) sb_putc(&out, ' ');
            sb_appendn(&out, low + mt.start, mt.end - mt.start);
        }
        pos = mt.end;
    }
    free(low);
    return sb_detach(&out);
}

static sset_t *trigrams(const char *norm) {
    sset_t *s = sset_new();
    strvec_t w = str_split(norm, " ");
    strvec_t words = {0};
    for (size_t i = 0; i < w.n; i++)
        if (*w.v[i]) strvec_push(&words, w.v[i]);
    if (words.n < 3) {
        if (words.n) {
            char *j = strvec_join(&words, " ");
            sset_add(s, j);
            free(j);
        }
    } else {
        for (size_t i = 0; i + 3 <= words.n; i++) {
            char *g = xasprintf("%s %s %s", words.v[i], words.v[i + 1], words.v[i + 2]);
            sset_add(s, g);
            free(g);
        }
    }
    strvec_free(&w);
    strvec_free(&words);
    return s;
}

static double jaccard(const sset_t *a, const sset_t *b) {
    if (!sset_len(a) || !sset_len(b)) return 0;
    const sset_t *small = sset_len(a) < sset_len(b) ? a : b, *large = small == a ? b : a;
    size_t inter = 0;
    hmap_foreach(&small->m, it) if (sset_has(large, it->key)) inter++;
    size_t uni = sset_len(a) + sset_len(b) - inter;
    return uni ? (double)inter / (double)uni : 0;
}

/* ---------- structured answer content (isStructuredSegment, omp e574d35a42 / a66b3c77f5 / 92e16e31ca) ---------- */

#define JSON_MIN_FIELDS 2
#define JSON_MIN_FIELD_SHARE 0.5
#define TABLE_ROW_MIN_PIPES 2
#define TABLE_MIN_LINES 2
#define TABLE_ROW_MIN_SHARE 0.6

/* a JS `\s` character at s[i] (ASCII whitespace, NBSP, the Unicode spaces, U+2028/9, BOM): its byte length, else 0 */
static size_t js_space(const char *s, size_t i, size_t n) {
    if (i >= n) return 0;
    unsigned char c = (unsigned char)s[i];
    if (c == ' ' || (c >= '\t' && c <= '\r')) return 1;
    if (c < 0x80) return 0;
    uint32_t cp;
    int k = utf8_decode(s + i, n - i, &cp);
    bool sp = cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 || cp == 0x2029 || cp == 0x202F ||
              cp == 0x205F || cp == 0x3000 || cp == 0xFEFF;
    return sp && k > 0 ? (size_t)k : 0;
}

/* the JS `\s` character ending at s[i] (exclusive): its byte length, else 0 */
static size_t js_space_before(const char *s, size_t i) {
    if (i == 0) return 0;
    size_t start = i - 1;
    while (start > 0 && i - start < 4 && ((unsigned char)s[start] & 0xC0) == 0x80) start--;
    size_t k = js_space(s, start, i);
    return k == i - start ? k : 0;
}

static size_t skip_ws(const char *s, size_t i, size_t n) {
    size_t k;
    while (i < n && (k = js_space(s, i, n))) i += k;
    return i;
}

static size_t char_len(const char *s, size_t i, size_t n) {
    size_t k = 1;
    while (i + k < n && ((unsigned char)s[i + k] & 0xC0) == 0x80 && k < 4) k++;
    return k;
}

/* JS `.` (no s flag) refuses \n, \r, U+2028, U+2029 */
static bool js_line_terminator(const char *s, size_t i, size_t n) {
    if (s[i] == '\n' || s[i] == '\r') return true;
    return i + 2 < n && (unsigned char)s[i] == 0xE2 && (unsigned char)s[i + 1] == 0x80 &&
           ((unsigned char)s[i + 2] == 0xA8 || (unsigned char)s[i + 2] == 0xA9);
}

/* the end of one `(?:\\.|[^"\\\n])` unit at s[i], or i when none starts there */
static size_t string_unit(const char *s, size_t i, size_t n) {
    if (i >= n || s[i] == '"' || s[i] == '\n') return i;
    if (s[i] == '\\') return i + 1 < n && !js_line_terminator(s, i + 1, n) ? i + 1 + char_len(s, i + 1, n) : i;
    return i + char_len(s, i, n);
}

/* (?=\s*[<set>]) at i, or (with `or_end`) the end of the text */
static bool delimiter_ahead(const char *s, size_t i, size_t n, const char *set, bool or_end) {
    if (or_end && i >= n) return true;
    i = skip_ws(s, i, n);
    return i < n && strchr(set, s[i]);
}

/* JSON_STRING_LEAD /^\s*"(?:\\.|[^"\\\n])*"?(?=\s*[,}\]:]|$)/ with the regex's backtracking: the match length, else 0 */
static size_t lead_string(const char *s, size_t n) {
    size_t p = skip_ws(s, 0, n);
    if (p >= n || s[p] != '"') return 0;
    VEC(size_t) ends = {0};
    size_t q = p + 1, e;
    vec_push(&ends, q);
    while ((e = string_unit(s, q, n)) > q) vec_push(&ends, q = e);
    size_t len = 0;
    for (size_t k = ends.n; k-- > 0 && !len;) {
        e = ends.v[k];
        if (e < n && s[e] == '"' && delimiter_ahead(s, e + 1, n, ",}]:", true)) len = e + 1;
        else if (delimiter_ahead(s, e, n, ",}]:", true)) len = e;
    }
    vec_free(&ends);
    return len;
}

/* JSON_SCALAR /""|-?\d[\d.eE+-]*|true|false|null/ at i: its end, else 0 */
static size_t json_scalar(const char *s, size_t i, size_t n) {
    if (i + 1 < n && s[i] == '"' && s[i + 1] == '"') return i + 2;
    size_t q = i < n && s[i] == '-' ? i + 1 : i;
    if (q < n && isdigit((unsigned char)s[q])) {
        for (q++; q < n && (isdigit((unsigned char)s[q]) || strchr(".eE+-", s[q])); q++);
        return q;
    }
    static const char *const lit[] = {"true", "false", "null"};
    for (size_t k = 0; k < ARRAY_LEN(lit); k++)
        if (n - i >= strlen(lit[k]) && !strncmp(s + i, lit[k], strlen(lit[k]))) return i + strlen(lit[k]);
    return 0;
}

/* JSON_SCALAR_ARRAY, a flat (possibly empty) array of scalars at i: its end, else 0 */
static size_t json_scalar_array(const char *s, size_t i, size_t n) {
    if (i >= n || s[i] != '[') return 0;
    size_t q = skip_ws(s, i + 1, n), e = json_scalar(s, q, n);
    if (e) {
        q = e;
        for (;;) {
            size_t c = skip_ws(s, q, n);
            if (c >= n || s[c] != ',') break;
            size_t v = json_scalar(s, skip_ws(s, c + 1, n), n);
            if (!v) break;
            q = v;
        }
    }
    q = skip_ws(s, q, n);
    return q < n && s[q] == ']' ? q + 1 : 0;
}

/* `\s*""\s*:\s*(?:SCALAR|SCALAR_ARRAY)` from q: its end, else 0 */
static size_t json_field_rest(const char *s, size_t q, size_t n) {
    q = skip_ws(s, q, n);
    if (q + 1 >= n || s[q] != '"' || s[q + 1] != '"') return 0;
    q = skip_ws(s, q + 2, n);
    if (q >= n || s[q] != ':') return 0;
    q = skip_ws(s, q + 1, n);
    size_t e = json_scalar(s, q, n);
    return e ? e : json_scalar_array(s, q, n);
}

/* JSON_FIELD (multiline) at i: the match length, else 0 */
static size_t json_field(const char *s, size_t i, size_t n) {
    bool line_start = i == 0 || s[i - 1] == '\n' || s[i - 1] == '\r' ||
                      (i >= 3 && (unsigned char)s[i - 3] == 0xE2 && (unsigned char)s[i - 2] == 0x80 &&
                       ((unsigned char)s[i - 1] == 0xA8 || (unsigned char)s[i - 1] == 0xA9));
    size_t e;
    if (line_start && (e = json_field_rest(s, i, n))) return e - i;
    if (i < n && (s[i] == '{' || s[i] == ',') && (e = json_field_rest(s, i + 1, n))) return e - i;
    if (line_start) { /* ^\s*""(?=\s*[,}\]]): a leading masked value whose `:` the chunker cut off */
        size_t q = skip_ws(s, i, n);
        if (q + 1 < n && s[q] == '"' && s[q + 1] == '"' && delimiter_ahead(s, q + 2, n, ",}]", false)) return q + 2 - i;
    }
    return 0;
}

/* String length in UTF-16 units, as omp measures the field share */
static size_t utf16_len(const char *s, size_t n) {
    size_t u = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c & 0xC0) != 0x80) u += c >= 0xF0 ? 2 : 1;
    }
    return u;
}

/* isStructuredSegment: mostly JSON key/value fields (a record, or a fragment the 700-character chunker cut from one) or
 * mostly markdown table rows. A row leads with a pipe, so union types (`A | B | null`) and shell pipelines stay
 * reasoning; bullet and numbered lists are not structured. */
static bool is_structured_segment(const char *segment) {
    size_t n = strlen(segment);
    sb_t a = SB_INIT;
    /* JSON_STRING_TAIL /^[^"\n]*"(?=\s*[,}\]:])/: the tail of a string the chunker cut at the segment start */
    size_t q = 0;
    while (q < n && segment[q] != '"' && segment[q] != '\n') q++;
    if (q < n && segment[q] == '"' && delimiter_ahead(segment, q + 1, n, ",}]:", false)) {
        sb_append(&a, "\"\"");
        sb_appendn(&a, segment + q + 1, n - q - 1);
    } else sb_appendn(&a, segment, n);
    /* JSON_STRING_LEAD: a value whose opening quote starts the segment */
    size_t lead = lead_string(sb_cstr(&a), a.len);
    sb_t b = SB_INIT;
    if (lead) sb_append(&b, "\"\"");
    sb_appendn(&b, sb_cstr(&a) + lead, a.len - lead);
    sb_free(&a);
    /* JSON_STRING /(?<=[{[,:]\s*)"(?:\\.|[^"\\\n])*"?/g -> "" */
    const char *s = sb_cstr(&b);
    size_t bn = b.len;
    sb_t masked = SB_INIT;
    for (size_t i = 0; i < bn;) {
        if (s[i] == '"') {
            size_t j = i, k;
            while ((k = js_space_before(s, j))) j -= k;
            if (j > 0 && strchr("{[,:", s[j - 1])) {
                size_t e = i + 1, u;
                while ((u = string_unit(s, e, bn)) > e) e = u;
                if (e < bn && s[e] == '"') e++;
                sb_append(&masked, "\"\"");
                i = e;
                continue;
            }
        }
        size_t l = char_len(s, i, bn);
        sb_appendn(&masked, s + i, l);
        i += l;
    }
    sb_free(&b);
    const char *ms = sb_cstr(&masked);
    size_t mn = masked.len, fields = 0, field_chars = 0;
    for (size_t i = 0; i < mn;) {
        size_t len = json_field(ms, i, mn);
        if (len) {
            fields++;
            field_chars += utf16_len(ms + i, len);
            i += len;
        } else i += char_len(ms, i, mn);
    }
    size_t lo = skip_ws(ms, 0, mn), hi = mn, k;
    while (hi > lo && (k = js_space_before(ms, hi))) hi -= k;
    bool record = fields >= JSON_MIN_FIELDS && (double)field_chars >= (double)utf16_len(ms + lo, hi - lo) * JSON_MIN_FIELD_SHARE;
    sb_free(&masked);
    if (record) return true;
    size_t lines = 0, rows = 0;
    for (const char *p = segment; p;) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (skip_ws(p, 0, len) < len) {
            lines++;
            size_t pipes = 0;
            for (size_t i = 0; i < len; i++) pipes += p[i] == '|';
            size_t first = skip_ws(p, 0, len);
            if (p[first] == '|' && pipes >= TABLE_ROW_MIN_PIPES) rows++;
        }
        p = nl ? nl + 1 : NULL;
    }
    if (lines < TABLE_MIN_LINES) return false;
    return (double)rows >= (double)lines * TABLE_ROW_MIN_SHARE;
}

static char *consume_segment(tl_detector_t *d, const char *raw) {
    char *a = bt_strip(g_code_line, raw);
    char *b = bt_strip(g_heading, a);
    char *segment = bt_strip(g_bold_title, b);
    free(a);
    free(b);
    char *norm = normalize_segment(segment);
    /* structured answer content is not reasoning: its rows differ only in data normalization drops, so they would cluster
     * like a loop. Skipping it leaves the cluster window and the stall run untouched. */
    if (utf16_len(norm, strlen(norm)) < SEGMENT_MIN_NORM_CHARS || is_structured_segment(segment)) {
        free(norm);
        free(segment);
        return NULL;
    }
    sset_t *fp = trigrams(norm);
    size_t cluster = 1;
    for (size_t i = 0; i < d->nwindow; i++)
        if (jaccard(fp, d->window[i]) >= SEGMENT_SIMILARITY) cluster++;
    sset_t *words = sset_new();
    strvec_t ws = str_split(norm, " ");
    for (size_t i = 0; i < ws.n; i++)
        if (*ws.v[i]) sset_add(words, ws.v[i]);
    strvec_free(&ws);
    size_t prior = 0, unseen = 0;
    sset_t pv;
    sset_init(&pv);
    for (size_t i = 0; i < d->nwords; i++) hmap_foreach(&d->words[i]->m, it) sset_add(&pv, it->key);
    prior = sset_len(&pv);
    hmap_foreach(&words->m, it) if (!sset_has(&pv, it->key)) unseen++;
    sset_free(&pv);
    double novelty = prior == 0 ? 1.0 : (double)unseen / (double)sset_len(words);
    sset_t *anchors = sset_new();
    if (g_anchor) {
        size_t len = strlen(segment), pos = 0, ms, me;
        while (pos <= len && rx_find(g_anchor, segment, len, pos, &ms, &me)) {
            sb_t k = SB_INIT;
            for (size_t i = ms; i < me; i++)
                if (segment[i] != '`') sb_putc(&k, (char)tolower((unsigned char)segment[i]));
            sset_add(anchors, sb_cstr(&k));
            sb_free(&k);
            pos = me > ms ? me : me + 1;
        }
    }
    bool new_anchor = false;
    hmap_foreach(&anchors->m, it) {
        bool seen = false;
        for (size_t i = 0; i < d->nanchors && !seen; i++) seen = sset_has(d->anchors[i], it->key);
        if (!seen) {
            new_anchor = true;
            break;
        }
    }
    if (novelty <= LEX_STALL_NOVELTY_FLOOR && !new_anchor) d->lex_run++;
    else d->lex_run = 0;
    push_bounded(d->window, &d->nwindow, SEGMENT_WINDOW, fp);
    push_bounded(d->words, &d->nwords, LEX_NOVELTY_WINDOW, words);
    push_bounded(d->anchors, &d->nanchors, LEX_NOVELTY_WINDOW, anchors);
    d->count++;
    free(norm);
    free(segment);
    if (d->count >= SEGMENT_MIN_COUNT) {
        if (cluster >= SEGMENT_MIN_CLUSTER)
            return xasprintf("%zu near-identical segments within the last %d", cluster, SEGMENT_WINDOW);
        if (d->lex_run >= LEX_STALL_MIN_RUN) return xasprintf("%d low-information segments recycling recent wording", d->lex_run);
    }
    return NULL;
}

/* consume `raw` in SEGMENT_CHAR_CAP chunks */
static char *consume_chunks(tl_detector_t *d, const char *raw, size_t n) {
    for (size_t off = 0; off < n;) {
        size_t take = MIN((size_t)SEGMENT_CHAR_CAP, n - off);
        char *chunk = xstrndup(raw + off, take);
        off += take;
        char *hit = consume_segment(d, chunk);
        free(chunk);
        if (hit) return hit;
    }
    return NULL;
}

/* /\n\s*\n/ in s: start and end of the first boundary */
static bool find_boundary(const char *s, size_t n, size_t *bs, size_t *be) {
    for (size_t p = 0; p < n; p++) {
        if (s[p] != '\n') continue;
        size_t e = p + 1, lastnl = 0;
        bool found = false;
        while (e < n && isspace((unsigned char)s[e])) {
            if (s[e] == '\n') {
                lastnl = e;
                found = true;
            }
            e++;
        }
        if (found) {
            *bs = p;
            *be = lastnl + 1;
            return true;
        }
    }
    return false;
}

char *tl_detector_push(tl_detector_t *d, const char *delta, size_t len) {
    if (!delta || !len) return NULL;
    sb_appendn(&d->tail, delta, len);
    if (d->tail.len > EXACT_TAIL_WINDOW) {
        size_t cut = d->tail.len - EXACT_TAIL_WINDOW;
        while (cut < d->tail.len && ((unsigned char)d->tail.s[cut] & 0xC0) == 0x80) cut++;
        memmove(d->tail.s, d->tail.s + cut, d->tail.len - cut);
        sb_truncate(&d->tail, d->tail.len - cut);
    }
    d->scanned += len;
    if (d->scanned >= EXACT_CHECK_STRIDE || len >= EXACT_CHECK_STRIDE) {
        d->scanned = 0;
        char *hit = exact_cycle(d->tail.s, d->tail.len);
        if (hit) return hit;
    }
    if (!d->semantic) return NULL;
    sb_appendn(&d->pending, delta, len);
    for (;;) {
        size_t bs, be;
        char *raw;
        size_t rawn;
        if (find_boundary(d->pending.s, d->pending.len, &bs, &be)) {
            raw = xstrndup(d->pending.s, bs);
            rawn = bs;
            memmove(d->pending.s, d->pending.s + be, d->pending.len - be);
            sb_truncate(&d->pending, d->pending.len - be);
        } else if (d->pending.len > SEGMENT_CHAR_CAP) {
            raw = xstrndup(d->pending.s, SEGMENT_CHAR_CAP);
            rawn = SEGMENT_CHAR_CAP;
            memmove(d->pending.s, d->pending.s + SEGMENT_CHAR_CAP, d->pending.len - SEGMENT_CHAR_CAP);
            sb_truncate(&d->pending, d->pending.len - SEGMENT_CHAR_CAP);
        } else {
            return NULL;
        }
        char *hit = consume_chunks(d, raw, rawn);
        free(raw);
        if (hit) return hit;
    }
}

char *tl_detector_flush(tl_detector_t *d) {
    char *hit = exact_cycle(d->tail.s ? d->tail.s : "", d->tail.len);
    if (hit) return hit;
    if (!d->semantic || !d->pending.len) return NULL;
    char *rest = xstrndup(d->pending.s, d->pending.len);
    size_t n = d->pending.len;
    sb_truncate(&d->pending, 0);
    hit = consume_chunks(d, rest, n);
    free(rest);
    return hit;
}

/* ---------- stream guard ---------- */

struct thinkloop {
    int level; /* 0 off, 1 exact, 2 semantic */
    bool check_text, gemini_reminder;
    tl_detector_t *thinking, *text;
    bool thinking_armed, text_armed, text_started, fired;
    char *error;
    /* GeminiHeaderRunDetector */
    bool header_active;
    sb_t header_pending;
    int header_count;
    bool header_fired;
};

thinkloop_t *thinkloop_new(void) { return xcalloc(1, sizeof(thinkloop_t)); }

static void clear(thinkloop_t *t) {
    tl_detector_free(t->thinking);
    tl_detector_free(t->text);
    t->thinking = t->text = NULL;
    free(t->error);
    t->error = NULL;
    sb_free(&t->header_pending);
}

void thinkloop_free(thinkloop_t *t) {
    if (!t) return;
    clear(t);
    free(t);
}

/* loopGuardLevel: the catalog's thinking-loop-guard axis by model class (anthropic off; gemini, xai, deepseek
 * semantic; everything else exact) */
static int model_level(const ai_model_t *m) {
    const char *id = m && m->id ? m->id : "";
    const char *prov = m && m->provider ? m->provider : "";
    if (str_istr(id, "claude") || str_eq(prov, "anthropic")) return 0;
    if (str_istr(id, "gemini") || str_istr(id, "grok") || str_istr(id, "deepseek")) return 2;
    return 1;
}

static bool is_gemini(const ai_model_t *m) { return m && m->id && str_istr(m->id, "gemini"); }

void thinkloop_disarm_headers(thinkloop_t *t) {
    if (t) t->gemini_reminder = false;
}

void thinkloop_reset(thinkloop_t *t, const ai_model_t *m) {
    clear(t);
    const char *env = getenv("PI_NO_THINKING_LOOP_GUARD");
    bool enabled = settings_bool("model.loopGuard.enabled", true) && !(env && !strcmp(env, "1"));
    t->level = enabled ? model_level(m) : 0;
    t->check_text = settings_bool("model.loopGuard.checkAssistantContent", true);
    t->gemini_reminder = enabled && settings_bool("model.loopGuard.toolCallReminder", true) && is_gemini(m);
    t->thinking_armed = true;
    t->text_armed = t->check_text;
    t->text_started = false;
    t->fired = false;
    t->header_active = false;
    t->header_count = 0;
    t->header_fired = false;
    if (t->level) {
        t->thinking = tl_detector_new(t->level == 2);
        t->text = tl_detector_new(t->level == 2);
    }
}

/* isReasoningSummaryHeader: `## …` or a whole-line `**Title**` / `***Title***` */
static bool summary_header(const char *line) {
    if (*line == '#') {
        const char *p = line;
        int n = 0;
        while (*p == '#' && n < 7) p++, n++;
        if (n >= 1 && n <= 6 && (*p == ' ' || *p == '\t')) {
            while (*p == ' ' || *p == '\t') p++;
            if (*p && !isspace((unsigned char)*p)) return true;
        }
    }
    size_t len = strlen(line); /* /^\*{2,3}.+\*{2,3}$/ */
    if (len >= 5 && !strncmp(line, "**", 2) && !strcmp(line + len - 2, "**")) return true;
    return false;
}

static bool header_push(thinkloop_t *t, const char *delta, size_t n) {
    if (t->header_fired || !n) return false;
    sb_appendn(&t->header_pending, delta, n);
    for (;;) {
        char *nl = memchr(t->header_pending.s, '\n', t->header_pending.len);
        if (!nl) return false;
        size_t ll = (size_t)(nl - t->header_pending.s);
        char *raw = xstrndup(t->header_pending.s, ll);
        char *line = str_trim(raw);
        free(raw);
        memmove(t->header_pending.s, nl + 1, t->header_pending.len - ll - 1);
        sb_truncate(&t->header_pending, t->header_pending.len - ll - 1);
        bool hit = *line && summary_header(line) && ++t->header_count >= GEMINI_HEADER_RUNAWAY_THRESHOLD;
        free(line);
        if (hit) {
            t->header_fired = true;
            return true;
        }
    }
}

int thinkloop_on_event(thinkloop_t *t, const ai_event_t *ev) {
    if (!t || t->fired) return THINKLOOP_OK;
    /* Gemini header runaway (StreamGuards.onAssistantEvent) */
    if (t->gemini_reminder) {
        if (ev->type == AI_EV_THINKING_START) {
            t->header_active = true;
            sb_truncate(&t->header_pending, 0);
            t->header_count = 0;
            t->header_fired = false;
        } else if (t->header_active) {
            if (ev->type == AI_EV_THINKING_DELTA && header_push(t, ev->delta, ev->delta_len)) {
                t->fired = true;
                return THINKLOOP_GEMINI_HEADERS;
            }
            if (ev->type == AI_EV_TEXT_START || ev->type == AI_EV_TOOLCALL_START) {
                sb_truncate(&t->header_pending, 0);
                t->header_count = 0;
                t->header_fired = false;
            }
        }
    }
    if (!t->level) return THINKLOOP_OK;
    char *detail = NULL;
    switch (ev->type) {
    case AI_EV_THINKING_DELTA:
        if (!t->text_started) {
            t->thinking_armed = true;
            detail = tl_detector_push(t->thinking, ev->delta, ev->delta_len);
        }
        break;
    case AI_EV_THINKING_END:
        if (t->thinking_armed) detail = tl_detector_flush(t->thinking);
        break;
    case AI_EV_TEXT_DELTA:
        if (ev->delta_len) {
            t->thinking_armed = false;
            t->text_started = true;
        }
        if (t->text_armed) detail = tl_detector_push(t->text, ev->delta, ev->delta_len);
        break;
    case AI_EV_TOOLCALL_START:
    case AI_EV_TOOLCALL_DELTA: t->text_armed = false; break;
    case AI_EV_DONE:
        if (t->thinking_armed) detail = tl_detector_flush(t->thinking);
        if (!detail && t->text_armed) detail = tl_detector_flush(t->text);
        break;
    default: break;
    }
    if (!detail) return THINKLOOP_OK;
    t->fired = true;
    free(t->error);
    t->error = xasprintf("Thinking loop detected: the model repeated near-identical content (%s). Treating as a stream stall "
                         "and retrying.",
                         detail);
    free(detail);
    return THINKLOOP_LOOP;
}

const char *thinkloop_error(const thinkloop_t *t) { return t ? t->error : NULL; }
int thinkloop_header_count(const thinkloop_t *t) { return t ? t->header_count : 0; }
