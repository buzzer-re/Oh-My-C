/* json.c - JSON values as tree rows: the `json` painter, and the JSON bodies tool cards draw (port of omp
 * packages/tui/src/term/painters/json.ts jsonLines / jsonRows).
 *
 * The root's entries are bullets (`└ • key: value`, then `  • key: value`); a scalar root is one hooked row. A container
 * whose one-line form fits 60 characters stays on its entry's row; a larger one within `open` levels opens a subtree of
 * `├─`/`└─` rows under its `key [n]`/`key {n}` row, deeper it folds to a preview (`(30) [{…}, {…}, …]`,
 * `{name: "batch", args: {…}}`). A multi-line string continues under its opening quote. Past 10 items an array's
 * scalars pack ten to a row (five when wider than 6 cells, numbers right-aligned) and booleans strip as ■/□ in groups
 * of 10; a level of more than 50 rows lists at most 10 index ranges of a power of ten instead, each previewed. */
#include "tui/term/json.h"

#include "tui/term/kinds.h"

#include <ctype.h>
#include <limits.h>

#define JS_INLINE 60        /* characters a container's one-line form may take to stay on its entry's row */
#define JS_PREVIEW 100      /* characters of a folded container's or a range's preview before `…` */
#define JS_NESTED 20        /* characters a container nested in a preview may take before it reads `{…}` */
#define JS_PREVIEW_STRING 40 /* cells of a string kept in a preview */
#define JS_LIST 10          /* items an array lists one per row before its scalars pack or strip */
#define JS_SPLIT 50         /* rows a level lists before it groups them into index ranges */
#define JS_FAN 10           /* index ranges a level groups into, at most */
#define JS_STRIP 50         /* booleans per strip row */
#define JS_GROUP 10         /* booleans per group of a strip row */
#define JS_NARROW 6         /* widest scalar, in cells, that packs ten to a row */
#define JS_WIDE 14          /* widest scalar that packs (five to a row) */
#define JS_PLAIN (-1)       /* a run without a color */

static bool bare_key(const char *k) {
    if (!*k) return false;
    for (const char *p = k; *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '$' || *p == '-')) return false;
    return true;
}

static char *js_number(const json_t *v) { return json_dump(v, 0); }

static size_t u16len(const char *s) {
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if ((*p & 0xC0) != 0x80) n += (*p >= 0xF0) ? 2 : 1;
    return n;
}

static char *jt_quote(const char *s) {
    json_t *t = json_str(s);
    char *r = json_dump(t, 0);
    json_free(t);
    return r;
}

static bool js_container(const json_t *v) { return json_is_arr(v) || json_is_obj(v); }

/* scalar: a scalar as JSON text and its color */
static char *js_scalar(const json_t *v, int *slot) {
    if (json_is_str(v)) {
        *slot = TUI_TC_SYNTAX_STRING;
        return jt_quote(json_sv(v));
    }
    if (json_is_num(v)) {
        *slot = TUI_TC_SYNTAX_NUMBER;
        return js_number(v);
    }
    *slot = TUI_TC_SYNTAX_KEYWORD;
    return json_is_bool(v) ? xstrdup(v->u.b ? "true" : "false") : xstrdup("null");
}

/* inlineKey: bare when ASCII word characters, `$` or `-`, else quoted */
static char *js_inline_key(const char *k) { return bare_key(k) ? xstrdup(k) : jt_quote(k); }

/* a row's text runs: [text, color] */
typedef struct {
    sb_t text;
    int slot;
} jrun_t;
typedef VEC(jrun_t) jruns_t;

static void jruns_add(jruns_t *r, const char *text, int slot) {
    jrun_t x = {SB_INIT, slot};
    sb_append(&x.text, text);
    vec_push(r, x);
}

/* `src`'s runs moved after `dst`'s, unmerged */
static void jruns_cat(jruns_t *dst, jruns_t *src) {
    for (size_t i = 0; i < src->n; i++) vec_push(dst, src->v[i]);
    vec_free(src);
}

