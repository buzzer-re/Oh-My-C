/* apc.c - TSP message framing and inbound shape checks (omp packages/tui/src/native/apc.ts, driver/input/tsp.ts) */
#include "tui/native/apc.h"

#include <math.h>

#define APC_PREFIX "\x1b_tsp;"
#define OSC_PREFIX "\x1b]877;tsp;"

/* ---------- encoding ---------- */

/* A byte of a parameter key as Tern reads one (wire.rs key_byte: omp's own check leaves out the `-`, so a chunk of its
 * body starting `-a=1;` loses that segment). */
static bool key_byte(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '-';
}

static bool utf8_tail(unsigned char c) { return (c & 0xc0) == 0x80; }

static void emit_message(sb_t *b, const char *verb, const char *params, const char *chunk, const char *body, size_t n,
                         tsp_emit_fn emit, void *ud) {
    sb_clear(b);
    sb_append(b, APC_PREFIX);
    sb_append(b, verb);
    sb_putc(b, ';');
    if (params) sb_append(b, params);
    if (chunk) sb_append(b, chunk);
    sb_appendn(b, body, n);
    sb_append(b, "\x1b\\");
    emit(ud, b->s, b->len);
}

static void base36(uint64_t v, char out[16]) {
    char tmp[16];
    size_t n = 0;
    do tmp[n++] = "0123456789abcdefghijklmnopqrstuvwxyz"[v % 36];
    while (v /= 36);
    for (size_t i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    out[n] = 0;
}

void tsp_encode(const char *verb, const char *params, const char *body, size_t n, size_t limit, tsp_emit_fn emit, void *ud) {
    static uint64_t next_chunk_id;
    sb_t b = SB_INIT;
    if (!limit || n <= limit) {
        sb_reserve(&b, n + 64);
        emit_message(&b, verb, params, NULL, body, n, emit, ud);
        sb_free(&b);
        return;
    }
    sb_reserve(&b, limit + 128);
    char id[16], chunk[32];
    base36(next_chunk_id++, id);
    const unsigned char *s = (const unsigned char *)body;
    size_t start = 0, checked_to = 0, last_semi = 0;
    bool semi_known = false;
    while (start < n) {
        size_t end = n;
        if (n - start > limit) {
            end = start + limit;
            while (end > start && utf8_tail(s[end])) end--;
            if (end == start) { /* the first code point alone exceeds the limit */
                end = start + limit + 1;
                while (end < n && utf8_tail(s[end])) end++;
            }
            /* every suffix of one key run has the same `=value;` tail: it is checked once, even when the run spans many
             * chunks or forces a long retreat */
            if (end < n && end >= checked_to) {
                size_t key_end = end;
                while (key_end < n && key_byte(s[key_end])) key_end++;
                bool equals = key_end > end && key_end < n && s[key_end] == '=';
                if (equals && !semi_known) {
                    semi_known = true;
                    last_semi = n;
                    while (last_semi > 0 && s[last_semi - 1] != ';') last_semi--;
                }
                if (equals && last_semi > key_end + 1) { /* one past the last `;` */
                    while (end > start && key_byte(s[end])) end--;
                    while (end > start && utf8_tail(s[end])) end--;
                    if (end == start) end = key_end; /* no cut fits: take the `=` boundary */
                } else {
                    checked_to = key_end;
                }
            }
        }
        snprintf(chunk, sizeof chunk, "c=%s;%s", id, end < n ? "m=1;" : "");
        emit_message(&b, verb, start ? NULL : params, chunk, body + start, end - start, emit, ud);
        start = end;
    }
    sb_free(&b);
}

/* `\uD8xx`..`\uDFxx` at s: its code unit, else 0 */
static unsigned surrogate_escape(const char *s, size_t n) {
    if (n < 6 || s[0] != '\\' || s[1] != 'u' || (s[2] != 'd' && s[2] != 'D')) return 0;
    unsigned v = 0;
    for (int i = 2; i < 6; i++) {
        char c = s[i];
        int h = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (h < 0) return 0;
        v = v << 4 | (unsigned)h;
    }
    return v >= 0xd800 ? v : 0;
}

char *tsp_json_repair(const char *s, size_t n, size_t *out_n) {
    bool clean = utf8_valid(s, n);
    for (size_t i = 0; clean && i < n; i++) {
        if ((unsigned char)s[i] < 0x20) clean = false;
        else if (s[i] == '\\') {
            if (surrogate_escape(s + i, n - i)) clean = false;
            if (i + 1 < n && (s[i + 1] == '\\' || s[i + 1] == '"')) i++; /* no escape itself */
        }
    }
    if (clean) return NULL;
    sb_t b = SB_INIT;
    sb_reserve(&b, n + 32);
    bool in_string = false;
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\\') {
            unsigned hi = surrogate_escape(s + i, n - i);
            if (!hi) {
                sb_putc(&b, '\\');
                i++;
                if (i < n && (unsigned char)s[i] >= 0x20 && (unsigned char)s[i] < 0x80) sb_putc(&b, s[i++]);
                continue;
            }
            unsigned lo = hi < 0xdc00 ? surrogate_escape(s + i + 6, n - i - 6) : 0;
            if (lo >= 0xdc00) {
                sb_appendn(&b, s + i, 12);
                i += 12;
            } else {
                sb_append(&b, "\\ufffd");
                i += 6;
            }
        } else if (c < 0x20) {
            if (!in_string && (c == '\t' || c == '\n' || c == '\r')) sb_putc(&b, (char)c);
            else sb_appendf(&b, "\\u%04x", c);
            i++;
        } else if (c < 0x80) {
            if (c == '"') in_string = !in_string;
            sb_putc(&b, (char)c);
            i++;
        } else {
            uint32_t cp;
            int k = utf8_decode(s + i, n - i, &cp);
            if (k == 1) sb_append(&b, "\xef\xbf\xbd");
            else sb_appendn(&b, s + i, (size_t)k);
            i += (size_t)k;
        }
    }
    *out_n = b.len;
    return sb_detach(&b);
}

