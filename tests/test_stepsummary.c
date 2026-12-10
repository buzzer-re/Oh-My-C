/* test_stepsummary.c - step captions (omp step-summary/step-summarizer.ts; cases from omp 19.4.11 step-summary.test.ts) */
#include "coding/stepsummary.h"
#include "core/fs.h"

#include <stdio.h>

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                               \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)
#define CHECK_NORM(in, want)                                                                                           \
    do {                                                                                                               \
        char *got_ = step_summary_normalize(in);                                                                       \
        const char *want_ = (want);                                                                                    \
        if (!want_ ? got_ != NULL : !got_ || strcmp(got_, want_)) {                                                    \
            fprintf(stderr, "FAIL %s:%d:\n  got: [%s]\n want: [%s]\n", __FILE__, __LINE__, got_ ? got_ : "(null)",      \
                    want_ ? want_ : "(null)");                                                                         \
            fails++;                                                                                                   \
        }                                                                                                              \
        free(got_);                                                                                                    \
    } while (0)

static void test_normalize(void) {
    CHECK_NORM("\n- **Summary:** \"Fixed the `add` operator in calc.py.\"\nMore detail", "Fixed the add operator in calc.py");
    CHECK_NORM("Raised max_tokens in the `_retry` helper.", "Raised max_tokens in the _retry helper");
    CHECK_NORM("  \n ** \n", NULL);
    /* only paired marks are markdown: a glob or product keeps its stars */
    CHECK_NORM("Matched **/*.ts and *.tsx under src", "Matched **/*.ts and *.tsx under src");
    CHECK_NORM("Fixed **calc.py**: 2*3 now returns *6*.", "Fixed calc.py: 2*3 now returns 6");
    CHECK_NORM("Fixed `*.ts` glob and `**/*` pattern", "Fixed *.ts glob and **/* pattern");
    CHECK_NORM("Listed **/* and *.ts,*.tsx", "Listed **/* and *.ts,*.tsx");
    CHECK_NORM("Edited **.env** and **.gitignore**", "Edited .env and .gitignore");
    CHECK_NORM("\"**Ran** the tests (***3 failed***).\"", "Ran the tests (3 failed)");
    /* an ellipsis is not a final period */
    CHECK_NORM("\"Build still running...\"", "Build still running...");
    char *home = xasprintf("Rewrote %s/project/src/parser.ts", home_dir());
    CHECK_NORM(home, "Rewrote ~/project/src/parser.ts");
    free(home);
    sb_t b = SB_INIT;
    for (int i = 0; i < 60; i++) sb_append(&b, "word ");
    char *c = step_summary_normalize(sb_cstr(&b));
    CHECK(c && utf8_strlen(c) == 120 && !strcmp(c + strlen(c) - 3, "\xe2\x80\xa6"));
    free(c);
    sb_free(&b);
    /* the cut never splits a surrogate pair: the 119-unit head ends between the halves of the emoji */
    char *a118 = xmalloc(119);
    memset(a118, 'a', 118);
    a118[118] = 0;
    char *in = xasprintf("%s\xf0\x9f\x98\x80 and more", a118), *want = xasprintf("%s\xe2\x80\xa6", a118);
    CHECK_NORM(in, want);
    free(in), free(want), free(a118);
}

static json_t *assistant(double ts, const char *body_json) {
    char *j = xasprintf("{\"role\":\"assistant\",\"content\":%s,\"stopReason\":\"toolUse\",\"timestamp\":%.0f}", body_json, ts);
    json_t *m = json_parse_str(j);
    free(j);
    return m;
}

static json_t *result(const char *id, const char *text, bool err) {
    json_t *r = json_obj(), *c = json_arr(), *t = json_obj();
    json_set_str(r, "role", "toolResult");
    json_set_str(r, "toolCallId", id);
    json_set_str(r, "toolName", "bash");
    json_set_str(t, "type", "text");
    json_set_str(t, "text", text);
    json_push(c, t);
    json_set(r, "content", c);
    json_set_bool(r, "isError", err);
    return r;
}

