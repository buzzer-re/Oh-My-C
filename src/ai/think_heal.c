/* think_heal.c - see think_heal.h. All delimiters are ASCII, so byte offsets match upstream's string indexes. */
#include "ai/think_heal.h"

typedef struct {
    const char *open, *close;
    bool fenced;
    bool implied_open; /* chat templates prefill this opener, so a bare close can imply it */
} tag_t;

static const tag_t TAGS[] = {
    {"<think>", "</think>", false, true},
    {"<thinking>", "</thinking>", false, false},
    {"<scratchpad>", "</scratchpad>", false, false},
    {"```thinking\n", "```", true, false},
    {"<|channel>thought\n", "<channel|>", false, false},
    {"<|start|>assistant<|channel|>analysis<|message|>", "<|end|>", false, false},
    {"<|channel|>analysis<|message|>", "<|end|>", false, false},
};
/* longest delimiter (opens + the implied "</think>" close): a held tail must be shorter */
#define MAX_DELIM 48

void think_heal_init(think_heal_t *h) { memset(h, 0, sizeof(*h)); }

void think_heal_free(think_heal_t *h) {
    sb_free(&h->buf);
    sb_free(&h->fbuf);
    sb_free(&h->pending);
}

typedef struct {
    think_heal_emit_fn emit;
    void *ud;
    think_heal_t *h;
} out_t;

/* trailingLineIndent: leading indentation of the line at the tail of `s` (a tab counts 4), continuing from `prior`; -1
 * once a non-space character appeared on the current line */
static int trailing_line_indent(const char *s, size_t n, int prior) {
    size_t start = 0;
    int indent = prior;
    for (size_t i = n; i > 0; i--) {
        if (s[i - 1] == '\n') {
            start = i;
            indent = 0;
            break;
        }
    }
    for (size_t i = start; i < n; i++) {
        if (indent == -1) break;
        indent = s[i] == ' ' ? indent + 1 : s[i] == '\t' ? indent + 4 : -1;
    }
    return indent;
}

static void emit_text(out_t *o, const char *s, size_t n) {
    if (!n) return;
    o->emit(o->ud, THINK_HEAL_TEXT, s, n);
    o->h->line_indent = trailing_line_indent(s, n, o->h->line_indent);
}

static void emit_thinking(out_t *o, const char *s, size_t n) {
    if (!n) return;
    o->emit(o->ud, THINK_HEAL_THINKING, s, n);
    o->h->line_indent = trailing_line_indent(s, n, o->h->line_indent);
}

static void buf_consume(sb_t *b, size_t n) {
    if (n >= b->len) {
        sb_clear(b);
        return;
    }
    memmove(b->s, b->s + n, b->len - n);
    sb_truncate(b, b->len - n);
}

static const char *find_bytes(const char *s, size_t n, const char *lit) {
    size_t l = strlen(lit);
    for (size_t i = 0; l <= n && i <= n - l; i++)
        if (s[i] == lit[0] && memcmp(s + i, lit, l) == 0) return s + i;
    return NULL;
}

static bool starts_at(const char *s, size_t n, size_t i, const char *lit) {
    size_t l = strlen(lit);
    return i + l <= n && memcmp(s + i, lit, l) == 0;
}

static size_t backtick_run(const char *s, size_t n, size_t from) {
    size_t e = from;
    while (e < n && s[e] == '`') e++;
    return e - from;
}

static bool is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

static bool blank(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (!is_ws(s[i])) return false;
    return true;
}

static bool lang_token(const char *s, size_t n) {
    if (!n) return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '+' ||
              c == '#' || c == '-'))
            return false;
    }
    return true;
}

/* BACKTICK_LEAD: ≤3 lead spaces, a backtick run, the rest */
static void backtick_lead(const char *s, size_t n, size_t *ticks, size_t *rest) {
    size_t i = 0;
    while (i < n && i < 3 && s[i] == ' ') i++;
    size_t t = backtick_run(s, n, i);
    *ticks = t;
    *rest = i + t;
}

/* ---------- FencedThinkingScanner ---------- */

/* complete-line close test; returns true with *rest_off set when the line closes thinking */
static bool fence_close_line(const char *line, size_t n, size_t *rest_off) {
    size_t ticks, r;
    backtick_lead(line, n, &ticks, &r);
    if (ticks < 3) return false;
    if (r == n || blank(line + r, n - r)) {
        *rest_off = n; /* bare close */
        return true;
    }
    if (lang_token(line + r, n - r)) return false;
    *rest_off = r;
    return true;
}

