/* demotion.c - omp pi-ai dialect/demotion.ts (structured foreign-reasoning relocation) and transform-messages.ts
 * stripDemotedThinking: on a target whose classifier refuses quoted reasoning (catalog `classifierCotExtraction`,
 * Claude), other models' reasoning demoted to text is taken out of assistant turns; with relocateForeignReasoning its
 * structured items (fenced code blocks and anchored list items) move into the turn's tool result as a bounded
 * `Session context:` block. Lengths count UTF-16 units, as the JavaScript original does. */
#include "ai.h"
#include "text/regex.h"

#include <ctype.h>
#include <pthread.h>

#define DEMOTED_TOOL_CONTEXT_MAX_CHARS 4000
#define DEMOTED_TOOL_CONTEXT_BLOCK_MAX_CHARS 1200

enum { R_HYPE, R_FIRST_PERSON, R_IMPERATIVE, R_CHATTER, R_TECH, R_COUNT };

static const char *const PATTERNS[R_COUNT] = {
    [R_HYPE] = "^(?:(?:WHOA|OH|AHA|AWESOME|GREAT|PERFECT|YES|NO|NICE|WAIT|HMM|OKAY|OK|ALRIGHT|RIGHT|BOOM|BINGO|SWEET|"
               "EXCELLENT|FANTASTIC|PHENOMENAL|THANK GOODNESS|ANOTHER AWESOME CATCH|LOOK AT THAT|HOLD ON|ACTUALLY|"
               "TURNS OUT|INTERESTING|GOOD|CLEAN)[!.,\xe2\x80\x94\xe2\x80\x93:\\s-]*)+",
    [R_FIRST_PERSON] = "\\b(?:i|i['\xe2\x80\x99](?:m|ll|ve|d)|me|my|myself|we|we['\xe2\x80\x99](?:re|ll|ve|d)|us|our|ours|"
                       "ourselves|let['\xe2\x80\x99]?s|let me|let us)\\b",
    [R_IMPERATIVE] = "^(?:check|inspect|read|verify|look|run|try|test|wait|poll|confirm|audit|review|compare|print|dump|grep|"
                     "find|search|call|reply|send|write|edit|update|fix|add|remove|drop|delete|open|close|keep|make|start|stop|"
                     "continue|proceed|move|switch|next[,:\\s]|now[,:\\s]|first[,:\\s]|then[,:\\s]|also[,:\\s])",
    [R_CHATTER] = "\\b(?:awesome|phenomenal|incredible|beautifully|cruising|meticulously|demonstrably|gorgeous|brilliant|"
                  "fantastic|amazing|super clean|surgical|thank goodness|catch|remember|guess|wonder|suspect|thoughts?|"
                  "honestly|basically|literally|completely unrelated|noteworthy|interesting)\\b",
    [R_TECH] = "[`/\\\\]|::|\\(\\)|:[0-9]+|\\b[0-9]+(?:\\.[0-9]+)?\\s*(?:px|ms|kb|mb|gb|b|%|x|s)\\b|"
               "\\b[a-z]+[A-Z][A-Za-z0-9]*\\b|\\b[a-z0-9]+_[a-z0-9_]+\\b",
};

static rx_t *g_rx[R_COUNT];
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void compile_all(void) {
    for (int i = 0; i < R_COUNT; i++) {
        char *err = NULL;
        g_rx[i] = rx_compile(PATTERNS[i], i == R_TECH ? 0 : RX_ICASE, &err);
        if (!g_rx[i]) LOGW("demotion: pattern %d: %s", i, err ? err : "?");
        free(err);
    }
}

static bool rm(int id, const char *s) {
    pthread_once(&g_once, compile_all);
    return g_rx[id] && rx_is_match(g_rx[id], s, strlen(s), 0);
}

