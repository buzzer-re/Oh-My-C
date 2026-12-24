/* diff.c - diffs as styled rows (port of omp packages/tui/src/text/diff.ts). */
#include "tui/diff.h"

#include <ctype.h>

#include "tui/ansi.h"
#include "tui/lang.h"
#include "tui/markdown.h"
#include "tui/theme.h"

typedef struct {
    char prefix; /* '+', '-', ' ' */
    char *num;   /* may be "" */
    char *content;
} dline_t;

static bool parse_diff_line(const char *line, dline_t *d) {
    if (!line[0] || !strchr("+- ", line[0])) return false;
    const char *p = line + 1;
    const char *q = p;
    while (*q == ' ') q++;
    const char *digits = q;
    while (isdigit((unsigned char)*q)) q++;
    if (q > digits && *q == '|') {
        d->prefix = line[0];
        d->num = xstrndup(p, (size_t)(q - p));
        d->content = xstrdup(q + 1);
        return true;
    }
    /* legacy: "+123 content" or "+content" */
    q = p;
    while (*q == ' ') q++;
    digits = q;
    while (isdigit((unsigned char)*q)) q++;
    d->prefix = line[0];
    if (q > digits && *q == ' ') {
        d->num = xstrndup(p, (size_t)(q - p));
        d->content = xstrdup(q + 1);
    } else {
        d->num = xstrdup("");
        d->content = xstrdup(p);
    }
    return true;
}

static char *visualize_indent(const char *text) {
    size_t n = strspn(text, " \t");
    if (n == 0) return tui_replace_tabs(text);
    sb_t b = SB_INIT;
    for (size_t i = 0; i < n; i++) {
        if (text[i] == '\t') sb_append(&b, "\x1b[2m \xe2\x86\x92 \x1b[22m");
        else sb_append(&b, "\x1b[2m\xc2\xb7\x1b[22m");
    }
    char *rest = tui_replace_tabs(text + n);
    sb_append(&b, rest);
    free(rest);
    return sb_detach(&b);
}

/* word tokens: runs of word chars, runs of whitespace, single punctuation and unspaced-script characters */
static void tokenize(const char *s, strvec_t *out) {
    const char *p = s;
    while (*p) {
        const char *q = p;
        unsigned char c = (unsigned char)*p;
        uint32_t cp;
        size_t cl = c >= 0x80 ? (size_t)utf8_decode(p, strlen(p), &cp) : 1;
        if (!cl) cl = 1;
        if (isspace(c)) {
            while (*q && isspace((unsigned char)*q)) q++;
        } else if (isalnum(c) || c == '_' || (c >= 0x80 && tui_cp_word(cp))) {
            while (*q) {
                unsigned char d = (unsigned char)*q;
                if (d < 0x80) {
                    if (!(isalnum(d) || d == '_')) break;
                    q++;
                    continue;
                }
                uint32_t dc;
                size_t dl = (size_t)utf8_decode(q, strlen(q), &dc);
                if (!dl || !tui_cp_word(dc)) break;
                q += dl;
            }
        } else q += cl;
        strvec_push_own(out, xstrndup(p, (size_t)(q - p)));
        p = q;
    }
}

/* diffWords treats whitespace as equal for matching: two tokens match when equal or both whitespace */
static bool tok_eq(const char *a, const char *b) {
    if (!strcmp(a, b)) return true;
    return isspace((unsigned char)a[0]) && isspace((unsigned char)b[0]);
}

/* withinWordBudget (omp 6d1f6ddfa6, 7f42c36046): an estimate of the changed tokens outside the identical ends; ASCII
 * word runs count once, other non-space code points one each. Past 128 the replacement is left unmarked. */
