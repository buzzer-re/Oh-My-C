/* template.c - port of omp's prompt template engine (packages/utils/src/template.ts) and prompt helpers (prompt.ts),
 * omp v19.4.0. Everything a parse or render allocates lives in one arena; errors unwind with longjmp. */
#include "template.h"

#include "core/embed.h"
#include "core/fs.h"

#include <ctype.h>
#include <math.h>
#include <setjmp.h>

/* ================================================================ arena + runtime */

typedef struct ablk {
    struct ablk *next;
    size_t used, cap;
    max_align_t align[];
} ablk_t;

typedef struct rt {
    ablk_t *blocks;
    jmp_buf jb;
    char *err;     /* xmalloc'd message */
    bool tpl_err;  /* a TemplateError (gets the `name:` prefix) */
    VEC(json_t *) temps;
} rt_t;

static void *amalloc(rt_t *rt, size_t n) {
    n = (n + sizeof(max_align_t) - 1) / sizeof(max_align_t) * sizeof(max_align_t);
    if (!n) n = sizeof(max_align_t);
    if (!rt->blocks || rt->blocks->used + n > rt->blocks->cap) {
        size_t cap = n > 16384 ? n : 16384;
        ablk_t *b = xmalloc(sizeof *b + cap);
        b->next = rt->blocks;
        b->used = 0;
        b->cap = cap;
        rt->blocks = b;
    }
    void *p = (char *)rt->blocks->align + rt->blocks->used;
    rt->blocks->used += n;
    return p;
}

static char *astrndup(rt_t *rt, const char *s, size_t n) {
    char *p = amalloc(rt, n + 1);
    if (n) memcpy(p, s, n);
    p[n] = 0;
    return p;
}

static char *astrdup(rt_t *rt, const char *s) { return astrndup(rt, s, strlen(s)); }

static char *acat(rt_t *rt, const char *a, size_t an, const char *b, size_t bn) {
    char *p = amalloc(rt, an + bn + 1);
    memcpy(p, a, an);
    memcpy(p + an, b, bn);
    p[an + bn] = 0;
    return p;
}

#define AVEC(T) struct { T *v; size_t n, cap; }
#define avec_push(RT, VEC_, X)                                                                     \
    do {                                                                                           \
        if ((VEC_)->n == (VEC_)->cap) {                                                            \
            size_t nc_ = (VEC_)->cap ? (VEC_)->cap * 2 : 4;                                        \
            void *nv_ = amalloc((RT), nc_ * sizeof(*(VEC_)->v));                                   \
            if ((VEC_)->n) memcpy(nv_, (VEC_)->v, (VEC_)->n * sizeof(*(VEC_)->v));                 \
            (VEC_)->v = nv_;                                                                       \
            (VEC_)->cap = nc_;                                                                     \
        }                                                                                          \
        (VEC_)->v[(VEC_)->n++] = (X);                                                              \
    } while (0)

/* growable text buffer in the arena (always NUL-terminated) */
typedef struct {
    char *s;
    size_t len, cap;
} abuf_t;

static void ab_append(rt_t *rt, abuf_t *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 64;
        while (nc < b->len + n + 1) nc *= 2;
        char *ns = amalloc(rt, nc);
        if (b->len) memcpy(ns, b->s, b->len);
        b->s = ns;
        b->cap = nc;
    }
    if (n) memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = 0;
}

static void ab_puts(rt_t *rt, abuf_t *b, const char *s) { ab_append(rt, b, s, strlen(s)); }

static const char *ab_str(abuf_t *b) { return b->s ? b->s : ""; }

static void rt_free(rt_t *rt) {
    for (ablk_t *b = rt->blocks, *n; b; b = n) {
        n = b->next;
        free(b);
    }
    rt->blocks = NULL;
    for (size_t i = 0; i < rt->temps.n; i++) json_free(rt->temps.v[i]);
    vec_free(&rt->temps);
}

static const json_t *keep(rt_t *rt, json_t *j) {
    vec_push(&rt->temps, j);
    return j;
}

/* ================================================================ JS string helpers */

/* bytes of the JS whitespace character (String.prototype.trim / \s) at s, 0 if none */
static size_t ws_at(const char *s, size_t n) {
    const unsigned char *u = (const unsigned char *)s;
    if (!n) return 0;
    if (u[0] == ' ' || (u[0] >= 9 && u[0] <= 13)) return 1;
    if (u[0] < 0x80) return 0;
    if (n >= 2 && u[0] == 0xC2 && u[1] == 0xA0) return 2;
    if (n < 3) return 0;
    if (u[0] == 0xE1 && u[1] == 0x9A && u[2] == 0x80) return 3;
    if (u[0] == 0xE2 && u[1] == 0x80 && ((u[2] >= 0x80 && u[2] <= 0x8A) || u[2] == 0xA8 || u[2] == 0xA9 || u[2] == 0xAF))
        return 3;
    if (u[0] == 0xE2 && u[1] == 0x81 && u[2] == 0x9F) return 3;
    if (u[0] == 0xE3 && u[1] == 0x80 && u[2] == 0x80) return 3;
    if (u[0] == 0xEF && u[1] == 0xBB && u[2] == 0xBF) return 3;
    return 0;
}

/* NON_BLANK.test */
static bool has_nonblank(const char *s, size_t n) {
    for (size_t i = 0; i < n;) {
        size_t k = ws_at(s + i, n - i);
        if (!k) return true;
        i += k;
    }
    return false;
}

static size_t trim_start_len(const char *s, size_t n) { /* bytes of leading whitespace */
    size_t i = 0;
    for (size_t k; i < n && (k = ws_at(s + i, n - i));) i += k;
    return i;
}

static size_t trim_end_len(const char *s, size_t n) { /* length after trimEnd */
    while (n) {
        if (ws_at(s + n - 1, 1) == 1) {
            n--;
            continue;
        }
        if (n >= 2 && ws_at(s + n - 2, 2) == 2) {
            n -= 2;
            continue;
        }
        if (n >= 3 && ws_at(s + n - 3, 3) == 3) {
            n -= 3;
            continue;
        }
        break;
    }
    return n;
}

static size_t utf16_len(const char *s, size_t n) {
    size_t u = 0;
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        int k = utf8_decode(s + i, n - i, &cp);
        i += (size_t)k;
        u += cp > 0xFFFF ? 2 : 1;
    }
    return u;
}

static void js_num_sb(sb_t *b, double d) {
    if (isnan(d)) sb_append(b, "NaN");
    else if (isinf(d)) sb_append(b, d < 0 ? "-Infinity" : "Infinity");
    else json_js_num_sb(b, d);
}

/* ================================================================ errors */

/* TemplateError: "message (line L:C: excerpt)" */
static NORETURN void fail_tpl(rt_t *rt, const char *src, size_t off, const char *msg) {
    size_t len = strlen(src);
    if (off > len) off = len;
    size_t ls = off;
    while (ls > 0 && src[ls - 1] != '\n') ls--;
    const char *nl = strchr(src + off, '\n');
    size_t le = nl ? (size_t)(nl - src) : len;
    size_t es = ls + trim_start_len(src + ls, le - ls);
    size_t ee = es + trim_end_len(src + es, le - es);
    int line = 1;
    for (size_t i = 0; i < ls; i++)
        if (src[i] == '\n') line++;
    size_t col = utf16_len(src + ls, off - ls) + 1;
    sb_t b = SB_INIT;
    sb_appendf(&b, "%s (line %d:%zu: ", msg, line, col);
    /* excerpt.length > 120 ? excerpt.slice(0, 120) + "…" */
    size_t units = 0, i = es;
    while (i < ee && units < 120) {
        uint32_t cp;
        int k = utf8_decode(src + i, ee - i, &cp);
        units += cp > 0xFFFF ? 2 : 1;
        i += (size_t)k;
    }
    sb_appendn(&b, src + es, i - es);
    if (i < ee) sb_append(&b, "…");
    sb_putc(&b, ')');
    free(rt->err);
    rt->err = sb_detach(&b);
    rt->tpl_err = true;
    longjmp(rt->jb, 1);
}

static NORETURN void fail_plain(rt_t *rt, const char *msg) {
    free(rt->err);
    rt->err = xstrdup(msg);
    rt->tpl_err = false;
    longjmp(rt->jb, 1);
}

/* ================================================================ lexer */

typedef enum { TK_TEXT, TK_COMMENT, TK_OUTPUT, TK_STATEMENT } tkind_t;
typedef struct {
    tkind_t kind;
    const char *value; /* text */
    const char *code;  /* tag code */
    size_t at, open, end;
} token_t;
typedef AVEC(token_t) tokens_t;

typedef struct {
    rt_t *rt;
    const char *src;
    size_t len;
    tokens_t toks;
    bool trim_next;
} lexer_t;

static void push_text(lexer_t *lx, const char *s, size_t n) {
    if (lx->trim_next) {
        size_t k = trim_start_len(s, n);
        s += k;
        n -= k;
    }
    lx->trim_next = false;
    if (n) {
        token_t t = {.kind = TK_TEXT, .value = astrndup(lx->rt, s, n)};
        avec_push(lx->rt, &lx->toks, t);
    }
}

static void push_kind(lexer_t *lx, tkind_t k) {
    token_t t = {.kind = k};
    avec_push(lx->rt, &lx->toks, t);
}

