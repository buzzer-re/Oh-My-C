/* test_tsp.c - the Tern Surface Protocol wire: message codec, connection, input decoding, startup probe (the cases of omp
 * packages/tui/test/native/apc.test.ts and the handshake part of host-optimistic.test.tsx) */
#include "core/core.h"
#include "core/fs.h"
#include "core/json.h"
#include "tui/keys.h"
#include "tui/native/apc.h"
#include "tui/native/blobs.h"
#include "tui/native/connection.h"
#include "tui/notify.h"
#include "tui/term.h"
#include "tui/termcaps.h"

#include <sys/stat.h>
#include <unistd.h>

static int failures, checks;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                    \
    } while (0)

#define CHECK_STR(a, b)                                                                     \
    do {                                                                                    \
        checks++;                                                                           \
        const char *a_ = (a), *b_ = (b);                                                    \
        if (!str_eq(a_, b_)) {                                                              \
            failures++;                                                                     \
            fprintf(stderr, "%s:%d: expected \"%s\" got \"%s\"\n", __FILE__, __LINE__, b_, a_ ? a_ : "(null)"); \
        }                                                                                   \
    } while (0)

/* ---------- codec ---------- */

static void collect(void *ud, const char *s, size_t n) { strvec_push_own(ud, xstrndup(s, n)); }

static strvec_t encode(const char *verb, const char *params, const char *body, size_t limit) {
    strvec_t out = {0};
    tsp_encode(verb, params, body, strlen(body), limit, collect, &out);
    return out;
}

/* every chunk fed to a fresh reader: all but the last yield nothing, the last the joined body (owned) */
static char *join(const strvec_t *chunks, size_t limit) {
    tsp_reader_t r = {0};
    char *whole = NULL;
    for (size_t i = 0; i < chunks->n; i++) {
        tsp_raw_t m, w;
        CHECK(tsp_split(chunks->v[i], strlen(chunks->v[i]), &m));
        CHECK(m.body_n <= limit && utf8_valid(m.body, m.body_n));
        bool got = tsp_reader_feed(&r, &m, &w);
        CHECK(got == (i + 1 == chunks->n));
        if (got) whole = xstrndup(w.body, w.body_n);
    }
    CHECK(r.n == 0 && r.bytes == 0);
    tsp_reader_clear(&r);
    return whole;
}

static void test_chunking(void) {
    /* the Tern SDK's conformance cases, byte for byte (`c=k7` stands for the sender's chunk id) */
    static const struct {
        const char *body;
        size_t limit;
        const char *out;
    } CASES[] = {
        {"{\"sf\":\"s1\",\"s\":9,\"ops\":[[\"text\",\"log\",\"append\",\"0123456789abcdefghij\"]]}", 24,
         "\x1b_tsp;f;c=k7;m=1;{\"sf\":\"s1\",\"s\":9,\"ops\":[\x1b\\\x1b_tsp;f;c=k7;m=1;[\"text\",\"log\",\"append\",\"\x1b\\"
         "\x1b_tsp;f;c=k7;0123456789abcdefghij\"]]}\x1b\\"},
        {"{\"sf\":\"s1\",\"s\":2,\"ops\":[[\"text\",\"m\",\"append\",\"héllo wörld ✓ 𝄞 done\"]]}", 11,
         "\x1b_tsp;f;c=k7;m=1;{\"sf\":\"s1\",\x1b\\\x1b_tsp;f;c=k7;m=1;\"s\":2,\"ops\"\x1b\\\x1b_tsp;f;c=k7;m=1;:[[\"text\",\"\x1b\\"
         "\x1b_tsp;f;c=k7;m=1;m\",\"append\"\x1b\\\x1b_tsp;f;c=k7;m=1;,\"héllo w\x1b\\\x1b_tsp;f;c=k7;m=1;örld ✓ \x1b\\"
         "\x1b_tsp;f;c=k7;m=1;𝄞 done\"]\x1b\\\x1b_tsp;f;c=k7;]}\x1b\\"},
        {"{\"sf\":\"s1\",\"s\":3,\"ops\":[[\"text\",\"m\",\"replace\",\"xab=1;q\"]]}", 48,
         "\x1b_tsp;f;c=k7;m=1;{\"sf\":\"s1\",\"s\":3,\"ops\":[[\"text\",\"m\",\"replace\",\x1b\\\x1b_tsp;f;c=k7;\"xab=1;q\"]]}\x1b\\"},
        {"{\"k\":\"zzzzzzzzzzzzzzzz=1;\"}", 10,
         "\x1b_tsp;f;c=k7;m=1;{\"k\":\x1b\\\x1b_tsp;f;c=k7;m=1;\"zzzzzzzzzzzzzzzz\x1b\\\x1b_tsp;f;c=k7;=1;\"}\x1b\\"},
        {"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", 40, "\x1b_tsp;f;xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\x1b\\"},
        /* Tern reads `-` in a key too */
        {"{\"t\":\"abc -d=1;e\"}", 11, "\x1b_tsp;f;c=k7;m=1;{\"t\":\"abc\x1b\\\x1b_tsp;f;c=k7; -d=1;e\"}\x1b\\"},
    };
    for (size_t i = 0; i < ARRAY_LEN(CASES); i++) {
        strvec_t v = encode("f", NULL, CASES[i].body, CASES[i].limit);
        sb_t all = SB_INIT;
        for (size_t j = 0; j < v.n; j++) {
            const char *c = strstr(v.v[j], ";c=");
            if (!c) {
                sb_append(&all, v.v[j]);
                continue;
            }
            sb_appendn(&all, v.v[j], (size_t)(c - v.v[j]));
            sb_append(&all, ";c=k7");
            sb_append(&all, strchr(c + 3, ';'));
        }
        CHECK_STR(sb_cstr(&all), CASES[i].out);
        sb_free(&all);
        strvec_free(&v);
    }

    /* no split code point, no parameter-shaped start, joined byte-exact at every limit */
    sb_t body = SB_INIT;
    for (int i = 0; i < 9; i++) sb_append(&body, "ab€漢字🙂🙃 é\\u001b\\\"quote\\\" a_b=c;d-e=f; ");
    for (size_t limit = 4; limit < 60; limit++) {
        strvec_t v = encode("f", NULL, body.s, limit);
        CHECK(v.n > 1);
        for (size_t i = 0; i < v.n; i++) {
            tsp_raw_t m;
            const char *p;
            size_t n;
            CHECK(tsp_split(v.v[i], strlen(v.v[i]), &m) && tsp_verb_is(&m, "f") && tsp_param(&m, "c", &p, &n));
            CHECK(tsp_param(&m, "m", &p, &n) == (i + 1 < v.n));
            CHECK(!tsp_param(&m, "a_b", &p, &n) && !tsp_param(&m, "d-e", &p, &n));
        }
        char *whole = join(&v, limit + 8); /* a run no cut fits in goes over by the run */
        CHECK_STR(whole, body.s);
        free(whole);
        strvec_free(&v);
    }
    sb_free(&body);

    /* parameters on the first chunk only, base64 cut at exactly the limit */
    char *b64 = xmalloc(40001);
    for (int i = 0; i < 40000; i++) b64[i] = "ABCDwxyz0189+/"[(i * 7 + i / 14) % 14];
    b64[40000] = 0;
    strvec_t v = encode("b", "id=abc;mime=image/png;", b64, 4096);
    CHECK(v.n == 10);
    tsp_raw_t m;
    const char *p;
    size_t n;
    CHECK(tsp_split(v.v[0], strlen(v.v[0]), &m) && tsp_param(&m, "mime", &p, &n) && n == 9 && !memcmp(p, "image/png", 9));
    CHECK(m.body_n == 4096);
    CHECK(tsp_split(v.v[9], strlen(v.v[9]), &m) && !tsp_param(&m, "mime", &p, &n) && !tsp_param(&m, "m", &p, &n));
    char *whole = join(&v, 4096);
    CHECK_STR(whole, b64);
    free(whole);
    free(b64);
    strvec_free(&v);
}

