/* latex.c - LaTeX math as terminal text: a port of omp's pi-tui text/latex/parse.ts (the math tree),
 * text/latex/inline.ts (one-line unicode rendering with SGR styles), text/latex-block.ts (2-D display layout),
 * text/latex.ts (latexToUnicode, renderMathInText) and pi-utils math-delimiters.ts (where a span or block begins and
 * ends). Glyph tables: latex_symbols.h (build-tools/extract_latex_symbols.py). Everything a call builds lives in one
 * arena freed when it returns. */
#include "tui/latex.h"

#include "tui/ansi.h"
#include "tui/latex_symbols.h"
#include "tui/theme.h"

#include <ctype.h>
#include <math.h>
#include <strings.h>

/* ---------- arena ---------- */

typedef struct {
    VEC(void *) blocks; /* freed */
    VEC(void *) vecs;   /* VEC structs whose element arrays are freed too */
} arena_t;

static void *ar_new(arena_t *a, size_t sz) {
    void *p = xcalloc(1, sz);
    vec_push(&a->blocks, p);
    return p;
}

/* a zeroed VEC(T) struct (every VEC shares the {v, n, cap} layout) */
static void *ar_vec(arena_t *a, size_t sz) {
    void *p = ar_new(a, sz);
    vec_push(&a->vecs, p);
    return p;
}

static char *ar_own(arena_t *a, char *s) {
    vec_push(&a->blocks, s);
    return s;
}

static char *ar_strn(arena_t *a, const char *s, size_t n) { return ar_own(a, xstrndup(s, n)); }

static char *ar_fmt(arena_t *a, const char *fmt, ...) PRINTF_LIKE(2, 3);
static char *ar_fmt(arena_t *a, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *s = xvasprintf(fmt, ap);
    va_end(ap);
    return ar_own(a, s);
}

/* ---------- text helpers (JS string semantics over UTF-8) ---------- */

/* String.prototype.trim's white space */
static bool js_ws(uint32_t cp) {
    return cp == ' ' || (cp >= 0x09 && cp <= 0x0d) || cp == 0xa0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200a) ||
           cp == 0x2028 || cp == 0x2029 || cp == 0x202f || cp == 0x205f || cp == 0x3000 || cp == 0xfeff;
}

static size_t trim_start_len(const char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint32_t cp;
        int k = utf8_decode(s + i, n - i, &cp);
        if (!js_ws(cp)) break;
        i += (size_t)k;
    }
    return i;
}

static size_t trim_end_len(const char *s, size_t n) { /* length without trailing white space */
    size_t e = n;
    while (e > 0) {
        size_t b = e - 1;
        while (b > 0 && ((unsigned char)s[b] & 0xc0) == 0x80) b--;
        uint32_t cp;
        utf8_decode(s + b, e - b, &cp);
        if (!js_ws(cp)) break;
        e = b;
    }
    return e;
}

static bool blank(const char *s) { return trim_start_len(s, strlen(s)) == strlen(s); }

static char *ar_trim(arena_t *a, const char *s, size_t n) {
    size_t st = trim_start_len(s, n);
    size_t e = trim_end_len(s, n);
    return ar_strn(a, s + st, e > st ? e - st : 0);
}

/* the next grapheme (a code point and the zero-width ones joined to it) */
static size_t grapheme_len(const char *s, size_t n) {
    if (!n) return 0;
    uint32_t cp, prev;
    size_t i = (size_t)utf8_decode(s, n, &cp);
    prev = cp;
    while (i < n) {
        uint32_t nx;
        int k = utf8_decode(s + i, n - i, &nx);
        bool join = prev == 0x200d || nx == 0x200d || (nx >= 0xfe00 && nx <= 0xfe0f) || (nx >= 0x1f3fb && nx <= 0x1f3ff) ||
                    (tui_cp_width(nx) == 0 && nx >= 0x300);
        if (!join) break;
        prev = nx;
        i += (size_t)k;
    }
    return i;
}

static size_t grapheme_count(const char *s) {
    size_t n = strlen(s), c = 0;
    for (size_t i = 0; i < n; i += grapheme_len(s + i, n - i)) c++;
    return c;
}

static const char *kv_get(const latex_kv_t *t, size_t n, const char *k) {
    for (size_t i = 0; i < n; i++)
        if (!strcmp(t[i].k, k)) return t[i].v;
    return NULL;
}
#define KV(T, k) kv_get(T, ARRAY_LEN(T), k)

/* ---------- the math tree (latex/parse.ts) ---------- */

enum { MK_TEXT, MK_GROUP, MK_STYLE, MK_FONT, MK_FRAC, MK_SQRT, MK_OP, MK_SCRIPTS, MK_ACCENT, MK_DELIM, MK_MIDDLE,
       MK_BRACE, MK_ENV, MK_WRAP, MK_XARROW };
enum { FN_NONE, FN_BB, FN_CAL, FN_FRAK, FN_SCR, FN_BOLD, FN_ITALIC, FN_PLAIN };

typedef struct mnode mnode_t;
typedef VEC(mnode_t *) mlist_t;
typedef VEC(mlist_t *) mrow_t;
typedef VEC(mrow_t *) mrows_t;

typedef struct {
    const char *model; /* NULL: none */
    const char *value;
} colorspec_t;

typedef struct {
    int bold, italic; /* -1 unset */
    const colorspec_t *fg, *bg;
} stylechg_t;

struct mnode {
    int k;
    const char *t;
    mlist_t *c, *num, *den, *index, *sub, *sup, *above, *below;
    bool bar, limits, stack, each, over;
    mnode_t *base;
    int first; /* 0 sub, 1 sup */
    const char *mark, *left, *right, *name, *spec, *open, *close;
    mrows_t *rows;
    stylechg_t style;
    int font;
};

typedef struct {
    bool cmd;
    const char *s; /* the character, or the command name */
    size_t start, end;
    bool newline;
} ltok_t;

typedef struct {
    arena_t *a;
    const char *src;
    VEC(ltok_t) toks;
    size_t at;
} lparser_t;

typedef struct {
    bool env, left, bracket, row;
} stops_t;

static mlist_t *ml_new(arena_t *a) { return ar_vec(a, sizeof(mlist_t)); }

static mnode_t *mn_new(arena_t *a, int k) {
    mnode_t *n = ar_new(a, sizeof *n);
    n->k = k;
    n->style.bold = n->style.italic = -1;
    return n;
}

static mnode_t *mn_text(arena_t *a, const char *t) {
    mnode_t *n = mn_new(a, MK_TEXT);
    n->t = t;
    return n;
}

static void ml_push(mlist_t *l, mnode_t *n) { vec_push(l, n); }
static void ml_cat(mlist_t *l, const mlist_t *x) {
    for (size_t i = 0; x && i < x->n; i++) vec_push(l, x->v[i]);
}

static bool latin(char c) { return isalpha((unsigned char)c); }

static void tokenize(lparser_t *p) {
    const char *s = p->src;
    size_t n = strlen(s), i = 0;
    while (i < n) {
        char ch = s[i];
        if (ch == '%') {
            while (i < n && s[i] != '\n') i++;
            continue;
        }
        uint32_t cp;
        int k = utf8_decode(s + i, n - i, &cp);
        if (js_ws(cp)) {
            size_t st = i;
            bool nl = false;
            while (i < n) {
                int k2 = utf8_decode(s + i, n - i, &cp);
                if (!js_ws(cp)) break;
                if (cp == '\n') nl = true;
                i += (size_t)k2;
            }
            ltok_t t = {false, " ", st, i, nl};
            vec_push(&p->toks, t);
            continue;
        }
        if (ch == '\\') {
            size_t st = i++;
            if (i >= n) {
                ltok_t t = {false, "\\", st, i, false};
                vec_push(&p->toks, t);
                break;
            }
            if (latin(s[i])) {
                while (i < n && latin(s[i])) i++;
                /* a starred environment-like command keeps its star (`\operatorname*`) */
                if (i < n && s[i] == '*' && i - st - 1 == 12 && !strncmp(s + st + 1, "operatorname", 12)) i++;
            } else {
                uint32_t c2;
                i += (size_t)utf8_decode(s + i, n - i, &c2);
            }
            ltok_t t = {true, ar_strn(p->a, s + st + 1, i - st - 1), st, i, false};
            vec_push(&p->toks, t);
            continue;
        }
        ltok_t t = {false, ar_strn(p->a, s + i, (size_t)k), i, i + (size_t)k, false};
        vec_push(&p->toks, t);
        i += (size_t)k;
    }
}

static const struct {
    const char *name, *mark;
    bool each;
} ACCENTS[] = {{"hat", "\xcc\x82", false},        {"widehat", "\xcc\x82", false},   {"check", "\xcc\x8c", false},
               {"tilde", "\xcc\x83", false},      {"widetilde", "\xcc\x83", false}, {"bar", "\xcc\x84", false},
               {"overline", "\xcc\x85", true},    {"underline", "\xcc\xb2", true},  {"vec", "\xe2\x83\x97", false},
               {"overrightarrow", "\xe2\x83\x97", false}, {"overleftarrow", "\xe2\x83\x96", false},
               {"dot", "\xcc\x87", false},        {"ddot", "\xcc\x88", false},      {"dddot", "\xe2\x83\x9b", false},
               {"acute", "\xcc\x81", false},      {"grave", "\xcc\x80", false},     {"breve", "\xcc\x86", false},
               {"mathring", "\xcc\x8a", false}};

static const struct {
    const char *name;
    int font;
} FONTS[] = {{"mathbb", FN_BB},       {"Bbb", FN_BB},          {"mathcal", FN_CAL},      {"mathscr", FN_SCR},
             {"mathfrak", FN_FRAK},   {"mathbf", FN_BOLD},     {"boldsymbol", FN_BOLD},  {"bm", FN_BOLD},
             {"pmb", FN_BOLD},        {"mathit", FN_ITALIC},   {"mathrm", FN_PLAIN},     {"mathsf", FN_PLAIN},
             {"mathtt", FN_PLAIN},    {"text", FN_PLAIN},      {"textrm", FN_PLAIN},     {"texttt", FN_PLAIN},
             {"textsf", FN_PLAIN},    {"textnormal", FN_PLAIN}, {"mbox", FN_PLAIN},      {"hbox", FN_PLAIN},
             {"operatorname", FN_PLAIN}, {"operatorname*", FN_PLAIN}};

static const struct {
    const char *name;
    int bold, italic;
} STYLES[] = {{"textbf", 1, -1}, {"textit", -1, 1}, {"textsl", -1, 1},       {"emph", -1, 1},
              {"textmd", 0, -1}, {"textup", -1, 0}, {"textnormal", 0, 0}};

static const latex_kv_t DELIMITER_COMMANDS[] = {
    {"{", "{"},     {"}", "}"},         {"|", "\xe2\x80\x96"},     {"langle", "\xe2\x9f\xa8"}, {"rangle", "\xe2\x9f\xa9"},
    {"lfloor", "\xe2\x8c\x8a"}, {"rfloor", "\xe2\x8c\x8b"}, {"lceil", "\xe2\x8c\x88"}, {"rceil", "\xe2\x8c\x89"},
    {"vert", "|"},  {"lvert", "|"},     {"rvert", "|"},           {"Vert", "\xe2\x80\x96"},   {"lVert", "\xe2\x80\x96"},
    {"rVert", "\xe2\x80\x96"}, {"backslash", "\\"}, {"uparrow", "\xe2\x86\x91"}, {"downarrow", "\xe2\x86\x93"}};

static const char *const SIZE_COMMANDS[] = {"big",   "Big",   "bigg",   "Bigg",   "bigl",   "bigr", "Bigl",
                                            "Bigr",  "biggl", "biggr",  "Biggl",  "Biggr",  "bigm", "Bigm"};

static const char *const IGNORED[] = {"displaystyle", "textstyle", "scriptstyle", "scriptscriptstyle", "nonumber",
                                      "notag",        "hline",     "left.",       "right.",            "limits",
                                      "nolimits",     "allowbreak", "middle.",    "centering",         "rm",
                                      "it",           "bf",        "cal",         "mathstrut",         "strut"};

static const latex_kv_t SPACES[] = {{",", " "},       {":", " "},        {";", " "},          {">", " "},
                                    {" ", " "},       {"!", ""},         {"quad", "  "},      {"qquad", "    "},
                                    {"enspace", " "}, {"thinspace", " "}, {"medspace", " "},  {"thickspace", " "},
                                    {"negthinspace", ""}};

static const latex_kv_t ARROWS[] = {{"xrightarrow", "\xe2\x86\x92"},     {"xleftarrow", "\xe2\x86\x90"},
                                    {"xRightarrow", "\xe2\x87\x92"},     {"xLeftarrow", "\xe2\x87\x90"},
                                    {"xleftrightarrow", "\xe2\x86\x94"}, {"xLeftrightarrow", "\xe2\x87\x94"},
                                    {"xmapsto", "\xe2\x86\xa6"},         {"xhookrightarrow", "\xe2\x86\xaa"},
                                    {"xhookleftarrow", "\xe2\x86\xa9"}};