/* findClose: index of the delimiter closing a tag, skipping string literals and nested braces */
static size_t find_close(lexer_t *lx, size_t start, const char *closer) {
    char quote = 0;
    int depth = 0;
    for (size_t i = start; i < lx->len; i++) {
        char c = lx->src[i];
        if (quote) {
            if (c == '\\') i++;
            else if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') quote = c;
        else if (depth == 0 && c == closer[0] && i + 1 < lx->len && lx->src[i + 1] == closer[1]) return i;
        else if (c == '{') depth++;
        else if (c == '}' && depth > 0) depth--;
    }
    fail_tpl(lx->rt, lx->src, start - 2, "Unclosed tag");
}

/* RAW_END = /\{%-?\s*endraw\s*-?%\}/g from `from`: start/len of the match, false if none */
static bool find_raw_end(lexer_t *lx, size_t from, size_t *ms, size_t *ml) {
    for (size_t i = from; i + 1 < lx->len; i++) {
        if (lx->src[i] != '{' || lx->src[i + 1] != '%') continue;
        size_t p = i + 2;
        if (p < lx->len && lx->src[p] == '-') p++;
        p += trim_start_len(lx->src + p, lx->len - p);
        if (strncmp(lx->src + p, "endraw", 6) != 0) continue;
        p += 6;
        p += trim_start_len(lx->src + p, lx->len - p);
        if (p < lx->len && lx->src[p] == '-') p++;
        if (p + 1 < lx->len && lx->src[p] == '%' && lx->src[p + 1] == '}') {
            *ms = i;
            *ml = p + 2 - i;
            return true;
        }
    }
    return false;
}

static bool code_is(const char *s, size_t n, const char *word) {
    size_t a = trim_start_len(s, n);
    size_t e = trim_end_len(s + a, n - a);
    return e == strlen(word) && strncmp(s + a, word, e) == 0;
}

static void lex(lexer_t *lx) {
    const char *src = lx->src;
    size_t cursor = 0;
    while (cursor < lx->len) {
        const char *o = strchr(src + cursor, '{');
        while (o && o[1] != '{' && o[1] != '%' && o[1] != '#') o = strchr(o + 1, '{');
        if (!o) {
            push_text(lx, src + cursor, lx->len - cursor);
            break;
        }
        size_t open = (size_t)(o - src);
        char kind = src[open + 1];
        bool trim_left = src[open + 2] == '-';
        size_t tn = open - cursor;
        push_text(lx, src + cursor, trim_left ? trim_end_len(src + cursor, tn) : tn);
        size_t at = open + (trim_left ? 3 : 2);
        size_t close;
        if (kind == '#') {
            const char *c = at <= lx->len ? strstr(src + at, "#}") : NULL;
            if (!c) fail_tpl(lx->rt, src, open, "Unclosed comment");
            close = (size_t)(c - src);
        } else {
            close = find_close(lx, at, kind == '{' ? "}}" : "%}");
        }
        lx->trim_next = src[close - 1] == '-' && close > at;
        size_t cend = lx->trim_next ? close - 1 : close;
        const char *code = astrndup(lx->rt, src + at, cend > at ? cend - at : 0);
        cursor = close + 2;
        if (kind == '#') push_kind(lx, TK_COMMENT);
        else if (kind == '{') {
            token_t t = {.kind = TK_OUTPUT, .code = code, .at = at, .open = open, .end = cursor};
            avec_push(lx->rt, &lx->toks, t);
        } else if (code_is(code, strlen(code), "raw")) {
            size_t ms, ml;
            if (!find_raw_end(lx, cursor, &ms, &ml)) fail_tpl(lx->rt, src, open, "Unclosed raw block");
            push_kind(lx, TK_COMMENT);
            size_t rn = ms - cursor;
            push_text(lx, src + cursor, src[ms + 2] == '-' ? trim_end_len(src + cursor, rn) : rn);
            cursor = ms + ml;
            lx->trim_next = src[ms + ml - 3] == '-';
            push_kind(lx, TK_COMMENT);
        } else {
            token_t t = {.kind = TK_STATEMENT, .code = code, .at = at, .open = open, .end = cursor};
            avec_push(lx->rt, &lx->toks, t);
        }
    }
}

/* ================================================================ values */

typedef struct layout layout_t;
typedef struct frag frag_t;

typedef enum { V_UNDEF, V_JSON, V_VERB, V_FRAG } vkind_t;
typedef struct {
    vkind_t k;
    const json_t *j;   /* V_JSON value; V_VERB text (a string) */
    const frag_t *f;   /* V_FRAG */
} val_t;

static json_t J_TRUE = {.type = JSON_BOOL, .u.b = true};
static json_t J_FALSE = {.type = JSON_BOOL, .u.b = false};
static json_t J_NULL = {.type = JSON_NULL};
static json_t J_EMPTY = {.type = JSON_STRING, .u.str = {(char *)"", 0}};

static const val_t VUNDEF = {V_UNDEF, NULL, NULL};

static val_t vj(const json_t *j) {
    val_t v = {V_JSON, j, NULL};
    if (!j) v.k = V_UNDEF;
    return v;
}
static val_t vbool(bool b) { return vj(b ? &J_TRUE : &J_FALSE); }
static val_t vnum(rt_t *rt, double d) { return vj(keep(rt, json_num(d))); }
static val_t vstr(rt_t *rt, const char *s, size_t n) {
    if (!n) return vj(&J_EMPTY);
    return vj(keep(rt, json_strn(s, n)));
}
static val_t vstr_own(rt_t *rt, char *s) {
    val_t v = vj(keep(rt, json_str(s)));
    free(s);
    return v;
}

static bool v_nullish(val_t v) { return v.k == V_UNDEF || (v.k == V_JSON && v.j->type == JSON_NULL); }
static bool v_is(val_t v, json_type_t t) { return v.k == V_JSON && v.j->type == t; }
static double v_num(val_t v) { return v.j->u.num.d; }

/* isTruthy: false, nullish, 0, NaN, "" and [] are false */
static bool truthy(val_t v) {
    if (v.k == V_UNDEF) return false;
    if (v.k != V_JSON) return true;
    switch (v.j->type) {
    case JSON_NULL: return false;
    case JSON_BOOL: return v.j->u.b;
    case JSON_NUMBER: return v.j->u.num.d != 0 && !isnan(v.j->u.num.d);
    case JSON_STRING: return v.j->u.str.len > 0;
    case JSON_ARRAY: return v.j->u.arr.n > 0;
    case JSON_OBJECT: return true;
    }
    return true;
}

/* describe() */
static const char *describe(val_t v) {
    if (v.k == V_UNDEF) return "undefined";
    if (v.k != V_JSON) return "an object";
    switch (v.j->type) {
    case JSON_NULL: return "null";
    case JSON_BOOL: return "boolean";
    case JSON_NUMBER: return "number";
    case JSON_STRING: return "string";
    case JSON_ARRAY: return "an array";
    case JSON_OBJECT: return "an object";
    }
    return "an object";
}

/* String(value) */
static void js_string_j(sb_t *b, const json_t *j) {
    switch (j->type) {
    case JSON_NULL: sb_append(b, "null"); break;
    case JSON_BOOL: sb_append(b, j->u.b ? "true" : "false"); break;
    case JSON_NUMBER: js_num_sb(b, j->u.num.d); break;
    case JSON_STRING: sb_appendn(b, j->u.str.s, j->u.str.len); break;
    case JSON_ARRAY:
        for (size_t i = 0; i < j->u.arr.n; i++) {
            if (i) sb_putc(b, ',');
            if (j->u.arr.items[i]->type != JSON_NULL) js_string_j(b, j->u.arr.items[i]);
        }
        break;
    case JSON_OBJECT: sb_append(b, "[object Object]"); break;
    }
}

static void js_string(sb_t *b, val_t v) {
    if (v.k == V_UNDEF) sb_append(b, "undefined");
    else if (v.k == V_JSON) js_string_j(b, v.j);
    else sb_append(b, "[object Object]");
}

static char *js_string_dup(val_t v) {
    sb_t b = SB_INIT;
    js_string(&b, v);
    return sb_detach(&b);
}

/* === / SameValueZero */
static bool strict_eq(val_t a, val_t b, bool same_zero) {
    if (a.k != b.k) return false;
    if (a.k == V_UNDEF) return true;
    if (a.k == V_FRAG) return a.f == b.f;
    if (a.k == V_VERB) return a.j == b.j;
    if (a.j->type != b.j->type) return false;
    switch (a.j->type) {
    case JSON_NULL: return true;
    case JSON_BOOL: return a.j->u.b == b.j->u.b;
    case JSON_NUMBER:
        if (same_zero && isnan(a.j->u.num.d) && isnan(b.j->u.num.d)) return true;
        return a.j->u.num.d == b.j->u.num.d;
    case JSON_STRING: return a.j->u.str.len == b.j->u.str.len && !memcmp(a.j->u.str.s, b.j->u.str.s, a.j->u.str.len);
    default: return a.j == b.j;
    }
}

/* ================================================================ AST */

typedef enum { E_LIT, E_NAME, E_ATTR, E_INDEX, E_NOT, E_NEG, E_BIN, E_COND, E_FILTER, E_DEFINED, E_LIST, E_DICT } ekind_t;
typedef enum { OP_COAL, OP_OR, OP_AND, OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE, OP_IN, OP_CAT, OP_ADD, OP_SUB } op_t;

typedef struct expr expr_t;
typedef AVEC(expr_t *) exprs_t;
struct expr {
    ekind_t t;
    size_t at;
    op_t op;
    bool negated;
    const char *name; /* name / attr / filter */
    expr_t *a, *b, *c;
    const json_t *lit;
    exprs_t items; /* list items, filter args, dict key,value pairs */
};

typedef enum { N_TEXT, N_COMMENT, N_OUTPUT, N_IF, N_FOR, N_SET, N_FILTER, N_BLOCK } nkind_t;
typedef struct node node_t;
typedef AVEC(node_t *) nodes_t;
typedef struct {
    expr_t *test;
    nodes_t body;
} branch_t;

struct node {
    nkind_t t;
    const char *text;   /* N_TEXT */
    expr_t *expr;       /* output / set */
    const char *code;   /* output */
    size_t at;
    const char *indent; /* output: NULL = inline */
    AVEC(branch_t *) branches;
    nodes_t otherwise;
    const char *targets[2];
    int ntargets;
    expr_t *iterable, *filter, *sep;
    nodes_t body;
    bool opening_edge, closing_edge;
    const char *name; /* set / filter / block */
    exprs_t args;
};

/* ================================================================ expression parser */

typedef enum { ET_NUM, ET_NAME, ET_STR, ET_OP } etype_t;
typedef struct {
    etype_t type;
    const char *value;
    size_t at;
} etok_t;

typedef struct {
    rt_t *rt;
    const char *src;
    size_t base;
    AVEC(etok_t) t;
    size_t pos;
    int depth;
} tp_t;

static const char LEGACY_HINT[] =
    "Handlebars syntax is no longer supported: write `{% if x %}…{% endif %}`, `{% for x in xs %}…{% endfor %}` and "
    "`{{ value }}`";

/* LEGACY_TAG = /^\s*(?:[#/^>!&]|else\b)/ */
static bool legacy_tag(const char *s) {
    s += trim_start_len(s, strlen(s));
    if (*s && strchr("#/^>!&", *s)) return true;
    return strncmp(s, "else", 4) == 0 && !(isalnum((unsigned char)s[4]) || s[4] == '_');
}

static bool is_keyword(const char *s) {
    static const char *const kw[] = {"and", "or", "not", "in", "is", "if", "else"};
    for (size_t i = 0; i < sizeof kw / sizeof *kw; i++)
        if (!strcmp(s, kw[i])) return true;
    return false;
}

static void tp_init(tp_t *p, rt_t *rt, const char *src, const char *code, size_t base) {
    memset(p, 0, sizeof *p);
    p->rt = rt;
    p->src = src;
    p->base = base;
    size_t n = strlen(code), i = 0;
    while (i < n) {
        size_t ws = trim_start_len(code + i, n - i);
        size_t s = i + ws;
        const char *c = code + s;
        etok_t tk = {0};
        size_t len = 0;
        if (s < n && isdigit((unsigned char)*c)) {
            while (isdigit((unsigned char)c[len])) len++;
            if (c[len] == '.' && isdigit((unsigned char)c[len + 1])) {
                len++;
                while (isdigit((unsigned char)c[len])) len++;
            }
            tk.type = ET_NUM;
        } else if (s < n && (isalpha((unsigned char)*c) || *c == '_')) {
            while (isalnum((unsigned char)c[len]) || c[len] == '_') len++;
            tk.type = ET_NAME;
        } else if (s < n && (*c == '"' || *c == '\'')) {
            char q = *c;
            size_t k = 1;
            bool ok = false;
            while (s + k < n) {
                if (c[k] == '\\') {
                    if (s + k + 1 >= n || c[k + 1] == '\n' || c[k + 1] == '\r') break;
                    int cl = utf8_decode(c + k + 1, n - s - k - 1, &(uint32_t){0});
                    k += 1 + (size_t)cl;
                } else if (c[k] == q) {
                    ok = true;
                    k++;
                    break;
                } else k++;
            }
            if (ok) {
                len = k;
                tk.type = ET_STR;
            }
        }
        if (!len && s < n) {
            static const char *const two[] = {"??", "==", "!=", "<=", ">="};
            for (size_t k = 0; k < 5 && !len; k++)
                if (s + 1 < n && c[0] == two[k][0] && c[1] == two[k][1]) len = 2;
            if (!len && strchr("()[]{},:.|~+-<>=", *c) && *c) len = 1;
            if (len) tk.type = ET_OP;
        }
        if (!len) {
            if (!has_nonblank(code + i, n - i)) break;
            size_t at = base + s;
            if (legacy_tag(code)) fail_tpl(rt, src, at, LEGACY_HINT);
            uint32_t cp;
            int cl = utf8_decode(src + at, strlen(src + at), &cp);
            sb_t q = SB_INIT;
            if (cp > 0xFFFF) sb_appendf(&q, "\"\\u%04x\"", 0xD800 + ((cp - 0x10000) >> 10)); /* lone high surrogate */
            else json_js_quote_sb(&q, src + at, (size_t)cl);
            char *m = xasprintf("Unexpected character %s", sb_cstr(&q));
            sb_free(&q);
            char *a = astrdup(rt, m);
            free(m);
            fail_tpl(rt, src, at, a);
        }
        tk.value = astrndup(rt, c, len);
        tk.at = base + s;
        avec_push(rt, &p->t, tk);
        i = s + len;
    }
}

static etok_t *tp_peek(tp_t *p, size_t off) { return p->pos + off < p->t.n ? &p->t.v[p->pos + off] : NULL; }

static NORETURN void tp_fail_at(tp_t *p, const char *msg, size_t at) { fail_tpl(p->rt, p->src, at, msg); }
static NORETURN void tp_fail(tp_t *p, const char *msg) {
    etok_t *t = tp_peek(p, 0);
    tp_fail_at(p, msg, t ? t->at : p->base);
}

static bool tp_is(tp_t *p, etype_t type, const char *v, size_t off) {
    etok_t *t = tp_peek(p, off);
    return t && t->type == type && !strcmp(t->value, v);
}
static bool eat_op(tp_t *p, const char *v) {
    if (!tp_is(p, ET_OP, v, 0)) return false;
    p->pos++;
    return true;
}
static bool eat_name(tp_t *p, const char *v) {
    if (!tp_is(p, ET_NAME, v, 0)) return false;
    p->pos++;
    return true;
}
static void expect_op(tp_t *p, const char *v) {
    if (eat_op(p, v)) return;
    char *m = xasprintf("Expected `%s`", v);
    char *a = astrdup(p->rt, m);
    free(m);
    tp_fail(p, a);
}
static const char *tp_name(tp_t *p) {
    etok_t *t = tp_peek(p, 0);
    if (!t || t->type != ET_NAME || is_keyword(t->value)) tp_fail(p, "Expected a name");
    p->pos++;
    return t->value;
}
static bool tp_done(tp_t *p) { return p->pos >= p->t.n; }
static void tp_end(tp_t *p) {
    if (tp_done(p)) return;
    char *m = xasprintf("Unexpected `%s`", tp_peek(p, 0)->value);
    char *a = astrdup(p->rt, m);
    free(m);
    tp_fail(p, a);
}

static expr_t *mk(tp_t *p, ekind_t t, size_t at) {
    expr_t *e = amalloc(p->rt, sizeof *e);
    memset(e, 0, sizeof *e);
    e->t = t;
    e->at = at;
    return e;
}
static expr_t *mkbin(tp_t *p, op_t op, expr_t *l, expr_t *r) {
    expr_t *e = mk(p, E_BIN, l->at);
    e->op = op;
    e->a = l;
    e->b = r;
    return e;
}

#define TP_MAX_DEPTH 200
static void tp_enter(tp_t *p) {
    if (++p->depth > TP_MAX_DEPTH) tp_fail(p, "Expression nested too deeply");
}

static expr_t *tp_expression(tp_t *p);
static expr_t *tp_or(tp_t *p);
static expr_t *tp_concat(tp_t *p);

static expr_t *tp_coalesce(tp_t *p) {
    tp_enter(p);
    expr_t *l = tp_or(p);
    if (eat_op(p, "??")) l = mkbin(p, OP_COAL, l, tp_coalesce(p));
    p->depth--;
    return l;
}

static expr_t *tp_expression(tp_t *p) {
    tp_enter(p);
    expr_t *v = tp_coalesce(p);
    if (eat_name(p, "if")) {
        expr_t *test = tp_coalesce(p);
        expr_t *alt = eat_name(p, "else") ? tp_expression(p) : NULL;
        expr_t *e = mk(p, E_COND, v->at);
        e->a = test;
        e->b = v;
        e->c = alt;
        v = e;
    }
    p->depth--;
    return v;
}

static expr_t *tp_not(tp_t *p);
static expr_t *tp_and(tp_t *p) {
    expr_t *l = tp_not(p);
    while (eat_name(p, "and")) l = mkbin(p, OP_AND, l, tp_not(p));
    return l;
}
static expr_t *tp_or(tp_t *p) {
    expr_t *l = tp_and(p);
    while (eat_name(p, "or")) l = mkbin(p, OP_OR, l, tp_and(p));
    return l;
}

static expr_t *tp_compare(tp_t *p) {
    expr_t *l = tp_concat(p);
    for (;;) {
        etok_t *t = tp_peek(p, 0);
        static const struct {
            const char *s;
            op_t op;
        } cmp[] = {{"==", OP_EQ}, {"!=", OP_NE}, {"<", OP_LT}, {"<=", OP_LE}, {">", OP_GT}, {">=", OP_GE}};
        int ci = -1;
        if (t && t->type == ET_OP)
            for (int k = 0; k < 6; k++)
                if (!strcmp(t->value, cmp[k].s)) ci = k;
        if (ci >= 0) {
            p->pos++;
            l = mkbin(p, cmp[ci].op, l, tp_concat(p));
        } else if (eat_name(p, "in")) {
            l = mkbin(p, OP_IN, l, tp_concat(p));
        } else if (tp_is(p, ET_NAME, "not", 0) && tp_is(p, ET_NAME, "in", 1)) {
            p->pos += 2;
            expr_t *in = mkbin(p, OP_IN, l, tp_concat(p));
            expr_t *n = mk(p, E_NOT, l->at);
            n->a = in;
            l = n;
        } else if (eat_name(p, "is")) {
            bool neg = eat_name(p, "not");
            if (!eat_name(p, "defined")) tp_fail(p, "Only the `defined` test is supported");
            expr_t *d = mk(p, E_DEFINED, l->at);
            d->a = l;
            d->negated = neg;
            l = d;
        } else return l;
    }
}

static expr_t *tp_not(tp_t *p) {
    etok_t *t = tp_peek(p, 0);
    size_t at = t ? t->at : p->base;
    if (eat_name(p, "not")) {
        tp_enter(p);
        expr_t *e = mk(p, E_NOT, at);
        e->a = tp_not(p);
        p->depth--;
        return e;
    }
    return tp_compare(p);
}

static expr_t *tp_unary(tp_t *p);
static expr_t *tp_additive(tp_t *p) {
    expr_t *l = tp_unary(p);
    for (;;) {
        if (eat_op(p, "+")) l = mkbin(p, OP_ADD, l, tp_unary(p));
        else if (eat_op(p, "-")) l = mkbin(p, OP_SUB, l, tp_unary(p));
        else return l;
    }
}
static expr_t *tp_concat(tp_t *p) {
    expr_t *l = tp_additive(p);
    while (eat_op(p, "~")) l = mkbin(p, OP_CAT, l, tp_additive(p));
    return l;
}

static expr_t *tp_postfix(tp_t *p);
static expr_t *tp_unary(tp_t *p) {
    etok_t *t = tp_peek(p, 0);
    size_t at = t ? t->at : p->base;
    if (eat_op(p, "-")) {
        tp_enter(p);
        expr_t *e = mk(p, E_NEG, at);
        e->a = tp_unary(p);
        p->depth--;
        return e;
    }
    return tp_postfix(p);
}

static void tp_args(tp_t *p, exprs_t *args) {
    if (!eat_op(p, "(")) return;
    while (!eat_op(p, ")")) {
        if (args->n > 0) expect_op(p, ",");
        expr_t *e = tp_expression(p);
        avec_push(p->rt, args, e);
    }
}

static expr_t *tp_primary(tp_t *p);
static expr_t *tp_postfix(tp_t *p) {
    expr_t *v = tp_primary(p);
    for (;;) {
        if (eat_op(p, ".")) {
            expr_t *e = mk(p, E_ATTR, v->at);
            e->a = v;
            e->name = tp_name(p);
            v = e;
        } else if (eat_op(p, "[")) {
            expr_t *e = mk(p, E_INDEX, v->at);
            e->a = v;
            e->b = tp_expression(p);
            v = e;
            expect_op(p, "]");
        } else if (eat_op(p, "|")) {
            expr_t *e = mk(p, E_FILTER, v->at);
            e->a = v;
            e->name = tp_name(p);
            tp_args(p, &e->items);
            v = e;
        } else return v;
    }
}

static expr_t *tp_primary(tp_t *p) {
    etok_t *t = tp_peek(p, 0);
    if (!t) tp_fail(p, legacy_tag(p->src + p->base) ? LEGACY_HINT : "Expected an expression");
    size_t at = t->at;
    p->pos++;
    expr_t *e;
    switch (t->type) {
    case ET_NUM:
        e = mk(p, E_LIT, at);
        e->lit = keep(p->rt, json_num(strtod(t->value, NULL)));
        return e;
    case ET_STR: {
        sb_t b = SB_INIT;
        size_t n = strlen(t->value);
        for (size_t i = 1; i + 1 < n; i++) {
            if (t->value[i] == '\\' && i + 2 < n) {
                char c = t->value[++i];
                sb_putc(&b, c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c);
            } else sb_putc(&b, t->value[i]);
        }
        e = mk(p, E_LIT, at);
        e->lit = keep(p->rt, json_strn(b.s ? b.s : "", b.len));
        sb_free(&b);
        return e;
    }
    case ET_NAME:
        if (!strcmp(t->value, "true") || !strcmp(t->value, "false")) {
            e = mk(p, E_LIT, at);
            e->lit = !strcmp(t->value, "true") ? &J_TRUE : &J_FALSE;
            return e;
        }
        if (!strcmp(t->value, "none")) {
            e = mk(p, E_LIT, at);
            e->lit = &J_NULL;
            return e;
        }
        if (is_keyword(t->value)) {
            char *m = xasprintf("Unexpected `%s`", t->value);
            char *a = astrdup(p->rt, m);
            free(m);
            tp_fail_at(p, a, at);
        }
        e = mk(p, E_NAME, at);
        e->name = t->value;
        return e;
    case ET_OP:
        break;
    }
    if (!strcmp(t->value, "(")) {
        tp_enter(p);
        e = tp_expression(p);
        expect_op(p, ")");
        p->depth--;
        return e;
    }
    if (!strcmp(t->value, "[")) {
        tp_enter(p);
        e = mk(p, E_LIST, at);
        while (!eat_op(p, "]")) {
            if (e->items.n > 0) expect_op(p, ",");
            expr_t *x = tp_expression(p);
            avec_push(p->rt, &e->items, x);
        }
        p->depth--;
        return e;
    }
    if (!strcmp(t->value, "{")) {
        tp_enter(p);
        e = mk(p, E_DICT, at);
        while (!eat_op(p, "}")) {
            if (e->items.n > 0) expect_op(p, ",");
            expr_t *k = tp_expression(p);
            expect_op(p, ":");
            expr_t *v = tp_expression(p);
            avec_push(p->rt, &e->items, k);
            avec_push(p->rt, &e->items, v);
        }
        p->depth--;
        return e;
    }
    char *m = xasprintf("Unexpected `%s`", t->value);
    char *a = astrdup(p->rt, m);
    free(m);
    tp_fail_at(p, a, at);
}

/* ================================================================ statement parser */

/* /\{%.*?%\}|\{#.*?#\}/g removed, then NON_BLANK (`.` never crosses a line terminator) */
static bool tagless_nonblank(const char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        if (s[i] == '{' && i + 1 < n && (s[i + 1] == '%' || s[i + 1] == '#')) {
            char c = s[i + 1];
            size_t k = i + 2;
            bool found = false;
            for (; k < n; k++) {
                if (s[k] == '\r') break;
                if (s[k] == c && k + 1 < n && s[k + 1] == '}') {
                    found = true;
                    break;
                }
            }
            if (found) {
                i = k + 2;
                continue;
            }
        }
        size_t w = ws_at(s + i, n - i);
        if (!w) return true;
        i += w;
    }
    return false;
}

