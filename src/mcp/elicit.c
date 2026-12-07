/* elicit.c - MCP form-mode elicitation (see elicit.h). */
#include "elicit.h"

#include "text/htmlform.h"

#include <ctype.h>
#include <math.h>

/* Label of a select's empty choice: no answer yet, or none for an optional field. */
#define NO_ANSWER_LABEL "\xe2\x80\x94"

static double numv(const json_t *v) { return v->is_int ? (double)v->u.num.i : v->u.num.d; }

static void js_num(sb_t *b, double d) {
    if (isnan(d)) sb_append(b, "NaN");
    else if (isinf(d)) sb_append(b, d < 0 ? "-Infinity" : "Infinity");
    else json_js_num_sb(b, d);
}

/* Bun.escapeHTML */
static void esc_n(sb_t *b, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        switch (s[i]) {
        case '&': sb_append(b, "&amp;"); break;
        case '<': sb_append(b, "&lt;"); break;
        case '>': sb_append(b, "&gt;"); break;
        case '"': sb_append(b, "&quot;"); break;
        case '\'': sb_append(b, "&#x27;"); break;
        default: sb_putc(b, s[i]);
        }
    }
}

static void esc(sb_t *b, const char *s) { esc_n(b, s ? s : "", s ? strlen(s) : 0); }

/* ======================================================================== */
/* decoding (MCPElicitRequest)                                              */
/* ======================================================================== */

/* what a value is, as a type error states it */
static void was(sb_t *b, const json_t *v) {
    if (!v) sb_append(b, "missing");
    else if (json_is_str(v)) json_js_quote_sb(b, json_sv(v), strlen(json_sv(v)));
    else if (json_is_num(v)) js_num(b, numv(v));
    else if (json_is_bool(v)) sb_append(b, v->u.b ? "true" : "false");
    else if (json_is_null(v)) sb_append(b, "null");
    else sb_append(b, json_is_arr(v) ? "an array" : "an object");
}

typedef struct {
    sb_t why; /* the first problem, "<path> must be <expected> (was <actual>)" */
} dec_t;

static bool dec_fail(dec_t *d, const char *path, const char *expected, const json_t *actual) {
    if (d->why.len) return false;
    sb_appendf(&d->why, "%s must be %s (was ", path, expected);
    was(&d->why, actual);
    sb_putc(&d->why, ')');
    return false;
}

static bool str_list(const json_t *v) {
    if (!json_is_arr(v)) return false;
    const json_t *x;
    json_arr_foreach(v, i, x) if (!json_is_str(x)) return false;
    return true;
}

/* copy an optional key of `src` into `dst` when `ok` accepts it; a present value it rejects fails the decode */
static bool opt(dec_t *d, json_t *dst, const json_t *src, const char *path, const char *key, const char *expected,
                bool (*ok)(const json_t *)) {
    const json_t *v = json_get(src, key);
    if (!v) return true;
    if (!ok(v)) {
        char *p = xasprintf("%s.%s", path, key);
        dec_fail(d, p, expected, v);
        free(p);
        return false;
    }
    json_set(dst, key, json_clone(v));
    return true;
}

static bool is_str_v(const json_t *v) { return json_is_str(v); }
static bool is_num_v(const json_t *v) { return json_is_num(v); }
static bool is_bool_v(const json_t *v) { return json_is_bool(v); }
static bool is_format_v(const json_t *v) {
    const char *s = json_sv(v);
    return s && (!strcmp(s, "email") || !strcmp(s, "uri") || !strcmp(s, "date") || !strcmp(s, "date-time"));
}

/* ElicitChoice[]: {const: string, title?: string} */
static bool choices_of(dec_t *d, json_t *dst, const json_t *src, const char *path, const char *key) {
    const json_t *v = json_get(src, key);
    if (!v) return true;
    char *p = xasprintf("%s.%s", path, key);
    if (!json_is_arr(v)) {
        dec_fail(d, p, "an array", v);
        free(p);
        return false;
    }
    json_t *out = json_arr();
    const json_t *c;
    json_arr_foreach(v, i, c) {
        char *cp = xasprintf("%s[%zu]", p, i);
        bool good = json_is_obj(c) ? true : dec_fail(d, cp, "an object", c);
        if (good && !json_is_str(json_get(c, "const"))) {
            char *k = xasprintf("%s.const", cp);
            good = dec_fail(d, k, "a string", json_get(c, "const"));
            free(k);
        }
        if (good && json_get(c, "title") && !json_is_str(json_get(c, "title"))) {
            char *k = xasprintf("%s.title", cp);
            good = dec_fail(d, k, "a string", json_get(c, "title"));
            free(k);
        }
        free(cp);
        if (!good) {
            json_free(out);
            free(p);
            return false;
        }
        json_t *e = json_obj();
        json_set_str(e, "const", json_get_str(c, "const"));
        if (json_get(c, "title")) json_set_str(e, "title", json_get_str(c, "title"));
        json_push(out, e);
    }
    free(p);
    json_set(dst, key, out);
    return true;
}

