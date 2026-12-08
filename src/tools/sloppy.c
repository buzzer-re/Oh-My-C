/* sloppy.c - "sloppy" edit mode, payload side: `*** Edit File:` sections of `*** Find` / `*** Replace` / `*** Insert
 * Before|After` / `*** Cut` / `*** Paste Before|After` operations and `*** <Action> Block: <opener>` selectors,
 * compiled to the internal «/» op stream and parsed into operations with every parse-time recovery.
 * Port of omp crates/edit/src/modes/sloppy/parse.rs + update_patch.rs (v19.4.8); the matcher and applier are in
 * sloppy_apply.c. */
#include "sloppy_int.h"

#include "text/regex.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdatomic.h>

/* JSON keeps literal insertion lines out of legacy rewrite recovery and control parsing. */
#define IR_AFTER "\x01" "AFTER "
#define IR_BEFORE "\x01" "BEFORE "
/* a legacy marked Find is already a complete edit: its pattern stays opaque on the second normalization pass */
#define IR_EMBEDDED "\x01" "EMBEDDED "
/* a Block selector is one literal row on its opener; Replace, like Insert, carries a JSON body */
#define IR_BLOCK "\x01" "BLOCK "
#define IR_BLOCK_REPLACE "\x01" "LITERAL REPLACE "
/* leads a block selector that continues past its opening line: the rest is the JSON-encoded selector, one row per line
 * the file must show from the opener on */
#define IR_BLOCK_ROWS "\x01"
/* leads the IR of a section compiled from `*** Find` headers: its «/» rows are the compiler's own, so the legacy bracket
 * recoveries, which read hand-typed rows, never reinterpret them */
#define IR_HEADERS "\x01" "HEADERS"
/* closes a REWRITE whose Find and Replace differ only in their trailing blank lines: `BLANKS <find> <replace>` counts
 * them, so the edit keeps them */
#define IR_BLANKS "\x01" "BLANKS "
/* body-less actions closing a `*** Find` */
#define IR_CUT "\x01" "CUT"
#define IR_PASTE_AFTER "\x01" "PASTE AFTER"
#define IR_PASTE_BEFORE "\x01" "PASTE BEFORE"

#define LIT_OPEN "\x01" "V8LITOPEN" "\x01"
#define LIT_CLOSE "\x01" "V8LITCLOSE" "\x01"
#define LIT_DIV "\x01" "V8LITDIV" "\x01"

/* ======================================================================================
 * errors, operations
 * ====================================================================================== */

serr_t sl_err(const char *kind, char *msg_owned) { return (serr_t){kind, msg_owned}; }

serr_t sl_errf(const char *kind, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *m = xvasprintf(fmt, ap);
    va_end(ap);
    return sl_err(kind, m);
}

void sl_err_free(serr_t *e) {
    free(e->msg);
    e->msg = NULL;
}

serr_t sl_remessage(serr_t e, char *msg_owned) {
    const char *kind = !strcmp(e.kind, SL_K_NOCHANGE) ? SL_K_NOCHANGE : SL_K_MATCH;
    free(e.msg);
    return sl_err(kind, msg_owned);
}

static serr_t perr(const char *msg) { return sl_err(SL_K_PARSE, xstrdup(msg)); }
#define PERRF(...) sl_errf(SL_K_PARSE, __VA_ARGS__)

const char *sl_place_header(place_t at) { return at == AT_BEFORE ? "*** Insert Before" : "*** Insert After"; }
const char *sl_place_paste_header(place_t at) { return at == AT_BEFORE ? "*** Paste Before" : "*** Paste After"; }

static void rw_free(srw_t *r) {
    free(r->text);
    strvec_free(&r->repl);
}

static srw_t rw_clone(const srw_t *r) {
    srw_t c = *r;
    c.text = r->text ? xstrdup(r->text) : NULL;
    memset(&c.repl, 0, sizeof c.repl);
    for (size_t i = 0; i < r->repl.n; i++) strvec_push(&c.repl, r->repl.v[i]);
    return c;
}

void sl_op_free(sop_t *o) {
    free(o->pattern_text);
    free(o->source_pattern_text);
    rw_free(&o->rw);
    free(o->recovery_note);
    memset(o, 0, sizeof *o);
}

sop_t sl_op_clone(const sop_t *o) {
    sop_t c = *o;
    c.pattern_text = xstrdup(o->pattern_text);
    c.source_pattern_text = xstrdup(o->source_pattern_text);
    c.rw = rw_clone(&o->rw);
    c.recovery_note = o->recovery_note ? xstrdup(o->recovery_note) : NULL;
    return c;
}

void sl_ops_free(sops_t *v) {
    for (size_t i = 0; i < v->n; i++) sl_op_free(&v->v[i]);
    vec_free(v);
}

void sl_rejs_free(srejs_t *r) {
    for (size_t i = 0; i < r->n; i++) sl_err_free(&r->v[i].err);
    vec_free(r);
}

void sl_psection_free(psection_t *p) {
    sl_ops_free(&p->ops);
    sl_rejs_free(&p->rejected);
    strvec_free(&p->notes);
}

static sop_t op_new(const char *pattern, const char *source, srw_t rw, bool all) {
    sop_t o;
    memset(&o, 0, sizeof o);
    o.pattern_text = xstrdup(pattern);
    o.source_pattern_text = xstrdup(source);
    o.rw = rw;
    o.all = all;
    return o;
}

static srw_t rw_explicit(const char *text) {
    srw_t r;
    memset(&r, 0, sizeof r);
    r.kind = RW_EXPLICIT;
    r.text = xstrdup(text);
    return r;
}

