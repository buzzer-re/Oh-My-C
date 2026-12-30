/* loop_guard.c - stream loop guard (see loop_guard.h). Lengths are measured in bytes where omp counts UTF-16
 * units; ASCII reasoning (the common case) matches exactly. */
#include "ai/loop_guard.h"

#include "ai/compat_detect.h"
#include "coding/turn_recovery.h"
#include "prompt/template.h"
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

/* an exact cycle at the text suffix: its description, with `run` the length of the periodic run (where repetition
 * began, partial unit included) */
static char *exact_cycle(const char *t, size_t n, size_t *run) {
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
            if (len * count >= min_chars) {
                *run = len + z[len];
                return xasprintf("repeated an exact %zu-character cycle %zu× back-to-back", cps(unit, len), count);
            }
            continue;
        }
        if (g_numsp && rx_is_match(g_numsp, unit, len, 0)) continue;
        if (len * count >= EXACT_PUNCTUATION_MIN_REPEATED_CHARS) {
            *run = len + z[len];
            return xasprintf("repeated an exact %zu-character cycle %zu× back-to-back", cps(unit, len), count);
        }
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
    /* offsets into the fed text: bytes fed so far, where each windowed segment starts (parallel to window), where the
     * current low-information run's first segment starts, where the detected loop's earliest evidence starts, and
     * where the bare titles since the last segment start (they head the next paragraph) */
    size_t fed;
    size_t window_at[SEGMENT_WINDOW];
    size_t stall_at, loop_start, title_at;
    bool has_title;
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

static bool blank(const char *s) {
    for (; *s; s++)
        if (!isspace((unsigned char)*s)) return false;
    return true;
}

/* one segment starting at fed offset `at` */
static char *consume_segment(tl_detector_t *d, const char *raw, size_t at) {
    /* reasoning-summarizer titles are per-thought formatting whose ever-changing wording would mask a loop: stripped
     * with code lines before analysis (a title- or code-only segment then falls below the length gate) */
    char *h = bt_strip(g_heading, raw);
    char *untitled = bt_strip(g_bold_title, h);
    free(h);
    if (blank(untitled)) { /* a bare title heads the next paragraph: a loop starting there starts at its title */
        free(untitled);
        if (!d->has_title) {
            d->has_title = true;
            d->title_at = at;
        }
        return NULL;
    }
    size_t start = d->has_title ? d->title_at : at;
    d->has_title = false;
    char *segment = bt_strip(g_code_line, untitled);
    free(untitled);
    char *norm = normalize_segment(segment);
    /* structured answer content is not reasoning: its rows differ only in data normalization drops, so they would cluster
     * like a loop. Skipping it leaves the cluster window and the stall run untouched. */
    if (utf16_len(norm, strlen(norm)) < SEGMENT_MIN_NORM_CHARS || is_structured_segment(segment)) {
        free(norm);
        free(segment);
        return NULL;
    }
    sset_t *fp = trigrams(norm);
    size_t cluster = 1, cluster_at = start;
    for (size_t i = 0; i < d->nwindow; i++) {
        if (jaccard(fp, d->window[i]) < SEGMENT_SIMILARITY) continue;
        if (cluster == 1) cluster_at = d->window_at[i];
        cluster++;
    }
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
    if (novelty <= LEX_STALL_NOVELTY_FLOOR && !new_anchor) {
        if (d->lex_run++ == 0) d->stall_at = start;
    } else d->lex_run = 0;
    if (d->nwindow == SEGMENT_WINDOW) memmove(d->window_at, d->window_at + 1, (SEGMENT_WINDOW - 1) * sizeof *d->window_at);
    d->window_at[d->nwindow == SEGMENT_WINDOW ? SEGMENT_WINDOW - 1 : d->nwindow] = start;
    push_bounded(d->window, &d->nwindow, SEGMENT_WINDOW, fp);
    push_bounded(d->words, &d->nwords, LEX_NOVELTY_WINDOW, words);
    push_bounded(d->anchors, &d->nanchors, LEX_NOVELTY_WINDOW, anchors);
    d->count++;
    free(norm);
    free(segment);
    if (d->count >= SEGMENT_MIN_COUNT) {
        if (cluster >= SEGMENT_MIN_CLUSTER) {
            d->loop_start = cluster_at;
            return xasprintf("%zu near-identical segments within the last %d", cluster, SEGMENT_WINDOW);
        }
        if (d->lex_run >= LEX_STALL_MIN_RUN) {
            d->loop_start = d->stall_at;
            return xasprintf("%d low-information segments recycling recent wording", d->lex_run);
        }
    }
    return NULL;
}

