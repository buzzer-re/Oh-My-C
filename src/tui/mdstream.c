/* mdstream.c - see mdstream.h (omp packages/tui/src/text/markdown/stream.ts) */
#include "tui/mdstream.h"

#include <ctype.h>

#include "tui/latex.h"

static bool blank_ch(char c) { return c == ' ' || c == '\t'; }

/* `\s` of the character at `i`; *len: its bytes */
static bool js_space(const char *s, size_t n, size_t i, size_t *len) {
    uint32_t cp;
    *len = (size_t)utf8_decode(s + i, n - i, &cp);
    return cp == ' ' || (cp >= 9 && cp <= 13) || cp == 0xa0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200a) || cp == 0x2028 ||
           cp == 0x2029 || cp == 0x202f || cp == 0x205f || cp == 0x3000 || cp == 0xfeff;
}

static bool all_space(const char *s, size_t n) {
    size_t len;
    for (size_t i = 0; i < n; i += len)
        if (!js_space(s, n, i, &len)) return false;
    return true;
}

static size_t last_newline(const char *s, size_t n) { /* offset past the last `\n` of s[0..n), 0 without one */
    while (n && s[n - 1] != '\n') n--;
    return n;
}

/* ---------- fences ---------- */

typedef struct {
    char open; /* the open fence's character, 0: none */
    size_t open_len;
    int list_column; /* content column of the list item the lines are in */
} fence_state_t;

static int columns(const char *s, size_t n) {
    int cells = 0;
    for (size_t i = 0; i < n; i++) cells += s[i] == '\t' ? 4 - cells % 4 : 1;
    return cells;
}

/* past the quote markers `(?:[ \t]*>)*` */
static size_t skip_quotes(const char *l, size_t n) {
    size_t at = 0;
    for (size_t i = 0; i < n; i++) {
        if (l[i] == '>') at = i + 1;
        else if (!blank_ch(l[i])) break;
    }
    return at;
}

/* FENCE_LINE */
static bool fence_line(const char *l, size_t n, int *indent, char *ch, size_t *run, size_t *rest) {
    size_t q = skip_quotes(l, n), i = q;
    while (i < n && blank_ch(l[i])) i++;
    if (i >= n || (l[i] != '`' && l[i] != '~')) return false;
    size_t j = i;
    while (j < n && l[j] == l[i]) j++;
    if (j - i < 3 || memchr(l + j, '\r', n - j)) return false;
    *indent = columns(l + q, i - q);
    *ch = l[i];
    *run = j - i;
    *rest = j;
    return true;
}

/* LIST_ITEM: the column its content starts at, or -1 */
static int list_column(const char *l, size_t n) {
    size_t q = skip_quotes(l, n), i = q;
    while (i < n && blank_ch(l[i])) i++;
    size_t marker = i;
    if (i < n && (l[i] == '-' || l[i] == '*' || l[i] == '+')) {
        i++;
    } else {
        while (i < n && i - marker < 9 && isdigit((unsigned char)l[i])) i++;
        if (i == marker || i >= n || (l[i] != '.' && l[i] != ')')) return -1;
        i++;
    }
    size_t gap = i, len;
    while (i < n && blank_ch(l[i])) i++;
    if (i == gap || i >= n || js_space(l, n, i, &len)) return -1;
    return columns(l + q, marker - q) + (int)(gap - marker) + columns(l + gap, i - gap);
}

static void scan_fence_line(const char *l, size_t n, fence_state_t *st) {
    int indent;
    char ch;
    size_t run, rest;
    if (st->open) {
        if (fence_line(l, n, &indent, &ch, &run, &rest) && ch == st->open && run >= st->open_len &&
            all_space(l + rest, n - rest) && indent - st->list_column <= 3)
            st->open = 0;
        return;
    }
    if (all_space(l, n)) return;
    int col = list_column(l, n);
    if (col >= 0) {
        st->list_column = col;
    } else {
        size_t i = 0;
        while (i < n && blank_ch(l[i])) i++;
        if (columns(l, i) < st->list_column) st->list_column = 0;
    }
    if (!fence_line(l, n, &indent, &ch, &run, &rest) || indent - st->list_column > 3) return;
    if (ch == '`' && memchr(l + rest, '`', n - rest)) return;
    st->open = ch;
    st->open_len = run;
}