static void fence_update_inner(think_heal_t *h, const char *line, size_t n) {
    if (memchr(line, '\r', n)) return;
    size_t i = 0;
    while (i < n && i < 3 && line[i] == ' ') i++;
    if (i >= n || (line[i] != '`' && line[i] != '~')) return;
    char ch = line[i];
    size_t run = 0;
    while (i + run < n && line[i + run] == ch) run++;
    if (run < 3) return;
    const char *info = line + i + run;
    size_t in = n - i - run;
    if (!h->inner_ch) {
        h->inner_ch = ch;
        h->inner_len = run;
    } else if (ch == h->inner_ch && run >= h->inner_len && blank(info, in)) {
        h->inner_ch = 0;
        h->inner_len = 0;
    }
}

static void fence_reset(think_heal_t *h) {
    sb_clear(&h->fbuf);
    h->inner_ch = 0;
    h->inner_len = 0;
    h->femitted = 0;
}

/* Feed bytes; thinking deltas go out through o. Returns true once closed; *rest receives the bytes after the closer. */
static bool fence_feed(think_heal_t *h, const char *s, size_t n, bool final, out_t *o, sb_t *rest) {
    sb_appendn(&h->fbuf, s, n);
    for (;;) {
        char *b = h->fbuf.s;
        size_t len = h->fbuf.len;
        char *nl = len ? memchr(b, '\n', len) : NULL;
        if (!nl) break;
        size_t ln = (size_t)(nl - b);
        if (!h->inner_ch) {
            size_t roff;
            if (fence_close_line(b, ln, &roff)) {
                sb_appendn(rest, b + roff, len - roff); /* keep the newline with the reply */
                fence_reset(h);
                return true;
            }
        }
        emit_thinking(o, b + h->femitted, ln + 1 - h->femitted);
        fence_update_inner(h, b, ln);
        buf_consume(&h->fbuf, ln + 1);
        h->femitted = 0;
    }
    const char *tail = h->fbuf.s ? h->fbuf.s : "";
    size_t tl = h->fbuf.len;
    if (h->inner_ch) {
        emit_thinking(o, tail + h->femitted, tl - h->femitted);
        h->femitted = tl;
        return false;
    }
    size_t ticks, r;
    backtick_lead(tail, tl, &ticks, &r);
    bool rest_blank = r == tl || blank(tail + r, tl - r);
    if (final) {
        if (ticks >= 3) {
            if (!rest_blank) sb_appendn(rest, tail + r, tl - r);
            fence_reset(h);
            return true;
        }
    } else {
        if (ticks >= 3 && !rest_blank && !lang_token(tail + r, tl - r)) {
            sb_appendn(rest, tail + r, tl - r);
            fence_reset(h);
            return true;
        }
        bool hold;
        if (rest_blank) {
            bool spaces_only = tl <= 3;
            for (size_t i = 0; i < tl && spaces_only; i++)
                if (tail[i] != ' ') spaces_only = false;
            hold = ticks >= 1 || spaces_only;
        } else {
            hold = ticks >= 3 && lang_token(tail + r, tl - r);
        }
        if (hold) return false;
    }
    emit_thinking(o, tail + h->femitted, tl - h->femitted);
    if (final) fence_reset(h);
    else h->femitted = tl;
    return false;
}

/* ---------- ThinkingInbandScanner ---------- */

enum { HIT_NONE, HIT_CLOSE, HIT_TAG, HIT_IMPLIED_CLOSE, HIT_CODE, HIT_HOLD };
enum { WAIT_NONE, WAIT_NEWLINE, WAIT_TICKS };

static bool all_backticks(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (s[i] != '`') return false;
    return n > 0;
}

/* escapedAt: an odd backslash run escapes the next punctuation in prose (not inside code) */
static bool escaped_at(const char *s, size_t at, bool prior) {
    size_t start = at;
    while (start > 0 && s[start - 1] == '\\') start--;
    return ((at - start) % 2 == 1) != (start == 0 && prior);
}

static bool delim_prefix(const char *delim, const char *s, size_t rl) {
    return strlen(delim) > rl && memcmp(delim, s, rl) == 0;
}