static void test_split(void) {
    tsp_raw_t m;
    const char *p;
    size_t n;
#define SPLIT(s) tsp_split(s, sizeof(s) - 1, &m)
    CHECK(SPLIT("\x1b_tsp;e;{\"a\":\"x=1;y\"}\x1b\\") && tsp_verb_is(&m, "e") && m.body_n == 13 && m.params_n == 0);
    CHECK(SPLIT("\x1b]877;tsp;r;{}\x07") && tsp_verb_is(&m, "r") && m.body_n == 2);
    CHECK(SPLIT("\x1b]877;tsp;r;c=1;m=1;{}\x1b\\") && tsp_param(&m, "c", &p, &n) && *p == '1' && m.body_n == 2);
    CHECK(SPLIT("\x1b_tsp;x\x1b\\") && tsp_verb_is(&m, "x") && m.body_n == 0);
    CHECK(!SPLIT("\x1b_tsp;e;{}\x07")); /* BEL ends the OSC framing only */
    CHECK(!SPLIT("\x1b_tsp;e;{}") && !SPLIT("\x1b_tsp;;{}\x1b\\") && !SPLIT("\x1b_tsp;E;{}\x1b\\"));
    CHECK(!SPLIT("\x1b_Gi=1;OK\x1b\\") && !SPLIT("\x1b]11;rgb:0/0/0\x07") && !SPLIT("") && !SPLIT("\x1b_tsp;"));
#undef SPLIT
}

static void test_reader_bounds(void) {
    tsp_reader_t r = {0};
    tsp_raw_t m, w;
    size_t big = 10u << 20;
    char *seq = xmalloc(big + 64);
    int hn = snprintf(seq, 64, "\x1b_tsp;e;c=a;m=1;");
    memset(seq + hn, 'x', big);
    memcpy(seq + hn + big, "\x1b\\", 2);
    CHECK(tsp_split(seq, (size_t)hn + big + 2, &m));
    for (int i = 0; i < 5; i++) CHECK(!tsp_reader_feed(&r, &m, &w) && r.bytes <= TSP_MAX_MESSAGE);
    CHECK(r.bytes == 0 && r.n == 1); /* over the bound: dropped, the rest skipped up to its last chunk */
    static const char last[] = "\x1b_tsp;e;c=a;tail\x1b\\";
    CHECK(tsp_split(last, sizeof last - 1, &m) && !tsp_reader_feed(&r, &m, &w) && r.n == 0);
    free(seq);
    /* sequences never finished make room */
    for (int i = 0; i < 100; i++) {
        char s[64];
        int k = snprintf(s, sizeof s, "\x1b_tsp;e;c=q%d;m=1;x\x1b\\", i);
        CHECK(tsp_split(s, (size_t)k, &m) && !tsp_reader_feed(&r, &m, &w) && r.n <= TSP_MAX_SEQUENCES);
    }
    CHECK(tsp_split("\x1b_tsp;e;c=q99;y\x1b\\", 17, &m) && tsp_reader_feed(&r, &m, &w) && w.body_n == 2 && !memcmp(w.body, "xy", 2));
    tsp_reader_clear(&r);
}

static bool event_ok(const char *body) {
    json_t *e = tsp_decode_event(body, strlen(body)), *plain = json_parse_str(body);
    bool ok = e && json_equal(e, plain);
    json_free(e);
    json_free(plain);
    return ok;
}