static void jruns_free(jruns_t *r) {
    for (size_t i = 0; i < r->n; i++) sb_free(&r->v[i].text);
    vec_free(r);
}

/* Line: a one-line form being built, runs merged by color within a `max`-character budget */
typedef struct {
    jruns_t runs;
    size_t len, max;
} jline_t;

static void jl_push(jline_t *l, const char *text, int slot) {
    if (!*text) return;
    l->len += u16len(text);
    if (l->runs.n && l->runs.v[l->runs.n - 1].slot == slot) sb_append(&l->runs.v[l->runs.n - 1].text, text);
    else jruns_add(&l->runs, text, slot);
}

static void jl_pushf(jline_t *l, int slot, const char *fmt, ...) PRINTF_LIKE(3, 4);
static void jl_pushf(jline_t *l, int slot, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *t = xvasprintf(fmt, ap);
    va_end(ap);
    jl_push(l, t, slot);
    free(t);
}

static void jl_spaces(jline_t *l, int n) {
    if (n <= 0) return;
    char *s = xasprintf("%*s", n, "");
    jl_push(l, s, JS_PLAIN);
    free(s);
}

/* whole: `v` appended whole; false once the line passes its budget (the line is then spoilt) */
static bool jl_whole(jline_t *l, const json_t *v) {
    if (json_is_arr(v)) {
        jl_push(l, "[", TUI_TC_MUTED);
        for (size_t i = 0; i < json_len(v); i++) {
            if (i) jl_push(l, ", ", TUI_TC_MUTED);
            if (!jl_whole(l, json_at(v, i))) return false;
        }
        jl_push(l, "]", TUI_TC_MUTED);
    } else if (json_is_obj(v)) {
        jl_push(l, "{", TUI_TC_MUTED);
        for (size_t i = 0; i < json_len(v); i++) {
            char *k = js_inline_key(v->u.obj.keys[i]);
            jl_pushf(l, TUI_TC_MUTED, "%s%s: ", i ? ", " : "", k);
            free(k);
            if (!jl_whole(l, v->u.obj.vals[i])) return false;
        }
        jl_push(l, "}", TUI_TC_MUTED);
    } else {
        int slot;
        char *t = js_scalar(v, &slot);
        jl_push(l, t, slot);
        free(t);
    }
    return l->len <= l->max;
}

/* more: before a preview's entry `i`: its separator, or `…` and false once past the budget */
static bool jl_more(jline_t *l, size_t i) {
    if (i > 0) jl_push(l, ", ", TUI_TC_MUTED);
    if (l->len <= l->max) return true;
    jl_push(l, "\xe2\x80\xa6", TUI_TC_MUTED);
    return false;
}

/* nested: a value nested in a preview: whole when short, `{…}`/`[…]` for a longer container, a long string cut */
static void jl_nested(jline_t *l, const json_t *v) {
    if (js_container(v)) {
        jline_t in = {.max = JS_NESTED};
        if (jl_whole(&in, v))
            for (size_t i = 0; i < in.runs.n; i++) jl_push(l, sb_cstr(&in.runs.v[i].text), in.runs.v[i].slot);
        else jl_push(l, json_is_arr(v) ? "[\xe2\x80\xa6]" : "{\xe2\x80\xa6}", TUI_TC_MUTED);
        jruns_free(&in.runs);
    } else if (json_is_str(v)) {
        char *t = tui_truncate_to_width(json_sv(v), JS_PREVIEW_STRING, NULL), *q = jt_quote(t);
        jl_push(l, q, TUI_TC_SYNTAX_STRING);
        free(t), free(q);
    } else {
        int slot;
        char *t = js_scalar(v, &slot);
        jl_push(l, t, slot);
        free(t);
    }
}

