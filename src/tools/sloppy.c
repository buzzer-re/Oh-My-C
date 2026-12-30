/* sloppy.c - "sloppy" edit mode, payload side: `@@:open path` sections of `@@:find` anchors, each followed by
 * `@@:rep` / `@@:repn` (replace one / every match) or `@@:before` / `@@:after` (insert beside the anchor), with
 * backslash-escaped control rows; update-only foreign patches; payloads written as prose.
 * Port of omp crates/edit/src/modes/sloppy/parse.rs + update_patch.rs (v19.7.0); the matcher and applier are in
 * sloppy_apply.c. */
#define _GNU_SOURCE
#include "sloppy_int.h"

#include "text/regex.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdatomic.h>

#define OPERATIONS                                                                                                     \
    "Use @@:find and literal old text, then @@:rep, @@:repn, @@:before or @@:after and literal new text."

/* ======================================================================================
 * errors, operations
 * ====================================================================================== */

serr_t sl_err(const char *kind, char *msg_owned) { return (serr_t){kind, msg_owned}; }

serr_t sl_errf(const char *kind, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    sb_t b = SB_INIT;
    sb_vappendf(&b, fmt, ap);
    va_end(ap);
    return sl_err(kind, sb_detach(&b));
}

void sl_err_free(serr_t *e) {
    free(e->msg);
    e->msg = NULL;
}

serr_t sl_remessage(serr_t e, char *msg_owned) {
    const char *kind = str_eq(e.kind, SL_K_NOCHANGE) ? SL_K_NOCHANGE : SL_K_MATCH;
    free(e.msg);
    return sl_err(kind, msg_owned);
}

void sl_op_free(sop_t *o) {
    free(o->pattern);
    free(o->text);
}

void sl_ops_free(sops_t *v) {
    for (size_t i = 0; i < v->n; i++) sl_op_free(&v->v[i]);
    vec_free(v);
}

/* ======================================================================================
 * string helpers (Rust str semantics)
 * ====================================================================================== */

bool sl_ws(uint32_t c) {
    return c == ' ' || (c >= 9 && c <= 13) || c == 0x85 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) ||
           c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

size_t sl_lead_ws(const char *s, size_t len) {
    size_t i = 0;
    while (i < len) {
        uint32_t cp;
        int k = utf8_decode(s + i, len - i, &cp);
        if (!sl_ws(cp)) break;
        i += (size_t)k;
    }
    return i;
}

/* start of the code point that ends at `end` */
static size_t cp_back(const char *s, size_t end) {
    size_t i = end - 1;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80 && end - i < 4) i--;
    return i;
}

size_t sl_trail_ws(const char *s, size_t len) {
    size_t e = len;
    while (e > 0) {
        size_t b = cp_back(s, e);
        uint32_t cp;
        utf8_decode(s + b, e - b, &cp);
        if (!sl_ws(cp)) break;
        e = b;
    }
    return len - e;
}

char *sl_trimn(const char *s, size_t len) {
    size_t a = sl_lead_ws(s, len);
    size_t t = sl_trail_ws(s + a, len - a);
    return xstrndup(s + a, len - a - t);
}

bool sl_blankn(const char *s, size_t len) { return sl_lead_ws(s, len) == len; }
bool sl_blank(const char *s) { return sl_blankn(s, strlen(s)); }

size_t sl_cp_len(const char *s) {
    if (!*s) return 1;
    uint32_t cp;
    return (size_t)utf8_decode(s, strlen(s), &cp);
}

strvec_t sl_split(const char *s) { return str_split(s, "\n"); }

/* str::lines over s[0..len): `\n` ends a line, a `\r` right before it is dropped, a bare final `\r` stays */
static void lines_n(const char *s, size_t len, strvec_t *out) {
    size_t i = 0;
    while (i < len) {
        const char *nl = memchr(s + i, '\n', len - i);
        size_t l = nl ? (size_t)(nl - (s + i)) : len - i;
        size_t l2 = nl && l && s[i + l - 1] == '\r' ? l - 1 : l;
        strvec_push_own(out, xstrndup(s + i, l2));
        i += l + (nl ? 1 : 0);
    }
}

strvec_t sl_lines(const char *s) {
    strvec_t v = {0};
    lines_n(s, strlen(s), &v);
    return v;
}

bool sl_alpha(uint32_t cp) {
    if (cp < 0x80) return isalpha((int)cp);
    return rx_unicode_is(cp, RX_UC_LETTER);
}

bool sl_alnum(uint32_t cp) {
    if (cp < 0x80) return isalnum((int)cp);
    return rx_unicode_is(cp, RX_UC_LETTER | RX_UC_DIGIT);
}

bool sl_ident_char(uint32_t cp) { return sl_alnum(cp) || cp == '_' || cp == '$'; }

/* ======================================================================================
 * rows and headers
 * ====================================================================================== */

typedef struct {
    const char *p;
    size_t n;
} span_t;

static bool span_eq(span_t s, const char *lit) { return s.n == strlen(lit) && !memcmp(s.p, lit, s.n); }
static bool span_starts(span_t s, const char *lit) {
    size_t l = strlen(lit);
    return s.n >= l && !memcmp(s.p, lit, l);
}

typedef enum { H_NONE, H_FILE, H_REPLACE, H_FIND, H_INSERT } hkind_t;

