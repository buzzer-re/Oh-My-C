/* web.c - URL reading (HTML -> markdown) and the scraping/API search engines of web_search (websearch.c). */
#define _GNU_SOURCE /* memmem, strcasestr, vasprintf: glibc before 2.38 declares them only with it */
#include "web.h"
#include "websearch.h"

#include "config/settings.h"
#include "core/fs.h"
#include "net/http.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>

/* ---------- HTML -> markdown ---------- */


/* web_search request timeout (`providers.webSearchTimeoutSeconds`, omp default 60s) */
int64_t ws_timeout_ms(void) {
    int64_t s = settings_int("providers.webSearchTimeoutSeconds", 60);
    return (s > 0 ? s : 60) * 1000;
}
static const struct {
    const char *name;
    const char *val;
} ENTITIES[] = {
    {"amp", "&"},   {"lt", "<"},     {"gt", ">"},      {"quot", "\""},   {"apos", "'"},    {"nbsp", " "},
    {"mdash", "—"}, {"ndash", "–"},  {"hellip", "…"},  {"copy", "©"},    {"reg", "®"},     {"trade", "™"},
    {"laquo", "«"}, {"raquo", "»"},  {"ldquo", "“"},   {"rdquo", "”"},   {"lsquo", "‘"},   {"rsquo", "’"},
    {"bull", "•"},  {"middot", "·"}, {"times", "×"},   {"divide", "÷"},  {"deg", "°"},     {"euro", "€"},
    {"pound", "£"}, {"yen", "¥"},    {"cent", "¢"},    {"sect", "§"},    {"para", "¶"},    {"rarr", "→"},
    {"larr", "←"},  {"uarr", "↑"},   {"darr", "↓"},    {"le", "≤"},      {"ge", "≥"},      {"ne", "≠"},
};

static size_t decode_entity(const char *s, size_t n, sb_t *out) {
    /* s points at '&' */
    size_t i = 1;
    while (i < n && i < 12 && s[i] != ';' && (isalnum((unsigned char)s[i]) || s[i] == '#')) i++;
    if (i >= n || s[i] != ';') {
        sb_putc(out, '&');
        return 1;
    }
    if (s[1] == '#') {
        uint32_t cp = (s[2] == 'x' || s[2] == 'X') ? (uint32_t)strtoul(s + 3, NULL, 16) : (uint32_t)strtoul(s + 2, NULL, 10);
        if (cp == 0 || cp > 0x10FFFF) cp = 0xFFFD;
        sb_append_utf8(out, cp);
        return i + 1;
    }
    for (size_t k = 0; k < ARRAY_LEN(ENTITIES); k++) {
        size_t l = strlen(ENTITIES[k].name);
        if (l == i - 1 && strncmp(s + 1, ENTITIES[k].name, l) == 0) {
            sb_append(out, ENTITIES[k].val);
            return i + 1;
        }
    }
    sb_appendn(out, s, i + 1);
    return i + 1;
}

typedef struct {
    sb_t out;
    int pre;          /* inside <pre> */
    size_t pre_start; /* output offset just past the open fence (its language goes before the newline ending there) */
    bool pre_lang;    /* the open fence names its language */
    char skip_el[32]; /* an element left out with its content: gutters, aria-hidden decorations, visual math copies */
    int skip_el_depth;
    int table_row;    /* rows closed in the current table (the first gets the header separator) */
    int row_cells;
    int skip;         /* inside script/style/etc */
    int list_depth;
    int ol_counter[16];
    bool ol[16];
    char *href;
    size_t link_start;
    bool need_space;
    const char *base;
    char *title;
    bool in_title;
    sb_t title_buf;
} h2m_t;

static void ensure_blank(h2m_t *h) {
    sb_t *o = &h->out;
    while (o->len && (o->s[o->len - 1] == ' ')) o->len--;
    if (!o->len) return;
    if (o->s[o->len - 1] != '\n') sb_putc(o, '\n');
    if (o->len < 2 || o->s[o->len - 2] != '\n') sb_putc(o, '\n');
    o->s[o->len] = 0;
}

static void ensure_nl(h2m_t *h) {
    sb_t *o = &h->out;
    while (o->len && o->s[o->len - 1] == ' ') o->len--;
    if (o->len && o->s[o->len - 1] != '\n') sb_putc(o, '\n');
    if (o->s) o->s[o->len] = 0;
}

static char *attr_val(const char *tag, size_t n, const char *name) {
    size_t nl = strlen(name);
    for (size_t i = 0; i + nl < n; i++) {
        if (strncasecmp(tag + i, name, nl) == 0 && (i == 0 || isspace((unsigned char)tag[i - 1]))) {
            size_t j = i + nl;
            while (j < n && isspace((unsigned char)tag[j])) j++;
            if (j >= n || tag[j] != '=') continue;
            j++;
            while (j < n && isspace((unsigned char)tag[j])) j++;
            char q = (j < n && (tag[j] == '"' || tag[j] == '\'')) ? tag[j++] : 0;
            size_t st = j;
            while (j < n && (q ? tag[j] != q : !isspace((unsigned char)tag[j]) && tag[j] != '>')) j++;
            return xstrndup(tag + st, j - st);
        }
    }
    return NULL;
}

static bool tag_is(const char *name, const char *t) { return strcasecmp(name, t) == 0; }

/* a whitespace-separated token of `cls` equal to `tok` (ASCII case-insensitive) */
static bool class_has(const char *cls, const char *tok) {
    size_t tl = strlen(tok);
    for (const char *p = cls; *p;) {
        while (isspace((unsigned char)*p)) p++;
        const char *e = p;
        while (*e && !isspace((unsigned char)*e)) e++;
        if ((size_t)(e - p) == tl && !strncasecmp(p, tok, tl)) return true;
        p = e;
    }
    return false;
}

/* is_gutter (omp 0bfefe3664): a line-number gutter of a code listing, by a class token naming one or ending in
 * `-name`/`_name` */
static bool is_gutter(const char *cls) {
    static const char *const names[] = {"line-number", "linenumber", "line-numbers-wrapper", "line-numbers-rows", "lineno",
                                        "linenos",     "blob-num",   "linenumbers",          "rouge-gutter"};
    for (const char *p = cls; *p;) {
        while (isspace((unsigned char)*p)) p++;
        const char *e = p;
        while (*e && !isspace((unsigned char)*e)) e++;
        size_t tl = (size_t)(e - p);
        for (size_t i = 0; i < ARRAY_LEN(names); i++) {
            size_t nl = strlen(names[i]);
            if (tl < nl || strncasecmp(e - nl, names[i], nl)) continue;
            if (tl == nl || e[-(ptrdiff_t)nl - 1] == '-' || e[-(ptrdiff_t)nl - 1] == '_') return true;
        }
        p = e;
    }
    return false;
}

static bool is_lang(const char *s, size_t n) {
    if (!n || n > 32) return false;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]) && !strchr("+#-._", s[i])) return false;
    return true;
}

/* code_lang: the language a `pre`/`code` names: `language-x`, `lang-x`, `highlight-source-x`, `highlight-x` classes,
 * then the `data-language`, `data-lang` and `syntax` attributes (owned, NULL without one) */
static char *code_lang(const char *tag, size_t n) {
    static const char *const prefixes[] = {"language-", "lang-", "highlight-source-", "highlight-"};
    char *cls = attr_val(tag, n, "class");
    char *lang = NULL;
    for (const char *p = cls ? cls : ""; *p && !lang;) {
        while (isspace((unsigned char)*p)) p++;
        const char *e = p;
        while (*e && !isspace((unsigned char)*e)) e++;
        for (size_t i = 0; i < ARRAY_LEN(prefixes) && !lang; i++) {
            size_t pl = strlen(prefixes[i]);
            if ((size_t)(e - p) > pl && !strncmp(p, prefixes[i], pl) && is_lang(p + pl, (size_t)(e - p) - pl))
                lang = xstrndup(p + pl, (size_t)(e - p) - pl);
        }
        p = e;
    }
    free(cls);
    static const char *const attrs[] = {"data-language", "data-lang", "syntax"};
    for (size_t i = 0; i < ARRAY_LEN(attrs) && !lang; i++) {
        char *v = attr_val(tag, n, attrs[i]);
        char *t = v ? str_trim(v) : NULL;
        free(v);
        if (t && is_lang(t, strlen(t))) lang = t;
        else free(t);
    }
    return lang;
}

