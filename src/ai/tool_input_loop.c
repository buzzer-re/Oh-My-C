/* tool_input_loop.c - see tool_input_loop.h */
#define _GNU_SOURCE /* memmem: glibc declares it only with _GNU_SOURCE (build-tools/check_apple.sh) */
#include "ai/tool_input_loop.h"

#define MIN_REPEATS 16
#define MIN_LINES 1024
#define MIN_CHARS (64 * 1024)

void tool_loop_init(tool_loop_t *d, const char *sep) {
    memset(d, 0, sizeof *d);
    snprintf(d->sep, sizeof d->sep, "%s", sep);
    d->sep_len = strlen(d->sep);
}

void tool_loop_free(tool_loop_t *d) {
    sb_free(&d->pending);
    for (size_t i = 0; i < d->nrecent; i++) free(d->recent[i]);
    memset(d, 0, sizeof *d);
}

static bool on_line(tool_loop_t *d, const char *line, size_t n, tool_loop_hit_t *hit) {
    bool found = false;
    for (int period = 1; period <= TOOL_LOOP_MAX_PERIOD; period++) {
        int i = period - 1;
        const char *back = d->nrecent >= (size_t)period ? d->recent[d->nrecent - (size_t)period] : NULL;
        if (!back || strlen(back) != n || memcmp(back, line, n)) {
            d->run_lines[i] = 0;
            d->run_chars[i] = 0;
            continue;
        }
        d->run_lines[i]++;
        d->run_chars[i] += (int64_t)(n + d->sep_len);
        /* the run's first block has no earlier copy to match, so it adds `period` lines */
        int64_t lines = d->run_lines[i] + period, repeats = lines / period;
        if (!found && repeats >= MIN_REPEATS && (lines >= MIN_LINES || d->run_chars[i] >= MIN_CHARS)) {
            hit->period = period;
            hit->repeats = (int)repeats;
            hit->lines = (int)lines;
            found = true;
        }
    }
    if (d->nrecent == TOOL_LOOP_MAX_PERIOD) {
        free(d->recent[0]);
        memmove(d->recent, d->recent + 1, (TOOL_LOOP_MAX_PERIOD - 1) * sizeof *d->recent);
        d->nrecent--;
    }
    d->recent[d->nrecent++] = xstrndup(line, n);
    return found;
}

bool tool_loop_push(tool_loop_t *d, const char *delta, size_t n, tool_loop_hit_t *hit) {
    if (!n) return false;
    /* only the new text, plus a separator split across deltas, can hold a new line end */
    size_t from = d->pending.len + 1 > d->sep_len ? d->pending.len + 1 - d->sep_len : 0;
    sb_appendn(&d->pending, delta, n);
    const char *p = sb_cstr(&d->pending);
    size_t len = d->pending.len, start = 0;
    bool found = false;
    for (const char *e = memmem(p + from, len - from, d->sep, d->sep_len); e && !found;
         e = start < len ? memmem(p + start, len - start, d->sep, d->sep_len) : NULL) {
        size_t end = (size_t)(e - p);
        found = on_line(d, p + start, end - start, hit);
        start = end + d->sep_len;
    }
    if (start > 0) {
        memmove(d->pending.s, d->pending.s + start, len - start);
        d->pending.len = len - start;
        d->pending.s[d->pending.len] = 0;
    }
    return found;
}
