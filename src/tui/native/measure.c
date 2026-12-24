/* measure.c - see measure.h (omp packages/tui/src/native/measure.ts, and the row count of term/painters/json.ts) */
#include "tui/native/measure.h"

#include <math.h>

/* leaf images, media and charts: a fixed guess, since their height is the terminal's choice */
#define GRAPHIC_ROWS 8
/* nesting deeper than this is not measured */
#define MAX_DEPTH 64

typedef struct {
    const tsp_measured_t *m;
    int cols;
} measure_t;

static int measure(const measure_t *c, const void *node, int cap, int depth);

static int sum(const measure_t *c, const void *node, int cap, int depth) {
    int rows = 0;
    size_t n = c->m->count(node);
    for (size_t i = 0; i < n && rows < cap; i++) rows += measure(c, c->m->at(node, i), cap - rows, depth + 1);
    return rows;
}

static int tallest(const measure_t *c, const void *node, int cap, int depth) {
    int rows = 0;
    size_t n = c->m->count(node);
    for (size_t i = 0; i < n; i++) rows = MAX(rows, measure(c, c->m->at(node, i), cap, depth + 1));
    return rows;
}

/* rows of a text, one per line, or wrapped at the surface width */
static int text_rows(const char *s, size_t n, bool wrap, int cols, int cap) {
    if (n == 0) return 0;
    int rows = 0;
    for (size_t at = 0; rows < cap;) {
        const char *nl = memchr(s + at, '\n', n - at);
        size_t end = nl ? (size_t)(nl - s) : n;
        int lines = 1;
        if (wrap && end - at > (size_t)cols) {
            char *line = xstrndup(s + at, end - at);
            size_t width = str_display_width(line);
            free(line);
            size_t need = (width + (size_t)cols - 1) / (size_t)cols;
            lines = need > (size_t)cap ? cap : MAX(1, (int)need);
        }
        rows += lines;
        if (!nl) break;
        at = end + 1;
    }
    return MIN(rows, cap);
}

static int str_rows(const json_t *text, bool wrap, int cols, int cap) {
    return json_is_str(text) ? text_rows(text->u.str.s, text->u.str.len, wrap, cols, cap) : 0;
}

static int span_rows(const json_t *spans, bool wrap, int cols, int cap) {
    sb_t b = SB_INIT;
    json_t *run;
    json_arr_foreach(spans, i, run) {
        const json_t *t = json_get(run, "t");
        if (json_is_str(t)) sb_appendn(&b, t->u.str.s, t->u.str.len);
    }
    int rows = text_rows(sb_cstr(&b), b.len, wrap, cols, cap);
    sb_free(&b);
    return rows;
}

static bool has_text(const json_t *text) {
    if (json_is_str(text)) return text->u.str.len > 0;
    json_t *run;
    json_arr_foreach(text, i, run) if (json_len(json_get(run, "t")) > 0) return true;
    return false;
}

static int clamp(double v, int cap) { return v >= cap ? cap : v > 0 ? (int)v : 0; }

/* a number of lines given as a prop, else `cap` */
static int lines_or(const json_t *v, int cap) { return json_is_num(v) ? clamp(ceil(v->u.num.d), cap) : cap; }

/* the height of a `{ h: "Nlines" }` pair, or -1: fractions and widths say nothing about rows */
static int extent_lines(const json_t *v) {
    const char *h = json_get_str(v, "h");
    if (!h || !str_ends(h, "lines")) return -1;
    char *end;
    double lines = strtod(h, &end);
    return end == h || !isfinite(lines) ? -1 : clamp(ceil(lines), INT32_MAX / 2);
}

static int count_rows(const json_t *v, int cap) { return json_is_arr(v) ? clamp((double)v->u.arr.n, cap) : 0; }

static int tree_rows(const json_t *nodes, int cap, int depth) {
    int rows = 0;
    json_t *node;
    json_arr_foreach(nodes, i, node) {
        if (rows >= cap || depth > MAX_DEPTH) break;
        rows++;
        if (json_get_bool(node, "open", false)) rows += tree_rows(json_get(node, "children"), cap - rows, depth + 1);
    }
    return MIN(rows, cap);
}

/* ---------- the `json` kind: rows of its tree ---------- */

#define JSON_INLINE 60 /* characters a container's one-line form may take to stay on its entry's row */
#define JSON_LIST 10   /* items an array lists one per row before its scalars pack or strip */
#define JSON_SPLIT 50  /* rows a level lists before it groups them into at most JSON_FAN index ranges */
#define JSON_FAN 10

static bool container(const json_t *v) { return json_is_arr(v) || json_is_obj(v); }

/* the characters of a scalar as JSON text */
static size_t scalar_len(const json_t *v) {
    if (json_is_str(v) && v->u.str.len > 4 * JSON_INLINE) return v->u.str.len / 4;
    char *s = json_dump_js(v);
    size_t n = utf8_strlen(s);
    free(s);
    return n;
}