static const char *const TECH_ACRONYMS[] = {
    "ABI",  "ACK",  "AMD64", "AMFI", "ANSI",  "API",  "ARGS",  "ARM64", "ASCII", "AST",  "AUTH",  "AVX",   "B",     "BIND",
    "BLOB", "CD",   "CERT",  "CI",   "CJK",   "CLI",  "CODE",  "CONN",  "CPU",   "CQ",   "CSS",   "CTRL",  "CWD",   "DIFF",
    "DMA",  "DNS",  "DOM",   "DTD",  "ENV",   "EOF",  "EXEC",  "EXIT",  "FAIL",  "FD",   "FIFO",  "FORK",  "FUSE",  "GB",
    "GID",  "GPU",  "GRPC",  "GUI",  "H",     "HASH", "HEAD",  "HMAC",  "HOST",  "HSL",  "HTML",  "HTTP",  "HTTPS", "ID",
    "IO",   "IPC",  "IRC",   "IRQ",  "JPG",   "JSON", "KB",    "KILL",  "LFS",   "LINUX", "LLVM", "LOCK",  "LSP",   "MACOS",
    "MB",   "MCP",  "MMAP",  "MMU",  "MS",    "MTU",  "NEON",  "NFS",   "NIC",   "NOTE", "NS",    "OFD",   "OK",    "OS",
    "PASS", "PATH", "PDF",   "PID",  "PIPE",  "PNG",  "POLL",  "PORT",  "POSIX", "PR",   "PTY",   "PULL",  "PUSH",  "QP",
    "RAM",  "RECV", "REST",  "RGB",  "RGBA",  "ROM",  "ROOT",  "RPC",   "RUST",  "SDK",  "SEND",  "SHM",   "SIMD",  "SIP",
    "SKIP", "SMB",  "SQ",    "SSD",  "SSE",   "SSL",  "STAT",  "SVG",   "SYNC",  "TAIL", "TCC",   "TCP",   "TLB",   "TLS",
    "TODO", "TOML", "TREE",  "TTL",  "TTY",   "TUI",  "UDP",   "UI",    "UID",   "UNIX", "URI",   "URL",   "US",    "USER",
    "UTF",  "UUID", "UX",    "VFS",  "WAIT",  "WASM", "WIN32", "X86",   "XML",   "YAML"};

static bool tech_acronym(const char *w, size_t n) {
    for (size_t i = 0; i < ARRAY_LEN(TECH_ACRONYMS); i++)
        if (strlen(TECH_ACRONYMS[i]) == n && !memcmp(TECH_ACRONYMS[i], w, n)) return true;
    return false;
}

/* String.length: UTF-16 units of UTF-8 text */
static size_t u16_len(const char *s, size_t n) {
    size_t u = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c & 0xc0) == 0x80) continue;
        u += c >= 0xf0 ? 2 : 1;
    }
    return u;
}

/* the byte offset of the first `units` UTF-16 units (String.slice(0, units), never splitting a code point) */
static size_t u16_prefix(const char *s, size_t n, size_t units) {
    size_t u = 0, i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        size_t len = c < 0x80 ? 1 : c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1;
        size_t w = len == 4 ? 2 : 1;
        if (u + w > units) break;
        u += w;
        i += len;
    }
    return MIN(i, n);
}

/* JS String.trim / \s: ASCII whitespace plus NBSP, U+2028/2029, U+FEFF and the U+2000 block (the common set) */
static size_t ws_len(const char *p) {
    unsigned char c = (unsigned char)*p;
    if (c && (isspace(c) || c == '\v')) return 1;
    if (c == 0xc2 && (unsigned char)p[1] == 0xa0) return 2;
    if (c == 0xe2 && (unsigned char)p[1] == 0x80 && (((unsigned char)p[2] >= 0x80 && (unsigned char)p[2] <= 0x8a) ||
                                                    (unsigned char)p[2] == 0xa8 || (unsigned char)p[2] == 0xa9 ||
                                                    (unsigned char)p[2] == 0xaf))
        return 3;
    if (c == 0xef && (unsigned char)p[1] == 0xbb && (unsigned char)p[2] == 0xbf) return 3;
    if (c == 0xe3 && (unsigned char)p[1] == 0x80 && (unsigned char)p[2] == 0x80) return 3;
    return 0;
}