/* ---------- decoding ---------- */

/* the length of a `key=value;` segment leading s (`[A-Za-z_][\w-]*=[^;]*;`), 0 for none */
static size_t param_len(const char *s, size_t n) {
    size_t k = 0;
    while (k < n && key_byte((unsigned char)s[k])) k++;
    if (!k || k >= n || s[k] != '=' || (s[0] >= '0' && s[0] <= '9') || s[0] == '-') return 0;
    const char *semi = memchr(s + k, ';', n - k);
    return semi ? (size_t)(semi - s) + 1 : 0;
}

static size_t opener(const char *s, size_t n) {
    if (n >= sizeof APC_PREFIX - 1 && !memcmp(s, APC_PREFIX, sizeof APC_PREFIX - 1)) return sizeof APC_PREFIX - 1;
    if (n >= sizeof OSC_PREFIX - 1 && !memcmp(s, OSC_PREFIX, sizeof OSC_PREFIX - 1)) return sizeof OSC_PREFIX - 1;
    return 0;
}

bool tsp_is_message(const char *s, size_t n) { return opener(s, n) > 0; }

bool tsp_split(const char *s, size_t n, tsp_raw_t *out) {
    size_t head = opener(s, n);
    if (!head) return false;
    size_t tail = s[n - 2] == '\x1b' && s[n - 1] == '\\' ? 2 : s[1] == ']' && s[n - 1] == '\a' ? 1 : 0;
    if (!tail || n < head + tail) return false;
    s += head;
    n -= head + tail;
    size_t v = 0;
    while (v < n && s[v] >= 'a' && s[v] <= 'z') v++;
    if (!v || (v < n && s[v] != ';')) return false;
    size_t at = v < n ? v + 1 : v, params = at;
    for (size_t k; (k = param_len(s + at, n - at)) > 0;) at += k;
    *out = (tsp_raw_t){s, v, s + params, at - params, s + at, n - at};
    return true;
}