static const latex_kv_t NEGATED[] = {
    {"=", "\xe2\x89\xa0"}, {"<", "\xe2\x89\xae"}, {">", "\xe2\x89\xaf"},
    {"\xe2\x88\x88", "\xe2\x88\x89"}, {"\xe2\x88\x8b", "\xe2\x88\x8c"}, {"\xe2\x8a\x82", "\xe2\x8a\x84"},
    {"\xe2\x8a\x83", "\xe2\x8a\x85"}, {"\xe2\x8a\x86", "\xe2\x8a\x88"}, {"\xe2\x8a\x87", "\xe2\x8a\x89"},
    {"\xe2\x89\xa4", "\xe2\x89\xb0"}, {"\xe2\x89\xa5", "\xe2\x89\xb1"}, {"\xe2\x89\xa1", "\xe2\x89\xa2"},
    {"\xe2\x88\xbc", "\xe2\x89\x81"}, {"\xe2\x89\x88", "\xe2\x89\x89"}, {"\xe2\x89\x83", "\xe2\x89\x84"},
    {"\xe2\x89\x85", "\xe2\x89\x87"}, {"\xe2\x88\xa3", "\xe2\x88\xa4"}, {"\xe2\x88\xa5", "\xe2\x88\xa6"},
    {"\xe2\x88\x83", "\xe2\x88\x84"}};

static bool in_list(const char *const *l, size_t n, const char *s) {
    for (size_t i = 0; i < n; i++)
        if (!strcmp(l[i], s)) return true;
    return false;
}

static ltok_t *peek(lparser_t *p) { return p->at < p->toks.n ? &p->toks.v[p->at] : NULL; }

static bool is_char(lparser_t *p, const char *ch) {
    ltok_t *t = peek(p);
    return t && !t->cmd && !strcmp(t->s, ch);
}

static bool is_stop(const ltok_t *t, stops_t st) {
    if (!t->cmd) {
        if (!strcmp(t->s, "}")) return true;
        if (st.row && t->newline) return true;
        if (st.env && !strcmp(t->s, "&")) return true;
        if (st.bracket && !strcmp(t->s, "]")) return true;
        return false;
    }
    if (st.row && !strcmp(t->s, "\\")) return true;
    if (st.env && (!strcmp(t->s, "\\") || !strcmp(t->s, "end") || !strcmp(t->s, "cr"))) return true;
    if (st.left && !strcmp(t->s, "right")) return true;
    return false;
}

static mlist_t *sequence(lparser_t *p, stops_t st);
static mlist_t *atom(lparser_t *p);

static void skip_spaces(lparser_t *p) {
    while (is_char(p, " ")) p->at++;
}

static void close_brace(lparser_t *p) {
    if (is_char(p, "}")) p->at++;
}

static mlist_t *argument(lparser_t *p) {
    skip_spaces(p);
    ltok_t *t = peek(p);
    if (!t) return ml_new(p->a);
    if (!t->cmd && !strcmp(t->s, "{")) {
        p->at++;
        mlist_t *l = sequence(p, (stops_t){0});
        close_brace(p);
        return l;
    }
    if (!t->cmd && !strcmp(t->s, "}")) return ml_new(p->a);
    return atom(p);
}

/* an optional `[…]` argument, or NULL */
static mlist_t *optional(lparser_t *p) {
    size_t save = p->at;
    skip_spaces(p);
    if (!is_char(p, "[")) {
        p->at = save;
        return NULL;
    }
    p->at++;
    mlist_t *l = sequence(p, (stops_t){.bracket = true});
    if (is_char(p, "]")) p->at++;
    return l;
}

static const char *raw_argument(lparser_t *p) {
    skip_spaces(p);
    ltok_t *open = peek(p);
    if (!open) return "";
    if (open->cmd || strcmp(open->s, "{")) {
        p->at++;
        return open->s;
    }
    int depth = 0;
    for (size_t i = p->at; i < p->toks.n; i++) {
        ltok_t *t = &p->toks.v[i];
        if (t->cmd) continue;
        if (!strcmp(t->s, "{")) depth++;
        else if (!strcmp(t->s, "}") && --depth == 0) {
            p->at = i + 1;
            return ar_trim(p->a, p->src + open->end, t->start - open->end);
        }
    }
    p->at = p->toks.n;
    return ar_trim(p->a, p->src + open->end, strlen(p->src + open->end));
}

static const char *raw_optional(lparser_t *p) {
    size_t save = p->at;
    skip_spaces(p);
    ltok_t *open = peek(p);
    if (!open || open->cmd || strcmp(open->s, "[")) {
        p->at = save;
        return NULL;
    }
    for (size_t i = p->at + 1; i < p->toks.n; i++) {
        ltok_t *t = &p->toks.v[i];
        if (!t->cmd && !strcmp(t->s, "]")) {
            p->at = i + 1;
            return ar_trim(p->a, p->src + open->end, t->start - open->end);
        }
    }
    p->at = save;
    return NULL;
}

static colorspec_t *color_argument(lparser_t *p) {
    colorspec_t *c = ar_new(p->a, sizeof *c);
    c->model = raw_optional(p);
    c->value = raw_argument(p);
    return c;
}

static const char *delimiter_tok(lparser_t *p) {
    skip_spaces(p);
    ltok_t *t = peek(p);
    if (!t) return "";
    p->at++;
    if (!t->cmd) return !strcmp(t->s, ".") ? "" : t->s;
    if (!strcmp(t->s, ".")) return "";
    const char *d = KV(DELIMITER_COMMANDS, t->s);
    if (!d) d = KV(LX_SYMBOLS, t->s);
    return d ? d : "";
}

static void attach_script(lparser_t *p, mlist_t *nodes, bool sup, mlist_t *content) {
    mnode_t *last = nodes->n ? nodes->v[nodes->n - 1] : NULL;
    if (last && last->k == MK_SCRIPTS && !(sup ? last->sup : last->sub) && !last->stack) {
        if (sup) last->sup = content;
        else last->sub = content;
        return;
    }
    if (last) nodes->n--;
    mnode_t *base = last && last->k == MK_TEXT && !strcmp(last->t, " ") ? NULL : last;
    if (last && !base) ml_push(nodes, last);
    mnode_t *s = mn_new(p->a, MK_SCRIPTS);
    s->base = base;
    if (sup) s->sup = content;
    else s->sub = content;
    s->first = sup ? 1 : 0;
    ml_push(nodes, s);
}

static mlist_t *one(arena_t *a, mnode_t *n) {
    mlist_t *l = ml_new(a);
    ml_push(l, n);
    return l;
}

static mnode_t *environment(lparser_t *p, const char *name);

static mlist_t *command(lparser_t *p, const char *name) {
    arena_t *a = p->a;
    const char *v;
    if ((v = KV(LX_SYMBOLS, name))) return one(a, mn_text(a, v));
    if ((v = KV(SPACES, name))) return *v ? one(a, mn_text(a, v)) : ml_new(a);
    if ((v = KV(LX_BIG_OPERATORS, name)) || (v = KV(LX_INTEGRALS, name))) {
        mnode_t *o = mn_new(a, MK_OP);
        o->t = v;
        o->limits = KV(LX_BIG_OPERATORS, name) != NULL;
        return one(a, o);
    }
    if (KV(LX_LIMIT_FUNCTIONS, name)) {
        mnode_t *o = mn_new(a, MK_OP);
        o->t = name;
        o->limits = true;
        return one(a, o);
    }
    if (KV(LX_FUNCTIONS, name)) return one(a, mn_text(a, name));
    if (in_list(IGNORED, ARRAY_LEN(IGNORED), name)) return ml_new(a);
    for (size_t i = 0; i < ARRAY_LEN(ACCENTS); i++)
        if (!strcmp(ACCENTS[i].name, name)) {
            mnode_t *n = mn_new(a, MK_ACCENT);
            n->mark = ACCENTS[i].mark;
            n->each = ACCENTS[i].each;
            n->c = argument(p);
            return one(a, n);
        }
    int si = -1, fi = -1;
    for (size_t i = 0; i < ARRAY_LEN(STYLES); i++)
        if (!strcmp(STYLES[i].name, name)) si = (int)i;
    for (size_t i = 0; i < ARRAY_LEN(FONTS); i++)
        if (!strcmp(FONTS[i].name, name)) fi = (int)i;
    if (si >= 0 || fi >= 0) {
        mnode_t *f = NULL;
        if (fi >= 0) {
            f = mn_new(a, MK_FONT);
            f->font = FONTS[fi].font;
            f->c = argument(p);
        }
        if (si < 0) return one(a, f);
        mnode_t *s = mn_new(a, MK_STYLE);
        s->style.bold = STYLES[si].bold;
        s->style.italic = STYLES[si].italic;
        s->c = f ? one(a, f) : argument(p);
        return one(a, s);
    }
    if ((v = KV(ARROWS, name))) {
        mnode_t *x = mn_new(a, MK_XARROW);
        x->t = v;
        x->below = optional(p);
        x->above = argument(p);
        return one(a, x);
    }
    if (in_list(SIZE_COMMANDS, ARRAY_LEN(SIZE_COMMANDS), name)) {
        const char *d = delimiter_tok(p);
        return *d ? one(a, mn_text(a, d)) : ml_new(a);
    }
    if (!strcmp(name, "frac") || !strcmp(name, "dfrac") || !strcmp(name, "tfrac") || !strcmp(name, "cfrac") ||
        !strcmp(name, "binom") || !strcmp(name, "dbinom") || !strcmp(name, "tbinom")) {
        mnode_t *f = mn_new(a, MK_FRAC);
        f->num = argument(p);
        f->den = argument(p);
        f->bar = strstr(name, "binom") == NULL;
        return one(a, f);
    }
    if (!strcmp(name, "sqrt")) {
        mnode_t *s = mn_new(a, MK_SQRT);
        s->index = optional(p);
        s->c = argument(p);
        return one(a, s);
    }
    if (!strcmp(name, "textcolor") || !strcmp(name, "colorbox")) {
        mnode_t *s = mn_new(a, MK_STYLE);
        if (name[0] == 't') s->style.fg = color_argument(p);
        else s->style.bg = color_argument(p);
        s->c = argument(p);
        return one(a, s);
    }
    if (!strcmp(name, "fcolorbox")) {
        colorspec_t *frame = color_argument(p), *bg = color_argument(p);
        mlist_t *body = argument(p), *out = ml_new(a);
        mnode_t *l = mn_new(a, MK_STYLE), *m = mn_new(a, MK_STYLE), *r = mn_new(a, MK_STYLE);
        l->style.fg = frame;
        l->c = one(a, mn_text(a, "["));
        m->style.bg = bg;
        m->c = body;
        r->style.fg = frame;
        r->c = one(a, mn_text(a, "]"));
        ml_push(out, l);
        ml_push(out, m);
        ml_push(out, r);
        return out;
    }
    if (!strcmp(name, "left")) {
        mnode_t *d = mn_new(a, MK_DELIM);
        d->left = delimiter_tok(p);
        d->c = sequence(p, (stops_t){.left = true});
        ltok_t *t = peek(p);
        d->right = "";
        if (t && t->cmd && !strcmp(t->s, "right")) {
            p->at++;
            d->right = delimiter_tok(p);
        }
        return one(a, d);
    }
    if (!strcmp(name, "right") || !strcmp(name, "middle")) return one(a, mn_text(a, delimiter_tok(p)));
    if (!strcmp(name, "begin")) return one(a, environment(p, raw_argument(p)));
    if (!strcmp(name, "end")) {
        raw_argument(p);
        return ml_new(a);
    }
    static const struct {
        const char *name, *open, *close;
    } WRAPS[] = {{"boxed", "[", "]"}, {"fbox", "[", "]"}, {"pmod", "(mod ", ")"}, {"pod", "(", ")"}, {"tag", " (", ")"}};
    for (size_t i = 0; i < ARRAY_LEN(WRAPS); i++)
        if (!strcmp(WRAPS[i].name, name)) {
            mnode_t *w = mn_new(a, MK_WRAP);
            w->open = WRAPS[i].open;
            w->close = WRAPS[i].close;
            w->c = argument(p);
            return one(a, w);
        }
    if (!strcmp(name, "bmod") || !strcmp(name, "mod")) return one(a, mn_text(a, "mod"));
    if (!strcmp(name, "overset") || !strcmp(name, "stackrel") || !strcmp(name, "underset")) {
        bool under = name[0] == 'u';
        mlist_t *script = argument(p), *base = argument(p);
        mnode_t *g = mn_new(a, MK_GROUP), *s = mn_new(a, MK_SCRIPTS);
        g->c = base;
        s->base = g;
        if (under) s->sub = script;
        else s->sup = script;
        s->first = under ? 0 : 1;
        s->stack = true;
        return one(a, s);
    }
    if (!strcmp(name, "overbrace") || !strcmp(name, "underbrace")) {
        mnode_t *b = mn_new(a, MK_BRACE);
        b->over = name[1] == 'v';
        b->c = argument(p);
        return one(a, b);
    }
    static const char *const GROUPS[] = {"mathop", "mathrel", "mathbin", "mathord", "mathopen", "mathclose", "mathpunct",
                                         "displaylimits"};
    if (in_list(GROUPS, ARRAY_LEN(GROUPS), name)) {
        mnode_t *g = mn_new(a, MK_GROUP);
        g->c = argument(p);
        return one(a, g);
    }
    static const char *const DROPPED[] = {"phantom", "hphantom", "vphantom", "label", "ref", "eqref"};
    if (in_list(DROPPED, ARRAY_LEN(DROPPED), name)) {
        argument(p);
        return ml_new(a);
    }
    if (!strcmp(name, "not")) {
        mlist_t *next = argument(p);
        if (next->n == 1 && next->v[0]->k == MK_TEXT) {
            const char *ng = KV(NEGATED, next->v[0]->t);
            return one(a, mn_text(a, ng ? ng : ar_fmt(a, "%s\xcc\xb8", next->v[0]->t)));
        }
        return next;
    }
    if (!strcmp(name, "\\") || !strcmp(name, "cr")) return one(a, mn_text(a, " "));
    return one(a, mn_text(a, ar_fmt(a, "\\%s", name)));
}