static bool is_void(const char *name) {
    static const char *const v[] = {"area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta", "source", "track", "wbr"};
    for (size_t i = 0; i < ARRAY_LEN(v); i++)
        if (!strcmp(name, v[i])) return true;
    return false;
}

/* an element left out with everything in it: line-number gutters, aria-hidden decorations (KaTeX's visual copy among
 * them) and MathJax 2's rendered copies of the formula its source script keeps */
static bool skipped_element(const char *tag, size_t n) {
    char *hidden = attr_val(tag, n, "aria-hidden");
    char *ht = hidden ? str_trim(hidden) : NULL;
    bool skip = ht && !strcasecmp(ht, "true");
    free(hidden);
    free(ht);
    if (skip) return true;
    char *cls = attr_val(tag, n, "class");
    if (cls)
        skip = is_gutter(cls) || class_has(cls, "katex-html") || class_has(cls, "MathJax") ||
               class_has(cls, "MathJax_Display") || class_has(cls, "MathJax_Preview");
    free(cls);
    return skip;
}

/* a formula as Markdown TeX: `$…$` inline, a display equation a `$$` block of its own (lines kept) */
static void emit_formula(h2m_t *h, const char *tex, bool display) {
    char *t = str_trim(tex);
    if (*t) {
        if (display) {
            ensure_blank(h);
            sb_appendf(&h->out, "$$\n%s\n$$\n\n", t);
        } else {
            sb_putc(&h->out, '$');
            for (const char *p = t; *p; p++) sb_putc(&h->out, *p == '\n' ? ' ' : *p);
            sb_putc(&h->out, '$');
        }
    }
    free(t);
}

static void handle_tag(h2m_t *h, const char *tag, size_t n) {
    bool closing = n && tag[0] == '/';
    const char *p = tag + (closing ? 1 : 0);
    char name[32];
    size_t k = 0;
    while (k < sizeof name - 1 && p + k < tag + n && (isalnum((unsigned char)p[k]) || p[k] == '-')) {
        name[k] = (char)tolower((unsigned char)p[k]);
        k++;
    }
    name[k] = 0;
    if (!k) return;
    bool self_closing = n && tag[n - 1] == '/';
    if (h->skip_el_depth) {
        if (!strcmp(name, h->skip_el)) {
            if (closing) h->skip_el_depth--;
            else if (!self_closing) h->skip_el_depth++;
        }
        return;
    }
    static const char *skip_tags[] = {"script", "style", "noscript", "svg", "template", "iframe", "head"};
    for (size_t i = 0; i < ARRAY_LEN(skip_tags); i++) {
        if (tag_is(name, skip_tags[i])) {
            if (tag_is(name, "head")) return; /* head content handled via title only */
            if (closing) {
                if (h->skip) h->skip--;
            } else if (!(n && tag[n - 1] == '/')) {
                h->skip++;
            }
            return;
        }
    }
    if (tag_is(name, "title")) {
        h->in_title = !closing;
        if (closing && !h->title) h->title = sb_detach(&h->title_buf);
        return;
    }
    if (h->skip) return;
    if (!closing && !self_closing && !is_void(name) && skipped_element(tag, n)) {
        snprintf(h->skip_el, sizeof h->skip_el, "%s", name);
        h->skip_el_depth = 1;
        return;
    }
    if (name[0] == 'h' && name[1] >= '1' && name[1] <= '6' && !name[2]) {
        ensure_blank(h);
        if (!closing) {
            for (int i = 0; i < name[1] - '0'; i++) sb_putc(&h->out, '#');
            sb_putc(&h->out, ' ');
        }
        return;
    }
    if (tag_is(name, "p") || tag_is(name, "div") || tag_is(name, "section") || tag_is(name, "article") ||
        tag_is(name, "header") || tag_is(name, "footer") || tag_is(name, "table") || tag_is(name, "blockquote") ||
        tag_is(name, "main") || tag_is(name, "figure")) {
        ensure_blank(h);
        if (!closing && tag_is(name, "blockquote")) sb_append(&h->out, "> ");
        if (!closing && tag_is(name, "table")) h->table_row = 0;
        return;
    }
    if (tag_is(name, "br")) {
        sb_putc(&h->out, '\n');
        return;
    }
    if (tag_is(name, "hr")) {
        ensure_blank(h);
        sb_append(&h->out, "---\n\n");
        return;
    }
    if (tag_is(name, "tr")) {
        ensure_nl(h);
        if (!closing) {
            sb_append(&h->out, "| ");
            h->row_cells = 0;
        } else if (h->table_row++ == 0 && h->row_cells) {
            /* the first row heads the table: Markdown's separator row makes the rows a table */
            sb_putc(&h->out, '|');
            for (int c = 0; c < h->row_cells; c++) sb_append(&h->out, " --- |");
            sb_putc(&h->out, '\n');
        }
        return;
    }
    if (tag_is(name, "td") || tag_is(name, "th")) {
        if (closing) sb_append(&h->out, " | ");
        else h->row_cells++;
        return;
    }
    if (tag_is(name, "ul") || tag_is(name, "ol")) {
        if (closing) {
            if (h->list_depth) h->list_depth--;
            ensure_blank(h);
        } else {
            ensure_nl(h);
            if (h->list_depth < 15) h->list_depth++;
            h->ol[h->list_depth] = tag_is(name, "ol");
            h->ol_counter[h->list_depth] = 0;
        }
        return;
    }
    if (tag_is(name, "li")) {
        if (closing) return;
        ensure_nl(h);
        for (int i = 1; i < h->list_depth; i++) sb_append(&h->out, "  ");
        if (h->ol[h->list_depth]) sb_appendf(&h->out, "%d. ", ++h->ol_counter[h->list_depth]);
        else sb_append(&h->out, "- ");
        return;
    }
    if (tag_is(name, "pre")) {
        if (closing) {
            if (h->pre) h->pre--;
            ensure_nl(h);
            sb_append(&h->out, "```\n\n");
        } else {
            ensure_blank(h);
            char *lang = code_lang(tag, n);
            sb_appendf(&h->out, "```%s\n", lang ? lang : "");
            h->pre_lang = lang != NULL;
            h->pre_start = h->out.len;
            free(lang);
            h->pre++;
        }
        return;
    }
    if (tag_is(name, "code")) {
        if (!h->pre) sb_putc(&h->out, '`');
        else if (!closing && !h->pre_lang && h->out.len == h->pre_start) {
            /* the fence takes the language its code element names */
            char *lang = code_lang(tag, n);
            if (lang) {
                sb_truncate(&h->out, h->pre_start - 1);
                sb_appendf(&h->out, "%s\n", lang);
                h->pre_start = h->out.len;
                h->pre_lang = true;
                free(lang);
            }
        }
        return;
    }
    if (tag_is(name, "strong") || tag_is(name, "b")) {
        sb_append(&h->out, "**");
        return;
    }
    if (tag_is(name, "em") || tag_is(name, "i")) {
        sb_putc(&h->out, '_');
        return;
    }
    if (tag_is(name, "a")) {
        if (!closing) {
            free(h->href);
            h->href = attr_val(tag, n, "href");
            h->link_start = h->out.len;
            if (h->href) sb_putc(&h->out, '[');
        } else if (h->href) {
            if (h->out.len == h->link_start + 1) {
                sb_truncate(&h->out, h->link_start);
            } else if (!str_starts(h->href, "javascript:") && h->href[0] != '#') {
                char *abs = h->base ? url_resolve(h->base, h->href) : xstrdup(h->href);
                sb_appendf(&h->out, "](%s)", abs);
                free(abs);
            } else {
                sb_putc(&h->out, ']');
            }
            free(h->href);
            h->href = NULL;
        }
        return;
    }
    if (tag_is(name, "img") && !closing) {
        char *alt = attr_val(tag, n, "alt");
        if (alt && *alt) sb_appendf(&h->out, "![%s]", alt);
        free(alt);
    }
}