bool tsp_verb_is(const tsp_raw_t *m, const char *verb) { return strlen(verb) == m->verb_n && !memcmp(m->verb, verb, m->verb_n); }

bool tsp_param(const tsp_raw_t *m, const char *key, const char **v, size_t *n) {
    size_t kn = strlen(key);
    bool found = false;
    for (size_t at = 0; at < m->params_n;) { /* the last one of a name counts */
        size_t len = param_len(m->params + at, m->params_n - at);
        if (!len) break;
        if (len > kn + 1 && m->params[at + kn] == '=' && !memcmp(m->params + at, key, kn)) {
            *v = m->params + at + kn + 1;
            *n = len - kn - 2;
            found = true;
        }
        at += len;
    }
    return found;
}

static void drop_sequence(tsp_reader_t *r, size_t i) {
    r->bytes -= r->seq[i].body.len;
    free(r->seq[i].id);
    sb_free(&r->seq[i].body);
    memmove(&r->seq[i], &r->seq[i + 1], (r->n - i - 1) * sizeof r->seq[0]);
    r->n--;
}

bool tsp_reader_feed(tsp_reader_t *r, const tsp_raw_t *m, tsp_raw_t *out) {
    const char *id, *more;
    size_t id_n, more_n;
    if (!tsp_param(m, "c", &id, &id_n)) {
        *out = *m;
        return true;
    }
    if (id_n > 64 || m->verb_n >= sizeof r->verb) return false;
    bool last = !(tsp_param(m, "m", &more, &more_n) && more_n == 1 && *more == '1');
    size_t i = 0;
    while (i < r->n && (strlen(r->seq[i].id) != id_n || memcmp(r->seq[i].id, id, id_n) != 0)) i++;
    if (i == r->n) {
        if (r->n == TSP_MAX_SEQUENCES) {
            drop_sequence(r, 0);
            i--;
        }
        memset(&r->seq[i], 0, sizeof r->seq[i]);
        r->seq[i].id = xstrndup(id, id_n);
        memcpy(r->seq[i].verb, m->verb, m->verb_n);
        r->n++;
    }
    if (!r->seq[i].dropped && m->body_n > TSP_MAX_MESSAGE - r->bytes) {
        LOGW("TSP: chunked %s message dropped: over %zu bytes", r->seq[i].verb, TSP_MAX_MESSAGE);
        r->bytes -= r->seq[i].body.len;
        sb_free(&r->seq[i].body);
        r->seq[i].dropped = true;
    }
    if (!r->seq[i].dropped) {
        sb_appendn(&r->seq[i].body, m->body, m->body_n);
        r->bytes += m->body_n;
    }
    if (!last) return false;
    bool whole = !r->seq[i].dropped;
    if (whole) {
        sb_free(&r->joined);
        r->joined = r->seq[i].body;
        r->bytes -= r->joined.len;
        r->seq[i].body = (sb_t)SB_INIT;
        memcpy(r->verb, r->seq[i].verb, sizeof r->verb);
        *out = (tsp_raw_t){r->verb, strlen(r->verb), NULL, 0, sb_cstr(&r->joined), r->joined.len};
    }
    drop_sequence(r, i);
    return whole;
}

void tsp_reader_clear(tsp_reader_t *r) {
    while (r->n) drop_sequence(r, r->n - 1);
    sb_free(&r->joined);
}

/* ---------- shapes ---------- */

typedef enum { C_STR, C_ID, C_NUM, C_BOOL, C_STRS, C_CELL, C_PICTURE, C_CHANGE, C_ENDPOINTS, C_ABSENT } check_t;

typedef struct {
    const char *name;
    check_t check;
    bool optional;
} field_t;

typedef struct {
    const char *tag;
    field_t f[8]; /* up to a NULL name */
} shape_t;