static mlist_t *atom(lparser_t *p) {
    ltok_t *t = peek(p);
    p->at++;
    if (!t->cmd) {
        if (!strcmp(t->s, "{")) {
            mnode_t *g = mn_new(p->a, MK_GROUP);
            g->c = sequence(p, (stops_t){0});
            close_brace(p);
            return one(p->a, g);
        }
        if (!strcmp(t->s, "~")) return one(p->a, mn_text(p->a, " "));
        return one(p->a, mn_text(p->a, t->s));
    }
    return command(p, t->s);
}

static mlist_t *sequence(lparser_t *p, stops_t st) {
    arena_t *a = p->a;
    mlist_t *nodes = ml_new(a);
    int depth = 0;
    for (ltok_t *t = peek(p); t; t = peek(p)) {
        if (st.bracket && !t->cmd && !strcmp(t->s, "[")) depth++;
        if (st.bracket && !t->cmd && !strcmp(t->s, "]") && depth > 0) {
            depth--;
            p->at++;
            ml_push(nodes, mn_text(a, "]"));
            continue;
        }
        if (is_stop(t, st)) break;
        if (!t->cmd && (!strcmp(t->s, "^") || !strcmp(t->s, "_"))) {
            bool sup = t->s[0] == '^';
            p->at++;
            attach_script(p, nodes, sup, argument(p));
            continue;
        }
        if (!t->cmd && !strcmp(t->s, "'")) {
            p->at++;
            size_t primes = 1;
            while (is_char(p, "'")) {
                p->at++;
                primes++;
            }
            sb_t b = SB_INIT;
            if (primes == 2) sb_append(&b, "\xe2\x80\xb3");
            else if (primes == 3) sb_append(&b, "\xe2\x80\xb4");
            else
                for (size_t k = 0; k < primes; k++) sb_append(&b, "\xe2\x80\xb2");
            attach_script(p, nodes, true, one(a, mn_text(a, ar_own(a, sb_detach(&b)))));
            continue;
        }
        if (t->cmd && (!strcmp(t->s, "limits") || !strcmp(t->s, "nolimits"))) {
            p->at++;
            mnode_t *last = nodes->n ? nodes->v[nodes->n - 1] : NULL;
            if (last && last->k == MK_OP) last->limits = !strcmp(t->s, "limits");
            continue;
        }
        if (t->cmd && !strcmp(t->s, "middle") && st.left) {
            p->at++;
            mnode_t *m = mn_new(a, MK_MIDDLE);
            m->t = delimiter_tok(p);
            ml_push(nodes, m);
            continue;
        }
        if (t->cmd && (!strcmp(t->s, "color") || !strcmp(t->s, "bf") || !strcmp(t->s, "it"))) {
            p->at++;
            mnode_t *s = mn_new(a, MK_STYLE);
            if (!strcmp(t->s, "color")) s->style.fg = color_argument(p);
            else if (!strcmp(t->s, "bf")) s->style.bold = 1;
            else s->style.italic = 1;
            s->c = sequence(p, st);
            ml_push(nodes, s);
            continue;
        }
        ml_cat(nodes, atom(p));
    }
    return nodes;
}

static mnode_t *environment(lparser_t *p, const char *name) {
    arena_t *a = p->a;
    mnode_t *e = mn_new(a, MK_ENV);
    e->name = name;
    if (!strcmp(name, "array") || !strcmp(name, "subarray") || !strcmp(name, "tabular")) e->spec = raw_argument(p);
    else if (str_starts(name, "alignat") || str_starts(name, "xalignat")) raw_argument(p);
    e->rows = ar_vec(a, sizeof *e->rows);
    mrow_t *row = ar_vec(a, sizeof *row);
    for (;;) {
        vec_push(row, sequence(p, (stops_t){.env = true}));
        ltok_t *t = peek(p);
        if (!t) break;
        if (!t->cmd && !strcmp(t->s, "&")) {
            p->at++;
            continue;
        }
        if (!t->cmd && !strcmp(t->s, "}")) { /* an unbalanced closer inside an environment: keep going past it */
            p->at++;
            continue;
        }
        if (t->cmd && (!strcmp(t->s, "\\") || !strcmp(t->s, "cr"))) {
            p->at++;
            raw_optional(p);
            vec_push(e->rows, row);
            row = ar_vec(a, sizeof *row);
            continue;
        }
        p->at++; /* \end{name} */
        raw_argument(p);
        break;
    }
    bool empty = row->n == 1;
    for (size_t i = 0; empty && i < row->v[0]->n; i++) {
        mnode_t *n = row->v[0]->v[i];
        if (!(n->k == MK_TEXT && blank(n->t))) empty = false;
    }
    if (!empty || !e->rows->n) vec_push(e->rows, row);
    return e;
}

static void parser_init(lparser_t *p, arena_t *a, const char *src) {
    memset(p, 0, sizeof *p);
    p->a = a;
    p->src = src;
    tokenize(p);
}

static mlist_t *parse_math(arena_t *a, const char *src) {
    lparser_t p;
    parser_init(&p, a, src);
    mlist_t *nodes = ml_new(a);
    while (p.at < p.toks.n) {
        ml_cat(nodes, sequence(&p, (stops_t){0}));
        ltok_t *t = peek(&p);
        if (!t) break;
        p.at++;
        ml_push(nodes, mn_text(a, t->cmd ? ar_fmt(a, "\\%s", t->s) : t->s)); /* a stray closer stays text */
    }
    vec_free(&p.toks);
    return nodes;
}

typedef VEC(mlist_t *) mlists_t;

static void parse_math_rows(arena_t *a, const char *src, mlists_t *rows) {
    lparser_t p;
    parser_init(&p, a, src);
    mlist_t *row = ml_new(a);
    while (p.at < p.toks.n) {
        ml_cat(row, sequence(&p, (stops_t){.row = true}));
        ltok_t *t = peek(&p);
        if (!t) break;
        p.at++;
        if ((!t->cmd && t->newline) || (t->cmd && !strcmp(t->s, "\\"))) {
            if (t->cmd) raw_optional(&p);
            vec_push(rows, row);
            row = ml_new(a);
            continue;
        }
        ml_push(row, mn_text(a, t->cmd ? ar_fmt(a, "\\%s", t->s) : t->s));
    }
    vec_push(rows, row);
    vec_free(&p.toks);
}

/* ---------- colors (latex/inline.ts) ---------- */

typedef struct {
    double r, g, b;
} rgb_t;

static const struct {
    const char *name;
    int r, g, b;
} XCOLOR[] = {{"red", 255, 0, 0},       {"green", 0, 255, 0},     {"blue", 0, 0, 255},        {"cyan", 0, 255, 255},
              {"magenta", 255, 0, 255}, {"yellow", 255, 255, 0},  {"black", 0, 0, 0},         {"white", 255, 255, 255},
              {"gray", 128, 128, 128},  {"darkgray", 64, 64, 64}, {"lightgray", 191, 191, 191}, {"brown", 191, 128, 64},
              {"lime", 191, 255, 0},    {"olive", 128, 128, 0},   {"orange", 255, 128, 0},    {"pink", 255, 191, 191},
              {"purple", 191, 0, 64},   {"teal", 0, 128, 128},    {"violet", 128, 0, 128}};

/* CSS named colors (what Bun.color reads beyond xcolor's) */
static const struct {
    const char *name;
    unsigned rgb;
} CSS[] = {
    {"aliceblue", 0xf0f8ff}, {"antiquewhite", 0xfaebd7}, {"aqua", 0x00ffff}, {"aquamarine", 0x7fffd4},
    {"azure", 0xf0ffff}, {"beige", 0xf5f5dc}, {"bisque", 0xffe4c4}, {"black", 0x000000},
    {"blanchedalmond", 0xffebcd}, {"blue", 0x0000ff}, {"blueviolet", 0x8a2be2}, {"brown", 0xa52a2a},
    {"burlywood", 0xdeb887}, {"cadetblue", 0x5f9ea0}, {"chartreuse", 0x7fff00}, {"chocolate", 0xd2691e},
    {"coral", 0xff7f50}, {"cornflowerblue", 0x6495ed}, {"cornsilk", 0xfff8dc}, {"crimson", 0xdc143c},
    {"cyan", 0x00ffff}, {"darkblue", 0x00008b}, {"darkcyan", 0x008b8b}, {"darkgoldenrod", 0xb8860b},
    {"darkgray", 0xa9a9a9}, {"darkgreen", 0x006400}, {"darkgrey", 0xa9a9a9}, {"darkkhaki", 0xbdb76b},
    {"darkmagenta", 0x8b008b}, {"darkolivegreen", 0x556b2f}, {"darkorange", 0xff8c00}, {"darkorchid", 0x9932cc},
    {"darkred", 0x8b0000}, {"darksalmon", 0xe9967a}, {"darkseagreen", 0x8fbc8f}, {"darkslateblue", 0x483d8b},
    {"darkslategray", 0x2f4f4f}, {"darkslategrey", 0x2f4f4f}, {"darkturquoise", 0x00ced1}, {"darkviolet", 0x9400d3},
    {"deeppink", 0xff1493}, {"deepskyblue", 0x00bfff}, {"dimgray", 0x696969}, {"dimgrey", 0x696969},
    {"dodgerblue", 0x1e90ff}, {"firebrick", 0xb22222}, {"floralwhite", 0xfffaf0}, {"forestgreen", 0x228b22},
    {"fuchsia", 0xff00ff}, {"gainsboro", 0xdcdcdc}, {"ghostwhite", 0xf8f8ff}, {"gold", 0xffd700},
    {"goldenrod", 0xdaa520}, {"gray", 0x808080}, {"green", 0x008000}, {"greenyellow", 0xadff2f},
    {"grey", 0x808080}, {"honeydew", 0xf0fff0}, {"hotpink", 0xff69b4}, {"indianred", 0xcd5c5c},
    {"indigo", 0x4b0082}, {"ivory", 0xfffff0}, {"khaki", 0xf0e68c}, {"lavender", 0xe6e6fa},
    {"lavenderblush", 0xfff0f5}, {"lawngreen", 0x7cfc00}, {"lemonchiffon", 0xfffacd}, {"lightblue", 0xadd8e6},
    {"lightcoral", 0xf08080}, {"lightcyan", 0xe0ffff}, {"lightgoldenrodyellow", 0xfafad2}, {"lightgray", 0xd3d3d3},
    {"lightgreen", 0x90ee90}, {"lightgrey", 0xd3d3d3}, {"lightpink", 0xffb6c1}, {"lightsalmon", 0xffa07a},
    {"lightseagreen", 0x20b2aa}, {"lightskyblue", 0x87cefa}, {"lightslategray", 0x778899}, {"lightslategrey", 0x778899},
    {"lightsteelblue", 0xb0c4de}, {"lightyellow", 0xffffe0}, {"lime", 0x00ff00}, {"limegreen", 0x32cd32},
    {"linen", 0xfaf0e6}, {"magenta", 0xff00ff}, {"maroon", 0x800000}, {"mediumaquamarine", 0x66cdaa},
    {"mediumblue", 0x0000cd}, {"mediumorchid", 0xba55d3}, {"mediumpurple", 0x9370db}, {"mediumseagreen", 0x3cb371},
    {"mediumslateblue", 0x7b68ee}, {"mediumspringgreen", 0x00fa9a}, {"mediumturquoise", 0x48d1cc},
    {"mediumvioletred", 0xc71585}, {"midnightblue", 0x191970}, {"mintcream", 0xf5fffa}, {"mistyrose", 0xffe4e1},
    {"moccasin", 0xffe4b5}, {"navajowhite", 0xffdead}, {"navy", 0x000080}, {"oldlace", 0xfdf5e6},
    {"olive", 0x808000}, {"olivedrab", 0x6b8e23}, {"orange", 0xffa500}, {"orangered", 0xff4500},
    {"orchid", 0xda70d6}, {"palegoldenrod", 0xeee8aa}, {"palegreen", 0x98fb98}, {"paleturquoise", 0xafeeee},
    {"palevioletred", 0xdb7093}, {"papayawhip", 0xffefd5}, {"peachpuff", 0xffdab9}, {"peru", 0xcd853f},
    {"pink", 0xffc0cb}, {"plum", 0xdda0dd}, {"powderblue", 0xb0e0e6}, {"purple", 0x800080},
    {"rebeccapurple", 0x663399}, {"red", 0xff0000}, {"rosybrown", 0xbc8f8f}, {"royalblue", 0x4169e1},
    {"saddlebrown", 0x8b4513}, {"salmon", 0xfa8072}, {"sandybrown", 0xf4a460}, {"seagreen", 0x2e8b57},
    {"seashell", 0xfff5ee}, {"sienna", 0xa0522d}, {"silver", 0xc0c0c0}, {"skyblue", 0x87ceeb},
    {"slateblue", 0x6a5acd}, {"slategray", 0x708090}, {"slategrey", 0x708090}, {"snow", 0xfffafa},
    {"springgreen", 0x00ff7f}, {"steelblue", 0x4682b4}, {"tan", 0xd2b48c}, {"teal", 0x008080},
    {"thistle", 0xd8bfd8}, {"tomato", 0xff6347}, {"turquoise", 0x40e0d0}, {"violet", 0xee82ee},
    {"wheat", 0xf5deb3}, {"white", 0xffffff}, {"whitesmoke", 0xf5f5f5}, {"yellow", 0xffff00},
    {"yellowgreen", 0x9acd32}};

