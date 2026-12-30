/* thinking.c - what of a reply's text and thinking shows (port of session/transcript/thinking-display.ts), how long each
 * thought ran and how fast it streams (thinking-speed.ts). */
#include "ui/messages/messages.h"

#include "config/settings.h"

#include <ctype.h>

/* thinking-display.ts canonicalizeMessage: empty when only dots/ellipses/whitespace */
bool msg_visible(const char *s) {
    if (!s) return false;
    for (const char *p = s; *p;) {
        if (*p == '.' || *p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
            p++;
            continue;
        }
        if (!strncmp(p, "\xe2\x80\xa6", 3)) {
            p += 3;
            continue;
        }
        return true;
    }
    return false;
}

char *msg_trim(const char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) n--;
    return xstrndup(s, n);
}

/* formatThinkingForDisplay: drops empty "<!-- -->" sentinel lines outside fences; prose-only mode folds a
 * fenced code block into an ellipsis on the last prose line */
static char *format_thinking(const char *text, bool prose_only) {
    strvec_t lines = str_split_lines(text, strlen(text));
    sb_t out = SB_INIT;
    bool has_comment = strstr(text, "<!--") != NULL;
    bool in_fence = false;
    char fch = 0;
    size_t flen = 0;
    size_t emitted = 0;
    ssize_t tail = -1; /* byte offset of the last non-blank output line */
    for (size_t i = 0; i < lines.n; i++) {
        const char *line = lines.v[i];
        const char *t = line;
        while (*t == ' ' || *t == '\t') t++;
        size_t ind = (size_t)(t - line);
        size_t run = 0;
        char c = *t;
        if (c == '`' || c == '~')
            while (t[run] == c) run++;
        if (in_fence) {
            const char *rest = t + run;
            while (*rest == ' ' || *rest == '\t') rest++;
            if (run >= flen && c == fch && ind <= 3 && !*rest) in_fence = false;
            if (!prose_only) {
                if (emitted++) sb_putc(&out, '\n');
                if (*t) tail = (ssize_t)out.len;
                sb_append(&out, line);
            }
            continue;
        }
        if (has_comment) {
            char *tr = msg_trim(line);
            bool noise = false;
            if (!strncmp(tr, "<!--", 4)) {
                const char *p = tr + 4;
                while (*p && isspace((unsigned char)*p)) p++;
                noise = !strcmp(p, "-->") || (!*p && i + 1 == lines.n);
            }
            free(tr);
            if (noise) continue;
        }
        if (run >= 3 && ind <= 3 && !(c == '`' && strchr(t + run, '`'))) {
            in_fence = true;
            fch = c;
            flen = run;
            if (prose_only) {
                if (tail < 0) {
                    if (emitted++) sb_putc(&out, '\n');
                    tail = (ssize_t)out.len;
                    sb_append(&out, "...");
                } else {
                    /* rewrite the last non-blank line: trailing "." becomes "...", else "..." appended */
                    size_t te = (size_t)tail;
                    while (te < out.len && out.s[te] != '\n') te++;
                    char *last = xstrndup(out.s + tail, te - (size_t)tail);
                    size_t ln = strlen(last);
                    while (ln > 0 && isspace((unsigned char)last[ln - 1])) ln--;
                    last[ln] = 0;
                    char *rep;
                    if (ln >= 3 && !strcmp(last + ln - 3, "...")) rep = xstrdup(last);
                    else if (ln >= 1 && last[ln - 1] == '.') rep = xasprintf("%.*s...", (int)ln - 1, last);
                    else rep = xasprintf("%s...", last);
                    out.len = (size_t)tail;
                    out.s[out.len] = 0;
                    sb_append(&out, rep);
                    emitted = 1; /* blank lines after the rewritten line are dropped with it */
                    free(rep);
                    free(last);
                }
            } else {
                if (emitted++) sb_putc(&out, '\n');
                tail = (ssize_t)out.len;
                sb_append(&out, line);
            }
            continue;
        }
        if (emitted++) sb_putc(&out, '\n');
        if (*t) tail = (ssize_t)out.len;
        sb_append(&out, line);
    }
    strvec_free(&lines);
    return sb_detach(&out);
}

/* displayable thinking text (trimmed) or NULL when the block renders nothing */
char *msg_thinking(const char *raw) {
    if (!raw || !msg_visible(raw)) return NULL;
    char *f = format_thinking(raw, settings_bool("proseOnlyThinking", true));
    char *t = msg_trim(f);
    free(f);
    if (!*t) {
        free(t);
        return NULL;
    }
    return t;
}

/* thinkingHeadlines: one bold one-line paragraph per line and nothing else (OpenAI reasoning summaries). The last line may be
 * cut anywhere, so every streamed prefix of a headline-only thought is headline-only too. */