static void test_digest(void) {
    json_t *step = assistant(1, "[{\"type\":\"thinking\",\"thinking\":\"weighing the options privately\"},"
                                "{\"type\":\"text\",\"text\":\"Running the suite\"},"
                                "{\"type\":\"toolCall\",\"id\":\"a\",\"name\":\"bash\",\"arguments\":"
                                "{\"command\":\"bun test --bail\",\"i\":\"Run the tests\"}}]");
    json_t *results = json_arr();
    json_push(results, result("a", "3 pass, 1 fail", true));
    char *d = step_summary_digest(step, results);
    CHECK(strcmp(d, "## assistant\n\nRunning the suite\n// Run the tests\n\xe2\x86\x92 bash(bun test --bail) \xe2\x87\x92 error "
                    "\xc2\xb7 1 line \xe2\x80\x94 3 pass, 1 fail\nTool result:\n```text\n3 pass, 1 fail\n```") == 0);
    if (fails) fprintf(stderr, "digest: [%s]\n", d);
    CHECK(!strstr(d, "weighing the options privately"));
    free(d);
    json_free(results);
    json_free(step);

    /* a huge tool result stays one bounded digest */
    step = assistant(2, "[{\"type\":\"toolCall\",\"id\":\"a\",\"name\":\"bash\",\"arguments\":{\"command\":\"cat big.log\"}}]");
    results = json_arr();
    sb_t b = SB_INIT;
    for (int i = 0; i < 5000; i++) sb_append(&b, "line of output\n");
    json_push(results, result("a", sb_cstr(&b), false));
    d = step_summary_digest(step, results);
    CHECK(strlen(d) > 1000 && strlen(d) <= 8000);
    CHECK(strstr(d, "Tool result (shortened here; the omitted lines were part of the result the agent received):") != NULL);
    free(d);
    sb_free(&b);
    json_free(results);
    json_free(step);
}

static json_t *entry(const char *id, const char *parent, json_t *message) {
    json_t *e = json_obj();
    json_set_str(e, "type", "message");
    json_set_str(e, "id", id);
    if (parent) json_set_str(e, "parentId", parent);
    json_set(e, "message", message);
    return e;
}

static json_t *usage(const char *id, const char *parent, const char *purpose, const char *reply, const char *stop) {
    json_t *e = json_obj(), *c = json_obj();
    json_set_str(e, "type", "model_usage");
    json_set_str(e, "id", id);
    json_set_str(e, "parentId", parent);
    json_set_str(e, "purpose", purpose);
    json_set_str(e, "stopReason", stop);
    json_set_str(c, "reply", reply);
    json_set(e, "completion", c);
    return e;
}

static void test_from_usage(void) {
    /* prompt -> step a (+ result) -> caption; rewound: prompt -> step b (+ result) -> caption */
    json_t *entries = json_arr();
    json_t *prompt = json_obj();
    json_set_str(prompt, "role", "user");
    json_push(entries, entry("p", NULL, prompt));
    json_push(entries, entry("a", "p", assistant(10, "[]")));
    json_push(entries, entry("ar", "a", result("x", "ok", false)));
    json_push(entries, usage("ua", "ar", STEP_SUMMARY_PURPOSE, "Ran the build checks", "stop"));
    json_push(entries, entry("b", "p", assistant(20, "[]")));
    json_push(entries, entry("br", "b", result("y", "ok", false)));
    json_push(entries, usage("ub1", "br", STEP_SUMMARY_PURPOSE, "", "error"));
    json_push(entries, usage("ub2", "br", STEP_SUMMARY_PURPOSE, "Ran something", "aborted"));
    json_push(entries, usage("ub3", "br", STEP_SUMMARY_PURPOSE, "", "stop"));
    json_push(entries, usage("ub4", "br", "recap", "A recap, not a caption", "stop"));
    json_push(entries, usage("ub5", "br", STEP_SUMMARY_PURPOSE, "**Ran** the build checks again.", "stop"));
    json_push(entries, usage("ub6", "ub5", STEP_SUMMARY_PURPOSE, "", "error"));

    json_t *branch_b = json_arr();
    json_push(branch_b, json_clone(json_at(entries, 0)));
    json_push(branch_b, json_clone(json_at(entries, 4)));
    json_push(branch_b, json_clone(json_at(entries, 5)));
    json_t *s = step_summaries_from_usage(branch_b, entries);
    CHECK(json_len(s) == 1 && !strcmp(json_get_str(s, "20") ? json_get_str(s, "20") : "", "Ran the build checks again"));
    json_free(s);

    /* selecting the first branch again brings its caption back */
    json_t *branch_a = json_arr();
    json_push(branch_a, json_clone(json_at(entries, 0)));
    json_push(branch_a, json_clone(json_at(entries, 1)));
    json_push(branch_a, json_clone(json_at(entries, 2)));
    json_push(branch_a, json_clone(json_at(entries, 3)));
    s = step_summaries_from_usage(branch_a, entries);
    CHECK(json_len(s) == 1 && !strcmp(json_get_str(s, "10") ? json_get_str(s, "10") : "", "Ran the build checks"));
    json_free(s);
    json_free(branch_a);
    json_free(branch_b);
    json_free(entries);
}

int main(void) {
    char *home = fs_mktempdir("omc-stepsummary-test");
    setenv("HOME", home, 1);
    setenv("OMC_CODING_AGENT_DIR", home, 1);
    test_normalize();
    test_digest();
    test_from_usage();
    fs_rm_rf(home);
    free(home);
    if (fails) fprintf(stderr, "%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