/* the note leads, an earlier recovery note follows */
static void prepend_note(sop_t *o, char *note) {
    if (o->recovery_note) {
        char *n = xasprintf("%s\n%s", note, o->recovery_note);
        free(o->recovery_note);
        free(note);
        o->recovery_note = n;
    } else {
        o->recovery_note = note;
    }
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

char *sl_trim(const char *s) { return sl_trimn(s, strlen(s)); }
const char *sl_trim_start(const char *s) { return s + sl_lead_ws(s, strlen(s)); }

size_t sl_trim_end_len(const char *s) {
    size_t n = strlen(s);
    return n - sl_trail_ws(s, n);
}

bool sl_blankn(const char *s, size_t len) { return sl_lead_ws(s, len) == len; }
bool sl_blank(const char *s) { return sl_blankn(s, strlen(s)); }

bool sl_only_hws(const char *s, size_t a, size_t b) {
    for (size_t i = a; i < b; i++)
        if (s[i] != ' ' && s[i] != '\t') return false;
    return true;
}

uint32_t sl_first_cp(const char *s) {
    if (!*s) return 0;
    uint32_t cp;
    utf8_decode(s, strlen(s), &cp);
    return cp;
}

uint32_t sl_last_cp(const char *s, size_t len) {
    if (!len) return 0;
    size_t b = cp_back(s, len);
    uint32_t cp;
    utf8_decode(s + b, len - b, &cp);
    return cp;
}

size_t sl_cp_len(const char *s) {
    if (!*s) return 1;
    uint32_t cp;
    return (size_t)utf8_decode(s, strlen(s), &cp);
}

const char *sl_find_any(const char *s, const char *const *needles, size_t n) {
    const char *best = NULL;
    for (size_t i = 0; i < n; i++) {
        const char *h = strstr(s, needles[i]);
        if (h && (!best || h < best)) best = h;
    }
    return best;
}

char *sl_strip_markers(const char *s) {
    char *a = str_replace(s, SL_SEL_OPEN, "");
    char *b = str_replace(a, SL_SEL_CLOSE, "");
    free(a);
    return b;
}

strvec_t sl_split(const char *s) { return str_split(s, "\n"); }

strvec_t sl_lines(const char *input) {
    strvec_t raw = {0};
    const char *p = input;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        size_t l2 = nl && len && p[len - 1] == '\r' ? len - 1 : len; /* \r only before \n */
        strvec_push_own(&raw, xstrndup(p, l2));
        p += len + (nl ? 1 : 0);
    }
    return raw;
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

static bool trimmed_is(const char *line, const char *want) {
    char *t = sl_trim(line);
    bool r = !strcmp(t, want);
    free(t);
    return r;
}

static bool has_char(const char *s, const char *ch) { return strstr(s, ch) != NULL; }

static char *join_range(char *const *v, size_t a, size_t b, const char *sep) {
    sb_t s = SB_INIT;
    for (size_t i = a; i < b; i++) {
        if (i > a) sb_append(&s, sep);
        sb_append(&s, v[i]);
    }
    return sb_detach(&s);
}

static void strvec_insert(strvec_t *v, size_t at, char *owned) {
    strvec_push_own(v, owned);
    memmove(v->v + at + 1, v->v + at, (v->n - 1 - at) * sizeof(char *));
    v->v[at] = owned;
}

static void strvec_remove(strvec_t *v, size_t at) {
    free(v->v[at]);
    memmove(v->v + at, v->v + at + 1, (v->n - at - 1) * sizeof(char *));
    v->n--;
}

static void strvec_set(strvec_t *v, size_t at, char *owned) {
    free(v->v[at]);
    v->v[at] = owned;
}

static void strvec_clear(strvec_t *v) {
    for (size_t i = 0; i < v->n; i++) free(v->v[i]);
    v->n = 0;
}

static strvec_t strvec_slice(char *const *v, size_t a, size_t b) {
    strvec_t r = {0};
    for (size_t i = a; i < b; i++) strvec_push(&r, v[i]);
    return r;
}

static size_t utf16_len(const char *s) { return fz_utf16_len(s); }

/* scan.rs */
static const char *scan_keyword(const char *s, const char *word) {
    size_t n = strlen(word);
    if (strlen(s) < n || strncasecmp(s, word, n) != 0) return NULL;
    return s + n;
}

static const char *scan_space(const char *s) {
    const char *r = sl_trim_start(s);
    return r > s ? r : NULL;
}

static const char *scan_digits(const char *s, size_t *n) {
    size_t i = 0;
    while (isdigit((unsigned char)s[i])) i++;
    if (!i) return NULL;
    if (n) *n = i;
    return s + i;
}

static bool is_word(uint32_t c) {
    if (c < 0x80) return isalnum((int)c) || c == '_';
    return rx_unicode_is(c, RX_UC_LETTER | RX_UC_MARK | RX_UC_DIGIT | RX_UC_CONNECT) || c == 0x200c || c == 0x200d ||
           (c >= 0x24b6 && c <= 0x24e9) || (c >= 0x1f130 && c <= 0x1f149) || (c >= 0x1f150 && c <= 0x1f169) ||
           (c >= 0x1f170 && c <= 0x1f189);
}

static bool ends_word(const char *s) { return !*s || !is_word(sl_first_cp(s)); }

/* serde_json::from_str::<String>: the whole text is one JSON string */
static char *json_string(const char *s) {
    json_t *j = json_parse_str(s);
    char *r = json_is_str(j) ? xstrdup(json_sv(j)) : NULL;
    json_free(j);
    return r;
}

/* ======================================================================================
 * headers
 * ====================================================================================== */

enum { HD_NONE, HD_EDIT, HD_FIND, HD_ACTION, HD_BLOCK, HD_INVALID };
enum { ACT_REPLACE, ACT_INSERT, ACT_CUT, ACT_PASTE };
enum { BA_CUT, BA_PASTE, BA_DELETE, BA_REPLACE, BA_INSERT };

typedef struct {
    int kind;
    char *path;   /* HD_EDIT (owned, NULL = none) */
    bool all;     /* HD_EDIT, HD_FIND */
    int act, ba;  /* HD_ACTION / HD_BLOCK */
    place_t at;   /* insert / paste placement */
    char *sel;    /* HD_BLOCK selector (owned) */
    const char *invalid;
} hdr_t;

static void hdr_free(hdr_t *h) {
    free(h->path);
    free(h->sel);
    h->path = h->sel = NULL;
}

static const char *ba_header(int ba, place_t at) {
    switch (ba) {
    case BA_CUT: return "*** Cut Block";
    case BA_PASTE: return at == AT_BEFORE ? "*** Paste Before Block" : "*** Paste After Block";
    case BA_DELETE: return "*** Delete Block";
    case BA_INSERT: return at == AT_BEFORE ? "*** Insert Before Block" : "*** Insert After Block";
    default: return "*** Replace Block";
    }
}

static const char *act_header(int act, place_t at) {
    switch (act) {
    case ACT_REPLACE: return "*** Replace";
    case ACT_INSERT: return sl_place_header(at);
    case ACT_CUT: return "*** Cut";
    default: return sl_place_paste_header(at);
    }
}

#define OLD_BLOCK_ERROR                                                                                                \
    "Invalid block edit: standalone *** Block is not supported. Put the action and opening-line prefix together, "     \
    "e.g. *** Delete Block: <opening-line prefix>."
#define BLOCK_SELECTOR_ERROR "Invalid block edit: follow the action with a colon and a nonblank opening-line prefix."
#define BLOCK_REPLACE_EMPTY                                                                                            \
    "Invalid block edit: *** Replace Block needs a nonempty replacement body. To delete the block, use *** Delete "    \
    "Block: <opening-line prefix>."
#define BLOCK_ALL_ERROR "Invalid block edit: a block selects one unique opener; drop all."
#define INSERT_BLOCK_ERROR                                                                                             \
    "Invalid block edit: for insertion use *** Find followed by *** Insert Before or *** Insert After, or *** Insert " \
    "Before Block: <opening-line prefix>."
/* note for a `*** Replace Block` whose body quoted the old text before a `*** Replace`; the parser reads that text as a
 * `*** Find` */
#define QUOTED_BLOCK_BODY                                                                                              \
    "Matched the text between *** Replace Block and *** Replace as a *** Find. A *** Replace Block body is the new "   \
    "block alone; quote old text only under *** Find."
#define CONFLICTING_OPERATORS_LEAD "*** Find is followed by both"
#define MISSING_ACTION                                                                                                 \
    "Incomplete edit has *** Find but no *** Replace or other action. Send one complete pair: *** Find with current "  \
    "text, then *** Replace with new text."
#define IGNORED_CLOSED_FIND                                                                                            \
    "Ignored the last *** Find: the patch ended before its *** Replace or other action. The other operations were "    \
    "applied; to also change that text, send its *** Find again with an action."

/* consumes a header keyword only if it ends before a delimiter or EOF */
static const char *header_word(const char *text, const char *word) {
    const char *rest = scan_keyword(text, word);
    if (!rest) return NULL;
    return (!*rest || *rest == ':' || *rest == ' ' || *rest == '\t') ? rest : NULL;
}

/* consumes a required run of header spaces and tabs */
static const char *header_gap(const char *text) {
    const char *r = text;
    while (*r == ' ' || *r == '\t') r++;
    return r > text ? r : NULL;
}

static const char *header_placement(const char *text, place_t *at) {
    const char *t = header_gap(text);
    if (!t) return NULL;
    const char *r;
    if ((r = header_word(t, "Before"))) {
        *at = AT_BEFORE;
        return r;
    }
    if ((r = header_word(t, "After"))) {
        *at = AT_AFTER;
        return r;
    }
    return NULL;
}

/* `rest` after an optional ':' prefix, trimmed (owned) */
static char *colon_rest(const char *tail) { return sl_trim(*tail == ':' ? tail + 1 : tail); }

/* parses `*** Edit File`, `*** Find` or an action or block header */
static bool parse_header(const char *line, hdr_t *h) {
    memset(h, 0, sizeof *h);
    const char *trimmed = sl_trim_start(line);
    if (strncmp(trimmed, "***", 3) != 0) return false;
    size_t tlen = strlen(trimmed);
    size_t text_end = 3 + sl_trim_end_len(trimmed + 3);
    size_t trailing = tlen - text_end;
    char *textbuf = xstrndup(trimmed + 3, text_end - 3);
    const char *text = header_gap(textbuf);
    bool ok = false;
    if (!text || strchr(text, '\n')) goto out;
    const char *file = header_word(text, "Edit");
    if (file) {
        const char *g = header_gap(file);
        const char *tail = g ? header_word(g, "File") : NULL;
        if (!tail) goto out;
        char *rest = colon_rest(tail);
        bool all = false;
        char *path;
        if (!strcasecmp(rest, "all")) {
            path = xstrdup("");
            all = true;
        } else {
            /* rsplit_once(char::is_whitespace) */
            size_t n = strlen(rest), split = SIZE_MAX, after = 0;
            for (size_t i = 0; i < n;) {
                uint32_t cp;
                int k = utf8_decode(rest + i, n - i, &cp);
                if (sl_ws(cp)) {
                    split = i;
                    after = i + (size_t)k;
                }
                i += (size_t)k;
            }
            if (split != SIZE_MAX && !strcasecmp(rest + after, "all")) {
                size_t e = split - sl_trail_ws(rest, split);
                path = xstrndup(rest, e);
                all = true;
            } else {
                path = xstrdup(rest);
            }
        }
        free(rest);
        if (!*path) {
            free(path);
            path = NULL;
        } else if (path[0] == '"') {
            char *j = json_string(path);
            free(path);
            if (!j) goto out;
            if (!*j) {
                free(j);
                j = NULL;
            }
            path = j;
        }
        h->kind = HD_EDIT;
        h->path = path;
        h->all = all;
        ok = true;
        goto out;
    }
    const char *tail = header_word(text, "Find");
    if (tail) {
        char *rest = colon_rest(tail);
        if (!strcasecmp(rest, "all")) {
            h->kind = HD_FIND;
            h->all = true;
            ok = true;
        } else if (!*rest) {
            h->kind = HD_FIND;
            ok = true;
        }
        free(rest);
        goto out;
    }
    if (header_word(text, "Block")) {
        h->kind = HD_INVALID;
        h->invalid = OLD_BLOCK_ERROR;
        ok = true;
        goto out;
    }
    int act = -1, ba = -1;
    const char *block_err = NULL;
    place_t at = AT_BEFORE;
    if ((tail = header_word(text, "Replace"))) {
        act = ACT_REPLACE;
        ba = BA_REPLACE;
    } else if ((tail = header_word(text, "Cut"))) {
        act = ACT_CUT;
        ba = BA_CUT;
    } else if ((tail = header_word(text, "Delete"))) {
        ba = BA_DELETE;
    } else if ((tail = header_word(text, "Paste"))) {
        tail = header_placement(tail, &at);
        if (!tail) goto out;
        act = ACT_PASTE;
        ba = BA_PASTE;
    } else {
        tail = header_word(text, "Insert");
        if (!tail) goto out;
        const char *p = header_placement(tail, &at);
        if (p) {
            act = ACT_INSERT;
            ba = BA_INSERT;
            tail = p;
        } else {
            block_err = INSERT_BLOCK_ERROR;
        }
    }
    const char *g = header_gap(tail);
    const char *btail = g ? header_word(g, "Block") : NULL;
    if (btail) {
        h->kind = HD_INVALID;
        ok = true;
        if (block_err) {
            h->invalid = block_err;
            goto out;
        }
        if (*btail == ':') {
            const char *selector = btail + 1;
            if (!sl_blank(selector)) {
                /* one optional space belongs to the header; the rest, indentation and trailing spaces included, is
                 * literal */
                size_t slen = strlen(selector);
                const char *s = trimmed + (tlen - trailing - slen);
                if (*s == ' ') s++;
                h->kind = HD_BLOCK;
                h->ba = ba;
                h->at = at;
                h->sel = xstrdup(s);
                goto out;
            }
        }
        h->invalid = BLOCK_SELECTOR_ERROR;
        goto out;
    }
    char *rest = colon_rest(tail);
    if (!*rest && act >= 0) {
        h->kind = HD_ACTION;
        h->act = act;
        h->at = at;
        ok = true;
    }
    free(rest);
out:
    free(textbuf);
    if (!ok) hdr_free(h);
    return ok;
}

static int header_kind(const char *line) {
    hdr_t h;
    if (!parse_header(line, &h)) return HD_NONE;
    int k = h.kind;
    hdr_free(&h);
    return k;
}

/* the header is an Edit with a path */
static bool header_edit_path(const char *line) {
    hdr_t h;
    if (!parse_header(line, &h)) return false;
    bool r = h.kind == HD_EDIT && h.path;
    hdr_free(&h);
    return r;
}

/* Insert action, Replace Block or Insert Block: a body kept literal */
static bool header_literal_body(const hdr_t *h) {
    return (h->kind == HD_ACTION && h->act == ACT_INSERT) ||
           (h->kind == HD_BLOCK && (h->ba == BA_REPLACE || h->ba == BA_INSERT));
}

/* a body under a block action that takes none */
static serr_t block_body_error(int ba, place_t at) {
    return PERRF("Invalid block edit: %s takes no body. Start the next operation with a new header.", ba_header(ba, at));
}

static serr_t conflicting_operators(const char *staged, const char *incoming) {
    return PERRF(CONFLICTING_OPERATORS_LEAD " %s and %s. Use exactly one of *** Replace, *** Insert Before, or *** "
                                            "Insert After per *** Find.",
                 staged, incoming);
}

static size_t find_count(const strvec_t *lines) {
    size_t n = 0;
    for (size_t i = 0; i < lines->n; i++) n += header_kind(lines->v[i]) == HD_FIND;
    return n;
}

static serr_t missing_action(const strvec_t *lines, size_t ordinal) {
    return PERRF(MISSING_ACTION " The one missing its action is *** Find %zu of %zu in this edit.", ordinal,
                 find_count(lines));
}

/* region extraction preserves recognizable header errors for the pipeline to report */
static bool is_header_pair_error(const char *msg) {
    return str_starts(msg, MISSING_ACTION) || str_starts(msg, "Invalid block edit:") ||
           str_starts(msg, CONFLICTING_OPERATORS_LEAD);
}

/* ======================================================================================
 * envelopes
 * ====================================================================================== */

/* consumes the words `Begin [of] Patch`, `End Edit`, or `End File` */
static const char *envelope_label(const char *text) {
    const char *rest = scan_keyword(text, "Begin");
    if (!rest) rest = scan_keyword(text, "End");
    if (!rest) return NULL;
    rest = scan_space(rest);
    if (!rest) return NULL;
    const char *of = scan_keyword(rest, "of");
    if (of && (of = scan_space(of))) rest = of;
    static const char *const words[] = {"patch", "edits", "edit", "file"};
    for (size_t i = 0; i < ARRAY_LEN(words); i++) {
        const char *r = scan_keyword(rest, words[i]);
        if (r) return r;
    }
    return NULL;
}

static bool envelope_words(const char *line) {
    const char *r = envelope_label(sl_trim_start(line));
    return r && ends_word(r);
}

static bool is_envelope_prefix(const char *line) {
    if (strncmp(line, "***", 3) != 0) return false;
    const char *rest = sl_trim_start(line + 3);
    if (envelope_label(rest)) return true;
    static const char *const words[] = {"Abort", "Update File:", "Add File:", "Delete File:"};
    for (size_t i = 0; i < ARRAY_LEN(words); i++)
        if (scan_keyword(rest, words[i])) return true;
    return false;
}

static bool is_envelope_end(const char *line) {
    if (strncmp(line, "***", 3) != 0) return false;
    const char *r = scan_keyword(sl_trim_start(line + 3), "End");
    return r && ends_word(r);
}

static bool is_envelope_end_trim(const char *line) {
    char *t = sl_trim(line);
    bool r = is_envelope_end(t);
    free(t);
    return r;
}

static bool is_fence_line(const char *line) {
    const char *r = sl_trim_start(line);
    return str_starts(r, "```") || str_starts(r, "~~~");
}

/* these spellings are ambiguous with source text: never teach them to parse_header, which also runs on inline prose
 * and compiled file bodies. The path after the alias, trimmed (owned), or NULL. */
static char *file_alias(const char *line) {
    char *t = sl_trim(line);
    char *r = NULL;
    static const char *const prefixes[] = {"*** Update File:", "*** Begin Edit File:", "*** Begin File:",
                                           "*** Input - File:", "*** Patch File:"};
    if (str_starts(t, "*** "))
        for (size_t i = 0; i < ARRAY_LEN(prefixes) && !r; i++)
            if (str_starts(t, prefixes[i])) r = sl_trim(t + strlen(prefixes[i]));
    free(t);
    return r;
}

static bool has_file_alias(const char *line) {
    char *a = file_alias(line);
    free(a);
    return a != NULL;
}

static bool foreign_action(const char *line) {
    char *t = sl_trim(line);
    bool r = str_starts(t, "*** Add File:") || str_starts(t, "*** Delete File:") || str_starts(t, "*** Move to:");
    free(t);
    return r;
}

/* file instructions are not noise: an unaccompanied one in a Find or replacement can itself be the line being edited */
static bool envelope_line(const char *line) {
    return is_envelope_prefix(line) && !has_file_alias(line) && !foreign_action(line);
}

static bool envelope_line_trim(const char *line) {
    char *t = sl_trim(line);
    bool r = envelope_line(t);
    free(t);
    return r;
}

/* Remove foreign patch envelopes and the noise following end sentinels. Insert bodies are literal, so envelope rows
 * inside them are kept. A closing sentinel ending a Replace or Insert body is never content: before blank or fence
 * lines only it closes the payload, and before a header or envelope row it closes that one body. Find bodies keep
 * such lines, so a stray one can be matched and removed. Consumes `lines`. */
static strvec_t clean_envelope(strvec_t lines) {
    strvec_t result = {0};
    bool skipping = false, inserting = false, writing = false;
    size_t index = 0;
    while (index < lines.n) {
        char *line = lines.v[index];
        lines.v[index] = NULL;
        hdr_t h;
        bool header = parse_header(line, &h);
        if (header) {
            inserting = !skipping && header_literal_body(&h);
            writing = inserting || (!skipping && h.kind == HD_ACTION && h.act == ACT_REPLACE);
            hdr_free(&h);
        } else if (writing && is_envelope_end_trim(line)) {
            const char *next = NULL;
            for (size_t k = index + 1; k < lines.n && !next; k++)
                if (!sl_blank(lines.v[k]) && !is_fence_line(lines.v[k])) next = lines.v[k];
            if (!next) {
                free(line);
                break;
            }
            if (header_kind(next) != HD_NONE || envelope_line_trim(next)) {
                free(line);
                index++;
                continue;
            }
        }
        if (inserting && !header) {
            strvec_push_own(&result, line);
            index++;
            continue;
        }
        if (trimmed_is(line, "***") && index + 1 < lines.n && envelope_words(lines.v[index + 1])) {
            char *t = sl_trim(lines.v[index + 1]);
            free(line);
            line = xasprintf("*** %s", t);
            free(t);
            index++;
        }
        if (envelope_line_trim(line)) {
            skipping = is_envelope_end_trim(line);
            free(line);
            index++;
            continue;
        }
        if (skipping) {
            if (header_kind(line) == HD_EDIT) {
                skipping = false;
                strvec_push_own(&result, line);
            } else {
                free(line);
            }
            index++;
            continue;
        }
        strvec_push_own(&result, line);
        index++;
    }
    strvec_free(&lines);
    return result;
}

/* ======================================================================================
 * compiling sections
 * ====================================================================================== */

typedef struct {
    char *path;
    strvec_t ir, warnings;
    bool headers; /* a `*** Find` header authored an operation of this section */
} csec_t;
typedef VEC(csec_t) csecs_t;

static void csecs_free(csecs_t *v) {
    for (size_t i = 0; i < v->n; i++) {
        free(v->v[i].path);
        strvec_free(&v->v[i].ir);
        strvec_free(&v->v[i].warnings);
    }
    vec_free(v);
}

/* the section's IR appended to *out, led by IR_HEADERS when headers authored it */
static void csec_into_ir(const csec_t *s, strvec_t *out) {
    if (s->headers && s->ir.n) strvec_push(out, IR_HEADERS);
    for (size_t i = 0; i < s->ir.n; i++) strvec_push(out, s->ir.v[i]);
}

/* how a payload ends, which decides what a final `*** Find` without an action or a final empty `*** Replace Block:`
 * means */
typedef enum {
    TAIL_STREAMING, /* the action or body may be on its way */
    TAIL_CLOSED,    /* an end marker directly follows the final Find or Replace Block body */
    TAIL_FINAL,     /* complete: it may be truncated output, so the edit fails */
} tail_t;

static tail_t tail_of(const char *input, bool streaming) {
    if (streaming) return TAIL_STREAMING;
    strvec_t rows = sl_lines(input);
    tail_t r = TAIL_FINAL;
    size_t i = rows.n;
    while (i > 0 && (sl_blank(rows.v[i - 1]) || is_fence_line(rows.v[i - 1]))) i--;
    if (i > 0 && is_envelope_end_trim(rows.v[i - 1])) {
        for (size_t k = i - 1; k-- > 0;) {
            if (sl_blank(rows.v[k]) || is_fence_line(rows.v[k])) continue;
            hdr_t h;
            if (!parse_header(rows.v[k], &h)) continue;
            if (h.kind == HD_FIND || (h.kind == HD_BLOCK && h.ba == BA_REPLACE)) r = TAIL_CLOSED;
            hdr_free(&h);
            break;
        }
    }
    strvec_free(&rows);
    return r;
}

static strvec_t trim_blank(const strvec_t *buf) {
    size_t s = 0, e = buf->n;
    while (s < e && sl_blank(buf->v[s])) s++;
    while (e > s && sl_blank(buf->v[e - 1])) e--;
    return strvec_slice(buf->v, s, e);
}

typedef enum { SIDE_FIND, SIDE_REPLACE, SIDE_REPLACE_NUMBERED } side_t;
static char *normalize_block(char *const *lines, size_t n, side_t side);
static bool has_inline_selection(const char *pattern);

/* check a header-authored Find before it loses its provenance in the IR; false for a Find with no action that is no
 * longer streaming */
static bool finish_find(strvec_t *lines, bool streaming) {
    bool marked = false;
    for (size_t i = 0; i < lines->n && !marked; i++)
        marked = has_char(lines->v[i], SL_SEL_OPEN) || has_char(lines->v[i], SL_ADD) || has_char(lines->v[i], SL_REMOVE);
    if (marked) {
        size_t start = 0;
        while (start < lines->n && sl_blank(lines->v[start])) start++;
        if (start == lines->n) start = 0;
        char *source = normalize_block(lines->v + start, lines->n - start, SIDE_FIND);
        if (has_inline_selection(source) || sl_has_marker_lines(source)) {
            char *enc = json_quote(source);
            strvec_clear(lines);
            strvec_push_own(lines, xasprintf(IR_EMBEDDED "%s", enc));
            free(enc);
            free(source);
            return true;
        }
        free(source);
    }
    if (streaming) strvec_clear(lines);
    return streaming;
}

/* the section being compiled; a pathless one before any `*** Edit File:` */
static csec_t *current_section(csecs_t *secs) {
    if (!secs->n) {
        csec_t s = {xstrdup(""), {0}, {0}, false};
        vec_push(secs, s);
    }
    return &secs->v[secs->n - 1];
}

static strvec_t *section_ir(csecs_t *secs) { return &current_section(secs)->ir; }

/* blank lines ending v[0..n] */
static size_t trailing_blank_count(char *const *v, size_t n) {
    size_t k = 0;
    while (k < n && sl_blank(v[n - 1 - k])) k++;
    return k;
}

static bool strvec_same(const strvec_t *a, const strvec_t *b) {
    if (a->n != b->n) return false;
    for (size_t i = 0; i < a->n; i++)
        if (strcmp(a->v[i], b->v[i]) != 0) return false;
    return true;
}

/* internal op-stream line inserting the literal lines[0..n] at `at` */
static char *insert_ir(place_t at, char *const *lines, size_t n) {
    char *text = join_range(lines, 0, n, "\n");
    if (n) {
        char *t2 = xasprintf("%s\n", text);
        free(text);
        text = t2;
    }
    char *enc = json_quote(text);
    char *r = xasprintf("%s%s", at == AT_BEFORE ? IR_BEFORE : IR_AFTER, enc);
    free(enc);
    free(text);
    return r;
}

static const char *paste_line(place_t at) { return at == AT_BEFORE ? IR_PASTE_BEFORE : IR_PASTE_AFTER; }

/* Compile one block operation into the current section's IR. An empty Replace Block body that was closed deletes the
 * block; unclosed, it may be truncated output: a streaming preview skips it and a final payload fails. An Insert Block
 * body is the text to insert. The body of a body-less action (Delete, Cut, Paste) continues its selector: the lines the
 * file shows under the opening line, which the parser checks against the file. */
static bool compile_block(csecs_t *secs, int ba, place_t at, const char *selector, char *const *body, size_t nbody,
                          tail_t end, serr_t *err) {
    char *instruction;
    switch (ba) {
    case BA_DELETE: instruction = xstrdup(IR_BLOCK_REPLACE "\"\""); break;
    case BA_CUT: instruction = xstrdup(IR_CUT); break;
    case BA_PASTE: instruction = xstrdup(paste_line(at)); break;
    case BA_INSERT: {
        bool blank = true;
        for (size_t i = 0; i < nbody && blank; i++) blank = sl_blank(body[i]);
        if (end == TAIL_STREAMING && blank) return true;
        instruction = insert_ir(at, body, nbody);
        break;
    }
    default: {
        char *text = join_range(body, 0, nbody, "\n");
        if (!*text) {
            if (end == TAIL_STREAMING) {
                free(text);
                return true;
            }
            if (end == TAIL_FINAL) {
                free(text);
                *err = perr(BLOCK_REPLACE_EMPTY);
                return false;
            }
        }
        char *enc = json_quote(text);
        instruction = xasprintf(IR_BLOCK_REPLACE "%s", enc);
        free(enc);
        free(text);
    }
    }
    /* a body-less action's body continues its selector; the parser holds it to the file */
    size_t rs = 0, re = 0;
    if (ba == BA_DELETE || ba == BA_CUT || ba == BA_PASTE) {
        re = nbody;
        while (rs < re && sl_blank(body[rs])) rs++;
        while (re > rs && sl_blank(body[re - 1])) re--;
    }
    char *row;
    if (rs < re) {
        char *rows = join_range(body, rs, re, "\n");
        char *full = xasprintf("%s\n%s", selector, rows);
        char *enc = json_quote(full);
        row = xasprintf(IR_BLOCK IR_BLOCK_ROWS "%s", enc);
        free(enc);
        free(full);
        free(rows);
    } else {
        row = xasprintf(IR_BLOCK "%s", selector);
    }
    strvec_t *ir = section_ir(secs);
    strvec_push_own(ir, row);
    strvec_push_own(ir, instruction);
    return true;
}

/* the block selector an IR_BLOCK row carries (after its prefix), rows joined by \n; owned, NULL when undecodable */
static char *block_selector(const char *encoded) {
    if (str_starts(encoded, IR_BLOCK_ROWS)) return json_string(encoded + strlen(IR_BLOCK_ROWS));
    return xstrdup(encoded);
}

typedef struct {
    bool active;
    int act;
    place_t at;
    strvec_t lines;
} putbuf_t;

static void flush_compiled(csecs_t *secs, bool all, strvec_t *find_lines, putbuf_t *put) {
    size_t find_blanks = trailing_blank_count(find_lines->v, find_lines->n);
    strvec_t find = trim_blank(find_lines);
    strvec_clear(find_lines);
    bool empty = !find.n;
    if (empty && put->active && put->act == ACT_REPLACE)
        for (size_t i = 0; i < put->lines.n && empty; i++) empty = sl_blank(put->lines.v[i]);
    if (empty && (!put->active || put->act == ACT_REPLACE)) goto done;
    strvec_t *ir = section_ir(secs);
    strvec_push(ir, all ? SL_OPEN "*" : SL_OPEN);
    if (put->active && put->act == ACT_INSERT) {
        for (size_t i = 0; i < find.n; i++) strvec_push(ir, find.v[i]);
        strvec_push_own(ir, insert_ir(put->at, put->lines.v, put->lines.n));
        goto done;
    }
    if (put->active && (put->act == ACT_CUT || put->act == ACT_PASTE)) {
        for (size_t i = 0; i < find.n; i++) strvec_push(ir, find.v[i]);
        strvec_push(ir, put->act == ACT_CUT ? IR_CUT : paste_line(put->at));
        goto done;
    }
    {
        strvec_t p = {0};
        size_t put_blanks = 0;
        if (put->active) {
            p = trim_blank(&put->lines);
            put_blanks = trailing_blank_count(put->lines.v, put->lines.n);
        }
        if (!find.n) {
            for (size_t i = 0; i < p.n; i++) strvec_push(ir, p.v[i]);
        } else {
            for (size_t i = 0; i < find.n; i++) strvec_push(ir, find.v[i]);
            if (put->active) {
                strvec_push(ir, SL_PUT);
                for (size_t i = 0; i < p.n; i++) strvec_push(ir, p.v[i]);
                /* Find and Replace that differ only in their trailing blank lines change those lines; trimmed alike
                 * they would restate each other */
                if (strvec_same(&p, &find) && put_blanks != find_blanks)
                    strvec_push_own(ir, xasprintf(IR_BLANKS "%zu %zu", find_blanks, put_blanks));
            }
        }
        strvec_free(&p);
    }
done:
    strvec_free(&find);
    strvec_free(&put->lines);
    put->active = false;
}

/* whether the file of secs[section] has an operation in any of its sections */
static bool file_applies(const csecs_t *secs, size_t section) {
    const char *path = secs->v[section].path;
    for (size_t i = 0; i < secs->n; i++)
        if (!strcmp(secs->v[i].path, path) && secs->v[i].ir.n) return true;
    return false;
}

/* warns on the current file that its stray final Find is ignored, unless that file has no other operation */
static bool ignore_stray_find(csecs_t *secs) {
    if (!secs->n) return false;
    size_t current = secs->n - 1;
    bool applies = file_applies(secs, current);
    if (applies) strvec_push(&secs->v[current].warnings, IGNORED_CLOSED_FIND);
    return applies;
}

/* compile payload lines into per-file internal op streams */
static bool compile_sections(const strvec_t *lines, tail_t tail, bool recovered, csecs_t *secs, serr_t *err) {
    /* ST_CUT: the lines under a `*** Cut` that had no `*** Find`, the text it cuts */
    enum { ST_IDLE, ST_LEGACY, ST_FIND, ST_PUT, ST_CUT, ST_BLOCK } state = ST_IDLE;
    int b_ba = 0;
    place_t b_at = AT_BEFORE;
    char *b_sel = NULL;
    size_t b_start = 0;
    /* a `*** Replace` under a body-less `*** Replace Block` restated its action; another one is an error */
    bool b_restated = false;
    /* `all` holds for the file section (`*** Edit File: path all`), `find_all` for the operation (`*** Find all`) */
    bool all = false, find_all = false;
    strvec_t find_lines = {0};
    putbuf_t put = {0};
    size_t finds = 0;
    /* Finds without an action, dropped alone if their file has other operations: (section index, Find ordinal) */
    VEC(span_t) dropped = {0};
    bool ok = true;
    memset(secs, 0, sizeof *secs);

    for (size_t index = 0; index < lines->n && ok; index++) {
        const char *line = lines->v[index];
        hdr_t h;
        if (!parse_header(line, &h)) {
            switch (state) {
            case ST_PUT: strvec_push(&put.lines, line); break;
            case ST_FIND:
            case ST_LEGACY:
            case ST_CUT: strvec_push(&find_lines, line); break;
            case ST_IDLE:
                if (!sl_blank(line)) {
                    if (recovered) {
                        *err = perr("Expected a *** Find or block selector before edit text.");
                        ok = false;
                        break;
                    }
                    state = ST_LEGACY;
                    strvec_push(&find_lines, line);
                }
                break;
            default: break;
            }
            continue;
        }
        if (state == ST_CUT) {
            put.active = true;
            put.act = ACT_CUT;
            strvec_clear(&put.lines);
            flush_compiled(secs, all || find_all, &find_lines, &put);
            state = ST_IDLE;
            find_all = false;
        }
        if (state == ST_BLOCK) {
            size_t nbody = index - b_start;
            bool replace = !b_restated && b_ba == BA_REPLACE && h.kind == HD_ACTION && h.act == ACT_REPLACE;
            bool blank_body = true;
            for (size_t k = b_start; k < index && blank_body; k++) blank_body = sl_blank(lines->v[k]);
            if (replace && blank_body) {
                /* `*** Replace` restates the block's action; the replacement follows it */
                b_start = index + 1;
                b_restated = true;
                hdr_free(&h);
                continue;
            }
            if (replace) {
                /* the rows before `*** Replace` quote the old text from the opening line on, so header and rows are a
                 * `*** Find` of that text */
                csec_t *s = current_section(secs);
                s->headers = true;
                strvec_push(&s->warnings, QUOTED_BLOCK_BODY);
                strvec_push(&find_lines, b_sel);
                for (size_t k = b_start; k < index; k++) strvec_push(&find_lines, lines->v[k]);
                state = ST_FIND;
            } else if (!compile_block(secs, b_ba, b_at, b_sel, lines->v + b_start, nbody, TAIL_CLOSED, err)) {
                ok = false;
            } else if (h.kind == HD_ACTION) {
                *err = PERRF("Invalid block edit: %s already names its action. Start a new selector before %s.",
                             ba_header(b_ba, b_at), act_header(h.act, h.at));
                ok = false;
            }
            free(b_sel);
            b_sel = NULL;
            if (!ok) {
                hdr_free(&h);
                break;
            }
        } else if (h.kind != HD_ACTION) {
            if (state == ST_FIND && !finish_find(&find_lines, false)) {
                if (!secs->n) {
                    *err = missing_action(lines, finds);
                    ok = false;
                    hdr_free(&h);
                    break;
                }
                strvec_clear(&find_lines);
                span_t d = {secs->n - 1, finds};
                vec_push(&dropped, d);
            }
            flush_compiled(secs, all || find_all, &find_lines, &put);
        }
        switch (h.kind) {
        case HD_EDIT:
            state = ST_IDLE;
            if (h.path) {
                csec_t s = {h.path, {0}, {0}, false};
                h.path = NULL;
                vec_push(secs, s);
            }
            all = h.all;
            find_all = false;
            hdr_free(&h);
            continue;
        case HD_FIND:
            finds++;
            current_section(secs)->headers = true;
            state = ST_FIND;
            find_all = h.all;
            hdr_free(&h);
            continue;
        case HD_BLOCK:
            if (all) {
                *err = perr(BLOCK_ALL_ERROR);
                ok = false;
                hdr_free(&h);
                break;
            }
            state = ST_BLOCK;
            b_ba = h.ba;
            b_at = h.at;
            b_sel = h.sel;
            h.sel = NULL;
            b_start = index + 1;
            b_restated = false;
            find_all = false;
            hdr_free(&h);
            continue;
        case HD_INVALID:
            *err = perr(h.invalid);
            ok = false;
            hdr_free(&h);
            break;
        default: break;
        }
        if (!ok) break;
        /* HD_ACTION */
        const char *next_row = NULL;
        bool rest_blank = true; /* the rest of the payload is blank or end markers */
        for (size_t k = index + 1; k < lines->n && rest_blank; k++) {
            if (sl_blank(lines->v[k])) continue;
            if (!next_row) next_row = lines->v[k];
            rest_blank = is_envelope_end_trim(lines->v[k]);
        }
        bool find_blank = true;
        for (size_t k = 0; k < find_lines.n && find_blank; k++) find_blank = sl_blank(find_lines.v[k]);
        if (h.act == ACT_CUT && next_row && header_kind(next_row) == HD_NONE &&
            (state == ST_IDLE || state == ST_PUT || (state == ST_FIND && find_blank))) {
            /* `*** Cut` above the lines it cuts reads as `*** Find`, those lines, and `*** Cut`; it closes the
             * operation before it */
            flush_compiled(secs, all || find_all, &find_lines, &put);
            current_section(secs)->headers = true;
            state = ST_CUT;
            continue;
        }
        if (put.active) {
            bool complete = false;
            for (size_t k = 0; k < put.lines.n && !complete; k++) complete = !sl_blank(put.lines.v[k]);
            if (put.act == ACT_INSERT && h.act == ACT_INSERT && put.at != h.at) {
                /* `*** Insert Before` and `*** Insert After` under one `*** Find` wrap it: two insertions at the same
                 * anchor */
                strvec_t anchor = strvec_slice(find_lines.v, 0, find_lines.n);
                flush_compiled(secs, all || find_all, &find_lines, &put);
                strvec_free(&find_lines);
                find_lines = anchor;
                state = ST_FIND;
            } else if ((h.act == ACT_REPLACE || h.act == ACT_INSERT) && complete && rest_blank) {
                /* a bare action header ending the payload after a complete operation adds nothing to it */
                strvec_push_own(&current_section(secs)->warnings,
                                xasprintf("Ignored the %s ending the payload: it had no text, and the operation before "
                                          "it already had its action.",
                                          act_header(h.act, h.at)));
                break;
            } else {
                *err = conflicting_operators(act_header(put.act, put.at), act_header(h.act, h.at));
                ok = false;
                break;
            }
        }
        if (recovered && (state != ST_FIND || find_blank)) {
            *err = perr("An edit action needs its own nonempty *** Find selector.");
            ok = false;
            break;
        }
        put.active = true;
        put.act = h.act;
        put.at = h.at;
        strvec_clear(&put.lines);
        if (h.act == ACT_CUT || h.act == ACT_PASTE) {
            /* body-less: the operation is complete at its header */
            flush_compiled(secs, all || find_all, &find_lines, &put);
            state = ST_IDLE;
            find_all = false;
        } else {
            state = ST_PUT;
        }
    }
    if (ok) {
        bool streaming = tail == TAIL_STREAMING;
        if (state == ST_CUT) {
            put.active = true;
            put.act = ACT_CUT;
            strvec_clear(&put.lines);
        }
        if (state == ST_BLOCK) {
            ok = compile_block(secs, b_ba, b_at, b_sel, lines->v + b_start, lines->n - b_start, tail, err);
        } else {
            if (state == ST_FIND && !finish_find(&find_lines, streaming)) {
                if (tail != TAIL_CLOSED || !ignore_stray_find(secs)) {
                    if (!secs->n) {
                        *err = missing_action(lines, finds);
                        ok = false;
                    } else {
                        span_t d = {secs->n - 1, finds};
                        vec_push(&dropped, d);
                    }
                }
                strvec_clear(&find_lines);
            }
            if (ok) flush_compiled(secs, all || find_all, &find_lines, &put);
        }
    }
    /* a Find without an action is dropped alone while its file has another operation to apply; otherwise the payload
     * fails on it */
    for (size_t i = 0; ok && i < dropped.n; i++) {
        size_t section = dropped.v[i].a, ordinal = dropped.v[i].b;
        if (!file_applies(secs, section)) {
            *err = missing_action(lines, ordinal);
            ok = false;
            break;
        }
        strvec_push_own(&secs->v[section].warnings,
                        xasprintf("Ignored *** Find %zu of %zu: it has no *** Replace or other action. The other "
                                  "operations were applied; to also change that text, send its *** Find again with an "
                                  "action.",
                                  ordinal, find_count(lines)));
    }
    free(b_sel);
    strvec_free(&find_lines);
    strvec_free(&put.lines);
    vec_free(&dropped);
    if (!ok) csecs_free(secs);
    return ok;
}

/* header_path: a header's path as written, JSON-quoted when it would not read back as itself */
static char *header_path(const char *path) {
    char *t = sl_trim(path);
    bool quote = strcmp(t, path) != 0 || path[0] == '"' || strpbrk(path, "\n\r") || !strcasecmp(path, "all");
    free(t);
    if (!quote) {
        size_t n = strlen(path), after = SIZE_MAX;
        for (size_t i = 0; i < n;) {
            uint32_t cp;
            int k = utf8_decode(path + i, n - i, &cp);
            if (sl_ws(cp)) after = i + (size_t)k;
            i += (size_t)k;
        }
        quote = after != SIZE_MAX && !strcasecmp(path + after, "all");
    }
    return quote ? json_quote(path) : xstrdup(path);
}

static bool is_wrapper_row(const char *trimmed) {
    return !strcmp(trimmed, "*** Begin") || !strcmp(trimmed, "*** Input") || !strcmp(trimmed, "*** Start Patch");
}

/* the first nonblank line after `index`, trimmed (owned), NULL when none */
static char *next_nonblank(const strvec_t *lines, size_t index) {
    for (size_t k = index + 1; k < lines->n; k++)
        if (!sl_blank(lines->v[k])) return sl_trim(lines->v[k]);
    return NULL;
}

/* Only an explicit tool payload starting in the recovered dialect opts into its aliases. A canonical file's
 * Find/Replace/Insert bodies are source text, not places to discover new targets. */
static bool tool_lines(const char *input, bool partial, strvec_t *out, bool *recovered, serr_t *err) {
    strvec_t lines = sl_lines(input);
    *recovered = false;
    size_t first = 0;
    while (first < lines.n && sl_blank(lines.v[first])) first++;
    if (first == lines.n || !str_starts(sl_trim_start(lines.v[first]), "***")) {
        *out = lines;
        return true;
    }
    char *ft = sl_trim(lines.v[first]);
    bool wrapper = is_wrapper_row(ft);
    size_t start = first;
    if (wrapper || !strcmp(ft, "*** Begin Patch")) {
        start = first + 1;
        while (start < lines.n && sl_blank(lines.v[start])) start++;
    }
    free(ft);
    bool rec = wrapper || (start < lines.n && has_file_alias(lines.v[start]));
    static const char INVALID[] =
        "Expected an explicit file target followed by a sloppy selector. Use *** Edit File: path and *** Find.";
    static const char MIXED[] = "Do not mix sloppy selectors and patch hunks or file actions in one edit.";
    const char *fail = NULL;
    if (rec) {
        if (!(start < lines.n && (has_file_alias(lines.v[start]) || header_edit_path(lines.v[start])))) fail = INVALID;
        if (!fail) {
            if (start != first) strvec_set(&lines, first, xstrdup(""));
            size_t end = lines.n;
            while (end > 0 && sl_blank(lines.v[end - 1])) end--;
            if (end > 0 && (trimmed_is(lines.v[end - 1], "*** End") || trimmed_is(lines.v[end - 1], "*** End Patch"))) {
                for (size_t k = end - 1; k < lines.n; k++) free(lines.v[k]);
                lines.n = end - 1;
            }
        }
    }
    bool body_closers = false, literal_body = false;
    for (size_t index = start; index < lines.n && !fail; index++) {
        char *line = sl_trim(lines.v[index]);
        if (rec && str_starts(line, "@@")) {
            fail = MIXED;
            free(line);
            break;
        }
        if (!str_starts(line, "***")) {
            free(line);
            continue;
        }
        hdr_t h;
        if (!rec && parse_header(line, &h)) {
            literal_body = header_literal_body(&h);
            hdr_free(&h);
            free(line);
            continue;
        }
        if (rec && is_wrapper_row(line)) {
            fail = INVALID;
            free(line);
            break;
        }
        char *next = next_nonblank(&lines, index);
        int nk = next ? header_kind(next) : HD_NONE;
        bool selector = nk == HD_FIND || nk == HD_BLOCK;
        char *alias = file_alias(line);
        if (foreign_action(line)) {
            if (rec || selector || (!literal_body && next && (next[0] == '+' || next[0] == '@'))) fail = MIXED;
        } else if (!rec) {
            /* could be a second target, not a literal row: never apply its selector to the preceding canonical file */
            if (alias && (selector || (!literal_body && next && str_starts(next, "@@")))) fail = MIXED;
        } else if (alias) {
            /* a trailing " all" in an Update File path is part of the path, not an all-matches instruction */
            char *path = alias[0] == '"' ? json_string(alias) : xstrdup(alias);
            if (!path || !*path || (!partial && !selector)) fail = INVALID;
            else {
                char *hp = header_path(path);
                strvec_set(&lines, index, xasprintf("*** Edit File: %s", hp));
                free(hp);
            }
            free(path);
        } else if (header_kind(line) == HD_EDIT) {
            if (!header_edit_path(line) || (!partial && !selector)) fail = INVALID;
        } else {
            bool closer = false;
            if ((!strcmp(line, "*** End") || !strcmp(line, "*** End Patch")) && selector) {
                for (size_t k = index; k-- > 0;) {
                    hdr_t p;
                    if (!parse_header(lines.v[k], &p)) continue;
                    closer = (p.kind == HD_ACTION && (p.act == ACT_REPLACE || p.act == ACT_INSERT)) ||
                             (p.kind == HD_BLOCK && p.ba == BA_REPLACE);
                    hdr_free(&p);
                    break;
                }
            }
            /* the model closed each replacement, not the file: the envelope pass removes the marker */
            if (closer) body_closers = true;
            else if (envelope_line(line) || is_envelope_end(line)) fail = MIXED;
        }
        free(alias);
        free(next);
        free(line);
    }
    if (fail) {
        *err = perr(fail);
        strvec_free(&lines);
        return false;
    }
    *recovered = rec;
    *out = rec && !body_closers ? lines : clean_envelope(lines);
    return true;
}

static void drop_leading_blank(strvec_t *v) {
    size_t s = 0;
    while (s < v->n && sl_blank(v->v[s])) s++;
    for (size_t i = 0; i < s; i++) free(v->v[i]);
    if (s) memmove(v->v, v->v + s, (v->n - s) * sizeof(char *));
    v->n -= s;
}

static void drop_trailing_blank(strvec_t *v) {
    while (v->n && sl_blank(v->v[v->n - 1])) free(v->v[--v->n]);
}

/* every declared section, including targets without operations */
static bool all_sections(const char *input, bool streaming, sloppy_sections_t *out, serr_t *err) {
    memset(out, 0, sizeof *out);
    strvec_t lines;
    bool recovered = false;
    if (!tool_lines(input, streaming, &lines, &recovered, err)) return false;
    drop_leading_blank(&lines);
    if (!lines.n || !header_edit_path(lines.v[0])) {
        strvec_free(&lines);
        return true;
    }
    csecs_t secs;
    bool ok = compile_sections(&lines, tail_of(input, streaming), recovered, &secs, err);
    strvec_free(&lines);
    if (!ok) return false;
    csecs_t merged = {0};
    for (size_t i = 0; i < secs.n; i++) {
        csec_t *s = &secs.v[i];
        if (!*s->path) continue;
        size_t k = 0;
        while (k < merged.n && strcmp(merged.v[k].path, s->path) != 0) k++;
        if (k == merged.n) {
            csec_t m = {xstrdup(s->path), {0}, {0}, false};
            vec_push(&merged, m);
        }
        csec_t *m = &merged.v[k];
        for (size_t j = 0; j < s->ir.n; j++) strvec_push(&m->ir, s->ir.v[j]);
        for (size_t j = 0; j < s->warnings.n; j++) strvec_push(&m->warnings, s->warnings.v[j]);
        m->headers |= s->headers;
    }
    csecs_free(&secs);
    for (size_t i = 0; i < merged.n; i++) {
        csec_t *m = &merged.v[i];
        strvec_t ir = {0};
        csec_into_ir(m, &ir);
        sloppy_section_t sec;
        memset(&sec, 0, sizeof sec);
        sec.path = m->path;
        sec.body = strvec_join(&ir, "\n");
        sec.warnings = m->warnings;
        m->path = NULL;
        memset(&m->warnings, 0, sizeof m->warnings);
        strvec_free(&ir);
        vec_push(out, sec);
    }
    csecs_free(&merged);
    return true;
}

bool sloppy_split_sections(const char *input, sloppy_sections_t *out, char **err) {
    *err = NULL;
    serr_t e = {0};
    if (!all_sections(input, false, out, &e)) {
        *err = e.msg;
        return false;
    }
    size_t w = 0;
    for (size_t i = 0; i < out->n; i++) {
        if (*out->v[i].body) out->v[w++] = out->v[i];
        else {
            free(out->v[i].path);
            free(out->v[i].body);
            strvec_free(&out->v[i].warnings);
        }
    }
    out->n = w;
    return true;
}

void sloppy_sections_free(sloppy_sections_t *s) {
    for (size_t i = 0; i < s->n; i++) {
        free(s->v[i].path);
        free(s->v[i].body);
        strvec_free(&s->v[i].warnings);
    }
    vec_free(s);
}

/* file targets visible before their selectors have actions; a path is not evidence of an executable edit */
static void declared_paths(const char *input, strvec_t *paths) {
    strvec_t lines;
    bool rec;
    serr_t e = {0};
    if (!tool_lines(input, true, &lines, &rec, &e)) {
        sl_err_free(&e);
        return;
    }
    size_t s = 0;
    while (s < lines.n && sl_blank(lines.v[s])) s++;
    if (s < lines.n && header_edit_path(lines.v[s])) {
        for (size_t i = s; i < lines.n; i++) {
            hdr_t h;
            if (!parse_header(lines.v[i], &h)) continue;
            if (h.kind == HD_EDIT && h.path && !strvec_contains(paths, h.path)) strvec_push(paths, h.path);
            hdr_free(&h);
        }
    }
    strvec_free(&lines);
}

/* ======================================================================================
 * update-only foreign patches (update_patch.rs)
 * A foreign update hunk must not pass through sloppy's marker recovery or Codex's first-match placement: the whole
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
    if (i < lines.n && !strcmp(lines.v[i], "*** Begin Patch")) i++;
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
        const char *header = i < lines.n ? lines.v[i++] : "";
        if (!strcmp(header, UP_END)) {
            bool rest_blank = true;
            for (size_t k = i; k < lines.n && rest_blank; k++) rest_blank = sl_blank(lines.v[k]);
            if (rest_blank) {
                rc = 0;
                break;
            }
            i = lines.n; /* `all` consumed the rest */
        }
        const char *path = str_starts(header, UP_UPDATE) ? header + strlen(UP_UPDATE) : NULL;
        if (path) {
            char *t = sl_trim(path);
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
    if (all_sections(input, false, &secs, &e)) {
        for (size_t i = 0; i < secs.n; i++) strvec_push(paths, secs.v[i].path);
        sloppy_sections_free(&secs);
    } else {
        sl_err_free(&e);
        declared_paths(input, paths);
    }
}