bool msg_headlines(const char *text, strvec_t *titles, bool *open) {
    size_t before = titles->n;
    bool cut = false, ok = true;
    *open = false;
    strvec_t lines = str_split_lines(text, strlen(text));
    for (size_t i = 0; i < lines.n && ok; i++) {
        char *line = msg_trim(lines.v[i]);
        size_t n = strlen(line);
        if (!n) {
            free(line);
            continue;
        }
        if (cut) {
            ok = false;
        } else if (!strcmp(line, "*") || !strcmp(line, "**")) {
            cut = true;
        } else if (n < 3 || strncmp(line, "**", 2) || line[2] == '*' || isspace((unsigned char)line[2])) {
            ok = false;
        } else {
            bool closed = n > 4 && !strcmp(line + n - 2, "**");
            size_t end = closed ? n - 2 : n - (line[n - 1] == '*');
            for (;;) {
                if (end > 2 && (isspace((unsigned char)line[end - 1]) || (closed && line[end - 1] == '.'))) end--;
                else if (closed && end > 4 && !strncmp(line + end - 3, "\xe2\x80\xa6", 3)) end -= 3;
                else break;
            }
            char *words = xstrndup(line + 2, end - 2);
            ok = !strstr(words, "**");
            cut = *open = !closed;
            if (ok && *words) strvec_push_own(titles, words);
            else free(words);
        }
        free(line);
    }
    strvec_free(&lines);
    if (ok && (cut || titles->n > before)) return true;
    while (titles->n > before) free(vec_pop(titles));
    return false;
}

int msg_thinking_tail(const json_t *content) {
    int tail = -1;
    const json_t *b;
    json_arr_foreach(content, i, b) {
        const char *t = json_get_str(b, "type");
        if (str_eq(t, "toolCall")) return -1;
        if (str_eq(t, "text") && msg_visible(json_get_str(b, "text"))) tail = -1;
        else if (str_eq(t, "thinking") && msg_visible(json_get_str(b, "thinking"))) tail = (int)i;
    }
    return tail;
}

/* ---------- the live thinking speed: the session's gauge, a windowed average of tok/s readings ---------- */

#define SPEED_WINDOW_MS 3000
#define SPEED_MAX 200.0 /* one oversized delta cannot poison the average */

typedef struct {
    int64_t at;
    double rate;
} reading_t;
static VEC(reading_t) g_speed;

static double speed(int64_t now) {
    size_t old = 0;
    while (old < g_speed.n && g_speed.v[old].at < now - SPEED_WINDOW_MS) old++;
    if (old) memmove(g_speed.v, g_speed.v + old, (g_speed.n -= old) * sizeof *g_speed.v);
    double sum = 0;
    for (size_t i = 0; i < g_speed.n; i++) sum += g_speed.v[i].rate;
    return g_speed.n ? sum / (double)g_speed.n : 0;
}

/* ThinkingRateMeter.sample: 0 until this block streams tokens itself */
static double sample_rate(struct msg_live *l, double tokens, int64_t now) {
    if (l->sampled) {
        double delta = tokens - l->last_tokens, elapsed = (double)(now - l->last_time);
        if (delta > 0 && elapsed > 0) {
            if (!l->streams) g_speed.n = 0; /* the previous block's readings */
            vec_push(&g_speed, ((reading_t){now, MIN(delta / elapsed * 1000, SPEED_MAX)}));
            l->streams = true;
        }
    }
    l->sampled = true;
    l->last_tokens = tokens;
    l->last_time = now;
    return l->streams ? MIN(SPEED_MAX, speed(now)) : 0;
}

/* ---------- clocks ---------- */

double msg_thinking_tokens(const json_t *msg) {
    const json_t *us = json_get_obj(msg, "usage");
    return json_get_num(us, "reasoningTokens", json_get_num(us, "output", 0));
}

msg_thought_t *msg_thought(const msgview_t *v, int index) {
    for (size_t i = 0; v->live && i < v->live->thoughts.n; i++)
        if (v->live->thoughts.v[i].index == index) return &v->live->thoughts.v[i];
    return NULL;
}

msg_thought_t *msg_thought_new(msgview_t *v, int index) {
    msg_thought_t *t = msg_thought(v, index);
    if (t) return t;
    if (!v->live) v->live = xcalloc(1, sizeof *v->live);
    vec_push(&v->live->thoughts, ((msg_thought_t){.index = index}));
    return &vec_last(&v->live->thoughts);
}

int msg_live_thought(const msgview_t *v) {
    const json_t *content = json_get(v->msg, "content");
    int tail = v->streaming ? msg_thinking_tail(content) : -1;
    if (tail < 0 || (g_ui && g_ui->hide_thinking)) return tail;
    /* the last block that shows: an all-comment thought at the end is not the one being drawn */
    for (int i = tail; i >= 0; i--) {
        char *shown = str_eq(json_get_str(json_at(content, (size_t)i), "type"), "thinking")
                          ? msg_thinking(json_get_str(json_at(content, (size_t)i), "thinking")) : NULL;
        free(shown);
        if (shown) return i;
        if (msg_visible(json_get_str(json_at(content, (size_t)i), "text"))) return -1;
    }
    return -1;
}

void msg_track_thoughts(msgview_t *v) {
    int live = msg_live_thought(v);
    int64_t now = mono_ms();
    if (live >= 0) {
        double tokens = msg_thinking_tokens(v->msg);
        msg_thought_t *t = msg_thought_new(v, live);
        if (!t->start) t->start = now;
        if (tokens > 0) t->tokens = tokens;
        v->live->rate = sample_rate(v->live, tokens, now);
    } else if (v->live) {
        v->live->sampled = v->live->streams = false;
        v->live->rate = 0;
    }
    for (size_t i = 0; v->live && i < v->live->thoughts.n; i++) {
        msg_thought_t *t = &v->live->thoughts.v[i];
        if (t->index != live && t->start && !t->end) t->end = now;
    }
}

void msg_live_free(msgview_t *v) {
    if (!v->live) return;
    vec_free(&v->live->thoughts);
    free(v->live);
    v->live = NULL;
}
