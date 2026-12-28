/* golden.h - compares rows the UI drew with a `tmux capture-pane -e` capture of omp (tests/tui/golden). tmux re-encodes SGR, so both
 * sides are reduced to cells: every visible character tagged with its effective attributes and colors. */
#ifndef OMC_TESTS_GOLDEN_H
#define OMC_TESTS_GOLDEN_H

#include "core/fs.h"
#include "tui/ansi.h"

/* one line of cells; `st` carries over between lines (tmux capture) or starts fresh (TUI lines) */
static char *golden_cells(const char *line, tui_sgr_t *st) {
    char key[160] = "", cur[160] = "";
    size_t n = strlen(line), last_visible = 0;
    sb_t b = SB_INIT;
    for (size_t i = 0; i < n;) {
        if (line[i] == 0x1b) {
            size_t l = tui_esc_len(line + i, n - i);
            if (!l) l = 1;
            tui_sgr_feed(st, line + i, l);
            i += l;
            continue;
        }
        uint32_t cp;
        int k = utf8_decode(line + i, n - i, &cp);
        snprintf(key, sizeof key, "%s%s%s%s%s%s|%s|%s", st->bold ? "b" : "", st->dim ? "d" : "", st->italic ? "i" : "",
                 st->underline ? "u" : "", st->strike ? "s" : "", st->inverse ? "r" : "", st->fg, st->bg);
        if (strcmp(key, cur)) {
            sb_appendf(&b, "{%s}", key);
            snprintf(cur, sizeof cur, "%s", key);
        }
        sb_appendn(&b, line + i, (size_t)k);
        if (cp != ' ') last_visible = b.len;
        i += (size_t)k;
    }
    char *out = xstrndup(b.s ? b.s : "", last_visible); /* tmux drops trailing blank cells */
    sb_free(&b);
    return out;
}

/* how many rows differ from the capture `path`, the first three told; -1: it cannot be read */
static int golden_diff(const char *path, const strvec_t *got) {
    char *want = fs_read(path, NULL);
    if (!want) {
        fprintf(stderr, "golden %s: unreadable\n", path);
        return -1;
    }
    strvec_t wl = str_split_lines(want, strlen(want));
    while (wl.n && !wl.v[wl.n - 1][0]) free(vec_pop(&wl));
    tui_sgr_t ws = {0}, gs = {0};
    tui_sgr_reset(&ws);
    int bad = 0;
    for (size_t i = 0; i < MAX(wl.n, got->n); i++) {
        char *a = i < wl.n ? golden_cells(wl.v[i], &ws) : xstrdup("<missing>");
        tui_sgr_reset(&gs);
        char *b = i < got->n ? golden_cells(got->v[i], &gs) : xstrdup("<missing>");
        if (strcmp(a, b) && bad++ < 3) fprintf(stderr, "golden %s line %zu:\n  want %s\n  got  %s\n", path, i + 1, a, b);
        free(a);
        free(b);
    }
    strvec_free(&wl);
    free(want);
    return bad;
}

#endif