/* Number(s) of JS: trimmed decimal (or empty = 0), else NaN */
static double js_number(const char *s, size_t n) {
    size_t a = trim_start_len(s, n), e = trim_end_len(s, n);
    if (e <= a) return 0;
    char buf[64];
    size_t l = MIN(e - a, sizeof buf - 1);
    memcpy(buf, s + a, l);
    buf[l] = 0;
    char *end;
    double v = strtod(buf, &end);
    if (*end || isinf(v) || buf[0] == 'n' || buf[0] == 'N' || (l > 1 && (buf[1] == 'x' || buf[1] == 'X'))) return NAN;
    return v;
}

/* Bun.color(text, "[rgb]") for the forms omp's models produce: CSS names, #rgb[a] / #rrggbb[aa], rgb[a](…) */
static bool css_color(const char *text, rgb_t *out) {
    size_t n = strlen(text);
    char low[64];
    if (n >= sizeof low) return false;
    for (size_t i = 0; i <= n; i++) low[i] = (char)tolower((unsigned char)text[i]);
    for (size_t i = 0; i < ARRAY_LEN(CSS); i++)
        if (!strcmp(CSS[i].name, low)) {
            *out = (rgb_t){CSS[i].rgb >> 16, (CSS[i].rgb >> 8) & 255, CSS[i].rgb & 255};
            return true;
        }
    if (low[0] == '#') {
        size_t h = n - 1;
        for (size_t i = 1; i < n; i++)
            if (!isxdigit((unsigned char)low[i])) return false;
        unsigned v[8];
        for (size_t i = 0; i < h; i++) v[i] = (unsigned)(isdigit((unsigned char)low[i + 1]) ? low[i + 1] - '0' : low[i + 1] - 'a' + 10);
        if (h == 3 || h == 4) {
            *out = (rgb_t){v[0] * 17, v[1] * 17, v[2] * 17};
            return true;
        }
        if (h == 6 || h == 8) {
            *out = (rgb_t){v[0] * 16 + v[1], v[2] * 16 + v[3], v[4] * 16 + v[5]};
            return true;
        }
        return false;
    }
    if (!strncmp(low, "rgb(", 4) || !strncmp(low, "rgba(", 5)) {
        const char *p = strchr(low, '(') + 1, *e = strrchr(low, ')');
        if (!e || e[1]) return false;
        double ch[3];
        for (int k = 0; k < 3; k++) {
            while (*p == ' ') p++;
            char *end;
            double v = strtod(p, &end);
            if (end == p) return false;
            if (*end == '%') v = v * 255 / 100, end++;
            ch[k] = v;
            p = end;
            while (*p == ' ') p++;
            if (k < 2) {
                if (*p != ',' && *p != ' ') return false;
                if (*p == ',') p++;
            }
        }
        *out = (rgb_t){ch[0], ch[1], ch[2]};
        return true;
    }
    return false;
}

static bool named_color(const char *name, rgb_t *out) {
    size_t n = strlen(name), a = trim_start_len(name, n), e = trim_end_len(name, n);
    char t[64];
    if (e < a || e - a >= sizeof t) return false;
    memcpy(t, name + a, e - a);
    t[e - a] = 0;
    for (size_t i = 0; i < ARRAY_LEN(XCOLOR); i++)
        if (!strcmp(XCOLOR[i].name, t)) {
            *out = (rgb_t){XCOLOR[i].r, XCOLOR[i].g, XCOLOR[i].b};
            return true;
        }
    return css_color(t, out);
}

/* numbers(value, scale): comma parts as JS numbers times `scale` */
static size_t numbers(const char *v, double scale, double *out, size_t cap) {
    size_t n = 0;
    for (const char *p = v;; n++) {
        const char *c = strchr(p, ',');
        size_t l = c ? (size_t)(c - p) : strlen(p);
        if (n < cap) out[n] = js_number(p, l) * scale;
        if (!c) {
            n++;
            break;
        }
        p = c + 1;
    }
    return n;
}

static bool resolve_rgb(const colorspec_t *spec, rgb_t *out) {
    const char *value = spec->value;
    char model[16] = "";
    if (spec->model) {
        size_t n = strlen(spec->model), a = trim_start_len(spec->model, n), e = trim_end_len(spec->model, n);
        snprintf(model, sizeof model, "%.*s", (int)(e > a ? e - a : 0), spec->model + a);
    }
    double v[4];
    size_t c;
    if (!strcmp(model, "HTML")) {
        char *h = xasprintf("#%s", value);
        bool ok = named_color(h, out);
        free(h);
        return ok;
    }
    if (!strcmp(model, "RGB") || !strcmp(model, "rgb")) {
        c = numbers(value, model[0] == 'r' ? 255 : 1, v, 4);
        if (c < 3) return false;
        *out = (rgb_t){v[0], v[1], v[2]};
        return true;
    }
    if (!strcmp(model, "gray")) {
        numbers(value, 255, v, 4);
        *out = (rgb_t){v[0], v[0], v[0]};
        return true;
    }
    if (!strcmp(model, "cmyk")) {
        if (numbers(value, 1, v, 4) < 4) return false;
        *out = (rgb_t){255 * (1 - v[0]) * (1 - v[3]), 255 * (1 - v[1]) * (1 - v[3]), 255 * (1 - v[2]) * (1 - v[3])};
        return true;
    }
    if (!strcmp(model, "cmy")) {
        if (numbers(value, 1, v, 4) < 3) return false;
        *out = (rgb_t){255 * (1 - v[0]), 255 * (1 - v[1]), 255 * (1 - v[2])};
        return true;
    }
    strvec_t parts = str_split(value, "!");
    bool ok = parts.n && named_color(parts.v[0], out);
    for (size_t i = 1; ok && i < parts.n; i += 2) {
        double pct = js_number(parts.v[i], strlen(parts.v[i]));
        if (!isfinite(pct)) {
            ok = false;
            break;
        }
        rgb_t other = {255, 255, 255};
        if (i + 1 < parts.n && !named_color(parts.v[i + 1], &other)) {
            ok = false;
            break;
        }
        double p = MIN(100, MAX(0, pct)) / 100;
        *out = (rgb_t){out->r * p + other.r * (1 - p), out->g * p + other.g * (1 - p), out->b * p + other.b * (1 - p)};
    }
    strvec_free(&parts);
    return ok;
}

typedef struct {
    char sgr[40];
} color_t;

static color_t *color_sgr(arena_t *a, const colorspec_t *spec, bool bg) {
    rgb_t c;
    if (!resolve_rgb(spec, &c)) return NULL;
    double ch[3] = {c.r, c.g, c.b};
    long v[3];
    for (int k = 0; k < 3; k++) {
        if (isnan(ch[k])) return NULL;
        v[k] = lround(MIN(255, MAX(0, ch[k])));
    }
    color_t *col = ar_new(a, sizeof *col);
    snprintf(col->sgr, sizeof col->sgr, "\x1b[%d;2;%ld;%ld;%ldm", bg ? 48 : 38, v[0], v[1], v[2]);
    return col;
}

/* ---------- one-line rendering (latex/inline.ts) ---------- */

typedef struct frame {
    const void *bold, *italic; /* the instance of the command that set the attribute */
    const color_t *fg, *bg;
    int font;
} frame_t;

static const frame_t PLAIN = {0};

typedef struct {
    const char *t;
    const frame_t *f;
} seg_t;
typedef VEC(seg_t) segs_t;

typedef struct {
    arena_t *a;
} rctx_t;

static frame_t *frame_copy(arena_t *a, const frame_t *f) {
    frame_t *n = ar_new(a, sizeof *n);
    *n = *f;
    return n;
}

static const frame_t *apply_style(arena_t *a, const frame_t *frame, const stylechg_t *st) {
    const frame_t *next = frame;
    if (st->bold >= 0) {
        frame_t *n = frame_copy(a, next);
        n->bold = st->bold ? ar_new(a, 1) : NULL;
        next = n;
    }
    if (st->italic >= 0) {
        frame_t *n = frame_copy(a, next);
        n->italic = st->italic ? ar_new(a, 1) : NULL;
        next = n;
    }
    if (st->fg) {
        color_t *c = color_sgr(a, st->fg, false);
        if (c) {
            frame_t *n = frame_copy(a, next);
            n->fg = c;
            next = n;
        }
    }
    if (st->bg) {
        color_t *c = color_sgr(a, st->bg, true);
        if (c) {
            frame_t *n = frame_copy(a, next);
            n->bg = c;
            next = n;
        }
    }
    return next;
}

static const frame_t *with_font(arena_t *a, const frame_t *frame, int font) {
    frame_t *n = frame_copy(a, frame);
    n->font = font == FN_PLAIN ? FN_NONE : font;
    return n;
}

static void transition(sb_t *b, const frame_t *from, const frame_t *to) {
    sb_t opens = SB_INIT;
    if (from->bold != to->bold) {
        if (from->bold) sb_append(b, "\x1b[22m");
        if (to->bold) sb_append(&opens, "\x1b[1m");
    }
    if (from->italic != to->italic && tui_italics()) { /* omp 788f32fd71: \emph, \textit gated on SGR 3 support */
        if (from->italic) sb_append(b, "\x1b[23m");
        if (to->italic) sb_append(&opens, "\x1b[3m");
    }
    if (from->fg != to->fg) {
        if (!to->fg) sb_append(b, "\x1b[39m");
        else sb_append(&opens, to->fg->sgr);
    }
    if (from->bg != to->bg) {
        if (!to->bg) sb_append(b, "\x1b[49m");
        else sb_append(&opens, to->bg->sgr);
    }
    sb_appendn(b, opens.s ? opens.s : "", opens.len);
    sb_free(&opens);
}

static char *serialize(arena_t *a, const segs_t *s) {
    sb_t b = SB_INIT;
    const frame_t *frame = &PLAIN;
    for (size_t i = 0; i < s->n; i++) {
        if (!*s->v[i].t) continue;
        transition(&b, frame, s->v[i].f);
        sb_append(&b, s->v[i].t);
        frame = s->v[i].f;
    }
    transition(&b, frame, &PLAIN);
    return ar_own(a, sb_detach(&b));
}

static char *plain_text(arena_t *a, const segs_t *s) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < s->n; i++) sb_append(&b, s->v[i].t);
    return ar_own(a, sb_detach(&b));
}

static void seg_push(segs_t *s, const char *t, const frame_t *f) {
    seg_t x = {t, f};
    vec_push(s, x);
}

static void segs_cat(segs_t *s, const segs_t *x) {
    for (size_t i = 0; i < x->n; i++) vec_push(s, x->v[i]);
}

/* trimSegments (in place) */
static void trim_segments(arena_t *a, segs_t *s) {
    size_t k = 0;
    for (size_t i = 0; i < s->n; i++)
        if (*s->v[i].t) s->v[k++] = s->v[i];
    s->n = k;
    size_t st = 0;
    while (st < s->n && trim_start_len(s->v[st].t, strlen(s->v[st].t)) == strlen(s->v[st].t)) st++;
    if (st) {
        memmove(s->v, s->v + st, (s->n - st) * sizeof *s->v);
        s->n -= st;
    }
    while (s->n && trim_end_len(s->v[s->n - 1].t, strlen(s->v[s->n - 1].t)) == 0) s->n--;
    if (!s->n) return;
    const char *f = s->v[0].t;
    s->v[0].t = f + trim_start_len(f, strlen(f));
    const char *l = s->v[s->n - 1].t;
    s->v[s->n - 1].t = ar_strn(a, l, trim_end_len(l, strlen(l)));
}

/* scriptGlyphs: the unicode script forms when all segments are in `frame` and every character has one */
static char *script_glyphs(arena_t *a, const segs_t *s, const frame_t *frame, bool sup) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < s->n; i++) {
        const char *t = s->v[i].t;
        if (s->v[i].f != frame && *t) {
            sb_free(&b);
            return NULL;
        }
        for (size_t j = 0, n = strlen(t); j < n;) {
            uint32_t cp;
            int k = utf8_decode(t + j, n - j, &cp);
            char ch[8];
            memcpy(ch, t + j, (size_t)k);
            ch[k] = 0;
            const char *g = sup ? KV(LX_SUPERSCRIPTS, ch) : KV(LX_SUBSCRIPTS, ch);
            if (!g) {
                sb_free(&b);
                return NULL;
            }
            sb_append(&b, g);
            j += (size_t)k;
        }
    }
    if (!b.len) {
        sb_free(&b);
        return NULL;
    }
    return ar_own(a, sb_detach(&b));
}

static bool plain_in(const segs_t *s, const frame_t *frame) {
    for (size_t i = 0; i < s->n; i++)
        if (s->v[i].f != frame && *s->v[i].t) return false;
    return true;
}

static void script(arena_t *a, segs_t *out, const segs_t *s, const frame_t *frame, bool sup) {
    if (!*plain_text(a, s)) return;
    char *g = script_glyphs(a, s, frame, sup);
    if (g) {
        seg_push(out, g, frame);
        return;
    }
    const char *marker = sup ? "^" : "_";
    if (grapheme_count(plain_text(a, s)) > 1 || !plain_in(s, frame)) {
        seg_push(out, sup ? "^(" : "_(", frame);
        segs_cat(out, s);
        seg_push(out, ")", frame);
        return;
    }
    seg_push(out, marker, frame);
    segs_cat(out, s);
}

static void parenthesize(arena_t *a, segs_t *out, const segs_t *s, const frame_t *frame) {
    bool wrap = grapheme_count(plain_text(a, s)) > 1;
    if (wrap) seg_push(out, "(", frame);
    segs_cat(out, s);
    if (wrap) seg_push(out, ")", frame);
}