/* standaloneIndent: leading [ \t]* of the tag's line when nothing else on it renders text; NULL when inline */
static const char *standalone_indent(rt_t *rt, const char *src, size_t open, size_t end) {
    size_t ls = open;
    while (ls > 0 && src[ls - 1] != '\n') ls--;
    const char *nl = strchr(src + end, '\n');
    size_t le = nl ? (size_t)(nl - src) : strlen(src);
    if (tagless_nonblank(src + ls, open - ls) || tagless_nonblank(src + end, le > end ? le - end : 0)) return NULL;
    size_t k = ls;
    while (k < open && (src[k] == ' ' || src[k] == '\t')) k++;
    return astrndup(rt, src + ls, k - ls);
}

static node_t *first_noncomment(nodes_t *b, bool last) {
    if (!b->n) return NULL;
    if (last) {
        for (size_t i = b->n; i-- > 0;)
            if (b->v[i]->t != N_COMMENT) return b->v[i];
    } else {
        for (size_t i = 0; i < b->n; i++)
            if (b->v[i]->t != N_COMMENT) return b->v[i];
    }
    return NULL;
}

static void trim_loop_start(node_t *n) {
    if (!n->opening_edge) return;
    node_t *f = first_noncomment(&n->body, false);
    if (!f || f->t != N_TEXT) return;
    const char *s = f->text;
    size_t k = 0;
    while (s[k] == ' ' || s[k] == '\t') k++;
    if (s[k] == '\r' && s[k + 1] == '\n') f->text = s + k + 2;
    else if (s[k] == '\n') f->text = s + k + 1;
}

static void trim_loop_end(rt_t *rt, node_t *n, const char *src, size_t open, size_t end) {
    if (!standalone_indent(rt, src, open, end)) return;
    node_t *l = first_noncomment(&n->body, true);
    if (!l || l->t != N_TEXT) return;
    /* /\r?\n[ \t]*$/ */
    size_t len = strlen(l->text), k = len;
    while (k > 0 && (l->text[k - 1] == ' ' || l->text[k - 1] == '\t')) k--;
    if (k > 0 && l->text[k - 1] == '\n') {
        k--;
        if (k > 0 && l->text[k - 1] == '\r') k--;
        n->closing_edge = true;
        l->text = astrndup(rt, l->text, k);
    } else {
        n->closing_edge = false;
    }
}

typedef enum { T_IF, T_FOR, T_SET, T_FILTER, T_BLOCK } otag_t;
static const char *const OTAG_NAMES[] = {"if", "for", "set", "filter", "block"};
typedef struct {
    otag_t tag;
    node_t *node;
    nodes_t *parent;
    size_t at;
} open_t;

typedef AVEC(const char *) names_t;
typedef struct {
    nodes_t root;
    names_t blocks; /* names of every block / slot */
} tpl_t;

static bool names_has(const names_t *n, const char *s) {
    for (size_t i = 0; i < n->n; i++)
        if (!strcmp(n->v[i], s)) return true;
    return false;
}

static node_t *mknode(rt_t *rt, nkind_t t) {
    node_t *n = amalloc(rt, sizeof *n);
    memset(n, 0, sizeof *n);
    n->t = t;
    return n;
}

#define PARSE_MAX_NESTING 200

static void parse(rt_t *rt, const char *src, tpl_t *out) {
    lexer_t lx = {.rt = rt, .src = src, .len = strlen(src)};
    lex(&lx);
    memset(&out->root, 0, sizeof out->root);
    AVEC(open_t) stack = {0};
    nodes_t *target = &out->root;
    for (size_t ti = 0; ti < lx.toks.n; ti++) {
        token_t *tk = &lx.toks.v[ti];
        if (tk->kind == TK_TEXT) {
            node_t *n = mknode(rt, N_TEXT);
            n->text = tk->value;
            avec_push(rt, target, n);
            continue;
        }
        if (tk->kind == TK_COMMENT) {
            node_t *n = mknode(rt, N_COMMENT);
            avec_push(rt, target, n);
            continue;
        }
        tp_t p;
        tp_init(&p, rt, src, tk->code, tk->at);
        if (tk->kind == TK_OUTPUT) {
            node_t *n = mknode(rt, N_OUTPUT);
            n->expr = tp_expression(&p);
            tp_end(&p);
            n->indent = standalone_indent(rt, src, tk->open, tk->end);
            size_t cl = strlen(tk->code), a = trim_start_len(tk->code, cl);
            n->code = astrndup(rt, tk->code + a, trim_end_len(tk->code + a, cl - a));
            n->at = tk->at;
            avec_push(rt, target, n);
            continue;
        }
        size_t at = tk->at;
        node_t *top = stack.n ? stack.v[stack.n - 1].node : NULL;
#define OPEN(TAG, NODE, BODY)                                                                  \
    do {                                                                                       \
        if (stack.n >= PARSE_MAX_NESTING) tp_fail_at(&p, "Template nested too deeply", at);   \
        avec_push(rt, target, (NODE));                                                         \
        open_t o_ = {(TAG), (NODE), target, at};                                               \
        avec_push(rt, &stack, o_);                                                             \
        target = (BODY);                                                                       \
    } while (0)
#define CLOSE(TAG)                                                                             \
    do {                                                                                       \
        if (!stack.n || stack.v[stack.n - 1].tag != (TAG)) {                                   \
            char *m_ = xasprintf("Unexpected `end%s`", OTAG_NAMES[(TAG)]);                     \
            char *a_ = astrdup(rt, m_);                                                        \
            free(m_);                                                                          \
            fail_tpl(rt, src, at, a_);                                                         \
        }                                                                                      \
        target = stack.v[--stack.n].parent;                                                    \
    } while (0)
        if (eat_name(&p, "if")) {
            node_t *n = mknode(rt, N_IF);
            branch_t *b = amalloc(rt, sizeof *b);
            memset(b, 0, sizeof *b);
            b->test = tp_expression(&p);
            avec_push(rt, &n->branches, b);
            OPEN(T_IF, n, &b->body);
        } else if (eat_name(&p, "elif")) {
            if (!top || top->t != N_IF || target == &top->otherwise) tp_fail_at(&p, "`elif` outside `if`", at);
            branch_t *b = amalloc(rt, sizeof *b);
            memset(b, 0, sizeof *b);
            b->test = tp_expression(&p);
            avec_push(rt, &top->branches, b);
            target = &b->body;
        } else if (eat_name(&p, "else")) {
            if (!top || (top->t != N_IF && top->t != N_FOR) || target == &top->otherwise)
                tp_fail_at(&p, "`else` outside `if` or `for`", at);
            if (top->t == N_FOR && top->sep) trim_loop_end(rt, top, src, tk->open, tk->end);
            target = &top->otherwise;
        } else if (eat_name(&p, "for")) {
            node_t *n = mknode(rt, N_FOR);
            n->targets[0] = tp_name(&p);
            n->ntargets = 1;
            if (eat_op(&p, ",")) n->targets[n->ntargets++] = tp_name(&p);
            if (!eat_name(&p, "in")) tp_fail(&p, "Expected `in`");
            n->iterable = tp_coalesce(&p);
            if (eat_name(&p, "if")) n->filter = tp_expression(&p);
            if (eat_name(&p, "sep")) n->sep = tp_expression(&p);
            n->at = at;
            n->opening_edge = n->sep && standalone_indent(rt, src, tk->open, tk->end);
            OPEN(T_FOR, n, &n->body);
        } else if (eat_name(&p, "set")) {
            node_t *n = mknode(rt, N_SET);
            n->name = tp_name(&p);
            if (eat_op(&p, "=")) {
                n->expr = tp_expression(&p);
                avec_push(rt, target, n);
            } else {
                OPEN(T_SET, n, &n->body);
            }
        } else if (eat_name(&p, "filter")) {
            node_t *n = mknode(rt, N_FILTER);
            n->name = tp_name(&p);
            tp_args(&p, &n->args);
            n->at = at;
            OPEN(T_FILTER, n, &n->body);
        } else if (eat_name(&p, "block")) {
            node_t *n = mknode(rt, N_BLOCK);
            n->name = tp_name(&p);
            avec_push(rt, &out->blocks, n->name);
            OPEN(T_BLOCK, n, &n->body);
        } else if (eat_name(&p, "slot")) {
            node_t *n = mknode(rt, N_BLOCK);
            n->name = tp_name(&p);
            avec_push(rt, &out->blocks, n->name);
            avec_push(rt, target, n);
        } else if (eat_name(&p, "endif")) {
            CLOSE(T_IF);
        } else if (eat_name(&p, "endfor")) {
            if (top && top->t == N_FOR && top->sep) {
                if (target == &top->body) trim_loop_end(rt, top, src, tk->open, tk->end);
                trim_loop_start(top);
            }
            CLOSE(T_FOR);
        } else if (eat_name(&p, "endset")) {
            CLOSE(T_SET);
        } else if (eat_name(&p, "endfilter")) {
            CLOSE(T_FILTER);
        } else if (eat_name(&p, "endblock")) {
            CLOSE(T_BLOCK);
            if (!tp_done(&p)) tp_name(&p);
        } else {
            size_t cl = strlen(tk->code), a = trim_start_len(tk->code, cl);
            char *m = xasprintf("Unknown tag `{%% %.*s %%}`", (int)trim_end_len(tk->code + a, cl - a), tk->code + a);
            char *am = astrdup(rt, m);
            free(m);
            tp_fail_at(&p, am, at);
        }
        tp_end(&p);
#undef OPEN
#undef CLOSE
    }
    if (stack.n) {
        open_t *u = &stack.v[stack.n - 1];
        char *m = xasprintf("Unclosed `{%% %s %%}`", OTAG_NAMES[u->tag]);
        char *a = astrdup(rt, m);
        free(m);
        fail_tpl(rt, src, u->at, a);
    }
}

/* ================================================================ markdown helpers */

/* fenceMarker: marker length of a fence opener (open NULL) or of a closer matching `open`; 0 if none */
static size_t fence_marker(const char *line, const char *open, size_t *mstart) {
    size_t i = 0;
    while (line[i] == ' ' || line[i] == '\t') i++;
    char c = line[i];
    if (c != '`' && c != '~') return 0;
    size_t m = i;
    while (line[m] == c) m++;
    size_t mlen = m - i;
    if (mlen < 3) return 0;
    const char *suffix = line + m;
    for (const char *s = suffix; *s; s++) /* `.` stops at a line terminator */
        if (*s == '\r' || *s == '\n' || (!strncmp(s, "\xE2\x80\xA8", 3) || !strncmp(s, "\xE2\x80\xA9", 3))) return 0;
    if (mstart) *mstart = i;
    if (open) {
        size_t ol = strlen(open);
        return c == open[0] && mlen >= ol && !has_nonblank(suffix, strlen(suffix)) ? mlen : 0;
    }
    return c == '`' && strchr(suffix, '`') ? 0 : mlen;
}

