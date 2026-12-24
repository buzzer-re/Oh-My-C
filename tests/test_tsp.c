/* test_tsp.c - the Tern Surface Protocol wire: message codec, connection, input decoding, startup probe (the cases of omp
 * packages/tui/test/native/apc.test.ts and the handshake part of host-optimistic.test.tsx) */
#include "core/core.h"
#include "core/json.h"
#include "tui/keys.h"
#include "tui/native/apc.h"
#include "tui/native/blobs.h"
#include "tui/native/connection.h"
#include "tui/term.h"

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
    CHECK_STR(q, "\x1b_tsp;q;{\"q\":\"hello\",\"v\":[1],\"app\":\"omp\",\"features\":[\"edit\",\"undo\",\"send\"],\"ver\":\"" OMC_VERSION "\"}\x1b\\");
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

int main(void) {
    test_chunking();
    test_split();
    test_reader_bounds();
    test_shapes();
    test_repair();
    test_handshake();
    test_events();
    test_blobs();
    printf("test_tsp: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