static void test_shapes(void) {
    static const char *const GOOD[] = {
        "{\"ev\":\"comment\",\"sf\":\"s:1\",\"id\":\"a.doc\",\"quote\":\"Alpha line\",\"at\":3,\"note\":\"too vague\"}",
        "{\"ev\":\"comment\",\"sf\":\"s:1\",\"id\":\"a.doc\",\"comment\":\"c1\",\"note\":\"name the API\"}",
        "{\"ev\":\"uncomment\",\"sf\":\"s:1\",\"id\":\"a.doc\",\"comment\":\"c1\"}",
        "{\"ev\":\"range\",\"sf\":\"s:1\",\"id\":\"pk\",\"from\":1200,\"to\":1236}",
        "{\"ev\":\"change\",\"sf\":\"s:1\",\"id\":\"a.doc\",\"text\":\"# Plan\\n\\nnew body\\n\"}",
        "{\"ev\":\"change\",\"sf\":\"s:1\",\"id\":\"a.img\",\"value\":{\"mime\":\"image/jpeg\",\"data\":\"QUJD\",\"w\":640,\"h\":480}}",
        "{\"ev\":\"change\",\"sf\":\"s\",\"id\":\"p\",\"item\":\"i\",\"value\":true}",
        "{\"ev\":\"change\",\"sf\":\"s\",\"id\":\"p\",\"item\":\"i\",\"value\":5}",
        "{\"ev\":\"change\",\"sf\":\"s\",\"id\":\"p\",\"item\":\"i\",\"value\":\"x\"}",
        "{\"ev\":\"change\",\"sf\":\"s\",\"id\":\"p\",\"item\":\"i\",\"value\":[\"a\"]}",
        "{\"ev\":\"change\",\"sf\":\"s\",\"id\":\"p\",\"item\":\"i\",\"value\":null}",
        "{\"ev\":\"toggle\",\"sf\":\"s\",\"id\":\"a\",\"collapsed\":true,\"future\":1}",
        "{\"ev\":\"edit\",\"sf\":\"s\",\"id\":\"a\",\"from\":0,\"to\":1,\"text\":\"\",\"cursor\":0,\"len\":4}",
        "{\"ev\":\"gone\",\"ids\":[\"s:1\"]}",
        "{\"ev\":\"error\",\"msg\":\"malformed f body\"}",
        "{\"ev\":\"audio-endpoints\",\"endpoints\":[{\"id\":\"a\",\"label\":\"b\"}]}",
    };
    static const char *const BAD[] = {
        "{\"ev\":\"comment\",\"id\":\"a.doc\",\"quote\":\"Alpha\",\"at\":0,\"note\":\"clarify\"}",
        "{\"ev\":\"comment\",\"sf\":\"s:1\",\"id\":\"\",\"quote\":\"Alpha\",\"at\":0,\"note\":\"clarify\"}",
        "{\"ev\":\"comment\",\"sf\":\"s:1\",\"id\":\"a.doc\",\"quote\":\"Alpha\",\"at\":0}",
        "{\"ev\":\"comment\",\"sf\":\"s:1\",\"id\":\"a.doc\",\"at\":0,\"note\":\"clarify\"}",
        "{\"ev\":\"comment\",\"sf\":\"s:1\",\"id\":\"a.doc\",\"quote\":\"Alpha\",\"at\":\"0\",\"note\":\"clarify\"}",
        "{\"ev\":\"comment\",\"sf\":\"s:1\",\"id\":\"a.doc\",\"quote\":\"Alpha\",\"at\":0,\"note\":\"clarify\",\"comment\":null}",
        "{\"ev\":\"comment\",\"sf\":\"s:1\",\"id\":\"a.doc\",\"note\":\"clarify\"}",
        "{\"ev\":\"uncomment\",\"sf\":\"s:1\",\"id\":\"a.doc\"}",
        "{\"ev\":\"change\",\"sf\":\"s:1\",\"id\":\"a.doc\"}",
        "{\"ev\":\"change\",\"sf\":\"s:1\",\"id\":\"a.prefs\",\"item\":\"mode\",\"value\":\"fast\",\"text\":null}",
        "{\"ev\":\"change\",\"sf\":\"s:1\",\"id\":\"a.img\",\"value\":{\"mime\":\"image/gif\",\"data\":\"QUJD\",\"w\":640,\"h\":480}}",
        "{\"ev\":\"change\",\"sf\":\"s:1\",\"id\":\"a.img\",\"value\":{\"mime\":\"image/png\",\"data\":5,\"w\":640,\"h\":480}}",
        "{\"ev\":\"change\",\"sf\":\"s:1\",\"id\":\"a.img\",\"value\":{\"mime\":\"image/png\",\"data\":\"QUJD\",\"w\":\"640\",\"h\":480}}",
        "{\"ev\":\"change\",\"sf\":\"s:1\",\"id\":\"a.img\",\"value\":{\"mime\":\"image/png\",\"data\":\"QUJD\",\"w\":640}}",
        "{\"ev\":\"toggle\",\"sf\":\"s\",\"id\":\"m\",\"collapsed\":true,\"open\":null}",
        "{\"ev\":\"action\",\"sf\":\"s\",\"id\":\"m\",\"act\":\"show\",\"checked\":\"false\"}",
        "{\"ev\":\"range\",\"sf\":\"s:1\",\"id\":\"pk\",\"from\":\"1200\",\"to\":1236}",
        "{\"ev\":\"range\",\"sf\":\"s:1\",\"id\":\"pk\",\"from\":1200}",
        "{\"ev\":\"send\",\"sf\":\"\",\"id\":\"a\",\"text\":\"x\"}",
        "{\"ev\":\"ack\",\"sf\":\"s\",\"s\":1e999}",
        "{\"ev\":\"ack\"}", "{\"ev\":\"nope\"}", "{not json", "[]", "", "null", "{\"ev\":\"undo\",\"sf\":\"s\",\"id\":\"a\"}x",
    };
    for (size_t i = 0; i < ARRAY_LEN(GOOD); i++)
        if (!event_ok(GOOD[i])) CHECK_STR("rejected", GOOD[i]);
    for (size_t i = 0; i < ARRAY_LEN(BAD); i++) {
        json_t *e = tsp_decode_event(BAD[i], strlen(BAD[i]));
        if (e) CHECK_STR("accepted", BAD[i]);
        json_free(e);
    }
    checks += (int)(ARRAY_LEN(GOOD) + ARRAY_LEN(BAD));
    CHECK(!tsp_decode_event("{\"ev\":\"undo\",\"sf\":\"s\",\"id\":\"a\"}\0", 32)); /* a NUL is no JSON */

    CHECK(!tsp_decode_reply("{\"r\":\"hello\",\"v\":1,\"term\":\"t\"}", 30));
    static const char hello[] = "{\"r\":\"hello\",\"v\":1,\"term\":\"t\",\"kinds\":[\"col\"],\"x\":2}";
    json_t *r = tsp_decode_reply(hello, sizeof hello - 1);
    CHECK(r && json_get_int(r, "x", 0) == 2);
    json_free(r);

    /* invalid UTF-8 reads as U+FFFD, deep nesting and a flood of values are refused */
    static const char bad8[] = "{\"ev\":\"send\",\"sf\":\"s\",\"id\":\"a\",\"text\":\"a\xff\x62\"}";
    json_t *e = tsp_decode_event(bad8, sizeof bad8 - 1);
    CHECK_STR(json_get_str(e, "text"), "a\xef\xbf\xbd" "b");
    json_free(e);
    sb_t b = SB_INIT;
    sb_append(&b, "{\"ev\":\"undo\",\"sf\":\"s\",\"id\":\"a\",\"x\":");
    sb_repeat(&b, "[", 100000);
    CHECK(!tsp_decode_event(b.s, b.len));
    sb_clear(&b);
    sb_append(&b, "{\"ev\":\"undo\",\"sf\":\"s\",\"id\":\"a\",\"x\":[0");
    sb_repeat(&b, ",0", (int)TSP_MAX_VALUES);
    sb_append(&b, "]}");
    CHECK(!tsp_decode_event(b.s, b.len));
    sb_clear(&b); /* the same punctuation in a text is one value */
    sb_append(&b, "{\"ev\":\"send\",\"sf\":\"s\",\"id\":\"a\",\"text\":\"");
    sb_repeat(&b, ",\\\"", (int)TSP_MAX_VALUES);
    sb_append(&b, "\"}");
    e = tsp_decode_event(b.s, b.len);
    CHECK(json_len(json_get(e, "text")) == 2 * TSP_MAX_VALUES);
    json_free(e);
    sb_free(&b);
}

static void check_repair(const char *in, size_t n, const char *want) {
    size_t out_n = 0;
    char *got = tsp_json_repair(in, n, &out_n);
    if (!want) CHECK(!got);
    else {
        CHECK_STR(got, want);
        CHECK(out_n == strlen(want));
    }
    free(got);
}