/* the first case-insensitive `needle` in [s, end) */
static const char *ci_find(const char *s, const char *end, const char *needle) {
    size_t nl = strlen(needle);
    for (; s + nl <= end; s++)
        if (!strncasecmp(s, needle, nl)) return s;
    return NULL;
}

/* math.rs `source` (omp 0bfefe3664): a formula's TeX from a MathJax source script (`type="math/tex"`) or a `<math>`
 * element's TeX annotation or `alttext`, written as Markdown TeX in place of the visual rendering; returns the offset
 * past the element, 0 when `html + i` starts no formula with a source */
static size_t math_source(h2m_t *h, const char *html, size_t len, size_t i) {
    const char *s = html + i, *end = html + len;
    bool script = (size_t)(end - s) > 8 && !strncasecmp(s, "<script", 7) && isspace((unsigned char)s[7]);
    bool math = (size_t)(end - s) > 6 && !strncasecmp(s, "<math", 5) && (isspace((unsigned char)s[5]) || s[5] == '>');
    if (!script && !math) return 0;
    const char *gt = memchr(s, '>', (size_t)(end - s));
    if (!gt) return 0;
    size_t tn = (size_t)(gt - s - 1);
    const char *close = ci_find(gt + 1, end, script ? "</script" : "</math");
    const char *close_end = close ? memchr(close, '>', (size_t)(end - close)) : NULL;
    if (!close_end) return 0;
    char *tex = NULL;
    bool display = false;
    if (script) {
        char *type = attr_val(s + 1, tn, "type");
        char *t = type ? str_trim(type) : NULL;
        free(type);
        if (t && !strncasecmp(t, "math/tex", 8) && (!t[8] || t[8] == ';' || isspace((unsigned char)t[8]))) {
            display = str_istr(t + 8, "mode=display") != NULL;
            tex = xstrndup(gt + 1, (size_t)(close - gt - 1));
        }
        free(t);
    } else {
        char *disp = attr_val(s + 1, tn, "display");
        display = disp && !strcasecmp(disp, "block");
        free(disp);
        for (const char *a = gt + 1; !tex && (a = ci_find(a, close, "<annotation")) != NULL; a++) {
            const char *agt = memchr(a, '>', (size_t)(close - a));
            if (!agt) break;
            char *enc = attr_val(a + 1, (size_t)(agt - a - 1), "encoding");
            char *et = enc ? str_trim(enc) : NULL;
            free(enc);
            if (et && (!strcasecmp(et, "application/x-tex") || !strcasecmp(et, "application/x-latex") || !strcasecmp(et, "text/latex"))) {
                const char *aend = ci_find(agt + 1, close, "</annotation");
                if (aend) {
                    sb_t t = SB_INIT;
                    for (const char *q = agt + 1; q < aend;) {
                        if (*q == '&') q += decode_entity(q, (size_t)(aend - q), &t);
                        else sb_putc(&t, *q++);
                    }
                    tex = sb_detach(&t);
                }
            }
            free(et);
        }
        if (!tex) tex = attr_val(s + 1, tn, "alttext");
    }
    if (!tex) return 0;
    emit_formula(h, tex, display);
    free(tex);
    return (size_t)(close_end - html) + 1;
}


char *html_to_markdown(const char *html, size_t len, const char *base_url, char **title_out) {
    h2m_t h = {0};
    h.base = base_url;
    size_t i = 0;
    while (i < len) {
        char c = html[i];
        if (c == '<') {
            size_t past = !h.skip && !h.skip_el_depth && !h.in_title && !h.pre ? math_source(&h, html, len, i) : 0;
            if (past) {
                i = past;
                continue;
            }
            if (i + 3 < len && strncmp(html + i, "<!--", 4) == 0) {
                const char *e = memmem(html + i + 4, len - i - 4, "-->", 3);
                i = e ? (size_t)(e - html) + 3 : len;
                continue;
            }
            const char *e = memchr(html + i, '>', len - i);
            if (!e) break;
            handle_tag(&h, html + i + 1, (size_t)(e - html - i - 1));
            i = (size_t)(e - html) + 1;
            continue;
        }
        if (h.in_title) {
            if (c == '&') i += decode_entity(html + i, len - i, &h.title_buf);
            else {
                sb_putc(&h.title_buf, isspace((unsigned char)c) ? ' ' : c);
                i++;
            }
            continue;
        }
        if (h.skip || h.skip_el_depth) {
            i++;
            continue;
        }
        if (c == '&') {
            i += decode_entity(html + i, len - i, &h.out);
            continue;
        }
        /* HTML drops the newline that opens a `pre` */
        if (h.pre && h.out.len == h.pre_start && (c == '\n' || (c == '\r' && i + 1 < len && html[i + 1] == '\n'))) {
            i += c == '\r' ? 2 : 1;
            continue;
        }
        if (!h.pre && isspace((unsigned char)c)) {
            if (h.out.len && !isspace((unsigned char)h.out.s[h.out.len - 1])) sb_putc(&h.out, ' ');
            i++;
            continue;
        }
        sb_putc(&h.out, c);
        i++;
    }
    free(h.href);
    /* collapse 3+ newlines and trim lines; preformatted blocks keep their blank lines (omp 5e91ed5d9c) */
    strvec_t lines = str_split(sb_cstr(&h.out), "\n");
    sb_t r = SB_INIT;
    int blanks = 0;
    bool fence = false;
    for (size_t k = 0; k < lines.n; k++) {
        char *t = lines.v[k];
        size_t l = strlen(t);
        while (l && (t[l - 1] == ' ' || t[l - 1] == '\t')) t[--l] = 0;
        if (str_starts(t, "```")) fence = !fence;
        if (!l && !fence) {
            if (++blanks > 1 || !r.len) continue;
        } else {
            blanks = 0;
        }
        sb_append(&r, t);
        sb_putc(&r, '\n');
    }
    strvec_free(&lines);
    sb_free(&h.out);
    if (title_out) {
        *title_out = h.title ? h.title : (h.title_buf.len ? sb_detach(&h.title_buf) : NULL);
        if (*title_out) {
            char *t = str_trim(*title_out);
            free(*title_out);
            *title_out = t;
        }
    } else {
        free(h.title);
    }
    sb_free(&h.title_buf);
    return sb_detach(&r);
}

/* ---------- bot walls (web/scrapers/types.ts botWallOf) ---------- */

/* CHALLENGE_PAGE_MAX_CHARS: a challenge interstitial carries no content; a larger page is no wall */
#define CHALLENGE_PAGE_MAX 65536

/* the value of attribute `name` in the start-tag attribute text a..e (entities decoded), owned, NULL if absent */
static char *tag_attr(const char *a, const char *e, const char *name) {
    size_t nl = strlen(name);
    while (a < e) {
        while (a < e && (isspace((unsigned char)*a) || *a == '/')) a++;
        const char *ks = a;
        while (a < e && !isspace((unsigned char)*a) && *a != '=' && *a != '/' && *a != '>') a++;
        size_t kl = (size_t)(a - ks);
        if (!kl) {
            if (a < e) a++;
            continue;
        }
        while (a < e && isspace((unsigned char)*a)) a++;
        const char *vs = a, *ve = a;
        if (a < e && *a == '=') {
            a++;
            while (a < e && isspace((unsigned char)*a)) a++;
            if (a < e && (*a == '"' || *a == '\'')) {
                char q = *a++;
                vs = a;
                while (a < e && *a != q) a++;
                ve = a;
                if (a < e) a++;
            } else {
                vs = a;
                while (a < e && !isspace((unsigned char)*a) && *a != '>') a++;
                ve = a;
            }
        }
        if (kl == nl && !strncasecmp(ks, name, nl)) {
            sb_t v = SB_INIT;
            for (const char *p = vs; p < ve;) {
                if (*p == '&') p += decode_entity(p, (size_t)(ve - p), &v);
                else sb_putc(&v, *p++);
            }
            return sb_detach(&v);
        }
    }
    return NULL;
}

/* hasChallengeForm: a page small enough to be an interstitial holds an `<input name="js_challenge">` field outside
 * `<template>`, tokenized as a browser does: a form quoted in a comment, script, raw-text element or attribute is no
 * field, and a tag cut off by the end of the page is text */