typedef struct {
    hkind_t kind;
    bool all;      /* H_REPLACE: @@:repn */
    sl_rw_t at;    /* H_INSERT */
    span_t path;   /* H_FILE: trimmed */
} header_t;

static header_t header_of(span_t line) {
    header_t h = {H_NONE, false, SL_REPLACE, {NULL, 0}};
    if (!span_starts(line, "@@:")) return h;
    span_t verb = {line.p + 3, line.n - 3};
    if (span_eq(verb, "find")) h.kind = H_FIND;
    else if (span_eq(verb, "rep")) h.kind = H_REPLACE;
    else if (span_eq(verb, "repn")) h.kind = H_REPLACE, h.all = true;
    else if (span_eq(verb, "before")) h.kind = H_INSERT, h.at = SL_BEFORE;
    else if (span_eq(verb, "after")) h.kind = H_INSERT, h.at = SL_AFTER;
    else if (span_eq(verb, "open")) h.kind = H_FILE, h.path = (span_t){verb.p + 4, 0};
    else if (span_starts(verb, "open ")) {
        const char *r = verb.p + 5;
        size_t rl = verb.n - 5;
        size_t a = sl_lead_ws(r, rl);
        size_t t = sl_trail_ws(r + a, rl - a);
        h.kind = H_FILE;
        h.path = (span_t){r + a, rl - a - t};
    }
    return h;
}

static bool is_header(span_t line) { return header_of(line).kind != H_NONE; }