/* ======================================================================================
 * payloads written as text (extract_inline_sloppy_regions, recoverInlineSloppyEdit)
 * ====================================================================================== */

void sloppy_inline_regions(const char *text, sloppy_regions_t *out) {
    memset(out, 0, sizeof(*out));
    if (!strstr(text, "***")) return;
    size_t text_len = strlen(text);
    strvec_t lines = {0};
    sizes_t starts = {0};
    for (const char *p = text;;) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        strvec_push_own(&lines, xstrndup(p, n));
        vec_push(&starts, (size_t)(p - text));
        if (!nl) break;
        p = nl + 1;
    }
    bool in_fence = false;
    size_t index = 0;
    while (index < lines.n) {
        const char *line = lines.v[index];
        if (is_fence_line(line)) {
            in_fence = !in_fence;
            index++;
            continue;
        }
        if (in_fence || !header_edit_path(line)) {
            index++;
            continue;
        }
        size_t last = index, scan = index + 1;
        bool collecting_body = false;
        while (scan < lines.n) {
            if (is_envelope_end_trim(lines.v[scan])) break;
            hdr_t h;
            if (!parse_header(lines.v[scan], &h)) {
                if (!collecting_body) {
                    if (sl_blank(lines.v[scan])) {
                        scan++;
                        continue;
                    }
                    break;
                }
                last = scan++;
                continue;
            }
            /* keep stray body rows on a structural action: the pipeline must report them rather than applying a
             * truncated deletion or move. The lines under a `*** Cut` are the text it cuts. */
            collecting_body = !(h.kind == HD_EDIT || (h.kind == HD_ACTION && h.act == ACT_PASTE));
            hdr_free(&h);
            last = scan++;
        }
        sb_t payload = SB_INIT;
        for (size_t i = index; i <= last; i++) {
            if (i > index) sb_putc(&payload, '\n');
            sb_append(&payload, lines.v[i]);
        }
        /* a literal blank body row immediately before an envelope still has a terminator */
        if (collecting_body && last + 1 < lines.n && (!strcmp(lines.v[last], "") || !strcmp(lines.v[last], "\r")))
            sb_putc(&payload, '\n');
        char *body = sb_detach(&payload);
        /* a payload the parser rejects is not an inline region, except recognizable header errors */
        sloppy_sections_t secs;
        char *err = NULL;
        bool parsed = sloppy_split_sections(body, &secs, &err);
        bool recognized = parsed ? secs.n > 0 : err && is_header_pair_error(err);
        if (parsed) sloppy_sections_free(&secs);
        free(err);
        if (recognized) {
            sloppy_region_t r = {.start = starts.v[index],
                                 .end = MIN(starts.v[last] + strlen(lines.v[last]) + 1, text_len),
                                 .payload = body};
            vec_push(out, r);
        } else {
            free(body);
        }
        index = MAX(scan, last + 1);
    }
    strvec_free(&lines);
    vec_free(&starts);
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