/* consume a segment starting at fed offset `at`, in SEGMENT_CHAR_CAP chunks so each piece stays comparable */
static char *consume_chunks(tl_detector_t *d, const char *raw, size_t n, size_t at) {
    for (size_t off = 0; off < n;) {
        size_t take = MIN((size_t)SEGMENT_CHAR_CAP, n - off);
        char *chunk = xstrndup(raw + off, take);
        char *hit = consume_segment(d, chunk, at + off);
        off += take;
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

/* the loop starts where the periodic run does */
static char *exact_hit(tl_detector_t *d) {
    size_t run = 0;
    char *hit = exact_cycle(d->tail.s ? d->tail.s : "", d->tail.len, &run);
    if (hit) d->loop_start = d->fed - run;
    return hit;
}

char *tl_detector_push(tl_detector_t *d, const char *delta, size_t len) {
    if (!delta || !len) return NULL;
    d->fed += len;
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
        char *hit = exact_hit(d);
        if (hit) return hit;
    }
    if (!d->semantic) return NULL;
    sb_appendn(&d->pending, delta, len);
    for (;;) {
        size_t bs, be, at = d->fed - d->pending.len;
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
        char *hit = consume_chunks(d, raw, rawn, at);
        free(raw);
        if (hit) return hit;
    }
}

char *tl_detector_flush(tl_detector_t *d) {
    char *hit = exact_hit(d);
    if (hit) return hit;
    if (!d->semantic || !d->pending.len) return NULL;
    char *rest = xstrndup(d->pending.s, d->pending.len);
    size_t n = d->pending.len;
    sb_truncate(&d->pending, 0);
    hit = consume_chunks(d, rest, n, d->fed - n);
    free(rest);
    return hit;
}

size_t tl_detector_loop_start(const tl_detector_t *d) { return d->loop_start; }

/* ---------- stream guard ---------- */

#define THINKING_LOOP_ERROR_MARKER "Thinking loop detected"

/* loopGuardLevel: off with PI_NO_THINKING_LOOP_GUARD=1 or loopGuard.enabled: false; else the model line's catalog policy
 * (`thinking-loop-guard`: off / semantic, unassigned = exact cycles), loopGuard.exactOnly downgrading semantic */
int ai_loop_guard_level(const ai_model_t *m, const ai_stream_opts_t *o) {
    const char *env = getenv("PI_NO_THINKING_LOOP_GUARD");
    if ((env && !strcmp(env, "1")) || (o && o->loop_guard_enabled < 0)) return 0;
    const char *level = json_sv(compat_catalog_policy(m->provider, m->api, m->id, "thinkingLoopGuard"));
    if (str_eq(level, "off")) return 0;
    return str_eq(level, "semantic") && !(o && o->loop_guard_exact_only) ? 2 : 1;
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
    return len >= 5 && !strncmp(line, "**", 2) && !strcmp(line + len - 2, "**");
}

/* GeminiHeaderRunDetector: consecutive summary titles in one reasoning run; fires once at the threshold */
typedef struct {
    sb_t pending;
    int count;
    bool fired;
} header_run_t;

static void header_reset(header_run_t *h) {
    sb_truncate(&h->pending, 0);
    h->count = 0;
    h->fired = false;
}

static bool header_push(header_run_t *h, const char *delta, size_t n) {
    if (h->fired || !n) return false;
    sb_appendn(&h->pending, delta, n);
    for (;;) {
        char *nl = memchr(h->pending.s, '\n', h->pending.len);
        if (!nl) return false;
        size_t ll = (size_t)(nl - h->pending.s);
        char *raw = xstrndup(h->pending.s, ll);
        char *line = str_trim(raw);
        free(raw);
        memmove(h->pending.s, nl + 1, h->pending.len - ll - 1);
        sb_truncate(&h->pending, h->pending.len - ll - 1);
        bool hit = *line && summary_header(line) && ++h->count >= GEMINI_HEADER_RUNAWAY_THRESHOLD;
        free(line);
        if (hit) {
            h->fired = true;
            return true;
        }
    }
}

/* RepeatedToolCallDetector (omp a88d3dd40b, f0d15c3aba, 5d37b650b1): identical tool calls that follow each other inside one
 * reply, in two runs. The first compares streamed arguments when the next call starts: chat-completions streams end every
 * call after the last one, and waiting for those ends would let the flood reach the output limit. The second compares
 * parsed arguments when a call ends, for calls that streamed no arguments or streamed them late. */
#define TOOL_CALL_REPEAT_LIMIT 16

typedef struct {
    char *key; /* NULL breaks the run */
    int count;
} call_run_t;

typedef struct {
    int index; /* content index of the call streaming, -1 before the first */
    sb_t args;
    call_run_t streamed, ended;
    bool interleaved; /* arguments arrived for a call after the next one started: streamed ones are incomplete */
} repeat_det_t;

static int extend_run(call_run_t *run, char *key) {
    run->count = key && str_eq(key, run->key) ? run->count + 1 : 1;
    free(run->key);
    run->key = key;
    return run->count;
}

static char *repeat_push(repeat_det_t *d, const ai_event_t *ev) {
    if (ev->type == AI_EV_TOOLCALL_DELTA) {
        if (ev->content_index == d->index) sb_appendn(&d->args, ev->delta, ev->delta_len);
        else d->interleaved = true;
        return NULL;
    }
    const json_t *content = json_get_arr(ev->partial, "content");
    int count;
    if (ev->type == AI_EV_TOOLCALL_START) {
        const json_t *b = d->index >= 0 ? json_at(content, (size_t)d->index) : NULL;
        const char *name = json_get_str(b, "name");
        bool complete = str_eq(json_get_str(b, "type"), "toolCall") && d->args.len && !d->interleaved;
        count = extend_run(&d->streamed, complete ? xasprintf("%s\x01%s", name ? name : "", d->args.s) : NULL);
        d->index = ev->content_index;
        sb_truncate(&d->args, 0);
    } else {
        const json_t *b = json_at(content, (size_t)ev->content_index);
        const char *name = json_get_str(b, "name");
        char *args = json_dump(json_get(b, "arguments"), 0);
        count = extend_run(&d->ended, xasprintf("%s\x01%s", name ? name : "", args));
        free(args);
    }
    return count < TOOL_CALL_REPEAT_LIMIT ? NULL : xasprintf("%d identical tool calls in a row", count);
}

/* ---------- messages ---------- */

static json_t *zero_usage(void) { return ai_usage_new(); }

static double numv(const json_t *j) { return !j ? 0 : j->is_int ? (double)j->u.num.i : j->u.num.d; }

/* a + b into `out` at `key`: integers stay integers */
static void add_num(json_t *out, const json_t *a, const json_t *b, const char *key, bool optional) {
    json_t *x = json_get(a, key), *y = json_get(b, key);
    if (optional && !json_is_num(x) && !json_is_num(y)) return;
    if ((!x || x->is_int) && (!y || y->is_int)) json_set_int(out, key, (x ? x->u.num.i : 0) + (y ? y->u.num.i : 0));
    else json_set_num(out, key, numv(x) + numv(y));
}

/* addUsage: two requests billed as one turn. Counters and charges add; reported state follows `b`. Owned. */
static json_t *add_usage(const json_t *a, const json_t *b) {
    json_t *u = b ? json_clone(b) : zero_usage();
    if (!a) return u;
    static const char *const counters[] = {"input", "output", "cacheRead", "cacheWrite", "totalTokens"};
    for (size_t i = 0; i < ARRAY_LEN(counters); i++) add_num(u, a, b, counters[i], false);
    json_t *cost = json_obj();
    static const char *const costs[] = {"input", "output", "cacheRead", "cacheWrite", "total"};
    for (size_t i = 0; i < ARRAY_LEN(costs); i++) add_num(cost, json_get(a, "cost"), json_get(b, "cost"), costs[i], false);
    json_set(u, "cost", cost);
    add_num(u, a, b, "reasoningTokens", true);
    add_num(u, a, b, "premiumRequests", true);
    if (json_is_obj(json_get(a, "aiu"))) {
        json_t *aiu = json_obj();
        add_num(aiu, json_get(a, "aiu"), json_get(b, "aiu"), "nano", false);
        json_set(u, "aiu", aiu);
    }
    return u;
}

/* buildThinkingLoopError: the empty loop error of one attempt, keeping what the provider had reported for it (usage
 * so far, start time, response id, timing); otherwise duration and time to first delta run from the attempt's own
 * start. Empty content is load-bearing: loop output is replay garbage. Owned. */
static json_t *loop_error(const ai_model_t *m, const char *detail, const json_t *snap, int64_t first_delta_at) {
    int64_t now = now_ms();
    json_t *msg = json_obj();
    json_set_str(msg, "role", "assistant");
    json_set(msg, "content", json_arr());
    json_set_str(msg, "api", m->api);
    json_set_str(msg, "provider", m->provider);
    json_set_str(msg, "model", m->id);
    json_t *usage = json_get_obj(snap, "usage");
    json_set(msg, "usage", usage ? json_clone(usage) : zero_usage());
    json_set_str(msg, "stopReason", "error");
    char *err = xasprintf(THINKING_LOOP_ERROR_MARKER ": the model repeated near-identical content (%s). Treating as a stream "
                          "stall and retrying.",
                          detail);
    json_set_str(msg, "errorMessage", err);
    free(err);
    json_set_int(msg, "errorId", AIE_CLASS | AIE_THINKING_LOOP);
    const char *rid = json_get_str(snap, "responseId");
    if (rid) json_set_str(msg, "responseId", rid);
    if (snap) {
        int64_t ts = json_get_int(snap, "timestamp", now);
        json_t *dur = json_get(snap, "duration"), *ttft = json_get(snap, "ttft");
        json_set_int(msg, "duration", json_is_num(dur) ? (int64_t)numv(dur) : now - ts);
        if (json_is_num(ttft)) json_set_int(msg, "ttft", (int64_t)numv(ttft));
        else if (first_delta_at >= 0) json_set_int(msg, "ttft", MAX((int64_t)0, first_delta_at - ts));
        json_set_int(msg, "timestamp", ts);
    } else json_set_int(msg, "timestamp", now);
    return msg;
}

/* a cut attempt as its continuation carries it: the loop error (spend and timing) and the reasoning before the loop */
typedef struct {
    json_t *failed;
    json_t *reasoning; /* thinking block or NULL */
} prior_t;

/* foldCut: a continuation's message as the whole turn, in place: the cut attempt's spend added, timed from its start,
 * led by its kept reasoning (an error keeps only its own content: retry classifiers read an empty error as
 * replay-safe) */
static void fold_cut(json_t *msg, const prior_t *p) {
    if (!json_is_obj(msg)) return;
    if (p->reasoning && !str_eq(json_get_str(msg, "stopReason"), "error")) {
        json_t *content = json_get_arr(msg, "content");
        if (!content) json_set(msg, "content", content = json_arr());
        json_arr_insert(content, 0, json_clone(p->reasoning));
    }
    json_set(msg, "usage", add_usage(json_get_obj(p->failed, "usage"), json_get_obj(msg, "usage")));
    json_t *dur = json_get(msg, "duration");
    bool timed = json_is_num(dur);
    int64_t end = timed ? json_get_int(msg, "timestamp", 0) + (int64_t)numv(dur) : 0;
    int64_t start = json_get_int(p->failed, "timestamp", 0);
    json_set_int(msg, "timestamp", start);
    json_t *ttft = json_get(p->failed, "ttft");
    if (json_is_num(ttft)) json_set_int(msg, "ttft", (int64_t)numv(ttft));
    if (timed) json_set_int(msg, "duration", end - start);
}

/* `partial` led by `reasoning`, without copying: a container sharing the partial's keys and values, its content a new
 * array of the reasoning then the partial's blocks. Valid while the partial is; release with led_free. */
typedef struct {
    json_t msg, content;
} led_t;

static const json_t *led_view(led_t *v, const json_t *partial, json_t *reasoning) {
    memset(v, 0, sizeof *v);
    size_t n = partial->u.obj.n;
    v->msg.type = JSON_OBJECT;
    v->msg.u.obj.keys = xmalloc((n + 1) * sizeof(char *));
    v->msg.u.obj.vals = xmalloc((n + 1) * sizeof(json_t *));
    v->msg.u.obj.n = v->msg.u.obj.cap = n;
    v->content.type = JSON_ARRAY;
    for (size_t i = 0; i < n; i++) {
        v->msg.u.obj.keys[i] = partial->u.obj.keys[i];
        v->msg.u.obj.vals[i] = partial->u.obj.vals[i];
        if (strcmp(partial->u.obj.keys[i], "content") || !json_is_arr(partial->u.obj.vals[i])) continue;
        const json_t *c = partial->u.obj.vals[i];
        v->content.u.arr.items = xmalloc((c->u.arr.n + 1) * sizeof(json_t *));
        v->content.u.arr.items[0] = reasoning;
        if (c->u.arr.n) memcpy(v->content.u.arr.items + 1, c->u.arr.items, c->u.arr.n * sizeof(json_t *));
        v->content.u.arr.n = v->content.u.arr.cap = c->u.arr.n + 1;
        v->msg.u.obj.vals[i] = &v->content;
    }
    return &v->msg;
}

static void led_free(led_t *v) {
    free(v->msg.u.obj.keys);
    free(v->msg.u.obj.vals);
    free(v->content.u.arr.items);
}

/* ---------- one attempt ---------- */

typedef struct {
    /* config */
    const ai_model_t *m;
    bool semantic, check_text, header_runaway;
    ai_event_cb cb;
    void *ud;
    const prior_t *prior; /* set on the continuation */
    volatile sig_atomic_t *cancel; /* the attempt's own abort flag */
    /* detectors */
    tl_detector_t *thinking_det, *text_det;
    header_run_t hdr;
    repeat_det_t calls;
    bool use_calls; /* never for Cursor, whose output of calls it already ran a cut would strand */
    bool use_hdr, thinking_armed, text_armed, text_started;
    sb_t thinking, text; /* what each detector was fed: its loop start indexes into it */
    int64_t attempt_start, first_delta_at;
    /* the cut */
    bool cut, in_thinking;
    char *detail, *progress, *notice;
    json_t *failed;  /* the attempt's loop error, built before the abort */
    json_t *summary; /* the attempt's reasoning summary (first thinking block), kept with its reasoning */
} pump_t;

static char *render_notice(const char *rel, int count, bool progress) {
    json_t *ctx = json_obj();
    if (count) json_set_int(ctx, "count", count);
    json_set_bool(ctx, "progress", progress);
    char *t = prompt_render(rel, ctx);
    json_free(ctx);
    return t ? t : xstrdup("");
}

static char *trim_end(const char *s, size_t n) {
    while (n && isspace((unsigned char)s[n - 1])) n--;
    return xstrndup(s, n);
}

/* the looping channel's text before the loop began (a cut never splits a UTF-8 sequence) */
static char *progress_before(const sb_t *fed, size_t at) {
    if (at > fed->len) at = fed->len;
    while (at > 0 && at < fed->len && ((unsigned char)fed->s[at] & 0xC0) == 0x80) at--;
    return trim_end(fed->s ? fed->s : "", at);
}

static void cut(pump_t *p, char *detail, char *progress, bool in_thinking, char *notice, const json_t *snap) {
    p->cut = true;
    p->detail = detail;
    p->progress = progress;
    p->in_thinking = in_thinking;
    p->notice = notice;
    p->failed = loop_error(p->m, detail, snap, p->first_delta_at);
    const json_t *b;
    json_arr_foreach(json_get_arr(snap, "content"), i, b) {
        if (!str_eq(json_get_str(b, "type"), "thinking")) continue;
        if (json_get(b, "summary")) p->summary = json_clone(json_get(b, "summary"));
        break;
    }
    *p->cancel = 1;
}

/* behindCut: a continuation's event as part of the whole turn */
static void forward(pump_t *p, const ai_event_t *ev) {
    if (!p->cb) return;
    if (!p->prior) {
        p->cb(p->ud, ev);
        return;
    }
    ai_event_t e = *ev;
    if (ev->type == AI_EV_DONE || ev->type == AI_EV_ERROR) {
        json_t *folded = json_clone(ev->partial);
        fold_cut(folded, p->prior);
        e.partial = folded;
        p->cb(p->ud, &e);
        json_free(folded);
        return;
    }
    if (!p->prior->reasoning || !json_is_obj(ev->partial)) {
        p->cb(p->ud, &e);
        return;
    }
    led_t v;
    e.partial = led_view(&v, ev->partial, p->prior->reasoning);
    if (ev->type != AI_EV_START) e.content_index = ev->content_index + 1;
    p->cb(p->ud, &e);
    led_free(&v);
}

static void pump_cb(void *ud, const ai_event_t *ev) {
    pump_t *p = ud;
    if (p->cut) return; /* the looping attempt is being torn down */
    const json_t *snap = ev->partial;
    if (snap) {
        int64_t ts = json_get_int(snap, "timestamp", 0);
        if (ts != p->attempt_start) { /* a provider retry restarts the attempt */
            p->attempt_start = ts;
            p->first_delta_at = -1;
        }
    }
    if (p->first_delta_at < 0 && (ev->type == AI_EV_TEXT_DELTA || ev->type == AI_EV_THINKING_DELTA || ev->type == AI_EV_TOOLCALL_DELTA))
        p->first_delta_at = now_ms();
    if (ev->type == AI_EV_ERROR && (json_get_int(snap, "errorId", 0) & AIE_THINKING_LOOP)) {
        /* the provider stopped a repetition itself; where it began is unknown, so nothing carries over */
        const char *em = json_get_str(snap, "errorMessage");
        cut(p, xstrdup(em ? em : "provider reported a repetition stop"), xstrdup(""), true,
            render_notice("ai/prompts/thinking-loop-continuation.md", 0, false), snap);
        return;
    }
    if (p->use_hdr) { /* leaving the reasoning channel ends a run of titled thoughts */
        if (ev->type == AI_EV_THINKING_START || ev->type == AI_EV_TEXT_START || ev->type == AI_EV_TOOLCALL_START) {
            header_reset(&p->hdr);
        } else if (ev->type == AI_EV_THINKING_DELTA && !p->text_started && header_push(&p->hdr, ev->delta, ev->delta_len)) {
            int count = p->hdr.count;
            sb_t all = SB_INIT;
            sb_appendn(&all, p->thinking.s ? p->thinking.s : "", p->thinking.len);
            sb_appendn(&all, ev->delta, ev->delta_len);
            char *progress = trim_end(sb_cstr(&all), all.len);
            sb_free(&all);
            cut(p, xasprintf("%d consecutive planning headers without a tool call", count), progress, true,
                render_notice("ai/prompts/thinking-planning-continuation.md", count, *progress != 0), snap);
            return;
        }
    }
    char *detail = NULL;
    bool in_thinking = true, repeated_call = false;
    switch (ev->type) {
    case AI_EV_THINKING_DELTA:
        /* re-armed after thinking_end / toolcall_start unless visible answer text latched it off: Grok keeps reasoning
         * after the first toolcall_start */
        if (!p->text_started) {
            p->thinking_armed = true;
            sb_appendn(&p->thinking, ev->delta, ev->delta_len);
            detail = tl_detector_push(p->thinking_det, ev->delta, ev->delta_len);
        }
        break;
    case AI_EV_THINKING_END:
        if (p->thinking_armed) detail = tl_detector_flush(p->thinking_det);
        break;
    case AI_EV_TEXT_DELTA:
        if (ev->delta_len) {
            p->thinking_armed = false;
            p->text_started = true;
        }
        sb_appendn(&p->text, ev->delta, ev->delta_len);
        if (p->text_armed) {
            detail = tl_detector_push(p->text_det, ev->delta, ev->delta_len);
            in_thinking = false;
        }
        break;
    case AI_EV_TOOLCALL_START:
    case AI_EV_TOOLCALL_DELTA:
    case AI_EV_TOOLCALL_END:
        p->text_armed = false;
        if (p->use_calls) detail = repeat_push(&p->calls, ev);
        repeated_call = detail != NULL;
        break;
    case AI_EV_DONE:
        if (p->thinking_armed) detail = tl_detector_flush(p->thinking_det);
        if (!detail && p->text_armed) {
            detail = tl_detector_flush(p->text_det);
            in_thinking = false;
        }
        break;
    default: break;
    }
    if (detail) {
        char *progress;
        if (repeated_call) {
            /* the flood repeats none of the model's words: all of its answer text stays, or its reasoning when it wrote none */
            progress = progress_before(&p->text, p->text.len);
            in_thinking = !*progress;
            if (in_thinking) {
                free(progress);
                progress = progress_before(&p->thinking, p->thinking.len);
            }
        } else {
            progress = in_thinking ? progress_before(&p->thinking, tl_detector_loop_start(p->thinking_det))
                                   : progress_before(&p->text, tl_detector_loop_start(p->text_det));
        }
        cut(p, detail, progress, in_thinking, render_notice("ai/prompts/thinking-loop-continuation.md", 0, *progress != 0), snap);
        return;
    }
    forward(p, ev);
}

static void pump_free(pump_t *p) {
    tl_detector_free(p->thinking_det);
    tl_detector_free(p->text_det);
    sb_free(&p->hdr.pending);
    sb_free(&p->calls.args);
    free(p->calls.streamed.key);
    free(p->calls.ended.key);
    sb_free(&p->thinking);
    sb_free(&p->text);
    free(p->detail);
    free(p->progress);
    free(p->notice);
    json_free(p->failed);
    json_free(p->summary);
}

/* ---------- caller cancel ---------- */

/* each attempt aborts on its own flag; this mirrors the caller's flag into it */
typedef struct {
    volatile sig_atomic_t *caller;
    volatile sig_atomic_t local;
    bool done;
    pthread_mutex_t mu;
    pthread_cond_t cv;
} relay_t;

static void *relay_main(void *arg) {
    relay_t *r = arg;
    pthread_mutex_lock(&r->mu);
    while (!r->done) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 20 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) ts.tv_sec++, ts.tv_nsec -= 1000000000L;
        pthread_cond_timedwait(&r->cv, &r->mu, &ts);
        if (*r->caller) r->local = 1;
    }
    pthread_mutex_unlock(&r->mu);
    return NULL;
}