static bool ascii_ws_byte(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

/* `*** End Patch`, any case, words split on ASCII whitespace: the apply_patch closer Codex-trained models append */
static bool end_patch(span_t line) {
    if (!span_starts(line, "***")) return false;
    const char *s = line.p + 3, *e = line.p + line.n;
    if (s >= e || (*s != ' ' && *s != '\t')) return false;
    const char *words[2] = {"end", "patch"};
    for (int w = 0; w < 3; w++) {
        while (s < e && ascii_ws_byte(*s)) s++;
        const char *ws = s;
        while (s < e && !ascii_ws_byte(*s)) s++;
        if (w == 2) return ws == s;
        if ((size_t)(s - ws) != strlen(words[w]) || strncasecmp(ws, words[w], (size_t)(s - ws))) return false;
    }
    return false;
}

/* a column-zero `@@:` row that names no header (`@@:mv`, `@@:replace`, a bare `@@:`): a malformed directive */
static bool stray_directive(span_t line) {
    if (is_header(line) || !span_starts(line, "@@:")) return false;
    span_t rest = {line.p + 3, line.n - 3};
    return sl_blankn(rest.p, rest.n) || (rest.n && isalpha((unsigned char)rest.p[0]));
}

/* a row a body must escape to hold it as text */
static bool control_row(span_t line) { return is_header(line) || stray_directive(line) || end_patch(line); }

static span_t trim_backslashes(span_t s) {
    while (s.n && s.p[0] == '\\') s.p++, s.n--;
    return s;
}

/* A header as the model is shown it (pi-ai's tool-markup defuse puts a zero-width space after the `@@` of `@@:open`,
 * `@@:find`, `@@:rep`, `@@:repn`, `@@:before` and `@@:after`). A header the model copied from a file or page arrives this
 * way, so it is never a header here: it is text. */
#define ZWSP "\xe2\x80\x8b"
#define DEFUSED_HEADER "@@" ZWSP

/* what follows an `@@` (and any zero-width spaces after it) is the defuse's `:(?:open|find|repn?|before|after)\b`, with
 * ASCII word characters as in JavaScript */
static bool opens_header(const char *p, const char *e) {
    while ((size_t)(e - p) >= 3 && !memcmp(p, ZWSP, 3)) p += 3;
    if (p >= e || *p != ':') return false;
    p++;
    const char *w = p;
    while (p < e && (isalnum((unsigned char)*p) || *p == '_')) p++;
    span_t word = {w, (size_t)(p - w)};
    return span_eq(word, "open") || span_eq(word, "find") || span_eq(word, "rep") || span_eq(word, "repn") ||
           span_eq(word, "before") || span_eq(word, "after");
}

/* `row` with one zero-width space taken out of each defused header (`restore`), giving back the text the model copied,
 * or put into it (the inverse, for payload text holding one literally) */
static void shift_defused_headers(sb_t *out, span_t row, bool restore) {
    const char *p = row.p, *e = row.p + row.n;
    for (;;) {
        const char *at = memmem(p, (size_t)(e - p), DEFUSED_HEADER, 5);
        if (!at) break;
        const char *after = at + 5;
        sb_appendn(out, p, (size_t)(at + 2 - p));
        bool defused = opens_header(after, e);
        if (!defused || !restore) sb_append(out, ZWSP);
        if (defused && !restore) sb_append(out, ZWSP);
        p = after;
    }
    sb_appendn(out, p, (size_t)(e - p));
}

char *sl_defuse_row_start_headers(const char *text) {
    sb_t out = SB_INIT;
    const char *p = text;
    for (;;) {
        const char *nl = strchr(p, '\n');
        size_t l = nl ? (size_t)(nl - p) : strlen(p);
        span_t body = trim_backslashes((span_t){p, l});
        if (span_starts(body, "@@") && opens_header(body.p + 2, body.p + body.n)) {
            sb_appendn(&out, p, (size_t)(body.p - p));
            sb_append(&out, DEFUSED_HEADER);
            sb_appendn(&out, body.p + 2, body.n - 2);
        } else {
            sb_appendn(&out, p, l);
        }
        if (!nl) break;
        sb_putc(&out, '\n');
        p = nl + 1;
    }
    return sb_detach(&out);
}

/* one backslash quotes a control row, leaving every other backslash literal; a defused header is restored */
static void append_decoded_row(sb_t *out, span_t row) {
    if (row.n && row.p[0] == '\\') {
        span_t rest = {row.p + 1, row.n - 1};
        if (control_row(trim_backslashes(rest))) row = rest;
    }
    shift_defused_headers(out, row, true);
}

static void emit_rows(sb_t *out, const char *text) {
    const char *p = text;
    for (;;) {
        const char *nl = strchr(p, '\n');
        size_t l = nl ? (size_t)(nl - p) : strlen(p);
        if (control_row(trim_backslashes((span_t){p, l}))) sb_putc(out, '\\');
        shift_defused_headers(out, (span_t){p, l}, false);
        sb_putc(out, '\n');
        if (!nl) break;
        p = nl + 1;
    }
}

/* the last whitespace-separated word is `all` (any ASCII case) */
static bool all_suffix(const char *p, size_t n) {
    size_t e = n - sl_trail_ws(p, n), s = e;
    while (s > 0) {
        size_t b = cp_back(p, s);
        uint32_t cp;
        utf8_decode(p + b, s - b, &cp);
        if (sl_ws(cp)) break;
        s = b;
    }
    return e - s == 3 && !strncasecmp(p + s, "all", 3);
}

/* the file a header names (owned), or NULL with *err */
static char *file_path(span_t raw, serr_t *err) {
    if (raw.n && raw.p[0] == '"') {
        char *q = xstrndup(raw.p, raw.n);
        json_t *j = json_parse_str(q);
        free(q);
        char *path = json_is_str(j) && *json_sv(j) ? xstrdup(json_sv(j)) : NULL;
        json_free(j);
        if (!path) *err = sl_err(SL_K_PARSE, xstrdup("Expected a nonempty JSON-quoted file path."));
        return path;
    }
    if (!raw.n) {
        *err = sl_err(SL_K_PARSE, xstrdup("Missing file target: use @@:open relative/path.ts."));
        return NULL;
    }
    if (all_suffix(raw.p, raw.n)) {
        *err = sl_err(SL_K_PARSE, xstrdup("The file header does not take an all flag. Use @@:repn for all matches, or "
                                          "JSON-quote a literal path ending in all."));
        return NULL;
    }
    return xstrndup(raw.p, raw.n);
}

/* ======================================================================================
 * cursor: the unconsumed suffix of the payload
 * ====================================================================================== */

typedef struct {
    const char *p; /* rest, NUL-terminated */
} cursor_t;

static bool cur_pop(cursor_t *c, span_t *line) {
    if (!*c->p) return false;
    const char *nl = strchr(c->p, '\n');
    if (nl) {
        size_t l = (size_t)(nl - c->p);
        if (l && c->p[l - 1] == '\r') l--;
        *line = (span_t){c->p, l};
        c->p = nl + 1;
    } else {
        *line = (span_t){c->p, strlen(c->p)};
        c->p += line->n;
    }
    return true;
}

static bool cur_peek(cursor_t c, span_t *line) { return cur_pop(&c, line); }

typedef enum { PASS_FINAL, PASS_INLINE } pass_t;

/* the rows up to the next header (in prose, `*** End Patch` closes them too) */
static span_t take_rows(cursor_t *c, pass_t pass) {
    const char *start = c->p;
    cursor_t next = *c;
    span_t line;
    while (cur_pop(&next, &line)) {
        if (is_header(line) || (pass == PASS_INLINE && end_patch(line))) break;
        *c = next;
    }
    return (span_t){start, (size_t)(c->p - start)};
}

/* the first malformed directive row of `body`, or false */
static bool stray_row(span_t body, char **row) {
    strvec_t rows = {0};
    lines_n(body.p, body.n, &rows);
    bool found = false;
    for (size_t i = 0; i < rows.n && !found; i++)
        if (stray_directive((span_t){rows.v[i], strlen(rows.v[i])})) {
            *row = xstrdup(rows.v[i]);
            found = true;
        }
    strvec_free(&rows);
    return found;
}

/* the rows of a body as text: decoded, joined by `\n`, the final delimiter dropped (owned) */
static char *raw_text(span_t rows) {
    strvec_t v = {0};
    lines_n(rows.p, rows.n, &v);
    sb_t b = SB_INIT;
    for (size_t i = 0; i < v.n; i++) {
        if (i) sb_putc(&b, '\n');
        append_decoded_row(&b, (span_t){v.v[i], strlen(v.v[i])});
    }
    strvec_free(&v);
    return sb_detach(&b);
}

static bool blank_row(const char *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (!isspace((unsigned char)p[i])) return false;
    return true;
}

/* replacement rows `added` less the blank rows ending them beyond those ending the decoded Find `find`: the model's
 * spacing before the next header or the end, not new text. One row stays (a lone blank row replaces with a blank
 * line), and all of them stay when they are the replacement's only change from its Find (omp 2fc74087e9) */
static span_t unspaced(const char *find, span_t added) {
    strvec_t v = {0};
    lines_n(added.p, added.n, &v);
    size_t rows = v.n, tail = 0;
    while (tail < rows && blank_row(v.v[rows - 1 - tail], strlen(v.v[rows - 1 - tail]))) tail++;
    strvec_free(&v);
    size_t find_tail = 0;
    for (const char *end = find + strlen(find);;) {
        const char *seg = end;
        while (seg > find && seg[-1] != '\n') seg--;
        if (!blank_row(seg, (size_t)(end - seg))) break;
        find_tail++;
        if (seg == find) break;
        end = seg - 1;
    }
    size_t spacing = tail > find_tail ? tail - find_tail : 0;
    if (rows && spacing > rows - 1) spacing = rows - 1;
    if (!spacing) return added;
    size_t end = 0;
    for (size_t r = 0; r < rows - spacing; r++) {
        const char *nl = memchr(added.p + end, '\n', added.n - end);
        end = nl ? (size_t)(nl - added.p) + 1 : added.n;
    }
    span_t kept = {added.p, end};
    char *text = raw_text(kept);
    bool same = str_eq(text, find);
    free(text);
    return same ? added : kept;
}

static sop_t body_op(span_t anchor, span_t added, header_t action) {
    sop_t o = {raw_text(anchor), NULL, SL_REPLACE, false, false};
    if (action.kind == H_REPLACE) {
        added = unspaced(o.pattern, added);
        o.text = raw_text(added);
        o.all = action.all;
        o.del = added.n == 0;
    } else {
        strvec_t v = {0};
        lines_n(added.p, added.n, &v);
        sb_t b = SB_INIT;
        for (size_t i = 0; i < v.n; i++) {
            append_decoded_row(&b, (span_t){v.v[i], strlen(v.v[i])});
            sb_putc(&b, '\n');
        }
        strvec_free(&v);
        o.text = sb_detach(&b);
        o.rw = action.at;
    }
    return o;
}

static serr_t problem(const char *path, size_t number, char *why_owned) {
    serr_t e = sl_errf(SL_K_PARSE, "%s, operation %zu: %s", path, number, why_owned);
    free(why_owned);
    return e;
}

static char *stray_message(const char *row) {
    char *q = pe_dbg_str(row);
    char *m = xasprintf("Unknown header row %s. Headers are @@:open, @@:find, @@:rep, @@:repn, @@:before and @@:after; "
                        "to keep the row as file text, prefix it with \\.",
                        q);
    free(q);
    return m;
}

/* one file's complete operations, up to (not including) the next file header; `ops` may be NULL (validate only).
 * *body: the consumed span */
static bool operations(cursor_t *rows, const char *path, pass_t pass, sops_t *ops, span_t *body, serr_t *err) {
    const char *start = rows->p, *complete = start;
    size_t number = 0;
    span_t line;
    while (cur_peek(*rows, &line)) {
        header_t kind = header_of(line);
        if (kind.kind == H_FILE || (kind.kind == H_NONE && pass == PASS_INLINE)) break;
        cur_pop(rows, &line);
        number++;
        if (kind.kind != H_FIND) {
            char *q = xstrndup(line.p, line.n), *dq = pe_dbg_str(q);
            *err = problem(path, number, xasprintf("Unexpected row %s. " OPERATIONS, dq));
            free(dq);
            free(q);
            return false;
        }
        span_t anchor = take_rows(rows, PASS_FINAL);
        char *row = NULL;
        if (stray_row(anchor, &row)) {
            *err = problem(path, number, stray_message(row));
            free(row);
            return false;
        }
        span_t next;
        header_t action = cur_peek(*rows, &next) ? header_of(next) : (header_t){H_NONE, false, SL_REPLACE, {NULL, 0}};
        if (action.kind != H_REPLACE && action.kind != H_INSERT) {
            *err = problem(path, number, xstrdup(OPERATIONS));
            return false;
        }
        if (!anchor.n) {
            *err = problem(path, number, xstrdup("@@:find needs at least one raw anchor row."));
            return false;
        }
        cur_pop(rows, &next);
        span_t added = take_rows(rows, pass);
        if (stray_row(added, &row)) {
            *err = problem(path, number, stray_message(row));
            free(row);
            return false;
        }
        if (action.kind == H_INSERT && !added.n) {
            *err = problem(path, number, xstrdup("An insertion needs at least one raw row of new text."));
            return false;
        }
        if (ops) vec_push(ops, body_op(anchor, added, action));
        complete = rows->p;
    }
    *body = (span_t){start, (size_t)(complete - start)};
    return true;
}

static cursor_t preamble(const char *input) {
    cursor_t c = {input};
    cursor_t next = c;
    span_t line;
    while (cur_pop(&next, &line) && sl_blankn(line.p, line.n)) c = next;
    return c;
}

typedef struct {
    char *path;
    span_t body;
} rawsec_t;
typedef VEC(rawsec_t) rawsecs_t;

static void rawsecs_free(rawsecs_t *v) {
    for (size_t i = 0; i < v->n; i++) free(v->v[i].path);
    vec_free(v);
}

/* every file section from the cursor on, each validated */
static bool sections(cursor_t *rows, pass_t pass, rawsecs_t *out, serr_t *err) {
    span_t line;
    header_t h;
    while (cur_peek(*rows, &line) && (h = header_of(line)).kind == H_FILE) {
        char *path = file_path(h.path, err);
        if (!path) return false;
        cur_pop(rows, &line);
        span_t body;
        if (!operations(rows, path, pass, NULL, &body, err)) {
            free(path);
            return false;
        }
        if (!body.n) {
            *err = sl_errf(SL_K_PARSE, "%s has no complete operation. " OPERATIONS, path);
            free(path);
            return false;
        }
        if (out) vec_push(out, ((rawsec_t){path, body}));
        else free(path);
    }
    return true;
}

/* all_sections: every file target, operations of a repeated path coalesced in order */
static bool all_sections(const char *input, sloppy_sections_t *out, serr_t *err) {
    memset(out, 0, sizeof *out);
    rawsecs_t raw = {0};
    cursor_t c = preamble(input);
    if (!sections(&c, PASS_FINAL, &raw, err)) {
        rawsecs_free(&raw);
        return false;
    }
    for (size_t i = 0; i < raw.n; i++) {
        size_t slot = out->n;
        for (size_t k = 0; k < out->n; k++)
            if (!strcmp(out->v[k].path, raw.v[i].path)) slot = k;
        if (slot == out->n) {
            sloppy_section_t s = {xstrdup(raw.v[i].path), xstrdup("")};
            vec_push(out, s);
        }
        char *joined = xasprintf("%s%.*s", out->v[slot].body, (int)raw.v[i].body.n, raw.v[i].body.p);
        free(out->v[slot].body);
        out->v[slot].body = joined;
    }
    rawsecs_free(&raw);
    return true;
}

bool sloppy_split_sections(const char *input, sloppy_sections_t *out, char **err) {
    serr_t e = {0};
    if (!all_sections(input, out, &e)) {
        *err = e.msg;
        return false;
    }
    return true;
}

void sloppy_sections_free(sloppy_sections_t *s) {
    for (size_t i = 0; i < s->n; i++) {
        free(s->v[i].path);
        free(s->v[i].body);
    }
    vec_free(s);
}

/* the paths an unparsable payload declares, for inspection */
static void declared_paths(const char *input, strvec_t *paths) {
    cursor_t c = preamble(input);
    span_t line;
    if (!cur_peek(c, &line) || header_of(line).kind != H_FILE) return;
    while (cur_pop(&c, &line)) {
        header_t h = header_of(line);
        if (h.kind != H_FILE) continue;
        serr_t e = {0};
        char *p = file_path(h.path, &e);
        sl_err_free(&e);
        if (p && !strvec_contains(paths, p)) strvec_push(paths, p);
        free(p);
    }
}

bool sl_parse_ops(const char *input, const char *path, sops_t *out, serr_t *err) {
    memset(out, 0, sizeof *out);
    cursor_t rows = preamble(input);
    span_t line;
    header_t h;
    if (cur_peek(rows, &line) && (h = header_of(line)).kind == H_FILE) {
        char *p = file_path(h.path, err);
        if (!p) return false;
        free(p);
        cur_pop(&rows, &line);
    }
    span_t body;
    if (!operations(&rows, path, PASS_FINAL, out, &body, err)) {
        sl_ops_free(out);
        return false;
    }
    if (*rows.p) {
        sl_ops_free(out);
        *err = sl_err(SL_K_PARSE, xstrdup("Expected operations for a single file."));
        return false;
    }
    if (!out->n) {
        *err = sl_err(SL_K_PARSE, xstrdup(OPERATIONS));
        return false;
    }
    return true;
}

/* a header's path as written back: JSON-quoted when whitespace, a quote, a line break or an `all` suffix would
 * change how it reads (owned) */
static char *header_path(const char *path) {
    size_t n = strlen(path);
    bool quote = sl_lead_ws(path, n) || sl_trail_ws(path, n) || path[0] == '"' || strpbrk(path, "\n\r") ||
                 all_suffix(path, n);
    return quote ? json_quote(path) : xstrdup(path);
}

char *sl_operation_payload(const sop_t *op, const char *path, bool all, const char *pattern) {
    char *hp = header_path(path);
    sb_t b = SB_INIT;
    sb_appendf(&b, "@@:open %s\n@@:find\n", hp);
    free(hp);
    emit_rows(&b, pattern ? pattern : op->pattern);
    if (op->rw == SL_REPLACE) {
        sb_append(&b, all ? "@@:repn\n" : "@@:rep\n");
        if (!op->del) emit_rows(&b, op->text);
    } else {
        sb_append(&b, op->rw == SL_BEFORE ? "@@:before\n" : "@@:after\n");
        size_t tl = strlen(op->text);
        char *t = xstrndup(op->text, tl && op->text[tl - 1] == '\n' ? tl - 1 : tl);
        emit_rows(&b, t);
        free(t);
    }
    return sb_detach(&b);
}

/* ======================================================================================
 * update-only foreign patches (update_patch.rs)
 * A foreign update hunk must not pass through sloppy's matching or Codex's first-match placement: the whole
 * argument parses first, then each hunk is placed exactly once against the original file.
 * ====================================================================================== */

#define UP_END "*** End Patch"
#define UP_UPDATE "*** Update File: "

void sloppy_updates_free(sloppy_updates_t *u) {
    for (size_t i = 0; i < u->n; i++) {
        free(u->v[i].path);
        strvec_free(&u->v[i].rows);
    }
    vec_free(u);
}

static bool row_change(const char *r) { return r[0] == ' ' || r[0] == '-' || r[0] == '+'; }

int sloppy_update_parse(const char *input, sloppy_updates_t *out, char **err) {
    memset(out, 0, sizeof *out);
    *err = NULL;
    strvec_t lines = sl_lines(input);
    size_t i = 0;
    while (i < lines.n && sl_blank(lines.v[i])) i++;
    /* a `*** Begin Patch` payload must close with `*** End Patch`; a bare one may also end at EOF */
    bool wrapped = i < lines.n && !strcmp(lines.v[i], "*** Begin Patch");
    if (wrapped) i++;
    int rc = -1;
    /* dispatch on the first section's shape only: a later `@@` in a Find or Insert body is not a patch opener */
    if (i >= lines.n) goto done;
    if (str_starts(lines.v[i], "*** Add File:") || str_starts(lines.v[i], "*** Delete File:")) {
        *err = xstrdup("Sloppy patches only support Update File hunks.");
        rc = 1;
        goto done;
    }
    if (!str_starts(lines.v[i], "*** Update File:")) goto done;
    size_t b = i + 1;
    while (b < lines.n && sl_blank(lines.v[b])) b++;
    if (b >= lines.n) goto done;
    if (str_starts(lines.v[b], "*** Move to:")) {
        *err = xstrdup("Sloppy patches cannot move files.");
        rc = 1;
        goto done;
    }
    if (!str_starts(lines.v[b], "@@")) goto done;
    rc = 1;
    for (;;) {
        if (i >= lines.n && !wrapped) {
            rc = 0;
            break;
        }
        const char *header = i < lines.n ? lines.v[i++] : NULL;
        if (header && !strcmp(header, UP_END)) {
            bool rest_blank = true;
            for (size_t k = i; k < lines.n && rest_blank; k++) rest_blank = sl_blank(lines.v[k]);
            if (rest_blank) {
                rc = 0;
                break;
            }
            i = lines.n; /* `all` consumed the rest */
        }
        const char *path = header && str_starts(header, UP_UPDATE) ? header + strlen(UP_UPDATE) : NULL;
        if (path) {
            char *t = sl_trimn(path, strlen(path));
            if (!*path || strcmp(t, path)) path = NULL;
            free(t);
        }
        if (!path) {
            *err = xstrdup("Expected an explicit *** Update File: path or a final *** End Patch.");
            break;
        }
        sloppy_update_t u = {xstrdup(path), {0}};
        bool bad = false;
        while (i < lines.n && !strcmp(lines.v[i], "@@")) {
            strvec_push(&u.rows, "@@");
            i++;
            bool has_old = false, has_change = false;
            while (i < lines.n && row_change(lines.v[i])) {
                has_old |= lines.v[i][0] != '+';
                has_change |= lines.v[i][0] != ' ';
                strvec_push(&u.rows, lines.v[i++]);
            }
            if (!has_old || !has_change) {
                *err = xasprintf("Each @@ hunk in %s needs old or context lines and a change.", path);
                bad = true;
                break;
            }
        }
        if (!bad && !u.rows.n) {
            *err = xasprintf("Expected a complete @@ hunk in %s.", path);
            bad = true;
        }
        vec_push(out, u);
        if (bad) break;
    }
done:
    strvec_free(&lines);
    if (rc != 0) sloppy_updates_free(out);
    return rc;
}

char *sloppy_update_apply(const sloppy_update_t *u, const char *text, char **err) {
    *err = NULL;
    /* text.split_terminator('\n') */
    strvec_t lines = {0};
    for (const char *p = text; *p;) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        strvec_push_own(&lines, xstrndup(p, len));
        p += len + (nl ? 1 : 0);
    }
    sb_t after = SB_INIT;
    size_t cursor = 0;
    for (size_t h = 1; h < u->rows.n && !*err;) {
        size_t e = h;
        while (e < u->rows.n && strcmp(u->rows.v[e], "@@")) e++;
        strvec_t old = {0};
        for (size_t k = h; k < e; k++)
            if (u->rows.v[k][0] != '+') strvec_push(&old, u->rows.v[k] + 1);
        size_t found = SIZE_MAX, hits = 0;
        for (size_t start = 0; old.n && start + old.n <= lines.n && hits < 2; start++) {
            bool eq = true;
            for (size_t k = 0; k < old.n && eq; k++) eq = !strcmp(lines.v[start + k], old.v[k]);
            if (eq && hits++ == 0) found = start;
        }
        if (!hits) *err = xasprintf("Failed to find exact hunk lines in %s.", u->path);
        else if (hits > 1) *err = xasprintf("Ambiguous hunk in %s: provide more context lines.", u->path);
        else if (found < cursor) *err = xasprintf("Overlapping or out-of-order hunks in %s.", u->path);
        else {
            for (size_t k = cursor; k < found; k++) sb_appendf(&after, "%s\n", lines.v[k]);
            for (size_t k = h; k < e; k++)
                if (u->rows.v[k][0] != '-') sb_appendf(&after, "%s\n", u->rows.v[k] + 1);
            cursor = found + old.n;
        }
        strvec_free(&old);
        h = e + 1;
    }
    char *r = NULL;
    if (!*err) {
        for (size_t k = cursor; k < lines.n; k++) sb_appendf(&after, "%s\n", lines.v[k]);
        size_t tl = strlen(text);
        if (!(tl && text[tl - 1] == '\n') && after.len) sb_truncate(&after, after.len - 1);
        if (!strcmp(sb_cstr(&after), text)) *err = xasprintf("Patch makes no change in %s.", u->path);
        else r = xstrdup(sb_cstr(&after));
    }
    sb_free(&after);
    strvec_free(&lines);
    return r;
}

