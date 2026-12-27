/* test_program_resume.c - what the terminal is told to bring the session back with (coding/program_resume.c), after omp's
 * test/program-resume.test.ts, and the directory's address (osc7Url in test/title-generator.test.ts). */
#include "cli/args.h"
#include "coding/program_resume.h"
#include "coding/selfupdate.h"
#include "core/fs.h"
#include "ui/title.h"

#include <unistd.h>

#define TOKEN "dummy-token-replace-me"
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

static strvec_t written;
static char *self; /* the program as it was called: a full path to something that runs */
static char *file, *cwd;
static char *file_now(void *ud) { return (void)ud, file ? xstrdup(file) : NULL; }
static char *dir_now(void *ud) { return (void)ud, xstrdup(cwd); }
static bool put(void *ud, const char *seq) { return (void)ud, strvec_push(&written, seq), true; }

/* a field of the newest report: argv as `word|word`, cwd in plain text; owned, NULL without it */
static char *field(const char *name) {
    if (!written.n) return NULL;
    char *key = xasprintf(":%s=", name), *at = strstr(written.v[written.n - 1], key), *out = NULL;
    if (at) {
        at += strlen(key);
        out = xstrndup(at, strcspn(at, ":\x1b"));
        if (!strcmp(name, "argv") || !strcmp(name, "cwd")) {
            sb_t b = SB_INIT;
            for (char *w = out, *end; w; w = end) {
                if ((end = strchr(w, ','))) *end++ = 0;
                size_t n;
                char *plain = (char *)base64_decode(w, strlen(w), &n);
                sb_appendf(&b, "%.*s%s", (int)n, plain ? plain : "", end ? "|" : "");
                free(plain);
            }
            free(out);
            out = sb_detach(&b);
        }
    }
    free(key);
    return out;
}

static void expect(int line, size_t count, const char *name, const char *want) {
    char *got = field(name);
    if (written.n != count || !str_eq(got, want)) {
        fprintf(stderr, "line %d: %zu reports, %s=%s, not %zu and %s\n", line, written.n, name, got ? got : "(none)", count, want ? want : "(none)");
        failures++;
    }
    free(got);
}
#define EXPECT(count, name, want) expect(__LINE__, count, name, want)
/* `$` in `want` is the program */
static void expect_argv(int line, size_t count, const char *want) {
    char *w = str_replace(want, "$", self);
    expect(line, count, "argv", w);
    free(w);
}
#define EXPECT_ARGV(count, want) expect_argv(__LINE__, count, want)

static void start(const char *token, int argc, char **argv) {
    strvec_free(&written);
    program_resume_dispose();
    if (token) setenv("OSC7577_TOKEN", token, 1);
    program_resume_capture_token();
    launch_remember_argv(argc, argv);
    program_resume_init(&(program_resume_source_t){file_now, dir_now, put, NULL});
}

static void test_vectors(void) {
    char *clear = program_resume_format_clear(TOKEN, 74877, 1795543200);
    CHECK(!strcmp(clear, "\x1b]7577;pid=74877:time=1795543200:clear=1:mac=c30603369f98fef581a4098be889175b0c74f0641e49f8b25f4326cb38f97c93\x1b\\"),
          "%s", clear + 1);
    free(clear);
    strvec_t argv = {0};
    const char *bad[] = {"", "-x", ".", "..", "bin/omc", "a\nb", ("a\xc2\x85" "b")};
    for (size_t i = 0; i < ARRAY_LEN(bad); i++) {
        strvec_push(&argv, bad[i]);
        CHECK(!program_resume_format(&argv, "/w", TOKEN, 1, 1), "a program %s", bad[i]);
        strvec_free(&argv);
    }
    strvec_push(&argv, "nvim");
    CHECK(!program_resume_format(&argv, "relative", TOKEN, 1, 1), "a relative directory");
    while (argv.n < 64) strvec_push(&argv, "x");
    char *seq = program_resume_format(&argv, "/w", TOKEN, 1, 1);
    CHECK(seq, "64 words");
    free(seq);
    strvec_push(&argv, "x");
    CHECK(!program_resume_format(&argv, "/w", TOKEN, 1, 1), "65 words");
    strvec_free(&argv);
}

