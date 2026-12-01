/* yaml_edit.c - edit a hand-written YAML config in place (port of omp config/yaml-reconcile.ts, 0e1843250f /
 * 57807065bb). Only the entries whose value changed are rewritten; everything else keeps its comments, quoting, blank
 * lines, key order, indentation and list style. omp edits the `yaml` package's document model and re-prints it; omc
 * edits the block-mapping lines directly, with the same observable rules for config files: an inline comment keeps
 * one space before its `#`, a scalar replaced by a scalar keeps its quoting and comment, a changed list or a value
 * that changes shape is re-emitted whole in the file's block style (indent width and list indentation detected from
 * the first nested mapping and the first block list), new keys go after the last entry of their mapping, and a
 * removed key loses its lines. Anything the line editor cannot follow (flow or complex keys, a key spelled as a
 * non-string, a result that does not parse back to the target) makes yaml_reconcile return NULL, and the caller
 * serializes the whole file as before. */
#include "text/yaml.h"

#include <ctype.h>

#define MAX_DEPTH 64

typedef enum { V_EMPTY, V_INLINE, V_MAP, V_SEQ, V_BLOCKSTR } vkind_t;

typedef struct ent ent_t;
typedef VEC(ent_t *) ents_t;

struct ent {
    int indent;      /* column of the key */
    size_t line;     /* the key's line */
    size_t end;      /* end of the entry's lines (exclusive), trailing blanks and sibling comments trimmed */
    size_t ext;      /* end before trimming (children scan) */
    char *key;       /* decoded key */
    char *key_text;  /* the key as written */
    bool nonstring;  /* a plain key that reads as a number, boolean or null */
    vkind_t vk;
    size_t vstart, vend; /* V_INLINE: the value's bytes on the key line (comment excluded) */
    size_t cstart;       /* the inline comment's `#` (0 = none) */
    char quote;          /* V_INLINE: '"' / '\'' when the value is a quoted scalar */
    bool scalar;         /* V_INLINE: a plain or quoted scalar (not flow, alias, anchor or tag) */
    ents_t kids;         /* V_MAP */
};

typedef struct {
    strvec_t lines;
    int step;      /* detected indent width */
    bool seq_in;   /* detected: block lists indented under their key */
    bool fail;
    /* edits: replace lines [a, b) with `text` lines (NULL text: delete); applied from the bottom up */
    struct edit {
        size_t a, b;
        char *text;
    } *edits;
    size_t nedits, capedits;
} ctx_t;

static void ent_free(ent_t *e) {
    if (!e) return;
    for (size_t i = 0; i < e->kids.n; i++) ent_free(e->kids.v[i]);
    vec_free(&e->kids);
    free(e->key);
    free(e->key_text);
    free(e);
}

static void ents_free(ents_t *v) {
    for (size_t i = 0; i < v->n; i++) ent_free(v->v[i]);
    vec_free(v);
}

static int indent_of(const char *l) {
    int n = 0;
    while (l[n] == ' ') n++;
    return n;
}

static bool blank_or_comment(const char *l) {
    const char *p = l;
    while (*p == ' ') p++;
    return !*p || *p == '#';
}

static bool seq_item(const char *l) {
    const char *p = l + indent_of(l);
    return p[0] == '-' && (p[1] == ' ' || p[1] == 0);
}

/* the start of an inline comment in `s` from `from` (a `#` after whitespace, outside quotes), else 0 */
static size_t comment_at(const char *s, size_t from) {
    char q = 0;
    for (size_t i = from; s[i]; i++) {
        char c = s[i];
        if (q) {
            if (q == '"' && c == '\\' && s[i + 1]) i++;
            else if (c == q) {
                if (q == '\'' && s[i + 1] == '\'') i++;
                else q = 0;
            }
            continue;
        }
        if ((c == '"' || c == '\'') && (i == from || s[i - 1] == ' ' || s[i - 1] == '[' || s[i - 1] == '{' || s[i - 1] == ','))
            q = c;
        else if (c == '#' && i > from && (s[i - 1] == ' ' || s[i - 1] == '\t'))
            return i;
    }
    return 0;
}