#define WORD_EDIT_BUDGET 128
static bool within_word_budget(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la + lb <= WORD_EDIT_BUDGET) return true;
    size_t end = MIN(la, lb), start = 0, suffix = 0;
    while (start < end && a[start] == b[start]) start++;
    while (suffix < end - start && a[la - 1 - suffix] == b[lb - 1 - suffix]) suffix++;
    if (la + lb - 2 * (start + suffix) <= WORD_EDIT_BUDGET) return true;
    int left = WORD_EDIT_BUDGET;
    const char *sides[2] = {a, b};
    size_t lens[2] = {la, lb};
    for (int s = 0; s < 2; s++) {
        const char *p = sides[s] + start, *e = sides[s] + lens[s] - suffix;
        while (p < e) {
            unsigned char c = (unsigned char)*p;
            if (isalnum(c) || c == '_') {
                while (p < e && (isalnum((unsigned char)*p) || *p == '_')) p++;
            } else if (isspace(c)) {
                p++;
                continue;
            } else {
                uint32_t cp;
                int k = utf8_decode(p, (size_t)(e - p), &cp);
                p += k > 0 ? k : 1;
            }
            if (--left < 0) return false;
        }
    }
    return true;
}

/* changedWordRuns via token LCS: inverse on changed tokens (each side's first change keeps its leading whitespace
 * plain). Each side keeps its exact text; whitespace never counts as a change (diffWords). Identical sides and
 * replacements past the word budget stay unmarked. */
static void intra_line(const char *old_s, const char *new_s, char **rem, char **add) {
    if (!strcmp(old_s, new_s) || !within_word_budget(old_s, new_s)) {
        *rem = xstrdup(old_s);
        *add = xstrdup(new_s);
        return;
    }
    strvec_t a = {0}, b = {0};
    tokenize(old_s, &a);
    tokenize(new_s, &b);
    /* identical ends stay out of the LCS table */
    size_t pre = 0;
    while (pre < a.n && pre < b.n && tok_eq(a.v[pre], b.v[pre])) pre++;
    size_t suf = 0;
    while (suf < a.n - pre && suf < b.n - pre && tok_eq(a.v[a.n - 1 - suf], b.v[b.n - 1 - suf])) suf++;
    size_t n = a.n - pre - suf, m = b.n - pre - suf;
    if (n * m > 250000) {
        *rem = xstrdup(old_s);
        *add = xstrdup(new_s);
        strvec_free(&a);
        strvec_free(&b);
        return;
    }
    char **av = a.v + pre, **bv = b.v + pre;
    int *L = xcalloc((n + 1) * (m + 1), sizeof(int));
#define LL(i, j) L[(i) * (m + 1) + (j)]
    for (size_t i = n; i-- > 0;)
        for (size_t j = m; j-- > 0;)
            LL(i, j) = tok_eq(av[i], bv[j]) ? LL(i + 1, j + 1) + 1 : MAX(LL(i + 1, j), LL(i, j + 1));
    sb_t rb = SB_INIT, ab = SB_INIT;
    for (size_t k = 0; k < pre; k++) {
        sb_append(&rb, a.v[k]);
        sb_append(&ab, b.v[k]);
    }
    bool first_r = true, first_a = true;
    size_t i = 0, j = 0;
    /* group consecutive removed/added tokens into parts like jsdiff */
    sb_t pr = SB_INIT, pa = SB_INIT;
#define FLUSH_PARTS()                                                         \
    do {                                                                      \
        if (pr.len) {                                                         \
            const char *v = sb_cstr(&pr);                                     \
            if (first_r) {                                                    \
                size_t ws = strspn(v, " \t");                                 \
                sb_appendn(&rb, v, ws);                                       \
                v += ws;                                                      \
                first_r = false;                                              \
            }                                                                 \
            if (*v) {                                                         \
                char *iv = tui_inverse(v);                                    \
                sb_append(&rb, iv);                                           \
                free(iv);                                                     \
            }                                                                 \
            sb_clear(&pr);                                                    \
        }                                                                     \
        if (pa.len) {                                                         \
            const char *v = sb_cstr(&pa);                                     \
            if (first_a) {                                                    \
                size_t ws = strspn(v, " \t");                                 \
                sb_appendn(&ab, v, ws);                                       \
                v += ws;                                                      \
                first_a = false;                                              \
            }                                                                 \
            if (*v) {                                                         \
                char *iv = tui_inverse(v);                                    \
                sb_append(&ab, iv);                                           \
                free(iv);                                                     \
            }                                                                 \
            sb_clear(&pa);                                                    \
        }                                                                     \
    } while (0)
    while (i < n || j < m) {
        if (i < n && j < m && tok_eq(av[i], bv[j])) {
            FLUSH_PARTS();
            sb_append(&rb, av[i]);
            sb_append(&ab, bv[j]);
            i++;
            j++;
        } else if (j < m && (i == n || LL(i, j + 1) >= LL(i + 1, j))) {
            sb_append(&pa, bv[j++]);
        } else {
            sb_append(&pr, av[i++]);
        }
    }
    FLUSH_PARTS();
#undef FLUSH_PARTS
#undef LL
    for (size_t k = a.n - suf; k < a.n; k++) sb_append(&rb, a.v[k]);
    for (size_t k = b.n - suf; k < b.n; k++) sb_append(&ab, b.v[k]);
    free(L);
    sb_free(&pr);
    sb_free(&pa);
    *rem = sb_detach(&rb);
    *add = sb_detach(&ab);
    strvec_free(&a);
    strvec_free(&b);
}