static json_t *field_of(dec_t *d, const json_t *f, const char *path) {
    if (!json_is_obj(f)) {
        dec_fail(d, path, "an object", f);
        return NULL;
    }
    const char *type = json_get_str(f, "type");
    char *tp = xasprintf("%s.type", path);
    bool known = type && (!strcmp(type, "string") || !strcmp(type, "number") || !strcmp(type, "integer") ||
                          !strcmp(type, "boolean") || !strcmp(type, "array"));
    if (!known) {
        dec_fail(d, tp, "\"array\", \"boolean\", \"integer\", \"number\" or \"string\"", json_get(f, "type"));
        free(tp);
        return NULL;
    }
    free(tp);
    json_t *o = json_obj();
    json_set_str(o, "type", type);
    bool ok = opt(d, o, f, path, "title", "a string", is_str_v) && opt(d, o, f, path, "description", "a string", is_str_v);
    if (ok && !strcmp(type, "string")) {
        ok = opt(d, o, f, path, "minLength", "a number", is_num_v) && opt(d, o, f, path, "maxLength", "a number", is_num_v) &&
             opt(d, o, f, path, "format", "\"date\", \"date-time\", \"email\" or \"uri\"", is_format_v) &&
             opt(d, o, f, path, "default", "a string", is_str_v) && opt(d, o, f, path, "enum", "an array of strings", str_list) &&
             opt(d, o, f, path, "enumNames", "an array of strings", str_list) && choices_of(d, o, f, path, "oneOf");
    } else if (ok && (!strcmp(type, "number") || !strcmp(type, "integer"))) {
        ok = opt(d, o, f, path, "minimum", "a number", is_num_v) && opt(d, o, f, path, "maximum", "a number", is_num_v) &&
             opt(d, o, f, path, "default", "a number", is_num_v);
    } else if (ok && !strcmp(type, "boolean")) {
        ok = opt(d, o, f, path, "default", "boolean", is_bool_v);
    } else if (ok) {
        ok = opt(d, o, f, path, "minItems", "a number", is_num_v) && opt(d, o, f, path, "maxItems", "a number", is_num_v) &&
             opt(d, o, f, path, "default", "an array of strings", str_list);
        const json_t *items = json_get(f, "items");
        char *ip = xasprintf("%s.items", path);
        if (ok && !json_is_obj(items)) ok = dec_fail(d, ip, "an object", items);
        json_t *it = ok ? json_obj() : NULL;
        if (ok && json_get(items, "type") && !str_eq(json_get_str(items, "type"), "string")) {
            char *k = xasprintf("%s.type", ip);
            ok = dec_fail(d, k, "\"string\"", json_get(items, "type"));
            free(k);
        }
        if (ok && json_get(items, "type")) json_set_str(it, "type", "string");
        ok = ok && opt(d, it, items, ip, "enum", "an array of strings", str_list) &&
             opt(d, it, items, ip, "enumNames", "an array of strings", str_list) && choices_of(d, it, items, ip, "anyOf");
        if (ok && !json_get(it, "enum") && !json_get(it, "anyOf")) ok = dec_fail(d, ip, "a list of choices", items);
        if (ok) json_set(o, "items", it);
        else json_free(it);
        free(ip);
    }
    if (!ok) {
        json_free(o);
        return NULL;
    }
    return o;
}

json_t *mcp_elicit_decode(const char *server, const char *method, const json_t *params, char **err) {
    *err = NULL;
    dec_t d = {SB_INIT};
    json_t *out = NULL;
    const json_t *rs = json_get(params, "requestedSchema");
    if (!json_is_obj(params)) dec_fail(&d, "params", "an object", params);
    else if (json_get(params, "mode") && !str_eq(json_get_str(params, "mode"), "form"))
        dec_fail(&d, "mode", "\"form\"", json_get(params, "mode"));
    else if (!json_is_str(json_get(params, "message"))) dec_fail(&d, "message", "a string", json_get(params, "message"));
    else if (!json_is_obj(rs)) dec_fail(&d, "requestedSchema", "an object", rs);
    else if (!str_eq(json_get_str(rs, "type"), "object")) dec_fail(&d, "requestedSchema.type", "\"object\"", json_get(rs, "type"));
    else if (!json_is_obj(json_get(rs, "properties")))
        dec_fail(&d, "requestedSchema.properties", "an object", json_get(rs, "properties"));
    else if (json_get(rs, "required") && !str_list(json_get(rs, "required")))
        dec_fail(&d, "requestedSchema.required", "an array of strings", json_get(rs, "required"));
    else {
        json_t *props = json_obj();
        const char *k;
        json_t *v;
        bool ok = true;
        json_obj_foreach(json_get(rs, "properties"), i, k, v) {
            char *p = xasprintf("requestedSchema.properties.%s", k);
            json_t *f = field_of(&d, v, p);
            free(p);
            if (!f) {
                ok = false;
                break;
            }
            json_set(props, k, f);
        }
        if (ok) {
            out = json_obj();
            if (json_get(params, "mode")) json_set_str(out, "mode", "form");
            json_set_str(out, "message", json_get_str(params, "message"));
            json_t *schema = json_obj();
            json_set_str(schema, "type", "object");
            json_set(schema, "properties", props);
            if (json_get(rs, "required")) json_set(schema, "required", json_clone(json_get(rs, "required")));
            json_set(out, "requestedSchema", schema);
        } else json_free(props);
    }
    if (out) {
        /* A required field the form never shows could never be answered. */
        const json_t *schema = json_get(out, "requestedSchema"), *props = json_get(schema, "properties"), *r;
        json_arr_foreach(json_get(schema, "required"), i, r) {
            if (!json_get(props, json_sv(r))) {
                sb_appendf(&d.why, "it requires \"%s\", a field it does not define", json_sv(r));
                break;
            }
        }
        /* `oneOf` matches exactly one entry: a repeated choice could never be picked. */
        const char *k;
        json_t *f;
        json_obj_foreach((json_t *)props, i, k, f) {
            if (d.why.len) break;
            const json_t *one = json_get(f, "oneOf");
            for (size_t a = 0; a < json_len(one) && !d.why.len; a++)
                for (size_t b = a + 1; b < json_len(one); b++)
                    if (str_eq(json_get_str(json_at(one, a), "const"), json_get_str(json_at(one, b), "const"))) {
                        sb_appendf(&d.why, "its field \"%s\" repeats a choice", k);
                        break;
                    }
        }
        if (d.why.len) {
            json_free(out);
            out = NULL;
        }
    }
    if (!out) *err = xasprintf("MCP server \"%s\" sent a malformed elicitation on %s: %s", server, method, d.why.s ? d.why.s : "");
    sb_free(&d.why);
    return out;
}

/* ======================================================================== */
/* inline Markdown -> form markup                                           */
/* ======================================================================== */

static bool md_space(unsigned char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }
static bool md_punct(unsigned char c) { return c < 0x80 && ispunct(c); }

