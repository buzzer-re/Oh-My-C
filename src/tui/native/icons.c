/* icons.c - see icons.h (omp packages/tui/src/native/icons.ts) */
#include "tui/native/icons.h"

/* the bytes of the Private Use Area character at `i`, 0 when it is another one */
static size_t pua(const char *s, size_t n, size_t i) {
    if ((unsigned char)s[i] < 0xee) return 0;
    uint32_t cp;
    int len = utf8_decode(s + i, n - i, &cp);
    bool in = (cp >= 0xe000 && cp <= 0xf8ff) || (cp >= 0xf0000 && cp <= 0xffffd) || (cp >= 0x100000 && cp <= 0x10fffd);
    return in ? (size_t)len : 0;
}

bool tsp_has_icon(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (pua(s, n, i)) return true;
    return false;
}

static bool str_has_icon(const json_t *s) { return json_is_str(s) && tsp_has_icon(s->u.str.s, s->u.str.len); }

/* `s` with the `icon` token, once */
static char *with_icon(const char *s) {
    if (!s || !*s) return xstrdup("icon");
    for (const char *p = s; p; p = strchr(p, ' ')) {
        if (*p == ' ') p++;
        if (strncmp(p, "icon", 4) == 0 && (p[4] == 0 || p[4] == ' ')) return xstrdup(s);
    }
    return xasprintf("%s icon", s);
}

typedef struct {
    json_t *span;
    bool icon;
} piece_t;

static json_t *span_text(const piece_t *p) { return json_get(p->span, "t"); }

static json_t *split_spans(json_t *const *spans, size_t count) {
    VEC(piece_t) pieces = {0};
    for (size_t i = 0; i < count; i++) {
        const json_t *t = json_get(spans[i], "t");
        if (!json_is_str(t)) {
            vec_push(&pieces, ((piece_t){json_clone(spans[i]), false}));
            continue;
        }
        const char *s = t->u.str.s;
        size_t n = t->u.str.len;
        for (size_t at = 0; at < n;) {
            bool icon = pua(s, n, at) > 0;
            size_t end = at, len;
            if (icon) while (end < n && (len = pua(s, n, end))) end += len;
            else while (end < n && !pua(s, n, end)) end++;
            json_t *span = json_clone(spans[i]);
            json_set(span, "t", json_strn(s + at, end - at));
            if (icon) json_set(span, "s", json_str_own(with_icon(json_get_str(spans[i], "s"))));
            vec_push(&pieces, ((piece_t){span, icon}));
            at = end;
        }
    }
    /* the terminal spaces icons itself: drop the one space on each side that padded them */
    for (size_t i = 0; i < pieces.n; i++) {
        if (!pieces.v[i].icon) continue;
        json_t *t = i > 0 && !pieces.v[i - 1].icon ? span_text(&pieces.v[i - 1]) : NULL;
        if (json_is_str(t) && t->u.str.len && t->u.str.s[t->u.str.len - 1] == ' ') t->u.str.s[--t->u.str.len] = 0;
        t = i + 1 < pieces.n && !pieces.v[i + 1].icon ? span_text(&pieces.v[i + 1]) : NULL;
        if (json_is_str(t) && t->u.str.len && t->u.str.s[0] == ' ') memmove(t->u.str.s, t->u.str.s + 1, t->u.str.len--);
    }
    json_t *out = json_arr();
    for (size_t i = 0; i < pieces.n; i++) {
        const json_t *t = span_text(&pieces.v[i]);
        if (json_is_str(t) && t->u.str.len == 0) json_free(pieces.v[i].span);
        else json_push(out, pieces.v[i].span);
    }
    vec_free(&pieces);
    return out;
}