/* MARKDOWN_HEADING = /^ {0,3}(#{1,6})(?:[ \t]|$)/: the level, 0 if none */
static int heading_level(const char *line) {
    size_t i = 0;
    while (i < 3 && line[i] == ' ') i++;
    size_t h = 0;
    while (line[i + h] == '#') h++;
    if (h < 1 || h > 6) return 0;
    char n = line[i + h];
    return n == ' ' || n == '\t' || n == 0 ? (int)h : 0;
}

/* CLOSING_TAG_LINE = /^\s*<\/[a-z_-]+>$/ */
static bool closing_tag_line(const char *line) {
    size_t n = strlen(line), i = trim_start_len(line, n);
    if (n - i < 4 || line[i] != '<' || line[i + 1] != '/' || line[n - 1] != '>') return false;
    for (size_t k = i + 2; k < n - 1; k++)
        if (!((line[k] >= 'a' && line[k] <= 'z') || line[k] == '_' || line[k] == '-')) return false;
    return true;
}

static bool starts_asterism(const char *line) { return !strncmp(line, "\xE2\x81\x82 ", 4); } /* "⁂ " */

/* ================================================================ writer (layout rules) */

typedef struct {
    size_t line;
    int level;
} heading_t;

struct layout {
    char **lines;
    size_t n;
    heading_t *headings;
    size_t nh;
};

typedef struct {
    rt_t *rt;
    AVEC(char *) lines;
    AVEC(heading_t) headings;
    int heading;
    bool has_empty;
    heading_t empty;
    AVEC(size_t) omitted;
    AVEC(size_t) seps;
    abuf_t line;
    bool text, literal_first;
    size_t value_end;
    bool value_ends_line, statement, output, pending_blank;
    const char *fence;
    bool placed;
} writer_t;

static void w_init(writer_t *w, rt_t *rt) {
    memset(w, 0, sizeof *w);
    w->rt = rt;
}

static bool w_sep_has(writer_t *w, long i) {
    if (i < 0) return false;
    size_t lo = 0, hi = w->seps.n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (w->seps.v[mid] == (size_t)i) return true;
        if (w->seps.v[mid] < (size_t)i) lo = mid + 1;
        else hi = mid;
    }
    return false;
}

static void w_push(writer_t *w, char *line) { avec_push(w->rt, &w->lines, line); }

static void w_statement(writer_t *w) { w->statement = true; }
static void w_output(writer_t *w) { w->output = true; }
static bool w_at_line_start(writer_t *w) { return !w->text; }

static void w_append(writer_t *w, const char *s, size_t n, bool literal) {
    w->placed = false;
    w->value_ends_line = false;
    if (!w->text && has_nonblank(s, n)) {
        w->text = true;
        w->literal_first = literal;
    }
    ab_append(w->rt, &w->line, s, n);
    if (!literal) w->value_end = w->line.len;
}

static void w_reset(writer_t *w) {
    w->line.len = 0;
    if (w->line.s) w->line.s[0] = 0;
    w->text = false;
    w->literal_first = false;
    w->value_end = 0;
    w->statement = false;
    w->output = false;
}

static void w_separate(writer_t *w) {
    avec_push(w->rt, &w->seps, w->lines.n);
    w_push(w, astrdup(w->rt, ""));
}

static void w_end_line(writer_t *w) {
    rt_t *rt = w->rt;
    const char *raw = ab_str(&w->line);
    size_t L = w->line.len, ve = w->value_end;
    char *line = L > ve ? astrndup(rt, raw, ve + trim_end_len(raw + ve, L - ve)) : astrndup(rt, raw, L);
    if (w->fence) {
        if (w->text || w->output || !w->statement) {
            w_push(w, astrndup(rt, raw, L));
            if (w->literal_first && fence_marker(line, w->fence, NULL)) w->fence = NULL;
        }
    } else if (!w->text && ve == 0) {
        if (w->output && w->headings.n && w->headings.v[w->headings.n - 1].line + 1 == w->lines.n) {
            w->has_empty = true;
            w->empty = w->headings.v[w->headings.n - 1];
        }
        if (!w->statement && !w->output) w->pending_blank = true;
    } else {
        bool closing = w->literal_first && closing_tag_line(line);
        int hl = w->literal_first ? heading_level(line) : 0;
        bool boundary = closing || (w->literal_first && starts_asterism(line));
        if (w->has_empty && (boundary || (hl && hl <= w->empty.level))) avec_push(rt, &w->omitted, w->empty.line);
        w->has_empty = false;
        if (w->pending_blank && !closing && w->lines.n > 0) w_separate(w);
        w->pending_blank = false;
        if (w->literal_first) {
            if (hl) {
                w->heading = hl;
                heading_t h = {w->lines.n, hl};
                avec_push(rt, &w->headings, h);
            } else if (starts_asterism(line)) w->heading = 0;
            size_t ms = 0, ml = fence_marker(line, NULL, &ms);
            w->fence = ml ? astrndup(rt, line + ms, ml) : NULL;
        }
        w_push(w, line);
    }
    w_reset(w);
}

static void w_end_value_line(writer_t *w) {
    w->has_empty = false;
    if (w->pending_blank && w->lines.n > 0) w_separate(w);
    w->pending_blank = false;
    w_push(w, astrndup(w->rt, ab_str(&w->line), w->line.len));
    w_reset(w);
    w->value_ends_line = true;
}

static void w_text(writer_t *w, const char *text, size_t n) {
    if (!n) return;
    w->placed = false;
    size_t start = 0;
    for (;;) {
        const char *nl = memchr(text + start, '\n', n - start);
        if (!nl) {
            if (start < n) w_append(w, text + start, n - start, true);
            return;
        }
        size_t at = (size_t)(nl - text);
        if (at > start) w_append(w, text + start, at - start, true);
        w_end_line(w);
        start = at + 1;
    }
}

static void w_value(writer_t *w, const char *v, size_t n) {
    w->placed = false;
    size_t start = 0;
    for (;;) {
        const char *nl = memchr(v + start, '\n', n - start);
        if (!nl) {
            if (start < n) w_append(w, v + start, n - start, false);
            return;
        }
        size_t at = (size_t)(nl - v);
        if (at > start) w_append(w, v + start, at - start, false);
        w_end_value_line(w);
        start = at + 1;
    }
}

/* a placed block already ended its last line; its first separator newline joins the next line */
static void w_separator(writer_t *w, const char *v, size_t n) {
    if (w->placed) {
        w->placed = false;
        w->pending_blank = false;
        if (n && v[0] == '\n') {
            v++;
            n--;
        } else if (n && w->lines.n) {
            const char *nl = memchr(v, '\n', n);
            size_t pl = nl ? (size_t)(nl - v) : n;
            char *last = w->lines.v[w->lines.n - 1];
            w->lines.v[w->lines.n - 1] = acat(w->rt, last, strlen(last), v, pl);
            if (nl) {
                v = nl + 1;
                n -= pl + 1;
            } else n = 0;
        }
    } else if (n && v[0] == '\n' && (w->text || w->value_end > 0)) {
        /* the separator closes this authored line; still recognize a heading or fence */
        w_end_line(w);
        w->value_ends_line = true;
        v++;
        n--;
    }
    w_value(w, v, n);
}

/* a value whose tag stands alone on its line: blank edge lines dropped, later lines get the tag's indent */
static void w_block(writer_t *w, const char *v, size_t n, const char *indent) {
    AVEC(size_t) st = {0}, ln = {0};
    size_t s = 0;
    for (;;) {
        const char *nl = memchr(v + s, '\n', n - s);
        size_t e = nl ? (size_t)(nl - v) : n;
        avec_push(w->rt, &st, s);
        avec_push(w->rt, &ln, e - s);
        if (!nl) break;
        s = e + 1;
    }
    long first = 0, last = (long)st.n - 1;
    while (first <= last && !has_nonblank(v + st.v[first], ln.v[first])) first++;
    while (last >= first && !has_nonblank(v + st.v[last], ln.v[last])) last--;
    for (long i = first; i <= last; i++) {
        if (i > first) {
            w_end_value_line(w);
            if (*indent && ln.v[i]) w_append(w, indent, strlen(indent), true);
        }
        if (ln.v[i]) w_append(w, v + st.v[i], ln.v[i], false);
    }
}

static void w_end_block(writer_t *w) {
    if (!w_at_line_start(w)) w_end_line(w);
    if (w->lines.n) w->pending_blank = true;
}

static void w_place(writer_t *w, const layout_t *lay, int level) {
    if (!lay->n) return;
    w->has_empty = false;
    if (w->pending_blank && w->lines.n) w_separate(w);
    w->pending_blank = false;
    size_t start = w->lines.n;
    int top = 7, bottom = 0;
    for (size_t i = 0; i < lay->nh; i++) {
        if (lay->headings[i].level < top) top = lay->headings[i].level;
        if (lay->headings[i].level > bottom) bottom = lay->headings[i].level;
    }
    /* preserve relative depth; when nesting would exceed H6, move the whole fragment up */
    int target = level ? level : (w->heading > 0 ? w->heading + 1 : top);
    int delta = target - top < 6 - bottom ? target - top : 6 - bottom;
    size_t next = 0;
    for (size_t i = 0; i < lay->n; i++) {
        char *line = lay->lines[i];
        if (next < lay->nh && lay->headings[next].line == i) {
            const heading_t *h = &lay->headings[next];
            int placed = h->level + delta;
            if (delta) {
                const char *hash = strchr(line, '#');
                size_t ind = hash ? (size_t)(hash - line) : 0;
                abuf_t b = {0};
                ab_append(w->rt, &b, line, ind);
                for (int k = 0; k < placed; k++) ab_append(w->rt, &b, "#", 1);
                ab_puts(w->rt, &b, line + ind + h->level);
                line = b.s;
            }
            heading_t nh = {start + i, placed};
            avec_push(w->rt, &w->headings, nh);
            next++;
        }
        w_push(w, line);
    }
    w->pending_blank = true;
    w->value_ends_line = false;
    w->placed = true;
}

static void w_place_text(writer_t *w, const char *text) {
    if (!*text) return;
    w->has_empty = false;
    if (w->pending_blank && w->lines.n) w_separate(w);
    w->pending_blank = false;
    for (const char *s = text;;) {
        const char *nl = strchr(s, '\n');
        w_push(w, astrndup(w->rt, s, nl ? (size_t)(nl - s) : strlen(s)));
        if (!nl) break;
        s = nl + 1;
    }
    w->pending_blank = true;
    w->value_ends_line = false;
    w->placed = true;
}

static layout_t w_finish(writer_t *w) {
    rt_t *rt = w->rt;
    if (w->text || w->value_end > 0 || w->output) w_end_line(w);
    if (w->value_ends_line) w_push(w, astrdup(rt, ""));
    if (w->has_empty) avec_push(rt, &w->omitted, w->empty.line);
    layout_t out = {w->lines.v, w->lines.n, w->headings.v, w->headings.n};
    if (!w->omitted.n) return out;
    AVEC(char *) lines = {0};
    size_t *off = amalloc(rt, (w->lines.n + 1) * sizeof *off);
    size_t next = 0;
    long last_inc = -1;
    for (size_t i = 0; i < w->lines.n; i++) {
        off[i] = lines.n;
        if (next < w->omitted.n && w->omitted.v[next] == i) {
            next++;
            continue;
        }
        if (w_sep_has(w, (long)i) && (last_inc < 0 || w_sep_has(w, last_inc))) continue;
        avec_push(rt, &lines, w->lines.v[i]);
        last_inc = (long)i;
    }
    if (w_sep_has(w, last_inc)) {
        lines.n--;
        for (size_t i = (size_t)last_inc + 1; i < w->lines.n; i++) off[i] = lines.n;
    }
    off[w->lines.n] = lines.n;
    AVEC(heading_t) hs = {0};
    for (size_t i = 0; i < w->headings.n; i++) {
        bool om = false;
        for (size_t k = 0; k < w->omitted.n; k++)
            if (w->omitted.v[k] == w->headings.v[i].line) om = true;
        if (om) continue;
        heading_t h = {off[w->headings.v[i].line], w->headings.v[i].level};
        avec_push(rt, &hs, h);
    }
    out.lines = lines.v;
    out.n = lines.n;
    out.headings = hs.v;
    out.nh = hs.n;
    return out;
}

static char *layout_join(rt_t *rt, const layout_t *l) {
    abuf_t b = {0};
    ab_append(rt, &b, "", 0);
    for (size_t i = 0; i < l->n; i++) {
        if (i) ab_append(rt, &b, "\n", 1);
        ab_puts(rt, &b, l->lines[i]);
    }
    return b.s;
}

/* ================================================================ slots and fragments */

struct frag {
    const char *src;
    const json_t *ctx;
    const tpl_opts_t *opts;
};

typedef struct {
    bool is_frag;
    const char *text;
    frag_t frag;
    int level;
} part_t;

typedef VEC(part_t) parts_t;
typedef struct {
    char *name;
    parts_t before, after, replacement;
    bool replaced;
} slot_t;
typedef VEC(slot_t) slots_t;

/* ================================================================ renderer */

typedef struct {
    const char *name;
    val_t v;
} var_t;

typedef struct scope {
    struct scope *parent;
    AVEC(var_t) vars;
    const json_t *params; /* root params object */
} scope_t;

typedef struct {
    rt_t *rt;
    const char *src;
    bool lenient;
    const slots_t *slots;
    const tpl_opts_t *opts;
    int depth;
} rx_t;

static val_t scope_get(scope_t *s, const char *name) {
    for (; s; s = s->parent) {
        for (size_t i = s->vars.n; i-- > 0;)
            if (!strcmp(s->vars.v[i].name, name)) return s->vars.v[i].v;
        if (s->params && json_is_obj(s->params)) {
            const json_t *o = s->params;
            for (size_t i = 0; i < o->u.obj.n; i++)
                if (!strcmp(o->u.obj.keys[i], name)) return vj(o->u.obj.vals[i]);
        }
    }
    return VUNDEF;
}

static void scope_set(rt_t *rt, scope_t *s, const char *name, val_t v) {
    for (size_t i = 0; i < s->vars.n; i++)
        if (!strcmp(s->vars.v[i].name, name)) {
            s->vars.v[i].v = v;
            return;
        }
    var_t x = {name, v};
    avec_push(rt, &s->vars, x);
}

/* member(): own data fields of objects only */
static val_t member(val_t parent, const char *key) {
    if (parent.k != V_JSON || parent.j->type != JSON_OBJECT) return VUNDEF;
    if (!strcmp(key, "__proto__") || !strcmp(key, "prototype") || !strcmp(key, "constructor")) return VUNDEF;
    const json_t *o = parent.j;
    for (size_t i = o->u.obj.n; i-- > 0;)
        if (!strcmp(o->u.obj.keys[i], key)) return vj(o->u.obj.vals[i]);
    return VUNDEF;
}