static void test_repair(void) {
#define REPAIR(s, want) check_repair(s, sizeof(s) - 1, want)
    REPAIR("{\"t\":\"plain 😀 \\\\u0041 \\\\ud800\"}", NULL);
    REPAIR("\"a\\ud800b\\udc00c😀d\\\\ud800e\\\\\\udbff\"", "\"a\\ufffdb\\ufffdc😀d\\\\ud800e\\\\\\ufffd\"");
    REPAIR("\"\\ud83d\\ude00\"", "\"\\ud83d\\ude00\"");
    REPAIR("\"\\ud83d\\ud83d\\ude00\"", "\"\\ufffd\\ud83d\\ude00\"");
    REPAIR("\"a\xff\xed\xa0\x80z\"", "\"a\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbdz\"");
    REPAIR("{\n\"a\":\"x\x1b\\\\y\n\"}", "{\n\"a\":\"x\\u001b\\\\y\\u000a\"}"); /* an ESC would end the message */
    REPAIR("\"\\\x1b]\"", "\"\\\\u001b]\"");
#undef REPAIR
}

/* ---------- connection ---------- */

typedef struct {
    int64_t now;
    strvec_t out, seen;
    int env;
} fake_t;

static void fake_write(void *ud, const char *s, size_t n) { strvec_push_own(&((fake_t *)ud)->out, xstrndup(s, n)); }
static int64_t fake_now(void *ud) { return ((fake_t *)ud)->now; }
static void fake_env(void *ud) { ((fake_t *)ud)->env++; }
static void fake_message(void *ud, const char *verb, const json_t *body) {
    strvec_push_own(&((fake_t *)ud)->seen, xasprintf("%s:%s", verb, json_get_str(body, *verb == 'e' ? "ev" : "r")));
}

static tsp_conn_t *connect_fake(fake_t *f, bool assume) {
    memset(f, 0, sizeof *f);
    f->now = 1000;
    tsp_io_t io = {fake_write, fake_now, f};
    tsp_conn_t *c = tsp_conn_new(&io, assume, 40, true);
    tsp_conn_on_env(c, fake_env, f);
    tsp_conn_listen(c, fake_message, f);
    return c;
}

static void end_fake(fake_t *f, tsp_conn_t *c) {
    tsp_conn_free(c);
    strvec_free(&f->out);
    strvec_free(&f->seen);
}

static void feed(tsp_conn_t *c, const char *verb, const char *body) {
    char *s = xasprintf("\x1b_tsp;%s;%s\x1b\\", verb, body);
    CHECK(tsp_conn_feed(c, s, strlen(s)));
    free(s);
}

#define HELLO "{\"r\":\"hello\",\"v\":1,\"term\":\"tern\",\"kinds\":[\"col\",\"text\"],\"hour12\":true}"

static void test_handshake(void) {
    fake_t f;
    char *q = tsp_hello_query();
    CHECK_STR(q, "\x1b_tsp;q;{\"q\":\"hello\",\"v\":[1],\"app\":\"omp\",\"features\":[\"edit\",\"undo\",\"send\"],\"ver\":\"" OMC_OMP_VERSION "\"}\x1b\\");
    free(q);

    /* a Tern pane: usable at once on the full vocabulary, the reply replaces what was assumed */
    tsp_conn_t *c = connect_fake(&f, true);
    CHECK(tsp_conn_state(c) == TSP_ASSUMED && tsp_conn_kind(c, "el") && !tsp_conn_kind(c, "canvas"));
    CHECK(tsp_conn_feature(c, "blobs") && !tsp_conn_feature(c, "settle") && tsp_conn_credits(c) == 2);
    CHECK(tsp_conn_cols(c) == 40 && tsp_conn_dark(c) && tsp_conn_visible(c) && tsp_conn_hour12(c) == -1);
    tsp_conn_set_size(c, 50);
    tsp_conn_set_dark(c, false);
    CHECK(tsp_conn_cols(c) == 50 && !tsp_conn_dark(c) && f.env == 2);
    CHECK(tsp_conn_tick(c) == 1000);
    feed(c, "r", HELLO);
    CHECK(tsp_conn_state(c) == TSP_CONFIRMED && f.env == 3 && tsp_conn_hour12(c) == 1);
    CHECK(tsp_conn_kind(c, "text") && !tsp_conn_kind(c, "el") && !tsp_conn_feature(c, "blobs"));
    CHECK(tsp_conn_cols(c) == 50 && f.seen.n == 0);
    tsp_conn_set_size(c, 60); /* the driver has no say any more */
    tsp_conn_probe_settled(c);
    f.now += 5000;
    CHECK(tsp_conn_tick(c) == -1 && tsp_conn_state(c) == TSP_CONFIRMED && tsp_conn_cols(c) == 50);
    feed(c, "r", "{\"r\":\"hello\",\"v\":2,\"term\":\"tern\",\"kinds\":[]}"); /* a second hello changes nothing */
    CHECK(tsp_conn_state(c) == TSP_CONFIRMED && tsp_conn_kind(c, "text"));
    end_fake(&f, c);

    /* the terms of the reply; a width reported before it wins */
    c = connect_fake(&f, true);
    feed(c, "e", "{\"ev\":\"resize\",\"sf\":\"s:1\",\"cols\":91,\"cell\":{\"w\":8,\"h\":17},\"visible\":false}");
    CHECK(tsp_conn_cols(c) == 91 && !tsp_conn_visible(c));
    feed(c, "r", "{\"r\":\"hello\",\"v\":1,\"term\":\"tern\",\"kinds\":[],\"features\":[\"settle\"],\"apc\":100,\"credits\":5,\"cols\":80,"
                 "\"cell\":{\"w\":9,\"h\":18},\"dark\":false,\"reduceMotion\":true,\"hour12\":false}");
    int w, h;
    tsp_conn_cell(c, &w, &h);
    CHECK(tsp_conn_cols(c) == 91 && tsp_conn_credits(c) == 5 && w == 9 && h == 18 && !tsp_conn_dark(c));
    CHECK(tsp_conn_reduce_motion(c) && tsp_conn_hour12(c) == 0 && tsp_conn_feature(c, "settle"));
    char *body = xmalloc(302);
    memset(body, 'a', 301);
    body[0] = body[300] = '"';
    body[301] = 0;
    tsp_conn_send(c, "f", body, 301);
    CHECK(f.out.n == 4);
    free(body);
    end_fake(&f, c);

    /* DA1 first, another version, silence */
    c = connect_fake(&f, true);
    tsp_conn_probe_settled(c);
    CHECK(tsp_conn_state(c) == TSP_UNSUPPORTED && f.env == 1 && tsp_conn_tick(c) == -1);
    feed(c, "r", HELLO); /* too late */
    CHECK(tsp_conn_state(c) == TSP_UNSUPPORTED);
    end_fake(&f, c);
    c = connect_fake(&f, true);
    feed(c, "r", "{\"r\":\"hello\",\"v\":2,\"term\":\"tern\",\"kinds\":[]}");
    CHECK(tsp_conn_state(c) == TSP_UNSUPPORTED);
    end_fake(&f, c);
    c = connect_fake(&f, true);
    f.now += 900;
    CHECK(tsp_conn_tick(c) == 100 && tsp_conn_state(c) == TSP_ASSUMED);
    f.now += 110;
    CHECK(tsp_conn_tick(c) == -1 && tsp_conn_state(c) == TSP_UNSUPPORTED);
    end_fake(&f, c);

    /* the deadline noticed after a stall: input queued meanwhile is read first */
    c = connect_fake(&f, true);
    f.now += 4000;
    CHECK(tsp_conn_tick(c) == 100 && tsp_conn_state(c) == TSP_ASSUMED);
    feed(c, "r", HELLO);
    CHECK(tsp_conn_state(c) == TSP_CONFIRMED);
    end_fake(&f, c);
    c = connect_fake(&f, true);
    f.now += 4000;
    tsp_conn_tick(c);
    f.now += 100;
    CHECK(tsp_conn_tick(c) == -1 && tsp_conn_state(c) == TSP_UNSUPPORTED);
    end_fake(&f, c);

    /* outside a Tern pane: nothing before the reply counts, 300 ms */
    c = connect_fake(&f, false);
    CHECK(tsp_conn_state(c) == TSP_WAITING && tsp_conn_tick(c) == 300);
    feed(c, "e", "{\"ev\":\"theme\",\"dark\":false}");
    CHECK(tsp_conn_dark(c) && f.seen.n == 0);
    f.now += 299;
    tsp_conn_tick(c);
    feed(c, "r", HELLO);
    CHECK(tsp_conn_state(c) == TSP_CONFIRMED);
    end_fake(&f, c);
    c = connect_fake(&f, false);
    f.now += 4000; /* no grace here */
    CHECK(tsp_conn_tick(c) == -1 && tsp_conn_state(c) == TSP_UNSUPPORTED);
    end_fake(&f, c);
}