/* parse `key:` at s; *kend = index of the ':' */
static bool parse_key(const char *s, char **key, char **text, bool *nonstring, size_t *colon) {
    size_t i = 0;
    *nonstring = false;
    if (s[0] == '"' || s[0] == '\'') {
        char q = s[0];
        for (i = 1; s[i]; i++) {
            if (q == '"' && s[i] == '\\' && s[i + 1]) i++;
            else if (s[i] == q) {
                if (q == '\'' && s[i + 1] == '\'') i++;
                else break;
            }
        }
        if (s[i] != q) return false;
        i++;
        while (s[i] == ' ') i++;
        if (s[i] != ':' || (s[i + 1] && s[i + 1] != ' ')) return false;
        *text = xstrndup(s, i);
        size_t tl = strlen(*text);
        while (tl && (*text)[tl - 1] == ' ') (*text)[--tl] = 0;
        char *doc = xasprintf("%s: x", *text);
        json_t *j = yaml_parse(doc, strlen(doc), NULL);
        free(doc);
        if (!json_is_obj(j) || json_len(j) != 1) {
            json_free(j);
            free(*text);
            return false;
        }
        *key = xstrdup(j->u.obj.keys[0]);
        json_free(j);
        *colon = i;
        return true;
    }
    if (strchr("?[{&*!|>%@`-", s[0]) && !(s[0] == '-' && s[1] && s[1] != ' ')) return false;
    for (i = 0; s[i]; i++)
        if (s[i] == ':' && (s[i + 1] == ' ' || s[i + 1] == 0)) break;
        else if (s[i] == '#' && i && s[i - 1] == ' ') return false;
    if (s[i] != ':' || i == 0) return false;
    size_t e = i;
    while (e && s[e - 1] == ' ') e--;
    *text = xstrndup(s, e);
    *key = xstrdup(*text);
    json_t *v = yaml_parse(*text, strlen(*text), NULL);
    *nonstring = !json_is_str(v);
    json_free(v);
    *colon = i;
    return true;
}

static void parse_map(ctx_t *c, size_t from, size_t to, ents_t *out, int depth);

/* the first content line in [from, to), else `to` */
static size_t next_content(ctx_t *c, size_t from, size_t to) {
    while (from < to && blank_or_comment(c->lines.v[from])) from++;
    return from;
}

static void parse_map(ctx_t *c, size_t from, size_t to, ents_t *out, int depth) {
    if (depth > MAX_DEPTH) {
        c->fail = true;
        return;
    }
    size_t i = next_content(c, from, to);
    if (i >= to) return;
    int ind = indent_of(c->lines.v[i]);
    while (i < to && !c->fail) {
        const char *l = c->lines.v[i];
        if (l[indent_of(l)] == '\t') {
            c->fail = true;
            return;
        }
        if (indent_of(l) != ind || seq_item(l)) {
            c->fail = true;
            return;
        }
        ent_t *e = xcalloc(1, sizeof *e);
        e->indent = ind;
        e->line = i;
        size_t colon;
        if (!parse_key(l + ind, &e->key, &e->key_text, &e->nonstring, &colon)) {
            free(e);
            c->fail = true;
            return;
        }
        colon += ind;
        /* the entry runs to the next content line at or above its indent that is not a list item of its own */
        size_t j = i + 1, last = i + 1;
        while (j < to) {
            const char *m = c->lines.v[j];
            if (!blank_or_comment(m)) {
                int mi = indent_of(m);
                if (mi < ind || (mi == ind && !seq_item(m))) break;
                last = j + 1;
            } else if (indent_of(m) > ind && m[indent_of(m)] == '#') {
                last = j + 1; /* a deeper comment belongs to this entry */
            }
            j++;
        }
        e->ext = j;
        e->end = last;
        size_t vs = colon + 1;
        while (l[vs] == ' ') vs++;
        size_t cm = comment_at(l, vs);
        size_t ve = cm ? cm : strlen(l);
        while (ve > vs && (l[ve - 1] == ' ' || l[ve - 1] == '\t')) ve--;
        if (ve > vs) {
            char first = l[vs];
            if (first == '|' || first == '>') e->vk = V_BLOCKSTR;
            else {
                e->vk = V_INLINE;
                e->vstart = vs;
                e->vend = ve;
                e->cstart = cm;
                e->scalar = !strchr("[{&*!", first);
                if (first == '"' || first == '\'') e->quote = first;
            }
        } else {
            e->cstart = cm;
            size_t k = next_content(c, i + 1, e->end);
            if (k >= e->end) e->vk = V_EMPTY;
            else if (seq_item(c->lines.v[k])) e->vk = V_SEQ;
            else {
                e->vk = V_MAP;
                parse_map(c, i + 1, e->end, &e->kids, depth + 1);
            }
        }
        vec_push(out, e);
        i = next_content(c, j, to);
        if (i < to && indent_of(c->lines.v[i]) < ind) {
            c->fail = true;
            return;
        }
    }
}