/* mod.rs inspect: an update patch's targets, else every declared section, else the declared paths */
void sloppy_inspect_paths(const char *input, strvec_t *paths) {
    sloppy_updates_t ups;
    char *err = NULL;
    int rc = sloppy_update_parse(input, &ups, &err);
    free(err);
    if (rc == 0) {
        for (size_t i = 0; i < ups.n; i++) strvec_push(paths, ups.v[i].path);
        sloppy_updates_free(&ups);
        return;
    }
    if (rc == 1) { /* a partially streamed payload may already name more than one file; ` *** Update File:` is context */
        strvec_t lines = sl_lines(input);
        for (size_t i = 0; i < lines.n; i++)
            if (str_starts(lines.v[i], UP_UPDATE) && lines.v[i][strlen(UP_UPDATE)])
                strvec_push(paths, lines.v[i] + strlen(UP_UPDATE));
        strvec_free(&lines);
        return;
    }
    sloppy_sections_t secs;
    serr_t e = {0};
    if (all_sections(input, &secs, &e)) {
        for (size_t i = 0; i < secs.n; i++) strvec_push(paths, secs.v[i].path);
        sloppy_sections_free(&secs);
    } else {
        sl_err_free(&e);
        declared_paths(input, paths);
    }
}

void sloppy_written_text(const char *input, void (*add)(void *ud, const char *path, const char *text), void *ud) {
    sloppy_updates_t ups;
    char *err = NULL;
    int rc = sloppy_update_parse(input, &ups, &err);
    free(err);
    if (rc == 0) {
        for (size_t i = 0; i < ups.n; i++)
            for (size_t k = 0; k < ups.v[i].rows.n; k++)
                if (ups.v[i].rows.v[k][0] == '+') add(ud, ups.v[i].path, ups.v[i].rows.v[k] + 1);
        sloppy_updates_free(&ups);
    }
    if (rc >= 0) return;
    cursor_t c = preamble(input);
    span_t line;
    char *path = NULL;
    while (cur_pop(&c, &line)) {
        header_t h = header_of(line);
        if (h.kind == H_FILE) {
            serr_t e = {0};
            free(path);
            path = file_path(h.path, &e);
            sl_err_free(&e);
        } else if (path && (h.kind == H_REPLACE || h.kind == H_INSERT)) {
            span_t rows = take_rows(&c, PASS_FINAL);
            char *text = raw_text(rows);
            if (rows.n) add(ud, path, text);
            free(text);
        }
    }
    free(path);
}