/* ---------- the guard ---------- */

static json_t *run_attempt(pump_t *p, const ai_context_t *ctx, const ai_stream_opts_t *o, ai_loop_dispatch_fn dispatch) {
    p->thinking_det = tl_detector_new(p->semantic);
    p->text_det = tl_detector_new(p->semantic);
    /* a continuation is already the reminder: tripping again would only restart a long reasoning pass */
    p->use_hdr = p->header_runaway && !p->prior;
    p->use_calls = !str_eq(p->m->api, "cursor-agent");
    p->calls.index = -1;
    p->thinking_armed = true;
    p->text_armed = p->check_text;
    p->attempt_start = INT64_MIN;
    p->first_delta_at = -1;
    ai_stream_opts_t ao = *o;
    ao.cancel = p->cancel;
    json_t *r = dispatch(p->m, ctx, &ao, pump_cb, p);
    if (p->cut) {
        json_free(r);
        return NULL;
    }
    if (p->prior) fold_cut(r, p->prior);
    return r;
}

/* continuationContext: the cut request, continued: its progress as the model's own reply (plain text replays on every
 * provider), then the notice to act on it now. Shares the original messages (`msgs` is a container only). */
static json_t *continuation_messages(const ai_model_t *m, const ai_context_t *ctx, const pump_t *p, json_t **added) {
    int64_t now = now_ms();
    json_t *reply = NULL;
    if (*p->progress) {
        reply = json_obj();
        json_set_str(reply, "role", "assistant");
        json_t *content = json_arr(), *t = json_obj();
        json_set_str(t, "type", "text");
        json_set_str(t, "text", p->progress);
        json_push(content, t);
        json_set(reply, "content", content);
        json_set_str(reply, "api", m->api);
        json_set_str(reply, "provider", m->provider);
        json_set_str(reply, "model", m->id);
        json_set(reply, "usage", zero_usage());
        json_set_str(reply, "stopReason", "stop");
        json_set_int(reply, "timestamp", now);
    }
    json_t *notice = json_obj();
    json_set_str(notice, "role", "user");
    json_set_str(notice, "content", p->notice);
    json_set_str(notice, "attribution", "agent");
    json_set_int(notice, "timestamp", now);
    added[0] = reply;
    added[1] = notice;
    const json_t *orig = ctx->messages;
    size_t n = json_is_arr(orig) ? orig->u.arr.n : 0;
    json_t *msgs = xcalloc(1, sizeof *msgs);
    msgs->type = JSON_ARRAY;
    msgs->u.arr.items = xmalloc((n + 2) * sizeof(json_t *));
    if (n) memcpy(msgs->u.arr.items, orig->u.arr.items, n * sizeof(json_t *));
    if (reply) msgs->u.arr.items[n++] = reply;
    msgs->u.arr.items[n++] = notice;
    msgs->u.arr.n = msgs->u.arr.cap = n;
    return msgs;
}