static void apply_accent(arena_t *a, segs_t *s, const char *mark, bool each) {
    if (each) {
        for (size_t i = 0; i < s->n; i++) {
            const char *t = s->v[i].t;
            size_t n = strlen(t);
            sb_t b = SB_INIT;
            for (size_t j = 0; j < n;) {
                size_t g = grapheme_len(t + j, n - j);
                sb_appendn(&b, t + j, g);
                if (trim_start_len(t + j, g) != g) sb_append(&b, mark);
                j += g;
            }
            s->v[i].t = ar_own(a, sb_detach(&b));
        }
        return;
    }
    for (size_t i = s->n; i-- > 0;) {
        const char *t = s->v[i].t;
        size_t n = strlen(t), e = trim_end_len(t, n);
        if (trim_start_len(t, n) == n) continue;
        s->v[i].t = ar_fmt(a, "%.*s%s%s", (int)e, t, mark, t + e);
        break;
    }
}

/* fontGlyph: a letter or digit in a Mathematical Alphanumeric Symbols alphabet */
static void font_glyph(sb_t *b, int font, uint32_t cp, const char *raw, size_t rl) {
    static const struct {
        char c;
        const char *g;
    } BB[] = {{'C', "\xe2\x84\x82"}, {'H', "\xe2\x84\x8d"}, {'N', "\xe2\x84\x95"}, {'P', "\xe2\x84\x99"},
              {'Q', "\xe2\x84\x9a"}, {'R', "\xe2\x84\x9d"}, {'Z', "\xe2\x84\xa4"}},
      CAL[] = {{'B', "\xe2\x84\xac"}, {'E', "\xe2\x84\xb0"}, {'F', "\xe2\x84\xb1"}, {'H', "\xe2\x84\x8b"},
               {'I', "\xe2\x84\x90"}, {'L', "\xe2\x84\x92"}, {'M', "\xe2\x84\xb3"}, {'R', "\xe2\x84\x9b"},
               {'e', "\xe2\x84\xaf"}, {'g', "\xe2\x84\x8a"}, {'o', "\xe2\x84\xb4"}},
      ITAL[] = {{'h', "\xe2\x84\x8e"}},
      FRAK[] = {{'C', "\xe2\x84\xad"}, {'H', "\xe2\x84\x8c"}, {'I', "\xe2\x84\x91"}, {'R', "\xe2\x84\x9c"},
                {'Z', "\xe2\x84\xa8"}};
    uint32_t upper = 0, lower = 0, digit = 0;
    const void *sp = NULL;
    size_t spn = 0;
    switch (font) {
    case FN_BOLD: upper = 0x1d400, lower = 0x1d41a, digit = 0x1d7ce; break;
    case FN_ITALIC: upper = 0x1d434, lower = 0x1d44e, sp = ITAL, spn = ARRAY_LEN(ITAL); break;
    case FN_BB: upper = 0x1d538, lower = 0x1d552, digit = 0x1d7d8, sp = BB, spn = ARRAY_LEN(BB); break;
    case FN_CAL:
    case FN_SCR: upper = 0x1d49c, lower = 0x1d4b6, sp = CAL, spn = ARRAY_LEN(CAL); break;
    case FN_FRAK: upper = 0x1d504, lower = 0x1d51e, sp = FRAK, spn = ARRAY_LEN(FRAK); break;
    default: sb_appendn(b, raw, rl); return;
    }
    const struct {
        char c;
        const char *g;
    } *special = sp;
    for (size_t i = 0; i < spn; i++)
        if ((uint32_t)(unsigned char)special[i].c == cp) {
            sb_append(b, special[i].g);
            return;
        }
    uint32_t out = 0;
    if (cp >= 'A' && cp <= 'Z') out = upper + cp - 'A';
    else if (cp >= 'a' && cp <= 'z') out = lower + cp - 'a';
    else if (digit && cp >= '0' && cp <= '9') out = digit + cp - '0';
    if (!out) {
        sb_appendn(b, raw, rl);
        return;
    }
    char u[8];
    int l = utf8_encode(out, u);
    sb_appendn(b, u, (size_t)l);
}

static const char *in_font(arena_t *a, const char *t, const frame_t *frame) {
    if (!frame->font) return t;
    sb_t b = SB_INIT;
    for (size_t j = 0, n = strlen(t); j < n;) {
        uint32_t cp;
        int k = utf8_decode(t + j, n - j, &cp);
        font_glyph(&b, frame->font, cp, t + j, (size_t)k);
        j += (size_t)k;
    }
    return ar_own(a, sb_detach(&b));
}

static const struct {
    const char *name, *open, *close;
} MATRIX_DELIMITERS[] = {{"pmatrix", "(", ")"},     {"bmatrix", "[", "]"}, {"Bmatrix", "{", "}"},
                         {"vmatrix", "|", "|"},     {"Vmatrix", "\xe2\x80\x96", "\xe2\x80\x96"},
                         {"matrix", "", ""},        {"smallmatrix", "", ""}, {"array", "", ""},
                         {"subarray", "", ""},      {"cases", "{", ""},    {"dcases", "{", ""},
                         {"rcases", "", "}"}};

static const char *env_base(arena_t *a, const char *name) {
    size_t n = strlen(name);
    return n && name[n - 1] == '*' ? ar_strn(a, name, n - 1) : name;
}

static int grid_index(arena_t *a, const char *name) {
    const char *b = env_base(a, name);
    for (size_t i = 0; i < ARRAY_LEN(MATRIX_DELIMITERS); i++)
        if (!strcmp(MATRIX_DELIMITERS[i].name, b)) return (int)i;
    return -1;
}

static void render_inline(arena_t *a, const mlist_t *nodes, const frame_t *frame, segs_t *out);

static void render_node(arena_t *a, const mnode_t *n, const frame_t *frame, segs_t *out) {
    switch (n->k) {
    case MK_TEXT: seg_push(out, in_font(a, n->t, frame), frame); return;
    case MK_MIDDLE:
    case MK_OP: seg_push(out, n->t, frame); return;
    case MK_GROUP:
    case MK_BRACE: render_inline(a, n->c, frame, out); return;
    case MK_STYLE: render_inline(a, n->c, apply_style(a, frame, &n->style), out); return;
    case MK_FONT: render_inline(a, n->c, with_font(a, frame, n->font), out); return;
    case MK_FRAC: {
        segs_t num = {0}, den = {0};
        render_inline(a, n->num, frame, &num);
        render_inline(a, n->den, frame, &den);
        trim_segments(a, &num);
        trim_segments(a, &den);
        if (!n->bar) {
            seg_push(out, "C(", frame);
            segs_cat(out, &num);
            seg_push(out, ", ", frame);
            segs_cat(out, &den);
            seg_push(out, ")", frame);
        } else {
            const char *vulgar = NULL;
            if (plain_in(&num, frame) && plain_in(&den, frame)) {
                char *k = ar_fmt(a, "%s/%s", plain_text(a, &num), plain_text(a, &den));
                vulgar = KV(LX_VULGAR_FRACTIONS, k);
            }
            if (vulgar) seg_push(out, vulgar, frame);
            else {
                parenthesize(a, out, &num, frame);
                seg_push(out, "/", frame);
                parenthesize(a, out, &den, frame);
            }
        }
        vec_free(&num);
        vec_free(&den);
        return;
    }
    case MK_SQRT: {
        segs_t body = {0}, par = {0};
        render_inline(a, n->c, frame, &body);
        trim_segments(a, &body);
        parenthesize(a, &par, &body, frame);
        if (!n->index) {
            seg_push(out, "\xe2\x88\x9a", frame);
        } else {
            segs_t ix = {0};
            render_inline(a, n->index, frame, &ix);
            char *raw = plain_text(a, &ix);
            const char *idx = ar_trim(a, raw, strlen(raw));
            vec_free(&ix);
            if (!strcmp(idx, "3")) seg_push(out, "\xe2\x88\x9b", frame);
            else if (!strcmp(idx, "4")) seg_push(out, "\xe2\x88\x9c", frame);
            else {
                segs_t one_seg = {0};
                seg_push(&one_seg, idx, frame);
                char *g = script_glyphs(a, &one_seg, frame, true);
                vec_free(&one_seg);
                seg_push(out, ar_fmt(a, "%s\xe2\x88\x9a", g ? g : idx), frame);
            }
        }
        segs_cat(out, &par);
        vec_free(&body);
        vec_free(&par);
        return;
    }
    case MK_SCRIPTS: {
        if (n->base) render_node(a, n->base, frame, out);
        for (int pass = 0; pass < 2; pass++) {
            bool sup = (n->first == 1) == (pass == 0);
            const mlist_t *content = sup ? n->sup : n->sub;
            if (!content) continue;
            segs_t s = {0};
            render_inline(a, content, frame, &s);
            trim_segments(a, &s);
            script(a, out, &s, frame, sup);
            vec_free(&s);
        }
        return;
    }
    case MK_ACCENT: {
        segs_t s = {0};
        render_inline(a, n->c, frame, &s);
        apply_accent(a, &s, n->mark, n->each);
        segs_cat(out, &s);
        vec_free(&s);
        return;
    }
    case MK_DELIM: {
        if (*n->left) seg_push(out, n->left, frame);
        segs_t s = {0};
        render_inline(a, n->c, frame, &s);
        trim_segments(a, &s);
        segs_cat(out, &s);
        vec_free(&s);
        if (*n->right) seg_push(out, n->right, frame);
        return;
    }
    case MK_WRAP:
        seg_push(out, n->open, frame);
        render_inline(a, n->c, frame, out);
        seg_push(out, n->close, frame);
        return;
    case MK_XARROW: {
        seg_push(out, n->t, frame);
        segs_t s = {0};
        render_inline(a, n->above, frame, &s);
        trim_segments(a, &s);
        script(a, out, &s, frame, true);
        vec_free(&s);
        if (n->below) {
            segs_t u = {0};
            render_inline(a, n->below, frame, &u);
            trim_segments(a, &u);
            script(a, out, &u, frame, false);
            vec_free(&u);
        }
        return;
    }
    case MK_ENV: {
        int gi = grid_index(a, n->name);
        if (gi >= 0 && *MATRIX_DELIMITERS[gi].open) seg_push(out, MATRIX_DELIMITERS[gi].open, frame);
        for (size_t r = 0; r < n->rows->n; r++) {
            if (r) seg_push(out, "; ", frame);
            const mrow_t *row = n->rows->v[r];
            if (gi < 0) {
                segs_t s = {0};
                for (size_t c = 0; c < row->n; c++) render_inline(a, row->v[c], frame, &s);
                trim_segments(a, &s);
                segs_cat(out, &s);
                vec_free(&s);
                continue;
            }
            for (size_t c = 0; c < row->n; c++) {
                if (c) seg_push(out, "  ", frame);
                segs_t s = {0};
                render_inline(a, row->v[c], frame, &s);
                trim_segments(a, &s);
                segs_cat(out, &s);
                vec_free(&s);
            }
        }
        if (gi >= 0 && *MATRIX_DELIMITERS[gi].close) seg_push(out, MATRIX_DELIMITERS[gi].close, frame);
        return;
    }
    }
}

static void render_inline(arena_t *a, const mlist_t *nodes, const frame_t *frame, segs_t *out) {
    for (size_t i = 0; nodes && i < nodes->n; i++) render_node(a, nodes->v[i], frame, out);
}

static void arena_free(arena_t *a) {
    for (size_t i = 0; i < a->vecs.n; i++) free(*(void **)a->vecs.v[i]);
    for (size_t i = 0; i < a->blocks.n; i++) free(a->blocks.v[i]);
    vec_free(&a->vecs);
    vec_free(&a->blocks);
}

char *tui_latex_to_unicode(const char *latex) {
    arena_t a = {0};
    mlist_t *nodes = parse_math(&a, latex ? latex : "");
    segs_t s = {0};
    render_inline(&a, nodes, &PLAIN, &s);
    trim_segments(&a, &s);
    char *r = xstrdup(serialize(&a, &s));
    vec_free(&s);
    arena_free(&a);
    return r;
}

/* ---------- display layout (latex-block.ts) ---------- */

typedef VEC(const char *) rowsv_t;
typedef struct {
    rowsv_t *rows;
    int base, width;
} box_t;
typedef VEC(box_t) boxes_t;
enum { AL_LEFT, AL_CENTER, AL_RIGHT };

static char *spaces(arena_t *a, int n) {
    n = MAX(0, n);
    char *s = ar_new(a, (size_t)n + 1);
    memset(s, ' ', (size_t)n);
    return s;
}

static char *repeat(arena_t *a, const char *u, int n) {
    sb_t b = SB_INIT;
    for (int i = 0; i < n; i++) sb_append(&b, u);
    return ar_own(a, sb_detach(&b));
}

static box_t text_box(arena_t *a, const char *t) {
    box_t b = {ar_vec(a, sizeof(rowsv_t)), 0, tui_visible_width(t)};
    vec_push(b.rows, t);
    return b;
}

static const char *styled(arena_t *a, const char *t, const frame_t *f) {
    segs_t s = {0};
    seg_push(&s, t, f);
    const char *r = serialize(a, &s);
    vec_free(&s);
    return r;
}

static const char *align_row(arena_t *a, const char *row, int rw, int width, int al) {
    int free_ = MAX(0, width - rw);
    int left = al == AL_LEFT ? 0 : al == AL_RIGHT ? free_ : free_ / 2;
    return ar_fmt(a, "%s%s%s", spaces(a, left), row, spaces(a, free_ - left));
}

static box_t widen(arena_t *a, box_t b, int width, int al) {
    if (b.width >= width) return b;
    box_t o = {ar_vec(a, sizeof(rowsv_t)), b.base, width};
    for (size_t i = 0; i < b.rows->n; i++) vec_push(o.rows, align_row(a, b.rows->v[i], b.width, width, al));
    return o;
}