/* ======================================================================================
 * payloads written as text (extract_inline_sloppy_regions, recoverInlineSloppyEdit)
 * ====================================================================================== */

static bool fence(span_t line) {
    size_t a = sl_lead_ws(line.p, line.n);
    span_t t = {line.p + a, line.n - a};
    return span_starts(t, "```") || span_starts(t, "~~~");
}

/* a retired or foreign patch can quote a complete new-format edit as data: never lift an action out of one */
static bool is_foreign_patch(const char *line) {
    char *w[3] = {0};
    int n = 0;
    for (const char *p = line; *p && n < 3;) {
        while (*p && ascii_ws_byte(*p)) p++;
        const char *s = p;
        while (*p && !ascii_ws_byte(*p)) p++;
        if (p > s) w[n++] = xstrndup(s, (size_t)(p - s));
    }
    bool r = false;
    if (n >= 3 && !strcmp(w[0], "***")) {
        if (!strcasecmp(w[1], "begin")) r = !strcasecmp(w[2], "patch");
        else if (!strcasecmp(w[1], "edit") || !strcasecmp(w[1], "update") || !strcasecmp(w[1], "add") ||
                 !strcasecmp(w[1], "delete"))
            r = !strcasecmp(w[2], "file:");
    }
    for (int i = 0; i < n; i++) free(w[i]);
    return r;
}