json_t *tsp_icon_text(const json_t *text) {
    if (json_is_str(text)) {
        if (!str_has_icon(text)) return NULL;
        json_t *span = json_obj();
        json_set(span, "t", json_clone(text));
        json_t *out = split_spans(&span, 1);
        json_free(span);
        return out;
    }
    if (!json_is_arr(text)) return NULL;
    for (size_t i = 0; i < text->u.arr.n; i++)
        if (str_has_icon(json_get(text->u.arr.items[i], "t"))) return split_spans(text->u.arr.items, text->u.arr.n);
    return NULL;
}

/* ---------- props ---------- */

/* *copy: `src` to be changed, cloned on the first change */
static json_t *writable(const json_t *src, json_t **copy) {
    if (!*copy) *copy = json_clone(src);
    return *copy;
}

/* the texts under `fields` of every object in the array `items` */
static json_t *icon_items(const json_t *items, const char *const *fields) {
    json_t *out = NULL;
    for (size_t i = 0; json_is_arr(items) && i < items->u.arr.n; i++)
        for (const char *const *f = fields; *f; f++) {
            json_t *t = tsp_icon_text(json_get(items->u.arr.items[i], *f));
            if (t) json_set(json_at(writable(items, &out), i), *f, t);
        }
    return out;
}

static json_t *icon_rows(const json_t *rows) {
    json_t *out = NULL;
    for (size_t i = 0; json_is_arr(rows) && i < rows->u.arr.n; i++) {
        const json_t *cells = json_get(rows->u.arr.items[i], "cells"), *cell;
        const char *col;
        json_obj_foreach(cells, c, col, cell) {
            json_t *t = tsp_icon_text(cell);
            if (t) json_set(json_get(json_at(writable(rows, &out), i), "cells"), col, t);
        }
    }
    return out;
}

static json_t *icon_tree(const json_t *nodes, int depth) {
    json_t *out = NULL;
    for (size_t i = 0; depth < 64 && json_is_arr(nodes) && i < nodes->u.arr.n; i++) {
        const json_t *node = nodes->u.arr.items[i];
        json_t *label = tsp_icon_text(json_get(node, "label"));
        json_t *children = icon_tree(json_get(node, "children"), depth + 1);
        if (label) json_set(json_at(writable(nodes, &out), i), "label", label);
        if (children) json_set(json_at(writable(nodes, &out), i), "children", children);
    }
    return out;
}

json_t *tsp_icon_prop(const char *kind, const char *name, const json_t *val) {
    static const struct {
        const char *kind, *names[4];
    } TEXT_FIELDS[] = {
        {"text", {"spans"}},
        {"shimmer", {"spans"}},
        {"seg", {"spans"}},
        {"card", {"head", "meta"}},
        {"section", {"head"}},
        {"overlay", {"head"}},
        {"rule", {"label"}},
        {"spinner", {"label"}},
        {"progress", {"label"}},
        {"list", {"empty"}},
        {"item", {"label", "detail", "value"}},
        {"editor", {"prompt"}},
        {"input", {"prompt"}},
    };
    if (!json_is_str(val) && !json_is_arr(val)) return NULL;
    for (size_t i = 0; i < ARRAY_LEN(TEXT_FIELDS); i++) {
        if (strcmp(TEXT_FIELDS[i].kind, kind) != 0) continue;
        for (const char *const *f = TEXT_FIELDS[i].names; *f; f++)
            if (strcmp(*f, name) == 0) return tsp_icon_text(val);
        return NULL;
    }
    if (strcmp(name, "items") == 0) {
        if (strcmp(kind, "tabs") == 0) return icon_items(val, (const char *const[]){"label", NULL});
        if (strcmp(kind, "kv") == 0) return icon_items(val, (const char *const[]){"k", "v", NULL});
    }
    if (strcmp(kind, "table") == 0) {
        if (strcmp(name, "cols") == 0) return icon_items(val, (const char *const[]){"head", NULL});
        if (strcmp(name, "rows") == 0) return icon_rows(val);
    }
    if (strcmp(kind, "tree") == 0 && strcmp(name, "nodes") == 0) return icon_tree(val, 0);
    return NULL;
}