/* scanProse: walk once to the first boundary (a close, a tag open, an implied close, a code opener or a held tail) */
static int scan_prose(think_heal_t *h, bool final, size_t *idx, const tag_t **tag, size_t *ticks) {
    const char *b = h->buf.s;
    size_t n = h->buf.len;
    const char *close = h->close_tag;
    size_t hold_from = final ? n : (n + 1 > MAX_DELIM ? n + 1 - MAX_DELIM : 0);
    for (size_t i = 0; i < n; i++) {
        char c = b[i];
        if (c != '<' && c != '`') continue; /* the lead of every delimiter, and the backtick */
        if (c == '`' && escaped_at(b, i, h->escaped)) continue;
        *idx = i;
        if (close) {
            size_t cl = strlen(close);
            if (starts_at(b, n, i, close)) return HIT_CLOSE;
            if (!final && n - i < cl && memcmp(close, b + i, n - i) == 0) return HIT_HOLD;
        } else {
            for (size_t t = 0; t < ARRAY_LEN(TAGS); t++)
                if (starts_at(b, n, i, TAGS[t].open)) {
                    *tag = &TAGS[t];
                    return HIT_TAG;
                }
            if (h->implied_open)
                for (size_t t = 0; t < ARRAY_LEN(TAGS); t++)
                    if (TAGS[t].implied_open && starts_at(b, n, i, TAGS[t].close)) {
                        *tag = &TAGS[t];
                        return HIT_IMPLIED_CLOSE;
                    }
            if (i >= hold_from) {
                size_t rl = n - i;
                for (size_t t = 0; t < ARRAY_LEN(TAGS); t++)
                    if (delim_prefix(TAGS[t].open, b + i, rl) ||
                        (h->implied_open && TAGS[t].implied_open && delim_prefix(TAGS[t].close, b + i, rl)))
                        return HIT_HOLD;
            }
        }
        if (c == '`') {
            size_t run = backtick_run(b, n, i);
            if (!final && i + run == n) return HIT_HOLD;
            *ticks = run;
            return HIT_CODE;
        }
    }
    return HIT_NONE;
}

/* emit to the open channel: reasoning inside a section, else visible text */
static void emit_channel(out_t *o, const char *s, size_t n) {
    if (o->h->close_tag) emit_thinking(o, s, n);
    else emit_text(o, s, n);
}

/* #takeCode: the first `end` bytes go to the channel, or onto the reply held after a quoted close */
static void take(think_heal_t *h, size_t end, out_t *o) {
    if (end > h->buf.len) end = h->buf.len;
    if (h->has_pending) sb_appendn(&h->pending, h->buf.s, end);
    else emit_channel(o, h->buf.s, end);
    buf_consume(&h->buf, end);
}

/* #endThinking: close the open reasoning section; the text after it starts a new block */
static void end_thinking(think_heal_t *h) {
    h->close_tag = NULL;
    h->code_ticks = 0;
    h->code_fenced = false;
    h->line_indent = 0;
    h->escaped = false;
}

/* #commitCode: the code closed around the tag, so everything held is literal reasoning */
static void commit_code(think_heal_t *h, out_t *o) {
    if (h->has_pending) {
        sb_t t = SB_INIT;
        sb_append(&t, h->close_tag ? h->close_tag : "");
        sb_appendn(&t, h->pending.s ? h->pending.s : "", h->pending.len);
        emit_thinking(o, t.s, t.len);
        sb_free(&t);
        sb_clear(&h->pending);
        h->has_pending = false;
    }
    h->code_ticks = 0;
    h->code_fenced = false;
    h->pending_own_line = false;
    h->pending_bare_fence = false;
}

/* #recoverReply: the code did not close around the tag; re-scan everything after it as visible prose */
static void recover_reply(think_heal_t *h) {
    sb_t nb = SB_INIT;
    sb_appendn(&nb, h->pending.s ? h->pending.s : "", h->pending.len);
    sb_appendn(&nb, h->buf.s ? h->buf.s : "", h->buf.len);
    sb_free(&h->buf);
    h->buf = nb;
    sb_clear(&h->pending);
    h->has_pending = false;
    h->pending_own_line = false;
    h->pending_bare_fence = false;
    end_thinking(h);
}

/* #closeThinking: end the reasoning section at its close tag at `at` */
static bool close_thinking(think_heal_t *h, size_t at, out_t *o) {
    emit_thinking(o, h->buf.s, at);
    buf_consume(&h->buf, at + strlen(h->close_tag));
    end_thinking(h);
    return true;
}