static void drop_self(void *ud, const char *verb, const json_t *body) {
    tsp_conn_unlisten(*(tsp_conn_t **)ud, drop_self, ud);
}

static void test_events(void) {
    fake_t f;
    tsp_conn_t *c = connect_fake(&f, true);
    tsp_conn_listen(c, drop_self, &c);
    feed(c, "r", HELLO);
    f.env = 0;
    feed(c, "e", "{\"ev\":\"theme\",\"dark\":false}");
    feed(c, "e", "{\"ev\":\"motion\",\"reduce\":true}");
    feed(c, "e", "{\"ev\":\"features\",\"features\":[\"tray\"]}");
    feed(c, "e", "{\"ev\":\"visible\",\"sf\":\"s:1\",\"visible\":false}");
    feed(c, "e", "{\"ev\":\"checkout\",\"sf\":\"s:1\",\"shown\":true}");
    feed(c, "e", "{\"ev\":\"resize\",\"cols\":1e300}");
    CHECK(!tsp_conn_dark(c) && tsp_conn_reduce_motion(c) && tsp_conn_feature(c, "tray") && !tsp_conn_visible(c));
    CHECK(tsp_conn_checkout_shown(c) && tsp_conn_cols(c) == 10000 && f.env == 6 && f.seen.n == 6);
    feed(c, "e", "{\"ev\":\"ack\",\"sf\":\"s:1\",\"s\":1}");
    feed(c, "e", "{\"ev\":\"ack\",\"sf\":\"s:1\"}"); /* malformed */
    feed(c, "r", "{\"r\":\"live-close\",\"call\":\"x\"}");
    feed(c, "z", "{}");
    CHECK(f.env == 6 && f.seen.n == 8 && str_eq(f.seen.v[6], "e:ack") && str_eq(f.seen.v[7], "r:live-close"));
    /* an event in chunks, the ConPTY framing */
    static const char a[] = "\x1b]877;tsp;e;c=z;m=1;{\"ev\":\"un\x07", b[] = "\x1b]877;tsp;e;c=z;do\",\"sf\":\"s\",\"id\":\"a\"}\x1b\\";
    CHECK(tsp_conn_feed(c, a, sizeof a - 1) && f.seen.n == 8);
    CHECK(tsp_conn_feed(c, b, sizeof b - 1) && f.seen.n == 9 && str_eq(f.seen.v[8], "e:undo"));
    CHECK(!tsp_conn_feed(c, "\x1b]11;rgb:0/0/0\x07", 15) && !tsp_conn_feed(c, "\x1b[?62c", 6));
    end_fake(&f, c);
}