void sloppy_inline_regions(const char *text, sloppy_regions_t *out) {
    memset(out, 0, sizeof(*out));
    if (!strstr(text, "@@:open")) return;
    {
        strvec_t lines = sl_lines(text);
        bool foreign = false;
        for (size_t i = 0; i < lines.n; i++)
            if (!sl_blank(lines.v[i])) {
                foreign = is_foreign_patch(lines.v[i]);
                break;
            }
        strvec_free(&lines);
        if (foreign) return;
    }
    cursor_t rows = {text};
    bool fenced = false;
    span_t line;
    while (cur_peek(rows, &line)) {
        cursor_t start = rows;
        if (fence(line)) fenced = !fenced;
        else if (!fenced && header_of(line).kind == H_FILE) {
            cursor_t end = rows;
            serr_t e = {0};
            bool ok = sections(&end, PASS_INLINE, NULL, &e);
            sl_err_free(&e);
            span_t next;
            bool closed = ok && cur_peek(end, &next) && end_patch(next);
            bool whole = ok && sl_blankn(text, (size_t)(start.p - text)) && !*end.p;
            if (closed || whole) {
                size_t a = (size_t)(start.p - text), b = (size_t)(end.p - text);
                /* keep an actual final blank body row ("\n\n" or its CRLF form) */
                strvec_t cl = {0};
                lines_n(text + a, b - a, &cl);
                bool blank_last = cl.n && !*cl.v[cl.n - 1];
                strvec_free(&cl);
                size_t pe = b;
                if (!blank_last) {
                    if (pe - a >= 2 && text[pe - 2] == '\r' && text[pe - 1] == '\n') pe -= 2;
                    else if (pe > a && text[pe - 1] == '\n') pe--;
                }
                sloppy_region_t r = {a, b, xstrndup(text + a, pe - a)};
                vec_push(out, r);
                rows = end;
                continue;
            }
        }
        cur_pop(&rows, &line);
    }
}