static bool has_challenge_form(const char *html, size_t n) {
    if (n > CHALLENGE_PAGE_MAX) return false;
    static const char *const RAW[] = {"script", "style", "textarea", "title", "xmp", "iframe", "noembed", "noframes", NULL};
    int template_depth = 0;
    for (size_t i = 0; i < n;) {
        if (html[i] != '<') {
            i++;
            continue;
        }
        if (i + 4 <= n && !memcmp(html + i, "<!--", 4)) {
            const char *end = memmem(html + i + 4, n - i - 4, "-->", 3);
            if (!end) return false;
            i = (size_t)(end - html) + 3;
            continue;
        }
        if (i + 1 < n && (html[i + 1] == '!' || html[i + 1] == '?')) { /* doctype / bogus comment */
            const char *end = memchr(html + i, '>', n - i);
            if (!end) return false;
            i = (size_t)(end - html) + 1;
            continue;
        }
        bool closing = i + 1 < n && html[i + 1] == '/';
        size_t ns = i + 1 + closing, ne = ns;
        if (ne >= n || !isalpha((unsigned char)html[ne])) {
            i++;
            continue;
        }
        while (ne < n && !isspace((unsigned char)html[ne]) && html[ne] != '/' && html[ne] != '>') ne++;
        /* the tag's end, skipping quoted attribute values */
        size_t k = ne;
        char q = 0;
        for (; k < n; k++) {
            if (q) {
                if (html[k] == q) q = 0;
            } else if (html[k] == '"' || html[k] == '\'') {
                q = html[k];
            } else if (html[k] == '>') {
                break;
            }
        }
        if (k >= n) return false; /* cut off by the end of the page */
        size_t nl = ne - ns;
        const char *name = html + ns;
        if (nl == 8 && !strncasecmp(name, "template", 8)) template_depth += closing ? (template_depth > 0 ? -1 : 0) : 1;
        if (!closing && nl == 5 && !strncasecmp(name, "input", 5) && !template_depth) {
            char *v = tag_attr(html + ne, html + k, "name");
            bool hit = v && !strcmp(v, "js_challenge");
            free(v);
            if (hit) return true;
        }
        i = k + 1;
        if (!closing)
            for (const char *const *r = RAW; *r; r++) {
                size_t rl = strlen(*r);
                if (rl != nl || strncasecmp(name, *r, rl)) continue;
                /* raw text ends only at a full end tag: `</name` then whitespace, `/` or `>` */
                size_t j = i;
                for (;;) {
                    const char *lt = memmem(html + j, n - j, "</", 2);
                    if (!lt) return false;
                    size_t at = (size_t)(lt - html) + 2;
                    if (at + rl < n && !strncasecmp(html + at, *r, rl) &&
                        (isspace((unsigned char)html[at + rl]) || html[at + rl] == '/' || html[at + rl] == '>')) {
                        i = (size_t)(lt - html);
                        break;
                    }
                    j = at;
                }
                break;
            }
    }
    return false;
}

/* botWallOf: the bot protection whose challenge or block page an HTML response is (static string), or NULL. A 2xx page
 * counts only from Cloudflare's header or a live challenge form; vendor markers in the body count on an error status. */
const char *web_bot_wall(int status, const char *content_type, const char *cf_mitigated, const char *body, size_t n) {
    if (!content_type || !strstr(content_type, "html")) return NULL;
    if (cf_mitigated && !strcmp(cf_mitigated, "challenge")) return "Cloudflare";
    if (body && has_challenge_form(body, n)) return "JavaScript challenge";
    if (status >= 200 && status < 300) return NULL;
    if (!body) return NULL;
#define HAS(lit) (memmem(body, n, lit, sizeof lit - 1) != NULL)
    if (HAS("_cf_chl_opt")) return "Cloudflare";
    if (HAS("captcha-delivery.com")) return "DataDome";
    if (HAS("px-captcha")) return "PerimeterX";
    if (HAS("blocked by network security")) return "network security block";
#undef HAS
    return NULL;
}

/* ---------- read URL ---------- */

/* agent_ladder / chromeUserAgent (omp cf0d307819, b3e9aa96b0): Chrome's stable major now, counted in four-week
 * releases from Chrome 131 (2024-11-12): edges such as Akamai refuse a Chrome major a few releases old */
static int chrome_major(void) {
    const int64_t chrome_131_ms = 1731369600000LL, release_ms = 28LL * 86400000LL;
    int64_t now = now_ms();
    return 131 + (now > chrome_131_ms ? (int)((now - chrome_131_ms) / release_ms) : 0);
}

static char *chrome_ua(const char *platform) {
    return xasprintf("Mozilla/5.0 (%s) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/%d.0.0.0 Safari/537.36", platform, chrome_major());
}

/* the reader's user agents, tried in turn while the site refuses the previous one */
#define UA_RUNGS 3
static char *ladder_agent(int rung) {
    if (rung == 0) return xstrdup("curl/8.0");
    if (rung == 1) return xstrdup("Mozilla/5.0 (compatible; TextBot/1.0)");
    return chrome_ua("Windows NT 10.0; Win64; x64");
}

/* wall.rs BLOCKED_STATUSES: the refusals that rotate the agent */
static bool refusal_status(int status) { return status == 403 || status == 429 || status == 503 || status == 999; }

/* parse_refresh: the target of a `Refresh` header or meta refresh value (`5; url=/next`) against `base`, with its delay;
 * NULL without a target (a bare delay only reloads) */
static char *parse_refresh(const char *value, const char *base, long *delay) {
    const char *v = value;
    while (isspace((unsigned char)*v)) v++;
    const char *d = v;
    while (isdigit((unsigned char)*d)) d++;
    const char *rest = d;
    while (isdigit((unsigned char)*rest) || *rest == '.') rest++;
    if (!*v) return NULL;
    *delay = d == v ? 0 : (d - v > 9 ? 1000000000L : strtol(v, NULL, 10));
    while (isspace((unsigned char)*rest)) rest++;
    if (*rest == ';' || *rest == ',') rest++;
    while (isspace((unsigned char)*rest)) rest++;
    if (!strncasecmp(rest, "url", 3)) {
        const char *q = rest + 3;
        while (isspace((unsigned char)*q)) q++;
        if (*q == '=') {
            rest = q + 1;
            while (isspace((unsigned char)*rest)) rest++;
        }
    }
    char *target;
    if (*rest == '"' || *rest == '\'') {
        const char *end = strchr(rest + 1, *rest);
        target = end ? xstrndup(rest + 1, (size_t)(end - rest - 1)) : xstrdup(rest + 1);
    } else {
        target = xstrdup(rest);
    }
    char *t = str_trim(target);
    free(target);
    if (!*t) {
        free(t);
        return NULL;
    }
    char *abs = url_resolve(base, t);
    free(t);
    return abs;
}

/* the content of the first `<meta http-equiv="refresh" content="…">` (owned) or NULL */
static char *meta_refresh(const char *html, size_t len) {
    for (const char *p = html; p && (size_t)(p - html) < len; p++) {
        p = str_istr(p, "<meta");
        if (!p) return NULL;
        const char *end = strchr(p, '>');
        if (!end) return NULL;
        char *tag = xstrndup(p, (size_t)(end - p));
        char *res = NULL;
        const char *he = str_istr(tag, "http-equiv");
        if (he) {
            const char *q = he + 10;
            while (*q == ' ' || *q == '=' || *q == '"' || *q == '\'') q++;
            if (!strncasecmp(q, "refresh", 7)) {
                const char *c = str_istr(tag, "content");
                if (c) {
                    const char *cv = c + 7;
                    while (*cv == ' ') cv++;
                    if (*cv == '=') {
                        cv++;
                        while (*cv == ' ') cv++;
                        char quote = *cv == '"' || *cv == '\'' ? *cv++ : 0;
                        const char *ce = quote ? strchr(cv, quote) : cv + strcspn(cv, " \t/>");
                        if (ce) {
                            sb_t ub = SB_INIT;
                            for (size_t k = 0, n = (size_t)(ce - cv); k < n;) {
                                if (cv[k] == '&') {
                                    size_t used = decode_entity(cv + k, n - k, &ub);
                                    if (used) {
                                        k += used;
                                        continue;
                                    }
                                }
                                sb_putc(&ub, cv[k++]);
                            }
                            res = sb_detach(&ub);
                        }
                    }
                }
            }
        }
        free(tag);
        if (res) return res;
        p = end;
    }
    return NULL;
}