/* decodeEntities (pi-tui text/markdown/inline.ts): &name; of amp/lt/gt/quot/apos/nbsp and numeric references */
static void decode_esc(sb_t *b, const char *s, size_t n) {
    sb_t t = SB_INIT;
    for (size_t i = 0; i < n;) {
        if (s[i] == '&') {
            size_t k = i + 1;
            bool num = k < n && s[k] == '#', hex = false;
            if (num) {
                k++;
                hex = k < n && (s[k] == 'x' || s[k] == 'X');
                if (hex) k++;
            }
            size_t ds = k;
            while (k < n && (num ? (hex ? isxdigit((unsigned char)s[k]) : isdigit((unsigned char)s[k])) : isalpha((unsigned char)s[k]))) k++;
            if (k > ds && k < n && s[k] == ';') {
                char *body = xstrndup(s + ds, k - ds);
                bool done = false;
                if (num) {
                    unsigned long long v = strtoull(body, NULL, hex ? 16 : 10);
                    if (strlen(body) < 12 && v > 0 && v <= 0x10ffff) {
                        sb_append_utf8(&t, (uint32_t)(v >= 0xd800 && v <= 0xdfff ? 0xfffd : v));
                        done = true;
                    }
                } else {
                    static const char *const NAMES[][2] = {{"amp", "&"}, {"lt", "<"}, {"gt", ">"}, {"quot", "\""}, {"apos", "'"}, {"nbsp", " "}};
                    for (size_t e = 0; e < ARRAY_LEN(NAMES); e++)
                        if (!strcasecmp(body, NAMES[e][0])) {
                            sb_append(&t, NAMES[e][1]);
                            done = true;
                            break;
                        }
                }
                free(body);
                if (done) {
                    i = k + 1;
                    continue;
                }
            }
        }
        sb_putc(&t, s[i++]);
    }
    esc_n(b, t.s ? t.s : "", t.len);
    sb_free(&t);
}

typedef struct {
    const char *s;
    size_t n; /* the whole message: delimiter flanking looks past a span's bounds */
} md_t;

static void md_inline(const md_t *m, size_t lo, size_t hi, sb_t *out, int depth);

static size_t run_len(const char *s, size_t i, size_t hi, char c) {
    size_t r = 0;
    while (i + r < hi && s[i + r] == c) r++;
    return r;
}

/* the closing run of a code span opened by `r` backticks at i, SIZE_MAX when none */
static size_t code_close(const char *s, size_t i, size_t hi, size_t r) {
    for (size_t k = i + r; k < hi;) {
        if (s[k] != '`') {
            k++;
            continue;
        }
        size_t r2 = run_len(s, k, hi, '`');
        if (r2 == r) return k;
        k += r2;
    }
    return SIZE_MAX;
}

/* CommonMark delimiter-run flanking of the run [a, b) of `c` */
static void flanking(const md_t *m, size_t a, size_t b, char c, bool *open, bool *close) {
    unsigned char prev = a > 0 ? (unsigned char)m->s[a - 1] : '\n', next = b < m->n ? (unsigned char)m->s[b] : '\n';
    bool left = !md_space(next) && (!md_punct(next) || md_space(prev) || md_punct(prev));
    bool right = !md_space(prev) && (!md_punct(prev) || md_space(next) || md_punct(next));
    if (c == '*') {
        *open = left;
        *close = right;
    } else {
        *open = left && (!right || md_punct(prev));
        *close = right && (!left || md_punct(next));
    }
}

/* the run that closes an emphasis of `c` opened before `from`, with its length in *rl; runs that only open are paired
 * with their own closers first; SIZE_MAX when none */
static size_t em_closer(const md_t *m, char c, size_t from, size_t hi, size_t *rl, int depth) {
    const char *s = m->s;
    for (size_t k = from; k < hi;) {
        if (s[k] == '\\' && k + 1 < hi) {
            k += 2;
        } else if (s[k] == '`') {
            size_t r = run_len(s, k, hi, '`'), cl = code_close(s, k, hi, r);
            k = cl == SIZE_MAX ? k + r : cl + r;
        } else if (s[k] == c) {
            size_t r = run_len(s, k, hi, c);
            bool op, cl;
            flanking(m, k, k + r, c, &op, &cl);
            if (cl) {
                *rl = r;
                return k;
            }
            size_t r2 = 0, inner = op && depth < 32 ? em_closer(m, c, k + r, hi, &r2, depth + 1) : SIZE_MAX;
            k = inner == SIZE_MAX ? k + r : inner + r2;
        } else {
            k++;
        }
    }
    return SIZE_MAX;
}

static bool email_local(unsigned char c) { return isalnum(c) || (c && strchr(".!#$%&'*+/=?_`{|}~-", c)); }

/* an autolink `<scheme:…>` / `<address>` at i: its length, 0 when none; *mail when it is an address */
static size_t autolink_len(const char *s, size_t i, size_t hi, bool *mail) {
    size_t k = i + 1;
    if (k < hi && isalpha((unsigned char)s[k])) {
        size_t e = k + 1;
        while (e < hi && e - k < 32 && (isalnum((unsigned char)s[e]) || s[e] == '+' || s[e] == '.' || s[e] == '-')) e++;
        if (e - k >= 2 && e < hi && s[e] == ':') {
            size_t u = e + 1;
            while (u < hi && !md_space((unsigned char)s[u]) && (unsigned char)s[u] >= 0x20 && s[u] != '<' && s[u] != '>') u++;
            if (u < hi && s[u] == '>') {
                *mail = false;
                return u + 1 - i;
            }
        }
    }
    size_t e = k;
    while (e < hi && email_local((unsigned char)s[e])) e++;
    if (e == k || e >= hi || s[e] != '@') return 0;
    size_t d = e + 1, labels = 0;
    for (;;) {
        size_t l = d;
        while (l < hi && (isalnum((unsigned char)s[l]) || s[l] == '-')) l++;
        if (l == d || l - d > 63 || s[d] == '-' || s[l - 1] == '-') return 0;
        labels++;
        d = l;
        if (d < hi && s[d] == '.') {
            d++;
            continue;
        }
        break;
    }
    if (labels < 2 || d >= hi || s[d] != '>') return 0;
    *mail = true;
    return d + 1 - i;
}