static char *js_trim_n(const char *s, size_t n) {
    size_t a = 0;
    for (size_t w; a < n && (w = ws_len(s + a));) a += w;
    size_t b = n;
    while (b > a) {
        size_t k = b - 1;
        while (k > a && ((unsigned char)s[k] & 0xc0) == 0x80) k--;
        if (!ws_len(s + k) || k + ws_len(s + k) != b) break;
        b = k;
    }
    return xstrndup(s + a, b - a);
}

static char *js_trim(const char *s) { return js_trim_n(s, strlen(s)); }

static bool blank(const char *s) {
    char *t = js_trim(s);
    bool r = !*t;
    free(t);
    return r;
}

/* text with every `code span` replaced by " CODE " (CODE_SPAN_SPLIT) */
static char *code_spans_masked(const char *s) {
    sb_t b = SB_INIT;
    for (const char *p = s; *p;) {
        const char *close = *p == '`' ? strchr(p + 1, '`') : NULL;
        if (close) {
            sb_append(&b, " CODE ");
            p = close + 1;
        } else {
            sb_putc(&b, *p++);
        }
    }
    return sb_detach(&b);
}

static bool first_person_prose(const char *s) {
    char *m = code_spans_masked(s);
    bool r = rm(R_FIRST_PERSON, m);
    free(m);
    return r;
}

/* the prose part of scrubListItemBody: emphasis unwrapped, a hype prefix dropped, shouted non-technical words
 * lowercased, `!` runs as `.`, whitespace runs as one space */
static void scrub_prose(sb_t *out, const char *s, size_t n) {
    char *seg = xstrndup(s, n);
    /* \*\*([^*]+)\*\* then \*([^*]+)\* */
    for (int pass = 0; pass < 2; pass++) {
        const char *mark = pass == 0 ? "**" : "*";
        size_t ml = strlen(mark);
        sb_t b = SB_INIT;
        for (const char *p = seg; *p;) {
            if (!strncmp(p, mark, ml)) {
                const char *q = p + ml;
                size_t k = strcspn(q, "*");
                if (k > 0 && !strncmp(q + k, mark, ml)) {
                    sb_appendn(&b, q, k);
                    p = q + k + ml;
                    continue;
                }
            }
            sb_putc(&b, *p++);
        }
        free(seg);
        seg = sb_detach(&b);
    }
    pthread_once(&g_once, compile_all);
    size_t hs, he;
    const char *rest = seg;
    if (g_rx[R_HYPE] && rx_find(g_rx[R_HYPE], seg, strlen(seg), 0, &hs, &he) && hs == 0) rest = seg + he;
    sb_t b = SB_INIT;
    for (const char *p = rest; *p;) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '_') { /* a word: \b([A-Z]{2,})\b */
            const char *w = p;
            bool upper = true;
            while (isalnum((unsigned char)*p) || *p == '_') upper &= isupper((unsigned char)*p++) != 0;
            size_t wn = (size_t)(p - w);
            if (upper && wn >= 2 && !tech_acronym(w, wn))
                for (size_t i = 0; i < wn; i++) sb_putc(&b, (char)tolower((unsigned char)w[i]));
            else sb_appendn(&b, w, wn);
        } else if (c == '!') {
            while (*p == '!') p++;
            sb_putc(&b, '.');
        } else if (ws_len(p)) {
            while (ws_len(p)) p += ws_len(p);
            sb_putc(&b, ' ');
        } else {
            sb_putc(&b, *p++);
        }
    }
    sb_appendn(out, b.s ? b.s : "", b.len);
    sb_free(&b);
    free(seg);
}

