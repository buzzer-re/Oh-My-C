/* test_persistent.c - Persistent-mode controls (behaviour pinned by omp's persistent-thinking.test.ts) */
#include "coding/dcr.h"
#include "coding/persistent.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "%s:%d: FAIL %s\n", __FILE__, __LINE__, #c); \
            failures++;                                                  \
        }                                                                \
    } while (0)

static const int64_t START = 1796875200000LL; /* Date.UTC(2026, 11, 10, 4) */
static const int64_t HOUR = 3600000;

static json_t *user(int64_t ts) {
    json_t *m = json_obj();
    json_set_str(m, "role", "user");
    json_set_str(m, "content", "Keep watching the deployment");
    json_set_int(m, "timestamp", ts);
    return m;
}

static json_t *msgs(int n, ...) {
    va_list ap;
    va_start(ap, n);
    json_t *a = json_arr();
    for (int i = 0; i < n; i++) json_push(a, user(va_arg(ap, int64_t)));
    va_end(ap);
    return a;
}

/* the ISO instants in the developer controls, space-joined */
static char *times(const json_t *messages) {
    sb_t b = SB_INIT;
    const json_t *m;
    json_arr_foreach(messages, i, m) {
        if (!str_eq(json_get_str(m, "role"), "developer")) continue;
        const char *c = json_get_str(m, "content");
        for (const char *p = c; p && *p; p++) {
            if (strlen(p) >= 24 && p[4] == '-' && p[7] == '-' && p[10] == 'T' && p[23] == 'Z') {
                if (b.len) sb_putc(&b, ' ');
                sb_appendn(&b, p, 24);
                p += 23;
            }
        }
    }
    return sb_detach(&b);
}

static ai_model_t g_model, g_unsupported;

static void models_init(void) {
    static json_t *th, *th2, *raw, *raw2;
    th = json_parse_str("{\"mode\":\"effort\",\"efforts\":[\"low\",\"medium\",\"high\",\"xhigh\",\"max\",\"persistent\"],"
                        "\"effortMap\":{\"persistent\":\"disabled\"}}");
    th2 = json_parse_str("{\"mode\":\"effort\",\"efforts\":[\"low\",\"medium\",\"high\",\"xhigh\",\"max\"]}");
    raw = json_obj();
    raw2 = json_obj();
    g_model = (ai_model_t){.raw = raw, .id = "gpt-6.3-astra", .provider = "openai-codex", .api = "openai-codex-responses",
                           .reasoning = true, .thinking = th};
    g_unsupported = g_model;
    g_unsupported.id = "gpt-6.2-astra";
    g_unsupported.thinking = th2;
    g_unsupported.raw = raw2;
}

static ai_stream_opts_t opts(ai_effort_t e, const char *sid) {
    ai_stream_opts_t o;
    ai_stream_opts_init(&o);
    o.reasoning = e;
    o.session_id = sid;
    return o;
}

static json_t *send(persist_t *p, const json_t *m, int64_t now) {
    ai_stream_opts_t o = opts(EFFORT_PERSISTENT, "root");
    json_t *r = persist_transform(p, m, &g_model, &o, START, 0, now);
    return r ? r : json_clone(m);
}

static bool same(const json_t *a, const json_t *b) {
    char *x = json_dump(a, 0), *y = json_dump(b, 0);
    bool eq = str_eq(x, y);
    free(x);
    free(y);
    return eq;
}

static void check_times(const json_t *m, const char *want) {
    char *t = times(m);
    if (!str_eq(t, want)) fprintf(stderr, "times: got \"%s\", want \"%s\"\n", t, want);
    CHECK(str_eq(t, want));
    free(t);
}

/* retries and earlier requests stay byte-stable, the deadline renews from the actual wake and comes back after
 * compaction */