int sloppy_recover_inline(json_t *message) {
    json_t *content = json_get_arr(message, "content");
    if (!content || !str_eq(json_get_str(message, "stopReason"), "stop")) return 0;
    json_t *block;
    json_arr_foreach(content, bi, block) {
        if (str_eq(json_get_str(block, "type"), "toolCall")) return 0;
    }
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
    json_t *call = json_obj();
    json_set_str(call, "type", "toolCall");
    char *id = mint_tool_call_id();
    json_set_str(call, "id", id);
    free(id);
    json_set_str(call, "name", "edit");
    json_t *args = json_obj();
    json_set_str(args, "input", sb_cstr(&input));
    json_set(call, "arguments", args);
    json_set_str(call, "rawBlock", sb_cstr(&input));
    sb_free(&input);
    json_push(content, call);
    return recovered;
}

/* ======================================================================================
 * op-stream normalization
 * ====================================================================================== */

enum { OPENER_NONE, OPENER_SINGLE, OPENER_ALL, OPENER_BLOCK };

static int parse_opener(const char *line) {
    if (str_starts(line, IR_BLOCK)) return OPENER_BLOCK;
    char *t = sl_trim(line);
    int r = !strcmp(t, SL_OPEN) ? OPENER_SINGLE : !strcmp(t, SL_OPEN "*") ? OPENER_ALL : OPENER_NONE;
    free(t);
    return r;
}

/* a positive decimal ordinal after an internal control marker (borrowed), NULL otherwise */
static const char *control_ordinal(const char *line, const char *marker) {
    if (!str_starts(line, marker)) return NULL;
    const char *o = line + strlen(marker);
    if (*o < '1' || *o > '9') return NULL;
    for (const char *p = o + 1; *p; p++)
        if (!isdigit((unsigned char)*p)) return NULL;
    return o;
}

static bool is_ordinal_opener(const char *line) {
    char *t = sl_trim(line);
    bool r = control_ordinal(t, SL_OPEN) != NULL;
    free(t);
    return r;
}

static bool is_outer_fence(const char *line) {
    if (!str_starts(line, "```")) return false;
    char *label = xstrndup(line + 3, sl_trim_end_len(line + 3));
    static const char *const tags[] = {"text", "xml", "html", "typescript", "ts", "tsx", "javascript", "js"};
    bool r = !*label;
    for (size_t i = 0; i < ARRAY_LEN(tags) && !r; i++) r = !strcasecmp(label, tags[i]);
    free(label);
    return r;
}

/* splits a glued control such as `«*   source` into its marker and body (borrowed) */
static const char *glued_control(const char *line, const char **body) {
    const char *l = line;
    while (*l == ' ' || *l == '\t') l++;
    const char *marker = str_starts(l, SL_OPEN "*") ? SL_OPEN "*"
                         : str_starts(l, SL_OPEN)   ? SL_OPEN
                         : str_starts(l, SL_PUT)    ? SL_PUT
                                                    : NULL;
    if (!marker) return NULL;
    const char *b = l + strlen(marker);
    const char *text = header_gap(b);
    if (!text || !*text || sl_ws(sl_first_cp(text)) || strchr(text, '\n')) return NULL;
    *body = b;
    return marker;
}

/* normalize section headers or internal IR into a canonical op stream */
static bool normalize_section(const char *input, bool streaming, char **out, serr_t *err) {
    strvec_t lines = clean_envelope(sl_lines(input));
    drop_leading_blank(&lines);
    if (lines.n) {
        char *t = sl_trim(lines.v[0]);
        bool fence = is_outer_fence(t);
        free(t);
        if (fence) {
            strvec_remove(&lines, 0);
            drop_trailing_blank(&lines);
            if (lines.n && trimmed_is(lines.v[lines.n - 1], "```")) free(lines.v[--lines.n]);
        }
    }
    bool headers = false;
    for (size_t i = 0; i < lines.n && !headers; i++) headers = header_kind(lines.v[i]) != HD_NONE;
    if (headers) {
        /* section warnings have no way out of this pass, so no Find is ignored */
        csecs_t secs;
        if (!compile_sections(&lines, streaming ? TAIL_STREAMING : TAIL_FINAL, false, &secs, err)) {
            strvec_free(&lines);
            return false;
        }
        strvec_clear(&lines);
        for (size_t i = 0; i < secs.n; i++) csec_into_ir(&secs.v[i], &lines);
        csecs_free(&secs);
    } else {
        strvec_t split = {0};
        for (size_t i = 0; i < lines.n; i++) {
            const char *body = NULL;
            const char *marker = glued_control(lines.v[i], &body);
            if (marker) {
                strvec_push(&split, marker);
                strvec_push(&split, body);
            } else {
                strvec_push(&split, lines.v[i]);
            }
        }
        strvec_free(&lines);
        lines = split;
    }
    drop_leading_blank(&lines);
    drop_trailing_blank(&lines);
    *out = strvec_join(&lines, "\n");
    strvec_free(&lines);
    return true;
}

/* ======================================================================================
 * numbered copies and tool-output notices
 * ====================================================================================== */

/* splits a numbered output row such as ` 12:source` into number and body (borrowed), NULL when not numbered */
static const char *numbered_line(const char *line, const char **number, size_t *nlen) {
    const char *t = sl_trim_start(line);
    size_t n;
    const char *rest = scan_digits(t, &n);
    if (!rest) return NULL;
    rest = sl_trim_start(rest);
    if (*rest != ':' && *rest != '|') return NULL;
    if (number) *number = t;
    if (nlen) *nlen = n;
    return rest + 1;
}

static bool is_numbered_literal(const char *line) {
    const char *body = numbered_line(line, NULL, NULL);
    if (!body) return false;
    unsigned char c = (unsigned char)*sl_trim_start(body);
    return isdigit(c) || c == '"' || c == '\'' || c == '`';
}

/* line number of a row copied from numbered tool output; 0 when the row is code that merely starts with a number */
static size_t copied_line_number(const char *line) {
    const char *number;
    size_t n;
    const char *body = numbered_line(line, &number, &n);
    if (!body || *body == ':' || *body == '|' || *body == '=') return 0;
    if (n > 19) {
        char *d = xstrndup(number, n);
        errno = 0;
        unsigned long long v = strtoull(d, NULL, 10);
        bool over = errno == ERANGE;
        free(d);
        return over ? 0 : (size_t)v;
    }
    size_t v = 0;
    for (size_t i = 0; i < n; i++) v = v * 10 + (size_t)(number[i] - '0');
    return v;
}

static bool is_showing_lines(const char *line) {
    size_t n = strlen(line);
    if (n < 2 || line[0] != '[' || line[n - 1] != ']') return false;
    char *body = xstrndup(line + 1, n - 2);
    const char *rest = scan_keyword(body, "Showing lines");
    if (!rest) {
        const char *count = str_starts(body, SL_GAP) ? body + strlen(SL_GAP) : str_starts(body, "...") ? body + 3 : NULL;
        const char *after = count ? scan_digits(count, NULL) : NULL;
        rest = after ? scan_keyword(after, "ln elided") : NULL;
    }
    bool r = rest && ends_word(rest) && !strchr(rest, '\n');
    free(body);
    return r;
}

static bool is_elided_line(const char *line) {
    const char *rest = scan_digits(line, NULL);
    if (!rest) return false;
    if (*rest == '-') {
        rest = scan_digits(rest + 1, NULL);
        if (!rest) return false;
    }
    if (*rest != ':') return false;
    char *m = sl_trim(rest + 1);
    bool r = !strcmp(m, SL_GAP) || !strcmp(m, "...");
    free(m);
    return r;
}

/* strips the trailing notice word and one required whitespace separator: the kept length, or SIZE_MAX */
static size_t notice_tail(const char *line, size_t len, const char *word) {
    size_t w = strlen(word);
    if (len < w || ((unsigned char)line[len - w] & 0xC0) == 0x80) return SIZE_MAX;
    if (strncasecmp(line + len - w, word, w) != 0) return SIZE_MAX;
    size_t rest = len - w;
    if (!rest) return SIZE_MAX;
    size_t b = cp_back(line, rest);
    uint32_t cp;
    utf8_decode(line + b, rest - b, &cp);
    return sl_ws(cp) ? b : SIZE_MAX;
}

static const char *strip_one_ws(const char *s) {
    if (!*s) return NULL;
    uint32_t cp;
    int k = utf8_decode(s, strlen(s), &cp);
    return sl_ws(cp) ? s + k : NULL;
}

/* recognizes the `[more lines in file. use … to continue]` notice */
static bool is_read_more_notice(const char *line) {
    if (*line != '[') return false;
    const char *rest = sl_trim_start(line + 1);
    const char *after = scan_digits(rest, NULL);
    if (after && !(rest = scan_space(after))) return false;
    if (!(rest = scan_keyword(rest, "more")) || !(rest = scan_space(rest))) return false;
    if (!(rest = scan_keyword(rest, "line"))) return false;
    const char *s = scan_keyword(rest, "s");
    if (!(rest = scan_space(s ? s : rest))) return false;
    if (!(rest = scan_keyword(rest, "in"))) return false;
    const char *after_in = strip_one_ws(rest);
    if (!after_in) return false;
    size_t bc = notice_tail(after_in, strlen(after_in), "continue]");
    if (bc == SIZE_MAX) return false;
    bc -= sl_trail_ws(after_in, bc);
    size_t bt = notice_tail(after_in, bc, "to");
    if (bt == SIZE_MAX) return false;
    char *before_to = xstrndup(after_in, bt);
    bool hit = false;
    for (const char *d = strchr(before_to, '.'); d && !hit; d = strchr(d + 1, '.')) {
        if (d == before_to) continue;
        const char *r = scan_space(d + 1);
        if (r) r = scan_keyword(r, "use");
        if (r) r = strip_one_ws(r);
        hit = r && *r;
    }
    free(before_to);
    return hit;
}

/* a notice or fold row of tool output, never file text */
static bool is_read_notice(const char *line) {
    char *t = sl_trim(line);
    bool r = is_showing_lines(t) || is_read_more_notice(t) || is_elided_line(t);
    free(t);
    return r;
}

/* every row of file text carries an ascending line-number prefix */
static bool numbered_copy(char *const *lines, size_t n) {
    size_t prev = 0, count = 0;
    for (size_t i = 0; i < n; i++) {
        if (sl_blank(lines[i]) || is_read_notice(lines[i])) continue;
        size_t num = copied_line_number(lines[i]);
        if (!num) return false;
        if (count && !(prev < num)) return false;
        prev = num;
        count++;
    }
    return count > 0;
}

static char *marker_line_content(const char *line, const char *marker) {
    size_t ind = 0;
    while (line[ind] == ' ' || line[ind] == '\t') ind++;
    if (!str_starts(line + ind, marker)) return NULL;
    return xasprintf("%.*s%s", (int)ind, line, line + ind + strlen(marker));
}

static bool is_marker_line(const char *line, const char *marker) {
    char *c = marker_line_content(line, marker);
    free(c);
    return c != NULL;
}

static char *normalize_block(char *const *lines, size_t n, side_t side) {
    bool rewrite = side != SIDE_FIND;
    strvec_t cleaned = {0};
    for (size_t i = 0; i < n; i++)
        if (!is_read_notice(lines[i])) strvec_push(&cleaned, lines[i]);
    if (!rewrite)
        for (size_t i = 0; i < cleaned.n; i++)
            if (sl_blank(cleaned.v[i])) strvec_set(&cleaned, i, xstrdup(""));
    drop_trailing_blank(&cleaned);
    bool has_non_blank = false, numbered_literals = true, all_plus = true;
    for (size_t i = 0; i < cleaned.n; i++) {
        if (sl_blank(cleaned.v[i])) continue;
        has_non_blank = true;
        numbered_literals &= is_numbered_literal(cleaned.v[i]);
        all_plus &= cleaned.v[i][0] == '+';
    }
    numbered_literals &= has_non_blank;
    all_plus &= has_non_blank;
    bool numbered_lines = side != SIDE_REPLACE && numbered_copy(cleaned.v, cleaned.n);
    if (numbered_lines && !numbered_literals)
        for (size_t i = 0; i < cleaned.n; i++) {
            const char *body = numbered_line(cleaned.v[i], NULL, NULL);
            if (body) strvec_set(&cleaned, i, xstrdup(body));
        }
    if (rewrite) {
        if (cleaned.n && trimmed_is(cleaned.v[0], "//")) strvec_remove(&cleaned, 0);
        bool any_rem = false, any_add = false;
        for (size_t i = 0; i < cleaned.n; i++) {
            any_rem |= is_marker_line(cleaned.v[i], SL_REMOVE);
            any_add |= is_marker_line(cleaned.v[i], SL_ADD);
        }
        if (any_rem && any_add)
            for (size_t i = cleaned.n; i-- > 0;)
                if (is_marker_line(cleaned.v[i], SL_REMOVE)) strvec_remove(&cleaned, i);
        for (size_t i = 0; i < cleaned.n; i++) {
            char *s = marker_line_content(cleaned.v[i], SL_ADD);
            if (s) strvec_set(&cleaned, i, s);
        }
        bool has_old = false, has_new = false;
        for (size_t i = 0; i < cleaned.n; i++) {
            has_old |= cleaned.v[i][0] == '-' && !str_starts(cleaned.v[i], "---");
            has_new |= cleaned.v[i][0] == '+' && !str_starts(cleaned.v[i], "+++");
        }
        if ((has_old && has_new) || all_plus) {
            strvec_t kept = {0};
            for (size_t i = 0; i < cleaned.n; i++) {
                const char *l = cleaned.v[i];
                if (has_old && has_new && (l[0] == '-' || str_starts(l, "+++"))) continue;
                strvec_push(&kept, l[0] == '+' ? l + 1 : l);
            }
            char *r = strvec_join(&kept, "\n");
            strvec_free(&kept);
            strvec_free(&cleaned);
            return r;
        }
    }
    char *r = strvec_join(&cleaned, "\n");
    strvec_free(&cleaned);
    return r;
}

static char *normalize_find(char *const *lines, size_t n) { return normalize_block(lines, n, SIDE_FIND); }

static char *normalize_replace(char *const *rewrite, size_t nr, char *const *find, size_t nf) {
    return normalize_block(rewrite, nr, numbered_copy(find, nf) ? SIDE_REPLACE_NUMBERED : SIDE_REPLACE);
}

/* ======================================================================================
 * legacy separator recoveries
 * ====================================================================================== */

static bool recover_missing_separator(const strvec_t *lines, const char *content, char **pattern_out, char **rewrite_out) {
    char *joined = strvec_join(lines, "\n");
    bool diff = sl_is_diff_shaped(joined);
    free(joined);
    if (diff) return false;
    strvec_t pats = {0}, rws = {0};
    for (size_t split = 1; split < lines->n; split++) {
        size_t rs = split;
        while (rs < lines->n && sl_blank(lines->v[rs])) rs++;
        if (rs >= lines->n) continue;
        char *pattern = normalize_find(lines->v, split);
        char *rewrite = normalize_replace(lines->v + rs, lines->n - rs, lines->v, split);
        char *nogap = str_replace(rewrite, SL_GAP, "");
        bool skip = utf16_len(pattern) < 4 || sl_blank(nogap);
        free(nogap);
        if (!skip) {
            strvec_t rl = sl_split(rewrite);
            for (size_t i = 0; i < rl.n && !skip; i++) {
                if (sl_blank(rl.v[i])) continue;
                char *t = sl_trim(rl.v[i]);
                char *g = str_replace(t, SL_GAP, "");
                skip = !*g;
                free(g);
                free(t);
            }
            strvec_free(&rl);
        }
        if (!skip) {
            const char *occ = strstr(content, pattern);
            skip = !occ || str_count(content, pattern) != 1;
            if (!skip) {
                char *through = normalize_find(lines->v, rs + 1);
                skip = str_starts(occ, through);
                free(through);
            }
        }
        if (!skip) {
            bool dup = false;
            for (size_t i = 0; i < pats.n && !dup; i++) dup = !strcmp(pats.v[i], pattern) && !strcmp(rws.v[i], rewrite);
            if (!dup) {
                strvec_push(&pats, pattern);
                strvec_push(&rws, rewrite);
            }
        }
        free(pattern);
        free(rewrite);
    }
    bool ok = pats.n == 1;
    if (ok) {
        *pattern_out = xstrdup(pats.v[0]);
        *rewrite_out = xstrdup(rws.v[0]);
    }
    strvec_free(&pats);
    strvec_free(&rws);
    return ok;
}

/* one match/rewrite pair is a plausible recovered edit: the match exists, the rewrite does not yet */
static bool recovered_pair_ok(const strvec_t *lines, size_t ma, size_t mb, size_t ra, size_t rb, const char *ncontent) {
    char *mblock = normalize_find(lines->v + ma, mb - ma);
    char *rblock = normalize_replace(lines->v + ra, rb - ra, lines->v + ma, mb - ma);
    char *nm = sl_norm(mblock), *nr = sl_norm(rblock);
    bool sel = false;
    for (size_t i = ra; i < rb && !sel; i++) sel = has_char(lines->v[i], SL_SEL_OPEN);
    bool ok = *nm && *nr && !sel && strstr(ncontent, nm) && !strstr(ncontent, nr);
    free(mblock);
    free(rblock);
    free(nm);
    free(nr);
    return ok;
}

static bool recover_alternating_separators(const strvec_t *lines, const char *content, strvec_t *out) {
    for (size_t i = 0; i < lines->n; i++)
        if (trimmed_is(lines->v[i], SL_PUT)) return false;
    sizes_t headers = {0};
    for (size_t i = 0; i < lines->n; i++)
        if (parse_opener(lines->v[i])) vec_push(&headers, i);
    bool ok = headers.n >= 2 && headers.n % 2 == 0 && headers.v[0] == 0;
    strvec_t rec = {0};
    char *nc = ok ? sl_norm(content) : NULL;
    for (size_t pair = 0; ok && pair < headers.n; pair += 2) {
        size_t ms = headers.v[pair], rs = headers.v[pair + 1];
        size_t next = pair + 2 < headers.n ? headers.v[pair + 2] : lines->n;
        if (!recovered_pair_ok(lines, ms + 1, rs, rs + 1, next, nc)) {
            ok = false;
            break;
        }
        for (size_t i = ms; i < rs; i++) strvec_push(&rec, lines->v[i]);
        strvec_push(&rec, SL_PUT);
        for (size_t i = rs + 1; i < next; i++) strvec_push(&rec, lines->v[i]);
    }
    free(nc);
    vec_free(&headers);
    if (!ok) {
        strvec_free(&rec);
        return false;
    }
    *out = rec;
    return true;
}