/* an inline HTML tag (open, closing or comment) at i: its length, 0 when none */
static size_t html_len(const char *s, size_t i, size_t hi) {
    size_t k = i + 1;
    if (k + 2 < hi && !strncmp(s + k, "!--", 3)) {
        for (size_t e = k + 3; e + 2 < hi; e++)
            if (!strncmp(s + e, "-->", 3)) return e + 3 - i;
        return 0;
    }
    bool closing = k < hi && s[k] == '/';
    if (closing) k++;
    if (k >= hi || !isalpha((unsigned char)s[k])) return 0;
    while (k < hi && (isalnum((unsigned char)s[k]) || s[k] == '-')) k++;
    if (!closing) {
        for (;;) {
            size_t w = k;
            while (w < hi && md_space((unsigned char)s[w])) w++;
            if (w == k || w >= hi || !(isalpha((unsigned char)s[w]) || s[w] == '_' || s[w] == ':')) break;
            k = w;
            while (k < hi && (isalnum((unsigned char)s[k]) || strchr("_.:-", s[k]))) k++;
            size_t q = k;
            while (q < hi && md_space((unsigned char)s[q])) q++;
            if (q < hi && s[q] == '=') {
                q++;
                while (q < hi && md_space((unsigned char)s[q])) q++;
                if (q < hi && (s[q] == '"' || s[q] == '\'')) {
                    const char *e = memchr(s + q + 1, s[q], hi - q - 1);
                    if (!e) return 0;
                    k = (size_t)(e - s) + 1;
                } else {
                    size_t u = q;
                    while (u < hi && !md_space((unsigned char)s[u]) && !strchr("\"'=<>`", s[u])) u++;
                    if (u == q) return 0;
                    k = u;
                }
            }
        }
    }
    while (k < hi && md_space((unsigned char)s[k])) k++;
    if (!closing && k < hi && s[k] == '/') k++;
    return k < hi && s[k] == '>' ? k + 1 - i : 0;
}

/* an inline link or image `[label](dest "title")` at i (s[i] == '[' or "!["): its length, 0 when none; the label's
 * bounds and the destination with its backslash escapes removed (owned) */
static size_t link_len(const char *s, size_t i, size_t hi, size_t *ls, size_t *le, char **href) {
    size_t k = i + (s[i] == '!' ? 2 : 1), depth = 0;
    *ls = k;
    for (; k < hi; k++) {
        if (s[k] == '\\') {
            k++;
        } else if (s[k] == '`') {
            size_t r = run_len(s, k, hi, '`'), cl = code_close(s, k, hi, r);
            k = (cl == SIZE_MAX ? k + r : cl + r) - 1;
        } else if (s[k] == '[') {
            depth++;
        } else if (s[k] == ']') {
            if (!depth) break;
            depth--;
        }
    }
    if (k >= hi || k + 1 >= hi || s[k + 1] != '(') return 0;
    *le = k;
    size_t p = k + 2;
    while (p < hi && md_space((unsigned char)s[p])) p++;
    size_t ds = p, de;
    if (p < hi && s[p] == '<') {
        size_t e = p + 1;
        while (e < hi && s[e] != '>' && s[e] != '<' && s[e] != '\n') e += s[e] == '\\' && e + 1 < hi ? 2 : 1;
        if (e >= hi || s[e] != '>') return 0;
        ds = p + 1;
        de = e;
        p = e + 1;
    } else {
        int par = 0;
        while (p < hi && !md_space((unsigned char)s[p]) && (unsigned char)s[p] >= 0x20) {
            if (s[p] == '\\' && p + 1 < hi) {
                p += 2;
                continue;
            }
            if (s[p] == '(') par++;
            else if (s[p] == ')' && par-- == 0) break;
            p++;
        }
        de = p;
    }
    size_t q = p;
    while (q < hi && md_space((unsigned char)s[q])) q++;
    if (q < hi && q > p && (s[q] == '"' || s[q] == '\'' || s[q] == '(')) {
        char close = s[q] == '(' ? ')' : s[q];
        size_t e = q + 1;
        while (e < hi && s[e] != close) e += s[e] == '\\' && e + 1 < hi ? 2 : 1;
        if (e >= hi) return 0;
        q = e + 1;
        while (q < hi && md_space((unsigned char)s[q])) q++;
    }
    if (q >= hi || s[q] != ')') return 0;
    sb_t h = SB_INIT;
    for (size_t x = ds; x < de; x++) {
        if (s[x] == '\\' && x + 1 < de && md_punct((unsigned char)s[x + 1])) x++;
        sb_putc(&h, s[x]);
    }
    *href = h.s ? sb_detach(&h) : xstrdup("");
    return q + 1 - i;
}

/* a GFM bare URL (http://, https://, ftp://, www.) at i: its length after trailing punctuation is given back */
static size_t url_len(const char *s, size_t i, size_t hi) {
    static const char *const PRE[] = {"https://", "http://", "ftp://", "www."};
    size_t k = 0;
    for (size_t p = 0; p < ARRAY_LEN(PRE) && !k; p++)
        if (hi - i > strlen(PRE[p]) && !strncasecmp(s + i, PRE[p], strlen(PRE[p]))) k = i + strlen(PRE[p]);
    if (!k || !(isalnum((unsigned char)s[k]) || s[k] == '-')) return 0;
    size_t e = k;
    while (e < hi && !md_space((unsigned char)s[e]) && s[e] != '<') e++;
    for (;;) { /* backpedal */
        char c = s[e - 1];
        if (e > k + 1 && strchr("?!.,:;*_'\"~", c)) {
            e--;
            continue;
        }
        if (c == ')') {
            int open = 0, close = 0;
            for (size_t x = i; x < e; x++) open += s[x] == '(', close += s[x] == ')';
            if (close > open) {
                e--;
                continue;
            }
        }
        break;
    }
    return e - i;
}

static bool all_space_after(const char *s, size_t i, size_t n) {
    for (; i < n; i++)
        if (!md_space((unsigned char)s[i])) return false;
    return true;
}