/* BLOCK_START at `i` (sticky): a list item, an ordered list starting at one, a heading, a quote or a fence */
static bool block_start_at(const char *b, size_t n, size_t i) {
    char c = b[i];
    if ((c == '-' || c == '+' || c == '*') && i + 1 < n && (b[i + 1] == ' ' || b[i + 1] == '\t')) return true;
    size_t z = 0; /* 0{0,8}1[.)][ \t] */
    while (i + z < n && b[i + z] == '0' && z < 8) z++;
    size_t k = i + z;
    if (k + 2 < n && b[k] == '1' && (b[k + 1] == '.' || b[k + 1] == ')') && (b[k + 2] == ' ' || b[k + 2] == '\t')) return true;
    size_t hs = 0;
    while (i + hs < n && b[i + hs] == '#' && hs < 7) hs++;
    if (hs >= 1 && hs <= 6 && i + hs < n && (b[i + hs] == ' ' || b[i + hs] == '\t')) return true;
    if (c == '>') return true;
    if (starts_at(b, n, i, "```") || starts_at(b, n, i, "~~~")) return true;
    return false;
}

/* PARTIAL_BLOCK_START: the rest of the buffer from `i` could still become a block start */
static bool partial_block_start_at(const char *b, size_t n, size_t i) {
    const char *r = b + i;
    size_t rl = n - i;
    if (rl == 0) return false;
    if (rl == 1 && (r[0] == '\r' || r[0] == '-' || r[0] == '+' || r[0] == '*')) return true;
    bool all = true;
    for (size_t k = 0; k < rl && all; k++) all = r[k] == '0';
    if (all && rl <= 8) return true; /* 0{1,8} */
    size_t z = 0;
    while (z < rl && r[z] == '0') z++;
    if (z <= 8 && z < rl && r[z] == '1' && (rl == z + 1 || (rl == z + 2 && (r[z + 1] == '.' || r[z + 1] == ')')))) return true;
    all = true;
    for (size_t k = 0; k < rl && all; k++) all = r[k] == '#';
    if (all && rl <= 6) return true;
    if (rl <= 2 && (all_backticks(r, rl) || (r[0] == '~' && (rl == 1 || r[1] == '~')))) return true;
    return false;
}

/* TABLE_DELIMITER over one line (no newline): `| :--- | ---: |` */
static bool table_delimiter(const char *s, size_t n) {
    size_t i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    if (i < n && s[i] == '|') i++;
    int cells = 0;
    for (;;) {
        while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
        if (i < n && s[i] == ':') i++;
        size_t d = 0;
        while (i < n && s[i] == '-') i++, d++;
        if (!d) return false;
        if (i < n && s[i] == ':') i++;
        cells++;
        size_t j = i;
        while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
        if (j < n && s[j] == '|') {
            size_t k = j + 1;
            while (k < n && (s[k] == ' ' || s[k] == '\t')) k++;
            if (k < n && (s[k] == ':' || s[k] == '-')) {
                i = k;
                continue;
            }
            j = k;
        }
        i = j;
        break;
    }
    while (i < n && is_ws(s[i])) i++;
    return cells >= 2 && i == n;
}

/* #scanInline: scan only up to the next inline boundary; an unmatched span ends at its paragraph. A quoted close must
 * be followed by its matching tick run on the same line; hold the undecided reply */