#define MAX_REFRESH_HOPS 5      /* most Refresh redirects followed for one read */
#define MAX_REFRESH_DELAY_SECS 10 /* a longer delay is a periodic reload, not a redirect */

/* both URLs name the same host (case-insensitive); false when either does not parse */
static bool same_host(const char *a, const char *b) {
    url_t ua, ub;
    memset(&ua, 0, sizeof ua);
    memset(&ub, 0, sizeof ub);
    bool r = url_parse(a, &ua) == 0 && url_parse(b, &ub) == 0 && ua.host && ub.host && !strcasecmp(ua.host, ub.host);
    url_free(&ua);
    url_free(&ub);
    return r;
}

static bool same_page(const char *a, const char *b) {
    size_t la = strcspn(a, "#"), lb = strcspn(b, "#");
    return la == lb && !strncmp(a, b, la);
}

/* one page fetch as `agent`: cookies carry across redirects, and a `Refresh` header (or, rendered, a meta refresh) to
 * another http(s) page is followed, up to 5 hops: within the host after at most 10 s, to another host only when
 * immediate, since a delayed one is a page shown before it moves on (a download page) and that page is what was asked
 * for (omp 791261a9b9, fa18e012c4) */
static int fetch_page(const char *url, const char *agent, bool raw, volatile sig_atomic_t *cancel, http_resp_t *r) {
    http_headers_t h = {0};
    http_headers_add(&h, "User-Agent", agent);
    http_headers_add(&h, "Accept", "text/html,application/xhtml+xml,application/json;q=0.9,text/plain;q=0.8,*/*;q=0.5");
    http_headers_add(&h, "Accept-Language", "en-US,en;q=0.9");
    /* an agent claiming a browser engine sends the navigation headers a browser sends */
    if (strstr(agent, "AppleWebKit/") || strstr(agent, "Gecko/")) {
        http_headers_add(&h, "Sec-Fetch-Dest", "document");
        http_headers_add(&h, "Sec-Fetch-Mode", "navigate");
        http_headers_add(&h, "Sec-Fetch-Site", "none");
        http_headers_add(&h, "Sec-Fetch-User", "?1");
        http_headers_add(&h, "Upgrade-Insecure-Requests", "1");
    }
    http_req_t req = {.method = "GET", .url = url, .headers = &h, .timeout_ms = 30000, .max_redirects = 10,
                      .max_body = 20u << 20, .cancel = cancel, .cookies = true};
    int rc = http_request(&req, r);
    char *hop_url = NULL;
    for (int hops = 0; rc == 0 && r->status < 400 && hops < MAX_REFRESH_HOPS; hops++) {
        const char *page = r->final_url ? r->final_url : url;
        const char *hv = http_headers_get(&r->headers, "Refresh");
        const char *rct = http_headers_get(&r->headers, "Content-Type");
        char *meta = NULL;
        if (!hv && !raw && rct && str_istr(rct, "html") && r->body && str_istr(r->body, "refresh")) meta = meta_refresh(r->body, r->body_len);
        long delay = 0;
        char *target = hv ? parse_refresh(hv, page, &delay) : meta ? parse_refresh(meta, page, &delay) : NULL;
        free(meta);
        if (!target || delay > (same_host(target, page) ? MAX_REFRESH_DELAY_SECS : 0) ||
            !(str_starts(target, "http://") || str_starts(target, "https://")) ||
            same_page(target, page)) {
            free(target);
            break;
        }
        free(hop_url);
        hop_url = target;
        http_resp_free(r);
        req.url = hop_url;
        rc = http_request(&req, r);
    }
    free(hop_url);
    http_headers_free(&h);
    return rc;
}

int web_read_url(tool_env_t *env, const char *url_in, bool programmatic, volatile sig_atomic_t *cancel, tool_result_t *out) {
    UNUSED(env);
    /* selector after the last '/' segment: https://x/y:raw or :10-20 */
    char *url = xstrdup(url_in);
    bool raw = false;
    long lo = 0, hi = 0;
    for (int g = 0; g < 2; g++) {
        char *colon = strrchr(url, ':');
        char *slash = strrchr(url, '/');
        if (!colon || !slash || colon < slash) break;
        const char *sel = colon + 1;
        if (strcmp(sel, "raw") == 0) raw = true;
        else if (isdigit((unsigned char)*sel)) {
            char *e;
            lo = strtol(sel, &e, 10);
            hi = 0;
            if (*e == '-') hi = strtol(e + 1, NULL, 10);
            else if (*e == '+') hi = lo + strtol(e + 1, NULL, 10) - 1;
        } else break;
        *colon = 0;
    }
    /* the user agent ladder (omp cf0d307819): a refusal or a bot wall rotates to the next agent; the last answer stands */
    http_resp_t r;
    int rc = 0;
    for (int rung = 0; rung < UA_RUNGS; rung++) {
        if (rung) http_resp_free(&r);
        char *agent = ladder_agent(rung);
        rc = fetch_page(url, agent, raw, cancel, &r);
        free(agent);
        if (rc != 0) break;
        const char *rct = http_headers_get(&r.headers, "Content-Type");
        if (!refusal_status(r.status) &&
            !web_bot_wall(r.status, rct ? rct : "", http_headers_get(&r.headers, "cf-mitigated"), r.body, r.body_len))
            break;
    }
    if (rc != 0) {
        tool_result_error(out, "Failed to fetch %s: %s", url, r.error ? r.error : "unknown error");
        http_resp_free(&r);
        free(url);
        return 0;
    }
    const char *ct = http_headers_get(&r.headers, "Content-Type");
    if (!ct) ct = "";
    json_t *details = json_obj();
    json_set_str(details, "kind", "url");
    json_set_str(details, "url", url);
    json_set_str(details, "finalUrl", r.final_url ? r.final_url : url);
    json_set_str(details, "contentType", ct);
    /* a wall's response is never content; one served with a 2xx status is a challenge interstitial (`:raw` returns it
     * as fetched) */
    const char *wall = web_bot_wall(r.status, ct, http_headers_get(&r.headers, "cf-mitigated"), r.body, r.body_len);
    if (wall && r.status < 300 && !raw) {
        tool_result_error(out, "Blocked by bot protection (%s, HTTP %d): the site served a challenge instead of the page", wall,
                          r.status);
        out->details = details;
        http_resp_free(&r);
        free(url);
        return 0;
    }
    if (wall && r.status >= 400) {
        tool_result_error(out, "HTTP %d fetching %s\nBlocked by bot protection (%s)", r.status, url, wall);
        out->details = details;
        http_resp_free(&r);
        free(url);
        return 0;
    }
    if (r.status >= 400) {
        tool_result_error(out, "HTTP %d fetching %s\n%.2000s", r.status, url, r.body ? r.body : "");
        out->details = details;
        http_resp_free(&r);
        free(url);
        return 0;
    }
    if (str_starts(ct, "image/")) {
        char *b64 = base64_encode(r.body, r.body_len);
        char *mime = xstrndup(ct, strcspn(ct, ";"));
        tool_result_textf(out, "Fetched image %s (%zu bytes)", url, r.body_len);
        tool_result_image(out, b64, mime);
        free(mime);
        free(b64);
        out->details = details;
        http_resp_free(&r);
        free(url);
        return 0;
    }
    char *text;
    char *title = NULL;
    bool is_html = str_istr(ct, "html") != NULL || (r.body_len > 15 && str_istr(r.body, "<html") != NULL);
    if (is_html && !raw) text = html_to_markdown(r.body, r.body_len, r.final_url ? r.final_url : url, &title);
    else if (fs_is_binary(r.body, r.body_len)) text = xasprintf("[Binary content (%s, %zu bytes)]", ct, r.body_len);
    else text = utf8_sanitize(r.body, r.body_len);
    sb_t b = SB_INIT;
    if (title && *title) sb_appendf(&b, "# %s\n", title);
    sb_appendf(&b, "Source: %s\n\n", r.final_url ? r.final_url : url);
    if (lo > 0) {
        strvec_t lines = str_split(text, "\n");
        long end = hi > 0 ? MIN(hi, (long)lines.n) : programmatic ? (long)lines.n : MIN((long)lines.n, lo + 299);
        for (long i = lo; i <= end; i++) sb_appendf(&b, "%s\n", lines.v[i - 1]);
        if (end < (long)lines.n && !programmatic) sb_appendf(&b, "\n[%ld more lines. Use :%ld to continue]", (long)lines.n - end, end + 1);
        strvec_free(&lines);
    } else {
        size_t n = strlen(text);
        size_t cap = 100000;
        if (n > cap && !programmatic) {
            size_t k = cap;
            while (k && ((unsigned char)text[k] & 0xC0) == 0x80) k--;
            sb_appendn(&b, text, k);
            size_t total_lines = str_count(text, "\n") + 1, shown = str_count(sb_cstr(&b), "\n");
            sb_appendf(&b, "\n\n[Content truncated; %zu lines total. Use :%zu to continue]", total_lines, shown);
        } else {
            sb_append(&b, text);
        }
    }
    tool_result_text(out, sb_cstr(&b));
    out->details = details;
    sb_free(&b);
    free(text);
    free(title);
    http_resp_free(&r);
    free(url);
    return 0;
}