#define UI {"sf", C_ID, false}, {"id", C_ID, false}

/* Where the same tag has several shapes, a present discriminator (`open`, `text`, `comment`, `item`) picks the route; a
 * malformed one must not fall through to another shape. */
static const shape_t EVENTS[] = {
    {"ack", {{"sf", C_ID, false}, {"s", C_NUM, false}}},
    {"resize", {{"sf", C_ID, true}, {"cols", C_NUM, false}, {"cell", C_CELL, true}, {"visible", C_BOOL, true}}},
    {"theme", {{"dark", C_BOOL, false}}},
    {"motion", {{"reduce", C_BOOL, false}}},
    {"features", {{"features", C_STRS, false}}},
    {"visible", {{"sf", C_ID, true}, {"visible", C_BOOL, false}}},
    {"checkout", {{"sf", C_ID, true}, {"shown", C_BOOL, false}}},
    {"toggle", {UI, {"collapsed", C_BOOL, false}, {"key", C_STR, true}, {"open", C_ABSENT, false}}},
    {"toggle", {UI, {"open", C_BOOL, false}, {"item", C_STR, true}}},
    {"select", {UI, {"item", C_STR, false}}},
    {"activate", {UI, {"item", C_STR, false}}},
    {"range", {UI, {"from", C_NUM, false}, {"to", C_NUM, false}}},
    {"action", {UI, {"act", C_STR, false}, {"value", C_STR, true}, {"mods", C_STRS, true}, {"checked", C_BOOL, true}}},
    {"change", {UI, {"item", C_STR, false}, {"value", C_CHANGE, false}, {"text", C_ABSENT, false}}},
    {"change", {UI, {"value", C_PICTURE, false}, {"item", C_ABSENT, false}, {"text", C_ABSENT, false}}},
    {"change", {UI, {"value", C_STR, false}, {"item", C_ABSENT, false}, {"text", C_ABSENT, false}}},
    {"change", {UI, {"text", C_STR, false}}},
    {"comment", {UI, {"quote", C_STR, false}, {"at", C_NUM, false}, {"note", C_STR, false}, {"comment", C_ABSENT, false}}},
    {"comment", {UI, {"comment", C_STR, false}, {"note", C_STR, false}}},
    {"uncomment", {UI, {"comment", C_STR, false}}},
    {"editing", {UI, {"on", C_BOOL, false}}},
    {"edit", {UI, {"from", C_NUM, false}, {"to", C_NUM, false}, {"text", C_STR, false}, {"cursor", C_NUM, false}, {"len", C_NUM, false}}},
    {"undo", {UI}},
    {"send", {UI, {"text", C_STR, false}}},
    {"hold", {UI, {"key", C_STR, false}, {"on", C_BOOL, false}}},
    {"focus", {UI}},
    {"error", {{"sf", C_ID, true}, {"s", C_NUM, true}, {"op", C_NUM, true}, {"msg", C_STR, false}}},
    {"gone", {{"sf", C_ID, true}, {"ids", C_STRS, false}}},
    {"audio-endpoints", {{"endpoints", C_ENDPOINTS, false}, {"active", C_ID, true}}},
    {"live-levels", {{"call", C_ID, false}, {"input", C_NUM, false}, {"output", C_NUM, false}}},
    {"live-ended", {{"call", C_ID, false}, {"error", C_STR, true}}},
};

static const shape_t REPLIES[] = {
    {"hello", {{"v", C_NUM, false}, {"term", C_STR, false}, {"kinds", C_STRS, false}, {"features", C_STRS, true}}},
    {"blobs", {{"have", C_STRS, false}}},
    {"live-offer", {{"call", C_ID, false}, {"sdp", C_STR, true}, {"error", C_STR, true}}},
    {"live-answer", {{"call", C_ID, false}, {"error", C_STR, true}}},
    {"live-mute", {{"call", C_ID, false}, {"error", C_STR, true}}},
    {"live-close", {{"call", C_ID, false}}},
};