static char *code_frame(char marker, const char *num, const char *content, int lnw) {
    char *mt = marker == ' ' ? xstrdup("") : xasprintf("%c", marker);
    char *nt = str_trim(num);
    char *g = *mt && *nt ? xasprintf("%s%s", mt, nt) : *nt ? xstrdup(nt) : xstrdup(mt);
    char *r = xasprintf("%*s\xe2\x94\x82%s", lnw + 1, g, content);
    free(g);
    free(nt);
    free(mt);
    return r;
}

void tui_diff_rows(const char *diff, const char *path, const char *lang, strvec_t *out) {
    strvec_t lines = str_split_lines(diff ? diff : "", diff ? strlen(diff) : 0);
    int lnw = 3; /* at least, so a streaming diff keeps its gutter as it passes line 100 */
    VEC(dline_t) pl = {0};
    VEC(bool) okv = {0};
    for (size_t i = 0; i < lines.n; i++) {
        dline_t d = {0};
        bool ok = parse_diff_line(lines.v[i], &d);
        if (ok) {
            char *t = str_trim(d.num);
            lnw = MAX(lnw, (int)strlen(t));
            free(t);
        }
        vec_push(&pl, d);
        vec_push(&okv, ok);
    }
    /* context highlighting by language */
    if (!lang && path) lang = tui_lang_from_path(path);
    char **ctx_hl = xcalloc(lines.n + 1, sizeof(char *));
    if (lang && strcmp(lang, "text")) {
        size_t i = 0;
        while (i < lines.n) {
            if (!okv.v[i] || pl.v[i].prefix != ' ' || !strcmp(pl.v[i].content, "...") || !strcmp(pl.v[i].content, "\xe2\x80\xa6")) {
                i++;
                continue;
            }
            size_t j = i;
            sb_t run = SB_INIT;
            while (j < lines.n && okv.v[j] && pl.v[j].prefix == ' ' && strcmp(pl.v[j].content, "...") &&
                   strcmp(pl.v[j].content, "\xe2\x80\xa6")) {
                if (j > i) sb_putc(&run, '\n');
                sb_append(&run, pl.v[j].content);
                j++;
            }
            if (strcmp(lang, "diff") && tui_highlight_supported(lang)) {
                strvec_t hl = {0};
                tui_highlight_code(sb_cstr(&run), lang, NULL, &hl);
                for (size_t k = i; k < j && k - i < hl.n; k++) ctx_hl[k] = xstrdup(hl.v[k - i]);
                strvec_free(&hl);
            }
            sb_free(&run);
            i = j;
        }
    }
    char prev[32] = "";
    size_t i = 0;
    while (i < lines.n) {
        if (!okv.v[i]) {
            prev[0] = 0;
            char *t = str_trim(lines.v[i]);
            bool gap = !*t || !strcmp(t, "...") || !strcmp(t, "\xe2\x80\xa6");
            char *rt = tui_replace_tabs(lines.v[i]);
            strvec_push_own(out, tui_fgs(NULL, TUI_TC_TOOL_DIFF_CONTEXT, gap ? "\xe2\x80\xa6" : rt));
            free(rt);
            free(t);
            i++;
            continue;
        }
        dline_t *d = &pl.v[i];
        if (d->prefix == '-') {
            size_t rs = i;
            while (i < lines.n && okv.v[i] && pl.v[i].prefix == '-') i++;
            size_t re = i, as = i;
            while (i < lines.n && okv.v[i] && pl.v[i].prefix == '+') i++;
            size_t ae = i;
            if (re - rs == 1 && ae - as == 1) {
                /* runs on each side's own text, tabs included, so the indent shows as written (omp 7f42c36046) */
                const char *ro = pl.v[rs].content, *ao = pl.v[as].content;
                char *rl, *al;
                intra_line(ro, ao, &rl, &al);
                char *rv = visualize_indent(rl), *av = visualize_indent(al);
                char *l1 = NULL, *l2 = NULL;
                /* line-number dedup (single-line replacement repeats N) */
                {
                    char *tn = str_trim(pl.v[rs].num);
                    if (!*tn) {
                        prev[0] = 0;
                        l1 = xasprintf("-%s", rv);
                    } else {
                        const char *dn = !strcmp(tn, prev) ? "" : tn;
                        l1 = code_frame('-', dn, rv, lnw);
                        snprintf(prev, sizeof prev, "%s", tn);
                    }
                    free(tn);
                    tn = str_trim(pl.v[as].num);
                    if (!*tn) {
                        prev[0] = 0;
                        l2 = xasprintf("+%s", av);
                    } else {
                        const char *dn = !strcmp(tn, prev) ? "" : tn;
                        l2 = code_frame('+', dn, av, lnw);
                        snprintf(prev, sizeof prev, "%s", tn);
                    }
                    free(tn);
                }
                strvec_push_own(out, tui_fgs(NULL, TUI_TC_TOOL_DIFF_REMOVED, l1));
                strvec_push_own(out, tui_fgs(NULL, TUI_TC_TOOL_DIFF_ADDED, l2));
                free(l1);
                free(l2);
                free(rv);
                free(av);
                free(rl);
                free(al);
            } else {
                for (size_t k = rs; k < ae; k++) {
                    char *v = visualize_indent(pl.v[k].content);
                    char *tn = str_trim(pl.v[k].num);
                    char *l;
                    if (!*tn) {
                        prev[0] = 0;
                        l = xasprintf("%c%s", pl.v[k].prefix, v);
                    } else {
                        l = code_frame(pl.v[k].prefix, !strcmp(tn, prev) ? "" : tn, v, lnw);
                        snprintf(prev, sizeof prev, "%s", tn);
                    }
                    strvec_push_own(out, tui_fgs(NULL, pl.v[k].prefix == '-' ? TUI_TC_TOOL_DIFF_REMOVED : TUI_TC_TOOL_DIFF_ADDED, l));
                    free(l);
                    free(tn);
                    free(v);
                }
            }
            continue;
        }
        char *v = d->prefix == ' ' && ctx_hl[i] ? tui_replace_tabs(ctx_hl[i]) : visualize_indent(d->content);
        char *tn = str_trim(d->num);
        char *l;
        if (!*tn) {
            prev[0] = 0;
            l = xasprintf("%c%s", d->prefix, v);
        } else {
            l = code_frame(d->prefix, !strcmp(tn, prev) ? "" : tn, v, lnw);
            snprintf(prev, sizeof prev, "%s", tn);
        }
        strvec_push_own(out, tui_fgs(NULL, d->prefix == '+' ? TUI_TC_TOOL_DIFF_ADDED : TUI_TC_TOOL_DIFF_CONTEXT, l));
        free(l);
        free(tn);
        free(v);
        i++;
    }
    for (size_t k = 0; k < pl.n; k++) {
        free(pl.v[k].num);
        free(pl.v[k].content);
        free(ctx_hl[k]);
    }
    free(ctx_hl);
    vec_free(&pl);
    vec_free(&okv);
    strvec_free(&lines);
}