static box_t hcat(arena_t *a, const box_t *bx, size_t n) {
    boxes_t parts = {0};
    for (size_t i = 0; i < n; i++)
        if (bx[i].width > 0 || bx[i].rows->n > 1) vec_push(&parts, bx[i]);
    if (!parts.n) {
        vec_free(&parts);
        return text_box(a, "");
    }
    int above = 0, below = 0, width = 0;
    for (size_t i = 0; i < parts.n; i++) {
        above = MAX(above, parts.v[i].base);
        below = MAX(below, (int)parts.v[i].rows->n - parts.v[i].base - 1);
    }
    int h = above + below + 1;
    sb_t *rows = xcalloc((size_t)h, sizeof *rows);
    for (size_t i = 0; i < parts.n; i++) {
        box_t *b = &parts.v[i];
        int top = above - b->base;
        for (int r = 0; r < h; r++) {
            int k = r - top;
            if (k >= 0 && k < (int)b->rows->n) sb_append(&rows[r], b->rows->v[k]);
            else for (int q = 0; q < b->width; q++) sb_putc(&rows[r], ' ');
        }
        width += b->width;
    }
    box_t o = {ar_vec(a, sizeof(rowsv_t)), above, width};
    for (int r = 0; r < h; r++) vec_push(o.rows, ar_own(a, sb_detach(&rows[r])));
    free(rows);
    vec_free(&parts);
    return o;
}

static box_t vstack(arena_t *a, const box_t *bx, size_t n, int base, int al) {
    int width = 0;
    for (size_t i = 0; i < n; i++) width = MAX(width, bx[i].width);
    box_t o = {ar_vec(a, sizeof(rowsv_t)), base, width};
    for (size_t i = 0; i < n; i++) {
        box_t w = widen(a, bx[i], width, al);
        for (size_t r = 0; r < w.rows->n; r++) vec_push(o.rows, w.rows->v[r]);
    }
    return o;
}

static const struct {
    const char *g, *top, *ext, *bot, *mid;
} TALL[] = {{"(", "\xe2\x8e\x9b", "\xe2\x8e\x9c", "\xe2\x8e\x9d", NULL},
            {")", "\xe2\x8e\x9e", "\xe2\x8e\x9f", "\xe2\x8e\xa0", NULL},
            {"[", "\xe2\x8e\xa1", "\xe2\x8e\xa2", "\xe2\x8e\xa3", NULL},
            {"]", "\xe2\x8e\xa4", "\xe2\x8e\xa5", "\xe2\x8e\xa6", NULL},
            {"{", "\xe2\x8e\xa7", "\xe2\x8e\xaa", "\xe2\x8e\xa9", "\xe2\x8e\xa8"},
            {"}", "\xe2\x8e\xab", "\xe2\x8e\xaa", "\xe2\x8e\xad", "\xe2\x8e\xac"},
            {"\xe2\x8c\x8a", "\xe2\x8e\xa2", "\xe2\x8e\xa2", "\xe2\x8e\xa3", NULL},
            {"\xe2\x8c\x8b", "\xe2\x8e\xa5", "\xe2\x8e\xa5", "\xe2\x8e\xa6", NULL},
            {"\xe2\x8c\x88", "\xe2\x8e\xa1", "\xe2\x8e\xa2", "\xe2\x8e\xa2", NULL},
            {"\xe2\x8c\x89", "\xe2\x8e\xa4", "\xe2\x8e\xa5", "\xe2\x8e\xa5", NULL},
            {"|", "\xe2\x94\x82", "\xe2\x94\x82", "\xe2\x94\x82", NULL},
            {"\xe2\x80\x96", "\xe2\x80\x96", "\xe2\x80\x96", "\xe2\x80\x96", NULL},
            {"\xe2\x9f\xa8", "\xe2\x95\xb1", "\xe2\x9f\xa8", "\xe2\x95\xb2", NULL},
            {"\xe2\x9f\xa9", "\xe2\x95\xb2", "\xe2\x9f\xa9", "\xe2\x95\xb1", NULL}};

static box_t delimiter_box(arena_t *a, const char *glyph, int height, int base, const frame_t *f) {
    box_t o = {ar_vec(a, sizeof(rowsv_t)), base, *glyph ? tui_visible_width(glyph) : 0};
    int ti = -1;
    for (size_t i = 0; i < ARRAY_LEN(TALL); i++)
        if (!strcmp(TALL[i].g, glyph)) ti = (int)i;
    for (int r = 0; r < height; r++) {
        if (!*glyph) vec_push(o.rows, "");
        else if (height == 1 || ti < 0)
            vec_push(o.rows, r == (height - 1) / 2 ? styled(a, glyph, f) : spaces(a, tui_visible_width(glyph)));
        else if (r == 0) vec_push(o.rows, styled(a, TALL[ti].top, f));
        else if (r == height - 1) vec_push(o.rows, styled(a, TALL[ti].bot, f));
        else if (TALL[ti].mid && r == (height - 1) / 2) vec_push(o.rows, styled(a, TALL[ti].mid, f));
        else vec_push(o.rows, styled(a, TALL[ti].ext, f));
    }
    return o;
}

static box_t fence(arena_t *a, const char *open, const char *close, box_t inner, const frame_t *f) {
    int h = (int)inner.rows->n;
    box_t gap = text_box(a, " ");
    box_t parts[5] = {delimiter_box(a, open, h, inner.base, f), *open ? gap : text_box(a, ""), inner,
                      *close ? gap : text_box(a, ""), delimiter_box(a, close, h, inner.base, f)};
    return hcat(a, parts, 5);
}

static bool node_blank(const mnode_t *n) { return n->k == MK_TEXT && blank(n->t); }

static mlist_t *trim_nodes(arena_t *a, const mlist_t *nodes) {
    mlist_t *o = ml_new(a);
    size_t s = 0, e = nodes ? nodes->n : 0;
    while (s < e && node_blank(nodes->v[s])) s++;
    while (e > s && node_blank(nodes->v[e - 1])) e--;
    for (size_t i = s; i < e; i++) ml_push(o, nodes->v[i]);
    return o;
}

static bool is_tall(arena_t *a, const mnode_t *n, const frame_t *f);

static bool any_tall(arena_t *a, const mlist_t *l, const frame_t *f) {
    for (size_t i = 0; l && i < l->n; i++)
        if (is_tall(a, l->v[i], f)) return true;
    return false;
}

/* scriptRaised: tall, styled, without a unicode script form, or a word */
static bool script_raised(arena_t *a, const mlist_t *content, const frame_t *f, bool sup) {
    if (any_tall(a, content, f)) return true;
    segs_t s = {0};
    render_inline(a, content, f, &s);
    trim_segments(a, &s);
    bool r = false;
    if (s.n) {
        const char *t = plain_text(a, &s);
        const char *p = t;
        while (*p && !latin(*p)) p++;
        if (*p) {
            p++;
            while (*p && !latin(*p)) p++;
        }
        r = *p || !script_glyphs(a, &s, f, sup);
    }
    vec_free(&s);
    return r;
}

static bool is_tall(arena_t *a, const mnode_t *n, const frame_t *f) {
    switch (n->k) {
    case MK_FRAC:
    case MK_SQRT:
    case MK_BRACE: return true;
    case MK_GROUP:
    case MK_ACCENT:
    case MK_WRAP:
    case MK_DELIM: return any_tall(a, n->c, f);
    case MK_FONT: return any_tall(a, n->c, with_font(a, f, n->font));
    case MK_STYLE: return any_tall(a, n->c, apply_style(a, f, &n->style));
    case MK_SCRIPTS:
        if (n->stack) return true;
        if (n->base && n->base->k == MK_OP && n->base->limits) return true;
        if (n->base && is_tall(a, n->base, f)) return true;
        return (n->sup && script_raised(a, n->sup, f, true)) || (n->sub && script_raised(a, n->sub, f, false));
    case MK_ENV:
        if (n->rows->n > 1) return true;
        for (size_t r = 0; r < n->rows->n; r++)
            for (size_t c = 0; c < n->rows->v[r]->n; c++)
                if (any_tall(a, n->rows->v[r]->v[c], f)) return true;
        return false;
    default: return false;
    }
}

static box_t tall_box(arena_t *a, const mnode_t *n, const frame_t *f);

static int matching_close(const mlist_t *nodes, size_t open) {
    const char *og = nodes->v[open]->t, *cg = !strcmp(og, "(") ? ")" : "]";
    int depth = 0;
    for (size_t i = open; i < nodes->n; i++) {
        const mnode_t *n = nodes->v[i];
        if (n->k != MK_TEXT) continue;
        if (!strcmp(n->t, og)) depth++;
        else if (!strcmp(n->t, cg) && --depth == 0) return (int)i;
    }
    return -1;
}

static box_t list_box(arena_t *a, const mlist_t *nodes, const frame_t *f) {
    boxes_t boxes = {0};
    mlist_t flat = {0};
    for (size_t i = 0; nodes && i < nodes->n; i++) {
        const mnode_t *n = nodes->v[i];
        if (n->k == MK_TEXT && (!strcmp(n->t, "(") || !strcmp(n->t, "["))) {
            int close = matching_close(nodes, i);
            if (close > 0) {
                mlist_t *inner = ml_new(a);
                for (size_t k = i + 1; k < (size_t)close; k++) ml_push(inner, nodes->v[k]);
                if (any_tall(a, inner, f)) {
                    if (flat.n) {
                        segs_t s = {0};
                        render_inline(a, &flat, f, &s);
                        vec_push(&boxes, text_box(a, serialize(a, &s)));
                        vec_free(&s);
                        flat.n = 0;
                    }
                    vec_push(&boxes, fence(a, n->t, !strcmp(n->t, "(") ? ")" : "]", list_box(a, inner, f), f));
                    i = (size_t)close;
                    continue;
                }
            }
        }
        if (!is_tall(a, n, f)) {
            vec_push(&flat, (mnode_t *)n);
            continue;
        }
        if (flat.n) {
            segs_t s = {0};
            render_inline(a, &flat, f, &s);
            vec_push(&boxes, text_box(a, serialize(a, &s)));
            vec_free(&s);
            flat.n = 0;
        }
        vec_push(&boxes, tall_box(a, n, f));
    }
    if (flat.n) {
        segs_t s = {0};
        render_inline(a, &flat, f, &s);
        vec_push(&boxes, text_box(a, serialize(a, &s)));
        vec_free(&s);
    }
    box_t r = hcat(a, boxes.v, boxes.n);
    vec_free(&boxes);
    vec_free(&flat);
    return r;
}

static box_t brace_box(arena_t *a, bool over, const mlist_t *body, const mlist_t *label, const frame_t *f) {
    box_t content = list_box(a, trim_nodes(a, body), f);
    int width = MAX(3, content.width), tip = (width - 1) / 2;
    const char *l = over ? "\xe2\x95\xad" : "\xe2\x95\xb0", *m = over ? "\xe2\x94\xb4" : "\xe2\x94\xac",
               *r = over ? "\xe2\x95\xae" : "\xe2\x95\xaf";
    const char *h = "\xe2\x94\x80";
    box_t rule = text_box(a, styled(a, ar_fmt(a, "%s%s%s%s%s", l, repeat(a, h, tip - 1), m, repeat(a, h, width - tip - 2), r), f));
    box_t parts[3] = {content, rule, {0}};
    size_t np = 2;
    if (label) parts[np++] = list_box(a, trim_nodes(a, label), f);
    if (!over) return vstack(a, parts, np, content.base, AL_CENTER);
    box_t rev[3];
    for (size_t i = 0; i < np; i++) rev[i] = parts[np - 1 - i];
    int base = 0;
    for (size_t i = 0; i + 1 < np; i++) base += (int)rev[i].rows->n;
    return vstack(a, rev, np, base + content.base, AL_CENTER);
}

static box_t fraction_box(arena_t *a, const mlist_t *numr, const mlist_t *denr, bool bar, const frame_t *f) {
    box_t num = list_box(a, trim_nodes(a, numr), f), den = list_box(a, trim_nodes(a, denr), f);
    if (!bar) {
        box_t st[3] = {num, text_box(a, ""), den};
        return fence(a, "(", ")", vstack(a, st, 3, (int)num.rows->n, AL_CENTER), f);
    }
    int width = MAX(num.width, den.width) + 2;
    box_t st[3] = {widen(a, num, width, AL_CENTER), text_box(a, styled(a, repeat(a, "\xe2\x94\x80", width), f)),
                   widen(a, den, width, AL_CENTER)};
    return vstack(a, st, 3, (int)num.rows->n, AL_CENTER);
}

static box_t radical_box(arena_t *a, const mlist_t *body, const mlist_t *index, const frame_t *f) {
    box_t inner = list_box(a, trim_nodes(a, body), f);
    int h = (int)inner.rows->n;
    box_t rad = {ar_vec(a, sizeof(rowsv_t)), inner.base + 1, inner.width + 3};
    vec_push(rad.rows, styled(a, ar_fmt(a, " \xe2\x94\x8c%s", repeat(a, "\xe2\x94\x80", inner.width + 1)), f));
    for (int i = 0; i < h; i++)
        vec_push(rad.rows, ar_fmt(a, "%s %s", styled(a, i == h - 1 ? "\xe2\x95\xb2\xe2\x94\x82" : " \xe2\x94\x82", f),
                                  inner.rows->v[i]));
    if (!index) return rad;
    segs_t s = {0};
    render_inline(a, index, f, &s);
    trim_segments(a, &s);
    char *g = script_glyphs(a, &s, f, true);
    vec_free(&s);
    if (!g) return rad;
    int w = tui_visible_width(g);
    box_t deg = {ar_vec(a, sizeof(rowsv_t)), rad.base, w};
    for (size_t r = 0; r < rad.rows->n; r++) vec_push(deg.rows, r == 0 ? styled(a, g, f) : spaces(a, w));
    box_t parts[2] = {deg, rad};
    return hcat(a, parts, 2);
}