static void md_inline(const md_t *m, size_t lo, size_t hi, sb_t *out, int depth) {
    const char *s = m->s;
    size_t i = lo, t = lo;
#define MD_FLUSH()                                       \
    do {                                                 \
        if (i > t) decode_esc(out, s + t, i - t);        \
    } while (0)
    while (i < hi) {
        char ch = s[i];
        if (ch == '\\' && i + 1 < hi && (md_punct((unsigned char)s[i + 1]) || s[i + 1] == '\n')) {
            MD_FLUSH();
            if (s[i + 1] == '\n') sb_putc(out, '\n');
            else esc_n(out, s + i + 1, 1);
            t = i += 2;
            continue;
        }
        if (ch == ' ') {
            size_t k = i + run_len(s, i, hi, ' ');
            if (k - i >= 2 && k < hi && s[k] == '\n' && !all_space_after(s, k, m->n)) {
                MD_FLUSH();
                sb_putc(out, '\n');
                t = i = k + 1;
                continue;
            }
            i = k;
            continue;
        }
        if (ch == '`') {
            size_t r = run_len(s, i, hi, '`'), cl = code_close(s, i, hi, r);
            if (cl == SIZE_MAX) {
                i += r;
                continue;
            }
            MD_FLUSH();
            char *c = xstrndup(s + i + r, cl - i - r);
            size_t cn = strlen(c);
            bool blank = true;
            for (size_t q = 0; q < cn; q++) {
                if (c[q] == '\n') c[q] = ' ';
                if (c[q] != ' ') blank = false;
            }
            const char *cs = c;
            if (!blank && cn >= 2 && c[0] == ' ' && c[cn - 1] == ' ') cs++, cn -= 2;
            sb_append(out, "<code>");
            decode_esc(out, cs, cn);
            sb_append(out, "</code>");
            free(c);
            t = i = cl + r;
            continue;
        }
        if (ch == '<') {
            bool mail = false;
            size_t k = autolink_len(s, i, hi, &mail);
            if (k) { /* a link whose label is its target: the label alone */
                MD_FLUSH();
                decode_esc(out, s + i + 1, k - 2);
                t = i += k;
                continue;
            }
            k = html_len(s, i, hi);
            if (k) { /* server HTML is never passed through: its source, escaped */
                MD_FLUSH();
                esc_n(out, s + i, k);
                t = i += k;
                continue;
            }
        }
        if (ch == '[' || (ch == '!' && i + 1 < hi && s[i + 1] == '[')) {
            size_t ls = 0, le = 0;
            char *href = NULL;
            size_t k = link_len(s, i, hi, &ls, &le, &href);
            if (k) {
                MD_FLUSH();
                if (ch == '!' || depth >= 16) {
                    esc_n(out, s + i, k);
                } else {
                    /* the dialect has no anchor style: a target survives as text, unless the label already is it */
                    md_inline(m, ls, le, out, depth + 1);
                    size_t ll = le - ls;
                    bool bare = (strlen(href) == ll && !memcmp(href, s + ls, ll)) ||
                                (!strncmp(href, "mailto:", 7) && strlen(href) - 7 == ll && !memcmp(href + 7, s + ls, ll));
                    if (!bare) {
                        sb_append(out, " (");
                        esc(out, href);
                        sb_putc(out, ')');
                    }
                }
                free(href);
                t = i += k;
                continue;
            }
        }
        if (ch == '~') {
            size_t r = run_len(s, i, hi, '~');
            if (r <= 2 && i + r < hi && !md_space((unsigned char)s[i + r])) {
                size_t k = i + r;
                for (; k < hi; k++) {
                    if (s[k] == '\\') {
                        k++;
                        continue;
                    }
                    if (s[k] == '~' && run_len(s, k, hi, '~') == r && !md_space((unsigned char)s[k - 1]) && s[k - 1] != '~') break;
                    if (s[k] == '~') k += run_len(s, k, hi, '~') - 1;
                }
                if (k < hi && depth < 16) { /* no strike style: the struck text is all that is drawn */
                    MD_FLUSH();
                    md_inline(m, i + r, k, out, depth + 1);
                    t = i = k + r;
                    continue;
                }
            }
            i += r;
            continue;
        }
        if (ch == '*' || ch == '_') {
            size_t L = run_len(s, i, hi, ch), R = 0;
            bool op, cl;
            flanking(m, i, i + L, ch, &op, &cl);
            size_t k = op && depth < 16 ? em_closer(m, ch, i + L, hi, &R, 0) : SIZE_MAX;
            if (k == SIZE_MAX) {
                i += L;
                continue;
            }
            size_t use = L >= 3 && R >= 3 ? 3 : L >= 2 && R >= 2 ? 2 : 1, content = i + L;
            i += L - use; /* the opener's outer delimiters stay text */
            MD_FLUSH();
            sb_append(out, use == 3 ? "<em><strong>" : use == 2 ? "<strong>" : "<em>");
            md_inline(m, content, k, out, depth + 1);
            sb_append(out, use == 3 ? "</strong></em>" : use == 2 ? "</strong>" : "</em>");
            t = i = k + use;
            continue;
        }
        if ((ch == 'h' || ch == 'H' || ch == 'f' || ch == 'F' || ch == 'w' || ch == 'W') &&
            (i == 0 || !isalnum((unsigned char)s[i - 1]))) {
            size_t k = url_len(s, i, hi);
            if (k) {
                MD_FLUSH();
                decode_esc(out, s + i, k);
                if (tolower((unsigned char)ch) == 'w') { /* www. links to http:// */
                    sb_append(out, " (http://");
                    esc_n(out, s + i, k);
                    sb_putc(out, ')');
                }
                t = i += k;
                continue;
            }
        }
        i++;
    }
    MD_FLUSH();
#undef MD_FLUSH
}

char *mcp_elicit_markdown(const char *md) {
    md_t m = {md ? md : "", md ? strlen(md) : 0};
    sb_t b = SB_INIT;
    md_inline(&m, 0, m.n, &b, 0);
    return b.s ? sb_detach(&b) : xstrdup("");
}

/* ======================================================================== */
/* the form                                                                 */
/* ======================================================================== */

/* String(value) of a form value: arrays joined with commas */
static char *value_text(const json_t *v) {
    sb_t b = SB_INIT;
    if (json_is_str(v)) sb_append(&b, json_sv(v));
    else if (json_is_num(v)) js_num(&b, numv(v));
    else if (json_is_bool(v)) sb_append(&b, v->u.b ? "true" : "false");
    else if (json_is_arr(v)) {
        const json_t *x;
        json_arr_foreach(v, i, x) {
            if (i) sb_putc(&b, ',');
            char *t = value_text(x);
            sb_append(&b, t);
            free(t);
        }
    } else if (v && !json_is_null(v)) sb_append(&b, "[object Object]");
    else if (v) sb_append(&b, "null");
    return b.s ? sb_detach(&b) : xstrdup("");
}