void sloppy_regions_free(sloppy_regions_t *r) {
    for (size_t i = 0; i < r->n; i++) free(r->v[i].payload);
    free(r->v);
    memset(r, 0, sizeof(*r));
}

/* mintToolCallId: ptc_<ms in base 36>_<counter in base 36> */
static void append_base36(sb_t *b, uint64_t v) {
    char tmp[16];
    int n = 0;
    do {
        tmp[n++] = "0123456789abcdefghijklmnopqrstuvwxyz"[v % 36];
        v /= 36;
    } while (v && n < (int)sizeof tmp);
    while (n) sb_putc(b, tmp[--n]);
}

static char *mint_tool_call_id(void) {
    static _Atomic uint64_t counter;
    sb_t b = SB_INIT;
    sb_append(&b, "ptc_");
    append_base36(&b, (uint64_t)now_ms());
    sb_putc(&b, '_');
    append_base36(&b, ++counter);
    return sb_detach(&b);
}

/* only a clean `stop` turn without tool calls is recovered from */
static json_t *recoverable_content(const json_t *message) {
    json_t *content = json_get_arr(message, "content"), *block;
    if (!content || !str_eq(json_get_str(message, "stopReason"), "stop")) return NULL;
    json_arr_foreach(content, i, block) {
        if (str_eq(json_get_str(block, "type"), "toolCall")) return NULL;
    }
    return content;
}