/* scrubListItemBody */
static char *scrub_list_item_body(const char *raw) {
    /* parentheticals holding first-person speech or a self-question go */
    sb_t b = SB_INIT;
    for (const char *p = raw; *p;) {
        const char *close = *p == '(' ? strchr(p + 1, ')') : NULL;
        if (close) {
            char *inner = xstrndup(p + 1, (size_t)(close - p - 1));
            if (!first_person_prose(inner) && !strchr(inner, '?')) sb_appendn(&b, p, (size_t)(close - p) + 1);
            free(inner);
            p = close + 1;
        } else {
            sb_putc(&b, *p++);
        }
    }
    char *text = sb_detach(&b);
    /* with first-person speech left, keep the clauses (split at em/en dash or `;`) without it */
    if (first_person_prose(text)) {
        sb_t j = SB_INIT;
        const char *p = text;
        bool any = false;
        for (;;) {
            const char *sep = NULL;
            size_t sl = 0;
            for (const char *q = p; *q && !sep; q++) {
                if (*q == ';') sep = q, sl = 1;
                else if (!strncmp(q, "\xe2\x80\x94", 3) || !strncmp(q, "\xe2\x80\x93", 3)) sep = q, sl = 3;
            }
            /* \s*[—–;]\s*: the whitespace around the separator belongs to it */
            const char *end = sep ? sep : p + strlen(p);
            char *clause = js_trim_n(p, (size_t)(end - p));
            if (*clause && !first_person_prose(clause)) {
                /* the clause keeps its inner text; only the separator's surrounding whitespace is dropped */
                if (any) sb_append(&j, " \xe2\x80\x94 ");
                sb_append(&j, clause);
                any = true;
            }
            free(clause);
            if (!sep) break;
            p = sep + sl;
        }
        free(text);
        text = sb_detach(&j);
    }
    sb_t o = SB_INIT;
    for (const char *p = text; *p;) {
        const char *close = NULL, *open = strchr(p, '`');
        while (open && !(close = strchr(open + 1, '`'))) open = NULL;
        const char *stop = open ? open : p + strlen(p);
        scrub_prose(&o, p, (size_t)(stop - p));
        if (!open) break;
        sb_appendn(&o, open, (size_t)(close - open) + 1);
        p = close + 1;
    }
    free(text);
    /* ^\s*[-—–:,;.]+\s* */
    const char *s = o.s ? o.s : "";
    const char *q = s;
    while (ws_len(q)) q += ws_len(q);
    const char *r = q;
    for (;;) {
        if (*r && strchr("-:,;.", *r)) r++;
        else if (!strncmp(r, "\xe2\x80\x94", 3) || !strncmp(r, "\xe2\x80\x93", 3)) r += 3;
        else break;
    }
    if (r > q) {
        while (ws_len(r)) r += ws_len(r);
        s = r;
    }
    char *res = js_trim(s);
    sb_free(&o);
    return res;
}

/* LIST_ITEM_LINE /^(\s*(?:[-*+]|\d+\.)\s+)(.*)$/: the marker prefix length, 0 when the line is no list item */
static size_t list_item_prefix(const char *line) {
    const char *p = line;
    while (ws_len(p)) p += ws_len(p);
    if (*p == '-' || *p == '*' || *p == '+') p++;
    else if (isdigit((unsigned char)*p)) {
        while (isdigit((unsigned char)*p)) p++;
        if (*p != '.') return 0;
        p++;
    } else return 0;
    if (!ws_len(p)) return 0;
    /* \s+ backtracks so (.*)$ can match: the body holds no line terminator */
    const char *body = p;
    while (ws_len(body)) body += ws_len(body);
    for (const char *t = body; *t; t++)
        if (*t == '\r' || (!strncmp(t, "\xe2\x80\xa8", 3) || !strncmp(t, "\xe2\x80\xa9", 3))) return 0;
    return (size_t)(body - line);
}