static void emit_error(ai_event_cb cb, void *ud, const json_t *msg) {
    if (!cb) return;
    ai_event_t ev = {.type = AI_EV_ERROR, .content_index = -1, .partial = msg, .reason = "error"};
    cb(ud, &ev);
}

json_t *ai_loop_guard_stream(const ai_model_t *m, const ai_context_t *ctx, const ai_stream_opts_t *o, ai_event_cb cb,
                             void *ud, ai_loop_dispatch_fn dispatch) {
    int level = ai_loop_guard_level(m, o);
    if (!level) return dispatch(m, ctx, o, cb, ud);
    pthread_once(&g_once, rx_init);
    model_identity_t idn;
    model_identity_classify(m->provider, m->id, &idn);
    relay_t relay = {.caller = o->cancel};
    pthread_t th;
    bool threaded = false;
    if (o->cancel) {
        pthread_mutex_init(&relay.mu, NULL);
        pthread_cond_init(&relay.cv, NULL);
        threaded = pthread_create(&th, NULL, relay_main, &relay) == 0;
        if (!threaded) relay.caller = NULL;
    }
    volatile sig_atomic_t own = 0;
    volatile sig_atomic_t *flag = threaded ? &relay.local : &own;
    pump_t first = {.m = m, .semantic = level == 2, .check_text = o->loop_guard_check_text >= 0,
                    .header_runaway = o->loop_guard_tool_call_reminder >= 0 && str_eq(idn.cls, "gemini"), .cb = cb, .ud = ud,
                    .cancel = flag};
    json_t *r = run_attempt(&first, ctx, o, dispatch);
    if (!r) {
        prior_t prior = {.failed = first.failed};
        first.failed = NULL;
        if (first.in_thinking && *first.progress) {
            json_t *th_block = json_obj();
            json_set_str(th_block, "type", "thinking");
            json_set_str(th_block, "thinking", first.progress);
            if (first.summary) json_set(th_block, "summary", json_clone(first.summary));
            prior.reasoning = th_block;
        }
        if (o->cancel && *o->cancel) {
            emit_error(cb, ud, prior.failed);
            r = prior.failed;
            prior.failed = NULL;
        } else {
            LOGW("Loop guard cut the reply; continuing from the progress before it. model=%s provider=%s detail=%s", m->id,
                 m->provider, first.detail);
            json_t *added[2];
            json_t *msgs = continuation_messages(m, ctx, &first, added);
            ai_context_t cctx = *ctx;
            cctx.messages = msgs;
            *flag = 0;
            if (o->cancel && *o->cancel) *flag = 1;
            pump_t next = {.m = m, .semantic = first.semantic, .check_text = first.check_text,
                           .header_runaway = first.header_runaway, .cb = cb, .ud = ud, .prior = &prior, .cancel = flag};
            r = run_attempt(&next, &cctx, o, dispatch);
            if (!r) {
                LOGW("Loop detected again after continuing; failing the stream for retry. model=%s provider=%s detail=%s",
                     m->id, m->provider, next.detail);
                r = next.failed;
                next.failed = NULL;
                fold_cut(r, &prior);
                emit_error(cb, ud, r);
            }
            pump_free(&next);
            free(msgs->u.arr.items);
            free(msgs);
            json_free(added[0]);
            json_free(added[1]);
        }
        json_free(prior.failed);
        json_free(prior.reasoning);
    }
    pump_free(&first);
    if (threaded) {
        pthread_mutex_lock(&relay.mu);
        relay.done = true;
        pthread_cond_signal(&relay.cv);
        pthread_mutex_unlock(&relay.mu);
        pthread_join(th, NULL);
        pthread_cond_destroy(&relay.cv);
        pthread_mutex_destroy(&relay.mu);
    }
    return r;
}
