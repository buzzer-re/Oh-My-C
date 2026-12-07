/* atimports.c - `@path` import expansion (see atimports.h; port of omp discovery/at-imports.ts). */
#include "atimports.h"

#include "core/core.h"
#include "core/fs.h"

#define MAX_AT_IMPORT_DEPTH 5
#define MAX_AT_IMPORT_EXPANSIONS 256

typedef struct {
    const char *home;
    int remaining;
} expansion_t;

static char *expand(const char *content, const char *base_dir, const strvec_t *chain, expansion_t *x);

/* JS `\s`: the byte length of the whitespace character at s, 0 when s is not whitespace */
static size_t ws_len(const char *s) {
    unsigned char c = (unsigned char)*s;
    if (c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r') return 1;
    if (c < 0x80) return 0;
    uint32_t cp;
    int n = utf8_decode(s, strlen(s), &cp);
    if (n <= 0) return 0;
    bool ws = cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 || cp == 0x2029 || cp == 0x202F ||
              cp == 0x205F || cp == 0x3000 || cp == 0xFEFF;
    return ws ? (size_t)n : 0;
}

static bool first_char(char c) {
    return c == '.' || c == '/' || c == '~' || c == '_' || c == '-' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9');
}

/* isInsideInlineCode: backtick-run parity before `pos` */
static bool inside_inline_code(const char *line, size_t pos) {
    bool in = false;
    size_t i = 0, n = strlen(line);
    while (i < pos && i < n) {
        if (line[i] == '`') {
            while (i < n && line[i] == '`') i++;
            in = !in;
        } else
            i++;
    }
    return in;
}

static char *resolve_import(const char *import_path, const char *base_dir, const char *home) {
    if (!strcmp(import_path, "~")) return path_normalize(home);
    if (!strncmp(import_path, "~/", 2)) {
        char *j = path_join(home, import_path + 2);
        char *n = path_normalize(j);
        free(j);
        return n;
    }
    if (path_is_absolute(import_path)) return path_normalize(import_path);
    char *j = path_join(base_dir, import_path);
    char *n = path_normalize(j);
    free(j);
    return n;
}

/* resolveAndExpand: NULL leaves the token as written (budget spent, a cycle, an unreadable file) */
static char *resolve_and_expand(const char *import_path, const char *base_dir, const strvec_t *chain, expansion_t *x) {
    if (x->remaining <= 0) {
        LOGD("@-import: expansion budget exhausted");
        return NULL;
    }
    char *resolved = resolve_import(import_path, base_dir, x->home);
    if (strvec_contains(chain, resolved)) {
        LOGD("@-import: skipping cyclic include path=%s", resolved);
        free(resolved);
        return NULL;
    }
    char *content = fs_is_file(resolved) ? fs_read(resolved, NULL) : NULL;
    if (!content) {
        LOGD("@-import: file not found path=%s", resolved);
        free(resolved);
        return NULL;
    }
    x->remaining--;
    strvec_t next = {0};
    for (size_t i = 0; i < chain->n; i++) strvec_push(&next, chain->v[i]);
    strvec_push(&next, resolved);
    char *dir = path_dirname(resolved);
    char *out = expand(content, dir, &next, x);
    free(dir);
    strvec_free(&next);
    free(content);
    free(resolved);
    return out;
}

static void expand_line(sb_t *out, const char *line, const char *base_dir, const strvec_t *chain, expansion_t *x) {
    if (!strchr(line, '@')) {
        sb_append(out, line);
        return;
    }
    size_t n = strlen(line), cursor = 0, pos = 0;
    while (pos < n) {
        size_t at = pos;
        while (at < n && !(line[at] == '@' && (at == 0 || line[at - 1] == ' ' || line[at - 1] == '\t') && first_char(line[at + 1]))) at++;
        if (at >= n) break;
        /* the token: `\ ` pairs stay inside it, any other whitespace ends it */
        size_t end = at + 1;
        while (end < n) {
            if (line[end] == '\\' && line[end + 1] == ' ') end += 2;
            else if (ws_len(line + end)) break;
            else end++;
        }
        pos = end;
        if (inside_inline_code(line, at)) continue;
        size_t tend = end;
        while (tend > at + 1 && strchr(".,;:!?)]}\"'", line[tend - 1])) tend--;
        if (tend == at + 1) continue;
        char *tok = xstrndup(line + at + 1, tend - at - 1);
        char *import_path = str_replace(tok, "\\ ", " ");
        free(tok);
        char *exp = resolve_and_expand(import_path, base_dir, chain, x);
        free(import_path);
        sb_appendn(out, line + cursor, at - cursor);
        if (exp) sb_append(out, exp);
        else sb_appendn(out, line + at, tend - at);
        free(exp);
        cursor = tend;
    }
    sb_append(out, line + cursor);
}

/* the fence a line opens or closes: its character and run length, 0 when it is not one */
static size_t match_fence(const char *line, size_t len, char *ch) {
    size_t i = 0;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) i++;
    if (i >= len || (line[i] != '`' && line[i] != '~')) return 0;
    size_t k = 0;
    while (i + k < len && line[i + k] == line[i]) k++;
    if (k < 3) return 0;
    *ch = line[i];
    return k;
}

/* splitMarkdownSegments + expandTextSegment: fenced code blocks are copied, other lines expanded one by one */
static char *expand(const char *content, const char *base_dir, const strvec_t *chain, expansion_t *x) {
    if (chain->n - 1 >= MAX_AT_IMPORT_DEPTH) return xstrdup(content);
    sb_t out = SB_INIT;
    bool code = false;
    char fence_ch = 0;
    size_t fence_len = 0;
    const char *p = content;
    for (;;) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char ch = 0;
        size_t fl = match_fence(p, len, &ch);
        if (fl && !code) {
            code = true;
            fence_ch = ch;
            fence_len = fl;
            sb_appendn(&out, p, len);
        } else if (code) {
            sb_appendn(&out, p, len);
            if (fl && ch == fence_ch && fl >= fence_len) code = false;
        } else {
            char *line = xstrndup(p, len);
            expand_line(&out, line, base_dir, chain, x);
            free(line);
        }
        if (!nl) break;
        sb_putc(&out, '\n');
        p = nl + 1;
    }
    return sb_detach(&out);
}

char *at_imports_expand(const char *content, const char *file_path) {
    if (!content) return NULL;
    char *source = path_abs(file_path, NULL);
    expansion_t x = {.home = home_dir(), .remaining = MAX_AT_IMPORT_EXPANSIONS};
    strvec_t chain = {0};
    strvec_push(&chain, source);
    char *dir = path_dirname(source);
    char *out = expand(content, dir, &chain, &x);
    free(dir);
    strvec_free(&chain);
    free(source);
    return out;
}