/* ---------- web search ---------- */


void sres_free(sresults_t *v) {
    for (size_t i = 0; i < v->n; i++) {
        free(v->v[i].title);
        free(v->v[i].url);
        free(v->v[i].snippet);
        free(v->v[i].date);
    }
    vec_free(v);
}

void sres_add(sresults_t *v, const char *t, const char *u, const char *s) {
    sresult_t r = {xstrdup(t ? t : ""), xstrdup(u ? u : ""), xstrdup(s ? s : ""), NULL};
    vec_push(v, r);
}


/* engine requests honor OMC_PROVIDER_URL_REWRITE (test hook: the suite never reaches real search endpoints) */
static int ws_post_json(const char *url, const http_headers_t *h, const char *body, int64_t timeout_ms, http_resp_t *r) {
    char *u = ai_rewrite_url(url);
    int rc = http_post_json(u, h, body, timeout_ms, r);
    free(u);
    return rc;
}

static int ws_get(const char *url, const http_headers_t *h, int64_t timeout_ms, http_resp_t *r) {
    char *u = ai_rewrite_url(url);
    int rc = http_get(u, h, timeout_ms, r);
    free(u);
    return rc;
}

/* ---------- Parallel (omp providers/parallel.ts): keyless public MCP, or the REST API with PARALLEL_API_KEY ---------- */

static const int RECENCY_DAYS_N[4] = {1, 7, 30, 365};
static const char *const RECENCY_NAMES[4] = {"day", "week", "month", "year"};

/* recencyAfterDate: UTC YYYY-MM-DD */
char *ws_recency_after_date(const char *recency) {
    for (int i = 0; i < 4; i++)
        if (str_eq(recency, RECENCY_NAMES[i])) {
            time_t t = time(NULL) - (time_t)RECENCY_DAYS_N[i] * 86400;
            struct tm tm;
            gmtime_r(&t, &tm);
            char buf[16];
            strftime(buf, sizeof buf, "%Y-%m-%d", &tm);
            return xstrdup(buf);
        }
    return NULL;
}

/* the JSON-RPC response of an MCP POST answered as JSON or as an SSE stream */
json_t *mcp_response_json(const char *body, const char *ctype) {
    if (!ctype || !strstr(ctype, "text/event-stream")) return json_parse_str(body);
    json_t *last = NULL;
    for (const char *p = body; p && *p;) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        if (n > 5 && !strncmp(p, "data:", 5)) {
            char *d = xstrndup(p + 5, n - 5);
            json_t *j = json_parse_str(d);
            free(d);
            if (json_get(j, "result") || json_get(j, "error")) {
                json_free(last);
                last = j;
            } else json_free(j);
        }
        p = nl ? nl + 1 : NULL;
    }
    return last;
}

static void parallel_sources(const json_t *payload, int limit, sresults_t *out) {
    json_t *it;
    json_arr_foreach(json_get_arr(payload, "results"), i, it) {
        const char *url = json_get_str(it, "url");
        if (!url || !*url || (int)out->n >= limit) continue;
        sb_t sn = SB_INIT;
        json_t *ex;
        size_t k = 0;
        json_arr_foreach(json_get_arr(it, "excerpts"), j, ex) {
            if (!json_is_str(ex)) continue;
            if (k++) sb_append(&sn, "\n\n");
            sb_append(&sn, json_sv(ex));
        }
        const char *title = json_get_str(it, "title");
        sres_add(out, title && *title ? title : url, url, sb_cstr(&sn));
        const char *pd = json_get_str(it, "publish_date");
        if (pd && *pd) out->v[out->n - 1].date = xstrdup(pd);
        sb_free(&sn);
    }
}

int ws_search_parallel(const char *q, int limit, const char *recency, sresults_t *out, char **err) {
    const char *key = env_get("PARALLEL_API_KEY");
    char *after = recency ? ws_recency_after_date(recency) : NULL;
    http_headers_t h = {0};
    char *ua = xasprintf("omc/%s", OMC_VERSION);
    http_headers_add(&h, "User-Agent", ua);
    free(ua);
    json_t *b = json_obj(), *queries = json_arr();
    const char *url;
    if (key && *key) {
        url = "https://api.parallel.ai/v1/search"; /* the GA Search API (omp 715caa0be7) */
        http_headers_add(&h, "Accept", "application/json");
        http_headers_add(&h, "x-api-key", key);
        json_set_str(b, "objective", q);
        json_push_str(queries, q);
        json_set(b, "search_queries", queries);
        json_set_str(b, "mode", "fast");
        /* GA caps excerpts across all results; the beta cap was 10k chars per result, kept for the default 10 results
         * (omp 84c7a40c7a) */
        json_set_int(b, "max_chars_total", 10 * 10000);
        if (after) {
            json_t *sp = json_obj(), *adv = json_obj();
            json_set_str(sp, "after_date", after);
            json_set(adv, "source_policy", sp);
            json_set(b, "advanced_settings", adv);
        }
    } else {
        url = "https://mcp.parallel.ai/mcp";
        http_headers_add(&h, "Accept", "application/json, text/event-stream");
        char *mq = after ? xasprintf("%s after:%s", q, after) : xstrdup(q);
        json_t *args = json_obj();
        json_set_str(args, "objective", q);
        json_push_str(queries, mq);
        json_set(args, "search_queries", queries);
        json_set_str(args, "model_name", "parallel");
        free(mq);
        json_t *params = json_obj();
        json_set_str(params, "name", "web_search");
        json_set(params, "arguments", args);
        char *id = rand_hex(5);
        json_set_str(b, "jsonrpc", "2.0");
        json_set_str(b, "id", id);
        json_set_str(b, "method", "tools/call");
        json_set(b, "params", params);
        free(id);
    }
    free(after);
    char *body = json_dump(b, 0);
    json_free(b);
    http_resp_t r;
    int rc = ws_post_json(url, &h, body, ws_timeout_ms(), &r);
    free(body);
    http_headers_free(&h);
    if (rc != 0) {
        *err = xasprintf("%s", r.error ? r.error : "request failed");
        http_resp_free(&r);
        return -1;
    }
    if (r.status < 200 || r.status >= 300) {
        if (key && *key) *err = xasprintf("Parallel API error (%d): %s", r.status, r.body ? r.body : "");
        else if (r.status == 429) *err = xstrdup("parallel: MCP rate limit reached (429); configure a Parallel API key for higher limits");
        else *err = xasprintf("Parallel MCP request failed (%d): %s", r.status, r.body ? r.body : "");
        http_resp_free(&r);
        return -1;
    }
    json_t *j = key && *key ? json_parse_str(r.body) : mcp_response_json(r.body, http_headers_get(&r.headers, "Content-Type"));
    http_resp_free(&r);
    if (!j) {
        *err = xstrdup(key && *key ? "Parallel search returned an invalid response payload." : "Failed to parse Parallel MCP response");
        return -1;
    }
    int ret = 0;
    if (key && *key) {
        parallel_sources(j, limit, out);
    } else if (json_get(j, "error")) {
        *err = xasprintf("Parallel MCP error: %s", json_get_str(json_get(j, "error"), "message") ? json_get_str(json_get(j, "error"), "message") : "");
        ret = -1;
    } else {
        json_t *res = json_get_obj(j, "result");
        if (json_get_bool(res, "isError", false)) {
            const char *msg = NULL;
            json_t *c;
            json_arr_foreach(json_get_arr(res, "content"), i, c) if (!msg && str_eq(json_get_str(c, "type"), "text")) msg = json_get_str(c, "text");
            char *t = msg ? str_trim(msg) : xstrdup("");
            *err = *t ? t : (free(t), xstrdup("Parallel MCP returned an error"));
            ret = -1;
        } else if (json_get(res, "structuredContent")) {
            parallel_sources(json_get(res, "structuredContent"), limit, out);
        } else if (res) {
            json_t *c;
            json_arr_foreach(json_get_arr(res, "content"), i, c) {
                if (!str_eq(json_get_str(c, "type"), "text") || !json_get_str(c, "text")) continue;
                json_t *pl = json_parse_str(json_get_str(c, "text"));
                if (!pl) continue;
                parallel_sources(pl, limit, out);
                json_free(pl);
                break;
            }
        } else {
            *err = xstrdup("Parallel MCP search returned an unexpected response shape.");
            ret = -1;
        }
    }
    json_free(j);
    return ret;
}