/* list: `items[lo..hi]` as a preview's list, `[a, b, …]` */
static void jl_list(jline_t *l, const json_t *items, size_t lo, size_t hi) {
    jl_push(l, "[", TUI_TC_MUTED);
    for (size_t i = lo; i < hi; i++) {
        if (!jl_more(l, i - lo)) break;
        jl_nested(l, json_at(items, i));
    }
    jl_push(l, "]", TUI_TC_MUTED);
}

static bool js_true(const json_t *v) { return json_is_bool(v) && v->u.b; }

/* bools: the counts of the booleans `items[lo..hi]`, then the runs of the rarer value (`34 true, 35 false · true at
 * 0‥12 14‥27 29`), ` …` once the summary passes the preview budget */
static void jl_bools(jline_t *l, const json_t *items, size_t lo, size_t hi) {
    size_t start = l->len, trues = 0;
    for (size_t i = lo; i < hi; i++) trues += js_true(json_at(items, i));
    size_t falses = hi - lo - trues;
    if (trues) {
        jl_pushf(l, TUI_TC_DIM, "%zu ", trues);
        jl_push(l, "true", TUI_TC_SYNTAX_KEYWORD);
    }
    if (trues && falses) jl_push(l, ", ", TUI_TC_MUTED);
    if (falses) {
        jl_pushf(l, TUI_TC_DIM, "%zu ", falses);
        jl_push(l, "false", TUI_TC_SYNTAX_KEYWORD);
    }
    if (!trues || !falses) return;
    bool rare = trues <= falses;
    jl_push(l, " \xc2\xb7 ", TUI_TC_MUTED);
    jl_push(l, rare ? "true" : "false", TUI_TC_SYNTAX_KEYWORD);
    jl_push(l, " at", TUI_TC_DIM);
    for (size_t i = lo; i < hi;) {
        if (js_true(json_at(items, i)) != rare) {
            i++;
            continue;
        }
        size_t end = i + 1;
        while (end < hi && js_true(json_at(items, end)) == rare) end++;
        if (l->len - start > JS_PREVIEW) {
            jl_push(l, " \xe2\x80\xa6", TUI_TC_MUTED);
            return;
        }
        if (end - i > 1) jl_pushf(l, TUI_TC_DIM, " %zu\xe2\x80\xa5%zu", i, end - 1);
        else jl_pushf(l, TUI_TC_DIM, " %zu", i);
        i = end;
    }
}

/* whether `items` draw as a strip: more than 10, all booleans */
static bool js_strips(const json_t *items) {
    if (json_len(items) <= JS_LIST) return false;
    for (size_t i = 0; i < json_len(items); i++)
        if (!json_is_bool(json_at(items, i))) return false;
    return true;
}

/* preview: a folded container's preview; arrays lead with their length, a strip's continuing with its counts */
static void jl_preview(jline_t *l, const json_t *v) {
    if (json_is_arr(v)) {
        jl_pushf(l, TUI_TC_DIM, "(%zu) ", json_len(v));
        if (js_strips(v)) jl_bools(l, v, 0, json_len(v));
        else jl_list(l, v, 0, json_len(v));
        return;
    }
    jl_push(l, "{", TUI_TC_MUTED);
    for (size_t i = 0; i < json_len(v); i++) {
        if (!jl_more(l, i)) break;
        char *k = js_inline_key(v->u.obj.keys[i]);
        jl_pushf(l, TUI_TC_MUTED, "%s: ", k);
        free(k);
        jl_nested(l, v->u.obj.vals[i]);
    }
    jl_push(l, "}", TUI_TC_MUTED);
}

/* a packed scalar: its text, color and width in cells */
typedef struct {
    char *text;
    int slot, width;
} jcell_t;

/* how an array's items lay out in rows: one per row, packed scalars, or a strip of booleans */
typedef struct {
    enum { JL_ITEMS, JL_PACKED, JL_STRIP } kind;
    VEC(jcell_t) cells;
    int width, per;
} jlayout_t;