bool tui_md_in_open_fence(const char *s, size_t n) {
    fence_state_t st = {0};
    for (size_t at = 0;;) {
        const char *nl = memchr(s + at, '\n', n - at);
        size_t end = nl ? (size_t)(nl - s) : n;
        scan_fence_line(s + at, end - at, &st);
        if (!nl) return st.open != 0;
        at = end + 1;
    }
}

/* ---------- table rows ---------- */

/* an unescaped `|` (a table line needs no outer pipes) */
static bool has_pipe(const char *l, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (l[i] == '|' && (i == 0 || l[i - 1] != '\\')) return true;
    return false;
}

static bool only_quote_marks(const char *l, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (!blank_ch(l[i]) && l[i] != '>') return false;
    return true;
}

/* `[ \t]*:?-+:?[ \t]*` at *i */
static bool delimiter_cell(const char *l, size_t n, size_t *i) {
    size_t p = *i;
    while (p < n && blank_ch(l[p])) p++;
    if (p < n && l[p] == ':') p++;
    size_t dash = p;
    while (p < n && l[p] == '-') p++;
    if (p == dash) return false;
    if (p < n && l[p] == ':') p++;
    while (p < n && blank_ch(l[p])) p++;
    *i = p;
    return true;
}

/* DELIMITER_ROW */
static bool delimiter_row(const char *l, size_t n) {
    size_t i = 0;
    while (i < n && (blank_ch(l[i]) || l[i] == '>')) i++;
    int need = 2, cells = 0;
    if (i < n && l[i] == '|') {
        need = 1;
        i++;
    }
    while (delimiter_cell(l, n, &i)) {
        cells++;
        if (i >= n || l[i] != '|') break;
        i++;
    }
    while (i < n && blank_ch(l[i])) i++;
    return cells >= need && i == n;
}

size_t tui_md_hold_table_row(const char *s, size_t n) {
    size_t line_start = last_newline(s, n);
    if (line_start == 0 || line_start == n) return n;
    const char *tail = s + line_start;
    size_t tail_n = n - line_start;
    /* a line holding only indentation or quote markers so far may still become the next row */
    if (!has_pipe(tail, tail_n) && !only_quote_marks(tail, tail_n)) return n;
    /* a table needs a delimiter row, and only pipe lines between it and the partial one */
    bool delimiter = false, piped = false;
    for (size_t end = line_start - 1; end > 0;) {
        size_t start = last_newline(s, end);
        const char *l = s + start;
        size_t len = end - start;
        if (only_quote_marks(l, len) || !has_pipe(l, len)) break;
        if (piped && delimiter_row(l, len)) {
            delimiter = true;
            break;
        }
        piped = true;
        if (start == 0) break;
        end = start - 1;
    }
    return delimiter && !tui_md_in_open_fence(s, line_start) ? line_start : n;
}

/* ---------- open links and math ---------- */

/* after the last blank line */
static size_t last_block_start(const char *s, size_t n) {
    size_t past = last_newline(s, n);
    if (past < 2) return 0;
    size_t end = past - 1;
    while (end > 0) {
        size_t start = last_newline(s, end);
        if (start == 0) break;
        if (only_quote_marks(s + start, end - start)) return end + 1;
        end = start - 1;
    }
    return 0;
}

/* one past the matching `]` of the `[` at `open`, or 0 */
static size_t label_end(const char *s, size_t n, size_t open) {
    int depth = 0;
    for (size_t i = open; i < n; i++) {
        if (s[i] == '\\') i++;
        else if (s[i] == '[') depth++;
        else if (s[i] == ']' && --depth == 0) return i + 1;
    }
    return 0;
}

/* A link destination from `start` (after its `(`): 1 with its end, 0 with the parens open at the end of the text, -1 when
 * it is none. */
static int destination(const char *s, size_t n, size_t start, size_t *out) {
    size_t depth = 1, len;
    for (size_t i = start; i < n; i += len) {
        bool space = js_space(s, n, i, &len);
        if (space && i == start) return -1;
        if (s[i] == '\\') {
            len = 2;
        } else if (s[i] == '(') {
            depth++;
        } else if (s[i] == ')') {
            if (--depth == 0) {
                *out = i + 1;
                return 1;
            }
        } else if (space) {
            /* a title may follow; whatever it is, the destination is written */
            const char *close = memchr(s + i, ')', n - i);
            if (!close) return -1;
            *out = (size_t)(close - s) + 1;
            return 1;
        }
    }
    *out = depth;
    return 0;
}

