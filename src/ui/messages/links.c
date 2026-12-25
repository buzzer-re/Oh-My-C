/* links.c - prose links handed to a Tern terminal resolved (port of ui/transcript/messages/links.ts and the local half of
 * internal-urls/hyperlink-targets.ts): it renders the Markdown source itself and would resolve `./a.ts` against its own idea
 * of the working directory. Only links to a file or directory that is there change; the rest stays byte for byte. */
#include "ui/messages/messages.h"

#include <ctype.h>
#include <sys/stat.h>

/* `src/foo.ts:42[:7]`: the length of the path before the position, else that of the whole text */
static size_t without_position(const char *s, size_t n) {
    size_t end = n;
    for (int part = 0; part < 2; part++) {
        size_t i = end;
        while (i > 0 && isdigit((unsigned char)s[i - 1])) i--;
        if (i == end || i < 2 || s[i - 1] != ':') break;
        end = i - 1;
    }
    return end;
}

static char *percent_decode(const char *s, size_t n) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        if (s[i] == '%' && i + 2 < n && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2]) && sscanf(s + i + 1, "%2x", &v) == 1) {
            sb_putc(&b, (char)v);
            i += 2;
        } else {
            sb_putc(&b, s[i]);
        }
    }
    return sb_detach(&b);
}

/* the file URL of a destination that names something local (owned), NULL to leave it as written */
static char *resolve(const char *dest, size_t n, const char *cwd) {
    if (!n || *dest == '#' || *dest == '?' || (n > 1 && dest[0] == '/' && dest[1] == '/')) return NULL;
    size_t scheme = 0;
    while (scheme < n && (isalnum((unsigned char)dest[scheme]) || strchr("+.-", dest[scheme]))) scheme++;
    size_t path_n = without_position(dest, n), cut = 0;
    if (path_n == n && scheme > 1 && scheme < n && dest[scheme] == ':') return NULL; /* a URL (one letter: a Windows drive) */
    while (cut < path_n && dest[cut] != '?' && dest[cut] != '#') cut++;
    char *plain = percent_decode(dest, cut), *full = path_abs(plain, cwd), *url = NULL;
    struct stat st;
    if (stat(full, &st) == 0 && (S_ISREG(st.st_mode) || (path_n == n && S_ISDIR(st.st_mode)))) {
        char *base = msg_file_url(full);
        url = xasprintf("%s%.*s", base, path_n == n ? (int)(n - cut) : 0, dest + cut);
        free(base);
    }
    free(full);
    free(plain);
    return url;
}

char *msg_resolve_links(char *text, const char *cwd) {
    if (!cwd || !strstr(text, "](")) return text;
    sb_t b = SB_INIT;
    const char *kept = text; /* copied up to here */
    bool line_start = true;
    for (const char *p = text; *p;) {
        if (line_start) { /* a fence runs to its closing line */
            const char *f = p + strspn(p, " ");
            size_t run = strspn(f, *f == '~' ? "~" : "`");
            if (run >= 3 && f - p <= 3) {
                char mark = *f;
                const char *line = strchr(f, '\n');
                while (line) {
                    const char *c = line + 1 + strspn(line + 1, " ");
                    size_t close = 0;
                    while (c[close] == mark) close++;
                    line = strchr(line + 1, '\n');
                    if (close >= run) break;
                }
                if (!line) break;
                p = line + 1;
                continue;
            }
        }
        line_start = *p == '\n';
        if (*p == '\\' && p[1]) {
            p += 2;
        } else if (*p == '`') { /* a code span runs to a run of as many backticks */
            size_t run = strspn(p, "`");
            const char *q = p + run;
            while (*q) {
                size_t r = strspn(q, "`");
                if (r == run) break;
                q += r ? r : 1;
            }
            p = *q ? q + run : p + run;
        } else if (*p == ']' && p[1] == '(') {
            const char *d = p + 2 + strspn(p + 2, " \t"), *end;
            bool angle = *d == '<';
            if (angle) d++;
            end = d + strcspn(d, angle ? ">\n" : " \t\n)");
            /* an image's source stays: its `!` stands before the label's bracket */
            const char *open = p;
            for (int depth = 0; open > text; open--) {
                if (*open == ']') depth++;
                else if (*open == '[' && --depth == 0) break;
            }
            char *url = open > text && open[-1] == '!' ? NULL : resolve(d, (size_t)(end - d), cwd);
            if (url) {
                sb_appendn(&b, kept, (size_t)(d - kept));
                sb_append(&b, url);
                kept = end;
                free(url);
            }
            p = end;
        } else {
            p++;
        }
    }
    if (kept == text) {
        sb_free(&b);
        return text;
    }
    sb_append(&b, kept);
    free(text);
    return sb_detach(&b);
}