static void jlayout_free(jlayout_t *o) {
    for (size_t i = 0; i < o->cells.n; i++) free(o->cells.v[i].text);
    vec_free(&o->cells);
}

/* cells: `cells[lo..hi]`, numbers right-aligned and the rest left-aligned to `width` */
static void jl_cells(jline_t *l, const jlayout_t *o, size_t lo, size_t hi) {
    for (size_t i = lo; i < hi; i++) {
        const jcell_t *c = &o->cells.v[i];
        int pad = o->width - c->width;
        if (i > lo) jl_push(l, " ", JS_PLAIN);
        if (c->slot == TUI_TC_SYNTAX_NUMBER) {
            jl_spaces(l, pad);
            jl_push(l, c->text, c->slot);
        } else {
            jl_push(l, c->text, c->slot);
            if (i < hi - 1) jl_spaces(l, pad);
        }
    }
}

/* strip: `■` per `true` and `□` per `false` of `items[lo..hi]`, in groups of 10 */
static void jl_strip(jline_t *l, const json_t *items, size_t lo, size_t hi) {
    for (size_t i = lo; i < hi; i++) {
        if (i > lo && (i - lo) % JS_GROUP == 0) jl_push(l, " ", JS_PLAIN);
        if (js_true(json_at(items, i))) jl_push(l, "\xe2\x96\xa0", TUI_TC_SYNTAX_KEYWORD);
        else jl_push(l, "\xe2\x96\xa1", TUI_TC_DIM);
    }
}

/* layoutOf: one per row up to 10, a strip of booleans, or packed scalars up to 14 cells */
static void js_layout_of(const json_t *items, jlayout_t *o) {
    memset(o, 0, sizeof *o);
    if (json_len(items) <= JS_LIST) return;
    if (js_strips(items)) {
        o->kind = JL_STRIP;
        return;
    }
    int widest = 0;
    for (size_t i = 0; i < json_len(items); i++) {
        const json_t *it = json_at(items, i);
        if (js_container(it) || (json_is_str(it) && strchr(json_sv(it), '\n'))) goto items;
        jcell_t c;
        c.text = js_scalar(it, &c.slot);
        c.width = tui_visible_width(c.text);
        vec_push(&o->cells, c);
        if (c.width > JS_WIDE) goto items;
        widest = MAX(widest, c.width);
    }
    o->kind = JL_PACKED;
    o->width = widest;
    o->per = widest <= JS_NARROW ? 10 : 5;
    return;
items:
    jlayout_free(o);
    o->kind = JL_ITEMS;
}

/* a tree entry: its row, the raw lines of a multi-line string continued under it, the entries of an open container */
typedef struct jentry jentry_t;
typedef VEC(jentry_t *) jentries_t;
struct jentry {
    jruns_t runs;
    strvec_t text; /* a multi-line string's lines (the first already on the row) */
    int indent;    /* cells past the gutter the string's later lines start */
    bool has_text, has_kids;
    jentries_t kids;
};

static void jentries_free(jentries_t *es);

static void jentry_free(jentry_t *e) {
    jruns_free(&e->runs);
    strvec_free(&e->text);
    jentries_free(&e->kids);
    free(e);
}

static void jentries_free(jentries_t *es) {
    for (size_t i = 0; i < es->n; i++) jentry_free(es->v[i]);
    vec_free(es);
}

typedef struct {
    int open, scalar;
} jbounds_t;

/* textLine: one line of a multi-line string as a row shows it: tabs expanded, `\r` dropped, cut to `max` cells */
static char *js_text_line(const char *line, int max) {
    size_t n = strlen(line);
    char *raw = xstrndup(line, n && line[n - 1] == '\r' ? n - 1 : n), *t = tui_replace_tabs(raw),
         *r = tui_truncate_to_width(t, max, NULL);
    free(raw), free(t);
    return r;
}

