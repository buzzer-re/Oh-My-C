/* test_tray.c - the subagents' tray: what omp's test/tray.test.ts pins of the cards' order, words and clocks, the closer look, the Tape and the
 * main agent's state, and the text helpers behind them. */
#include "coding/agentcalls.h"
#include "modes/tray.h"
#include "ui/cardtext.h"

static int failures;
#define CHECK(cond, ...)                                 \
    do {                                                 \
        if (!(cond)) {                                   \
            fprintf(stderr, "%s:%d: ", __func__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                \
            fputc('\n', stderr);                         \
            failures++;                                  \
        }                                                \
    } while (0)

/* one agent of a fleet: `status` of the registry, `run` of its latest run (NULL: none known) */
static json_t *agent(json_t *fleet, const char *id, const char *status, const char *run, int64_t created) {
    json_t *a = json_obj(), *calls = json_obj();
    json_set_str(a, "id", id);
    json_set_str(a, "status", status);
    json_set_str(a, "type", "task");
    json_set_int(a, "createdAt", created);
    json_set_int(a, "lastActivity", run ? 50000 : created);
    json_set_bool(a, "live", str_eq(status, "running"));
    json_set_bool(a, "openable", true);
    json_set(calls, "recent", json_arr());
    json_set(a, "calls", calls);
    if (run) {
        json_set_str(a, "run", run);
        json_set_int(a, "durationMs", 1000);
        json_set(a, "task", json_str_own(xasprintf("%s work", id)));
    }
    json_push(fleet, a);
    return a;
}

static void job(json_t *a, const char *status, bool consumed) {
    json_set_str(a, "job", status);
    json_set_bool(a, "consumed", consumed);
}

static json_t *call(const char *tool, const char *args, const char *key) {
    json_t *c = json_obj();
    json_set_str(c, "tool", tool);
    if (args) json_set_str(c, "args", args);
    if (key) json_set_str(c, "key", key);
    return c;
}

/* the cards as `ref:status`, joined */
static char *cards(tray_memory_t *m, const json_t *fleet, bool *quiet) {
    bool q;
    json_t *items = tray_items(m, fleet, true, 60000, quiet ? quiet : &q), *f;
    sb_t b = SB_INIT;
    json_arr_foreach(items, i, f) sb_appendf(&b, "%s%s:%s", i ? " " : "", json_get_str(f, "ref"), json_get_str(f, "status"));
    json_free(items);
    return sb_detach(&b);
}

static void expect(tray_memory_t *m, const json_t *fleet, const char *want, bool want_quiet) {
    bool quiet;
    char *got = cards(m, fleet, &quiet);
    CHECK(!strcmp(got, want) && quiet == want_quiet, "cards %s (quiet %d), wanted %s (%d)", got, quiet, want, want_quiet);
    free(got);
}

static void test_order(void) {
    tray_memory_t *m = tray_memory_new();
    json_t *fleet = json_arr();
    json_set_bool(agent(fleet, "Queued", "running", "active", 0), "queued", true);
    agent(fleet, "Running", "running", "active", 0);
    job(agent(fleet, "Unread", "idle", "completed", 3), "completed", false);
    job(agent(fleet, "Delivered", "idle", "completed", 2), "completed", true);
    agent(fleet, "Inline", "idle", "failed", 1);
    agent(fleet, "Woken", "running", NULL, 0); /* a message woke it: the registry alone knows */
    expect(m, fleet, "Woken:running Running:running Queued:queued Unread:done done:done", false);
    bool q;
    json_t *items = tray_items(m, fleet, true, 60000, &q);
    const json_t *done = json_at(items, 4);
    CHECK(json_get_int(done, "count", 0) == 2 && str_eq(json_get_str(done, "names"), "Delivered, Inline"), "done card %s", json_get_str(done, "names"));
    CHECK(str_eq(json_get_str(done, "aria"), "2 done, finished and delivered, Delivered, Inline"), "aria %s", json_get_str(done, "aria"));
    json_free(items);
    items = tray_items(m, fleet, false, 60000, &q); /* display.pinnedAgents: off */
    CHECK(!json_len(items) && q, "agents hidden");
    json_free(items);
    json_free(fleet);
    tray_memory_free(m);

    /* a change of state moves a card once: failed, live newest first, done in spawn order */
    m = tray_memory_new();
    fleet = json_arr();
    json_t *a = agent(fleet, "A", "running", "active", 1);
    job(agent(fleet, "B", "idle", "failed", 2), "failed", false);
    agent(fleet, "C", "running", "active", 3);
    expect(m, fleet, "B:failed C:running A:running", false);
    json_set_str(a, "status", "idle");
    json_set_str(a, "run", "completed");
    job(a, "completed", false);
    expect(m, fleet, "B:failed C:running A:done", false);
    tray_memory_dismiss(m, "B");
    expect(m, fleet, "C:running A:done done:done", false);
    json_free(fleet);
    tray_memory_free(m);
}

static void test_quiet(void) {
    tray_memory_t *m = tray_memory_new();
    json_t *fleet = json_arr();
    for (int i = 0; i < 60; i++) {
        char id[16];
        snprintf(id, sizeof id, "Agent%d", i);
        agent(fleet, id, "idle", NULL, i);
    }
    bool quiet;
    json_t *items = tray_items(m, fleet, true, 60000, &quiet);
    const json_t *done = json_at(items, 48), *entries = json_get_arr(done, "entries");
    CHECK(quiet && json_len(items) == 49, "%zu cards", json_len(items));
    CHECK(str_eq(json_get_str(json_at(items, 0), "ref"), "Agent12") && str_eq(json_get_str(json_at(items, 47), "ref"), "Agent59"), "spawn order");
    CHECK(str_eq(json_get_str(done, "name"), "12 more done") && json_len(entries) == 12 && str_eq(json_get_str(json_at(entries, 0), "id"), "Agent11"),
          "the earlier ones, newest first");
    json_free(items);
    tray_memory_dismiss(m, "Agent59"); /* reachable in the done card, and the next one gets its room */
    items = tray_items(m, fleet, true, 60000, &quiet);
    CHECK(json_len(items) == 49 && str_eq(json_get_str(json_at(items, 0), "ref"), "Agent11") && str_eq(json_get_str(json_at(items, 47), "ref"), "Agent58"),
          "dismissed card");
    json_free(items);
    json_free(fleet);
    tray_memory_free(m);

    /* a reopened killed agent stays stopped; it is forgotten once it runs again */
    m = tray_memory_new();
    fleet = json_arr();
    json_t *seen = agent(fleet, "Seen", "aborted", NULL, 1);
    agent(fleet, "Kept", "idle", NULL, 2);
    expect(m, fleet, "Kept:done Seen:stopped", true);
    json_set_str(seen, "status", "idle");
    expect(m, fleet, "Kept:done Seen:stopped", true);
    json_free(fleet);
    tray_memory_free(m);
}

static const json_t *only(json_t *items, const char *ref) {
    const json_t *f;
    json_arr_foreach(items, i, f) if (str_eq(json_get_str(f, "ref"), ref)) return f;
    return NULL;
}

static void test_faces(void) {
    tray_memory_t *m = tray_memory_new();
    json_t *fleet = json_arr(), *fresh = agent(fleet, "Fresh", "idle", "completed", 30), *said = json_arr();
    json_push_str(said, "**Checker:** `\xe2\x9c\x93 wrapper passes` (exit 0)");
    json_set(fresh, "said", said);
    json_set_int(fresh, "durationMs", 30000);
    json_set_int(fresh, "tools", 6);
    json_set_int(fresh, "contextTokens", 22000);
    json_set_int(fresh, "contextWindow", 100000);
    json_set_num(fresh, "cost", 0.12);
    json_set_str(fresh, "runModel", "claude-opus-4-5");
    json_set_str(fresh, "runLevel", "high");
    json_set_str(fresh, "model", "gpt-5.5"); /* switched after the run: a settled card names what it ran on */
    json_set_str(fresh, "level", "low");
    job(fresh, "completed", true);
    json_t *broke = agent(fleet, "Broke", "idle", "failed", 20);
    job(broke, "failed", true);
    json_set_str(broke, "error", "\nerror[E0425] cpu.rs:652\n-->");
    json_t *old = agent(fleet, "Restored", "parked", NULL, 10);
    json_set_str(old, "activity", "```\n- **`NOTES.md`:** it now records the run\n```");
    json_set_str(old, "type", "m2");
    bool quiet;
    json_t *items = tray_items(m, fleet, true, 60000, &quiet);
    const json_t *f = only(items, "Fresh");
    CHECK(quiet && str_eq(json_get_str(f, "text"), "Checker: \xe2\x9c\x93 wrapper passes (exit 0)"), "text %s", json_get_str(f, "text"));
    CHECK(str_eq(json_get_str(f, "stats"), "22% \xc2\xb7 $0.120") && json_get_int(f, "duration", 0) == 30000 && json_get_bool(f, "look", false), "stats %s",
          json_get_str(f, "stats"));
    CHECK(str_eq(json_get_str(f, "model"), "claude-opus-4-5 \xc2\xb7 high"), "model %s", json_get_str(f, "model"));
    f = only(items, "Broke");
    CHECK(str_eq(json_get_str(f, "why"), "error[E0425] cpu.rs:652") && str_eq(json_get_str(f, "text"), "error[E0425] cpu.rs:652"), "why %s", json_get_str(f, "why"));
    f = only(items, "Restored");
    CHECK(str_eq(json_get_str(f, "aria"), "Restored, m2, done, NOTES.md: it now records the run") && !json_get(f, "tools") && !json_get(f, "duration") &&
              !*json_get_str(f, "stats") && !json_get_bool(f, "look", true),
          "nothing unknown is shown: %s", json_get_str(f, "aria"));
    json_free(items);
    json_free(fleet);
    tray_memory_free(m);
}

/* what a running card says and the clocks it keeps */
static void test_running(void) {
    tray_memory_t *m = tray_memory_new();
    json_t *fleet = json_arr(), *a = agent(fleet, "Scout", "running", "active", 0), *calls = json_get_obj(a, "calls");
    json_t *last = call("edit", "src/norm.py, ~/lib/test_norm.py", "path"), *recent = json_arr();
    json_set_str(last, "intent", "Fixing the norm");
    json_set_int(last, "added", 42);
    json_set_int(last, "removed", 12);
    json_set_int(last, "endMs", 30000);
    json_push(recent, last);
    json_set_str(a, "model", "gpt-5.5");
    json_set_str(a, "level", "low");
    json_set_int(a, "tools", 6);
    struct {
        const char *what, *doing;
        json_t *current, *writing;
    } const cases[] = {
        {"nothing yet", "Thinking", NULL, NULL},
        {"its last call", "Edit norm.py, test_norm.py +42 \xe2\x88\x92" "12", NULL, NULL},
        {"the call it writes", "Write test_norm.py", NULL, call("write", "tests/test_norm.py", "path")},
        {"a pattern is no path", "Ast grep fn $A($$$)", call("ast_grep", "fn $A($$$)", "pattern"), NULL},
        {"what runs outranks what streams", "Bash bun test test/norm.test.ts", call("bash", "bun test test/norm.test.ts", "command"),
         call("write", "tests/test_norm.py", "path")},
    };
    bool quiet;
    for (size_t i = 0; i < ARRAY_LEN(cases); i++) {
        if (i == 1) json_set(calls, "recent", recent);
        json_del(calls, "current");
        json_del(calls, "writing");
        if (cases[i].current) json_set(calls, "current", cases[i].current);
        if (cases[i].writing) json_set(calls, "writing", cases[i].writing);
        json_t *items = tray_items(m, fleet, true, 60000, &quiet);
        char *doing = tray_doing_text(json_at(items, 0));
        CHECK(!strcmp(doing, cases[i].doing), "%s: %s", cases[i].what, doing);
        CHECK(str_eq(json_get_str(json_at(items, 0), "model"), "gpt-5.5 \xc2\xb7 low"), "model");
        free(doing);
        json_free(items);
    }
    /* the closer look has room for intents, and ends with the call it is inside; five calls at most */
    json_t *run = call("bash", "make", "command");
    json_set_int(run, "startMs", 54999);
    json_set(calls, "current", run);
    json_t *d = tray_agent_detail(a, 60000);
    const json_t *tail = json_get_arr(d, "tail");
    CHECK(json_len(tail) == 2 && str_eq(json_get_str(json_at(tail, 0), "text"), "Fixing the norm") && str_eq(json_get_str(json_at(tail, 1), "state"), "run") &&
              json_get_int(json_at(tail, 1), "age", 0) == 5001,
          "tail");
    CHECK(str_eq(json_get_str(d, "task"), "Scout work"), "task %s", json_get_str(d, "task"));
    json_free(d);
    d = tray_agent_detail(a, 59999);
    CHECK(!json_get(json_at(json_get_arr(d, "tail"), 1), "age"), "no age up to five seconds");
    json_free(d);

    /* `acted` moves only when a later call starts or it settles; the run's clock stays */
    json_t *items = tray_items(m, fleet, true, 60000, &quiet);
    CHECK(json_get_int(json_at(items, 0), "acted", 0) == 59000 && json_get_int(json_at(items, 0), "start", 0) == 59000, "acted %lld",
          (long long)json_get_int(json_at(items, 0), "acted", 0));
    json_free(items);
    json_set_int(run, "startMs", 70000);
    json_set_int(a, "durationMs", 99);
    items = tray_items(m, fleet, true, 80000, &quiet);
    CHECK(json_get_int(json_at(items, 0), "acted", 0) == 70000 && json_get_int(json_at(items, 0), "start", 0) == 59000, "a later call");
    json_free(items);
    json_set_str(run, "tool", "wait");
    items = tray_items(m, fleet, true, 80000, &quiet);
    CHECK(json_get_bool(json_at(items, 0), "waiting", false) && strstr(json_get_str(json_at(items, 0), "aria"), "Scout, task, waiting, Wait"), "aria %s",
          json_get_str(json_at(items, 0), "aria"));
    json_free(items);
    json_free(fleet);
    tray_memory_free(m);
}

static void check_span(const json_t *lane, size_t i, int64_t t0, int64_t t1, const char *state, const char *label, const char *file) {
    const json_t *s = json_at(json_get_arr(lane, "spans"), i);
    CHECK(json_get_int(s, "t0", 0) == t0 && json_get_int(s, "t1", 0) == t1 && str_eq(json_get_str(s, "state"), state) && str_eq(json_get_str(s, "label"), label) &&
              str_eq(json_get_str(json_get_obj(s, "target"), "value"), file),
          "span %zu: %lld-%lld %s %s", i, (long long)json_get_int(s, "t0", 0), (long long)json_get_int(s, "t1", 0), json_get_str(s, "state"),
          json_get_str(s, "label") ? json_get_str(s, "label") : "(none)");
}

/* each call from its start to its end, the result, and a job's life */
static void test_tape(void) {
    tray_memory_t *m = tray_memory_new();
    json_t *fleet = json_arr(), *a = agent(fleet, "Scout", "running", "active", 1), *calls = json_get_obj(a, "calls"), *jobs = json_arr(), *j = json_obj();
    json_set_str(j, "id", "bg_1");
    json_set_str(j, "type", "bash");
    json_set_str(j, "label", "bg_1");
    json_set_str(j, "status", "running");
    json_set_str(j, "command", "cargo build");
    json_set_int(j, "startedAt", 12000);
    json_push(jobs, j);
    bool quiet;
    json_t *now = call("read", "src/a.ts", "path"), *ended, *recent;
    json_set_int(now, "startMs", 11000);
    json_set(calls, "current", now);
    json_set_int(a, "durationMs", 0);
    json_free(tray_items(m, fleet, true, 10000, &quiet));
    recent = json_arr(); /* a call that ended between two builds, never seen running, then the first one */
    ended = call("edit", "src/a.ts", "path");
    json_set_int(ended, "endMs", 22000);
    json_set_bool(ended, "isError", true);
    json_push(recent, ended);
    ended = call("read", "src/a.ts", "path");
    json_set_int(ended, "endMs", 15000);
    json_push(recent, ended);
    json_set(calls, "recent", recent);
    now = call("bash", "rm -rf build", "command");
    json_set_int(now, "startMs", 24000);
    json_set(calls, "current", now);
    json_set_int(a, "durationMs", 20000);
    json_t *items = tray_items(m, fleet, true, 30000, &quiet), *t = tray_tape(m, fleet, jobs, items, 30000);
    const json_t *lanes = json_get_arr(t, "lanes");
    CHECK(json_get_int(t, "start", 0) == 10000 && json_len(lanes) == 2, "start %lld", (long long)json_get_int(t, "start", 0));
    check_span(json_at(lanes, 0), 0, 11000, 15000, "ok", "Read a.ts", "src/a.ts");
    check_span(json_at(lanes, 0), 1, 15000, 22000, "err", "Edit a.ts", "src/a.ts");
    check_span(json_at(lanes, 0), 2, 24000, 0, "run", "Bash rm -rf build", NULL);
    check_span(json_at(lanes, 1), 0, 12000, 0, "run", "cargo build", NULL);
    CHECK(str_eq(json_get_str(json_at(lanes, 1), "meta"), "bg_1 \xc2\xb7 bash"), "job meta");
    json_free(items);
    json_free(t);
    /* done: the open call ends with the run, the result closes the lane, which moves behind what still runs */
    json_set_str(a, "status", "idle");
    json_set_str(a, "run", "completed");
    json_del(calls, "current");
    json_set_int(a, "lastActivity", 40000);
    json_set_int(a, "durationMs", 30000);
    job(a, "completed", false);
    json_set_str(j, "status", "failed");
    json_set_str(j, "error", "boom");
    json_set_int(j, "endedAt", 35000);
    agent(fleet, "Live", "running", "active", 2);
    items = tray_items(m, fleet, true, 41000, &quiet);
    t = tray_tape(m, fleet, jobs, items, 41000);
    lanes = json_get_arr(t, "lanes");
    CHECK(str_eq(json_get_str(json_at(lanes, 0), "ref"), "bg_1") && str_eq(json_get_str(json_at(lanes, 1), "ref"), "Live") &&
              str_eq(json_get_str(json_at(lanes, 2), "ref"), "Scout"),
          "lane order");
    check_span(json_at(lanes, 0), 0, 12000, 35000, "err", "cargo build: boom", NULL);
    check_span(json_at(lanes, 2), 2, 22000, 40000, "ok", "Done: Scout work", NULL); /* from the last end that was seen */
    check_span(json_at(lanes, 2), 3, 24000, 40000, "ok", "Bash rm -rf build", NULL);
    json_set_bool(j, "consumed", true);
    json_free(t);
    t = tray_tape(m, fleet, jobs, items, 41000);
    CHECK(json_len(json_get_arr(t, "lanes")) == 2, "a delivered job leaves");
    json_free(t);
    json_free(items);
    json_free(jobs);
    json_free(fleet);
    tray_memory_free(m);
}

static void test_main_agent(void) {
    tray_main_t m = {0};
    json_t *fleet = json_arr(), *a;
#define STATE(want) CHECK(!strcmp(tray_main_state(&m, fleet), want), "main %s, wanted %s", tray_main_state(&m, fleet), want)
    STATE("idle");
    tray_main_event(&m, AGENT_EV_AGENT_START, NULL, NULL, fleet);
    STATE("working");
    tray_main_event(&m, AGENT_EV_TOOL_START, "w1", "wait", fleet);
    STATE("waiting");
    tray_main_event(&m, AGENT_EV_TOOL_END, "w1", NULL, fleet); /* a wait returns at intervals: the model mostly waits again */
    STATE("waiting");
    tray_main_event(&m, AGENT_EV_TOOL_START, "b1", "bash", fleet);
    STATE("working");
    tray_main_event(&m, AGENT_EV_TOOL_START, "w2", "wait", fleet);
    tray_main_event(&m, AGENT_EV_TOOL_END, "w2", NULL, fleet);
    STATE("working");
    tray_main_event(&m, AGENT_EV_TOOL_END, "b1", NULL, fleet);
    STATE("working");
    CHECK(!tray_main_event(&m, AGENT_EV_TOOL_END, "b1", NULL, fleet), "an end nobody waited for");
    tray_main_event(&m, AGENT_EV_TOOL_START, "t1", "task", fleet);
    a = agent(fleet, "Inline", "running", "active", 1);
    json_set_str(a, "parentToolCallId", "t1");
    STATE("waiting"); /* the call returns only when its agent does */
    json_set_str(a, "jobId", "Inline");
    STATE("working"); /* one that only spawned it */
    tray_main_event(&m, AGENT_EV_AGENT_END, NULL, NULL, fleet);
    STATE("idle");
    json_free(fleet);
    strvec_free(&m.ids);
    strvec_free(&m.tools);
}

static void test_text(void) {
    static const char *const PLAIN[][2] = {
        {"**Checker:** `\xe2\x9c\x93 wrapper passes` (exit 0)\xe2\x80\xa6", "Checker: \xe2\x9c\x93 wrapper passes (exit 0)\xe2\x80\xa6"},
        {"- **`NOTES.md`:** it now records\xe2\x80\xa6", "NOTES.md: it now records\xe2\x80\xa6"},
        {"```ts\nconst job_manager_api = 1;\n```", "const job_manager_api = 1;"},
        {"---\n> ## [Results](https://x.test) are _in_", "Results are in"},
        {"* * *\n1. [x] done", "done"},
        {"a __b__ c_d_e *f*", "a b c_d_e f"},
        {"", ""},
    };
    for (size_t i = 0; i < ARRAY_LEN(PLAIN); i++) {
        char *got = card_plain_line(PLAIN[i][0]);
        CHECK(!strcmp(got, PLAIN[i][1]), "plain line %zu: %s", i, got);
        free(got);
    }
    char *r = card_report_line("## Files changed\n\nRewrote the parser.");
    CHECK(!strcmp(r, "Rewrote the parser."), "report %s", r);
    free(r);
    r = card_report_line("## Only a heading");
    CHECK(!strcmp(r, "Only a heading"), "report %s", r);
    free(r);
    r = card_flat("one   two\n three", 8);
    CHECK(!strcmp(r, "one two\xe2\x80\xa6"), "a cut without styles: %s", r);
    free(r);
    r = card_strip_markdown("snake_case_name and **bold**", false);
    CHECK(!strcmp(r, "snakecasename and bold"), "strip %s", r);
    free(r);
}

static void feed_call(agent_calls_t *c, agent_event_type_t type, const char *id, const char *tool, const char *args, const char *diff) {
    json_t *a = args ? json_parse_str(args) : NULL;
    tool_result_t r = {.details = json_obj()};
    if (diff) json_set_str(r.details, "diff", diff);
    agent_event_t ev = {.type = type, .tool_call_id = id, .tool_name = tool, .args = a, .result = &r};
    CHECK(agent_calls_event(c, &ev, "sloppy"), "a call's edge shows");
    json_free(a);
    json_free(r.details);
}

/* parallel calls: the newest is shown until it ends, then the oldest left; an edit names its files and counts its lines */
static void test_calls(void) {
    agent_calls_t c = {0};
    feed_call(&c, AGENT_EV_TOOL_START, "1", "bash", "{\"command\":\"make\"}", NULL);
    feed_call(&c, AGENT_EV_TOOL_START, "2", "edit", "{\"input\":\"@@\xE2\x80\x8B:open a.c\\n@@\xE2\x80\x8B:find\\nx\\n@@\xE2\x80\x8B:rep\\ny\"}", NULL);
    json_t *j = agent_calls_json(&c);
    CHECK(str_eq(json_get_str(json_get_obj(j, "current"), "tool"), "edit"), "the newest runs in front");
    json_free(j);
    feed_call(&c, AGENT_EV_TOOL_END, "2", "edit", NULL, "-1|x\n+1|y\n+2|z\n 3|w");
    j = agent_calls_json(&c);
    const json_t *last = json_at(json_get_arr(j, "recent"), 0);
    CHECK(str_eq(json_get_str(json_get_obj(j, "current"), "args"), "make"), "then the one left");
    CHECK(json_get_int(last, "added", 0) == 2 && json_get_int(last, "removed", 0) == 1 && c.added == 2, "lines changed");
    json_free(j);
    for (int i = 0; i < 7; i++) {
        char id[8];
        snprintf(id, sizeof id, "r%d", i);
        feed_call(&c, AGENT_EV_TOOL_START, id, "read", "{\"path\":\"b.c\"}", NULL);
        feed_call(&c, AGENT_EV_TOOL_END, id, "read", NULL, NULL);
    }
    CHECK(c.recent.n == 5, "five finished calls are kept, not %zu", c.recent.n);
    agent_calls_free(&c);
}

int main(void) {
    test_order();
    test_quiet();
    test_faces();
    test_running();
    test_tape();
    test_main_agent();
    test_text();
    test_calls();
    if (failures) fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