static bool contains(val_t c, val_t item) {
    if (v_is(c, JSON_ARRAY)) {
        for (size_t i = 0; i < c.j->u.arr.n; i++)
            if (strict_eq(vj(c.j->u.arr.items[i]), item, true)) return true;
        return false;
    }
    if (v_is(c, JSON_STRING)) {
        if (!v_is(item, JSON_STRING)) return false;
        if (!item.j->u.str.len) return true;
        if (item.j->u.str.len > c.j->u.str.len) return false;
        for (size_t i = 0; i + item.j->u.str.len <= c.j->u.str.len; i++)
            if (!memcmp(c.j->u.str.s + i, item.j->u.str.s, item.j->u.str.len)) return true;
        return false;
    }
    if (v_is(c, JSON_OBJECT)) return v_is(item, JSON_STRING) && member(c, item.j->u.str.s).k != V_UNDEF;
    return false;
}

static json_t *to_json(val_t v) {
    if (v.k == V_JSON || v.k == V_VERB) return json_clone(v.j);
    return json_null();
}

static val_t eval(rx_t *x, const expr_t *e, scope_t *sc);
static val_t apply_filter(rx_t *x, const char *name, val_t input, val_t *args, size_t nargs, size_t at);

static NORETURN void fail_x(rx_t *x, size_t at, const char *msg) { fail_tpl(x->rt, x->src, at, msg); }

static double number(rx_t *x, val_t v, const expr_t *e) {
    if (v_is(v, JSON_NUMBER)) return v_num(v);
    char *m = xasprintf("Expected a number, got %s", describe(v));
    char *a = astrdup(x->rt, m);
    free(m);
    fail_x(x, e->at, a);
}

/* stringify(): text of a value being output or concatenated */
static void stringify(rx_t *x, abuf_t *b, val_t v, size_t at, const char *code) {
    if (v_is(v, JSON_STRING)) {
        ab_append(x->rt, b, v.j->u.str.s, v.j->u.str.len);
        return;
    }
    if (v_is(v, JSON_NUMBER) || v_is(v, JSON_BOOL)) {
        char *s = js_string_dup(v);
        ab_puts(x->rt, b, s);
        free(s);
        return;
    }
    char *subject = code ? xasprintf("`{{ %s }}`", code) : xstrdup("Value");
    char *m;
    if (v_nullish(v)) {
        if (x->lenient) {
            free(subject);
            return;
        }
        m = xasprintf("%s is %s", subject, v.k == V_UNDEF ? "undefined" : "null");
    } else {
        m = xasprintf("%s is %s; output it through a filter such as `join` or `tojson`", subject, describe(v));
    }
    free(subject);
    char *a = astrdup(x->rt, m);
    free(m);
    fail_x(x, at, a);
}

static val_t binary(rx_t *x, const expr_t *e, scope_t *sc) {
    val_t l = eval(x, e->a, sc);
    if (e->op == OP_AND) return truthy(l) ? eval(x, e->b, sc) : l;
    if (e->op == OP_OR) return truthy(l) ? l : eval(x, e->b, sc);
    if (e->op == OP_COAL) return v_nullish(l) ? eval(x, e->b, sc) : l;
    val_t r = eval(x, e->b, sc);
    switch (e->op) {
    case OP_EQ: return vbool(strict_eq(l, r, false));
    case OP_NE: return vbool(!strict_eq(l, r, false));
    case OP_IN: return vbool(contains(r, l));
    case OP_CAT: {
        abuf_t b = {0};
        ab_append(x->rt, &b, "", 0);
        stringify(x, &b, l, e->a->at, NULL);
        stringify(x, &b, r, e->b->at, NULL);
        return vstr(x->rt, b.s, b.len);
    }
    case OP_ADD:
        if (v_is(l, JSON_STRING) && v_is(r, JSON_STRING)) {
            char *s = acat(x->rt, l.j->u.str.s, l.j->u.str.len, r.j->u.str.s, r.j->u.str.len);
            return vstr(x->rt, s, l.j->u.str.len + r.j->u.str.len);
        }
        {
            double a = number(x, l, e->a);
            return vnum(x->rt, a + number(x, r, e->b));
        }
    case OP_SUB: {
        double a = number(x, l, e->a);
        return vnum(x->rt, a - number(x, r, e->b));
    }
    default: break;
    }
    int c;
    if (v_is(l, JSON_NUMBER) && v_is(r, JSON_NUMBER)) {
        double a = v_num(l), b = v_num(r);
        if (isnan(a) || isnan(b)) return vbool(false);
        c = a < b ? -1 : a > b ? 1 : 0;
    } else if (v_is(l, JSON_STRING) && v_is(r, JSON_STRING)) {
        size_t n = l.j->u.str.len < r.j->u.str.len ? l.j->u.str.len : r.j->u.str.len;
        c = memcmp(l.j->u.str.s, r.j->u.str.s, n);
        if (!c) c = l.j->u.str.len < r.j->u.str.len ? -1 : l.j->u.str.len > r.j->u.str.len ? 1 : 0;
    } else return vbool(false);
    switch (e->op) {
    case OP_LT: return vbool(c < 0);
    case OP_LE: return vbool(c <= 0);
    case OP_GT: return vbool(c > 0);
    default: return vbool(c >= 0);
    }
}

static val_t eval(rx_t *x, const expr_t *e, scope_t *sc) {
    switch (e->t) {
    case E_LIT: return vj(e->lit);
    case E_NAME: return scope_get(sc, e->name);
    case E_ATTR: {
        val_t o = eval(x, e->a, sc);
        if (!strcmp(e->name, "length") && (v_is(o, JSON_ARRAY) || v_is(o, JSON_STRING)))
            fail_x(x, e->at, "Use `| length` (or test the value itself) instead of `.length`");
        return member(o, e->name);
    }
    case E_INDEX: {
        val_t o = eval(x, e->a, sc);
        val_t k = eval(x, e->b, sc);
        if (v_is(o, JSON_ARRAY) || v_is(o, JSON_STRING)) {
            if (!v_is(k, JSON_NUMBER)) return VUNDEF;
            double d = v_num(k);
            if (d < 0 || d != floor(d) || d > 1e15) return VUNDEF;
            size_t i = (size_t)d;
            if (v_is(o, JSON_ARRAY)) return i < o.j->u.arr.n ? vj(o.j->u.arr.items[i]) : VUNDEF;
            const char *s = o.j->u.str.s;
            size_t n = o.j->u.str.len, u = 0;
            for (size_t p = 0; p < n;) {
                uint32_t cp;
                int cl = utf8_decode(s + p, n - p, &cp);
                if (u == i) return vstr(x->rt, s + p, (size_t)cl);
                u += cp > 0xFFFF ? 2 : 1;
                p += (size_t)cl;
            }
            return VUNDEF;
        }
        if (v_nullish(k)) return VUNDEF;
        char *ks = js_string_dup(k);
        val_t r = member(o, ks);
        free(ks);
        return r;
    }
    case E_NOT: return vbool(!truthy(eval(x, e->a, sc)));
    case E_NEG: return vnum(x->rt, -number(x, eval(x, e->a, sc), e));
    case E_COND:
        if (truthy(eval(x, e->a, sc))) return eval(x, e->b, sc);
        return e->c ? eval(x, e->c, sc) : vj(&J_EMPTY);
    case E_DEFINED: return vbool(!v_nullish(eval(x, e->a, sc)) != e->negated);
    case E_LIST: {
        json_t *a = json_arr();
        keep(x->rt, a);
        for (size_t i = 0; i < e->items.n; i++) json_push(a, to_json(eval(x, e->items.v[i], sc)));
        return vj(a);
    }
    case E_DICT: {
        json_t *o = json_obj();
        keep(x->rt, o);
        for (size_t i = 0; i + 1 < e->items.n; i += 2) {
            char *k = js_string_dup(eval(x, e->items.v[i], sc));
            val_t v = eval(x, e->items.v[i + 1], sc);
            if (v.k == V_UNDEF) json_del(o, k);
            else json_set(o, k, to_json(v));
            free(k);
        }
        return vj(o);
    }
    case E_FILTER: {
        val_t in = eval(x, e->a, sc);
        val_t *args = e->items.n ? amalloc(x->rt, e->items.n * sizeof *args) : NULL;
        for (size_t i = 0; i < e->items.n; i++) args[i] = eval(x, e->items.v[i], sc);
        return apply_filter(x, e->name, in, args, e->items.n, e->at);
    }
    case E_BIN: return binary(x, e, sc);
    }
    return VUNDEF;
}

/* ---------------- filters ---------------- */

static val_t arg(val_t *args, size_t n, size_t i) { return i < n ? args[i] : VUNDEF; }

/* markdownFenceFor: a backtick run that cannot appear in the payload */
static size_t fence_width(const char *s, size_t n) {
    size_t w = 3, run = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '`') {
            if (++run + 1 > w) w = run + 1;
        } else run = 0;
    }
    return w;
}

static bool re_class(const char *s, size_t n, const char *extra, bool upper, bool digits) {
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if ((c >= 'a' && c <= 'z') || (upper && c >= 'A' && c <= 'Z') || (digits && c >= '0' && c <= '9') ||
            strchr(extra, c))
            continue;
        return false;
    }
    return true;
}

/* filter body; returns NULL message on success, or the TypeError message */
static const char *filter_body(rx_t *x, const char *name, val_t in, val_t *args, size_t n, val_t *out, bool *found) {
    rt_t *rt = x->rt;
    *found = true;
    if (!strcmp(name, "join")) {
        if (!v_is(in, JSON_ARRAY)) return "join expects an array";
        val_t s = arg(args, n, 0);
        char *sep = s.k == V_UNDEF ? xstrdup(", ") : js_string_dup(s);
        sb_t b = SB_INIT;
        for (size_t i = 0; i < in.j->u.arr.n; i++) {
            if (i) sb_append(&b, sep);
            const json_t *it = in.j->u.arr.items[i];
            if (it->type != JSON_NULL) js_string_j(&b, it);
        }
        free(sep);
        *out = vstr_own(rt, sb_detach(&b));
        return NULL;
    }
    if (!strcmp(name, "length")) {
        if (v_nullish(in)) *out = vnum(rt, 0);
        else if (v_is(in, JSON_STRING)) *out = vnum(rt, (double)utf16_len(in.j->u.str.s, in.j->u.str.len));
        else if (v_is(in, JSON_ARRAY)) *out = vnum(rt, (double)in.j->u.arr.n);
        else return "length expects a string or collection";
        return NULL;
    }
    if (!strcmp(name, "default")) {
        *out = truthy(in) ? in : arg(args, n, 0);
        return NULL;
    }
    if (!strcmp(name, "tojson")) {
        if (in.k == V_UNDEF) return "tojson got undefined";
        if (in.k == V_JSON) *out = vstr_own(rt, json_dump_js(in.j));
        else if (in.k == V_VERB) {
            sb_t b = SB_INIT;
            sb_append(&b, "{\"text\":");
            json_js_quote_sb(&b, in.j->u.str.s, in.j->u.str.len);
            sb_putc(&b, '}');
            *out = vstr_own(rt, sb_detach(&b));
        } else *out = vstr(rt, "{}", 2);
        return NULL;
    }
    if (!strcmp(name, "plural")) {
        sb_t b = SB_INIT;
        js_string(&b, in);
        sb_putc(&b, ' ');
        bool one = v_is(in, JSON_NUMBER) && v_num(in) == 1;
        js_string(&b, arg(args, n, one ? 0 : 1));
        *out = vstr_own(rt, sb_detach(&b));
        return NULL;
    }
    if (!strcmp(name, "wrap")) {
        if (!truthy(in)) {
            *out = vj(&J_EMPTY);
            return NULL;
        }
        val_t p = arg(args, n, 0), s = arg(args, n, 1);
        sb_t b = SB_INIT;
        if (p.k != V_UNDEF) js_string(&b, p);
        js_string(&b, in);
        if (s.k != V_UNDEF) js_string(&b, s);
        *out = vstr_own(rt, sb_detach(&b));
        return NULL;
    }
    if (!strcmp(name, "trim")) {
        if (v_nullish(in)) {
            *out = vj(&J_EMPTY);
            return NULL;
        }
        char *s = js_string_dup(in);
        size_t l = strlen(s), a = trim_start_len(s, l);
        *out = vstr(rt, s + a, trim_end_len(s + a, l - a));
        free(s);
        return NULL;
    }
    if (!strcmp(name, "verbatim")) {
        if (!v_is(in, JSON_STRING)) return "verbatim expects text";
        out->k = V_VERB;
        out->j = in.j;
        out->f = NULL;
        return NULL;
    }
    if (!strcmp(name, "fence")) {
        val_t lang = arg(args, n, 0);
        const char *l = lang.k == V_UNDEF ? "" : v_is(lang, JSON_STRING) ? lang.j->u.str.s : NULL;
        if (!v_is(in, JSON_STRING) || !l || !re_class(l, strlen(l), "_+-", true, true))
            return "fence expects text and a language identifier";
        size_t w = fence_width(in.j->u.str.s, in.j->u.str.len);
        sb_t b = SB_INIT;
        for (size_t i = 0; i < w; i++) sb_putc(&b, '`');
        sb_append(&b, l);
        sb_putc(&b, '\n');
        sb_appendn(&b, in.j->u.str.s, in.j->u.str.len);
        sb_putc(&b, '\n');
        for (size_t i = 0; i < w; i++) sb_putc(&b, '`');
        *out = vstr_own(rt, sb_detach(&b));
        return NULL;
    }
    if (!strcmp(name, "tagged")) {
        val_t label = arg(args, n, 0), nonce = arg(args, n, 1);
        char *gen = NULL;
        if (nonce.k == V_UNDEF) { /* Bun.randomUUIDv7().slice(-12) */
            char *u = uuid_v7();
            size_t ul = strlen(u);
            gen = xstrdup(u + (ul > 12 ? ul - 12 : 0));
            free(u);
            nonce = vstr(rt, gen, strlen(gen));
            free(gen);
        }
        if (!v_is(in, JSON_STRING) || !v_is(label, JSON_STRING) || !v_is(nonce, JSON_STRING) ||
            !(label.j->u.str.len && label.j->u.str.s[0] >= 'a' && label.j->u.str.s[0] <= 'z' &&
              re_class(label.j->u.str.s, label.j->u.str.len, "-", false, true)) ||
            !(nonce.j->u.str.len && re_class(nonce.j->u.str.s, nonce.j->u.str.len, "-", false, true)))
            return "tagged expects text, a tag name and an optional nonce";
        sb_t tag = SB_INIT;
        sb_appendf(&tag, "%s-%s", label.j->u.str.s, nonce.j->u.str.s);
        for (;;) {
            char *close = xasprintf("</%s>", sb_cstr(&tag));
            bool hit = strstr(in.j->u.str.s, close) != NULL;
            free(close);
            if (!hit) break;
            sb_append(&tag, "-x");
        }
        char *r = xasprintf("<%s>\n%s\n</%s>", sb_cstr(&tag), in.j->u.str.s, sb_cstr(&tag));
        sb_free(&tag);
        *out = vstr_own(rt, r);
        return NULL;
    }
    if (!strcmp(name, "indent")) {
        val_t wv = arg(args, n, 0);
        double w = 2;
        if (wv.k != V_UNDEF) {
            if (v_is(wv, JSON_NUMBER)) w = v_num(wv);
            else if (v_is(wv, JSON_BOOL)) w = wv.j->u.b;
            else if (v_is(wv, JSON_NULL)) w = 0;
            else if (v_is(wv, JSON_STRING)) { /* Number(text) */
                const char *t = wv.j->u.str.s;
                size_t a = trim_start_len(t, wv.j->u.str.len), e = a + trim_end_len(t + a, wv.j->u.str.len - a);
                char *num = xstrndup(t + a, e - a), *end = NULL;
                w = !*num ? 0 : strtod(num, &end);
                if (*num && (*end || isalpha((unsigned char)num[*num == '-' || *num == '+'])))
                    w = !strcmp(num, "Infinity") || !strcmp(num, "+Infinity") ? INFINITY
                        : !strcmp(num, "-Infinity")                          ? -INFINITY
                                                                              : NAN;
                free(num);
            } else w = NAN;
        }
        if (isnan(w)) w = 0;
        if (w < 0 || isinf(w)) {
            sb_t m = SB_INIT;
            sb_append(&m, "Invalid count value: ");
            js_num_sb(&m, w);
            char *a = astrdup(rt, sb_cstr(&m));
            sb_free(&m);
            return a;
        }
        size_t pad = (size_t)w;
        if (pad > 1u << 20) return "Invalid string length";
        char *s = v_nullish(in) ? xstrdup("") : js_string_dup(in);
        sb_t b = SB_INIT;
        for (const char *p = s; *p; p++) {
            sb_putc(&b, *p);
            if (*p == '\n' && p[1] && p[1] != '\n')
                for (size_t k = 0; k < pad; k++) sb_putc(&b, ' ');
        }
        free(s);
        *out = vstr_own(rt, sb_detach(&b));
        return NULL;
    }
    if (!strcmp(name, "level")) {
        if (in.k != V_FRAG) return "level expects a fragment";
        return "heading level must be between 1 and 6";
    }
    if (!strcmp(name, "format")) {
        char *s = v_nullish(in) ? xstrdup("") : js_string_dup(in);
        *out = vstr_own(rt, prompt_format(s));
        free(s);
        return NULL;
    }
    *found = false;
    return NULL;
}

