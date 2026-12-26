/* cardtext.c - see cardtext.h */
#include "ui/cardtext.h"

#include "net/http.h"
#include "tools/outsink.h"
#include "tui/ansi.h"
#include "ui/tools/tc.h"

#include <ctype.h>
#include <regex.h>

char *card_flat(const char *s, int width) {
    sb_t f = SB_INIT; /* flattenLine */
    bool gap = false;
    for (const char *p = s; *p; p++) {
        if (isspace((unsigned char)*p)) {
            gap = f.len > 0;
            continue;
        }
        if (gap) sb_putc(&f, ' ');
        gap = false;
        sb_putc(&f, *p);
    }
    char *cut = tui_truncate_to_width(sb_cstr(&f), width, NULL), *r = tui_strip_ansi(cut); /* a cut resets styles */
    free(cut);
    sb_free(&f);
    return r;
}

char *card_line(const char *s, int width) {
    char *clean = out_sanitize(s ? s : "", s ? strlen(s) : 0, NULL), *t = tui_replace_tabs(clean), *sh = tc_shorten_embedded_paths(t);
    char *r = card_flat(sh, width);
    free(clean), free(t), free(sh);
    return r;
}

/* ---------- inline markdown ---------- */

/* a letter, digit or underscore ([\p{L}\p{N}_], punctuation blocks aside) */
static bool word_cp(uint32_t cp) {
    if (cp < 0x80) return isalnum((int)cp) || cp == '_';
    return cp >= 0xc0 && !(cp >= 0x2000 && cp <= 0x2bff) && !(cp >= 0x3000 && cp <= 0x3004) && !(cp >= 0x3007 && cp <= 0x3020) &&
           !(cp >= 0xff00 && cp <= 0xff0f) && !(cp >= 0x1f000 && cp <= 0x1ffff);
}

static bool word_after(const char *p) {
    uint32_t cp = 0;
    if (!*p) return false;
    utf8_decode(p, strlen(p), &cp);
    return word_cp(cp);
}

static bool word_before(const char *start, const char *p) {
    if (p == start) return false;
    do p--;
    while (p > start && ((unsigned char)*p & 0xc0) == 0x80);
    return word_after(p);
}

/* `D(.+?)D` -> its inside for the delimiters given, tried in order at every place; `whole`: not beside a word character */
static char *unwrap(char *text, const char *const *delims, size_t n, bool whole) {
    sb_t b = SB_INIT;
    for (const char *s = text; *s;) {
        const char *hit = NULL;
        size_t l = 0;
        for (size_t d = 0; d < n && !hit; d++) {
            l = strlen(delims[d]);
            if (strncmp(s, delims[d], l) != 0 || !s[l] || (whole && word_before(text, s))) continue;
            for (hit = strstr(s + l + 1, delims[d]); hit && whole && word_after(hit + l);) hit = strstr(hit + 1, delims[d]);
        }
        if (hit) {
            sb_appendn(&b, s + l, (size_t)(hit - s) - l);
            s = hit + l;
        } else sb_putc(&b, *s++);
    }
    free(text);
    return sb_detach(&b);
}

/* every match of `re` as its first group */
static char *group_only(char *text, const char *pattern) {
    regex_t re;
    if (regcomp(&re, pattern, REG_EXTENDED) != 0) return text;
    sb_t b = SB_INIT;
    const char *s = text;
    regmatch_t m[2];
    while (*s && regexec(&re, s, 2, m, 0) == 0) { /* no pattern here matches nothing */
        sb_appendn(&b, s, (size_t)m[0].rm_so);
        sb_appendn(&b, s + m[1].rm_so, (size_t)(m[1].rm_eo - m[1].rm_so));
        s += m[0].rm_eo;
    }
    sb_append(&b, s);
    regfree(&re);
    free(text);
    return sb_detach(&b);
}

char *card_strip_markdown(const char *text, bool keep_intraword) {
    static const char *const BOLD[] = {"**", "__"}, *const ITALIC[] = {"*", "_"}, *const STRIKE[] = {"~~"};
    char *out = xstrdup(text);
    /* images first, so that the links do not eat their target, then links, autolinks and code */
    if (strchr(out, '[')) {
        out = group_only(out, "!\\[([^]]*)\\]\\([^)]*\\)");
        out = group_only(out, "\\[([^]]*)\\]\\([^)]*\\)");
        out = group_only(out, "\\[([^]]*)\\]\\[[^]]*\\]");
    }
    if (strchr(out, '<')) out = group_only(out, "<([^> \t\n]+)>");
    if (strchr(out, '`')) out = group_only(out, "`([^`]+)`");
    if (keep_intraword) {
        out = unwrap(out, BOLD, 1, false);
        out = unwrap(out, BOLD + 1, 1, true);
        out = unwrap(out, ITALIC, 1, false);
        out = unwrap(out, ITALIC + 1, 1, true);
    } else {
        out = unwrap(out, BOLD, 2, false);
        out = unwrap(out, ITALIC, 2, false);
    }
    out = unwrap(out, STRIKE, 1, false);
    char *flat = card_flat(out, INT32_MAX);
    free(out);
    return flat;
}