static void option_html(sb_t *b, const char *value, const char *label, bool selected) {
    sb_append(b, "<option value=\"");
    esc(b, value);
    sb_append(b, selected ? "\" selected>" : "\">");
    esc(b, label);
    sb_append(b, "</option>");
}

/* choices: titled oneOf / anyOf entries, else enum values shown as the enumNames entry at their index when the names
 * line up with them. Value and label pairs, borrowed. */
typedef struct {
    const char *value, *label;
} choice_t;

static choice_t *choices(const json_t *titled, const json_t *values, const json_t *names, size_t *n) {
    choice_t *c;
    if (titled) {
        *n = json_len(titled);
        c = xcalloc(*n + 1, sizeof *c);
        for (size_t i = 0; i < *n; i++) {
            const json_t *e = json_at(titled, i);
            c[i].value = json_get_str(e, "const");
            c[i].label = json_get_str(e, "title") ? json_get_str(e, "title") : c[i].value;
        }
        return c;
    }
    *n = json_len(values);
    bool paired = json_len(names) == json_len(values);
    c = xcalloc(*n + 1, sizeof *c);
    for (size_t i = 0; i < *n; i++) {
        c[i].value = json_sv(json_at(values, i));
        const char *l = paired ? json_sv(json_at(names, i)) : NULL;
        c[i].label = l && *l ? l : c[i].value;
    }
    return c;
}

/* a single select: an empty choice leads unless one option is chosen (submitting untouched never picks a server's
 * choice for the user), and stays on an optional select so its answer can be withdrawn */
static void select_html(sb_t *b, const char *name, bool required, const choice_t *opts, size_t n, const char *chosen,
                        bool optional) {
    bool picked = false;
    for (size_t i = 0; i < n; i++) picked |= chosen && str_eq(opts[i].value, chosen);
    sb_append(b, "<select name=\"");
    esc(b, name);
    sb_append(b, required ? "\" required>" : "\">");
    if (optional || !picked) option_html(b, "", NO_ANSWER_LABEL, !picked);
    for (size_t i = 0; i < n; i++) option_html(b, opts[i].value, opts[i].label, chosen && str_eq(opts[i].value, chosen));
    sb_append(b, "</select>");
}

static void num_attr(sb_t *b, const char *attr, const json_t *v) {
    if (!json_is_num(v)) return;
    sb_appendf(b, " %s=\"", attr);
    js_num(b, numv(v));
    sb_putc(b, '"');
}

/* one field's control, showing `shown` (the user's draft) when given and the schema's default otherwise */
static void control_html(sb_t *b, const char *name, const json_t *f, bool required, const json_t *shown) {
    const char *type = json_get_str(f, "type");
    const json_t *def = json_get(f, "default");
    if (!strcmp(type, "boolean")) {
        char *chosen = shown ? value_text(shown) : def ? value_text(def) : NULL;
        const choice_t yn[] = {{"true", "Yes"}, {"false", "No"}};
        select_html(b, name, required, yn, 2, chosen, !required);
        free(chosen);
    } else if (!strcmp(type, "array")) {
        const json_t *items = json_get(f, "items");
        json_t *chosen = shown ? (json_is_arr(shown) ? json_clone(shown) : json_arr()) : def ? json_clone(def) : json_arr();
        if (shown && !json_is_arr(shown)) json_push(chosen, json_str_own(value_text(shown)));
        size_t n;
        choice_t *opts = choices(json_get(items, "anyOf"), json_get(items, "enum"), json_get(items, "enumNames"), &n);
        sb_append(b, "<select name=\"");
        esc(b, name);
        /* HTML `required` demands a pick; a required list may still allow an empty one */
        sb_append(b, json_get_num(f, "minItems", 0) >= 1 ? "\" multiple required>" : "\" multiple>");
        for (size_t i = 0; i < n; i++) {
            bool sel = false;
            const json_t *x;
            json_arr_foreach(chosen, k, x) sel |= str_eq(json_sv(x), opts[i].value);
            option_html(b, opts[i].value, opts[i].label, sel);
        }
        sb_append(b, "</select>");
        free(opts);
        json_free(chosen);
    } else if (!strcmp(type, "number") || !strcmp(type, "integer")) {
        sb_append(b, "<input name=\"");
        esc(b, name);
        sb_append(b, "\" type=\"number\"");
        num_attr(b, "min", json_get(f, "minimum"));
        num_attr(b, "max", json_get(f, "maximum"));
        const json_t *v = shown ? shown : def;
        if (v) {
            char *t = value_text(v);
            sb_append(b, " value=\"");
            esc(b, t);
            sb_putc(b, '"');
            free(t);
        }
        sb_append(b, required ? " required>" : ">");
    } else {
        char *value = shown ? value_text(shown) : json_is_str(def) ? xstrdup(json_sv(def)) : NULL;
        size_t n;
        choice_t *opts = choices(json_get(f, "oneOf"), json_get(f, "enum"), json_get(f, "enumNames"), &n);
        if (n) {
            select_html(b, name, required, opts, n, value, !required);
        } else {
            const char *fmt = json_get_str(f, "format");
            sb_append(b, "<input name=\"");
            esc(b, name);
            sb_append(b, !fmt                        ? "\" type=\"text\""
                         : !strcmp(fmt, "email")     ? "\" type=\"email\""
                         : !strcmp(fmt, "uri")       ? "\" type=\"url\""
                         : !strcmp(fmt, "date")      ? "\" type=\"text\" placeholder=\"YYYY-MM-DD\""
                                                     : "\" type=\"text\" placeholder=\"YYYY-MM-DDTHH:MM:SSZ\"");
            num_attr(b, "minlength", json_get(f, "minLength"));
            num_attr(b, "maxlength", json_get(f, "maxLength"));
            if (value) {
                sb_append(b, " value=\"");
                esc(b, value);
                sb_putc(b, '"');
            }
            sb_append(b, required ? " required>" : ">");
        }
        free(opts);
        free(value);
    }
}

/* text as a paragraph, its line breaks kept */
static void paragraph(sb_t *b, const char *text, bool markdown) {
    sb_t t = SB_INIT;
    if (markdown) {
        char *m = mcp_elicit_markdown(text);
        sb_append(&t, m);
        free(m);
    } else esc(&t, text);
    sb_append(b, "<p>");
    for (size_t i = 0; i < t.len; i++) {
        if (t.s[i] == '\n') sb_append(b, "<br>");
        else sb_putc(b, t.s[i]);
    }
    sb_append(b, "</p>");
    sb_free(&t);
}