static val_t apply_filter(rx_t *x, const char *name, val_t input, val_t *args, size_t nargs, size_t at) {
    val_t out = VUNDEF;
    bool found;
    const char *err = filter_body(x, name, input, args, nargs, &out, &found);
    if (!found) {
        char *m = xasprintf("Unknown filter `%s`", name);
        char *a = astrdup(x->rt, m);
        free(m);
        fail_x(x, at, a);
    }
    if (err) {
        char *m = xasprintf("Filter `%s` failed: %s", name, err);
        char *a = astrdup(x->rt, m);
        free(m);
        fail_x(x, at, a);
    }
    return out;
}

/* ---------------- nodes ---------------- */

typedef struct {
    val_t item;
    bool pair; /* object entry */
    val_t k, v;
} item_t;
typedef AVEC(item_t) items_t;

static bool array_index_key(const char *k, double *out) {
    if (!*k || (k[0] == '0' && k[1])) return false;
    double d = 0;
    for (const char *p = k; *p; p++) {
        if (!isdigit((unsigned char)*p)) return false;
        d = d * 10 + (*p - '0');
    }
    if (d >= 4294967295.0) return false;
    *out = d;
    return true;
}

/* Object.entries/values order: integer-like keys ascending, then insertion order */
static void object_items(rx_t *x, const json_t *o, bool pairs, items_t *out) {
    size_t n = o->u.obj.n;
    size_t *idx = amalloc(x->rt, (n ? n : 1) * sizeof *idx);
    double *num = amalloc(x->rt, (n ? n : 1) * sizeof *num);
    size_t ni = 0;
    for (size_t i = 0; i < n; i++)
        if (array_index_key(o->u.obj.keys[i], &num[i])) idx[ni++] = i;
    for (size_t i = 1; i < ni; i++)
        for (size_t k = i; k > 0 && num[idx[k - 1]] > num[idx[k]]; k--) {
            size_t t = idx[k];
            idx[k] = idx[k - 1];
            idx[k - 1] = t;
        }
    size_t m = ni;
    for (size_t i = 0; i < n; i++) {
        double d;
        if (!array_index_key(o->u.obj.keys[i], &d)) idx[m++] = i;
    }
    for (size_t k = 0; k < m; k++) {
        size_t i = idx[k];
        /* duplicate keys: the last one wins, at the first one's position */
        bool dup = false;
        for (size_t q = 0; q < k; q++)
            if (!strcmp(o->u.obj.keys[idx[q]], o->u.obj.keys[i])) dup = true;
        if (dup) continue;
        size_t last = i;
        for (size_t q = i + 1; q < n; q++)
            if (!strcmp(o->u.obj.keys[q], o->u.obj.keys[i])) last = q;
        item_t it = {0};
        it.v = vj(o->u.obj.vals[last]);
        if (pairs) {
            it.pair = true;
            it.k = vstr(x->rt, o->u.obj.keys[i], strlen(o->u.obj.keys[i]));
        } else it.item = it.v;
        avec_push(x->rt, out, it);
    }
}

static void iterate(rx_t *x, const node_t *n, scope_t *sc, items_t *out) {
    val_t it = eval(x, n->iterable, sc);
    bool pairs = n->ntargets == 2;
    if (v_nullish(it)) {
        if (x->lenient) return;
    } else if (v_is(it, JSON_ARRAY)) {
        for (size_t i = 0; i < it.j->u.arr.n; i++) {
            item_t m = {0};
            m.item = vj(it.j->u.arr.items[i]);
            avec_push(x->rt, out, m);
        }
        return;
    } else if (v_is(it, JSON_OBJECT)) {
        object_items(x, it.j, pairs, out);
        return;
    }
    char *msg = xasprintf("Cannot iterate %s", describe(it));
    char *a = astrdup(x->rt, msg);
    free(msg);
    fail_x(x, n->at, a);
}

static void bind(rx_t *x, const node_t *n, const item_t *it, scope_t *s) {
    if (n->ntargets == 1) { /* object_items yields plain values for a single name */
        scope_set(x->rt, s, n->targets[0], it->item);
        return;
    }
    if (it->pair) {
        scope_set(x->rt, s, n->targets[0], it->k);
        scope_set(x->rt, s, n->targets[1], it->v);
        return;
    }
    if (!v_is(it->item, JSON_ARRAY)) fail_x(x, n->at, "Cannot unpack a loop item into two names");
    const json_t *a = it->item.j;
    scope_set(x->rt, s, n->targets[0], a->u.arr.n > 0 ? vj(a->u.arr.items[0]) : VUNDEF);
    scope_set(x->rt, s, n->targets[1], a->u.arr.n > 1 ? vj(a->u.arr.items[1]) : VUNDEF);
}

static void render_nodes(rx_t *x, const nodes_t *nodes, scope_t *sc, writer_t *w);
static layout_t frag_layout(rt_t *rt, const frag_t *f);

static char *capture(rx_t *x, const nodes_t *nodes, scope_t *sc) {
    writer_t w;
    w_init(&w, x->rt);
    render_nodes(x, nodes, sc, &w);
    layout_t l = w_finish(&w);
    return layout_join(x->rt, &l);
}

static void place(rx_t *x, const part_t *p, writer_t *w) {
    if (!w_at_line_start(w)) fail_plain(x->rt, "A populated prompt anchor must occupy its own line");
    if (p->level && (p->level < 1 || p->level > 6)) fail_plain(x->rt, "Heading level must be between 1 and 6");
    if (!p->is_frag) w_place_text(w, p->text);
    else {
        layout_t l = frag_layout(x->rt, &p->frag);
        w_place(w, &l, p->level);
    }
}

static const slot_t *find_slot(const slots_t *s, const char *name) {
    for (size_t i = 0; s && i < s->n; i++)
        if (!strcmp(s->v[i].name, name)) return &s->v[i];
    return NULL;
}

typedef struct {
    rx_t *x;
    writer_t *w;
} emit_ctx_t;

static void emit_piece(void *sink, const char *s, size_t n, bool value) {
    emit_ctx_t *e = sink;
    if (value) {
        w_output(e->w);
        w_value(e->w, s, n);
    } else {
        w_text(e->w, s, n);
    }
}

#define RENDER_MAX_DEPTH 400

static void render_nodes(rx_t *x, const nodes_t *nodes, scope_t *sc, writer_t *w) {
    if (++x->depth > RENDER_MAX_DEPTH) fail_plain(x->rt, "Template nested too deeply");
    rt_t *rt = x->rt;
    for (size_t ni = 0; ni < nodes->n; ni++) {
        const node_t *n = nodes->v[ni];
        switch (n->t) {
        case N_TEXT:
            if (!x->opts || !x->opts->subst || !strchr(n->text, '$')) w_text(w, n->text, strlen(n->text));
            else {
                emit_ctx_t e = {x, w};
                x->opts->subst(x->opts->subst_ud, n->text, emit_piece, &e);
            }
            break;
        case N_COMMENT: w_statement(w); break;
        case N_OUTPUT: {
            w_output(w);
            val_t v = eval(x, n->expr, sc);
            if (v.k == V_FRAG) {
                if (!n->indent || *n->indent || !w_at_line_start(w))
                    fail_x(x, n->at, "A fragment must occupy its own unindented line");
                part_t p = {.is_frag = true, .frag = *v.f};
                place(x, &p, w);
            } else if (v.k == V_VERB) {
                w_value(w, v.j->u.str.s, v.j->u.str.len);
            } else {
                abuf_t b = {0};
                ab_append(rt, &b, "", 0);
                stringify(x, &b, v, n->at, n->code);
                if (!n->indent) w_value(w, b.s, b.len);
                else w_block(w, b.s, b.len, n->indent);
            }
            break;
        }
        case N_IF: {
            w_statement(w);
            const nodes_t *body = &n->otherwise;
            for (size_t i = 0; i < n->branches.n; i++)
                if (truthy(eval(x, n->branches.v[i]->test, sc))) {
                    body = &n->branches.v[i]->body;
                    break;
                }
            render_nodes(x, body, sc, w);
            w_statement(w);
            break;
        }
        case N_FOR: {
            w_statement(w);
            items_t items = {0};
            iterate(x, n, sc, &items);
            if (n->filter) {
                items_t kept = {0};
                for (size_t i = 0; i < items.n; i++) {
                    scope_t fs = {.parent = sc};
                    bind(x, n, &items.v[i], &fs);
                    if (truthy(eval(x, n->filter, &fs))) avec_push(rt, &kept, items.v[i]);
                }
                items = kept;
            }
            if (!items.n) render_nodes(x, &n->otherwise, sc, w);
            const char *sep = NULL;
            size_t sepn = 0;
            bool rendered = false;
            for (size_t i = 0; i < items.n; i++) {
                if (rendered && n->sep) {
                    if (!sep) {
                        val_t s = eval(x, n->sep, sc);
                        if (!v_is(s, JSON_STRING)) {
                            char *m = xasprintf("Loop separator must be a string, got %s", describe(s));
                            char *a = astrdup(rt, m);
                            free(m);
                            fail_x(x, n->sep->at, a);
                        }
                        sep = s.j->u.str.s;
                        sepn = s.j->u.str.len;
                    }
                    w_separator(w, sep, sepn);
                }
                rendered = true;
                scope_t ls = {.parent = sc};
                json_t *loop = json_obj();
                keep(rt, loop);
                json_set_int(loop, "index", (int64_t)i + 1);
                json_set_int(loop, "index0", (int64_t)i);
                json_set_bool(loop, "first", i == 0);
                json_set_bool(loop, "last", i + 1 == items.n);
                json_set_int(loop, "length", (int64_t)items.n);
                scope_set(rt, &ls, "loop", vj(loop));
                bind(x, n, &items.v[i], &ls);
                render_nodes(x, &n->body, &ls, w);
                w_statement(w);
            }
            if (rendered && n->closing_edge) w_text(w, "\n", 1);
            w_statement(w);
            break;
        }
        case N_SET:
            w_statement(w);
            if (n->expr) scope_set(rt, sc, n->name, eval(x, n->expr, sc));
            else {
                char *s = capture(x, &n->body, sc);
                scope_set(rt, sc, n->name, vstr(rt, s, strlen(s)));
            }
            break;
        case N_FILTER: {
            w_statement(w);
            val_t *args = n->args.n ? amalloc(rt, n->args.n * sizeof *args) : NULL;
            for (size_t i = 0; i < n->args.n; i++) args[i] = eval(x, n->args.v[i], sc);
            char *body = capture(x, &n->body, sc);
            val_t v = apply_filter(x, n->name, vstr(rt, body, strlen(body)), args, n->args.n, n->at);
            w_output(w);
            abuf_t b = {0};
            ab_append(rt, &b, "", 0);
            stringify(x, &b, v, n->at, NULL);
            w_value(w, b.s, b.len);
            break;
        }
        case N_BLOCK: {
            w_statement(w);
            const slot_t *s = find_slot(x->slots, n->name);
            if (s)
                for (size_t i = 0; i < s->before.n; i++) place(x, &s->before.v[i], w);
            if (s && s->replaced)
                for (size_t i = 0; i < s->replacement.n; i++) place(x, &s->replacement.v[i], w);
            else render_nodes(x, &n->body, sc, w);
            if (s && s->after.n) {
                w_end_block(w);
                for (size_t i = 0; i < s->after.n; i++) place(x, &s->after.v[i], w);
            }
            w_statement(w);
            break;
        }
        }
    }
    x->depth--;
}

static layout_t layout_render(rt_t *rt, const char *src, const tpl_t *t, const json_t *params, const tpl_opts_t *o,
                              const slots_t *slots) {
    rx_t x = {.rt = rt, .src = src, .lenient = o && o->lenient, .slots = slots, .opts = o};
    writer_t w;
    w_init(&w, rt);
    scope_t root = {.params = params};
    scope_t child = {.parent = &root}; /* `set` writes to the child scope, never to the caller's params */
    render_nodes(&x, &t->root, &child, &w);
    return w_finish(&w);
}

static layout_t frag_layout(rt_t *rt, const frag_t *f) {
    tpl_t t = {0};
    parse(rt, f->src, &t);
    return layout_render(rt, f->src, &t, f->ctx, f->opts, NULL);
}

/* ================================================================ public API */

static char *finish_err(rt_t *rt, const tpl_opts_t *o) {
    char *e = rt->err;
    rt->err = NULL;
    if (!e) e = xstrdup("template error");
    if (o && o->name && rt->tpl_err) {
        char *n = xasprintf("%s: %s", o->name, e);
        free(e);
        e = n;
    }
    return e;
}

typedef struct {
    rt_t *rt;
    const char *tpl;
    const json_t *ctx;
    const tpl_opts_t *o;
    const slots_t *slots;
    char *out;
    char **err;
} job_t;