int ws_search_brave(const char *q, int limit, const char *recency, sresults_t *out, char **err) {
    const char *key = env_get("BRAVE_API_KEY");
    if (!key) return -2;
    char *eq = url_encode(q);
    const char *fresh = !recency ? "" : !strcmp(recency, "day") ? "&freshness=pd" : !strcmp(recency, "week") ? "&freshness=pw"
                                      : !strcmp(recency, "month") ? "&freshness=pm" : "&freshness=py";
    char *url = xasprintf("https://api.search.brave.com/res/v1/web/search?q=%s&count=%d%s", eq, limit, fresh);
    free(eq);
    http_headers_t h = {0};
    http_headers_add(&h, "X-Subscription-Token", key);
    http_headers_add(&h, "Accept", "application/json");
    http_resp_t r;
    int rc = ws_get(url, &h, ws_timeout_ms(), &r);
    http_headers_free(&h);
    free(url);
    if (rc != 0 || r.status != 200) {
        *err = xasprintf("brave: %s", rc ? r.error : r.body);
        http_resp_free(&r);
        return -1;
    }
    json_t *j = json_parse_str(r.body);
    json_t *arr = json_get_arr(json_get(j, "web"), "results"), *it;
    json_arr_foreach(arr, i, it) sres_add(out, json_get_str(it, "title"), json_get_str(it, "url"), json_get_str(it, "description"));
    json_free(j);
    http_resp_free(&r);
    return 0;
}

int ws_search_tavily(const char *q, int limit, const char *recency, sresults_t *out, char **err) {
    const char *key = env_get("TAVILY_API_KEY");
    if (!key) return -2;
    json_t *b = json_obj();
    json_set_str(b, "query", q);
    json_set_int(b, "max_results", limit);
    if (recency) json_set_str(b, "time_range", recency);
    char *body = json_dump(b, 0);
    json_free(b);
    http_headers_t h = {0};
    char *auth = xasprintf("Bearer %s", key);
    http_headers_add(&h, "Authorization", auth);
    free(auth);
    http_resp_t r;
    int rc = ws_post_json("https://api.tavily.com/search", &h, body, ws_timeout_ms(), &r);
    free(body);
    http_headers_free(&h);
    if (rc != 0 || r.status != 200) {
        *err = xasprintf("tavily: %s", rc ? r.error : r.body);
        http_resp_free(&r);
        return -1;
    }
    json_t *j = json_parse_str(r.body);
    json_t *arr = json_get_arr(j, "results"), *it;
    json_arr_foreach(arr, i, it) sres_add(out, json_get_str(it, "title"), json_get_str(it, "url"), json_get_str(it, "content"));
    json_free(j);
    http_resp_free(&r);
    return 0;
}

/* exa.ts waitForExaSearchSlot: requests are spaced `exa.searchDelayMs` apart (0 disables pacing) */
static void exa_wait_slot(void) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static int64_t next_at;
    double d = settings_num("exa.searchDelayMs", 1000);
    int64_t delay = isfinite(d) && d > 0 ? (int64_t)floor(d) : 0;
    if (delay <= 0) return;
    pthread_mutex_lock(&mu); /* serialized like omp's promise chain */
    int64_t wait = next_at - mono_ms();
    if (wait > 0) sleep_ms(wait);
    next_at = mono_ms() + delay;
    pthread_mutex_unlock(&mu);
}

/* `text.slice(0, n)` in UTF-16 units (owned) */
static char *slice_utf16(const char *s, size_t n) {
    size_t len = strlen(s), i = 0, units = 0;
    while (i < len) {
        uint32_t cp;
        int k = utf8_decode(s + i, len - i, &cp);
        size_t u = cp >= 0x10000 ? 2 : 1;
        if (units + u > n) break;
        units += u;
        i += (size_t)k;
    }
    return xstrndup(s, i);
}

#define EXA_SNIPPET_CHARS 500
#define EXA_ANSWER_SUMMARIES 3

/* Exa API (omp providers/exa.ts): `exa.searchMode` lite sends type "lite" with highlights capped per result; full sends
 * "auto" with per-result summaries (billed per page) and synthesizes an answer from up to 3 of them */
int ws_search_exa(const char *q, int limit, bool full, sresults_t *out, char **answer, char **err) {
    const char *key = env_get("EXA_API_KEY");
    if (!key) return -2;
    exa_wait_slot();
    json_t *b = json_obj(), *contents = json_obj();
    json_set_str(b, "query", q);
    json_set_int(b, "numResults", limit);
    json_set_str(b, "type", full ? "auto" : "lite");
    if (full) {
        json_t *sum = json_obj();
        json_set_str(sum, "query", q);
        json_set(contents, "summary", sum);
    } else {
        json_t *hl = json_obj();
        json_set_int(hl, "maxCharacters", EXA_SNIPPET_CHARS);
        json_set(contents, "highlights", hl);
    }
    json_set(b, "contents", contents);
    char *body = json_dump(b, 0);
    json_free(b);
    http_headers_t h = {0};
    http_headers_add(&h, "x-api-key", key);
    http_resp_t r;
    int rc = ws_post_json("https://api.exa.ai/search", &h, body, ws_timeout_ms(), &r);
    free(body);
    http_headers_free(&h);
    if (rc != 0 || r.status != 200) {
        *err = xasprintf("exa: %s", rc ? r.error : r.body);
        http_resp_free(&r);
        return -1;
    }
    json_t *j = json_parse_str(r.body);
    json_t *arr = json_get_arr(j, "results"), *it;
    sb_t ans = SB_INIT;
    int parts = 0;
    json_arr_foreach(arr, i, it) {
        const char *url = json_get_str(it, "url");
        if (!url || !*url) continue;
        sb_t s = SB_INIT;
        json_t *x;
        json_arr_foreach(json_get_arr(it, "highlights"), k, x) {
            if (k) sb_putc(&s, ' ');
            sb_append(&s, json_sv(x));
        }
        const char *summary = json_get_str(it, "summary"), *text = json_get_str(it, "text");
        const char *snip = s.len ? sb_cstr(&s) : summary && *summary ? summary : text ? text : "";
        char *cut = slice_utf16(snip, EXA_SNIPPET_CHARS);
        const char *title = json_get_str(it, "title");
        sres_add(out, title ? title : url, url, cut);
        free(cut);
        sb_free(&s);
        /* synthesizeAnswer: `**title**: summary` of the first results that carry a summary */
        char *st = summary ? str_trim(summary) : NULL;
        if (st && *st && parts < EXA_ANSWER_SUMMARIES) {
            char *tt = title ? str_trim(title) : NULL;
            sb_appendf(&ans, "%s**%s**: %s", parts ? "\n\n" : "", tt && *tt ? tt : url, st);
            parts++;
            free(tt);
        }
        free(st);
    }
    *answer = parts ? sb_detach(&ans) : NULL;
    sb_free(&ans);
    json_free(j);
    http_resp_free(&r);
    return 0;
}