static bool listed(const json_t *arr, const char *s) {
    const json_t *x;
    json_arr_foreach(arr, i, x) if (str_eq(json_sv(x), s)) return true;
    return false;
}

char *mcp_elicit_form_html(const char *server, const json_t *req, const json_t *draft, const char *problem) {
    const json_t *schema = json_get(req, "requestedSchema"), *required = json_get(schema, "required");
    sb_t b = SB_INIT;
    sb_append(&b, "<form>\n<p><strong>");
    esc(&b, server);
    sb_append(&b, "</strong> asks:</p>\n");
    paragraph(&b, json_get_str(req, "message"), true);
    if (problem) {
        sb_append(&b, "\n<p><strong>Please fix:</strong> ");
        esc(&b, problem);
        sb_append(&b, "</p>");
    }
    const char *name;
    json_t *f;
    json_obj_foreach(json_get(schema, "properties"), i, name, f) {
        /* once the user submitted, a field missing from the draft was left empty (hosts may omit empty fields): it
         * stays empty instead of falling back to the schema default */
        json_t *empty = NULL;
        const json_t *shown = NULL;
        if (draft) {
            shown = json_get(draft, name);
            if (!shown) shown = empty = json_str("");
        }
        sb_putc(&b, '\n');
        const char *desc = json_get_str(f, "description");
        if (desc && *desc) {
            paragraph(&b, desc, false);
            sb_putc(&b, '\n');
        }
        sb_append(&b, "<label>");
        esc(&b, json_get_str(f, "title") ? json_get_str(f, "title") : name);
        sb_putc(&b, ' ');
        control_html(&b, name, f, listed(required, name), shown);
        sb_append(&b, "</label>");
        json_free(empty);
    }
    sb_append(&b, "\n</form>");
    return sb_detach(&b);
}

/* ======================================================================== */
/* the answer                                                               */
/* ======================================================================== */

/* typedValue: text that is not a number stays text, for the schema check to reject */
static json_t *typed_value(const json_t *f, const json_t *value) {
    const char *type = json_get_str(f, "type");
    if (!strcmp(type, "array")) {
        /* an untouched multi-select may submit nothing at all: that is an empty selection */
        json_t *out = json_arr();
        if (json_is_arr(value)) {
            const json_t *x;
            json_arr_foreach(value, i, x) {
                char *t = value_text(x);
                if (*t) json_push(out, json_str_own(t));
                else free(t);
            }
        } else if (value) {
            char *t = value_text(value);
            if (*t) json_push(out, json_str_own(t));
            else free(t);
        }
        return out;
    }
    if (!value) return NULL;
    char *text = value_text(value);
    if (!*text) {
        free(text);
        return NULL;
    }
    json_t *out;
    if (!strcmp(type, "boolean")) {
        out = !strcmp(text, "true") ? json_bool(true) : !strcmp(text, "false") ? json_bool(false) : json_str(text);
    } else if (!strcmp(type, "number") || !strcmp(type, "integer")) {
        double d;
        bool blank = true;
        for (const char *p = text; *p; p++) blank &= md_space((unsigned char)*p);
        if (json_is_num(value)) out = json_clone(value);
        else if (blank) out = NULL; /* blank text is no answer, though Number reads it as 0 */
        else out = hf_js_number(text, &d) && isfinite(d) ? json_num(d) : json_str(text);
    } else {
        out = json_str(text);
    }
    free(text);
    return out;
}

json_t *mcp_elicit_content(const json_t *req, const json_t *data) {
    const json_t *schema = json_get(req, "requestedSchema"), *required = json_get(schema, "required");
    json_t *content = json_obj();
    const char *name;
    json_t *f;
    json_obj_foreach(json_get(schema, "properties"), i, name, f) {
        json_t *v = typed_value(f, json_get(data, name));
        if (!v) continue;
        if (json_is_arr(v) && !json_len(v) && !listed(required, name)) {
            json_free(v);
            continue;
        }
        json_set(content, name, v);
    }
    return content;
}