static bool recover_bracket_pairs(const strvec_t *lines, const char *content, strvec_t *out) {
    spans_t items = {0};
    size_t open = SIZE_MAX;
    bool ok = true;
    for (size_t i = 0; i < lines->n && ok; i++) {
        char *t = sl_trim(lines->v[i]);
        if (parse_opener(lines->v[i])) {
            if (open != SIZE_MAX) ok = false;
            open = i;
        } else if (!strcmp(t, SL_PUT)) {
            if (open == SIZE_MAX) ok = false;
            else {
                span_t s = {open, i};
                vec_push(&items, s);
                open = SIZE_MAX;
            }
        } else if (open == SIZE_MAX && *t) {
            ok = false;
        }
        free(t);
    }
    ok = ok && open == SIZE_MAX && items.n >= 2 && items.n % 2 == 0;
    strvec_t rec = {0};
    char *nc = ok ? sl_norm(content) : NULL;
    for (size_t pair = 0; ok && pair < items.n; pair += 2) {
        span_t first = items.v[pair], second = items.v[pair + 1];
        if (!recovered_pair_ok(lines, first.a + 1, first.b, second.a + 1, second.b, nc)) {
            ok = false;
            break;
        }
        strvec_push(&rec, lines->v[first.a]);
        for (size_t i = first.a + 1; i < first.b; i++) strvec_push(&rec, lines->v[i]);
        strvec_push(&rec, SL_PUT);
        for (size_t i = second.a + 1; i < second.b; i++) strvec_push(&rec, lines->v[i]);
    }
    free(nc);
    vec_free(&items);
    if (!ok) {
        strvec_free(&rec);
        return false;
    }
    *out = rec;
    return true;
}

/* ======================================================================================
 * inline selections (legacy surface)
 * ====================================================================================== */

static bool has_inline_selection(const char *pattern) {
    const char *p = strstr(pattern, SL_SEL_OPEN);
    while (p) {
        const char *seg = p + strlen(SL_SEL_OPEN);
        const char *next = strstr(seg, SL_SEL_OPEN);
        size_t seglen = next ? (size_t)(next - seg) : strlen(seg);
        char *s = xstrndup(seg, seglen);
        char *close = strstr(s, SL_SEL_CLOSE);
        if (close) *close = 0;
        bool hit = has_char(s, SL_SEL_DIV);
        free(s);
        if (hit) return true;
        p = next;
    }
    return false;
}

static bool validate_selection_markers(const char *pattern, size_t number, serr_t *err) {
    size_t opens = str_count(pattern, SL_SEL_OPEN), closes = str_count(pattern, SL_SEL_CLOSE);
    if (opens == closes) return true;
    *err = opens > closes ? PERRF("Operation %zu has an unclosed selection marker ⟪; add closing ⟫.", number)
                          : PERRF("Operation %zu has an unmatched closing selection marker ⟫; add opening ⟪.", number);
    return false;
}

#define LITERAL_DIV_ADVICE                                                                                             \
    "Selections containing literal " SL_SEL_DIV " are ambiguous; state those lines with a " SL_PUT                    \
    " block rewrite instead."

static void resolve_literal_dividers(const char *selected, size_t number, char **old, char **desired, char **note) {
    sizes_t d = {0};
    for (const char *p = strstr(selected, SL_SEL_DIV); p; p = strstr(p + strlen(SL_SEL_DIV), SL_SEL_DIV))
        vec_push(&d, (size_t)(p - selected));
    size_t last = d.v[d.n - 1], dl = strlen(SL_SEL_DIV);
    if (last + dl == strlen(selected)) {
        *old = xstrndup(selected, last);
        *desired = xstrdup("");
        *note = xasprintf("Note: operation %zu's selection contained %zu " SL_SEL_DIV " characters and ended with one; "
                          "it was read as a deletion of the selected text with the inner " SL_SEL_DIV
                          "s literal. " LITERAL_DIV_ADVICE,
                          number, d.n);
    } else if (d.n % 2 == 1) {
        size_t middle = d.v[(d.n - 1) / 2];
        *old = xstrndup(selected, middle);
        *desired = xstrdup(selected + middle + dl);
        *note = xasprintf("Note: operation %zu's selection contained %zu " SL_SEL_DIV " characters; the middle one was "
                          "read as the divider and the others as literal text. " LITERAL_DIV_ADVICE,
                          number, d.n);
    } else {
        *old = xstrdup(selected);
        *desired = xstrdup("");
        *note = xasprintf("Note: operation %zu's selection contained %zu " SL_SEL_DIV " characters with no unambiguous "
                          "divider; it was read as a deletion of the selected text. " LITERAL_DIV_ADVICE,
                          number, d.n);
    }
    vec_free(&d);
}

static bool parse_inline_pattern(const char *pattern, size_t number, char **pattern_out, strvec_t *repl, strvec_t *notes,
                                 serr_t *err) {
    if (!validate_selection_markers(pattern, number, err)) return false;
    sb_t text = SB_INIT;
    strvec_t r = {0}, nt = {0};
    bool saw_bare = false, saw_inline = false, ok = true;
    size_t len = strlen(pattern), ol = strlen(SL_SEL_OPEN), cl = strlen(SL_SEL_CLOSE), dl = strlen(SL_SEL_DIV);
    size_t index = 0;
    while (index < len) {
        if (str_starts(pattern + index, SL_SEL_CLOSE)) {
            *err = PERRF("Operation %zu has an unmatched closing selection marker ⟫; add opening ⟪.", number);
            ok = false;
            break;
        }
        if (!str_starts(pattern + index, SL_SEL_OPEN)) {
            size_t k = sl_cp_len(pattern + index);
            sb_appendn(&text, pattern + index, k);
            index += k;
            continue;
        }
        size_t ss = index + ol;
        size_t close = (size_t)(strstr(pattern + ss, SL_SEL_CLOSE) - pattern);
        char *selected = xstrndup(pattern + ss, close - ss);
        if (has_char(selected, SL_SEL_OPEN)) {
            *err = PERRF("Operation %zu has nested selection markers; use one selection per replacement.", number);
            free(selected);
            ok = false;
            break;
        }
        const char *div = strstr(selected, SL_SEL_DIV);
        if (div) {
            saw_inline = true;
            if (strstr(div + dl, SL_SEL_DIV)) {
                char *old, *desired, *note;
                resolve_literal_dividers(selected, number, &old, &desired, &note);
                sb_appendf(&text, SL_SEL_OPEN "%s" SL_SEL_CLOSE, old);
                strvec_push_own(&r, desired);
                strvec_push_own(&nt, note);
                free(old);
            } else {
                sb_append(&text, SL_SEL_OPEN);
                sb_appendn(&text, selected, (size_t)(div - selected));
                sb_append(&text, SL_SEL_CLOSE);
                strvec_push(&r, div + dl);
            }
        } else {
            saw_bare = true;
            sb_appendn(&text, pattern + index, close + cl - index);
        }
        free(selected);
        index = close + cl;
    }
    if (ok && saw_bare && saw_inline) {
        *err = PERRF("Operation %zu mixes inline and bare selections. Use " SL_SEL_OPEN "old" SL_SEL_DIV "new" SL_SEL_CLOSE
                     " for every selection, or use a " SL_PUT " rewrite for all bare selections.",
                     number);
        ok = false;
    }
    if (!ok) {
        sb_free(&text);
        strvec_free(&r);
        strvec_free(&nt);
        return false;
    }
    *pattern_out = sb_detach(&text);
    *repl = r;
    *notes = nt;
    return true;
}

/* the contents of a single ⟪selection⟫ spanning the whole line (owned), NULL otherwise */
static char *selection_only(const char *line) {
    if (!str_starts(line, SL_SEL_OPEN) || !str_ends(line, SL_SEL_CLOSE)) return NULL;
    size_t ol = strlen(SL_SEL_OPEN), cl = strlen(SL_SEL_CLOSE), n = strlen(line);
    if (n < ol + cl) return NULL;
    char *body = xstrndup(line + ol, n - ol - cl);
    if (has_char(body, SL_SEL_OPEN) || has_char(body, SL_SEL_CLOSE)) {
        free(body);
        return NULL;
    }
    return body;
}

static char *relocate_selection_lines(const char *pattern_text) {
    strvec_t lines = sl_split(pattern_text);
    size_t index = 1;
    while (index < lines.n) {
        char *previous = xstrdup(lines.v[index - 1]);
        char *cur = sl_trim(lines.v[index]);
        char *selection = selection_only(cur);
        bool moved = false;
        if (selection && !has_char(previous, SL_SEL_OPEN) && !has_char(previous, SL_GAP) && !sl_blank(previous)) {
            char *old = sl_norm(selection);
            if (*old) {
                ntext_t nt;
                sl_ntext(&nt, previous);
                const char *f = strstr(nt.text, old);
                size_t ol = strlen(old);
                if (f && !strstr(f + ol, old) && strcmp(nt.text, old) != 0) {
                    size_t first = (size_t)(f - nt.text);
                    size_t raw_start = first < nt.n ? nt.starts[first] : 0;
                    size_t raw_end = first + ol - 1 < nt.n ? nt.ends[first + ol - 1] : strlen(previous);
                    strvec_set(&lines, index - 1,
                               xasprintf("%.*s%s%s", (int)raw_start, previous, cur, previous + raw_end));
                    strvec_remove(&lines, index);
                    index = index > 1 ? index - 1 : 1;
                    moved = true;
                }
                sl_ntext_free(&nt);
            }
            free(old);
        }
        free(selection);
        free(cur);
        free(previous);
        if (!moved) index++;
    }
    char *r = strvec_join(&lines, "\n");
    strvec_free(&lines);
    return r;
}

static const char *register_reference(const char *trimmed) { return control_ordinal(trimmed, SL_PUT); }

/* the ordinal of the first `»N` line (owned), NULL when none */
static char *pattern_reference(const char *pattern) {
    strvec_t lines = sl_split(pattern);
    char *r = NULL;
    for (size_t i = 0; i < lines.n && !r; i++) {
        char *t = sl_trim(lines.v[i]);
        const char *o = register_reference(t);
        if (o) r = xstrdup(o);
        free(t);
    }
    strvec_free(&lines);
    return r;
}

static const char *const SEL_STOPS[] = {SL_SEL_OPEN, SL_SEL_CLOSE, SL_SEL_DIV, "\n", SL_GAP};

/* starts of bare selected text, excluding gaps, dividers and line breaks */
static sizes_t bare_desired_starts(const char *text) {
    sizes_t r = {0};
    size_t ol = strlen(SL_SEL_OPEN);
    for (const char *p = strstr(text, SL_SEL_OPEN); p; p = strstr(p + ol, SL_SEL_OPEN)) {
        const char *content = p + ol;
        const char *end = sl_find_any(content, SEL_STOPS, ARRAY_LEN(SEL_STOPS));
        if (end && end > content && str_starts(end, SL_SEL_CLOSE)) vec_push(&r, (size_t)(content - text));
    }
    return r;
}

static bool has_bare_desired(const char *pattern) {
    if (!strchr(pattern, SL_SEL_OPEN[0])) return false;
    sizes_t s = bare_desired_starts(pattern);
    bool r = s.n > 0;
    vec_free(&s);
    return r;
}

/* rewrites bare selected text as ⟪…│desired⟫ */
static char *embed_bare_desired(const char *pattern) {
    sizes_t starts = bare_desired_starts(pattern);
    if (!starts.n) {
        vec_free(&starts);
        return xstrdup(pattern);
    }
    sb_t out = SB_INIT;
    size_t from = 0;
    for (size_t i = 0; i < starts.n; i++) {
        sb_appendn(&out, pattern + from, starts.v[i] - from);
        sb_append(&out, SL_GAP SL_SEL_DIV);
        from = starts.v[i];
    }
    sb_append(&out, pattern + from);
    vec_free(&starts);
    return sb_detach(&out);
}

static char *expand_echoed_line_selection(const char *pattern_text, const char *rewrite_text) {
    strvec_t rl = sl_split(rewrite_text);
    strvec_t nonblank = {0};
    for (size_t i = 0; i < rl.n; i++)
        if (!sl_blank(rl.v[i])) strvec_push(&nonblank, rl.v[i]);
    strvec_free(&rl);
    char *result = NULL;
    strvec_t lines = sl_split(pattern_text);
    if (nonblank.n != 1) goto out;
    size_t index = SIZE_MAX;
    for (size_t i = 0; i < lines.n && index == SIZE_MAX; i++)
        if (has_char(lines.v[i], SL_SEL_OPEN)) index = i;
    if (index == SIZE_MAX) goto out;
    const char *line = lines.v[index];
    if (has_char(line, SL_GAP)) goto out;
    size_t ol = strlen(SL_SEL_OPEN), cl = strlen(SL_SEL_CLOSE);
    size_t open = (size_t)(strstr(line, SL_SEL_OPEN) - line);
    const char *c = strstr(line + open + ol, SL_SEL_CLOSE);
    if (!c) goto out;
    size_t close = (size_t)(c - line);
    char *inner_after_open = xstrdup(line + open + ol);
    bool nested = str_count(inner_after_open, SL_SEL_OPEN) > 0;
    free(inner_after_open);
    for (size_t i = 0; i < lines.n && !nested; i++) nested = i != index && has_char(lines.v[i], SL_SEL_OPEN);
    if (nested) goto out;
    char *prefix = xstrndup(line, open);
    const char *suffix = line + close + cl;
    if (sl_blank(prefix) || has_char(suffix, SL_SEL_CLOSE)) {
        free(prefix);
        goto out;
    }
    char *selected = xstrndup(line + open + ol, close - open - ol);
    char *nr = sl_norm(nonblank.v[0]), *np = sl_norm(prefix);
    if (!has_char(selected, SL_SEL_DIV) && str_starts(nr, np)) {
        strvec_set(&lines, index, xasprintf(SL_SEL_OPEN "%s%s%s" SL_SEL_CLOSE, prefix, selected, suffix));
        result = strvec_join(&lines, "\n");
    }
    free(nr);
    free(np);
    free(selected);
    free(prefix);
out:
    strvec_free(&lines);
    strvec_free(&nonblank);
    return result;
}

bool sl_has_marker_lines(const char *pattern) {
    if (!has_char(pattern, SL_ADD) && !has_char(pattern, SL_REMOVE)) return false;
    strvec_t lines = sl_split(pattern);
    bool r = false;
    for (size_t i = 0; i < lines.n && !r; i++) r = is_marker_line(lines.v[i], SL_ADD) || is_marker_line(lines.v[i], SL_REMOVE);
    strvec_free(&lines);
    return r;
}

strvec_t sl_missing_unmarked_lines(const char *content, const char *source) {
    char *hay = sl_norm(content);
    strvec_t missing = {0};
    strvec_t lines = sl_split(source);
    for (size_t i = 0; i < lines.n; i++) {
        const char *line = lines.v[i];
        if (is_marker_line(line, SL_ADD) || is_marker_line(line, SL_REMOVE) || has_char(line, SL_SEL_OPEN) ||
            has_char(line, SL_SEL_CLOSE))
            continue;
        strvec_t frags = str_split(line, SL_GAP);
        bool any = false, absent = false;
        for (size_t k = 0; k < frags.n; k++) {
            char *f = sl_norm(frags.v[k]);
            if (*f) {
                any = true;
                absent |= !strstr(hay, f);
            }
            free(f);
        }
        strvec_free(&frags);
        if (any && absent) strvec_push_own(&missing, sl_trim(line));
    }
    strvec_free(&lines);
    free(hay);
    return missing;
}

/* a scalar that can occur in a source token: letters, numbers, `$` and `_` */
static bool is_token_char(uint32_t c) {
    if (c < 0x80) return isalnum((int)c) || c == '$' || c == '_';
    return rx_unicode_is(c, RX_UC_LETTER | RX_UC_DIGIT);
}

static strvec_t source_tokens(const char *line) {
    strvec_t r = {0};
    size_t n = strlen(line), start = SIZE_MAX;
    for (size_t i = 0; i <= n;) {
        uint32_t cp = 0;
        int k = i < n ? utf8_decode(line + i, n - i, &cp) : 1;
        bool tok = i < n && is_token_char(cp);
        if (tok && start == SIZE_MAX) start = i;
        if (!tok && start != SIZE_MAX) {
            strvec_push_own(&r, xstrndup(line + start, i - start));
            start = SIZE_MAX;
        }
        i += (size_t)k;
    }
    return r;
}

static size_t count_in(const strvec_t *v, const char *s) {
    size_t c = 0;
    for (size_t i = 0; i < v->n; i++) c += !strcmp(v->v[i], s);
    return c;
}

static bool is_near_variant(const char *anchor, const char *added) {
    if (has_char(anchor, SL_SEL_OPEN) || sl_blank(anchor)) return false;
    char *left = sl_trim(anchor), *right = sl_trim(added);
    bool r = false;
    if (strcmp(left, right) != 0 && utf16_len(left) >= 4 && utf16_len(right) >= 4) {
        strvec_t lt = source_tokens(left), rt = source_tokens(right);
        if (lt.n && rt.n) {
            size_t shared = 0;
            for (size_t i = 0; i < lt.n; i++) {
                bool seen = false;
                for (size_t k = 0; k < i && !seen; k++) seen = !strcmp(lt.v[k], lt.v[i]);
                if (seen) continue;
                shared += MIN(count_in(&lt, lt.v[i]), count_in(&rt, lt.v[i]));
            }
            r = (2.0 * (double)shared) / (double)(lt.n + rt.n) >= 0.8;
        }
        strvec_free(&lt);
        strvec_free(&rt);
    }
    free(left);
    free(right);
    return r;
}

static char *encode_literal_markers(const char *text) {
    char *a = str_replace(text, SL_SEL_OPEN, LIT_OPEN);
    char *b = str_replace(a, SL_SEL_CLOSE, LIT_CLOSE);
    char *c = str_replace(b, SL_SEL_DIV, LIT_DIV);
    free(a);
    free(b);
    return c;
}

char *sl_decode_literal_markers(const char *text) {
    if (!strchr(text, '\x01')) return xstrdup(text);
    char *a = str_replace(text, LIT_OPEN, SL_SEL_OPEN);
    char *b = str_replace(a, LIT_CLOSE, SL_SEL_CLOSE);
    char *c = str_replace(b, LIT_DIV, SL_SEL_DIV);
    free(a);
    free(b);
    return c;
}

static bool wrap_trailing_anchor(strvec_t *out, const strvec_t *added) {
    if (!out->n) return false;
    const char *previous = out->v[out->n - 1];
    const char *close = NULL;
    for (const char *p = strstr(previous, SL_SEL_CLOSE); p; p = strstr(p + 1, SL_SEL_CLOSE)) close = p;
    size_t split = close ? (size_t)(close - previous) + strlen(SL_SEL_CLOSE) : 0;
    const char *tail = previous + split;
    if (sl_blank(tail) || has_char(tail, SL_GAP) || has_char(tail, SL_SEL_DIV) || has_char(tail, SL_SEL_OPEN)) return false;
    char *joined = strvec_join(added, "\n");
    char *n = xasprintf("%.*s" SL_SEL_OPEN "%s" SL_SEL_DIV "%s\n%s" SL_SEL_CLOSE, (int)split, previous, tail, tail, joined);
    free(joined);
    strvec_set(out, out->n - 1, n);
    return true;
}