static jentries_t js_entries(const json_t *v, int level, const jbounds_t *b, const char *const *hidden);

static bool key_in(const char *const *keys, const char *k) {
    for (; keys && *keys; keys++)
        if (!strcmp(*keys, k)) return true;
    return false;
}

/* entry: `key: value` with a container whole or (past `open` levels) previewed, `key [n]` above the entries of a
 * container that opens, or a multi-line string's first line */
static jentry_t *js_entry(const char *key, int key_slot, const json_t *item, int level, const jbounds_t *b) {
    jentry_t *e = xcalloc(1, sizeof *e);
    jruns_add(&e->runs, key, key_slot);
    if (js_container(item)) {
        jline_t whole = {.max = JS_INLINE};
        if (jl_whole(&whole, item)) {
            jruns_add(&e->runs, ": ", JS_PLAIN);
            jruns_cat(&e->runs, &whole.runs);
            return e;
        }
        jruns_free(&whole.runs);
        if (level < b->open) {
            e->kids = js_entries(item, level + 1, b, NULL);
            e->has_kids = true;
            char *size = json_is_arr(item) ? xasprintf("[%zu]", json_len(item)) : xasprintf("{%zu}", e->kids.n);
            jruns_add(&e->runs, " ", JS_PLAIN);
            jruns_add(&e->runs, size, TUI_TC_DIM);
            free(size);
            return e;
        }
        jline_t preview = {.max = JS_PREVIEW};
        jl_preview(&preview, item);
        jruns_add(&e->runs, ": ", JS_PLAIN);
        jruns_cat(&e->runs, &preview.runs);
        return e;
    }
    jruns_add(&e->runs, ": ", JS_PLAIN);
    if (json_is_str(item) && strchr(json_sv(item), '\n')) {
        e->text = str_split(json_sv(item), "\n");
        e->has_text = true;
        e->indent = tui_visible_width(key) + 3;
        char *first = js_text_line(e->text.v[0], b->scalar), *q = xasprintf("\"%s", first);
        jruns_add(&e->runs, q, TUI_TC_SYNTAX_STRING);
        free(first), free(q);
        return e;
    }
    int slot;
    char *t = js_scalar(item, &slot), *cut = tui_truncate_to_width(t, b->scalar, NULL);
    jruns_add(&e->runs, cut, slot);
    free(t), free(cut);
    return e;
}

static int js_digits(size_t n) { return snprintf(NULL, 0, "%zu", n); }

/* bucket: the smallest power of ten that splits `n` items into at most 10 ranges */
static size_t js_bucket(size_t n) {
    size_t size = 1;
    while ((n + size - 1) / size > JS_FAN) size *= 10;
    return size;
}

/* ranges: at most 10 index ranges over an array, a power of ten of items each, previewed */
static void js_ranges(const json_t *items, const jlayout_t *o, jentries_t *out) {
    size_t n = json_len(items), size = js_bucket(n);
    int from = js_digits((n - 1) / size * size), to = js_digits(n - 1);
    for (size_t start = 0; start < n; start += size) {
        size_t end = MIN(start + size, n);
        jline_t preview = {.max = JS_PREVIEW};
        if (o->kind == JL_STRIP) jl_bools(&preview, items, start, end);
        else jl_list(&preview, items, start, end);
        jentry_t *e = xcalloc(1, sizeof *e);
        char *label = xasprintf("%*zu\xe2\x80\xa5%-*zu  ", from, start, to, end - 1);
        jruns_add(&e->runs, label, TUI_TC_DIM);
        free(label);
        jruns_cat(&e->runs, &preview.runs);
        vec_push(out, e);
    }
}