static void test_blobs(void) {
    char a[65], b[65], again[65];
    tsp_blob_register("abc", 3, "image/png", a);
    CHECK_STR(a, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    tsp_blob_register("abc", 3, "image/gif", again);
    CHECK(str_eq(a, again) && str_eq(tsp_blob_get(a)->mime, "image/png"));
    tsp_blob_register("second", 6, "a;b", b); /* no value for a parameter: left out */
    fake_t f;
    tsp_conn_t *c = connect_fake(&f, true);
    strvec_t none = {0}, ids = {0};
    strvec_push(&ids, a);
    strvec_push(&ids, b);
    strvec_push(&ids, a);
    strvec_push(&ids, "unknown");
    tsp_conn_ensure_blobs(c, &none);
    CHECK(f.out.n == 0);
    tsp_conn_ensure_blobs(c, &ids);
    tsp_conn_ensure_blobs(c, &ids); /* asked about already */
    CHECK(f.out.n == 1);
    char *want = xasprintf("\x1b_tsp;q;{\"q\":\"blobs\",\"ids\":[\"%s\",\"%s\"]}\x1b\\", a, b);
    CHECK_STR(f.out.v[0], want);
    free(want);
    char *have = xasprintf("{\"r\":\"blobs\",\"have\":[\"%s\",\"other\"]}", b);
    feed(c, "r", have);
    free(have);
    tsp_conn_ensure_blobs(c, &ids);
    CHECK(f.out.n == 2);
    want = xasprintf("\x1b_tsp;b;id=%s;mime=image/png;YWJj\x1b\\", a);
    CHECK_STR(f.out.v[1], want);
    /* the terminal dropped them: each is sent once more */
    char *gone = xasprintf("{\"ev\":\"gone\",\"ids\":[\"%s\",\"%s\",\"%s\",\"m1\"]}", a, b, a);
    feed(c, "e", gone);
    CHECK(f.out.n == 4 && str_eq(f.out.v[2], want) && strstr(f.out.v[3], ";c2Vjb25k") && !strstr(f.out.v[3], "mime="));
    free(gone);
    end_fake(&f, c);

    /* no answer in 3 s: uploaded anyway; later blobs go out without asking */
    c = connect_fake(&f, true);
    feed(c, "r", "{\"r\":\"hello\",\"v\":1,\"term\":\"t\",\"kinds\":[],\"features\":[\"blobs\"]}");
    strvec_t one = {0}, two = {0};
    strvec_push(&one, a);
    strvec_push(&two, b);
    tsp_conn_ensure_blobs(c, &one);
    CHECK(tsp_conn_tick(c) == 3000);
    tsp_conn_ensure_blobs(c, &two);
    CHECK(f.out.n == 2);
    f.now += 3000;
    CHECK(tsp_conn_tick(c) == -1);
    tsp_conn_ensure_blobs(c, &one);
    CHECK(f.out.n == 3 && str_eq(f.out.v[2], want));
    end_fake(&f, c);

    /* a terminal without the feature is not asked */
    c = connect_fake(&f, true);
    feed(c, "r", HELLO);
    tsp_conn_ensure_blobs(c, &one);
    CHECK(f.out.n == 1 && str_eq(f.out.v[0], want));
    end_fake(&f, c);
    free(want);
    strvec_free(&one);
    strvec_free(&two);
    strvec_free(&ids);
    tsp_blob_release(a);
    tsp_blob_release(b);
    CHECK(!tsp_blob_get(a));
}

/* ---------- input decoding ---------- */

typedef struct {
    tui_keydec_t d;
    int64_t now;
    sb_t log; /* one `<...>` or character per event */
} dec_t;

static void dec_log(dec_t *t) {
    tui_key_t k;
    while (tui_keydec_next(&t->d, &k, t->now)) {
        char id[64];
        tui_key_id(&k, id, sizeof id);
        if (k.kind == TUI_KEY_RESPONSE) sb_appendf(&t->log, "<r:%zu>", k.text_len);
        else if (k.kind == TUI_KEY_PASTE) sb_appendf(&t->log, "<paste:%s>", k.text);
        else if (k.kind == TUI_KEY_UNKNOWN) sb_append(&t->log, "<?>");
        else if (k.kind == TUI_KEY_CHAR && tui_key_text(&k)) sb_append(&t->log, tui_key_text(&k));
        else sb_appendf(&t->log, "<%s>", id);
        tui_key_free(&k);
    }
}

static void dec_read(dec_t *t, const char *s, size_t n) {
    tui_keydec_feed(&t->d, s, n);
    dec_log(t);
}

/* let time pass the way the loop does: waking for the decoder's own deadlines */
static void dec_wait(dec_t *t, int64_t ms) {
    int64_t until = t->now + ms;
    for (;;) {
        int left = tui_keydec_timeout_ms(&t->d, t->now);
        if (left < 0 || t->now + left > until) break;
        t->now += left;
        dec_log(t);
        if (!left) break;
    }
    t->now = until;
}

static void dec_expect(dec_t *t, const char *want, int line) {
    checks++;
    if (!str_eq(sb_cstr(&t->log), want)) {
        failures++;
        fprintf(stderr, "test_tsp.c:%d: expected \"%s\" got \"%s\"\n", line, want, sb_cstr(&t->log));
    }
    tui_keydec_free(&t->d);
    sb_free(&t->log);
    memset(t, 0, sizeof *t);
    t->now = 1000;
}

#define READ(s) dec_read(&t, s, sizeof(s) - 1)
#define EXPECT(want) dec_expect(&t, want, __LINE__)
#define ACK "\x1b_tsp;e;{\"ev\":\"ack\",\"sf\":\"s:1\",\"s\":90}\x1b\\"            /* 40 bytes */
#define CONPTY_ACK "\x1b]877;tsp;e;{\"ev\":\"ack\",\"sf\":\"s:1\",\"s\":100}\x07"  /* 44 bytes */

static void test_input(void) {
    dec_t t = {.now = 1000};
    CHECK(sizeof ACK - 1 == 40 && sizeof CONPTY_ACK - 1 == 44);
    /* split anywhere */
    static const struct {
        const char *s;
        const char *want;
    } WHOLE[] = {{ACK, "<r:40>"}, {CONPTY_ACK, "<r:44>"}};
    for (size_t i = 0; i < 2; i++) {
        size_t n = strlen(WHOLE[i].s);
        for (size_t k = 0; k < n; k++) dec_read(&t, WHOLE[i].s + k, 1);
        EXPECT(WHOLE[i].want);
        for (size_t cut = 1; cut < n; cut++) {
            dec_read(&t, WHOLE[i].s, cut);
            dec_wait(&t, cut > 2 ? 90 : 0);
            dec_read(&t, WHOLE[i].s + cut, n - cut);
            EXPECT(WHOLE[i].want);
        }
    }
    READ("a" ACK "b" ACK CONPTY_ACK "\x1b[A");
    EXPECT("a<r:40>b<r:40><r:44><up>");
    READ("\x1b" ACK "x"); /* Escape right before an ack */
    EXPECT("<escape><r:40>x");
    READ("\x1b");
    READ(ACK);
    EXPECT("<escape><r:40>");

    /* megabytes over many reads, never searched from the start again; whole in one event */
    size_t big = 12u << 20;
    char *chunk = xmalloc(65536);
    memset(chunk, 'x', 65536);
    READ("\x1b_tsp;e;");
    int64_t t0 = mono_ms();
    for (size_t k = 0; k < big; k += 1024) dec_read(&t, chunk, 1024);
    CHECK(mono_ms() - t0 < 5000);
    dec_wait(&t, 4000);
    READ("\x1b");
    READ("\\y");
    EXPECT("<r:12582922>y");
    /* past the bound: dropped up to its own terminator */
    READ("\x1b_tsp;e;");
    for (size_t k = 0; k < TUI_MAX_MESSAGE_BYTES + 65536; k += 65536) dec_read(&t, chunk, 65536);
    CHECK(t.d.buf.len == 0);
    READ("zzzz\x1b[Azz");
    READ("\x1b");
    READ("\\ab");
    EXPECT("ab");

    /* stalls (tokenizer.test.ts "stalled reply strings") */
#define HEAD "\x1b_tsp;e;{\"ev\":\"error\",\"msg\":\"unknow"
    READ(HEAD);
    dec_wait(&t, 4000);
    READ("n\"}\x1b");
    READ("\\");
    EXPECT("<r:40>");
    READ(HEAD); /* a key interrupts it */
    READ("\x1b[Aa");
    EXPECT("<up>a");
    READ(HEAD);
    READ("\r");
    EXPECT("<enter>");
    READ(HEAD); /* keys typed into the stall */
    dec_wait(&t, 200);
    READ("h");
    dec_wait(&t, 200);
    READ("é");
    READ("\r");
    EXPECT("hé<enter>");
    READ(HEAD);
    dec_wait(&t, 200);
    READ("h");
    dec_wait(&t, 4999);
    CHECK(t.log.len == 0);
    dec_wait(&t, 1);
    CHECK_STR(sb_cstr(&t.log), "h");
    READ("n\"}\x1b\\"); /* the late tail still completes it, without the key */
    EXPECT("h<r:40>");
    READ(HEAD);
    dec_wait(&t, 200);
    READ(" ");
    EXPECT(" ");
    READ(HEAD);
    dec_wait(&t, 200);
    READ(" surface s:1\"}\x1b\\x");
    EXPECT("<r:51>x");
    READ(HEAD);
    dec_wait(&t, 5000);
    READ("surface s:1\"}\x1b\\x");
    EXPECT("<r:50>x");
    READ(HEAD);
    dec_wait(&t, 15001);
    READ("hello");
    EXPECT("hello");
    READ(HEAD "\x1b_Gi=1;OK\x1b\\z"); /* torn by the next sequence */
    EXPECT("<r:11>z");

    /* routed out of a paste */
    READ("\x1b[200~before" ACK CONPTY_ACK "after\x1b[201~z");
    EXPECT("<r:40><r:44><paste:beforeafter>z");
    static const char mixed[] = "\x1b[200~be\x1b[1mfore" ACK CONPTY_ACK "af\x1b]877;x\x1b_ter\x1b[201~z";
    for (size_t k = 0; k + 1 < sizeof mixed; k++) dec_read(&t, mixed + k, 1);
    EXPECT("<r:40><r:44><paste:be\x1b[1mforeaf\x1b]877;x\x1b_ter>z");
    READ("\x1b[200~pasted\x1b_tsp;e;{\"torn\x1b[201~z"); /* an end marker inside a message still ends the paste */
    EXPECT("<paste:pasted>z");
    READ("\x1b[200~a\x1b_tsp;e;");
    for (size_t k = 0; k < TUI_MAX_MESSAGE_BYTES + 65536; k += 65536) dec_read(&t, chunk, 65536);
    CHECK(t.d.buf.len == 0);
    READ("xx\x1b\\b\x1b[201~z");
    EXPECT("<paste:ab>z");
    free(chunk);

    /* other strings keep their rules: 40 ms, then what came */
    READ("\x1b]11;rgb:0");
    dec_wait(&t, 41);
    READ("0");
    EXPECT("<r:10>0");
    READ("\x1b_");
    dec_wait(&t, 41);
    READ("a");
    EXPECT("<r:2>a");
    READ("\x1b]8;;x\x07" "a\x1b\x1b[A\x1b\x1b");
    dec_wait(&t, 50);
    EXPECT("<r:7>a<alt+up><alt+escape>");
}

/* ---------- startup probe (terminal-input.test.ts) ---------- */

static const char *const ENV[] = {"TERM_PROGRAM", "TERM", "COLORTERM", "PI_TUI_NATIVE", "TERN_TSP", "TMUX", "TMUX_PANE", "STY",
                                  "ZELLIJ", "HERDR_ENV", "HERDR_PANE_ID", "HERDR_TAB_ID", "HERDR_WORKSPACE_ID", "CMUX_WORKSPACE_ID",
                                  "CMUX_SURFACE_ID", "CMUX_REMOTE_TRANSPORT", "WMUX", "WMUX_SURFACE_ID", "DEVENV_RELOAD_FILE",
                                  "KITTY_WINDOW_ID", "KITTY_PID", "ORCA_PANE_KEY", "ORCA_WORKTREE_ID", "WT_SESSION", "GHOSTTY_RESOURCES_DIR",
                                  "WEZTERM_PANE", "ITERM_SESSION_ID", "VSCODE_PID", "ALACRITTY_WINDOW_ID", "LC_TERMINAL",
                                  "PI_FORCE_IMAGE_PROTOCOL", "OMC_TUI_NO_KITTY"};

/* exactly these `K=V` of the terminal's variables */
static void set_env(const char *vars) {
    for (size_t i = 0; i < ARRAY_LEN(ENV); i++) unsetenv(ENV[i]);
    strvec_t v = str_split(vars, " ");
    for (size_t i = 0; i < v.n; i++) {
        char *eq = strchr(v.v[i], '=');
        if (!eq) continue;
        *eq = 0;
        setenv(v.v[i], eq + 1, 1);
    }
    strvec_free(&v);
}

typedef struct {
    tui_term_t *t;
    int in[2], out[2];
    strvec_t messages;
    int settled;
} probe_t;

static void probe_message(void *ud, const char *s, size_t n) { strvec_push_own(&((probe_t *)ud)->messages, xstrndup(s, n)); }
static void probe_settled(void *ud) { ((probe_t *)ud)->settled++; }

#define QUERY "\x1b_tsp;q;{}\x1b\\"

/* a terminal on pipes that believes it is a tty */
static void probe_start(probe_t *p, const char *env, bool host) {
    set_env(env);
    memset(p, 0, sizeof *p);
    CHECK(pipe(p->in) == 0 && pipe(p->out) == 0);
    p->t = tui_term_new(p->in[0], p->out[1]);
    p->t->is_tty = true;
    if (host) tui_term_set_tsp(p->t, &(tui_term_tsp_t){QUERY, probe_message, probe_settled, p});
    tui_term_start(p->t);
}

/* everything written so far (owned) */
static char *probe_out(probe_t *p) {
    char buf[4096];
    CHECK(write(p->out[1], "\n", 1) == 1); /* never blocks on an empty pipe */
    ssize_t n = read(p->out[0], buf, sizeof buf);
    return xstrndup(buf, n > 1 ? (size_t)n - 1 : 0);
}

static void probe_reply(probe_t *p, const char *s) { CHECK(tui_term_handle_response(p->t, s, strlen(s))); }

static void probe_end(probe_t *p) {
    tui_term_free(p->t);
    for (int i = 0; i < 2; i++) {
        close(p->in[i]);
        close(p->out[i]);
    }
    strvec_free(&p->messages);
}

static bool hello_goes(const char *env) {
    probe_t p;
    probe_start(&p, env, true);
    char *out = probe_out(&p);
    bool sent = strstr(out, QUERY) != NULL;
    CHECK(sent == tui_term_hello_sent(p.t) && sent == (tui_term_tsp_blocker() == NULL));
    CHECK(!sent || strstr(out, "\x1b[?u" QUERY "\x1b[c")); /* last of the probes, right before DA1 */
    free(out);
    p.t->hello_unanswered = true; /* nothing to drain at the end */
    probe_end(&p);
    return sent;
}

#define HELLO_REPLY "\x1b_tsp;r;" HELLO "\x1b\\"
#define DA1 "\x1b[?62;4c"

static void test_probe(void) {
    probe_t p, plain;
    /* without a host not one byte changes, whatever the terminal */
    probe_start(&plain, "TERM=xterm-256color", false);
    char *want = probe_out(&plain);
    CHECK_STR(want, "\x1b[?2004h\x1b[?1007$p\x1b[?u\x1b[c\x1b[?25l");
    probe_end(&plain);
    probe_start(&p, "TERM_PROGRAM=tern", false);
    char *out = probe_out(&p);
    CHECK_STR(out, want);
    CHECK(!tui_term_hello_sent(p.t) && !tui_term_tsp_expected(p.t));
    probe_reply(&p, DA1);
    probe_reply(&p, HELLO_REPLY);
    free(out);
    free(want);
    probe_end(&p);

    CHECK(hello_goes(""));
    CHECK(!hello_goes("PI_TUI_NATIVE=0"));
    CHECK(!hello_goes("TERM_PROGRAM=tern PI_TUI_NATIVE=0"));
    CHECK(!hello_goes("TERM_PROGRAM=tern TERN_TSP=0"));
    CHECK(!hello_goes("TERN_TSP=0 PI_TUI_NATIVE=1"));
    CHECK(hello_goes("TERN_TSP=1"));
    CHECK(!hello_goes("STY=1.pts"));
    CHECK(!hello_goes("TERM=screen-256color"));
    CHECK(hello_goes("ZELLIJ=0 PI_TUI_NATIVE=1"));
    CHECK(!hello_goes("DEVENV_RELOAD_FILE=/tmp/r"));
    CHECK(hello_goes("DEVENV_RELOAD_FILE=/tmp/r PI_TUI_NATIVE=1"));
    CHECK(hello_goes("TERM_PROGRAM=Tern TERM=screen-256color")); /* a TERM it inherited */
    CHECK(!hello_goes("TERM_PROGRAM=tern HERDR_ENV=1"));
    CHECK(!hello_goes("TERM_PROGRAM=tern ZELLIJ=0"));
    CHECK(!hello_goes("TERM_PROGRAM=tern DEVENV_RELOAD_FILE=/tmp/r"));

    /* the reply before DA1: this is Tern; messages reach the host whole */
    probe_start(&p, "TERM_PROGRAM=tern TERM=xterm-256color", true);
    CHECK(tui_term_tsp_expected(p.t));
    probe_reply(&p, HELLO_REPLY);
    CHECK(p.messages.n == 1 && str_eq(p.messages.v[0], HELLO_REPLY) && p.settled == 0);
    probe_reply(&p, DA1);
    probe_reply(&p, DA1); /* a later probe's */
    CHECK(p.settled == 1 && tui_term_tsp_expected(p.t));
    CHECK(!tui_term_handle_response(p.t, "\x1b_Gi=1;OK\x1b\\", 11));
    free(probe_out(&p));
    /* closing: replies in flight are consumed behind a DA1 of its own */
    static const char late[] = "\x1b_tsp;e;{\"ev\":\"ack\",\"sf\":\"s:1\",\"s\":2}\x1b\\" "\x1b[?62;4c" "\x1b_tsp;e;{}\x1b\\";
    CHECK(write(p.in[1], late, sizeof late - 1) == (ssize_t)sizeof late - 1);
    int64_t t0 = mono_ms();
    tui_term_stop(p.t);
    int64_t took = mono_ms() - t0;
    CHECK(took >= 45 && took < 900 && p.messages.n == 1);
    out = probe_out(&p);
    CHECK(str_ends(out, "\x1b[c") && !tui_term_hello_sent(p.t));
    CHECK(write(p.in[1], "z", 1) == 1);
    char z[8];
    CHECK(read(p.in[0], z, sizeof z) == 1 && z[0] == 'z');
    free(out);
    probe_end(&p);

    /* no reply: TERM_PROGRAM=tern was inherited, the terminal loses Tern's profile */
    probe_start(&p, "TERM_PROGRAM=tern TERM=xterm-256color COLORTERM=truecolor KITTY_WINDOW_ID=1", true);
    CHECK_STR(tui_terminal_id(), "tern");
    CHECK(tui_hyperlinks_detected() && tui_tern_pane());
    probe_reply(&p, DA1);
    CHECK(p.settled == 1 && !tui_term_tsp_expected(p.t));
    CHECK_STR(tui_terminal_id(), "trueColor");
    CHECK(!tui_hyperlinks_detected() && tui_image_protocol() == TUI_IMG_SIXEL); /* DA1's attribute 4 stands */
    free(probe_out(&p));
    t0 = mono_ms();
    tui_term_stop(p.t);
    CHECK(mono_ms() - t0 < 40); /* nothing to wait for */
    out = probe_out(&p);
    CHECK(!strstr(out, "\x1b[c"));
    free(out);
    probe_end(&p);
}

#ifndef _WIN32
/* tmux: only when the hosting terminal set `@tern-tsp`, whatever PI_TUI_NATIVE says; its APC titles are off meanwhile */
static void test_probe_tmux(void) {
    char *dir = xasprintf("%s/tsp-tmux-XXXXXX", env_get("TMPDIR") ? env_get("TMPDIR") : "/tmp");
    CHECK(mkdtemp(dir) != NULL);
    char *bin = xasprintf("%s/tmux", dir), *log = xasprintf("%s/log", dir), *old = xstrdup(getenv("PATH"));
    char *script = xasprintf("#!/bin/sh\necho \"$*\" >>%s\n[ \"$3\" != @tern-tsp ] || echo \"$TSP_OPTION\"\n", log);
    CHECK(fs_write(bin, script, strlen(script)) == 0 && chmod(bin, 0755) == 0);
    char *path = xasprintf("%s:%s", dir, old);
    setenv("PATH", path, 1);
    unsetenv("TSP_OPTION");
    CHECK(!hello_goes("TMUX=/tmp/t,1,0 TMUX_PANE=%3 PI_TUI_NATIVE=1 TERM_PROGRAM=tmux"));
    unlink(log);
    setenv("TSP_OPTION", "1", 1);
    probe_t p;
    probe_start(&p, "TMUX=/tmp/t,1,0 TMUX_PANE=%3 TERM_PROGRAM=tmux", true);
    CHECK(tui_term_hello_sent(p.t) && !tui_term_tsp_expected(p.t));
    probe_reply(&p, DA1); /* tmux's own answer says nothing */
    CHECK(p.settled == 0);
    tui_term_stop(p.t);
    probe_end(&p);
    size_t n;
    char *calls = fs_read(log, &n);
    CHECK_STR(calls, "show-options -qv @tern-tsp\nset-option -p -t %3 allow-set-title off\nset-option -pu -t %3 allow-set-title\n");
    free(calls);
    setenv("PATH", old, 1);
    unlink(log);
    unlink(bin);
    rmdir(dir);
    free(path);
    free(script);
    free(old);
    free(log);
    free(bin);
    free(dir);
}
#endif

int main(void) {
    test_chunking();
    test_split();
    test_reader_bounds();
    test_shapes();
    test_repair();
    test_handshake();
    test_events();
    test_blobs();
    test_input();
    test_probe();
#ifndef _WIN32
    test_probe_tmux();
#endif
    printf("test_tsp: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
