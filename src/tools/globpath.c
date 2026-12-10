/*
 * globpath.c - globSearchPath (packages/coding-agent/src/tools/details/glob.ts): the `path` a glob call searches.
 * Shared by the glob tool (tools/grep_glob.c) and its card (ui/tools/tc_search.c).
 */
#include "tools.h"
#include "core/fs.h"
#include <ctype.h>

/* globSearchPath (omp 1d9d5d1d46): the `path` a call searches. Models often pass the glob as `pattern` beside a
 * directory `path` or instead of it; each `;` entry of `pattern` is scoped under each `path` entry unless it is
 * absolute, `~` or a URL. Owned, or NULL without either. */
char *glob_search_path(const json_t *args) {
    const char *base = json_get_str(args, "path");
    const char *pattern = json_get_str(args, "pattern");
    if (!pattern) return base ? xstrdup(base) : NULL;
    strvec_t pats = {0}, bases = {0}, scoped = {0};
    strvec_t ps = str_split(pattern, ";");
    for (size_t i = 0; i < ps.n; i++) {
        char *t = str_trim(ps.v[i]);
        if (*t) strvec_push_own(&pats, t);
        else free(t);
    }
    strvec_free(&ps);
    if (!pats.n) { /* blank pattern: the path alone (omp 41a8470214) */
        strvec_free(&pats);
        return xstrdup(base ? base : "");
    }
    if (base) {
        strvec_t bs = str_split(base, ";");
        for (size_t i = 0; i < bs.n; i++) {
            char *t = str_trim(bs.v[i]);
            if (*t) strvec_push_own(&bases, t);
            else free(t);
        }
        strvec_free(&bs);
    }
    char *r;
    if (!bases.n) {
        r = strvec_join(&pats, ";");
    } else {
        for (size_t b = 0; b < bases.n; b++) {
            size_t bl = strlen(bases.v[b]);
            while (bl && (bases.v[b][bl - 1] == '/' || bases.v[b][bl - 1] == '\\')) bl--;
            for (size_t k = 0; k < pats.n; k++) {
                const char *pt = pats.v[k];
                const char *sep = strstr(pt, "://");
                bool url = sep && sep > pt && isalpha((unsigned char)pt[0]);
                for (const char *q = pt; url && q < sep; q++) url = isalnum((unsigned char)*q) || strchr("+.-", *q);
                bool standalone = path_is_absolute(pt) || pt[0] == '~' || url;
                char *e = standalone ? xstrdup(pt) : xasprintf("%.*s/%s", (int)bl, bases.v[b], pt);
                if (!strvec_contains(&scoped, e)) strvec_push_own(&scoped, e);
                else free(e);
            }
        }
        r = strvec_join(&scoped, ";");
    }
    strvec_free(&pats);
    strvec_free(&bases);
    strvec_free(&scoped);
    return r;
}