/* arrayEntries: an array's entries as its layout rows them, or index ranges once past 50 rows */
static void js_array_entries(const json_t *items, int level, const jbounds_t *b, jentries_t *out) {
    size_t n = json_len(items);
    jlayout_t o;
    js_layout_of(items, &o);
    size_t unit = o.kind == JL_PACKED ? (size_t)o.per : o.kind == JL_STRIP ? JS_STRIP : 1;
    int digits = js_digits(n ? n - 1 : 0);
    if ((n + unit - 1) / unit > JS_SPLIT) js_ranges(items, &o, out);
    else
        for (size_t start = 0; start < n; start += unit) {
            char *index = xasprintf("%*zu", digits, start);
            if (o.kind == JL_ITEMS) vec_push(out, js_entry(index, TUI_TC_DIM, json_at(items, start), level, b));
            else {
                size_t end = MIN(start + unit, n);
                jline_t line = {.max = SIZE_MAX};
                jl_pushf(&line, TUI_TC_DIM, "%s  ", index);
                if (o.kind == JL_PACKED) jl_cells(&line, &o, start, end);
                else jl_strip(&line, items, start, end);
                jentry_t *e = xcalloc(1, sizeof *e);
                e->runs = line.runs;
                vec_push(out, e);
            }
            free(index);
        }
    jlayout_free(&o);
}

/* entries: a container's entries at `level` (0: the root's), the root's `hidden` keys left out */
static jentries_t js_entries(const json_t *v, int level, const jbounds_t *b, const char *const *hidden) {
    jentries_t out = {0};
    if (json_is_arr(v)) js_array_entries(v, level, b, &out);
    else
        for (size_t i = 0; i < json_len(v); i++)
            if (!(key_in(hidden, v->u.obj.keys[i])))
                vec_push(&out, js_entry(v->u.obj.keys[i], TUI_TC_MUTED, v->u.obj.vals[i], level, b));
    return out;
}

static void js_row(strvec_t *out, const char *lead, const jruns_t *runs) {
    sb_t row = SB_INIT;
    sb_append(&row, lead);
    for (size_t i = 0; i < runs->n; i++) {
        if (runs->v[i].slot == JS_PLAIN) sb_append(&row, sb_cstr(&runs->v[i].text));
        else tui_fg(&row, NULL, (tui_tc_t)runs->v[i].slot, sb_cstr(&runs->v[i].text));
    }
    strvec_push_own(out, sb_detach(&row));
}

typedef struct {
    strvec_t *out;
    size_t start;
    int max, scalar;
    bool cut;
    char *branch, *last, *rail, *gap;
} jdraw_t;

/* draw: `e`'s rows after `lead`, what continues it after `below` */
static void js_draw(jdraw_t *d, const jentry_t *e, const char *lead, const char *below) {
    if ((int)(d->out->n - d->start) >= d->max) {
        d->cut = true;
        return;
    }
    js_row(d->out, lead, &e->runs);
    if (e->has_text) {
        int rest = (int)e->text.n - 1, shown = MIN(rest, MAX(0, d->max - (int)(d->out->n - d->start) - 1));
        char *pad = xasprintf("%s%*s", below, e->indent, "");
        for (int i = 1; i <= shown; i++) {
            char *t = js_text_line(e->text.v[i], d->scalar), *s = tui_fgs(NULL, TUI_TC_SYNTAX_STRING, t);
            strvec_push_own(d->out, xasprintf("%s%s", pad, s));
            free(t), free(s);
        }
        if (shown < rest) {
            d->cut = true;
            char *m = xasprintf("\xe2\x80\xa6(%d more lines)\"", rest - shown), *s = tui_fgs(NULL, TUI_TC_DIM, m);
            strvec_push_own(d->out, xasprintf("%s%s", pad, s));
            free(m), free(s);
        } else {
            char *q = tui_fgs(NULL, TUI_TC_SYNTAX_STRING, "\""), *row = d->out->v[d->out->n - 1];
            d->out->v[d->out->n - 1] = xasprintf("%s%s", row, q);
            free(row), free(q);
        }
        free(pad);
    }
    for (size_t i = 0; e->has_kids && i < e->kids.n; i++) {
        bool last = i + 1 == e->kids.n;
        char *kl = xasprintf("%s%s", below, last ? d->last : d->branch), *kb = xasprintf("%s%s", below, last ? d->gap : d->rail);
        js_draw(d, e->kids.v[i], kl, kb);
        free(kl), free(kb);
    }
}