/* detectBlockStyle: the first nested mapping's step and the first block list's placement */
static void detect_style(ctx_t *c, const ents_t *v, bool *have_step, bool *have_seq) {
    for (size_t i = 0; i < v->n && !(*have_step && *have_seq); i++) {
        const ent_t *e = v->v[i];
        if (e->vk == V_MAP && !*have_step && e->kids.n) {
            int step = e->kids.v[0]->indent - e->indent;
            if (step > 0) {
                c->step = step;
                *have_step = true;
            }
        }
        if (e->vk == V_SEQ && !*have_seq) {
            size_t k = next_content(c, e->line + 1, e->end);
            c->seq_in = indent_of(c->lines.v[k]) > e->indent;
            *have_seq = true;
        }
        if (e->vk == V_MAP) detect_style(c, &e->kids, have_step, have_seq);
    }
}

/* ---------- emission ---------- */

static void spaces(sb_t *b, int n) {
    for (int i = 0; i < n; i++) sb_putc(b, ' ');
}

/* one-line scalar text in omc's YAML style (NULL for a multi-line block) */
static char *scalar_text(const json_t *v) {
    char *d = yaml_dump(v);
    size_t n = strlen(d);
    while (n && d[n - 1] == '\n') d[--n] = 0;
    if (strchr(d, '\n')) {
        free(d);
        return NULL;
    }
    return d;
}

static bool emit_value(ctx_t *c, sb_t *b, const json_t *v, int indent);

static bool emit_kv(ctx_t *c, sb_t *b, const char *key_text, const json_t *v, int indent, bool first_inline) {
    if (!first_inline) spaces(b, indent);
    sb_append(b, key_text);
    sb_putc(b, ':');
    if ((json_is_obj(v) && json_len(v)) || (json_is_arr(v) && json_len(v))) {
        sb_putc(b, '\n');
        return emit_value(c, b, v, json_is_obj(v) ? indent + c->step : indent + (c->seq_in ? c->step : 0));
    }
    char *t = scalar_text(v);
    if (!t) return false;
    sb_appendf(b, " %s\n", t);
    free(t);
    return true;
}

static bool emit_item(ctx_t *c, sb_t *b, const json_t *v, int indent) {
    spaces(b, indent);
    sb_append(b, "- ");
    if (json_is_obj(v) && json_len(v)) {
        for (size_t i = 0; i < v->u.obj.n; i++) {
            json_t *k = json_str(v->u.obj.keys[i]);
            char *kt = scalar_text(k);
            json_free(k);
            bool ok = kt && emit_kv(c, b, kt, v->u.obj.vals[i], indent + 2, i == 0);
            free(kt);
            if (!ok) return false;
        }
        return true;
    }
    if (json_is_arr(v) && json_len(v)) return false; /* nested inline lists: leave to the full serializer */
    char *t = scalar_text(v);
    if (!t) return false;
    sb_appendf(b, "%s\n", t);
    free(t);
    return true;
}

static bool emit_value(ctx_t *c, sb_t *b, const json_t *v, int indent) {
    if (json_is_obj(v)) {
        for (size_t i = 0; i < v->u.obj.n; i++) {
            json_t *k = json_str(v->u.obj.keys[i]);
            char *kt = scalar_text(k);
            json_free(k);
            bool ok = kt && emit_kv(c, b, kt, v->u.obj.vals[i], indent, false);
            free(kt);
            if (!ok) return false;
        }
        return true;
    }
    for (size_t i = 0; i < json_len(v); i++)
        if (!emit_item(c, b, json_at(v, i), indent)) return false;
    return true;
}