static bool finite_num(const json_t *v) { return json_is_num(v) && isfinite(v->u.num.d); }
static bool nonempty(const json_t *v) { return json_is_str(v) && v->u.str.len > 0; }

static bool strings(const json_t *v) {
    if (!json_is_arr(v)) return false;
    for (size_t i = 0; i < v->u.arr.n; i++)
        if (!json_is_str(v->u.arr.items[i])) return false;
    return true;
}

static bool cell(const json_t *v) { return json_is_obj(v) && finite_num(json_get(v, "w")) && finite_num(json_get(v, "h")); }

/* a TspPicture: the annotated image a terminal hands back */
static bool picture(const json_t *v) {
    const char *mime = json_get_str(v, "mime");
    return cell(v) && (str_eq(mime, "image/png") || str_eq(mime, "image/jpeg")) && json_is_str(json_get(v, "data"));
}

static bool endpoints(const json_t *v) {
    if (!json_is_arr(v)) return false;
    for (size_t i = 0; i < v->u.arr.n; i++) {
        const json_t *e = v->u.arr.items[i];
        if (!nonempty(json_get(e, "id")) || !json_is_str(json_get(e, "label"))) return false;
    }
    return true;
}

static bool field_ok(const field_t *f, const json_t *v) {
    if (!v) return f->optional || f->check == C_ABSENT;
    switch (f->check) {
    case C_STR: return json_is_str(v);
    case C_ID: return nonempty(v);
    case C_NUM: return finite_num(v);
    case C_BOOL: return json_is_bool(v);
    case C_STRS: return strings(v);
    case C_CELL: return cell(v);
    case C_PICTURE: return picture(v);
    case C_CHANGE: return json_is_null(v) || json_is_bool(v) || finite_num(v) || json_is_str(v) || strings(v);
    case C_ENDPOINTS: return endpoints(v);
    case C_ABSENT: return false;
    }
    return false;
}

static json_t *decode(const char *body, size_t n, const char *tag, const shape_t *shapes, size_t count) {
    /* a value costs a node many times its text: count them before building any */
    size_t values = 1;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)body[i];
        if (c == ',' || c == ':' || c == '[' || c == '{') values++;
        else if (c < 0x20 && c != '\t' && c != '\n' && c != '\r') return NULL;
    }
    /* punctuation inside strings counts too, so long prose may pass the bound: only then look closer */
    if (values > TSP_MAX_VALUES) {
        bool in_string = false;
        values = 1;
        for (size_t i = 0; i < n; i++) {
            char c = body[i];
            if (in_string && c == '\\') i++;
            else if (c == '"') in_string = !in_string;
            else if (!in_string && (c == ',' || c == ':' || c == '[' || c == '{')) values++;
        }
        if (values > TSP_MAX_VALUES) return NULL;
    }
    char *fixed = utf8_valid(body, n) ? NULL : utf8_sanitize(body, n);
    json_t *v = fixed ? json_parse(fixed, strlen(fixed), NULL) : json_parse(body, n, NULL);
    free(fixed);
    const char *name = json_get_str(v, tag);
    for (size_t i = 0; name && i < count; i++) {
        if (strcmp(shapes[i].tag, name) != 0) continue;
        const field_t *f = shapes[i].f;
        while (f < shapes[i].f + ARRAY_LEN(shapes[i].f) && f->name && field_ok(f, json_get(v, f->name))) f++;
        if (f == shapes[i].f + ARRAY_LEN(shapes[i].f) || !f->name) return v;
    }
    json_free(v);
    return NULL;
}

json_t *tsp_decode_event(const char *body, size_t n) { return decode(body, n, "ev", EVENTS, ARRAY_LEN(EVENTS)); }
json_t *tsp_decode_reply(const char *body, size_t n) { return decode(body, n, "r", REPLIES, ARRAY_LEN(REPLIES)); }