static void render_job(job_t *j) {
    rt_t *rt = j->rt;
    tpl_t *t = amalloc(rt, sizeof *t);
    memset(t, 0, sizeof *t);
    parse(rt, j->tpl, t);
    for (size_t i = 0; j->slots && i < j->slots->n; i++)
        if (!names_has(&t->blocks, j->slots->v[i].name)) {
            char *m = xasprintf("Unknown prompt block: %s", j->slots->v[i].name);
            char *a = astrdup(rt, m);
            free(m);
            fail_plain(rt, a);
        }
    layout_t l = layout_render(rt, j->tpl, t, j->ctx, j->o, j->slots);
    sb_t b = SB_INIT;
    sb_append(&b, "");
    for (size_t i = 0; i < l.n; i++) {
        if (i) sb_putc(&b, '\n');
        sb_append(&b, l.lines[i]);
    }
    j->out = sb_detach(&b);
}

/* everything setjmp's caller reads after a longjmp lives in the job (in memory, its address is taken) */
static void run_job(job_t *j, char **err) {
    j->err = err;
    if (setjmp(j->rt->jb) == 0) render_job(j);
    else {
        char *e = finish_err(j->rt, j->o);
        if (j->err) *j->err = e;
        else free(e);
    }
}

static char *render_impl(const char *tpl, const json_t *ctx, const tpl_opts_t *o, const slots_t *slots,
                         char **err) {
    json_t *empty = ctx ? NULL : json_obj();
    job_t j = {xcalloc(1, sizeof(rt_t)), tpl ? tpl : "", ctx ? ctx : empty, o, slots, NULL, NULL};
    run_job(&j, err);
    free(j.rt->err);
    rt_free(j.rt);
    free(j.rt);
    json_free(empty);
    return j.out;
}

char *tpl_render_opts(const char *tpl, const json_t *ctx, const tpl_opts_t *o, char **err) {
    if (err) *err = NULL;
    return render_impl(tpl, ctx, o, NULL, err);
}

static void report_bundled(const char *err) {
    LOGE("prompt template error: %s", err ? err : "?");
    /* OMC_TEMPLATE_STRICT (tests): "warn" reports every error on stderr, anything else non-zero aborts */
    const char *strict = getenv("OMC_TEMPLATE_STRICT");
    if (strict && *strict && strcmp(strict, "0") != 0) {
        fprintf(stderr, "omc: prompt template error: %s\n", err ? err : "?");
        fflush(stderr);
        if (strcmp(strict, "warn") != 0) abort();
    }
}

static char *render_bundled(const char *tpl, const json_t *ctx, const char *name, const slots_t *slots) {
    char *err = NULL;
    tpl_opts_t no = {.name = name};
    char *r = render_impl(tpl, ctx, &no, slots, &err);
    if (r) return r;
    report_bundled(err);
    free(err);
    tpl_opts_t lo = {.lenient = true};
    r = render_impl(tpl, ctx, &lo, slots, NULL);
    return r ? r : xstrdup("");
}

char *tpl_render(const char *tpl, const json_t *ctx) { return render_bundled(tpl, ctx, NULL, NULL); }

bool tpl_blocks(const char *tpl, strvec_t *out, char **err) {
    if (err) *err = NULL;
    rt_t *rt = xcalloc(1, sizeof *rt);
    tpl_t *t = xcalloc(1, sizeof *t);
    volatile bool ok = true;
    if (setjmp(rt->jb) == 0) {
        parse(rt, tpl ? tpl : "", t);
        for (size_t i = 0; i < t->blocks.n; i++)
            if (!strvec_contains(out, t->blocks.v[i])) strvec_push(out, t->blocks.v[i]);
    } else {
        ok = false;
        char *e = finish_err(rt, NULL);
        if (err) *err = e;
        else free(e);
    }
    free(t);
    free(rt->err);
    rt_free(rt);
    free(rt);
    return ok;
}

bool tpl_check(const char *tpl, char **err) {
    if (err) *err = NULL;
    rt_t *rt = xcalloc(1, sizeof *rt);
    tpl_t *t = xcalloc(1, sizeof *t);
    volatile bool ok = true;
    if (setjmp(rt->jb) == 0) parse(rt, tpl ? tpl : "", t);
    else {
        ok = false;
        char *e = finish_err(rt, NULL);
        if (err) *err = e;
        else free(e);
    }
    free(t);
    free(rt->err);
    rt_free(rt);
    free(rt);
    return ok;
}

/* ---------------- signature (prompt.parameters) ---------------- */


typedef struct {
    strvec_t *names;
    VEC(bool) req; /* parallel to names */
} sigscan_t;

static void sig_note(sigscan_t *g, const char *name, bool required) {
    for (size_t i = 0; i < g->names->n; i++)
        if (!strcmp(g->names->v[i], name)) {
            g->req.v[i] = g->req.v[i] || required;
            return;
        }
    strvec_push(g->names, name);
    vec_push(&g->req, required);
}

/* withGuard: root values the positive branch cannot reach without first testing */
static names_t names_copy(rt_t *rt, const names_t *n) {
    names_t c = {0};
    for (size_t i = 0; i < n->n; i++) avec_push(rt, &c, n->v[i]);
    return c;
}

static names_t with_guard(rt_t *rt, const names_t *guarded, const expr_t *e) {
    if (e->t == E_BIN && e->op == OP_AND) {
        names_t l = with_guard(rt, guarded, e->a);
        return with_guard(rt, &l, e->b);
    }
    if (e->t == E_DEFINED && !e->negated) return with_guard(rt, guarded, e->a);
    while (e->t == E_ATTR || e->t == E_INDEX) e = e->a;
    names_t out = names_copy(rt, guarded);
    if (e->t == E_NAME && !names_has(guarded, e->name)) avec_push(rt, &out, e->name);
    return out;
}

static void sig_visit(rt_t *rt, sigscan_t *g, const expr_t *e, const names_t *locals, const names_t *guarded, bool required) {
    if (!e) return;
    switch (e->t) {
    case E_NAME:
        if (!names_has(locals, e->name)) sig_note(g, e->name, required && !names_has(guarded, e->name));
        break;
    case E_ATTR: sig_visit(rt, g, e->a, locals, guarded, required); break;
    case E_INDEX:
        sig_visit(rt, g, e->a, locals, guarded, required);
        sig_visit(rt, g, e->b, locals, guarded, required);
        break;
    case E_FILTER:
        sig_visit(rt, g, e->a, locals, guarded,
                  required && strcmp(e->name, "default") && strcmp(e->name, "wrap") && strcmp(e->name, "length"));
        for (size_t i = 0; i < e->items.n; i++) sig_visit(rt, g, e->items.v[i], locals, guarded, required);
        break;
    case E_DEFINED:
    case E_NOT: sig_visit(rt, g, e->a, locals, guarded, false); break;
    case E_NEG: sig_visit(rt, g, e->a, locals, guarded, required); break;
    case E_COND: {
        sig_visit(rt, g, e->a, locals, guarded, false);
        names_t gd = with_guard(rt, guarded, e->a);
        sig_visit(rt, g, e->b, locals, &gd, required);
        if (e->c) sig_visit(rt, g, e->c, locals, guarded, required);
        break;
    }
    case E_BIN:
        if (e->op == OP_OR || e->op == OP_COAL) {
            sig_visit(rt, g, e->a, locals, guarded, false);
            sig_visit(rt, g, e->b, locals, guarded, required);
        } else if (e->op == OP_AND) {
            sig_visit(rt, g, e->a, locals, guarded, required);
            names_t gd = with_guard(rt, guarded, e->a);
            sig_visit(rt, g, e->b, locals, &gd, required);
        } else {
            bool arith = required && (e->op == OP_ADD || e->op == OP_SUB || e->op == OP_CAT);
            sig_visit(rt, g, e->a, locals, guarded, arith);
            sig_visit(rt, g, e->b, locals, guarded, arith);
        }
        break;
    case E_LIST:
    case E_DICT:
        for (size_t i = 0; i < e->items.n; i++) sig_visit(rt, g, e->items.v[i], locals, guarded, required);
        break;
    case E_LIT: break;
    }
}

static void sig_walk(rt_t *rt, sigscan_t *g, const nodes_t *body, names_t *locals, const names_t *guarded, bool required) {
    for (size_t i = 0; i < body->n; i++) {
        const node_t *n = body->v[i];
        switch (n->t) {
        case N_OUTPUT: sig_visit(rt, g, n->expr, locals, guarded, required); break;
        case N_IF: {
            names_t after = names_copy(rt, locals);
            sig_walk(rt, g, &n->otherwise, &after, guarded, false);
            for (size_t b = 0; b < n->branches.n; b++) {
                sig_visit(rt, g, n->branches.v[b]->test, locals, guarded, false);
                names_t bl = names_copy(rt, locals);
                names_t gd = with_guard(rt, guarded, n->branches.v[b]->test);
                sig_walk(rt, g, &n->branches.v[b]->body, &bl, &gd, false);
                names_t keep2 = {0};
                for (size_t k = 0; k < after.n; k++)
                    if (names_has(&bl, after.v[k])) avec_push(rt, &keep2, after.v[k]);
                after = keep2;
            }
            for (size_t k = 0; k < after.n; k++)
                if (!names_has(locals, after.v[k])) avec_push(rt, locals, after.v[k]);
            break;
        }
        case N_FOR: {
            sig_visit(rt, g, n->iterable, locals, guarded, required);
            if (n->sep) sig_visit(rt, g, n->sep, locals, guarded, false);
            names_t loop = names_copy(rt, locals);
            for (int k = 0; k < n->ntargets; k++) avec_push(rt, &loop, n->targets[k]);
            if (n->filter) sig_visit(rt, g, n->filter, &loop, guarded, false);
            avec_push(rt, &loop, "loop");
            sig_walk(rt, g, &n->body, &loop, guarded, false);
            names_t other = names_copy(rt, locals);
            sig_walk(rt, g, &n->otherwise, &other, guarded, false);
            break;
        }
        case N_SET:
            if (n->expr) sig_visit(rt, g, n->expr, locals, guarded, required);
            else sig_walk(rt, g, &n->body, locals, guarded, required);
            if (!names_has(locals, n->name)) avec_push(rt, locals, n->name);
            break;
        case N_BLOCK: sig_walk(rt, g, &n->body, locals, guarded, required); break;
        case N_FILTER:
            for (size_t k = 0; k < n->args.n; k++) sig_visit(rt, g, n->args.v[k], locals, guarded, required);
            sig_walk(rt, g, &n->body, locals, guarded, required);
            break;
        default: break;
        }
    }
}

bool tpl_parameters_ex(const char *tpl, strvec_t *out, strvec_t *required, char **err) {
    if (err) *err = NULL;
    rt_t *rt = xcalloc(1, sizeof *rt);
    tpl_t *t = xcalloc(1, sizeof *t);
    strvec_t names = {0};
    sigscan_t *g = xcalloc(1, sizeof *g);
    g->names = &names;
    volatile bool ok = true;
    if (setjmp(rt->jb) == 0) {
        parse(rt, tpl ? tpl : "", t);
        names_t locals = {0}, guarded = {0};
        sig_walk(rt, g, &t->root, &locals, &guarded, true);
    } else {
        ok = false;
        char *e = finish_err(rt, NULL);
        if (err) *err = e;
        else free(e);
    }
    for (size_t i = 0; i < names.n; i++) {
        if (out && !strvec_contains(out, names.v[i])) strvec_push(out, names.v[i]);
        if (required && g->req.v[i] && !strvec_contains(required, names.v[i])) strvec_push(required, names.v[i]);
    }
    strvec_free(&names);
    vec_free(&g->req);
    free(g);
    free(t);
    free(rt->err);
    rt_free(rt);
    free(rt);
    return ok;
}

bool tpl_parameters(const char *tpl, strvec_t *out, char **err) { return tpl_parameters_ex(tpl, out, NULL, err); }

/* ---------------- documents ---------------- */

struct tpl_doc {
    char *src;
    json_t *ctx;
    tpl_opts_t opts;
    char *name;
    slots_t slots;
    VEC(json_t *) owned;
    strvec_t texts;
};

tpl_doc_t *tpl_doc_new(const char *tpl, const json_t *ctx, const tpl_opts_t *o) {
    tpl_doc_t *d = xcalloc(1, sizeof *d);
    d->src = xstrdup(tpl ? tpl : "");
    d->ctx = ctx ? json_clone(ctx) : json_obj();
    if (o) d->opts = *o;
    if (o && o->name) d->name = xstrdup(o->name);
    d->opts.name = d->name;
    return d;
}

static slot_t *doc_slot(tpl_doc_t *d, const char *name) {
    for (size_t i = 0; i < d->slots.n; i++)
        if (!strcmp(d->slots.v[i].name, name)) return &d->slots.v[i];
    slot_t s = {0};
    s.name = xstrdup(name);
    vec_push(&d->slots, s);
    return &d->slots.v[d->slots.n - 1];
}

static void doc_add_part(tpl_doc_t *d, const char *block, tpl_where_t where, part_t p) {
    slot_t *s = doc_slot(d, block);
    if (where == TPL_APPEND) vec_push(&s->after, p);
    else if (where == TPL_PREPEND) {
        vec_push(&s->before, p);
        memmove(s->before.v + 1, s->before.v, (s->before.n - 1) * sizeof *s->before.v);
        s->before.v[0] = p;
    } else {
        s->replacement.n = 0;
        vec_push(&s->replacement, p);
        s->replaced = true;
    }
}

void tpl_doc_add(tpl_doc_t *d, const char *block, tpl_where_t where, const char *text, int level) {
    strvec_push(&d->texts, text ? text : "");
    part_t p = {.is_frag = false, .text = d->texts.v[d->texts.n - 1], .level = level};
    doc_add_part(d, block, where, p);
}

void tpl_doc_add_fragment(tpl_doc_t *d, const char *block, tpl_where_t where, const char *ftpl, const json_t *fctx,
                          int level) {
    strvec_push(&d->texts, ftpl ? ftpl : "");
    json_t *c = fctx ? json_clone(fctx) : json_obj();
    vec_push(&d->owned, c);
    part_t p = {.is_frag = true, .frag = {d->texts.v[d->texts.n - 1], c, NULL}, .level = level};
    doc_add_part(d, block, where, p);
}

char *tpl_doc_render(tpl_doc_t *d, char **err) {
    if (err) *err = NULL;
    return render_impl(d->src, d->ctx, &d->opts, &d->slots, err);
}

void tpl_doc_free(tpl_doc_t *d) {
    if (!d) return;
    for (size_t i = 0; i < d->slots.n; i++) {
        free(d->slots.v[i].name);
        vec_free(&d->slots.v[i].before);
        vec_free(&d->slots.v[i].after);
        vec_free(&d->slots.v[i].replacement);
    }
    vec_free(&d->slots);
    for (size_t i = 0; i < d->owned.n; i++) json_free(d->owned.v[i]);
    vec_free(&d->owned);
    strvec_free(&d->texts);
    json_free(d->ctx);
    free(d->src);
    free(d->name);
    free(d);
}

/* ================================================================ format pass (prompt.ts format) */

/* LIST_START = /^[ \t]*(?:[-+*]|1[.)])[ \t]+\S/ */
static bool list_start(const char *s) {
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-' || *s == '+' || *s == '*') s++;
    else if (s[0] == '1' && (s[1] == '.' || s[1] == ')')) s += 2;
    else return false;
    if (*s != ' ' && *s != '\t') return false;
    while (*s == ' ' || *s == '\t') s++;
    return *s && ws_at(s, strlen(s)) == 0;
}