void tui_diff_wrap_row(const char *line, int width, strvec_t *out) {
    if (!*line) {
        strvec_push(out, "");
        return;
    }
    /* leading SGR */
    const char *p = line;
    while (p[0] == 0x1b && p[1] == '[') {
        const char *m = p + 2;
        while (*m && (isdigit((unsigned char)*m) || *m == ';')) m++;
        if (*m != 'm') break;
        p = m + 1;
    }
    char *start = xstrndup(line, (size_t)(p - line));
    char *body = xstrdup(p);
    size_t bl = strlen(body);
    if (bl >= 5 && !strcmp(body + bl - 5, "\x1b[39m")) body[bl - 5] = 0;
    /* gutter: spaces, optional +/-, spaces, digits, then │ */
    const char *q = body;
    while (*q == ' ') q++;
    if (*q == '+' || *q == '-') q++;
    while (*q == ' ') q++;
    while (isdigit((unsigned char)*q)) q++;
    if (q == body || !str_starts(q, "\xe2\x94\x82")) {
        tui_wrap_text_with_ansi(line, MAX(1, width), out);
        free(start);
        free(body);
        return;
    }
    char *prefix = xstrndup(body, (size_t)(q - body) + 3);
    int pw = tui_visible_width(prefix);
    strvec_t wl = {0};
    tui_wrap_text_with_ansi(q + 3, MAX(1, width - pw), &wl);
    for (size_t i = 0; i < wl.n; i++) {
        if (i == 0) strvec_push_own(out, xasprintf("%s%s%s\x1b[27m\x1b[39m", start, prefix, wl.v[i]));
        else {
            sb_t b = SB_INIT;
            sb_append(&b, start);
            tui_sb_spaces(&b, MAX(0, pw - 1));
            sb_append(&b, "\xe2\x94\x82");
            sb_append(&b, wl.v[i]);
            sb_append(&b, "\x1b[27m\x1b[39m");
            strvec_push_own(out, sb_detach(&b));
        }
    }
    strvec_free(&wl);
    free(prefix);
    free(start);
    free(body);
}