static const char *glyphs_or_empty(arena_t *a, const mlist_t *l, const frame_t *f, bool sup) {
    if (!l) return "";
    segs_t s = {0};
    render_inline(a, l, f, &s);
    trim_segments(a, &s);
    char *g = script_glyphs(a, &s, f, sup);
    vec_free(&s);
    return g ? g : "";
}

static box_t scripts_box(arena_t *a, const mnode_t *n, const frame_t *f) {
    const mnode_t *brace = n->base && n->base->k == MK_BRACE ? n->base : NULL;
    const mlist_t *label = brace ? (brace->over ? n->sup : n->sub) : NULL;
    if (brace && label) return brace_box(a, brace->over, brace->c, label, f);
    box_t base;
    if (n->base) {
        mlist_t *one_l = ml_new(a);
        ml_push(one_l, n->base);
        base = list_box(a, one_l, f);
    } else base = text_box(a, "");
    bool limits = n->stack || (n->base && n->base->k == MK_OP && n->base->limits);
    if (limits) {
        box_t parts[3];
        size_t np = 0;
        int ob = 0;
        if (n->sup) {
            parts[np] = list_box(a, trim_nodes(a, n->sup), f);
            ob = (int)parts[np++].rows->n;
        }
        parts[np++] = base;
        if (n->sub) parts[np++] = list_box(a, trim_nodes(a, n->sub), f);
        return vstack(a, parts, np, ob + base.base, AL_CENTER);
    }
    bool raised = (n->sup && script_raised(a, n->sup, f, true)) || (n->sub && script_raised(a, n->sub, f, false));
    int h = (int)base.rows->n;
    if (!raised) {
        const char *sup = n->sup ? glyphs_or_empty(a, n->sup, f, true) : "";
        const char *sub = n->sub ? glyphs_or_empty(a, n->sub, f, false) : "";
        if (h == 1) {
            box_t parts[2] = {base, text_box(a, styled(a, n->first == 0 ? ar_fmt(a, "%s%s", sub, sup) : ar_fmt(a, "%s%s", sup, sub), f))};
            return hcat(a, parts, 2);
        }
        int w = MAX(tui_visible_width(sup), tui_visible_width(sub));
        box_t col = {ar_vec(a, sizeof(rowsv_t)), base.base, w};
        for (int r = 0; r < h; r++) {
            if (r == 0 && *sup) vec_push(col.rows, align_row(a, styled(a, sup, f), tui_visible_width(sup), w, AL_LEFT));
            else if (r == h - 1 && *sub) vec_push(col.rows, align_row(a, styled(a, sub, f), tui_visible_width(sub), w, AL_LEFT));
            else vec_push(col.rows, spaces(a, w));
        }
        box_t parts[2] = {base, col};
        return hcat(a, parts, 2);
    }
    box_t parts[3];
    size_t np = 0;
    int ob = 0;
    if (n->sup) {
        parts[np] = list_box(a, trim_nodes(a, n->sup), f);
        ob = (int)parts[np++].rows->n;
    }
    box_t mid = {ar_vec(a, sizeof(rowsv_t)), 0, 0};
    for (int r = 0; r < h; r++) vec_push(mid.rows, "");
    parts[np++] = mid;
    if (n->sub) parts[np++] = list_box(a, trim_nodes(a, n->sub), f);
    box_t cat[2] = {base, vstack(a, parts, np, ob + base.base, AL_LEFT)};
    return hcat(a, cat, 2);
}

static box_t delimited_box(arena_t *a, const char *left, const char *right, const mlist_t *body, const frame_t *f) {
    boxes_t parts = {0};
    VEC(const char *) middles = {0};
    mlist_t *run = ml_new(a), *tb = trim_nodes(a, body);
    for (size_t i = 0; i < tb->n; i++) {
        if (tb->v[i]->k == MK_MIDDLE) {
            vec_push(&parts, list_box(a, trim_nodes(a, run), f));
            vec_push(&middles, tb->v[i]->t);
            run = ml_new(a);
        } else ml_push(run, tb->v[i]);
    }
    vec_push(&parts, list_box(a, trim_nodes(a, run), f));
    int above = 0, below = 0;
    for (size_t i = 0; i < parts.n; i++) {
        above = MAX(above, parts.v[i].base);
        below = MAX(below, (int)parts.v[i].rows->n - parts.v[i].base - 1);
    }
    int h = above + below + 1;
    boxes_t pieces = {0};
    for (size_t i = 0; i < parts.n; i++) {
        if (i) {
            vec_push(&pieces, text_box(a, " "));
            vec_push(&pieces, delimiter_box(a, middles.v[i - 1], h, above, f));
            vec_push(&pieces, text_box(a, " "));
        }
        vec_push(&pieces, parts.v[i]);
    }
    box_t r = fence(a, left, right, hcat(a, pieces.v, pieces.n), f);
    vec_free(&parts);
    vec_free(&middles);
    vec_free(&pieces);
    return r;
}

/* specAlign: column `index` of an `array` specification (`l` `c` `r`; `p{…}` reads as left) */
static int spec_align(const char *spec, size_t index) {
    VEC(int) cols = {0};
    for (size_t i = 0; spec[i]; i++) {
        char ch = spec[i];
        if (ch == 'l') vec_push(&cols, AL_LEFT);
        else if (ch == 'c') vec_push(&cols, AL_CENTER);
        else if (ch == 'r') vec_push(&cols, AL_RIGHT);
        else if (strchr("pmb@!*", ch)) {
            if (ch == 'p' || ch == 'm' || ch == 'b') vec_push(&cols, AL_LEFT);
            const char *open = strchr(spec + i, '{');
            if (!open) break;
            int depth = 0;
            for (i = (size_t)(open - spec); spec[i]; i++) {
                if (spec[i] == '{') depth++;
                else if (spec[i] == '}' && --depth == 0) break;
            }
            if (!spec[i]) break;
        }
    }
    int r = index < cols.n ? cols.v[index] : AL_CENTER;
    vec_free(&cols);
    return r;
}

static box_t environment_box(arena_t *a, const mnode_t *n, const frame_t *f) {
    const char *name = env_base(a, n->name);
    int gi = grid_index(a, name);
    bool grid = gi >= 0;
    size_t nr = n->rows->n, columns = 0;
    box_t **cells = ar_new(a, nr * sizeof *cells);
    for (size_t r = 0; r < nr; r++) {
        const mrow_t *row = n->rows->v[r];
        cells[r] = ar_new(a, (row->n + 1) * sizeof **cells);
        for (size_t c = 0; c < row->n; c++) cells[r][c] = list_box(a, trim_nodes(a, row->v[c]), f);
        columns = MAX(columns, row->n);
    }
    if (!grid && nr == 1 && n->rows->v[0]->n == 1) return cells[0][0];
    int *aligns = ar_new(a, (columns + 1) * sizeof *aligns), *widths = ar_new(a, (columns + 1) * sizeof *widths);
    for (size_t c = 0; c < columns; c++) {
        if (!strcmp(name, "array") || !strcmp(name, "subarray")) aligns[c] = spec_align(n->spec ? n->spec : "", c);
        else if (!strcmp(name, "cases") || !strcmp(name, "dcases") || !strcmp(name, "rcases")) aligns[c] = AL_LEFT;
        else if (grid || !strcmp(name, "gather") || !strcmp(name, "gathered") || !strcmp(name, "multline"))
            aligns[c] = AL_CENTER;
        else aligns[c] = c % 2 == 0 ? AL_RIGHT : AL_LEFT;
        widths[c] = 0;
        for (size_t r = 0; r < nr; r++)
            if (c < n->rows->v[r]->n) widths[c] = MAX(widths[c], cells[r][c].width);
    }
    const char *sep = grid ? "  " : " ";
    boxes_t stacked = {0};
    int height = 0;
    for (size_t r = 0; r < nr; r++) {
        boxes_t row = {0};
        for (size_t c = 0; c < columns; c++) {
            if (c) vec_push(&row, text_box(a, sep));
            box_t cell = c < n->rows->v[r]->n ? cells[r][c] : text_box(a, "");
            vec_push(&row, widen(a, cell, widths[c], aligns[c]));
        }
        box_t line = hcat(a, row.v, row.n);
        vec_free(&row);
        if (r && grid) {
            vec_push(&stacked, text_box(a, ""));
            height++;
        }
        vec_push(&stacked, line);
        height += (int)line.rows->n;
    }
    box_t body = vstack(a, stacked.v, stacked.n, (height - 1) / 2, AL_LEFT);
    vec_free(&stacked);
    const char *open = grid ? MATRIX_DELIMITERS[gi].open : "", *close = grid ? MATRIX_DELIMITERS[gi].close : "";
    return !*open && !*close ? body : fence(a, open, close, body, f);
}

static box_t tall_box(arena_t *a, const mnode_t *n, const frame_t *f) {
    switch (n->k) {
    case MK_GROUP:
    case MK_ACCENT: return list_box(a, n->c, f);
    case MK_FONT: return list_box(a, n->c, with_font(a, f, n->font));
    case MK_BRACE: return brace_box(a, n->over, n->c, NULL, f);
    case MK_STYLE: return list_box(a, n->c, apply_style(a, f, &n->style));
    case MK_WRAP: {
        box_t parts[3] = {text_box(a, styled(a, n->open, f)), list_box(a, n->c, f), text_box(a, styled(a, n->close, f))};
        return hcat(a, parts, 3);
    }
    case MK_FRAC: return fraction_box(a, n->num, n->den, n->bar, f);
    case MK_SQRT: return radical_box(a, n->c, n->index, f);
    case MK_SCRIPTS: return scripts_box(a, n, f);
    case MK_DELIM: return delimited_box(a, n->left, n->right, n->c, f);
    case MK_ENV: return environment_box(a, n, f);
    default: {
        mlist_t *one_l = ml_new(a);
        ml_push(one_l, (mnode_t *)n);
        segs_t s = {0};
        render_inline(a, one_l, f, &s);
        box_t b = text_box(a, serialize(a, &s));
        vec_free(&s);
        return b;
    }
    }
}

void tui_latex_to_block(const char *latex, strvec_t *out) {
    if (!latex || blank(latex)) return;
    arena_t a = {0};
    mlists_t rows = {0};
    parse_math_rows(&a, latex, &rows);
    boxes_t boxes = {0};
    for (size_t i = 0; i < rows.n; i++) {
        mlist_t *row = trim_nodes(&a, rows.v[i]);
        if (!row->n) continue;
        if (any_tall(&a, row, &PLAIN)) vec_push(&boxes, list_box(&a, row, &PLAIN));
        else {
            segs_t s = {0};
            render_inline(&a, row, &PLAIN, &s);
            trim_segments(&a, &s);
            vec_push(&boxes, text_box(&a, serialize(&a, &s)));
            vec_free(&s);
        }
    }
    if (boxes.n) {
        box_t all = vstack(&a, boxes.v, boxes.n, 0, AL_LEFT);
        for (size_t r = 0; r < all.rows->n; r++) strvec_push(out, all.rows->v[r]);
    }
    vec_free(&boxes);
    vec_free(&rows);
    arena_free(&a);
}

/* ---------- math in prose (latex.ts renderMathInText) ---------- */

static const char *const BARE_ENVS[] = {"equation", "align",   "aligned", "alignat", "alignedat", "gather",
                                        "gathered", "multline", "split",  "flalign", "eqnarray",  "cases",
                                        "dcases",   "rcases",  "matrix",  "pmatrix", "bmatrix",   "Bmatrix",
                                        "vmatrix",  "Vmatrix", "smallmatrix", "array", "subarray", "math",
                                        "displaymath"};

static bool bare_math_env(const char *name, size_t n) {
    if (n && name[n - 1] == '*') n--;
    for (size_t i = 0; i < ARRAY_LEN(BARE_ENVS); i++)
        if (strlen(BARE_ENVS[i]) == n && !strncmp(BARE_ENVS[i], name, n)) return true;
    return false;
}

/* end of `count` braced groups (each optionally led by `[…]`) from `at`, or -1 */
static long groups_end(const char *t, size_t n, size_t at, int count) {
    size_t i = at;
    for (int g = 0; g < count; g++) {
        while (i < n && t[i] == ' ') i++;
        if (i < n && t[i] == '[') {
            const char *c = memchr(t + i, ']', n - i);
            if (!c) return -1;
            i = (size_t)(c - t) + 1;
        }
        while (i < n && t[i] == ' ') i++;
        if (i >= n || t[i] != '{') return -1;
        int depth = 0;
        for (; i < n; i++) {
            if (t[i] == '\\') {
                i++;
                continue;
            }
            if (t[i] == '{') depth++;
            else if (t[i] == '}' && --depth == 0) break;
        }
        if (depth) return -1;
        i++;
    }
    return (long)i;
}

static long environment_end(const char *t, size_t at, const char *name, size_t nl) {
    char *begin = xasprintf("\\begin{%.*s}", (int)nl, name), *end = xasprintf("\\end{%.*s}", (int)nl, name);
    int depth = 0;
    const char *i = t + at;
    long r = -1;
    while (*i) {
        const char *nb = strstr(i, begin), *ne = strstr(i, end);
        if (!ne) break;
        if (nb && nb < ne) {
            depth++;
            i = nb + strlen(begin);
            continue;
        }
        depth--;
        i = ne + strlen(end);
        if (depth == 0) {
            r = i - t;
            break;
        }
    }
    free(begin);
    free(end);
    return r;
}