/* ---------- the line that says something ---------- */

static size_t indent_of(const char *l) {
    size_t n = 0;
    while (n < 4 && isspace((unsigned char)l[n])) n++;
    return n;
}

static bool fence_line(const char *l) {
    size_t i = indent_of(l);
    return i <= 3 && (!strncmp(l + i, "```", 3) || !strncmp(l + i, "~~~", 3));
}

/* a thematic break: three or more of one mark, nothing else but blanks */
static bool rule_line(const char *l) {
    size_t i = indent_of(l), marks = 0;
    char mark = l[i];
    if (i > 3 || !mark || !strchr("-*_", mark)) return false;
    for (; l[i]; i++) {
        if (l[i] == mark) marks++;
        else if (!isspace((unsigned char)l[i])) return false;
    }
    return marks >= 3;
}

static bool heading_line(const char *l) {
    size_t i = indent_of(l), n = strspn(l + i, "#");
    return i <= 3 && n >= 1 && n <= 6 && isspace((unsigned char)l[i + n]);
}

/* `n` marker characters dropped when blanks or the end follow them */
static const char *drop_marker(const char *p, size_t n) {
    if (!n || (p[n] && !isspace((unsigned char)p[n]))) return p;
    for (p += n; isspace((unsigned char)*p);) p++;
    return p;
}

static char *plain_line(const char *raw) {
    if (fence_line(raw) || rule_line(raw)) return NULL;
    char *line = str_trim(raw);
    const char *p = line;
    while (*p == '>') p += 1 + (isspace((unsigned char)p[1]) != 0);
    size_t n = strspn(p, "#");
    if (n <= 6) p = drop_marker(p, n);
    n = strspn(p, "0123456789");
    if (n ? p[n] == '.' || p[n] == ')' : *p && strchr("-*+", *p) != NULL) p = drop_marker(p, n + 1);
    if (p[0] == '[' && p[1] && strchr(" xX", p[1]) && p[2] == ']') p = drop_marker(p, 3);
    char *plain = card_strip_markdown(p, true);
    free(line);
    if (*plain) {
        char *r = card_line(plain, CARD_CONTENT);
        free(plain);
        return r;
    }
    free(plain);
    return NULL;
}

static char *first_plain(const char *text, bool headings) {
    char *found = NULL;
    for (const char *p = text ? text : ""; !found;) {
        const char *nl = strchr(p, '\n');
        char *line = nl ? xstrndup(p, (size_t)(nl - p)) : xstrdup(p);
        if (headings || !heading_line(line)) found = plain_line(line);
        free(line);
        if (!nl) break;
        p = nl + 1;
    }
    return found;
}

char *card_plain_line(const char *text) {
    char *r = first_plain(text, true);
    return r ? r : xstrdup("");
}

char *card_plain_lines(const json_t *lines) {
    const json_t *l;
    json_arr_foreach(lines, i, l) {
        char *r = plain_line(json_sv(l) ? json_sv(l) : "");
        if (r) return r;
    }
    return xstrdup("");
}

char *card_report_line(const char *text) {
    char *r = first_plain(text, false);
    return r ? r : card_plain_line(text);
}

/* ---------- arguments ---------- */

char *card_tool_args(const char *text, const char *key) {
    static const char *const PATHS[] = {"path", "file_path", "command", "task", "prompt"};
    if (str_eq(key, "url") && str_starts(text, "file://")) {
        const char *path = strchr(text + 7, '/');
        char *decoded = path ? url_decode(path) : NULL;
        if (decoded) {
            char *r = tc_shorten_embedded_paths(decoded);
            free(decoded);
            return r;
        }
    }
    bool shorten = !key;
    for (size_t i = 0; i < ARRAY_LEN(PATHS); i++) shorten |= str_eq(key, PATHS[i]);
    return shorten ? tc_shorten_embedded_paths(text) : xstrdup(text);
}