static void add_edit(ctx_t *c, size_t a, size_t b, char *text) {
    if (c->nedits == c->capedits) {
        c->capedits = c->capedits ? c->capedits * 2 : 16;
        c->edits = xrealloc(c->edits, c->capedits * sizeof *c->edits);
    }
    c->edits[c->nedits++] = (struct edit){a, b, text};
}

/* a scalar in the quoting style of the value it replaces */
static char *requote(const json_t *v, char quote) {
    if (!json_is_str(v) || !quote) return scalar_text(v);
    if (quote == '\'') {
        if (strchr(json_sv(v), '\n')) return scalar_text(v);
        sb_t b = SB_INIT;
        sb_putc(&b, '\'');
        for (const char *p = json_sv(v); *p; p++) {
            if (*p == '\'') sb_putc(&b, '\'');
            sb_putc(&b, *p);
        }
        sb_putc(&b, '\'');
        return sb_detach(&b);
    }
    return json_dump(v, 0);
}

static const ent_t *find_ent(const ents_t *v, const char *key) {
    for (size_t i = 0; i < v->n; i++)
        if (str_eq(v->v[i]->key, key)) return v->v[i];
    return NULL;
}

/* reconcileMap: edit `ents` (a block mapping at `indent`, whose lines end at `map_end`) from `base` to `target` */
static void reconcile_map(ctx_t *c, const ents_t *ents, int indent, size_t map_end, const json_t *base, const json_t *target,
                          int depth) {
    if (depth > MAX_DEPTH) {
        c->fail = true;
        return;
    }
    strvec_t keys = {0};
    for (size_t i = 0; i < json_len(base) && json_is_obj(base); i++) strvec_push(&keys, base->u.obj.keys[i]);
    for (size_t i = 0; i < json_len(target) && json_is_obj(target); i++)
        if (!strvec_contains(&keys, target->u.obj.keys[i])) strvec_push(&keys, target->u.obj.keys[i]);
    size_t insert_at = ents->n ? ents->v[ents->n - 1]->end : map_end;
    sb_t appended = SB_INIT;
    for (size_t k = 0; k < keys.n && !c->fail; k++) {
        const char *key = keys.v[k];
        const json_t *before = json_get(base, key), *value = json_get(target, key);
        if (before && value && json_equal(before, value)) continue;
        const ent_t *e = find_ent(ents, key);
        /* a key to change that the file spells as a number, boolean or null cannot be edited by its string name */
        if ((before && !e) || (e && e->nonstring)) {
            c->fail = true;
            break;
        }
        if (!value) {
            add_edit(c, e->line, e->end, NULL);
        } else if (e && json_is_obj(value) && json_is_obj(before) && e->vk == V_MAP) {
            reconcile_map(c, &e->kids, e->kids.n ? e->kids.v[0]->indent : e->indent + c->step, e->end, before, value, depth + 1);
        } else if (e && e->vk == V_INLINE && e->scalar && !json_is_obj(value) && !json_is_arr(value)) {
            /* a scalar for a scalar: the node keeps its quoting and comment */
            char *t = requote(value, e->quote);
            if (!t) {
                c->fail = true;
                break;
            }
            const char *l = c->lines.v[e->line];
            sb_t b = SB_INIT;
            sb_appendn(&b, l, e->vstart);
            sb_append(&b, t);
            if (e->cstart) sb_appendf(&b, " %s", l + e->cstart);
            sb_putc(&b, '\n');
            free(t);
            add_edit(c, e->line, e->line + 1, sb_detach(&b));
        } else if (e) {
            sb_t b = SB_INIT;
            if (!emit_kv(c, &b, e->key_text, value, e->indent, false)) {
                sb_free(&b);
                c->fail = true;
                break;
            }
            add_edit(c, e->line, e->end, sb_detach(&b));
        } else {
            json_t *kj = json_str(key);
            char *kt = scalar_text(kj);
            json_free(kj);
            if (!kt || !emit_kv(c, &appended, kt, value, indent, false)) c->fail = true;
            free(kt);
        }
    }
    if (appended.len) add_edit(c, insert_at, insert_at, sb_detach(&appended));
    else sb_free(&appended);
    strvec_free(&keys);
}