static char *embed_marker_lines(const char *pattern_text) {
    if (!sl_has_marker_lines(pattern_text)) return xstrdup(pattern_text);
    strvec_t lines = sl_split(pattern_text);
    strvec_t out = {0};
    size_t index = 0;
    while (index < lines.n) {
        strvec_t removed = {0}, added = {0};
        char *c;
        while (index < lines.n && (c = marker_line_content(lines.v[index], SL_REMOVE))) {
            strvec_push_own(&removed, c);
            index++;
        }
        while (index < lines.n && (c = marker_line_content(lines.v[index], SL_ADD))) {
            strvec_push_own(&added, encode_literal_markers(c));
            free(c);
            index++;
        }
        if (removed.n) {
            char *r = strvec_join(&removed, "\n"), *a = strvec_join(&added, "\n");
            strvec_push_own(&out, xasprintf(SL_SEL_OPEN "%s" SL_SEL_DIV "%s" SL_SEL_CLOSE, r, a));
            free(r);
            free(a);
        } else if (!added.n) {
            strvec_push(&out, lines.v[index]);
            index++;
        } else if (added.n == 1 && out.n && is_near_variant(out.v[out.n - 1], added.v[0])) {
            char *anchor = out.v[--out.n];
            strvec_push_own(&out, xasprintf(SL_SEL_OPEN "%s" SL_SEL_DIV "%s" SL_SEL_CLOSE, anchor, added.v[0]));
            free(anchor);
        } else {
            const char *next = index < lines.n ? lines.v[index] : NULL;
            size_t look = index;
            while (look < lines.n && sl_blank(lines.v[look])) look++;
            bool gap_below = look < lines.n && trimmed_is(lines.v[look], SL_GAP);
            char *a = strvec_join(&added, "\n");
            if (next) {
                if (gap_below && wrap_trailing_anchor(&out, &added)) strvec_push(&out, next);
                else strvec_push_own(&out, xasprintf(SL_SEL_OPEN SL_SEL_DIV "%s\n" SL_SEL_CLOSE "%s", a, next));
                index++;
            } else {
                strvec_push_own(&out, xasprintf(SL_SEL_OPEN SL_SEL_DIV "%s\n" SL_SEL_CLOSE, a));
            }
            free(a);
        }
        strvec_free(&removed);
        strvec_free(&added);
    }
    char *r = strvec_join(&out, "\n");
    strvec_free(&out);
    strvec_free(&lines);
    return r;
}

static const char *const STRAY_STOPS[] = {SL_SEL_OPEN, SL_SEL_CLOSE, SL_SEL_DIV, "\n"};

/* repairs ⟪old⟫new⟫ when the stray closes explain all unbalanced markers */
static char *recover_stray_close_divider(const char *pattern) {
    if (!strchr(pattern, SL_SEL_OPEN[0])) return NULL;
    size_t opens = str_count(pattern, SL_SEL_OPEN), closes = str_count(pattern, SL_SEL_CLOSE);
    if (closes <= opens || !opens) return NULL;
    size_t surplus = closes - opens, ol = strlen(SL_SEL_OPEN), cl = strlen(SL_SEL_CLOSE);
    sb_t repaired = SB_INIT;
    size_t from = 0;
    for (const char *p = strstr(pattern, SL_SEL_OPEN); p; p = strstr(p + ol, SL_SEL_OPEN)) {
        size_t content_at = (size_t)(p - pattern) + ol;
        const char *content = pattern + content_at;
        const char *first = sl_find_any(content, STRAY_STOPS, ARRAY_LEN(STRAY_STOPS));
        if (!first) break;
        if (!str_starts(first, SL_SEL_CLOSE)) continue;
        const char *after = first + cl;
        const char *second = sl_find_any(after, STRAY_STOPS, ARRAY_LEN(STRAY_STOPS));
        if (!second) break;
        if (str_starts(second, SL_SEL_CLOSE)) {
            if (!surplus) {
                sb_free(&repaired);
                return NULL;
            }
            surplus--;
            size_t f = (size_t)(first - pattern);
            sb_appendn(&repaired, pattern + from, f - from);
            sb_append(&repaired, SL_SEL_DIV);
            from = f + cl;
        }
    }
    if (surplus) {
        sb_free(&repaired);
        return NULL;
    }
    sb_append(&repaired, pattern + from);
    return sb_detach(&repaired);
}

/* splits an inline ⟪old│new⟫ directive line into its two literal operands (owned) */
static bool rewrite_directive(const char *line, char **old, char **new_) {
    char *content = selection_only(line);
    if (!content) return false;
    const char *d = strstr(content, SL_SEL_DIV);
    bool ok = false;
    if (d && d > content && !has_char(d + strlen(SL_SEL_DIV), SL_SEL_DIV)) {
        *old = xstrndup(content, (size_t)(d - content));
        *new_ = xstrdup(d + strlen(SL_SEL_DIV));
        ok = true;
    }
    free(content);
    return ok;
}

static bool create_operation_text(const char *src, const char *rewrite, bool all, size_t number, bool explicit_rw,
                                  sop_t *out, serr_t *err);

typedef struct {
    char *text;
    bool locked;
} seg_t;

/* -1 error, 0 none, 1 *out filled */
static int recover_directive_rewrite(const char *pattern, const char *rewrite, bool all, size_t number, sop_t *out,
                                     serr_t *err) {
    strvec_t rl = sl_split(rewrite);
    strvec_t olds = {0}, news = {0};
    int rc = 0;
    bool any = false, bad = false;
    for (size_t i = 0; i < rl.n && !bad; i++) {
        char *t = sl_trim(rl.v[i]);
        if (*t) {
            any = true;
            char *o, *n;
            if (!rewrite_directive(t, &o, &n)) bad = true;
            else if (strvec_contains(&olds, o)) {
                free(o);
                free(n);
            } else {
                strvec_push_own(&olds, o);
                strvec_push_own(&news, n);
            }
        }
        free(t);
    }
    strvec_free(&rl);
    if (!any || bad) goto done;
    /* stable sort by UTF-16 length, longest first */
    for (size_t i = 1; i < olds.n; i++)
        for (size_t k = i; k > 0 && utf16_len(olds.v[k - 1]) < utf16_len(olds.v[k]); k--) {
            char *t = olds.v[k];
            olds.v[k] = olds.v[k - 1];
            olds.v[k - 1] = t;
            t = news.v[k];
            news.v[k] = news.v[k - 1];
            news.v[k - 1] = t;
        }
    VEC(seg_t) segs = {0};
    seg_t s0 = {xstrdup(pattern), false};
    vec_push(&segs, s0);
    bool matched_any = false;
    for (size_t u = 0; u < olds.n; u++) {
        const char *old = olds.v[u];
        size_t olen = strlen(old);
        VEC(seg_t) next = {0};
        for (size_t i = 0; i < segs.n; i++) {
            if (segs.v[i].locked) {
                vec_push(&next, segs.v[i]);
                continue;
            }
            const char *seg = segs.v[i].text;
            size_t from = 0, sl = strlen(seg);
            const char *hit;
            while ((hit = strstr(seg + from, old))) {
                size_t at = (size_t)(hit - seg);
                if (at > from) {
                    seg_t s = {xstrndup(seg + from, at - from), false};
                    vec_push(&next, s);
                }
                seg_t s = {xasprintf(SL_SEL_OPEN "%s" SL_SEL_DIV "%s" SL_SEL_CLOSE, old, news.v[u]), true};
                vec_push(&next, s);
                matched_any = true;
                from = at + olen;
            }
            if (from < sl) {
                seg_t s = {xstrdup(seg + from), false};
                vec_push(&next, s);
            }
            free(segs.v[i].text);
        }
        vec_free(&segs);
        segs.v = next.v;
        segs.n = next.n;
        segs.cap = next.cap;
    }
    sb_t marked = SB_INIT;
    for (size_t i = 0; i < segs.n; i++) {
        sb_append(&marked, segs.v[i].text);
        free(segs.v[i].text);
    }
    vec_free(&segs);
    if (!matched_any) {
        sb_free(&marked);
        goto done;
    }
    if (!create_operation_text(sb_cstr(&marked), "", all, number, false, out, err)) {
        rc = -1;
    } else {
        free(out->recovery_note);
        out->recovery_note = xasprintf(
            "Note: operation %zu's REWRITE listed ⟪old│new⟫ directives; they were applied to every occurrence inside "
            "the MATCH. Put selections in the MATCH itself, or state the final text in REWRITE.",
            number);
        rc = 1;
    }
    sb_free(&marked);
done:
    strvec_free(&olds);
    strvec_free(&news);
    return rc;
}

static bool recover_mixed_rewrite_forms(const char *src, const char *rewrite, bool all, size_t number, sop_t *out,
                                        serr_t *err) {
    char *inline_pattern;
    strvec_t repl, notes;
    if (!parse_inline_pattern(src, number, &inline_pattern, &repl, &notes, err)) return false;
    sb_t current = SB_INIT, desired = SB_INIT;
    size_t ri = 0, index = 0, ol = strlen(SL_SEL_OPEN), cl = strlen(SL_SEL_CLOSE);
    const char *o;
    while ((o = strstr(inline_pattern + index, SL_SEL_OPEN))) {
        size_t open = (size_t)(o - inline_pattern);
        size_t close = (size_t)(strstr(inline_pattern + open + ol, SL_SEL_CLOSE) - inline_pattern);
        sb_appendn(&current, inline_pattern + index, open - index);
        sb_appendn(&current, inline_pattern + open + ol, close - open - ol);
        sb_appendn(&desired, inline_pattern + index, open - index);
        if (ri < repl.n) sb_append(&desired, repl.v[ri]);
        else sb_appendn(&desired, inline_pattern + open + ol, close - open - ol);
        ri++;
        index = close + cl;
    }
    sb_append(&current, inline_pattern + index);
    sb_append(&desired, inline_pattern + index);
    char *nrw = sl_norm(rewrite), *ndes = sl_norm(sb_cstr(&desired)), *ncur = sl_norm(sb_cstr(&current));
    strvec_t rlines = {0};
    strvec_t rs = sl_split(rewrite);
    for (size_t i = 0; i < rs.n; i++) {
        char *n = sl_norm(rs.v[i]);
        if (*n) strvec_push_own(&rlines, n);
        else free(n);
    }
    strvec_free(&rs);
    bool echoes = rlines.n && rlines.n == repl.n;
    for (size_t i = 0; echoes && i < rlines.n; i++) {
        char *n = sl_norm(repl.v[i]);
        echoes = !strcmp(rlines.v[i], n);
        free(n);
    }
    bool redundant = !*nrw || !strcmp(nrw, ndes) || !strcmp(nrw, ncur) || strstr(ndes, nrw) || echoes;
    bool ok;
    if (redundant) {
        ok = create_operation_text(src, "", all, number, false, out, err);
        if (ok)
            strvec_push_own(&notes, xasprintf("Note: operation %zu combined " SL_SEL_OPEN "current" SL_SEL_DIV
                                              "desired" SL_SEL_CLOSE " replacements with a " SL_PUT
                                              " REWRITE; the REWRITE only restated the inline result and was ignored. "
                                              "Use one form per operation.",
                                              number));
    } else {
        ok = create_operation_text(sb_cstr(&current), rewrite, all, number, true, out, err);
        if (ok)
            strvec_push_own(&notes, xasprintf("Note: operation %zu combined " SL_SEL_OPEN "current" SL_SEL_DIV
                                              "desired" SL_SEL_CLOSE " replacements with a " SL_PUT
                                              " REWRITE; the " SL_PUT
                                              " REWRITE was applied as the final text for the match. Use one form per "
                                              "operation.",
                                              number));
    }
    if (ok) {
        free(out->recovery_note);
        out->recovery_note = strvec_join(&notes, "\n");
    }
    free(nrw);
    free(ndes);
    free(ncur);
    strvec_free(&rlines);
    sb_free(&current);
    sb_free(&desired);
    free(inline_pattern);
    strvec_free(&repl);
    strvec_free(&notes);
    return ok;
}

/* the text before an empty ⟪⟫ selection on the final row (owned), NULL otherwise */
static char *before_empty_selection_tail(const char *text) {
    const char *nl = strrchr(text, '\n');
    size_t blen = nl ? (size_t)(nl - text) : 0;
    const char *line = nl ? nl + 1 : text;
    const char *a = line;
    while (*a == ' ' || *a == '\t') a++;
    size_t e = strlen(a);
    while (e > 0 && (a[e - 1] == ' ' || a[e - 1] == '\t')) e--;
    if (e != strlen("⟪⟫") || strncmp(a, "⟪⟫", e) != 0) return NULL;
    return xstrndup(text, blen);
}

static bool create_operation_text(const char *src, const char *rewrite, bool all, size_t number, bool explicit_rw,
                                  sop_t *out, serr_t *err) {
    char *embedded = embed_marker_lines(src);
    char *repaired = recover_stray_close_divider(embedded);
    if (repaired) {
        bool ok = create_operation_text(repaired, rewrite, all, number, explicit_rw, out, err);
        free(repaired);
        free(embedded);
        if (!ok) return false;
        free(out->source_pattern_text);
        out->source_pattern_text = xstrdup(src);
        prepend_note(out, xasprintf("Note: operation %zu wrote " SL_SEL_CLOSE " where the " SL_SEL_DIV
                                    " divider belongs; " SL_SEL_OPEN "old" SL_SEL_CLOSE "new" SL_SEL_CLOSE
                                    " was read as " SL_SEL_OPEN "old" SL_SEL_DIV "new" SL_SEL_CLOSE ".",
                                    number));
        return true;
    }
    if (!explicit_rw && has_bare_desired(embedded)) {
        char *e2 = embed_bare_desired(embedded);
        free(embedded);
        embedded = e2;
    }
    bool ok = true;
    if (!has_inline_selection(embedded) && explicit_rw) {
        int rc = recover_directive_rewrite(embedded, rewrite, all, number, out, err);
        if (rc) {
            free(embedded);
            return rc > 0;
        }
    }
    if (has_inline_selection(embedded)) {
        if (explicit_rw) {
            ok = recover_mixed_rewrite_forms(embedded, rewrite, all, number, out, err);
            free(embedded);
            return ok;
        }
        char *inline_pattern;
        strvec_t repl, notes;
        if (!parse_inline_pattern(embedded, number, &inline_pattern, &repl, &notes, err)) {
            free(embedded);
            return false;
        }
        char *remainder = NULL;
        if (repl.n == 1 && !*repl.v[0] && (remainder = before_empty_selection_tail(inline_pattern))) {
            char *nr = sl_norm(remainder);
            bool visible = *nr;
            free(nr);
            if (visible) {
                *out = op_new(remainder, src, rw_explicit(""), all);
                if (notes.n) out->recovery_note = strvec_join(&notes, "\n");
                free(remainder);
                goto inline_done;
            }
            free(remainder);
        }
        char *ref = pattern_reference(inline_pattern);
        if (ref) {
            *err = PERRF(SL_PUT "%s is valid only inside an inline replacement or REWRITE, never MATCH.", ref);
            free(ref);
            ok = false;
            goto inline_done;
        }
        {
            char *relocated = relocate_selection_lines(inline_pattern);
            srw_t rw;
            memset(&rw, 0, sizeof rw);
            rw.kind = RW_INLINE;
            rw.repl = repl;
            memset(&repl, 0, sizeof repl);
            *out = op_new(relocated, src, rw, all);
            if (notes.n) out->recovery_note = strvec_join(&notes, "\n");
            free(relocated);
        }
    inline_done:
        free(inline_pattern);
        strvec_free(&repl);
        strvec_free(&notes);
        free(embedded);
        return ok;
    }
    free(embedded);
    char *ref = pattern_reference(src);
    if (ref) {
        *err = PERRF(SL_PUT "%s is valid only in REWRITE, never MATCH.", ref);
        free(ref);
        return false;
    }
    if (!sl_blank(rewrite)) {
        char *echoed = expand_echoed_line_selection(src, rewrite);
        if (echoed) {
            *out = op_new(echoed, src, rw_explicit(rewrite), all);
            out->recovery_note = xasprintf(
                "Note: operation %zu's REWRITE restated the whole selection-bearing line, so the full line was "
                "replaced. A REWRITE after a bare selection replaces only the selected span; state just the span's "
                "new text, or select the whole line.",
                number);
            free(echoed);
            return true;
        }
    }
    *out = op_new(src, src, rw_explicit(rewrite), all);
    return true;
}

static bool literal_operation(const char *source, srw_t rw, bool all, bool block, size_t number, sop_t *out,
                              serr_t *err) {
    if (rw.kind == RW_INSERT && !*rw.text) {
        *err = PERRF("Operation %zu has an empty %s; include the new lines to insert.", number, sl_place_header(rw.at));
        rw_free(&rw);
        return false;
    }
    *out = op_new(source, source, rw, all);
    out->block = block;
    return true;
}

/* ======================================================================================
 * payload rendering
 * ====================================================================================== */

char *sl_find_opener(const char *path, bool all) {
    char *hp = header_path(path);
    char *r = xasprintf("*** Edit File: %s\n*** Find%s", hp, all ? " all" : "");
    free(hp);
    return r;
}

static void render_block(sb_t *out, const char *path, const char *selector, int ba, place_t at, const char *text) {
    char *hp = header_path(path);
    sb_appendf(out, "*** Edit File: %s\n%s: %s\n", hp, ba_header(ba, at), selector);
    free(hp);
    if (*text) {
        sb_append(out, text);
        sb_putc(out, '\n');
    }
}

static bool insert_line(const char *line, place_t *at, const char **enc) {
    if (str_starts(line, IR_AFTER)) {
        *at = AT_AFTER;
        *enc = line + strlen(IR_AFTER);
        return true;
    }
    if (str_starts(line, IR_BEFORE)) {
        *at = AT_BEFORE;
        *enc = line + strlen(IR_BEFORE);
        return true;
    }
    return false;
}

/* the body-less action an internal line stands for: ACT_CUT / ACT_PASTE (with *at), -1 otherwise */
static int bodyless_action(const char *line, place_t *at) {
    if (!strcmp(line, IR_CUT)) return ACT_CUT;
    if (!strcmp(line, IR_PASTE_BEFORE)) {
        *at = AT_BEFORE;
        return ACT_PASTE;
    }
    if (!strcmp(line, IR_PASTE_AFTER)) {
        *at = AT_AFTER;
        return ACT_PASTE;
    }
    return -1;
}

/* render internal operations as copy-ready section-delimited edits */
static char *ir_to_payload(char *const *lines, size_t n, const char *path) {
    sb_t out = SB_INIT;
    bool in_find = false;
    for (size_t i = 0; i < n; i++) {
        const char *line = lines[i];
        place_t at = AT_BEFORE;
        const char *enc;
        char *text = NULL;
        int op;
        if (!strcmp(line, IR_HEADERS)) continue;
        if (str_starts(line, IR_BLOCK)) {
            char *selector = block_selector(line + strlen(IR_BLOCK));
            if (!selector) continue;
            const char *instruction = i + 1 < n ? lines[++i] : "";
            if (insert_line(instruction, &at, &enc) && (text = json_string(enc))) {
                size_t tl = strlen(text);
                if (tl && text[tl - 1] == '\n') text[tl - 1] = '\0';
                render_block(&out, path, selector, BA_INSERT, at, text);
                free(text);
            } else if ((text = str_starts(instruction, IR_BLOCK_REPLACE)
                                   ? json_string(instruction + strlen(IR_BLOCK_REPLACE))
                                   : NULL)) {
                render_block(&out, path, selector, *text ? BA_REPLACE : BA_DELETE, AT_BEFORE, text);
                free(text);
            } else {
                int a = bodyless_action(instruction, &at);
                if (a >= 0) {
                    render_block(&out, path, selector, a == ACT_CUT ? BA_CUT : BA_PASTE, at, "");
                    in_find = false;
                }
                free(selector);
                continue;
            }
            free(selector);
            in_find = false;
        } else if ((op = parse_opener(line))) {
            char *o = sl_find_opener(path, op == OPENER_ALL);
            sb_appendf(&out, "%s\n", o);
            free(o);
            in_find = true;
        } else if (in_find && str_starts(line, IR_EMBEDDED) && (enc = json_string(line + strlen(IR_EMBEDDED)))) {
            sb_appendf(&out, "%s\n", enc);
            free((char *)enc);
            in_find = false;
        } else if (in_find && (op = bodyless_action(line, &at)) >= 0) {
            sb_appendf(&out, "%s\n", act_header(op, at));
            in_find = false;
        } else if (in_find && insert_line(line, &at, &enc) && (text = json_string(enc))) {
            sb_appendf(&out, "%s\n%s", sl_place_header(at), text);
            free(text);
            text = NULL;
            in_find = false;
        } else if (in_find && trimmed_is(line, SL_PUT)) {
            sb_append(&out, "*** Replace\n");
            in_find = false;
        } else {
            sb_appendf(&out, "%s\n", line);
        }
    }
    return sb_detach(&out);
}