static void test_reports(void) {
    char *argv[] = {self, "--model", "opus", "initial prompt", NULL};
    file = NULL, cwd = "/tmp/work-a";
    start(TOKEN, 4, argv);
    CHECK(!getenv("OSC7577_TOKEN"), "a child would inherit the token");
    EXPECT_ARGV(1, "$|--model|opus");
    EXPECT(1, "cwd", "/tmp/work-a");
    program_resume_report();
    EXPECT(1, "cwd", "/tmp/work-a");
    file = "/tmp/sessions/abc.jsonl";
    program_resume_report();
    EXPECT_ARGV(2, "$|--restore|/tmp/sessions/abc.jsonl|--model|opus");
    cwd = "/tmp/work-b";
    program_resume_report();
    EXPECT(3, "cwd", "/tmp/work-b");
    program_resume_resend();
    EXPECT(4, "cwd", "/tmp/work-b");

    char lng[2100] = "/tmp/"; /* cannot be reported: the earlier record goes */
    memset(lng + 5, 'a', 2000);
    file = lng;
    program_resume_report();
    EXPECT(5, "clear", "1");
    CHECK(!program_resume_active(), "still active");
    file = "/tmp/s.jsonl";
    program_resume_report();
    EXPECT(6, "clear", NULL);
    program_resume_clear();
    EXPECT(7, "clear", "1");
    cwd = "/tmp/work-c";
    program_resume_report();
    EXPECT(7, "clear", "1");

    start(TOKEN, 4, argv);
    program_resume_dispose(); /* /restart: nothing is taken back */
    EXPECT(1, "clear", NULL);
    program_resume_report();
    EXPECT(1, "clear", NULL);

    start("too-short", 4, argv);
    EXPECT(0, "argv", NULL);
    CHECK(!getenv("OSC7577_TOKEN") && !program_resume_active(), "a bad token");
}

static void test_flags(void) {
    file = "/tmp/s.jsonl", cwd = "/tmp/relocated";
    char *moved[] = {self, "--cwd", "subdir", "--model", "opus", NULL};
    start(TOKEN, 5, moved);
    char *dir = path_abs(cwd, NULL), *want = xasprintf("$|--restore|/tmp/s.jsonl|--model|opus|--cwd|%s", dir);
    EXPECT_ARGV(1, want);
    free(dir), free(want);
    char *prefixed[] = {self, "--resume-prefix", "[\"tern-kata\",\"agent\",\"--\"]", "--model", "opus", NULL};
    start(TOKEN, 5, prefixed);
    EXPECT_ARGV(1, "tern-kata|agent|--|$|--restore|/tmp/s.jsonl|--model|opus");
    strvec_t kept = launch_restart_argv(file, cwd);
    char *words = strvec_join(&kept, "|");
    CHECK(!strcmp(words, "--restore|/tmp/s.jsonl|--resume-prefix|[\"tern-kata\",\"agent\",\"--\"]|--model|opus"), "/restart: %s", words);
    free(words), strvec_free(&kept);

    const char *bad[] = {"tern-kata agent", "\"tern-kata\"", "[]", "[\"tern-kata\", 1]", "[\"tern-kata\",\"a\\nb\"]", "[\"-x\",\"agent\"]",
                         "[\"bin/tern-kata\"]", "[\"tern-kata\",\"a\\u0085b\"]", "[\"\"]", "[\".\"]", NULL};
    for (size_t i = 0; i < ARRAY_LEN(bad); i++) {
        strvec_t p = program_resume_prefix(bad[i]);
        CHECK(!p.n, "a prefix %s", bad[i] ? bad[i] : "(none)");
        strvec_free(&p);
    }
    strvec_t p = program_resume_prefix("[\"/opt/tern-kata\",\"--\"]");
    CHECK(p.n == 2 && !strcmp(p.v[0], "/opt/tern-kata"), "a full path");
    strvec_free(&p);
}

static void test_url(void) {
    char *u = ui_osc7_url("/home/me/a b#c", "host");
    CHECK(!strcmp(u, "file://host/home/me/a%20b%23c"), "%s", u);
    free(u);
}

int main(void) {
    self = su_self_exe();
    test_vectors();
    test_reports();
    test_flags();
    test_url();
    strvec_free(&written);
    free(self);
    printf(failures ? "test_program_resume: %d failed\n" : "test_program_resume: ok\n", failures);
    return failures != 0;
}