static void test_stable_and_renewal(void) {
    persist_t *p = persist_new(true);
    json_t *first = msgs(1, START), *extended = msgs(2, START, START + 1000);
    json_t *initial = send(p, first, START + 500);
    check_times(initial, "2026-12-10T04:00:00.500Z 2026-12-11T04:00:00.000Z");
    const char *c = json_get_str(json_at(initial, 1), "content");
    CHECK(c && str_starts(c, "Persistent mode is active until disabled."));
    CHECK(json_get_bool(json_at(initial, 1), "synthetic", false));
    json_t *retry = send(p, first, START + 3000);
    CHECK(same(retry, initial));
    json_t *next = send(p, extended, START + 11 * HOUR);
    CHECK(json_len(next) == 4 && same(json_at(next, 1), json_at(initial, 1)));
    check_times(next, "2026-12-10T04:00:00.500Z 2026-12-11T04:00:00.000Z 2026-12-10T15:00:00.000Z");
    c = json_get_str(json_at(next, 3), "content");
    CHECK(c && str_starts(c, "Current time: ")); /* a clock reminder alone */
    json_t *prefix = persist_replay_prefix(p, extended, 2, &g_model);
    CHECK(prefix && json_len(prefix) == 3 && same(json_at(prefix, 1), json_at(initial, 1)));
    int64_t wake = START + 26 * HOUR;
    json_t *woke = msgs(3, START, START + 1000, wake);
    json_t *renewed = send(p, woke, wake);
    check_times(renewed, "2026-12-10T04:00:00.500Z 2026-12-11T04:00:00.000Z 2026-12-10T15:00:00.000Z "
                         "2026-12-11T06:00:00.000Z 2026-12-12T06:00:00.000Z");
    json_t *compacted_in = msgs(1, wake);
    json_t *compacted = send(p, compacted_in, wake + 1000);
    check_times(compacted, "2026-12-11T06:00:01.000Z 2026-12-12T06:00:00.000Z");
    json_t *all[] = {first, extended, initial, retry, next, prefix, woke, renewed, compacted_in, compacted};
    for (size_t i = 0; i < sizeof all / sizeof *all; i++) json_free(all[i]);
    persist_free(p);
}

/* a fixed catalog budget holds across requests; a new run gets a fresh deadline */
static void test_fixed_budget(void) {
    persist_t *p = persist_new(true);
    ai_model_t fixed = g_model;
    fixed.raw = json_parse_str("{\"persistentTurnBudget\":{\"budgetSeconds\":30}}");
    ai_stream_opts_t o = opts(EFFORT_PERSISTENT, "root");
    json_t *first = msgs(1, START), *extended = msgs(2, START, START + 1000);
    json_t *initial = persist_transform(p, first, &fixed, &o, START, 0, START);
    check_times(initial, "2026-12-10T04:00:00.000Z 2026-12-10T04:00:30.000Z");
    json_t *late = persist_transform(p, extended, &fixed, &o, START, 0, START + HOUR);
    check_times(late, "2026-12-10T04:00:00.000Z 2026-12-10T04:00:30.000Z 2026-12-10T05:00:00.000Z");
    json_t *next = persist_transform(p, extended, &fixed, &o, START + HOUR, 0, START + HOUR);
    char *t = times(next);
    CHECK(str_ends(t, "2026-12-10T05:00:30.000Z"));
    free(t);
    json_t *all[] = {first, extended, initial, late, next, fixed.raw};
    for (size_t i = 0; i < sizeof all / sizeof *all; i++) json_free(all[i]);
    persist_free(p);
}

/* the runtime deadline is never extended, and a subagent gets no time budget of its own */
static void test_deadlines(void) {
    persist_t *root = persist_new(true), *child = persist_new(false);
    ai_stream_opts_t o = opts(EFFORT_PERSISTENT, "root");
    json_t *first = msgs(1, START);
    json_t *r = persist_transform(root, first, &g_model, &o, START, START + 5000, START);
    check_times(r, "2026-12-10T04:00:00.000Z 2026-12-10T04:00:05.000Z");
    json_t *c = persist_transform(child, first, &g_model, &o, START, 0, START);
    check_times(c, "2026-12-10T04:00:00.000Z");
    json_free(r);
    json_free(c);
    json_free(first);
    persist_free(root);
    persist_free(child);
}