/* isCalendarDate: an RFC 3339 full-date naming a day that exists */
static bool calendar_date(const char *s, size_t n) {
    if (n != 10 || s[4] != '-' || s[7] != '-') return false;
    for (size_t i = 0; i < 10; i++)
        if (i != 4 && i != 7 && !isdigit((unsigned char)s[i])) return false;
    int y = atoi(s), mo = atoi(s + 5), d = atoi(s + 8);
    static const int DAYS[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (mo < 1 || mo > 12 || d < 1) return false;
    bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return d <= DAYS[mo - 1] + (mo == 2 && leap);
}

/* isDateTime: an RFC 3339 date-time: a real date, a time and an offset */
static bool date_time(const char *s) {
    size_t n = strlen(s);
    if (n < 20 || !calendar_date(s, 10) || (s[10] != 'T' && s[10] != 't')) return false;
    const char *p = s + 11;
    for (int i = 0; i < 8; i++)
        if (i == 2 || i == 5 ? p[i] != ':' : !isdigit((unsigned char)p[i])) return false;
    int h = atoi(p), mi = atoi(p + 3), se = atoi(p + 6);
    p += 8;
    if (*p == '.') {
        p++;
        if (!isdigit((unsigned char)*p)) return false;
        while (isdigit((unsigned char)*p)) p++;
    }
    bool offset_ok = true;
    if (*p == 'Z' || *p == 'z') p++;
    else if (*p == '+' || *p == '-') {
        p++;
        if (!isdigit((unsigned char)p[0]) || !isdigit((unsigned char)p[1]) || p[2] != ':' || !isdigit((unsigned char)p[3]) ||
            !isdigit((unsigned char)p[4]))
            return false;
        offset_ok = atoi(p) < 24 && atoi(p + 3) < 60;
        p += 5;
    } else return false;
    return !*p && h < 24 && mi < 60 && se <= 60 && offset_ok;
}

/* URL.canParse, roughly: a scheme, and for the special schemes a host */
static bool url_ok(const char *s) {
    if (!isalpha((unsigned char)*s)) return false;
    const char *p = s + 1;
    while (isalnum((unsigned char)*p) || *p == '+' || *p == '-' || *p == '.') p++;
    if (*p != ':') return false;
    for (const char *q = p; *q; q++)
        if ((unsigned char)*q <= 0x20) return false;
    size_t sl = (size_t)(p - s);
    bool special = (sl == 4 && !strncasecmp(s, "http", 4)) || (sl == 5 && !strncasecmp(s, "https", 5)) ||
                   (sl == 2 && !strncasecmp(s, "ws", 2)) || (sl == 3 && !strncasecmp(s, "wss", 3)) ||
                   (sl == 3 && !strncasecmp(s, "ftp", 3));
    if (!special) return true;
    p++;
    while (*p == '/' || *p == '\\') p++;
    return *p && *p != '?' && *p != '#';
}

static bool format_ok(const char *fmt, const char *v) {
    if (!strcmp(fmt, "email")) {
        const char *at = strchr(v, '@');
        if (!at || at == v || !at[1] || strchr(at + 1, '@')) return false;
        for (const char *p = v; *p; p++)
            if (md_space((unsigned char)*p)) return false;
        return true;
    }
    if (!strcmp(fmt, "uri")) return url_ok(v);
    if (!strcmp(fmt, "date")) return calendar_date(v, strlen(v));
    return date_time(v);
}

/* `must be "a" or "b"`: the allowed values of a choice */
static void one_of(sb_t *b, const choice_t *c, size_t n) {
    sb_append(b, "must be ");
    for (size_t i = 0; i < n; i++) {
        if (i) sb_append(b, i + 1 == n ? " or " : ", ");
        json_js_quote_sb(b, c[i].value, strlen(c[i].value));
    }
}

static bool in_choices(const choice_t *c, size_t n, const char *v) {
    for (size_t i = 0; i < n; i++)
        if (str_eq(c[i].value, v)) return true;
    return false;
}

/* the problem of one present value, NULL when it satisfies its field */
static char *field_problem(const json_t *f, const json_t *v) {
    const char *type = json_get_str(f, "type");
    sb_t b = SB_INIT;
    if (!strcmp(type, "boolean")) {
        if (!json_is_bool(v)) sb_append(&b, "must be boolean");
    } else if (!strcmp(type, "number") || !strcmp(type, "integer")) {
        if (!json_is_num(v)) sb_append(&b, !strcmp(type, "integer") ? "must be an integer" : "must be a number");
        else if (!strcmp(type, "integer") && numv(v) != floor(numv(v))) sb_append(&b, "must be an integer");
        else if (json_is_num(json_get(f, "minimum")) && numv(v) < numv(json_get(f, "minimum"))) {
            sb_append(&b, "must be at least ");
            js_num(&b, numv(json_get(f, "minimum")));
        } else if (json_is_num(json_get(f, "maximum")) && numv(v) > numv(json_get(f, "maximum"))) {
            sb_append(&b, "must be at most ");
            js_num(&b, numv(json_get(f, "maximum")));
        }
    } else if (!strcmp(type, "array")) {
        const json_t *items = json_get(f, "items");
        size_t n;
        choice_t *c = choices(json_get(items, "anyOf"), json_get(items, "enum"), json_get(items, "enumNames"), &n);
        const json_t *x;
        if (json_is_num(json_get(f, "minItems")) && (double)json_len(v) < numv(json_get(f, "minItems"))) {
            sb_append(&b, "must be at least length ");
            js_num(&b, numv(json_get(f, "minItems")));
        } else if (json_is_num(json_get(f, "maxItems")) && (double)json_len(v) > numv(json_get(f, "maxItems"))) {
            sb_append(&b, "must be at most length ");
            js_num(&b, numv(json_get(f, "maxItems")));
        } else {
            json_arr_foreach(v, i, x) {
                if (in_choices(c, n, json_sv(x))) continue;
                one_of(&b, c, n);
                v = x;
                break;
            }
        }
        free(c);
    } else {
        size_t n;
        choice_t *c = choices(json_get(f, "oneOf"), json_get(f, "enum"), json_get(f, "enumNames"), &n);
        const char *s = json_sv(v);
        if (!s) sb_append(&b, "must be a string");
        else if (n && !in_choices(c, n, s)) one_of(&b, c, n);
        else if (json_is_num(json_get(f, "minLength")) && (double)hf_utf16_len(s) < numv(json_get(f, "minLength"))) {
            sb_append(&b, "must be at least length ");
            js_num(&b, numv(json_get(f, "minLength")));
        } else if (json_is_num(json_get(f, "maxLength")) && (double)hf_utf16_len(s) > numv(json_get(f, "maxLength"))) {
            sb_append(&b, "must be at most length ");
            js_num(&b, numv(json_get(f, "maxLength")));
        } else if (json_get_str(f, "format") && !format_ok(json_get_str(f, "format"), s)) {
            const char *fmt = json_get_str(f, "format");
            sb_append(&b, !strcmp(fmt, "email") ? "must be an email address"
                          : !strcmp(fmt, "uri") ? "must be a URI"
                          : !strcmp(fmt, "date") ? "must be a date (YYYY-MM-DD)"
                                                 : "must be a date-time (YYYY-MM-DDTHH:MM:SSZ)");
        }
        free(c);
    }
    if (!b.len) return NULL;
    sb_append(&b, " (was ");
    if (json_is_arr(v) && (strstr(b.s, "length"))) js_num(&b, (double)json_len(v));
    else if (json_is_str(v) && strstr(b.s, "length")) js_num(&b, (double)hf_utf16_len(json_sv(v)));
    else was(&b, v);
    sb_putc(&b, ')');
    return sb_detach(&b);
}

char *mcp_elicit_problem(const json_t *req, const json_t *content) {
    const json_t *schema = json_get(req, "requestedSchema"), *required = json_get(schema, "required");
    const char *name;
    json_t *f;
    json_obj_foreach(json_get(schema, "properties"), i, name, f) {
        const json_t *v = json_get(content, name);
        char *p = v ? field_problem(f, v) : listed(required, name) ? xstrdup("Required") : NULL;
        if (!p) continue;
        char *out = xasprintf("%s: %s", json_get_str(f, "title") ? json_get_str(f, "title") : name, p);
        free(p);
        return out;
    }
    return NULL;
}