static bool scan_inline(think_heal_t *h, bool final, out_t *o) {
    int indent = h->line_indent;
    for (size_t i = 0; i < h->buf.len; i++) {
        const char *b = h->buf.s;
        size_t n = h->buf.len;
        char c = b[i];
        if (indent >= 0) {
            if (c == ' ' || c == '\t') {
                indent += c == ' ' ? 1 : 4;
                continue;
            }
            if (c == '\n' || starts_at(b, n, i, "\r\n") || (indent <= 3 && block_start_at(b, n, i))) {
                take(h, i, o);
                h->code_ticks = 0;
                return true;
            }
            if (indent <= 3 && c == '|') {
                const char *f = memchr(b + i, '\n', n - i);
                size_t first_end = f ? (size_t)(f - b) : (size_t)-1;
                const char *sc = f ? memchr(f + 1, '\n', n - first_end - 1) : NULL;
                size_t second_end = sc ? (size_t)(sc - b) : (size_t)-1;
                if (second_end == (size_t)-1 && !final) {
                    take(h, i, o);
                    h->waiting = WAIT_NEWLINE;
                    return false;
                }
                if (first_end != (size_t)-1 &&
                    table_delimiter(b + first_end + 1, (second_end == (size_t)-1 ? n : second_end) - first_end - 1)) {
                    take(h, i, o);
                    h->code_ticks = 0;
                    return true;
                }
            }
            if (!final && partial_block_start_at(b, n, i)) {
                take(h, i, o);
                return false;
            }
        }
        if (c == '`') {
            size_t run = backtick_run(b, n, i);
            if (!final && i + run == n) {
                take(h, i, o);
                h->waiting = WAIT_TICKS;
                return false;
            }
            if ((int)run == h->code_ticks) {
                take(h, i + run, o);
                commit_code(h, o);
                return true;
            }
            i += run - 1;
        } else if (c == '\n' && h->has_pending) {
            take(h, i, o);
            recover_reply(h);
            return true;
        } else if (h->close_tag && c == h->close_tag[0] && !h->has_pending) {
            size_t cl = strlen(h->close_tag);
            if (starts_at(b, n, i, h->close_tag)) {
                if (indent >= 0) return close_thinking(h, i, o);
                take(h, i, o);
                buf_consume(&h->buf, cl);
                h->has_pending = true;
                sb_clear(&h->pending);
                return true;
            }
            if (!final && n - i < cl && memcmp(h->close_tag, b + i, n - i) == 0) {
                take(h, i, o);
                return false;
            }
        }
        indent = c == '\n' ? 0 : -1;
    }
    take(h, h->buf.len, o);
    return final;
}

/* classifyFenceLine: FENCE_LINE /^ {0,3}(`{3,})([^\n]*)/; a shorter or different fence is literal inside the current
 * fence and cannot steal its close. 0 none, 1 open, 2 close */
static int classify_fence_line(const char *s, size_t n, int ticks) {
    size_t i = 0;
    while (i < n && i < 3 && s[i] == ' ') i++;
    size_t run = backtick_run(s, n, i);
    if (run < 3 || (int)run < ticks) return 0;
    const char *info = s + i + run;
    size_t in = 0;
    while (i + run + in < n && info[in] != '\n') in++;
    size_t a = 0, e = in;
    while (a < e && is_ws(info[a])) a++;
    while (e > a && is_ws(info[e - 1])) e--;
    if (a == e) return 2;
    return memchr(info + a, '`', e - a) ? 0 : 1;
}

/* /^\s*<think> *`{3,}/ */
static bool think_fence_line(const char *s, size_t n) {
    size_t i = 0;
    while (i < n && is_ws(s[i])) i++;
    if (!starts_at(s, n, i, "<think>")) return false;
    i += 7;
    while (i < n && s[i] == ' ') i++;
    return backtick_run(s, n, i) >= 3;
}

/* #scanFenceLine: classify each complete line once; a fresh info fence after a held tag belongs to the reply */
static bool scan_fence_line(think_heal_t *h, bool final, out_t *o) {
    const char *b = h->buf.s;
    size_t n = h->buf.len;
    const char *nl = memchr(b, '\n', n);
    if (!nl && !final) {
        h->waiting = WAIT_NEWLINE;
        return false;
    }
    size_t end = nl ? (size_t)(nl - b) + 1 : n;
    /* the opening backticks have already been consumed: their info string is not a fence line */
    if (h->line_indent == 0 || h->has_pending) {
        int fence = classify_fence_line(b, end, h->code_ticks);
        if (fence == 2) {
            if (h->pending_own_line) {
                if (h->pending_bare_fence) {
                    recover_reply(h);
                    return true;
                }
                h->pending_bare_fence = true;
                take(h, end, o);
                return true;
            }
            take(h, end, o);
            commit_code(h, o);
            return true;
        }
        if (fence == 1 && h->pending_own_line && !h->pending_bare_fence) {
            recover_reply(h);
            return true;
        }
    }
    if (h->pending_bare_fence && h->close_tag && find_bytes(b, end, h->close_tag)) {
        commit_code(h, o);
        return true;
    }
    if (h->pending_own_line && !h->pending_bare_fence && think_fence_line(b, end)) {
        recover_reply(h);
        return true;
    }
    const char *tag = h->close_tag && !h->has_pending ? find_bytes(b, end, h->close_tag) : NULL;
    if (tag) {
        size_t at = (size_t)(tag - b), cl = strlen(h->close_tag);
        emit_thinking(o, b, at);
        bool lead_blank = blank(b, at);
        sb_clear(&h->pending);
        sb_appendn(&h->pending, b + at + cl, end - at - cl);
        h->has_pending = true;
        h->pending_own_line = h->line_indent == 0 && lead_blank;
        buf_consume(&h->buf, end);
        /* a section boundary also starts a new line for the visible channel */
        if (classify_fence_line(h->pending.s ? h->pending.s : "", h->pending.len, h->code_ticks) == 1) recover_reply(h);
    } else {
        take(h, end, o);
    }
    return true;
}