/* an active mode retires once; no clock leaks into unsupported models or another session */
static void test_retire(void) {
    persist_t *p = persist_new(true);
    json_t *first = msgs(1, START), *extended = msgs(2, START, START + 1000);
    ai_stream_opts_t ordinary = opts(EFFORT_MAX, "root"), forced = opts(EFFORT_PERSISTENT, "root");
    forced.force_reasoning_off = true;
    CHECK(!persist_transform(p, first, &g_model, &ordinary, START, 0, START));
    CHECK(!persist_transform(p, first, &g_model, &forced, START, 0, START));
    json_t *initial = send(p, first, START);
    json_t *off = persist_transform(p, extended, &g_model, &ordinary, START, 0, START + HOUR);
    CHECK(off && json_len(off) == 4 && str_eq(json_get_str(json_at(off, 3), "role"), "developer"));
    CHECK(off && str_eq(json_get_str(json_at(off, 3), "content"),
                        "Persistent mode is disabled. Its instructions and task deadline no longer apply."));
    char *a = times(off), *b = times(initial);
    CHECK(str_eq(a, b));
    free(a);
    free(b);
    json_t *again = persist_transform(p, extended, &g_model, &ordinary, START, 0, START + 2 * HOUR);
    CHECK(again && same(again, off));
    ai_stream_opts_t other = opts(EFFORT_MAX, "other");
    CHECK(!persist_transform(p, first, &g_model, &other, START, 0, START));
    ai_stream_opts_t on = opts(EFFORT_PERSISTENT, "root");
    CHECK(!persist_transform(p, first, &g_unsupported, &on, START, 0, START));
    json_t *all[] = {first, extended, initial, off, again};
    for (size_t i = 0; i < sizeof all / sizeof *all; i++) json_free(all[i]);
    persist_free(p);
}

/* side requests replay the still-anchored controls up to their first own message, then switch the mode off; a cut
 * history keeps the controls it still anchors; a date/cwd reminder at the tail rides on the call only */
static void test_side_and_cut(void) {
    persist_t *p = persist_new(true);
    json_t *first = msgs(1, START), *extended = msgs(2, START, START + 1000);
    json_t *r1 = send(p, first, START);
    json_t *sent = send(p, extended, START + HOUR);
    /* a side request after a branch switch, before the next main turn */
    json_t *switched = msgs(3, START, START + 7000, START + 8000);
    json_set_bool(json_at(switched, 2), PERSIST_SIDE_START_KEY, true);
    json_t *side = persist_replay_side(p, switched, &g_model, "root");
    CHECK(side && json_len(side) == 5);
    CHECK(side && same(json_at(side, 1), json_at(sent, 1)));
    CHECK(side && str_eq(json_get_str(json_at(side, 3), "content"),
                         "Persistent mode is disabled. Its instructions and task deadline no longer apply."));
    CHECK(side && json_get_int(json_at(side, 3), "timestamp", 0) == START + 8000);
    CHECK(!persist_replay_side(p, switched, &g_model, "other"));
    /* the main turn keeps the controls the rewritten history still anchors */
    json_t *rewritten = msgs(2, START, START + 5000);
    json_t *after = send(p, rewritten, START + 3 * HOUR);
    CHECK(json_len(after) >= 3 && same(json_at(after, 1), json_at(sent, 1)));
    /* a trailing date/cwd control is not an anchor: the new control goes before it */
    persist_t *q = persist_new(true);
    json_t *with_dcr = msgs(1, START);
    json_t *ctl = json_obj();
    json_set_str(ctl, "role", "developer");
    json_set_str(ctl, "content", "dcr");
    json_set_bool(ctl, "_dcrControl", true);
    json_push(with_dcr, ctl);
    CHECK(dcr_is_control(ctl));
    json_t *dq = send(q, with_dcr, START);
    CHECK(json_len(dq) == 3 && str_eq(json_get_str(json_at(dq, 2), "content"), "dcr"));
    json_t *all[] = {first, extended, r1, sent, switched, side, rewritten, after, with_dcr, dq};
    for (size_t i = 0; i < sizeof all / sizeof *all; i++) json_free(all[i]);
    persist_free(p);
    persist_free(q);
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    char *home = xasprintf("%s/omc-test-persistent-%d", tmp && *tmp ? tmp : "/tmp", (int)getpid());
    setenv("HOME", home, 1);
    setenv("OMC_CODING_AGENT_DIR", home, 1);
    models_init();
    test_stable_and_renewal();
    test_fixed_budget();
    test_deadlines();
    test_retire();
    test_side_and_cut();
    printf("%s\n", failures ? "FAILED" : "ok");
    free(home);
    return failures ? 1 : 0;
}