char *ai_extract_structured_demoted(const char *text) {
    if (!text || !*text) return xstrdup("");
    strvec_t out = {0}, fence = {0};
    bool in_fence = false, fence_body = false;
    for (const char *line = text;;) {
        const char *nl = strchr(line, '\n');
        char *raw = nl ? xstrndup(line, (size_t)(nl - line)) : xstrdup(line);
        char *trimmed = js_trim(raw);
        if (str_starts(trimmed, "```")) {
            if (in_fence) {
                if (fence_body) {
                    strvec_push(&fence, raw);
                    for (size_t i = 0; i < fence.n; i++) strvec_push(&out, fence.v[i]);
                }
                strvec_free(&fence);
                in_fence = false;
            } else {
                strvec_free(&fence);
                strvec_push(&fence, raw);
                in_fence = true;
            }
            fence_body = false;
        } else if (in_fence) {
            strvec_push(&fence, raw);
            if (*trimmed) fence_body = true;
        } else {
            size_t pl = list_item_prefix(raw);
            if (pl) {
                char *body = scrub_list_item_body(raw + pl);
                size_t bn = strlen(body);
                char *prose = code_spans_masked(body);
                bool keep = u16_len(body, bn) >= 6 && !(bn && body[bn - 1] == '?') && !rm(R_FIRST_PERSON, prose) &&
                            !rm(R_IMPERATIVE, prose) && !rm(R_CHATTER, prose) && rm(R_TECH, body);
                if (keep) {
                    char *item = xasprintf("%.*s%s", (int)pl, raw, body);
                    strvec_push(&out, item);
                    free(item);
                }
                free(prose);
                free(body);
            }
        }
        free(trimmed);
        free(raw);
        if (!nl) break;
        line = nl + 1;
    }
    strvec_free(&fence);
    sb_t b = SB_INIT;
    for (size_t i = 0; i < out.n; i++) {
        if (i) sb_putc(&b, '\n');
        sb_append(&b, out.v[i]);
    }
    strvec_free(&out);
    char *r = js_trim(b.s ? b.s : "");
    sb_free(&b);
    return r;
}

/* clipStructuredEntry: cut at a line boundary within max_chars, never leaving a code fence open */
static char *clip_structured_entry(const char *entry, size_t max_chars) {
    size_t n = strlen(entry);
    if (u16_len(entry, n) <= max_chars) return xstrdup(entry);
    size_t cut = u16_prefix(entry, n, max_chars);
    size_t last_nl = cut;
    while (last_nl > 0 && entry[last_nl - 1] != '\n') last_nl--;
    size_t keep = last_nl > 1 ? last_nl - 1 : cut; /* lastIndexOf("\n") > 0 */
    if (last_nl == 1) keep = cut;
    while (keep > 0 && isspace((unsigned char)entry[keep - 1])) keep--;
    char *clipped = xstrndup(entry, keep);
    /* the fence still open after the clip */
    ssize_t open_line = -1, idx = 0;
    size_t open_off = 0;
    for (const char *l = clipped;; idx++) {
        const char *e = strchr(l, '\n');
        char *t = js_trim_n(l, e ? (size_t)(e - l) : strlen(l));
        if (str_starts(t, "```")) {
            if (open_line == -1) {
                open_line = idx;
                open_off = (size_t)(l - clipped);
            } else open_line = -1;
        }
        free(t);
        if (!e) break;
        l = e + 1;
    }
    if (open_line != -1) {
        const char *after = strchr(clipped + open_off, '\n');
        bool has_body = after && !blank(after + 1);
        if (has_body && u16_len(clipped, strlen(clipped)) + 4 <= max_chars) {
            char *c = xasprintf("%s\n```", clipped);
            free(clipped);
            return c;
        }
        size_t k = open_off ? open_off - 1 : 0; /* the lines before the fence, joined */
        while (k > 0 && isspace((unsigned char)clipped[k - 1])) k--;
        clipped[k] = 0;
    }
    return clipped;
}