static bool lower_tag_char(char c) { return (c >= 'a' && c <= 'z') || c == '-' || c == '_'; }

/* closingTagName: s starts "</" */
static bool closing_tag_name(const char *s, size_t n) {
    if (n < 4 || s[n - 1] != '>') return false;
    for (size_t j = 2; j < n - 1; j++)
        if (!lower_tag_char(s[j])) return false;
    return true;
}

/* TABLE_SEP = /^\|[-:\s|]+\|$/ */
static bool table_sep(const char *s, size_t n) {
    if (n < 3 || s[0] != '|' || s[n - 1] != '|') return false;
    for (size_t i = 1; i < n - 1;) {
        if (s[i] == '-' || s[i] == ':' || s[i] == '|') {
            i++;
            continue;
        }
        size_t k = ws_at(s + i, n - 1 - i);
        if (!k) return false;
        i += k;
    }
    return true;
}

/* TABLE_ROW = /^\|.*\|$/ (no line terminator inside) */
static bool table_row(const char *s, size_t n) {
    if (n < 2 || s[0] != '|' || s[n - 1] != '|') return false;
    for (size_t i = 0; i < n; i++)
        if (s[i] == '\r' || s[i] == '\n') return false;
    return true;
}

static char *trim_dup(const char *s, size_t n) {
    size_t a = trim_start_len(s, n);
    return xstrndup(s + a, trim_end_len(s + a, n - a));
}

static char *compact_table_row(const char *s, size_t n) {
    sb_t b = SB_INIT;
    size_t st = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || s[i] == '|') {
            if (st) sb_putc(&b, '|');
            char *c = trim_dup(s + st, i - st);
            sb_append(&b, c);
            free(c);
            st = i + 1;
            if (i == n) break;
        }
    }
    /* first cell boundary: split("|") yields "" before the leading pipe */
    return sb_detach(&b);
}

static char *compact_table_sep(const char *s, size_t n) {
    sb_t b = SB_INIT;
    sb_putc(&b, '|');
    size_t st = 0;
    bool any = false;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || s[i] == '|') {
            char *c = trim_dup(s + st, i - st);
            if (*c) {
                if (any) sb_putc(&b, '|');
                size_t cl = strlen(c);
                bool l = c[0] == ':', r = c[cl - 1] == ':';
                sb_append(&b, l && r ? ":---:" : l ? ":---" : r ? "---:" : "---");
                any = true;
            }
            free(c);
            st = i + 1;
        }
    }
    sb_putc(&b, '|');
    return sb_detach(&b);
}

/* ASCII_SYMBOLS = /\.{3}|<->|->|<-|!=|<=|>=/g */
static void replace_ascii(sb_t *b, const char *s, size_t n) {
    for (size_t i = 0; i < n;) {
        if (i + 3 <= n && !strncmp(s + i, "...", 3)) sb_append(b, "…"), i += 3;
        else if (i + 3 <= n && !strncmp(s + i, "<->", 3)) sb_append(b, "↔"), i += 3;
        else if (i + 2 <= n && !strncmp(s + i, "->", 2)) sb_append(b, "→"), i += 2;
        else if (i + 2 <= n && !strncmp(s + i, "<-", 2)) sb_append(b, "←"), i += 2;
        else if (i + 2 <= n && !strncmp(s + i, "!=", 2)) sb_append(b, "≠"), i += 2;
        else if (i + 2 <= n && !strncmp(s + i, "<=", 2)) sb_append(b, "≤"), i += 2;
        else if (i + 2 <= n && !strncmp(s + i, ">=", 2)) sb_append(b, "≥"), i += 2;
        else sb_putc(b, s[i++]);
    }
}

static char *replace_ascii_outside_comments(const char *line, bool *in_comment) {
    size_t n = strlen(line);
    sb_t b = SB_INIT;
    if (!*in_comment && !strstr(line, "<!--")) {
        replace_ascii(&b, line, n);
        return sb_detach(&b);
    }
    size_t cur = 0;
    while (cur < n) {
        if (*in_comment) {
            const char *c = strstr(line + cur, "-->");
            if (!c) {
                sb_append(&b, line + cur);
                return sb_detach(&b);
            }
            size_t e = (size_t)(c - line) + 3;
            sb_appendn(&b, line + cur, e - cur);
            cur = e;
            *in_comment = false;
            continue;
        }
        const char *o = strstr(line + cur, "<!--");
        if (!o) {
            replace_ascii(&b, line + cur, n - cur);
            return sb_detach(&b);
        }
        size_t oi = (size_t)(o - line);
        replace_ascii(&b, line + cur, oi - cur);
        const char *c = strstr(line + oi + 4, "-->");
        if (!c) {
            sb_append(&b, line + oi);
            *in_comment = true;
            return sb_detach(&b);
        }
        size_t e = (size_t)(c - line) + 3;
        sb_appendn(&b, line + oi, e - oi);
        cur = e;
    }
    return sb_detach(&b);
}

static bool word_char(char c) { return isalnum((unsigned char)c) || c == '_'; }

/* applyRfc2119 on one segment */
static void apply_rfc2119(sb_t *out, const char *s, size_t n) {
    static const char *const kw[] = {"MUST NOT", "SHOULD NOT", "RECOMMENDED", "REQUIRED", "OPTIONAL",
                                     "SHOULD",   "MUST",       "MAY",         "NEVER",    "AVOID"};
    sb_t a = SB_INIT;
    for (size_t i = 0; i < n;) {
        bool hit = false;
        if (i + 2 < n && s[i] == '*' && s[i + 1] == '*') {
            for (size_t k = 0; k < sizeof kw / sizeof *kw && !hit; k++) {
                size_t kl = strlen(kw[k]);
                if (i + 2 + kl + 2 <= n && !strncmp(s + i + 2, kw[k], kl) && s[i + 2 + kl] == '*' &&
                    s[i + 3 + kl] == '*') {
                    sb_append(&a, kw[k]);
                    i += kl + 4;
                    hit = true;
                }
            }
        }
        if (!hit) sb_putc(&a, s[i++]);
    }
    const char *t = sb_cstr(&a);
    size_t tn = a.len;
    for (size_t i = 0; i < tn;) {
        bool lb = i == 0 || !word_char(t[i - 1]);
        if (lb && i + 8 <= tn && !strncmp(t + i, "MUST NOT", 8) && (i + 8 == tn || !word_char(t[i + 8]))) {
            sb_append(out, "NEVER");
            i += 8;
        } else if (lb && i + 10 <= tn && !strncmp(t + i, "SHOULD NOT", 10) && (i + 10 == tn || !word_char(t[i + 10]))) {
            sb_append(out, "AVOID");
            i += 10;
        } else sb_putc(out, t[i++]);
    }
    sb_free(&a);
}

static bool rfc_guard(const char *l) {
    static const char *const g[] = {"**MUST", "**SHOULD", "**RECOMMENDED", "**REQUIRED", "**OPTIONAL",
                                    "**MAY",  "**NEVER",  "**AVOID",       "MUST NOT",   "SHOULD NOT"};
    for (size_t i = 0; i < sizeof g / sizeof *g; i++)
        if (strstr(l, g[i])) return true;
    return false;
}

static char *normalize_rfc2119(const char *line) {
    if (!rfc_guard(line)) return xstrdup(line);
    sb_t b = SB_INIT;
    if (!strchr(line, '`')) {
        apply_rfc2119(&b, line, strlen(line));
        return sb_detach(&b);
    }
    size_t seg = 0, st = 0, n = strlen(line);
    for (size_t i = 0; i <= n; i++) {
        if (i == n || line[i] == '`') {
            if (seg % 2 == 0) apply_rfc2119(&b, line + st, i - st);
            else sb_appendn(&b, line + st, i - st);
            if (i < n) sb_putc(&b, '`');
            seg++;
            st = i + 1;
        }
    }
    return sb_detach(&b);
}

/* lineIndent: spaces/tabs, or any whitespace when the first other char is non-ASCII */
static size_t line_indent(const char *l) {
    size_t s = 0;
    while (l[s] == ' ' || l[s] == '\t') s++;
    if ((unsigned char)l[s] >= 128) return trim_start_len(l, strlen(l));
    return s;
}

static bool is_fence_line(const char *l, size_t ind) { return !strncmp(l + ind, "```", 3) || !strncmp(l + ind, "~~~", 3); }

char *prompt_format_ex(const char *content, const prompt_format_opts_t *o) {
    prompt_format_opts_t def = {0};
    if (!o) o = &def;
    strvec_t lines = str_split(content ? content : "", "\n");
    strvec_t res = {0};
    bool in_code = false, in_comment = false;
    char closer[3] = "";
    for (size_t i = 0; i < lines.n; i++) {
        const char *raw = lines.v[i];
        size_t rl = strlen(raw);
        char *line = xstrndup(raw, trim_end_len(raw, rl));
        size_t s = line_indent(line);
        if ((line[s] == '`' || line[s] == '~') && is_fence_line(line, s)) {
            in_code = !in_code;
            strvec_push_own(&res, line);
            continue;
        }
        if (in_code) {
            strvec_push_own(&res, line);
            continue;
        }
        bool template_line = closer[0] != 0;
        if (o->pre_render) {
            size_t cur = 0, ln = strlen(line);
            for (;;) {
                if (closer[0]) {
                    const char *e = strstr(line + cur, closer);
                    if (!e) break;
                    cur = (size_t)(e - line) + 2;
                    closer[0] = 0;
                }
                const char *op = cur <= ln ? strchr(line + cur, '{') : NULL;
                if (!op) break;
                cur = (size_t)(op - line) + 1;
                char nx = line[cur];
                if (nx != '{' && nx != '%' && nx != '#') continue;
                cur++;
                closer[0] = nx == '{' ? '}' : nx;
                closer[1] = '}';
                closer[2] = 0;
                template_line = true;
            }
        }
        if (o->ascii_symbols && !template_line) {
            char *r = replace_ascii_outside_comments(line, &in_comment);
            if (strcmp(r, line)) {
                free(line);
                line = r;
                s = line_indent(line);
            } else free(r);
        }
        bool closing = false;
        size_t ln = strlen(line);
        if (line[s] == '<') {
            if (line[s + 1] == '/') closing = closing_tag_name(line + s, ln - s);
        } else if (!template_line && line[s] == '|') {
            char *c = NULL;
            if (table_sep(line + s, ln - s)) c = compact_table_sep(line + s, ln - s);
            else if (table_row(line + s, ln - s)) c = compact_table_row(line + s, ln - s);
            if (c) {
                char *nl = xasprintf("%.*s%s", (int)s, line, c);
                free(c);
                free(line);
                line = nl;
            }
        }
        if (o->rfc2119 && !template_line) {
            char *r = normalize_rfc2119(line);
            free(line);
            line = r;
        }
        if (s >= strlen(line)) { /* blank line */
            const char *next = i + 1 < lines.n ? lines.v[i + 1] : NULL;
            if (!next || !has_nonblank(next, strlen(next))) {
                while (res.n && !*vec_last(&res)) free(vec_pop(&res));
                size_t j = i + 1;
                while (j < lines.n && !has_nonblank(lines.v[j], strlen(lines.v[j]))) j++;
                i = j - 1;
                free(line);
                continue;
            }
            if (!res.n || !*vec_last(&res)) {
                free(line);
                continue;
            }
            const char *prev = vec_last(&res);
            size_t pl = strlen(prev);
            if (o->pre_render && pl && prev[pl - 1] == ':' && (list_start(next) || is_fence_line(next, line_indent(next)))) {
                free(line);
                continue;
            }
        }
        /* a blank line before `{% endfor %}` separates loop items, so only closing XML tags eat blanks */
        if (closing)
            while (res.n && !*vec_last(&res)) free(vec_pop(&res));
        strvec_push_own(&res, line);
    }
    while (res.n && !*vec_last(&res)) free(vec_pop(&res));
    char *out = strvec_join(&res, "\n");
    strvec_free(&lines);
    strvec_free(&res);
    return out;
}

char *prompt_format(const char *text) { return prompt_format_ex(text, NULL); }

/* closeCodeFence: `text` with a closing fence appended when it ends inside a code fence (fenceMarker rules) */
char *prompt_close_code_fence(const char *text) {
    if (!text) return xstrdup("");
    char *open = NULL;
    for (const char *line = text;;) {
        const char *e = strchr(line, '\n');
        char *l = xstrndup(line, e ? (size_t)(e - line) : strlen(line));
        size_t ms = 0, ml = fence_marker(l, open, &ms);
        if (ml) {
            if (open) {
                free(open);
                open = NULL;
            } else open = xstrndup(l + ms, ml);
        }
        free(l);
        if (!e) break;
        line = e + 1;
    }
    if (!open) return xstrdup(text);
    size_t len = strlen(text);
    char *r = len && text[len - 1] == '\n' ? xasprintf("%s%s", text, open) : xasprintf("%s\n%s", text, open);
    free(open);
    return r;
}

/* ================================================================ loading */

static char *prompt_load_embedded(const char *rel) {
    char *name = xasprintf("prompts/%s", rel);
    size_t len;
    const char *d = embed_get(name, &len);
    free(name);
    return d ? xstrndup(d, len) : NULL;
}

static char *prompt_load_override(const char *rel) {
    char *override = xasprintf("%s/prompts/%s", omc_agent_dir(), rel);
    char *s = fs_is_file(override) ? fs_read(override, NULL) : NULL;
    free(override);
    return s;
}

char *prompt_load(const char *rel) {
    char *s = prompt_load_override(rel);
    return s ? s : prompt_load_embedded(rel);
}

char *prompt_render_doc(const char *rel, const json_t *ctx, tpl_place_fn place, void *ud) {
    char *t = prompt_load_override(rel);
    if (t) {
        char *err = NULL;
        tpl_doc_t *d = tpl_doc_new(t, ctx, NULL);
        if (place) place(ud, d, t);
        char *r = tpl_doc_render(d, &err);
        tpl_doc_free(d);
        free(t);
        if (r) return r;
        LOGW("prompt override %s failed to render (%s); using the bundled prompt", rel, err ? err : "?");
        free(err);
    }
    t = prompt_load_embedded(rel);
    if (!t) return xstrdup("");
    tpl_doc_t *d = tpl_doc_new(t, ctx, NULL);
    if (place) place(ud, d, t);
    char *r = render_bundled(t, d->ctx, rel, &d->slots);
    tpl_doc_free(d);
    free(t);
    return r;
}

char *prompt_render(const char *rel, const json_t *ctx) { return prompt_render_doc(rel, ctx, NULL, NULL); }

char *prompt_load_or(const char *rel, const char *fallback) {
    char *t = prompt_load(rel);
    if (!t) return xstrdup(fallback ? fallback : "");
    char *r = render_bundled(t, NULL, rel, NULL);
    free(t);
    return r;
}

tpl_doc_t *prompt_doc(const char *rel, const json_t *ctx) {
    char *t = prompt_load(rel);
    tpl_opts_t o = {.name = rel};
    tpl_doc_t *d = tpl_doc_new(t ? t : "", ctx, &o);
    free(t);
    return d;
}

char *prompt_doc_render(tpl_doc_t *d) {
    char *err = NULL;
    char *r = tpl_doc_render(d, &err);
    if (r) return r;
    report_bundled(err);
    free(err);
    return xstrdup("");
}