char *sloppy_find_inline(const json_t *message) {
    json_t *block;
    json_arr_foreach(recoverable_content(message), i, block) {
        const char *text = json_get_str(block, "text");
        if (!str_eq(json_get_str(block, "type"), "text") || !text) continue;
        sloppy_regions_t regions;
        sloppy_inline_regions(text, &regions);
        char *first = regions.n ? xstrdup(regions.v[0].payload) : NULL;
        sloppy_regions_free(&regions);
        if (first) return first;
    }
    return NULL;
}

/* refusedTextToolCallArguments: invalidToolCallArguments keeps at most 512 characters of what was written */
static json_t *refused_text_call(const char *written) {
    static const size_t LIMIT = 512;
    json_t *args = json_obj();
    json_set_str(args, "__parseError",
                 "Nothing ran: this tool call was written as text, not made through the tool-calling interface. If you were "
                 "quoting or producing text, carry on without calling anything. Only if you meant to use the tool yourself, "
                 "call it again.");
    size_t len = strlen(written), cut = MIN(len, LIMIT);
    while (cut < len && cut && ((unsigned char)written[cut] & 0xC0) == 0x80) cut--;
    json_set(args, "__rawJson", cut < len ? json_str_own(xasprintf("%.*s… [truncated %zu chars]", (int)cut, written, len - cut))
                                          : json_str(written));
    return args;
}

int sloppy_recover_inline(json_t *message, char *(*restore)(const char *input, const void *ud), const void *ud, bool run) {
    json_t *content = recoverable_content(message), *block;
    if (!content) return 0;
    strvec_t payloads = {0};
    json_arr_foreach(content, ti, block) {
        const char *text = json_get_str(block, "text");
        if (!str_eq(json_get_str(block, "type"), "text") || !text) continue;
        sloppy_regions_t regions;
        sloppy_inline_regions(text, &regions);
        if (!regions.n) continue;
        sb_t remaining = SB_INIT;
        size_t cursor = 0;
        for (size_t i = 0; i < regions.n; i++) {
            sb_appendn(&remaining, text + cursor, regions.v[i].start - cursor);
            cursor = regions.v[i].end;
            strvec_push(&payloads, regions.v[i].payload);
        }
        sb_append(&remaining, text + cursor);
        json_set_str(block, "text", sb_cstr(&remaining));
        sb_free(&remaining);
        sloppy_regions_free(&regions);
    }
    int recovered = (int)payloads.n;
    if (!recovered) return 0;
    for (size_t i = json_len(content); i-- > 0;) {
        json_t *b = json_at(content, i);
        const char *text = json_get_str(b, "text");
        if (str_eq(json_get_str(b, "type"), "text") && (!text || fz_blank(text))) json_free(json_arr_remove(content, i));
    }
    sb_t input = SB_INIT;
    for (size_t i = 0; i < payloads.n; i++) {
        if (i) sb_putc(&input, '\n');
        sb_append(&input, payloads.v[i]);
    }
    strvec_free(&payloads);
    char *restored = restore ? restore(sb_cstr(&input), ud) : NULL;
    if (restored) {
        sb_free(&input);
        sb_append(&input, restored);
        free(restored);
    }
    json_t *call = json_obj();
    json_set_str(call, "type", "toolCall");
    char *id = mint_tool_call_id();
    json_set_str(call, "id", id);
    free(id);
    json_set_str(call, "name", "edit");
    if (run) {
        json_t *args = json_obj();
        json_set_str(args, "input", sb_cstr(&input));
        json_set(call, "arguments", args);
    } else {
        json_set(call, "arguments", refused_text_call(sb_cstr(&input)));
    }
    json_set_str(call, "rawBlock", sb_cstr(&input));
    sb_free(&input);
    json_push(content, call);
    return recovered;
}