static long inline_math_end(const char *t, size_t n, size_t at) {
    if (at + 1 >= n) return -1;
    uint32_t cp;
    utf8_decode(t + at + 1, n - at - 1, &cp);
    if (js_ws(cp) || t[at + 1] == '$') return -1;
    for (size_t i = at + 1; i < n; i++) {
        if (t[i] == '\\') {
            i++;
            continue;
        }
        if (t[i] == '\n' && i + 1 < n && t[i + 1] == '\n') return -1;
        if (t[i] != '$') continue;
        size_t b = i - 1;
        while (b > 0 && ((unsigned char)t[b] & 0xc0) == 0x80) b--;
        utf8_decode(t + b, i - b, &cp);
        if (js_ws(cp) || (i + 1 < n && isdigit((unsigned char)t[i + 1]))) continue;
        return (long)i;
    }
    return -1;
}

static void put_math(sb_t *b, const char *s, size_t n) {
    char *src = xstrndup(s, n), *u = tui_latex_to_unicode(src);
    sb_append(b, u);
    free(u);
    free(src);
}

char *tui_latex_render_in_text(const char *text) {
    sb_t out = SB_INIT;
    size_t n = strlen(text), i = 0;
    while (i < n) {
        char ch = text[i];
        if (ch == '\\') {
            char next = i + 1 < n ? text[i + 1] : 0;
            if (next == '$') {
                sb_putc(&out, '$');
                i += 2;
                continue;
            }
            if (next == '(' || next == '[') {
                const char *close = strstr(text + i + 2, next == '(' ? "\\)" : "\\]");
                if (close) {
                    put_math(&out, text + i + 2, (size_t)(close - text) - i - 2);
                    i = (size_t)(close - text) + 2;
                    continue;
                }
            }
            if (!strncmp(text + i, "\\begin{", 7)) {
                const char *nm = text + i + 7, *cl = memchr(nm, '}', MIN(n - i - 7, (size_t)193));
                if (cl && cl > nm) {
                    size_t nl = (size_t)(cl - nm);
                    long end = environment_end(text, i, nm, nl);
                    if (end >= 0) {
                        if (!bare_math_env(nm, nl)) {
                            sb_appendn(&out, text + i, (size_t)end - i);
                        } else {
                            char *src = xstrndup(text + i, (size_t)end - i), *conv = tui_latex_to_unicode(src);
                            /* a line ending in `=` right before takes the environment in as its left-hand side */
                            const char *o = out.s ? out.s : "";
                            size_t ol = out.len, ls = 0;
                            /* lineStart = out.lastIndexOf("\n", out.length - 2) + 1; lhs = out.slice(lineStart, -1) */
                            size_t from_ix = ol >= 2 ? ol - 2 : 0;
                            for (size_t k = from_ix + 1; ol && k-- > 0;)
                                if (o[k] == '\n') {
                                    ls = k + 1;
                                    break;
                                }
                            char *lhs = xstrndup(o + MIN(ls, ol), ol && ol - 1 > ls ? ol - 1 - ls : 0);
                            size_t le = trim_end_len(lhs, strlen(lhs));
                            if (ol && o[ol - 1] == '\n' && le && lhs[le - 1] == '=' && !strchr(lhs, '$')) {
                                sb_truncate(&out, ls);
                                sb_appendf(&out, "%.*s %s", (int)le, lhs, conv);
                            } else {
                                sb_append(&out, conv);
                            }
                            free(lhs);
                            free(conv);
                            free(src);
                        }
                        i = (size_t)end;
                        continue;
                    }
                }
            }
            static const struct {
                const char *cmd;
                int groups;
            } PROSE[] = {{"textcolor", 2}, {"colorbox", 2}, {"fcolorbox", 3}};
            bool done = false;
            for (size_t k = 0; k < ARRAY_LEN(PROSE) && !done; k++) {
                size_t cl = strlen(PROSE[k].cmd);
                if (strncmp(text + i + 1, PROSE[k].cmd, cl) || isalpha((unsigned char)text[i + 1 + cl])) continue;
                long end = groups_end(text, n, i + 1 + cl, PROSE[k].groups);
                if (end >= 0) {
                    put_math(&out, text + i, (size_t)end - i);
                    i = (size_t)end;
                    done = true;
                }
            }
            if (done) continue;
            sb_putc(&out, ch);
            i++;
            continue;
        }
        if (ch == '$') {
            if (i + 1 < n && text[i + 1] == '$') {
                const char *close = strstr(text + i + 2, "$$");
                if (close) {
                    put_math(&out, text + i + 2, (size_t)(close - text) - i - 2);
                    i = (size_t)(close - text) + 2;
                    continue;
                }
            } else {
                long close = inline_math_end(text, n, i);
                if (close >= 0) {
                    put_math(&out, text + i + 1, (size_t)close - i - 1);
                    i = (size_t)close + 1;
                    continue;
                }
            }
        }
        sb_putc(&out, ch);
        i++;
    }
    return sb_detach(&out);
}

/* ---------- delimiters (pi-utils math-delimiters.ts) ---------- */

static bool escaped_at(const char *s, size_t index, size_t from) {
    size_t bs = 0;
    for (size_t at = index; at > from && s[at - 1] == '\\'; at--) bs++;
    return bs % 2 == 1;
}

static bool dollar_opens(const char *s, size_t n, size_t open) {
    if (open + 1 >= n) return false;
    char c = s[open + 1];
    return !(c == ' ' || c == '\t' || c == '\n' || c == '$');
}

/* scanDollar: the `$` closing an inline span opened at `open` (Pandoc's anti-currency rules), or SIZE_MAX */
static size_t scan_dollar(const char *s, size_t n, size_t open) {
    if (!dollar_opens(s, n, open)) return SIZE_MAX;
    for (size_t at = open + 1; at < n; at++) {
        char c = s[at];
        if (c == '\\') {
            at++;
            continue;
        }
        if (c == '\n') return SIZE_MAX;
        if (c != '$') continue;
        char before = s[at - 1];
        if (before == ' ' || before == '\t') return SIZE_MAX;
        if (at + 1 < n && s[at + 1] >= '0' && s[at + 1] <= '9') continue; /* currency: keep scanning */
        if (at + 1 < n && s[at + 1] == '{') return SIZE_MAX; /* `${…}` interpolation: the text is code */
        size_t a0 = trim_start_len(s + open + 1, at - open - 1);
        return a0 < at - open - 1 ? at : SIZE_MAX;
    }
    return SIZE_MAX;
}

static size_t closer_index(const char *s, size_t n, const char *closer, size_t from) {
    size_t cl = strlen(closer);
    for (size_t at = from; at + cl <= n; at++) {
        if (memcmp(s + at, closer, cl)) continue;
        if (!escaped_at(s, at, from)) return at;
    }
    return SIZE_MAX;
}

/* \p{Alphabetic}, approximated: ASCII letters, and non-ASCII outside the punctuation, symbol and emoji blocks */
static bool alphabetic(uint32_t cp) {
    if (cp < 0x80) return isalpha((int)cp);
    return cp > 0xbf && !(cp >= 0x2000 && cp <= 0x2bff) && !(cp >= 0x3000 && cp <= 0x303f) &&
           !(cp >= 0xfe00 && cp <= 0xfe0f) && !(cp >= 0xff00 && cp <= 0xff20) && cp < 0x1f000 && cp != 0xd7 && cp != 0xf7;
}

/* WORD: two or more letters, ASCII punctuation around them aside (`ig,`, `(so`) */
static bool is_word(const char *t, size_t n) {
    size_t i = 0;
    while (i < n && ispunct((unsigned char)t[i])) i++;
    int letters = 0;
    while (i < n) {
        uint32_t cp;
        int k = utf8_decode(t + i, n - i, &cp);
        if (!alphabetic(cp)) break;
        letters++;
        i += (size_t)k;
    }
    while (i < n && ispunct((unsigned char)t[i])) i++;
    return letters >= 2 && i == n;
}

/* isWords: a dollar body of two side-by-side words and no backslash is prose about the delimiter, not TeX
 * (math mode would run `$$so on$$` together; only a command could keep the space) */
static bool is_words(const char *b, size_t n) {
    if (memchr(b, '\\', n)) return false;
    bool after = false;
    for (size_t i = 0; i <= n;) {
        size_t j = i;
        while (j < n && !isspace((unsigned char)b[j])) j++;
        bool word = is_word(b + i, j - i);
        if (after && word) return true;
        after = word;
        if (j >= n) break;
        while (j < n && isspace((unsigned char)b[j])) j++;
        i = j;
    }
    return false;
}

bool tui_math_span_at(const char *s, size_t n, size_t at, size_t from, size_t lim, size_t *body, size_t *body_len,
                      size_t *end) {
    if (at >= n) return false;
    const char *closer;
    size_t ol;
    if (s[at] == '$') {
        bool dd = at + 1 < n && s[at + 1] == '$';
        ol = dd ? 2 : 1;
        closer = dd ? "$$" : "$";
    } else if (s[at] == '\\' && at + 1 < n && (s[at + 1] == '(' || s[at + 1] == '[')) {
        ol = 2;
        closer = s[at + 1] == '(' ? "\\)" : "\\]";
    } else {
        return false;
    }
    if (escaped_at(s, at, from)) return false;
    size_t bs = at + ol;
    size_t close = ol == 1 ? scan_dollar(s, n, at) : closer_index(s, n, closer, bs);
    if (close == SIZE_MAX || close + ol > lim) return false;
    if (!strcmp(closer, "$$") && trim_start_len(s + bs, close - bs) == close - bs) return false;
    if (s[at] == '$' && is_words(s + bs, close - bs)) return false; /* omp fdd665494f */
    *body = bs;
    *body_len = close - bs;
    *end = close + ol;
    return true;
}

bool tui_math_closer_end(const char *s, size_t n, size_t at, size_t *end) {
    if (at + 1 >= n || escaped_at(s, at, 0)) return false;
    size_t ol = 2, close;
    if (s[at] == '$') {
        ol = s[at + 1] == '$' ? 2 : 1;
        close = ol == 1 ? scan_dollar(s, n, at) : closer_index(s, n, "$$", at + 2);
    } else if (s[at] == '\\' && (s[at + 1] == '(' || s[at + 1] == '[')) {
        close = closer_index(s, n, s[at + 1] == '(' ? "\\)" : "\\]", at + 2);
    } else {
        return false;
    }
    if (close == SIZE_MAX) return false;
    *end = close + ol;
    return true;
}

/* an own-line `$$` / `\[` opener or closer: up to three spaces, the delimiter, spaces or tabs */
static bool delim_line(const char *l, const char *d) {
    size_t sp = 0;
    while (l[sp] == ' ' && sp < 4) sp++;
    if (sp > 3 || strncmp(l + sp, d, 2)) return false;
    for (const char *p = l + sp + 2; *p; p++)
        if (*p != ' ' && *p != '\t' && *p != '\r') return false;
    return true;
}

bool tui_math_block_at(const char *const *lines, size_t i, size_t to, size_t *close) {
    const char *open = delim_line(lines[i], "$$") ? "$$" : delim_line(lines[i], "\\[") ? "\\]" : NULL;
    if (!open || i + 1 >= to) return false;
    bool any = false;
    for (size_t j = i + 1; j < to; j++) {
        if (j > i + 1 && delim_line(lines[j], open)) {
            if (!any) return false;
            *close = j;
            return true;
        }
        if (!blank(lines[j])) any = true;
    }
    return false;
}

static const char *const ENV_NAMES[] = {
    "equation", "equation*", "align",    "align*",   "aligned",  "alignat",  "alignat*", "gather",  "gather*",
    "gathered", "multline",  "multline*", "split",   "flalign",  "flalign*", "cases",    "matrix",  "pmatrix",
    "bmatrix",  "Bmatrix",   "vmatrix",  "Vmatrix",  "smallmatrix", "array", "eqnarray", "eqnarray*",
    "displaymath", "math"};

/* `[ \t]{0,3}\\begin{` at line l */
static const char *env_begin(const char *l) {
    size_t i = 0;
    while (i < 3 && (l[i] == ' ' || l[i] == '\t')) i++;
    return !strncmp(l + i, "\\begin{", 7) ? l + i + 7 : NULL;
}

bool tui_math_env_at(const char *const *lines, size_t i, size_t to, size_t *next) {
    size_t b = i;
    const char *nm = env_begin(lines[i]);
    if (!nm) { /* one `lhs =` line ending in `=`, `(`, `[` or `{` (then spaces or tabs) */
        if (i + 1 >= to || !(nm = env_begin(lines[i + 1]))) return false;
        const char *l = lines[i];
        size_t e = strlen(l);
        while (e && (l[e - 1] == ' ' || l[e - 1] == '\t')) e--;
        if (!e || !strchr("=([{", l[e - 1])) return false;
        b = i + 1;
    }
    size_t k = 0;
    while (isalpha((unsigned char)nm[k])) k++;
    if (nm[k] == '*') k++;
    if (!k || nm[k] != '}') return false;
    bool known = false;
    for (size_t q = 0; q < ARRAY_LEN(ENV_NAMES); q++)
        if (strlen(ENV_NAMES[q]) == k && !strncmp(ENV_NAMES[q], nm, k)) known = true;
    if (!known) return false;
    char *close = xasprintf("\\end{%.*s}", (int)k, nm);
    bool ok = false;
    for (size_t j = b; j < to; j++) {
        if (j > b && blank(lines[j])) break; /* no blank line inside */
        const char *from = j == b ? nm + k + 1 : lines[j];
        if (strstr(from, close)) {
            *next = j + 1;
            ok = true;
            break;
        }
    }
    free(close);
    return ok;
}