static char *render_inline_pattern(const char *pattern, const strvec_t *repl) {
    sb_t r = SB_INIT;
    size_t ri = 0, index = 0, len = strlen(pattern), ol = strlen(SL_SEL_OPEN), cl = strlen(SL_SEL_CLOSE);
    while (index < len) {
        const char *o = strstr(pattern + index, SL_SEL_OPEN);
        if (!o) {
            sb_append(&r, pattern + index);
            break;
        }
        size_t open = (size_t)(o - pattern);
        sb_appendn(&r, pattern + index, open - index);
        const char *c = strstr(pattern + open + ol, SL_SEL_CLOSE);
        size_t close = c ? (size_t)(c - pattern) : len;
        sb_appendn(&r, pattern + open, close - open);
        sb_append(&r, SL_SEL_DIV);
        char *d = sl_decode_literal_markers(ri < repl->n ? repl->v[ri] : "");
        sb_append(&r, d);
        free(d);
        sb_append(&r, SL_SEL_CLOSE);
        ri++;
        index = MIN(close + cl, len);
    }
    return sb_detach(&r);
}

static char *operation_pattern(const sop_t *op, const char *pattern_text) {
    if (op->block) return xstrdup(op->source_pattern_text);
    const char *pattern = pattern_text ? pattern_text : op->pattern_text;
    if (op->rw.kind == RW_INLINE) {
        if (strcmp(pattern, op->pattern_text) != 0) return render_inline_pattern(pattern, &op->rw.repl);
        return xstrdup(op->source_pattern_text);
    }
    return xstrdup(pattern);
}

/* render an operation as a copy-ready payload; `all` selects every match */
char *sl_operation_payload(const sop_t *op, const char *path, bool all, const char *pattern_text) {
    char *pattern = operation_pattern(op, pattern_text);
    sb_t out = SB_INIT;
    if (op->block) {
        int ba;
        const char *text = "";
        char *own = NULL;
        switch (op->rw.kind) {
        case RW_CUT: ba = BA_CUT; break;
        case RW_PASTE: ba = BA_PASTE; break;
        case RW_INSERT: {
            ba = BA_INSERT;
            size_t tl = strlen(op->rw.text);
            own = xstrndup(op->rw.text, tl && op->rw.text[tl - 1] == '\n' ? tl - 1 : tl);
            text = own;
            break;
        }
        default:
            ba = *op->rw.text ? BA_REPLACE : BA_DELETE;
            text = op->rw.text;
        }
        render_block(&out, path, pattern, ba, op->rw.at, text);
        free(own);
        free(pattern);
        return sb_detach(&out);
    }
    char *open = sl_find_opener(path, all);
    switch (op->rw.kind) {
    case RW_INLINE: sb_appendf(&out, "%s\n%s\n", open, pattern); break;
    case RW_INSERT: sb_appendf(&out, "%s\n%s\n%s\n%s", open, pattern, sl_place_header(op->rw.at), op->rw.text); break;
    case RW_EXPLICIT: sb_appendf(&out, "%s\n%s\n*** Replace\n%s", open, pattern, op->rw.text); break;
    case RW_CUT: sb_appendf(&out, "%s\n%s\n*** Cut\n", open, pattern); break;
    default: sb_appendf(&out, "%s\n%s\n%s\n", open, pattern, sl_place_paste_header(op->rw.at));
    }
    free(open);
    free(pattern);
    return sb_detach(&out);
}

/* a `*** Cut` whose block no later operation pastes */
static serr_t unpasted_cut(size_t number, bool structural) {
    if (structural)
        return PERRF("Operation %zu has *** Cut Block but no paste follows it. Add *** Paste Before Block: "
                     "<opening-line prefix> or *** Paste After Block: <opening-line prefix>. To delete the block "
                     "instead, use *** Delete Block: <opening-line prefix>.",
                     number);
    return PERRF("Operation %zu has *** Cut but no *** Paste Before or *** Paste After follows it. To delete the block "
                 "instead, use an empty *** Replace.",
                 number);
}

/* `text` quoted for an advisory, cut at 60 characters */
static char *display_snippet(const char *text) {
    sb_t s = SB_INIT;
    size_t n = strlen(text), i = 0, chars = 0;
    while (i < n && chars < 60) {
        size_t k = sl_cp_len(text + i);
        sb_appendn(&s, text + i, k);
        i += k;
        chars++;
    }
    if (s.len < n) sb_append(&s, SL_GAP);
    char *q = json_quote(sb_cstr(&s));
    sb_free(&s);
    return q;
}

/* ======================================================================================
 * operations from the op stream
 * ====================================================================================== */

static bool finish_operation(const strvec_t *lines, size_t end_index, const char *path, const strvec_t *pattern_lines,
                             const strvec_t *rewrite_lines, const char *reference, bool all, sops_t *ops, serr_t *err) {
    char *source = normalize_find(pattern_lines->v, pattern_lines->n);
    char *rewrite = normalize_replace(rewrite_lines->v, rewrite_lines->n, pattern_lines->v, pattern_lines->n);
    size_t number = ops->n + 1;
    sop_t op;
    bool ok = true;
    if (reference && sl_blank(rewrite)) {
        if (!has_inline_selection(source)) {
            strvec_t corrected = strvec_slice(lines->v, 0, lines->n);
            for (size_t i = end_index; i-- > 0;)
                if (trimmed_is(corrected.v[i], reference)) {
                    strvec_set(&corrected, i, xstrdup(SL_PUT));
                    strvec_insert(&corrected, end_index, xstrdup("{final text}"));
                    break;
                }
            char *payload = ir_to_payload(corrected.v, corrected.n, path);
            *err = PERRF("%s after *** Find reads as the *** Replace separator, leaving *** Replace empty.\nCopy-ready "
                         "corrected payload (fill in the final text):\n%s",
                         reference, payload);
            free(payload);
            strvec_free(&corrected);
            ok = false;
        } else if ((ok = create_operation_text(source, "", all, number, false, &op, err))) {
            vec_push(ops, op);
        }
        free(source);
        free(rewrite);
        return ok;
    }
    if (!has_inline_selection(source) && !sl_has_marker_lines(source)) {
        strvec_t body = trim_blank(rewrite_lines);
        char *ns = sl_norm(source);
        bool any_add = false, all_add = true;
        for (size_t i = 0; i < body.n; i++) {
            bool add = is_marker_line(body.v[i], SL_ADD);
            any_add |= add;
            all_add &= sl_blank(body.v[i]) || add;
        }
        bool add_only = *ns && any_add && all_add;
        free(ns);
        if (add_only) {
            sb_t text = SB_INIT;
            sb_append(&text, source);
            for (size_t i = 0; i < body.n; i++) sb_appendf(&text, "\n%s", sl_blank(body.v[i]) ? SL_ADD : body.v[i]);
            ok = create_operation_text(sb_cstr(&text), "", all, number, false, &op, err);
            sb_free(&text);
            if (ok) {
                prepend_note(&op, xasprintf("Note: operation %zu's REWRITE contained only " SL_ADD
                                            " add lines; they were inserted after the kept MATCH. Use *** Insert After "
                                            "with only the new lines to insert after *** Find; *** Replace replaces the "
                                            "match.",
                                            number));
                vec_push(ops, op);
            }
            strvec_free(&body);
            free(source);
            free(rewrite);
            return ok;
        }
        strvec_free(&body);
    }
    if ((ok = create_operation_text(source, rewrite, all, number, true, &op, err))) vec_push(ops, op);
    free(source);
    free(rewrite);
    return ok;
}

/* UTF-16 code units of s (owned) */
static uint16_t *utf16_units(const char *s, size_t *n) {
    size_t len = strlen(s), k = 0;
    uint16_t *u = xmalloc((len + 1) * sizeof(uint16_t));
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        i += (size_t)utf8_decode(s + i, len - i, &cp);
        if (cp >= 0x10000) {
            cp -= 0x10000;
            u = xrealloc(u, (len + 2 + k) * sizeof(uint16_t));
            u[k++] = (uint16_t)(0xD800 + (cp >> 10));
            u[k++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
        } else {
            u[k++] = (uint16_t)cp;
        }
    }
    *n = k;
    return u;
}

/* desired text that lies right beside an equal copy of its match (normalized, UTF-16 units, at least 8 shared) */
static bool neighbors_duplicate(const char *content, size_t match_start, size_t match_end) {
    char *m = xstrndup(content + match_start, match_end - match_start);
    char *nm = sl_norm(m);
    free(m);
    size_t mn;
    uint16_t *mu = utf16_units(nm, &mn);
    free(nm);
    bool dup = false;
    if (mn >= 8) {
        char *b = xstrndup(content, match_start);
        char *nb = sl_norm(b), *na = sl_norm(content + match_end);
        free(b);
        size_t bn, an;
        uint16_t *bu = utf16_units(nb, &bn), *au = utf16_units(na, &an);
        for (size_t overlap = mn; overlap >= 8 && !dup; overlap--) {
            if (bn >= overlap && !memcmp(bu + bn - overlap, mu, overlap * sizeof(uint16_t))) dup = true;
            else if (an >= overlap && !memcmp(au, mu + mn - overlap, overlap * sizeof(uint16_t))) dup = true;
        }
        free(bu);
        free(au);
        free(nb);
        free(na);
    }
    free(mu);
    return dup;
}

typedef VEC(span_t) pendings_t; /* (operation index, index into pending messages) */

static bool finish_pattern(const strvec_t *lines, size_t end_index, const char *content, const char *path,
                           const strvec_t *pattern_lines, bool all, bool streaming, sops_t *ops, strvec_t *pending_msgs,
                           sizes_t *pending_idx, serr_t *err) {
    char *source = normalize_find(pattern_lines->v, pattern_lines->n);
    size_t number = ops->n + 1;
    sop_t op;
    bool ok = true;
    char *normalized_pattern = NULL;
    hay_t hay;
    sl_hay_init(&hay, content, false);
    if (has_inline_selection(source) || sl_has_marker_lines(source) || has_bare_desired(source)) {
        if ((ok = create_operation_text(source, "", all, number, false, &op, err))) vec_push(ops, op);
        goto out;
    }
    /* a Find whose Replace has not streamed in yet: the recovery ladder would be discarded anyway */
    if (streaming) goto out;
    char *rp, *rr;
    if (recover_missing_separator(pattern_lines, content, &rp, &rr)) {
        if ((ok = create_operation_text(rp, rr, all, number, true, &op, err))) vec_push(ops, op);
        free(rp);
        free(rr);
        goto out;
    }
    {
        strvec_t cands = sl_diff_shaped_candidates(source);
        bool have_fallback = false, done = false;
        sop_t fallback;
        for (size_t i = 0; i < cands.n && !done; i++) {
            serr_t e = {0};
            if (!create_operation_text(cands.v[i], "", all, number, false, &op, &e)) {
                sl_err_free(&e);
                continue;
            }
            free(op.recovery_note);
            op.recovery_note = xasprintf("Note: operation %zu was written as a unified diff and was applied as inline "
                                         "changes; state edits as *** Find / *** Replace pairs instead.",
                                         number);
            ppat_t pat;
            bool located = false;
            if (sl_parse_pattern(op.pattern_text, number, &pat, &e)) {
                cands_t found = {0};
                located = sl_locate(&hay, &pat, &op, number, "", NULL, 0, &found, &e);
                sl_cands_free(&found);
                sl_pattern_free(&pat);
            }
            sl_err_free(&e);
            if (located) {
                vec_push(ops, op);
                done = true;
            } else if (!have_fallback) {
                fallback = op;
                have_fallback = true;
            } else {
                sl_op_free(&op);
            }
        }
        strvec_free(&cands);
        if (done) {
            if (have_fallback) sl_op_free(&fallback);
            goto out;
        }
        if (have_fallback) {
            vec_push(ops, fallback);
            goto out;
        }
    }
    normalized_pattern = sl_norm(source);
    bool in_file = *normalized_pattern && strstr(sl_hay_norm(&hay)->text, normalized_pattern);
    if (!has_char(source, SL_GAP)) {
        sop_t desired;
        if (!create_operation_text(source, source, all, number, true, &desired, err)) {
            ok = false;
            goto out;
        }
        desired.desired_state = true;
        ppat_t pat;
        serr_t e = {0};
        if (sl_parse_pattern(desired.pattern_text, number, &pat, &e)) {
            cands_t located = {0};
            if (sl_locate(&hay, &pat, &desired, number, "", NULL, 0, &located, &e)) {
                if (located.n && neighbors_duplicate(content, located.v[0].match_start, located.v[0].match_end)) {
                    free(desired.recovery_note);
                    desired.recovery_note = xasprintf(
                        "Note: operation %zu stated desired text without markers; the closest matching block was "
                        "replaced with it. State the current text in *** Find and the new text in *** Replace.",
                        number);
                    vec_push(ops, desired);
                    sl_cands_free(&located);
                    sl_pattern_free(&pat);
                    goto out;
                }
            } else if (strstr(e.msg, " is ambiguous: ")) {
                sop_t every = sl_op_clone(&desired);
                every.all = true;
                cands_t m = {0};
                serr_t e2 = {0};
                if (sl_locate(&hay, &pat, &every, number, "", NULL, 0, &m, &e2) && m.n == 2) {
                    cand_t *first = &m.v[0], *second = &m.v[1];
                    if (first->match_start > second->match_start) {
                        cand_t *t = first;
                        first = second;
                        second = t;
                    }
                    if (first->match_end > second->match_start) {
                        *err = e;
                        e.msg = NULL;
                        ok = false;
                    } else if (sl_blankn(content + first->match_end, second->match_start - first->match_end)) {
                        size_t span_start = first->match_start;
                        while (span_start > 0 && content[span_start - 1] != '\n') span_start--;
                        char *span = xstrndup(content + span_start, second->match_end - span_start);
                        char *replacement = xstrndup(content + span_start, first->match_end - span_start);
                        sop_t collapse;
                        if ((ok = create_operation_text(span, replacement, false, number, true, &collapse, err))) {
                            free(collapse.recovery_note);
                            collapse.recovery_note = xasprintf("Note: operation %zu stated desired text that currently "
                                                               "appears twice back-to-back; the duplicate copy was "
                                                               "collapsed.",
                                                               number);
                            vec_push(ops, collapse);
                        }
                        free(span);
                        free(replacement);
                        sl_cands_free(&m);
                        sl_err_free(&e2);
                        sl_op_free(&every);
                        sl_cands_free(&located);
                        sl_pattern_free(&pat);
                        sl_err_free(&e);
                        sl_op_free(&desired);
                        goto out;
                    }
                }
                sl_cands_free(&m);
                sl_err_free(&e2);
                sl_op_free(&every);
                if (!ok) {
                    sl_cands_free(&located);
                    sl_pattern_free(&pat);
                    sl_op_free(&desired);
                    goto out;
                }
            }
            sl_cands_free(&located);
            sl_pattern_free(&pat);
        }
        sl_err_free(&e);
        sl_op_free(&desired);
        /* text the file already holds is a Find that lost its action, not a statement of desired text */
        char *closest = in_file ? NULL : sl_closest_desired_block(content, source);
        if (closest) {
            op = op_new(closest, source, rw_explicit(source), false);
            op.recovery_note = xasprintf("Note: operation %zu stated desired text without markers; the closest "
                                         "matching block was replaced with it. State the current text in *** Find "
                                         "and the new text in *** Replace.",
                                         number);
            vec_push(ops, op);
            free(closest);
            goto out;
        }
    }
    {
        const char *context_echo =
            in_file ? "\nIts lines already exist in the file unchanged — if this operation only restated context, "
                      "delete it; anchors belong inside the operation that edits them."
                    : "";
        strvec_t corrected = strvec_slice(lines->v, 0, end_index);
        strvec_push(&corrected, SL_PUT);
        strvec_push(&corrected, "{new text}");
        for (size_t i = end_index; i < lines->n; i++) strvec_push(&corrected, lines->v[i]);
        char *payload = ir_to_payload(corrected.v, corrected.n, path);
        strvec_free(&corrected);
        char *needs = xasprintf("Operation %zu has *** Find but no *** Replace.%s\nCopy-ready corrected payload (fill in "
                                "the new text):\n%s",
                                number, context_echo, payload);
        free(payload);
        if (!has_char(source, "\n") || utf16_len(normalized_pattern) < 24) {
            *err = sl_err(SL_K_PARSE, needs);
            ok = false;
            goto out;
        }
        if (!(ok = create_operation_text(source, "", all, number, true, &op, err))) {
            free(needs);
            goto out;
        }
        op.assumed_deletion = true;
        vec_push(pending_idx, ops->n);
        strvec_push_own(pending_msgs, needs);
        vec_push(ops, op);
    }
out:
    free(normalized_pattern);
    free(source);
    sl_hay_free(&hay);
    return ok;
}

/* rows collected for one side of an operation, with running ⟪/⟫ counts */
typedef struct {
    strvec_t lines;
    size_t opens, closes;
    bool has_content;
} rows_t;

static void rows_push(rows_t *r, const char *line) {
    r->opens += str_count(line, SL_SEL_OPEN);
    r->closes += str_count(line, SL_SEL_CLOSE);
    r->has_content |= !sl_blank(line);
    strvec_push(&r->lines, line);
}

static void rows_clear(rows_t *r) {
    strvec_clear(&r->lines);
    r->opens = r->closes = 0;
    r->has_content = false;
}

/* operations collected so far, plus those rejected on the way; a rejected operation keeps its slot as a placeholder so
 * operation numbers (and Cut / »N references) stay the authored ones */
typedef struct {
    sops_t ops;
    srejs_t rejected;
    bool poisoned;
    serr_t poison;
} collected_t;

static sop_t placeholder(void) { return op_new("", "", rw_explicit(""), false); }

static void col_reject(collected_t *c, serr_t e) {
    vec_push(&c->ops, placeholder());
    srej_t r = {c->ops.n, e};
    vec_push(&c->rejected, r);
}

static void col_revoke(collected_t *c, size_t number, serr_t e) {
    sl_op_free(&c->ops.v[number - 1]);
    c->ops.v[number - 1] = placeholder();
    srej_t r = {number, e};
    vec_push(&c->rejected, r);
}

static void col_poison(collected_t *c, serr_t e) {
    if (c->poisoned) {
        sl_err_free(&e);
        return;
    }
    c->poisoned = true;
    c->poison = e;
}

static void col_clear_poison(collected_t *c) {
    if (c->poisoned) sl_err_free(&c->poison);
    c->poisoned = false;
}

/* settle: a poisoned operation is rejected without running its finisher; returns whether to run it */
static bool col_settle_begin(collected_t *c) {
    if (!c->poisoned) return true;
    c->poisoned = false;
    col_reject(c, c->poison);
    c->poison.msg = NULL;
    return false;
}

static void col_settle_end(collected_t *c, size_t before, bool ok, serr_t e) {
    if (ok) return;
    while (c->ops.n > before) sl_op_free(&c->ops.v[--c->ops.n]);
    col_reject(c, e);
}

typedef struct {
    const strvec_t *lines;
    const char *content, *path;
    rows_t *pattern, *rewrite;
    const char *reference;
    bool all;
    strvec_t *pending_msgs;
    sizes_t *pending_idx;
    /* the trailing blank lines of the REWRITE being collected and its MATCH */
    bool have_blanks;
    size_t find_blanks, rewrite_blanks;
} collect_ctx_t;

/* Re-attach the trailing blank lines the header compiler trimmed from the operation just pushed, when they are its
 * whole edit: it restates its Find otherwise, and the file shows that Find, whole lines from a line start, followed by
 * those blank lines. */