/* ---------- hunks (the TSP `diff` kind) ---------- */

static bool gap_row(const char *line) {
    char *t = str_trim(line);
    bool gap = !*t || !strcmp(t, "...") || !strcmp(t, "\xe2\x80\xa6");
    free(t);
    return gap;
}

typedef struct {
    int64_t old_start, new_start;
    json_t *lines;
    bool changed;
} hunk_t;

static json_t *hunk_json(int64_t old_start, int64_t new_start, json_t *lines) {
    json_t *h = json_obj();
    json_set_int(h, "oldStart", old_start);
    json_set_int(h, "newStart", new_start);
    json_set(h, "lines", lines);
    return h;
}

/* runs without a change (far anchor lines) are dropped */
static void hunk_close(hunk_t *h, json_t *out) {
    if (h->changed) json_push(out, hunk_json(h->old_start, h->new_start, h->lines));
    else json_free(h->lines);
    h->lines = json_arr();
    h->changed = false;
}

json_t *tui_diff_parse_compact(const char *text) {
    json_t *out = json_arr();
    hunk_t h = {1, 1, json_arr(), false};
    int64_t next_old = 1, next_new = 1;
    strvec_t lines = str_split_lines(text, strlen(text));
    for (size_t i = 0; i < lines.n; i++) {
        dline_t d = {0};
        bool ok = parse_diff_line(lines.v[i], &d);
        if (!ok || (d.prefix == ' ' && (!strcmp(d.content, "...") || !strcmp(d.content, "\xe2\x80\xa6")))) {
            if (gap_row(lines.v[i])) hunk_close(&h, out);
        } else {
            char *end;
            int64_t number = strtoll(d.num, &end, 10), expected = d.prefix == '+' ? next_new : next_old;
            if (end != d.num && number != expected) {
                hunk_close(&h, out);
                next_old += number - expected;
                next_new += number - expected;
            }
            if (json_len(h.lines) == 0) {
                h.old_start = next_old;
                h.new_start = next_new;
            }
            if (d.prefix != '+') next_old++;
            if (d.prefix != '-') next_new++;
            h.changed |= d.prefix != ' ';
            json_push(h.lines, json_str_own(xasprintf("%c%s", d.prefix, d.content)));
        }
        free(d.num);
        free(d.content);
    }
    hunk_close(&h, out);
    json_free(h.lines);
    strvec_free(&lines);
    return out;
}