/* DuckDuckGo HTML frontend scraper (credential-free) */

/* /^(?:https?:)?\/\/(?:www\.)?duckduckgo\.com\/y\.js(?:[?#]|$)/i on the href with `&amp;` decoded */
static bool ddg_is_ad_redirect(const char *href) {
    if (!href) return false;
    const char *h = href;
    if (!strncasecmp(h, "https:", 6)) h += 6;
    else if (!strncasecmp(h, "http:", 5)) h += 5;
    if (strncmp(h, "//", 2)) return false;
    h += 2;
    if (!strncasecmp(h, "www.", 4)) h += 4;
    if (strncasecmp(h, "duckduckgo.com/y.js", 19)) return false;
    return !h[19] || h[19] == '?' || h[19] == '#';
}

int ws_search_ddg(const char *q, int limit, const char *recency, sresults_t *out, char **err) {
    char *eq = url_encode(q);
    const char *df = !recency ? "" : !strcmp(recency, "day") ? "&df=d" : !strcmp(recency, "week") ? "&df=w"
                                   : !strcmp(recency, "month") ? "&df=m" : "&df=y";
    char *url = xasprintf("https://html.duckduckgo.com/html/?q=%s%s", eq, df);
    free(eq);
    http_headers_t h = {0};
    char *ua = chrome_ua("Macintosh; Intel Mac OS X 10_15_7");
    http_headers_add(&h, "User-Agent", ua);
    free(ua);
    http_headers_add(&h, "Accept", "text/html");
    http_resp_t r;
    int rc = ws_get(url, &h, ws_timeout_ms(), &r);
    http_headers_free(&h);
    free(url);
    if (rc != 0 || r.status != 200) {
        *err = xasprintf("duckduckgo: %s", rc ? r.error : "HTTP error");
        http_resp_free(&r);
        return -1;
    }
    const char *p = r.body;
    while ((int)out->n < limit && (p = strstr(p, "class=\"result__a\""))) {
        const char *tag_start = p;
        while (tag_start > r.body && *tag_start != '<') tag_start--;
        const char *tag_end = strchr(p, '>');
        if (!tag_end) break;
        char *href = attr_val(tag_start + 1, (size_t)(tag_end - tag_start - 1), "href");
        const char *close = strstr(tag_end, "</a>");
        if (!close) {
            free(href);
            break;
        }
        if (ddg_is_ad_redirect(href)) { /* advertising click redirects are excluded before the limit counts them */
            free(href);
            p = close;
            continue;
        }
        char *title = html_to_markdown(tag_end + 1, (size_t)(close - tag_end - 1), NULL, NULL);
        char *snippet = NULL;
        const char *sn = strstr(close, "class=\"result__snippet\"");
        const char *next = strstr(close, "class=\"result__a\"");
        if (sn && (!next || sn < next)) {
            const char *se = strchr(sn, '>');
            const char *sc = se ? strstr(se, "</a>") : NULL;
            if (se && sc) snippet = html_to_markdown(se + 1, (size_t)(sc - se - 1), NULL, NULL);
        }
        /* unwrap //duckduckgo.com/l/?uddg=<encoded> */
        char *real = NULL;
        if (href) {
            const char *u = strstr(href, "uddg=");
            if (u) {
                char *enc = xstrndup(u + 5, strcspn(u + 5, "&"));
                real = url_decode(enc);
                free(enc);
            } else {
                real = xstrdup(href);
            }
        }
        char *tt = str_trim(title), *st = snippet ? str_trim(snippet) : xstrdup("");
        if (real) sres_add(out, tt, real, st);
        free(tt);
        free(st);
        free(title);
        free(snippet);
        free(real);
        free(href);
        p = close;
    }
    http_resp_free(&r);
    if (!out->n) {
        *err = xstrdup("duckduckgo: no results");
        return -1;
    }
    return 0;
}

/* /\s+/g -> " ", trimmed */
char *ws_collapse_spaces(const char *s) {
    sb_t b = SB_INIT;
    bool sp = false;
    for (; *s; s++) {
        if (isspace((unsigned char)*s)) sp = true;
        else {
            if (sp && b.len) sb_putc(&b, ' ');
            sp = false;
            sb_putc(&b, *s);
        }
    }
    return sb_detach(&b);
}

/* omp formatAge */
char *ws_format_age(int64_t age) {
    if (!age) return xstrdup("");
    int64_t mins = age / 60, hours = mins / 60, days = hours / 24, weeks = days / 7, months = days / 30, years = days / 365;
    if (age < 0) { /* Math.floor of negatives: never > 0 */
        return xstrdup("just now");
    }
    if (years > 0) return xasprintf("%lldy ago", (long long)years);
    if (months > 0) return xasprintf("%lldmo ago", (long long)months);
    if (weeks > 0) return xasprintf("%lldw ago", (long long)weeks);
    if (days > 0) return xasprintf("%lldd ago", (long long)days);
    if (hours > 0) return xasprintf("%lldh ago", (long long)hours);
    if (mins > 0) return xasprintf("%lldm ago", (long long)mins);
    return xstrdup("just now");
}

/* JS `new Date(s)` for ISO dates (date-only = UTC, date-time without zone = local); false when unparseable */
bool ws_parse_js_date(const char *s, int64_t *ms_out) {
    int Y, M, D, h = 0, m = 0, sec = 0, n = 0;
    if (sscanf(s, "%4d-%2d-%2d%n", &Y, &M, &D, &n) != 3 || n != 10) return false;
    const char *p = s + 10;
    bool date_only = *p == 0, utc = date_only;
    int off = 0;
    double frac = 0;
    if (!date_only) {
        if (*p != 'T' && *p != ' ') return false;
        int k = 0;
        if (sscanf(p + 1, "%2d:%2d%n", &h, &m, &k) != 2) return false;
        p += 1 + k;
        if (*p == ':') {
            if (sscanf(p + 1, "%2d%n", &sec, &k) != 1) return false;
            p += 1 + k;
            if (*p == '.') {
                char *e;
                frac = strtod(p, &e);
                p = e;
            }
        }
        if (*p == 'Z') utc = true, p++;
        else if (*p == '+' || *p == '-') {
            int oh, om;
            if (sscanf(p + 1, "%2d:%2d", &oh, &om) != 2) return false;
            off = (*p == '-' ? -1 : 1) * (oh * 60 + om);
            utc = true;
            p += 6;
        }
        if (*p) return false;
    }
    struct tm tm = {.tm_year = Y - 1900, .tm_mon = M - 1, .tm_mday = D, .tm_hour = h, .tm_min = m, .tm_sec = sec, .tm_isdst = -1};
    time_t t = utc ? timegm(&tm) : mktime(&tm);
    if (t == (time_t)-1 && !(Y == 1969 && M == 12 && D == 31)) return false;
    *ms_out = (int64_t)t * 1000 - (int64_t)off * 60000 + (int64_t)(frac * 1000);
    return true;
}

/* omp truncate(str, 240): UTF-16 length, `…` */
char *ws_truncate(const char *s, size_t max) {
    size_t units = 0, len = strlen(s);
    for (size_t i = 0; i < len;) {
        unsigned char c = (unsigned char)s[i];
        size_t k = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        units += k == 4 ? 2 : 1;
        i += k;
    }
    if (units <= max) return xstrdup(s);
    size_t keep = max - 1, i = 0;
    units = 0;
    while (i < len) {
        unsigned char c = (unsigned char)s[i];
        size_t k = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        size_t u = k == 4 ? 2 : 1;
        if (units + u > keep) break;
        units += u;
        i += k;
    }
    return xasprintf("%.*s\xe2\x80\xa6", (int)i, s);
}