typedef struct {
    size_t parens;      /* a link: how many `)` close it; 0: math */
    const char *opener; /* `$`, `$$` or `\(` */
    size_t body;        /* offset of the math body */
} open_span_t;

/* the span left open at the end of the block; none for open code spans and images */
static bool open_span(const char *s, size_t n, open_span_t *out) {
    for (size_t i = 0; i < n;) {
        char c = s[i], next = i + 1 < n ? s[i + 1] : 0;
        size_t end;
        if (c == '\\') {
            if (next == '(') {
                if (tui_math_closer_end(s, n, i, &end)) {
                    i = end;
                    continue;
                }
                *out = (open_span_t){0, "\\(", i + 2};
                return true;
            }
            i += 2;
        } else if (c == '`') {
            size_t run = 1;
            while (i + run < n && s[i + run] == '`') run++;
            size_t at = i + run;
            while (at + run <= n && memcmp(s + at, s + i, run) != 0) at++;
            if (at + run > n) return false;
            i = at + run;
        } else if (c == '$') {
            /* a closed pair is settled, math or not */
            if (tui_math_closer_end(s, n, i, &end)) {
                i = end;
                continue;
            }
            if (next == '$') {
                *out = (open_span_t){0, "$$", i + 2};
                return true;
            }
            size_t len;
            if (i + 1 < n && !js_space(s, n, i + 1, &len) && !isdigit((unsigned char)next)) {
                *out = (open_span_t){0, "$", i + 1};
                return true;
            }
            i++;
        } else if (c == '[') {
            end = label_end(s, n, i);
            if (!end) {
                i++;
                continue;
            }
            size_t v = 0;
            int dest = end < n && s[end] == '(' ? destination(s, n, end + 1, &v) : -1;
            if (dest == 0) {
                if (i > 0 && s[i - 1] == '!') return false;
                *out = (open_span_t){v, NULL, 0};
                return true;
            }
            i = dest == 1 ? v : end;
        } else {
            i++;
        }
    }
    return false;
}

char *tui_md_speculative(const char *s, size_t n, size_t *out_n) {
    size_t start = last_block_start(s, n);
    open_span_t open;
    if (!open_span(s + start, n - start, &open) || tui_md_in_open_fence(s, n)) return NULL;
    sb_t b = SB_INIT;
    sb_reserve(&b, n + 16);
    if (open.parens) {
        sb_appendn(&b, s, n);
        for (size_t i = 0; i < open.parens; i++) sb_putc(&b, ')');
        *out_n = b.len;
        return sb_detach(&b);
    }
    size_t body = start + open.body, end = n;
    if (strcmp(open.opener, "$$") == 0 && n > body && s[n - 1] == '$') {
        sb_appendn(&b, s, n);
        sb_putc(&b, '$');
    } else {
        /* a dangling partial command, then dangling `^` and `_` */
        size_t cmd = end;
        while (cmd > body && isalpha((unsigned char)s[cmd - 1])) cmd--;
        if (cmd > body && s[cmd - 1] == '\\') end = cmd - 1;
        while (end > body && (s[end - 1] == '^' || s[end - 1] == '_')) end--;
        if (all_space(s + body, end - body)) {
            sb_free(&b);
            return NULL;
        }
        size_t braces = 0;
        for (size_t i = body; i < end; i++) {
            if (s[i] == '\\') i++;
            else if (s[i] == '{') braces++;
            else if (s[i] == '}' && braces) braces--;
        }
        sb_appendn(&b, s, end);
        while (braces--) sb_putc(&b, '}');
        sb_append(&b, strcmp(open.opener, "\\(") == 0 ? "\\)" : open.opener);
    }
    /* a closer the grammar would not pair as math (`$$ so on`) would only show as a stray `$$` */
    size_t mb, ml, me;
    if (!tui_math_span_at(b.s, b.len, body - strlen(open.opener), 0, b.len, &mb, &ml, &me)) {
        sb_free(&b);
        return NULL;
    }
    *out_n = b.len;
    return sb_detach(&b);
}