/* inline comments keep one space before their `#`, as the document printer writes them */
static void normalize_comments(ctx_t *c, const ents_t *v) {
    for (size_t i = 0; i < v->n; i++) {
        ent_t *e = v->v[i];
        if (e->cstart) {
            char *l = c->lines.v[e->line];
            size_t ve = e->cstart;
            while (ve > 0 && (l[ve - 1] == ' ' || l[ve - 1] == '\t')) ve--;
            char *n = xasprintf("%.*s %s", (int)ve, l, l + e->cstart);
            size_t shift = strlen(l) - strlen(n);
            free(c->lines.v[e->line]);
            c->lines.v[e->line] = n;
            e->cstart -= shift;
        }
        normalize_comments(c, &e->kids);
    }
}

static int cmp_edit(const void *a, const void *b) {
    const struct edit *x = a, *y = b;
    if (x->a != y->a) return x->a > y->a ? -1 : 1;
    return x->b > y->b ? -1 : x->b < y->b ? 1 : 0;
}

char *yaml_reconcile(const char *source, const json_t *target) {
    if (!source || !json_is_obj(target)) return NULL;
    json_t *base = yaml_parse(source, strlen(source), NULL);
    if (!base) return NULL;
    if (json_is_null(base)) {
        json_free(base);
        base = json_obj();
    }
    if (!json_is_obj(base)) {
        json_free(base);
        return NULL;
    }
    if (json_equal(base, target)) {
        json_free(base);
        return xstrdup(source);
    }
    ctx_t c = {.lines = str_split_lines(source, strlen(source)), .step = 2, .seq_in = true};
    /* a document marker, directive or a top-level non-mapping is left to the full serializer */
    for (size_t i = 0; i < c.lines.n && !c.fail; i++) {
        const char *l = c.lines.v[i];
        if (!strncmp(l, "---", 3) || !strncmp(l, "...", 3) || l[0] == '%') c.fail = true;
    }
    ents_t root = {0};
    if (!c.fail) parse_map(&c, 0, c.lines.n, &root, 0);
    char *out = NULL;
    if (!c.fail) {
        bool hs = false, hq = false;
        detect_style(&c, &root, &hs, &hq);
        normalize_comments(&c, &root);
        size_t end = c.lines.n;
        while (end > 0 && blank_or_comment(c.lines.v[end - 1]) && !strchr(c.lines.v[end - 1], '#')) end--;
        reconcile_map(&c, &root, root.n ? root.v[0]->indent : 0, end, base, target, 0);
    }
    if (!c.fail) {
        qsort(c.edits, c.nedits, sizeof *c.edits, cmp_edit);
        strvec_t lines = c.lines;
        c.lines = (strvec_t){0};
        for (size_t i = 0; i < c.nedits; i++) {
            struct edit *ed = &c.edits[i];
            strvec_t repl = ed->text ? str_split_lines(ed->text, strlen(ed->text)) : (strvec_t){0};
            if (repl.n && ed->text[strlen(ed->text) - 1] == '\n' && !*repl.v[repl.n - 1]) free(repl.v[--repl.n]);
            strvec_t next = {0};
            for (size_t k = 0; k < ed->a && k < lines.n; k++) strvec_push(&next, lines.v[k]);
            for (size_t k = 0; k < repl.n; k++) strvec_push(&next, repl.v[k]);
            for (size_t k = ed->b; k < lines.n; k++) strvec_push(&next, lines.v[k]);
            strvec_free(&repl);
            strvec_free(&lines);
            lines = next;
        }
        while (lines.n && !*lines.v[lines.n - 1]) free(lines.v[--lines.n]);
        sb_t b = SB_INIT;
        for (size_t i = 0; i < lines.n; i++) sb_appendf(&b, "%s\n", lines.v[i]);
        strvec_free(&lines);
        out = sb_detach(&b);
        /* the result must read back as the target */
        json_t *re = yaml_parse(out, strlen(out), NULL);
        if (json_is_null(re)) {
            json_free(re);
            re = json_obj();
        }
        if (!json_equal(re, target)) {
            free(out);
            out = NULL;
        }
        json_free(re);
    }
    for (size_t i = 0; i < c.nedits; i++) free(c.edits[i].text);
    free(c.edits);
    strvec_free(&c.lines);
    ents_free(&root);
    json_free(base);
    return out;
}