/* `@@ -a[,b] +c[,d] @@` */
static bool hunk_header(const char *s, int64_t *old_start, int64_t *new_start) {
    long long o, n;
    int used = 0;
    if (sscanf(s, "@@ -%lld%n", &o, &used) != 1) return false;
    s += used;
    if (*s == ',') s += 1 + strspn(s + 1, "0123456789");
    used = 0;
    if (sscanf(s, " +%lld%n", &n, &used) != 1 || !used) return false;
    s += used;
    if (*s == ',') s += 1 + strspn(s + 1, "0123456789");
    if (!str_starts(s, " @@")) return false;
    *old_start = o;
    *new_start = n;
    return true;
}

json_t *tui_diff_parse_unified(const char *text) {
    json_t *out = json_arr(), *cur = NULL;
    strvec_t lines = str_split(text, "\n");
    for (size_t i = 0; i < lines.n; i++) {
        const char *l = lines.v[i];
        int64_t o, n;
        if (hunk_header(l, &o, &n)) {
            cur = json_arr();
            json_push(out, hunk_json(o, n, cur));
        } else if (cur && *l != '\\') {
            if (*l == '+' || *l == '-' || *l == ' ') json_push_str(cur, l);
            else if (!*l) json_push_str(cur, " ");
            else cur = NULL;
        }
    }
    strvec_free(&lines);
    return out;
}

json_t *tui_diff_parse(const char *text) {
    for (const char *p = text; p; p = strchr(p, '\n')) {
        if (*p == '\n') p++;
        if (str_starts(p, "@@ -") && isdigit((unsigned char)p[4])) return tui_diff_parse_unified(text);
    }
    return tui_diff_parse_compact(text);
}

char *tui_diff_compact(const json_t *hunks) {
    sb_t out = SB_INIT;
    json_t *h, *l;
    json_arr_foreach(hunks, i, h) {
        if (i > 0) sb_append(&out, "\n\xe2\x80\xa6");
        int64_t o = json_get_int(h, "oldStart", 1), n = json_get_int(h, "newStart", 1);
        json_arr_foreach(json_get(h, "lines"), k, l) {
            const char *s = json_is_str(l) && *json_sv(l) ? json_sv(l) : " ";
            char m = *s == '+' || *s == '-' ? *s : ' ';
            sb_appendf(&out, "%s%c%lld|%s", out.len ? "\n" : "", m, (long long)(m == '+' ? n : o), s + 1);
            if (m != '+') o++;
            if (m != '-') n++;
        }
    }
    return sb_detach(&out);
}