void tui_json_rows(const json_t *v, const tui_json_limits_t *lim, const char *const *hidden, strvec_t *out, bool *cut) {
    jbounds_t b = {.open = lim->open, .scalar = lim->scalar};
    const char *hook = tui_sym("tree.hook"), *bullet = tui_sym("format.bullet");
    char *hd = tui_fgs(NULL, TUI_TC_DIM, hook), *bd = tui_fgs(NULL, TUI_TC_DIM, bullet);
    char *g_hook = xasprintf("%s ", hd), *g_hook_pad = xasprintf("%*s", tui_visible_width(hook) + 1, ""),
         *g_bullet = xasprintf("%s ", bd), *g_bullet_pad = xasprintf("%*s", tui_visible_width(bullet) + 1, "");
    free(hd), free(bd);
    bool was_cut = false;
    if (!js_container(v)) {
        int slot;
        char *t = js_scalar(v, &slot), *s = tui_truncate_to_width(t, b.scalar, NULL), *c = tui_fgs(NULL, (tui_tc_t)slot, s);
        strvec_push_own(out, xasprintf("%s%s", g_hook, c));
        free(t), free(s), free(c);
    } else {
        char *br = tui_fgs(NULL, TUI_TC_DIM, tui_sym("tree.branch")), *la = tui_fgs(NULL, TUI_TC_DIM, tui_sym("tree.last"));
        jdraw_t d = {.out = out, .start = out->n, .max = lim->rows, .scalar = b.scalar, .branch = xasprintf("%s ", br),
                     .last = xasprintf("%s ", la), .rail = xasprintf("%s  ", tui_sym("tree.vertical")), .gap = xstrdup("   ")};
        free(br), free(la);
        jentries_t top = js_entries(v, 0, &b, hidden);
        if (!top.n && !hidden) {
            char *c = tui_fgs(NULL, TUI_TC_MUTED, json_is_arr(v) ? "[]" : "{}");
            strvec_push_own(out, xasprintf("%s%s", g_hook, c));
            free(c);
        }
        char *below = xasprintf("%s%s", g_hook_pad, g_bullet_pad);
        for (size_t i = 0; i < top.n; i++) {
            char *lead = xasprintf("%s%s", i ? g_hook_pad : g_hook, g_bullet);
            js_draw(&d, top.v[i], lead, below);
            free(lead);
        }
        free(below);
        jentries_free(&top);
        was_cut = d.cut;
        free(d.branch), free(d.last), free(d.rail), free(d.gap);
    }
    free(g_hook), free(g_hook_pad), free(g_bullet), free(g_bullet_pad);
    if (cut) *cut = was_cut;
}

static void paint_json(tui_node_t *n, tui_paint_t *cx, tui_block_t *out) {
    int width = tui_paint_width(cx);
    if (width <= 0) return;
    static const json_t null = {.type = JSON_NULL};
    const json_t *value = pt_prop(n, "value");
    strvec_t rows = {0};
    tui_json_limits_t lim = {.open = (int)json_get_int(tui_node_props(n), "open", 0), .rows = INT_MAX, .scalar = INT_MAX};
    tui_json_rows(value ? value : &null, &lim, NULL, &rows, NULL);
    for (size_t i = 0; i < rows.n; i++) strvec_push_own(&out->rows, tui_truncate_to_width(rows.v[i], width, NULL));
    strvec_free(&rows);
}

void pt_json_init(void) { tui_painter_define("json", paint_json); }
