/* fuzz_tsp - what a terminal can send: the input decoder with Tern Surface Protocol messages in it (src/tui/keys.c), the
 * message codec and the connection behind it (src/tui/native/{apc,connection}.c), then the encoder on the same bytes.
 * Input: <mode byte><chunk byte><terminal input>.
 * Properties: the decoder consumes everything once its timers ran and holds no more than its bounds; whatever is encoded
 * comes back byte for byte through the reader, in chunks that split no code point and never start like a parameter. */
#include "core/core.h"
#include "tui/keys.h"
#include "tui/native/apc.h"
#include "tui/native/blobs.h"
#include "tui/native/connection.h"
#include "fuzz.h"

FUZZ_SETUP {}

typedef struct {
    int64_t now;
    tsp_conn_t *c;
    size_t written, limit;
    tsp_reader_t reader;
    sb_t joined;
    int whole;
} fuzz_io_t;

static int64_t io_now(void *ud) { return ((fuzz_io_t *)ud)->now; }

static void io_write(void *ud, const char *s, size_t n) {
    fuzz_io_t *f = ud;
    f->written += n;
    tsp_raw_t m;
    FUZZ_ASSERT(tsp_split(s, n, &m)); /* one whole APC string a call */
    FUZZ_ASSERT(!memchr(s + 1, '\x1b', n - 3));
}

static void on_message(void *ud, const char *verb, const json_t *body) {
    FUZZ_ASSERT(json_is_obj(body) && (*verb == 'e' || *verb == 'r'));
}

static void check_chunk(void *ud, const char *s, size_t n) {
    fuzz_io_t *f = ud;
    tsp_raw_t m, w;
    const char *v;
    size_t vn;
    FUZZ_ASSERT(tsp_split(s, n, &m));
    if (f->limit && tsp_param(&m, "c", &v, &vn)) {
        for (size_t at = 0, k = 0; at < m.params_n; at++) /* c and m only: nothing of the body was read as one */
            if (m.params[at] == ';') FUZZ_ASSERT(++k <= 2);
        FUZZ_ASSERT(!m.body_n || ((unsigned char)m.body[0] & 0xc0) != 0x80);
    }
    if (!tsp_reader_feed(&f->reader, &m, &w)) return;
    f->whole++;
    sb_appendn(&f->joined, w.body, w.body_n);
}

FUZZ_ENTRY {
    if (size > 1 << 18) return 0;
    unsigned mode = fuzz_byte(&data, &size), step = fuzz_byte(&data, &size);
    fuzz_io_t f = {.now = 1000};
    tsp_io_t io = {io_write, io_now, &f};
    f.c = tsp_conn_new(&io, mode & 1, 80, mode & 2);
    tsp_conn_listen(f.c, on_message, &f);
    char id[65];
    tsp_blob_register("abc", 3, "image/png", id);
    strvec_t ids = {0};
    strvec_push(&ids, id);
    if (mode & 1) (void)tsp_conn_ensure_blobs(f.c, &ids);

    tui_keydec_t d;
    tui_keydec_init(&d);
    d.inband = mode & 4;
    size_t chunk = step ? step : size ? size : 1;
    tui_key_t k;
    for (size_t i = 0; i < size; i += chunk) {
        tui_keydec_feed(&d, (const char *)data + i, MIN(chunk, size - i));
        while (tui_keydec_next(&d, &k, f.now)) {
            if (k.kind == TUI_KEY_RESPONSE) (void)tsp_conn_feed(f.c, k.text, k.text_len);
            tui_key_free(&k);
        }
        if (mode & 8) f.now += (mode >> 4) * 7;
        (void)tsp_conn_tick(f.c);
        FUZZ_ASSERT(d.buf.len <= TUI_MAX_MESSAGE_BYTES + chunk && f.written <= size * 64 + 4096);
    }
    for (int i = 0; i < 400000 && tui_keydec_timeout_ms(&d, f.now) >= 0; i++) { /* every held sequence resolves */
        f.now += tui_keydec_timeout_ms(&d, f.now);
        while (tui_keydec_next(&d, &k, f.now)) tui_key_free(&k);
    }
    FUZZ_ASSERT(d.in_paste || d.msg.discard || d.buf.len == d.pos);
    tui_keydec_free(&d);
    tsp_conn_free(f.c);
    strvec_free(&ids);

    /* out: any bytes become a body the reader joins back to what was sent */
    size_t n = size;
    char *fixed = tsp_json_repair((const char *)data, size, &n);
    const char *body = fixed ? fixed : (const char *)data;
    FUZZ_ASSERT(utf8_valid(body, n) && !memchr(body, '\x1b', n));
    size_t again;
    char *twice = tsp_json_repair(body, n, &again);
    FUZZ_ASSERT(!twice || (again == n && !memcmp(twice, body, n)));
    free(twice);
    f.limit = 1 + step;
    tsp_raw_t lead = {0};
    char *probe = xasprintf("\x1b_tsp;f;%.*s\x1b\\", (int)MIN(n, 65536), body);
    if (n && n <= 65536 && strlen(probe) == n + 10 && tsp_split(probe, n + 10, &lead) && !lead.params_n) {
        /* a body of ours starts `{`, never like a parameter */
        tsp_encode("f", NULL, body, n, f.limit, check_chunk, &f);
        FUZZ_ASSERT(f.whole == 1 && f.joined.len == n && !memcmp(f.joined.s, body, n));
        FUZZ_ASSERT(f.reader.n == 0 && f.reader.bytes == 0);
    }
    free(probe);
    tsp_reader_clear(&f.reader);
    sb_free(&f.joined);
    free(fixed);
    return 0;
}