/* #advance: emit the open channel up to the hit (all of it, the text before a held tail, or through a code opener,
 * entering code mode). True when code opened and scanning goes on */
static bool advance(think_heal_t *h, int kind, size_t idx, size_t ticks, out_t *o) {
    size_t before = kind == HIT_NONE ? h->buf.len : idx;
    h->escaped = kind != HIT_CODE && escaped_at(h->buf.s ? h->buf.s : "", before, h->escaped);
    emit_channel(o, h->buf.s, before);
    buf_consume(&h->buf, before);
    if (kind != HIT_CODE) {
        if (kind == HIT_HOLD && all_backticks(h->buf.s, h->buf.len)) h->waiting = WAIT_TICKS;
        return false;
    }
    h->code_fenced = ticks >= 3 && h->line_indent >= 0 && h->line_indent <= 3;
    h->code_ticks = (int)ticks;
    take(h, ticks, o);
    return true;
}

static void consume(think_heal_t *h, bool final, out_t *o) {
    for (int guard = 0; guard < 1000000; guard++) {
        if (h->fenced) {
            /* run even with an empty buffer so a held partial close flushes on final */
            sb_t rest = SB_INIT;
            size_t plen = h->buf.len;
            char *pending = sb_detach(&h->buf);
            bool closed = fence_feed(h, pending, plen, final, o, &rest);
            free(pending);
            if (closed) sb_appendn(&h->buf, rest.s ? rest.s : "", rest.len);
            sb_free(&rest);
            if (closed || final) {
                h->fenced = false;
                fence_reset(h);
                end_thinking(h);
                continue;
            }
            break;
        }
        if (h->buf.len == 0) {
            if (final && h->has_pending) {
                if (h->pending_bare_fence) commit_code(h, o);
                else recover_reply(h);
                continue;
            }
            break;
        }
        if (h->code_ticks > 0) {
            if (h->code_fenced ? scan_fence_line(h, final, o) : scan_inline(h, final, o)) continue;
            break;
        }
        size_t idx = 0, ticks = 0;
        const tag_t *tag = NULL;
        int kind = scan_prose(h, final, &idx, &tag, &ticks);
        if (kind == HIT_CLOSE) {
            close_thinking(h, idx, o);
            continue;
        }
        if (kind == HIT_IMPLIED_CLOSE) {
            emit_text(o, h->buf.s, idx);
            buf_consume(&h->buf, idx + strlen(tag->close));
            h->line_indent = 0;
            h->escaped = false;
            o->emit(o->ud, THINK_HEAL_IMPLIED_END, NULL, 0);
            continue;
        }
        if (kind == HIT_TAG) {
            emit_text(o, h->buf.s, idx);
            buf_consume(&h->buf, idx + strlen(tag->open));
            h->close_tag = tag->close;
            h->line_indent = 0;
            h->escaped = false;
            if (tag->fenced) {
                h->fenced = true;
                fence_reset(h);
            }
            continue;
        }
        if (advance(h, kind, idx, ticks, o)) continue;
        break;
    }
}

void think_heal_feed(think_heal_t *h, const char *s, size_t n, think_heal_emit_fn emit, void *ud) {
    if (!n) return;
    sb_appendn(&h->buf, s, n);
    if (h->waiting == WAIT_NEWLINE && !memchr(s, '\n', n)) return;
    if (h->waiting == WAIT_TICKS && all_backticks(s, n)) return;
    h->waiting = WAIT_NONE;
    out_t o = {emit, ud, h};
    consume(h, false, &o);
}

void think_heal_flush(think_heal_t *h, think_heal_emit_fn emit, void *ud) {
    out_t o = {emit, ud, h};
    consume(h, true, &o);
    if (h->buf.len == 0) return;
    if (h->close_tag) {
        emit_thinking(&o, h->buf.s, h->buf.len);
        end_thinking(h);
    } else {
        emit_text(&o, h->buf.s, h->buf.len);
    }
    sb_clear(&h->buf);
}