/* stripDemotedThinking */
json_t *ai_strip_demoted_thinking(json_t *messages, bool relocate) {
    bool has = false;
    json_t *msg, *blk;
    json_arr_foreach(messages, i, msg) {
        if (!str_eq(json_get_str(msg, "role"), "assistant")) continue;
        json_arr_foreach(json_get(msg, "content"), j, blk) {
            if (str_eq(json_get_str(blk, "type"), "text") && json_get_bool(blk, AI_DEMOTED_THINKING_KEY, false)) has = true;
        }
        if (has) break;
    }
    if (!has) return messages;
    json_t *out = json_arr();
    VEC(struct {
        size_t at;
        char *extracted;
    }) att = {0};
    size_t n = json_len(messages);
    for (size_t i = 0; i < n; i++) {
        json_t *m = json_at(messages, i);
        if (!str_eq(json_get_str(m, "role"), "assistant")) {
            json_push(out, json_clone(m));
            continue;
        }
        strvec_t demoted = {0};
        json_t *kept = json_arr();
        json_arr_foreach(json_get(m, "content"), j, blk) {
            if (str_eq(json_get_str(blk, "type"), "text") && json_get_bool(blk, AI_DEMOTED_THINKING_KEY, false)) {
                const char *src = json_get_str(blk, AI_DEMOTED_SOURCE_KEY);
                if (!src) src = json_get_str(blk, "text");
                if (src && !blank(src)) strvec_push(&demoted, src);
            } else {
                json_push(kept, json_clone(blk));
            }
        }
        if (!demoted.n) {
            json_free(kept);
            json_push(out, json_clone(m));
            continue;
        }
        size_t end = i + 1;
        while (end < n && str_eq(json_get_str(json_at(messages, end), "role"), "toolResult")) end++;
        bool has_results = end > i + 1;
        if (json_len(kept) || has_results) {
            json_t *c = json_clone(m);
            json_set(c, "content", kept);
            json_push(out, c);
        } else {
            json_free(kept);
        }
        if (!has_results) {
            strvec_free(&demoted);
            continue;
        }
        size_t start = json_len(out);
        ssize_t target = -1;
        for (size_t j = i + 1; j < end; j++) {
            json_t *r = json_at(messages, j);
            if (target == -1 && !json_get_bool(r, "isError", false)) target = (ssize_t)json_len(out);
            json_push(out, json_clone(r));
        }
        if (target == -1) target = (ssize_t)start;
        i = end - 1;
        if (relocate) {
            sb_t ex = SB_INIT;
            for (size_t k = 0; k < demoted.n; k++) {
                char *e = ai_extract_structured_demoted(demoted.v[k]);
                if (*e) {
                    if (ex.len) sb_append(&ex, "\n\n");
                    sb_append(&ex, e);
                }
                free(e);
            }
            if (ex.len) {
                vec_push(&att, ((typeof(*att.v)){(size_t)target, sb_detach(&ex)}));
            } else {
                sb_free(&ex);
            }
        }
        strvec_free(&demoted);
    }
    json_free(messages);
    /* budgetDemotedToolContext: per-turn and total caps, newest turns first */
    size_t remaining = DEMOTED_TOOL_CONTEXT_MAX_CHARS;
    for (size_t k = att.n; k-- > 0;) {
        char *c = clip_structured_entry(att.v[k].extracted, DEMOTED_TOOL_CONTEXT_BLOCK_MAX_CHARS);
        free(att.v[k].extracted);
        att.v[k].extracted = NULL;
        size_t len = u16_len(c, strlen(c));
        if (!*c || len > remaining) {
            free(c);
            continue;
        }
        att.v[k].extracted = c;
        remaining -= len;
    }
    for (size_t k = 0; k < att.n; k++) {
        if (!att.v[k].extracted) continue;
        json_t *tr = json_at(out, att.v[k].at);
        json_t *content = json_get(tr, "content");
        if (!json_is_arr(content)) {
            content = json_arr();
            json_set(tr, "content", content);
        }
        json_t *tb = json_obj();
        json_set_str(tb, "type", "text");
        json_set(tb, "text", json_str_own(xasprintf("\n\n---\nSession context:\n%s", att.v[k].extracted)));
        json_set_bool(tb, AI_DEMOTED_THINKING_KEY, true);
        json_set_str(tb, AI_DEMOTED_SOURCE_KEY, att.v[k].extracted);
        json_push(content, tb);
        free(att.v[k].extracted);
    }
    free(att.v);
    return out;
}