/* the characters of the one-line form, counted until they pass JSON_INLINE */
static size_t inline_len(const json_t *v, int depth) {
    if (!container(v)) return scalar_len(v);
    size_t len = 2, n = json_len(v);
    for (size_t i = 0; i < n && len <= JSON_INLINE && depth <= MAX_DEPTH; i++) {
        if (i) len += 2;
        if (json_is_obj(v)) {
            const char *key = v->u.obj.keys[i];
            len += utf8_strlen(key) + 2;
            if (!*key || key[strspn(key, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_$-")]) len += 2;
            len += inline_len(v->u.obj.vals[i], depth + 1);
        } else {
            len += inline_len(v->u.arr.items[i], depth + 1);
        }
    }
    return len;
}

static int json_entries(const json_t *v, int level, double open, int cap);

static int json_entry(const json_t *item, int level, double open, int cap) {
    if (container(item)) {
        if (level >= open || level > MAX_DEPTH || inline_len(item, 0) <= JSON_INLINE) return 1;
        return 1 + json_entries(item, level + 1, open, cap - 1);
    }
    return json_is_str(item) ? clamp(1 + (double)str_count(item->u.str.s, "\n"), cap) : 1;
}

static int json_entries(const json_t *v, int level, double open, int cap) {
    int rows = 0;
    size_t n = json_len(v), unit = 1;
    if (json_is_arr(v) && n > JSON_LIST) {
        bool strip = true, packed = true;
        size_t widest = 0;
        for (size_t i = 0; i < n && (strip || packed); i++) {
            const json_t *item = v->u.arr.items[i];
            strip = strip && json_is_bool(item);
            size_t w = 0;
            if (container(item) || (json_is_str(item) && strchr(item->u.str.s, '\n')) || (w = scalar_len(item)) > 14) packed = false;
            widest = MAX(widest, w);
        }
        unit = strip ? 50 : !packed ? 1 : widest <= 6 ? 10 : 5;
        if ((n + unit - 1) / unit > JSON_SPLIT) {
            size_t size = 1;
            while ((n + size - 1) / size > JSON_FAN) size *= 10;
            return MIN(cap, (int)((n + size - 1) / size));
        }
        if (unit > 1) return MIN(cap, (int)((n + unit - 1) / unit));
    }
    for (size_t i = 0; i < n && rows < cap; i++)
        rows += json_entry(json_is_arr(v) ? v->u.arr.items[i] : v->u.obj.vals[i], level, open, cap - rows);
    return MIN(rows, cap);
}

/* ---------- kinds ---------- */

static int kind_rows(const measure_t *c, const void *node, int cap, int depth) {
    const char *k = c->m->kind(node);
#define P(name) c->m->prop(node, name)
#define IS(name) (strcmp(k, name) == 0)
    /* scrollers of their own: they take whatever height they get */
    if (IS("picker") || IS("prefs")) return cap;
    if (IS("row")) return tallest(c, node, cap, depth);
    /* one page shows at a time: the tab strip, then the tallest page */
    if (IS("tabs")) return 1 + tallest(c, node, cap - 1, depth);
    if (IS("card") || IS("section")) {
        int head = P("head") ? 1 : 0;
        int body = sum(c, node, cap - head, depth);
        if (!json_truthy(P("collapsed"))) return head + body;
        const json_t *preview = IS("card") ? json_get(P("preview"), "lines") : NULL;
        return head + MIN(json_is_num(preview) ? lines_or(preview, body) : 0, body);
    }
    if (IS("text")) {
        bool wrap = !str_eq(json_sv(P("wrap")), "none") && !P("truncate");
        int lines = lines_or(P("lines"), cap);
        const json_t *text = P("text");
        return json_is_str(text) ? str_rows(text, wrap, c->cols, lines) : span_rows(P("spans"), wrap, c->cols, lines);
    }
    if (IS("md") || IS("editor") || IS("input")) return str_rows(P("text"), true, c->cols, cap);
    if (IS("code") || IS("diff")) return str_rows(P("text"), false, c->cols, cap);
    if (IS("ansi")) {
        if (json_truthy(P("follow"))) return cap;
        return str_rows(P("text"), false, c->cols, lines_or(json_get(P("preview"), "lines"), cap));
    }
    if (IS("rows")) return count_rows(P("lines"), cap);
    if (IS("kv")) return count_rows(P("items"), cap);
    if (IS("table")) return MIN(cap, 1 + count_rows(P("rows"), cap));
    if (IS("tree")) return tree_rows(P("nodes"), cap, 0);
    if (IS("json")) {
        const json_t *v = P("value"), *open = P("open");
        if (!container(v) || json_len(v) == 0) return MIN(cap, 1);
        return json_entries(v, 0, json_is_num(open) ? open->u.num.d : 0, cap);
    }
    if (IS("checklist")) {
        int rows = 0;
        json_t *phase;
        json_arr_foreach(P("phases"), i, phase) {
            if (rows >= cap) break;
            rows += 1 + (json_get_bool(phase, "collapsed", false) ? 0 : count_rows(json_get(phase, "items"), cap));
        }
        return MIN(cap, rows);
    }
    if (IS("list")) {
        const json_t *max = P("max");
        return sum(c, node, lines_or(json_is_num(max) ? max : json_get(max, "lines"), cap), depth);
    }
    if (IS("item")) return (has_text(P("detail")) ? 2 : 1) + sum(c, node, cap, depth);
    if (IS("image") || IS("media") || IS("web")) return MIN(cap, GRAPHIC_ROWS);
    if (IS("tool") || IS("agent")) return 1 + sum(c, node, cap - 1, depth);
    /* containers stack their children; leaves (badges, keys, buttons, meters) take a row */
    return c->m->count(node) ? sum(c, node, cap, depth) : 1;
#undef P
#undef IS
}

static int measure(const measure_t *c, const void *node, int cap, int depth) {
    if (cap <= 0 || depth > MAX_DEPTH) return 0;
    if (strcmp(c->m->kind(node), "chart") == 0) return MIN(cap, GRAPHIC_ROWS);
    if (json_truthy(c->m->prop(node, "hidden"))) return 0;
    int max = extent_lines(c->m->prop(node, "max")), min = extent_lines(c->m->prop(node, "min"));
    int own = kind_rows(c, node, max < 0 ? cap : MIN(cap, max), depth);
    return MIN(cap, MAX(own, min));
}

int tsp_estimate_rows(const tsp_measured_t *m, const void *root, int cols, int limit) {
    measure_t c = {m, MAX(1, cols)};
    return measure(&c, root, limit, 0);
}