static void keep_trailing_blanks(sops_t *ops, size_t find_blanks, size_t rewrite_blanks, const char *content) {
    if (!ops->n) return;
    sop_t *op = &ops->v[ops->n - 1];
    if (op->rw.kind != RW_EXPLICIT || op->all || strcmp(op->rw.text, op->pattern_text) != 0 ||
        strcmp(op->pattern_text, op->source_pattern_text) != 0)
        return;
    sb_t padded = SB_INIT;
    sb_append(&padded, op->pattern_text);
    for (size_t i = 0; i < find_blanks; i++) sb_putc(&padded, '\n');
    size_t pl = padded.len;
    bool whole = false;
    for (const char *at = pl ? strstr(content, sb_cstr(&padded)) : NULL; at && !whole;
         at = strstr(at + pl, sb_cstr(&padded))) {
        size_t off = (size_t)(at - content), head = off;
        while (head > 0 && content[head - 1] != '\n') head--;
        const char *after = at + pl;
        whole = sl_blankn(content + head, off - head) && (find_blanks > 0 || !*after || *after == '\n');
    }
    if (whole) {
        sb_t text = SB_INIT;
        sb_append(&text, op->rw.text);
        for (size_t i = 0; i < rewrite_blanks; i++) sb_putc(&text, '\n');
        free(op->rw.text);
        op->rw.text = sb_detach(&text);
        free(op->source_pattern_text);
        op->source_pattern_text = xstrdup(sb_cstr(&padded));
        free(op->pattern_text);
        op->pattern_text = sb_detach(&padded);
    } else {
        sb_free(&padded);
    }
}

static void settle_operation(collected_t *c, collect_ctx_t *x, size_t end_index) {
    bool blanks = x->have_blanks;
    x->have_blanks = false;
    if (!col_settle_begin(c)) return;
    size_t before = c->ops.n;
    serr_t e = {0};
    bool ok = finish_operation(x->lines, end_index, x->path, &x->pattern->lines, &x->rewrite->lines, x->reference,
                               x->all, &c->ops, &e);
    if (ok && blanks) keep_trailing_blanks(&c->ops, x->find_blanks, x->rewrite_blanks, x->content);
    col_settle_end(c, before, ok, e);
}

static void settle_pattern(collected_t *c, collect_ctx_t *x, size_t end_index, bool streaming) {
    if (!col_settle_begin(c)) return;
    size_t before = c->ops.n;
    serr_t e = {0};
    bool ok = finish_pattern(x->lines, end_index, x->content, x->path, &x->pattern->lines, x->all, streaming, &c->ops,
                             x->pending_msgs, x->pending_idx, &e);
    col_settle_end(c, before, ok, e);
}

static void settle_op(collected_t *c, bool ok, sop_t op, serr_t e) {
    if (!col_settle_begin(c)) {
        if (ok) sl_op_free(&op);
        else sl_err_free(&e);
        return;
    }
    if (ok) vec_push(&c->ops, op);
    else col_reject(c, e);
}

/* the rewrite texts an operation can carry references in */
static void op_rewrites(const sop_t *o, bool with_insert, strvec_t *out) {
    if (o->rw.kind == RW_EXPLICIT || (with_insert && o->rw.kind == RW_INSERT)) strvec_push(out, o->rw.text);
    else if (o->rw.kind == RW_INLINE)
        for (size_t i = 0; i < o->rw.repl.n; i++) strvec_push(out, o->rw.repl.v[i]);
}

/* collect one section's operations, rejecting the ones that do not parse; *notes gets the advisories about skipped
 * input. False when the section's structure cannot be read. */
static bool collect_section(const char *input, const char *content, const char *path, bool streaming, collected_t *col,
                            strvec_t *notes, serr_t *err) {
    char *payload;
    if (!normalize_section(input, streaming, &payload, err)) return false;
    strvec_t lines = sl_split(payload);
    free(payload);
    bool headers = false;
    size_t kept = 0;
    for (size_t i = 0; i < lines.n; i++) {
        if (!strcmp(lines.v[i], IR_HEADERS)) {
            headers = true;
            free(lines.v[i]);
        } else {
            lines.v[kept++] = lines.v[i];
        }
    }
    lines.n = kept;
    /* text before the first opener is a Find that lost its header only if it already reads as one */
    size_t head = 0;
    while (head < lines.n && !parse_opener(lines.v[head])) head++;
    if (head) {
        bool reads = false;
        for (size_t i = 0; i < head && !reads; i++)
            reads = trimmed_is(lines.v[i], SL_PUT) || has_char(lines.v[i], SL_SEL_OPEN) || has_char(lines.v[i], SL_SEL_CLOSE);
        if (!reads) {
            char *h = join_range(lines.v, 0, head, "\n");
            reads = sl_has_marker_lines(h);
            free(h);
        }
        if (reads) strvec_insert(&lines, 0, xstrdup(SL_OPEN));
    }
    bool literal_ir = false;
    for (size_t i = 0; i < lines.n && !literal_ir; i++) {
        place_t at;
        const char *enc;
        literal_ir = str_starts(lines.v[i], IR_BLOCK) || str_starts(lines.v[i], IR_EMBEDDED) ||
                     insert_line(lines.v[i], &at, &enc);
    }
    if (!headers && !literal_ir) {
        strvec_t r;
        if (recover_alternating_separators(&lines, content, &r)) {
            strvec_free(&lines);
            lines = r;
        }
        if (recover_bracket_pairs(&lines, content, &r)) {
            strvec_free(&lines);
            lines = r;
        }
    }
    enum { S_OUT, S_PAT, S_RW } state = S_OUT;
    rows_t pattern = {0}, rewrite = {0};
    char *reference = NULL;
    strvec_t pending_msgs = {0};
    sizes_t pending_idx = {0};
    /* the planner uses the cut's index to resolve its original selector */
    bool have_cut = false, cut_structural = false;
    size_t cut_number = 0;
    char *block = NULL, *selector = NULL;
    /* text outside any operation: (first input line, its text, line count) */
    size_t stray_line = 0, stray_count = 0;
    char *stray_text = NULL;
    collect_ctx_t x = {&lines, content, path, &pattern, &rewrite, NULL, false, &pending_msgs, &pending_idx, false, 0, 0};
    bool ok = true;

    for (size_t index = 0; index < lines.n && ok; index++) {
        const char *line = lines.v[index];
        free(selector);
        selector = block;
        block = NULL;
        if (str_starts(line, IR_BLOCK) && !(block = block_selector(line + strlen(IR_BLOCK)))) {
            *err = perr("Invalid block selector: expected a JSON string");
            ok = false;
            break;
        }
        if (str_starts(line, IR_BLANKS)) {
            if (state == S_RW) {
                const char *f = line + strlen(IR_BLANKS);
                char *fe = NULL, *re = NULL;
                unsigned long long fb = isdigit((unsigned char)*f) ? strtoull(f, &fe, 10) : 0;
                unsigned long long rb = fe && *fe == ' ' && isdigit((unsigned char)fe[1]) ? strtoull(fe + 1, &re, 10) : 0;
                x.have_blanks = re && !*re;
                x.find_blanks = (size_t)fb;
                x.rewrite_blanks = (size_t)rb;
            }
            continue;
        }
        int opener = parse_opener(line);
        char *trimmed = sl_trim(line);
        bool has_reference = register_reference(trimmed) != NULL;
        x.reference = reference;
        int act = -1;
        place_t at = AT_BEFORE;
        const char *encoded = "";
        if (insert_line(line, &at, &encoded)) act = ACT_INSERT;
        else if (str_starts(line, IR_BLOCK_REPLACE)) {
            act = ACT_REPLACE;
            encoded = line + strlen(IR_BLOCK_REPLACE);
        } else {
            act = bodyless_action(line, &at);
        }
        if (act >= 0) {
            const char *header = act_header(act, at);
            if (state == S_RW) settle_operation(col, &x, index); /* only the action lacks its own *** Find */
            /* every new cut supersedes the previous one, even when its selector is rejected: a later paste must not move
             * the old block */
            if (act == ACT_CUT && have_cut) {
                have_cut = false;
                col_revoke(col, cut_number, unpasted_cut(cut_number, cut_structural));
            }
            if (state != S_PAT || (!selector && !pattern.has_content)) {
                size_t number = col->ops.n + 1;
                col_clear_poison(col);
                col_reject(col, PERRF("Operation %zu needs a non-empty *** Find before %s.", number, header));
                state = S_OUT;
                free(trimmed);
                continue;
            }
            /* a selector that continues past its opening line holds only where the file shows those lines under it;
             * otherwise they were a body */
            if (selector && strchr(selector, '\n')) {
                sizes_t rows = sl_opener_rows(content, selector);
                bool none = !rows.n;
                vec_free(&rows);
                if (none) {
                    int ba = act == ACT_CUT ? BA_CUT : act == ACT_PASTE ? BA_PASTE : act == ACT_INSERT ? BA_INSERT : BA_DELETE;
                    col_reject(col, block_body_error(ba, at));
                    state = S_OUT;
                    free(trimmed);
                    continue;
                }
            }
            size_t number = col->ops.n + 1;
            srw_t rw;
            memset(&rw, 0, sizeof rw);
            bool have = true;
            if (act == ACT_REPLACE || act == ACT_INSERT) {
                char *text = json_string(encoded);
                if (!text) {
                    *err = PERRF("Invalid %s body: %s", header, "expected a JSON string");
                    ok = false;
                } else if (act == ACT_INSERT) {
                    rw.kind = RW_INSERT;
                    rw.text = text;
                    rw.at = at;
                } else if (selector) {
                    rw.kind = RW_EXPLICIT;
                    rw.text = text;
                } else {
                    *err = perr("Unexpected literal block replacement.");
                    ok = false;
                    free(text);
                }
            } else if (x.all) {
                col_reject(col, PERRF("Operation %zu: %s moves one block; drop all.", number, header));
                have = false;
            } else if (act == ACT_CUT) {
                rw.kind = RW_CUT;
            } else if (have_cut) {
                have_cut = false;
                rw.kind = RW_PASTE;
                rw.cut = cut_number;
                rw.at = at;
            } else {
                col_reject(col,
                           selector ? PERRF("Operation %zu has %s but nothing is cut. Use *** Cut Block: "
                                            "<opening-line prefix> first; each cut pastes once.",
                                            number, ba_header(BA_PASTE, at))
                                    : PERRF("Operation %zu has %s but nothing is cut. Quote the block to move in a *** "
                                            "Find followed by *** Cut first; each *** Cut pastes once.",
                                            number, header));
                have = false;
            }
            free(trimmed);
            if (!ok) break;
            state = S_OUT;
            if (!have) continue;
            if (selector && sl_blank(selector)) {
                rw_free(&rw);
                col_reject(col, perr(BLOCK_SELECTOR_ERROR));
                continue;
            }
            char *source = selector ? xstrdup(selector) : normalize_find(pattern.lines.v, pattern.lines.n);
            sop_t op;
            serr_t e = {0};
            bool lok = literal_operation(source, rw, x.all, selector != NULL, number, &op, &e);
            free(source);
            settle_op(col, lok, op, e);
            if (act == ACT_CUT && col->ops.n && col->ops.v[col->ops.n - 1].rw.kind == RW_CUT) {
                have_cut = true;
                cut_number = number;
                cut_structural = selector != NULL;
            }
            continue;
        }
        if (selector) {
            *err = perr("Invalid internal block instruction.");
            free(trimmed);
            ok = false;
            break;
        }
        if (str_starts(line, IR_EMBEDDED)) {
            if (state != S_PAT || pattern.has_content) {
                *err = perr("Unexpected embedded edit.");
                free(trimmed);
                ok = false;
                break;
            }
            char *source = json_string(line + strlen(IR_EMBEDDED));
            if (!source) {
                *err = perr("Invalid embedded edit: expected a JSON string");
                free(trimmed);
                ok = false;
                break;
            }
            sop_t op;
            serr_t e = {0};
            bool lok = col->poisoned ? false : create_operation_text(source, "", x.all, col->ops.n + 1, false, &op, &e);
            if (col->poisoned) col_settle_begin(col);
            else settle_op(col, lok, op, e);
            free(source);
            state = S_OUT;
            free(trimmed);
            continue;
        }
        if (is_ordinal_opener(line)) {
            *err = PERRF("%s is not a valid opener. Use a *** Find that matches once — add context only the intended "
                         "match has — or *** Edit File: path all to change every match.",
                         trimmed);
            free(trimmed);
            ok = false;
            break;
        }
        if (!strcmp(trimmed, SL_OPEN SL_PUT)) {
            if (state == S_PAT && pattern.has_content) state = S_RW;
            free(trimmed);
            continue;
        }
        if (!opener && (str_starts(trimmed, SL_OPEN) ||
                        (str_starts(trimmed, SL_PUT) && strcmp(trimmed, SL_PUT) != 0 && !has_reference))) {
            char *json = json_quote(trimmed);
            *err = PERRF("Invalid control line %s; use only " SL_OPEN ", " SL_OPEN "*, " SL_PUT ", or " SL_PUT
                         "N in REWRITE.",
                         json);
            free(json);
            free(trimmed);
            ok = false;
            break;
        }
        if (state == S_OUT) {
            if (opener) {
                x.all = opener == OPENER_ALL;
                rows_clear(&pattern);
                rows_clear(&rewrite);
                free(reference);
                reference = NULL;
                state = S_PAT;
            } else if (*trimmed) {
                /* prose or a stray line between operations: skipped, the operations around it still apply */
                if (stray_text) stray_count++;
                else {
                    stray_line = index + 1;
                    stray_text = xstrdup(trimmed);
                    stray_count = 1;
                }
            }
            free(trimmed);
            continue;
        }
        if (state == S_PAT) {
            bool balanced = pattern.opens == pattern.closes;
            if (!strcmp(trimmed, SL_PUT) || (!strcmp(trimmed, "***") && balanced && pattern.has_content) ||
                (!strcmp(trimmed, SL_SEL_CLOSE) && balanced && pattern.has_content)) {
                state = S_RW;
            } else if (has_reference && balanced) {
                if (!pattern.has_content) col_poison(col, PERRF("%s is valid only in REWRITE, never MATCH.", trimmed));
                state = S_RW;
                free(reference);
                reference = xstrdup(trimmed);
            } else if (opener) {
                if (pattern.has_content) settle_pattern(col, &x, index, false);
                x.all = opener == OPENER_ALL;
                rows_clear(&pattern);
                rows_clear(&rewrite);
                free(reference);
                reference = NULL;
            } else {
                rows_push(&pattern, line);
            }
            free(trimmed);
            continue;
        }
        if (opener) {
            settle_operation(col, &x, index);
            x.all = opener == OPENER_ALL;
            rows_clear(&pattern);
            rows_clear(&rewrite);
            free(reference);
            reference = NULL;
            state = S_PAT;
        } else if (!strcmp(trimmed, "***")) {
        } else if (!strcmp(trimmed, SL_PUT)) {
            const char *next = NULL;
            for (size_t k = index + 1; k < lines.n && !next; k++)
                if (!sl_blank(lines.v[k])) next = lines.v[k];
            if (next && !parse_opener(next))
                col_poison(col, PERRF("Operation %zu has a second " SL_PUT " line.", col->ops.n + 1));
        } else if (!strcmp(trimmed, SL_SEL_CLOSE) && rewrite.opens == rewrite.closes) {
        } else {
            rows_push(&rewrite, line);
        }
        free(trimmed);
    }
    if (ok) {
        x.reference = reference;
        if (state == S_RW) settle_operation(col, &x, lines.n);
        else if (state == S_PAT) settle_pattern(col, &x, lines.n, streaming);
        if (block) {
            *err = perr("Invalid internal block instruction.");
            ok = false;
        }
    }
    if (ok) {
        /* while streaming, the paste may simply not have arrived yet */
        if (have_cut && !streaming) col_revoke(col, cut_number, unpasted_cut(cut_number, cut_structural));
        VEC(srej_t) forward = {0};
        for (size_t index = 0; index < col->ops.n; index++) {
            const sop_t *o = &col->ops.v[index];
            if (o->block || (o->rw.kind != RW_EXPLICIT && o->rw.kind != RW_INLINE)) continue;
            strvec_t rws = {0};
            op_rewrites(o, false, &rws);
            char *found = NULL;
            for (size_t r = 0; r < rws.n && !found; r++) {
                strvec_t rl = sl_split(rws.v[r]);
                for (size_t k = 0; k < rl.n && !found; k++) {
                    char *t = sl_trim(rl.v[k]);
                    const char *ref = register_reference(t);
                    if (ref) {
                        errno = 0;
                        unsigned long long v = strtoull(ref, NULL, 10);
                        if (errno != ERANGE && v > index) found = xstrdup(ref);
                    }
                    free(t);
                }
                strvec_free(&rl);
            }
            strvec_free(&rws);
            if (found) {
                srej_t f = {index + 1, PERRF(SL_PUT "%s must reference an earlier operation, not self/forward.", found)};
                vec_push(&forward, f);
                free(found);
            }
        }
        for (size_t i = 0; i < forward.n; i++) col_revoke(col, forward.v[i].number, forward.v[i].err);
        vec_free(&forward);
        VEC(srej_t) unjustified = {0};
        for (size_t p = 0; p < pending_idx.n; p++) {
            size_t index = pending_idx.v[p];
            char *np = sl_norm(col->ops.v[index].pattern_text);
            char *ref_line = xasprintf(SL_PUT "%zu", index + 1);
            bool justified = false;
            for (size_t o = 0; o < col->ops.n && !justified; o++) {
                if (o == index) continue;
                strvec_t rws = {0};
                op_rewrites(&col->ops.v[o], true, &rws);
                for (size_t r = 0; r < rws.n && !justified; r++) {
                    char *nr = sl_norm(rws.v[r]);
                    justified = strstr(nr, np) != NULL;
                    free(nr);
                    if (!justified) {
                        strvec_t rl = sl_split(rws.v[r]);
                        for (size_t k = 0; k < rl.n && !justified; k++) justified = trimmed_is(rl.v[k], ref_line);
                        strvec_free(&rl);
                    }
                }
                strvec_free(&rws);
            }
            free(np);
            free(ref_line);
            if (!justified) {
                srej_t u = {index + 1, perr(pending_msgs.v[p])};
                vec_push(&unjustified, u);
            }
        }
        for (size_t i = 0; i < unjustified.n; i++) col_revoke(col, unjustified.v[i].number, unjustified.v[i].err);
        vec_free(&unjustified);
        if (stray_text) {
            char *snippet = display_snippet(stray_text);
            char *more = stray_count > 1 ? xasprintf(" and %zu more line(s)", stray_count - 1) : xstrdup("");
            strvec_push_own(notes, xasprintf("Note: ignored text outside any operation (input line %zu: %s%s). Start "
                                             "every edit with *** Find.",
                                             stray_line, snippet, more));
            free(snippet);
            free(more);
        }
    }
    free(stray_text);
    free(selector);
    free(block);
    free(reference);
    strvec_free(&pattern.lines);
    strvec_free(&rewrite.lines);
    strvec_free(&pending_msgs);
    vec_free(&pending_idx);
    strvec_free(&lines);
    return ok;
}

/* one section's operations, parsed leniently: an operation that does not parse is rejected alone; only a section where
 * no operation parses, or whose structure cannot be read at all, fails to parse */
bool sl_parse_section(const char *input, const char *content, const char *path, bool streaming, psection_t *out,
                      serr_t *err) {
    collected_t col;
    memset(&col, 0, sizeof col);
    strvec_t notes = {0};
    serr_t e = {0};
    bool ok = collect_section(input, content, path, streaming, &col, &notes, &e);
    col_clear_poison(&col);
    memset(out, 0, sizeof *out);
    if (ok && col.rejected.n < col.ops.n) {
        out->ops = col.ops;
        out->rejected = col.rejected;
        out->notes = notes;
        return true;
    }
    if (ok && !col.ops.n)
        *err = perr("Empty patch. Provide *** Find followed by *** Replace, *** Insert Before, or *** Insert After.");
    else if (ok || col.rejected.n) {
        *err = col.rejected.v[0].err;
        col.rejected.v[0].err.msg = NULL;
        sl_err_free(&e);
    } else {
        *err = e;
    }
    sl_ops_free(&col.ops);
    sl_rejs_free(&col.rejected);
    strvec_free(&notes);
    return false;
}
