/* test_toolcmd.c - tool commands (tools/toolcli.c, tools/toolcmd.c): schema-derived argv binding, help, the runner's
 * usage errors, and the command-line analysis (cases from omp's tool-cli.test.ts and tool-commands.test.ts). */
#include "core/core.h"
#include "core/json.h"
#include "tools/toolcmd.h"
#include "tools/leftover.h"
#include "tools/jobid.h"
#include "tools/jobs.h"

#include <stdio.h>
#include <string.h>
#if defined(__linux__)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                              \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

/* ---------- the stages of tapped pipes (named as omp names them: the source of each) ---------- */

#if defined(__linux__)
static char *bash_says(const char *cmd) {
    int fd[2];
    if (pipe(fd)) return xstrdup("?");
    pid_t pid = fork();
    if (!pid) {
        dup2(fd[1], 1), dup2(fd[1], 2), close(fd[0]);
        execlp("bash", "bash", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    close(fd[1]);
    sb_t out = SB_INIT;
    char buf[512];
    for (ssize_t n; (n = read(fd[0], buf, sizeof buf)) > 0;) sb_appendn(&out, buf, (size_t)n);
    close(fd[0]);
    int st;
    waitpid(pid, &st, 0);
    sb_appendf(&out, "[%d]", WEXITSTATUS(st));
    return sb_detach(&out);
}
#endif

static void test_pipe_stages(void) {
    static const struct {
        const char *cmd, *want; /* `producer > consumer` lines in the order of their numbers, NULL: left alone */
    } CASES[] = {
        {"{ echo a; echo b; } | cat", "{ echo a; echo b; } > cat\n"},
        {"{ echo a; echo b >&2; } 2>&1 | cat -n", "{ echo a; echo b >&2; } 2>&1 > cat -n\n"},
        {"for i in 2 1; do echo $i; done | while read l; do echo \"$l;\"; done | sort",
         "for i in 2 1; do echo $i; done > while read l; do echo \"$l;\"; done\nwhile read l; do echo \"$l;\"; done > sort\n"},
        {"{ echo b; echo a | tr a c; } | sort", "{ echo b; echo a | tr a c; } > sort\necho a > tr a c\n"},
        {"if echo x | grep -q x; then echo y | cat; else echo n; fi | tr y z",
         "if echo x | grep -q x; then echo y | cat; else echo n; fi > tr y z\necho x > grep -q x\necho y > cat\n"},
        {"cd . && (echo x; echo y | cat) | sort -r; echo z | cat # end", "(echo x; echo y | cat) > sort -r\necho z > cat\n"},
        {"! echo a | grep b", "echo a > grep b\n"},
        {"echo a |\n  cat |& cat\necho b &>/dev/null | cat", "echo a > cat\ncat > cat\necho b &>/dev/null > cat\n"},
        {"f() { echo $1 | cat; }; f q | cat", "echo $1 > cat\nf q > cat\n"},
        {"function f { { echo r; }; }; f | cat", "f > cat\n"},
        {"echo } {a,b} done '|' | cat", "echo } {a,b} done '|' > cat\n"},
        {"[[ a == b || a == a ]] && echo ok | cat", "echo ok > cat\n"},
        {"x=() ; echo ${#x[@]} \"a|b\" a\\|b | cat", "echo ${#x[@]} \"a|b\" a\\|b > cat\n"},
        {"{ :; { echo n; } } | cat", "{ :; { echo n; } } > cat\n"},
        {"until true; do :; done < /dev/null | cat", "until true; do :; done < /dev/null > cat\n"},
        {"echo a || echo b", NULL}, {"case a in a) echo x;; esac | cat", NULL}, {"cat <<E | cat\nx\nE", NULL}, {"echo `echo a | cat`", NULL},
        {"echo a | cat )", NULL}, {"{ echo a | cat", NULL}, {"done | cat", NULL}, {"", NULL}, {"|", " > \n"},
    };
    for (size_t i = 0; i < ARRAY_LEN(CASES); i++) {
        strvec_t from = {0}, to = {0};
        char *tapped = pipe_tap_rewrite(CASES[i].cmd, "/nonexistent-omc/p", &from, &to);
        sb_t got = SB_INIT;
        for (size_t k = 0; k < from.n; k++) sb_appendf(&got, "%s > %s\n", from.v[k], to.v[k]);
        bool same = CASES[i].want ? tapped && !strcmp(sb_cstr(&got), CASES[i].want) : !tapped;
        if (!same) fprintf(stderr, "stages of: %s\n%s\n", CASES[i].cmd, tapped ? sb_cstr(&got) : "(left alone)");
        CHECK(same);
#if defined(__linux__)
        if (tapped && *CASES[i].cmd != '|') { /* what it does stays the same */
            char *a = bash_says(CASES[i].cmd), *b = bash_says(tapped);
            if (strcmp(a, b)) fprintf(stderr, "%s\n%s\nsays %s, not %s\n", CASES[i].cmd, tapped, b, a);
            CHECK(!strcmp(a, b));
            free(a), free(b);
        }
#endif
        sb_free(&got);
        strvec_free(&from), strvec_free(&to);
        free(tapped);
    }
}

/* ---------- wake: "all" waves (omp job-manager.ts deliveryGroup) ---------- */

static volatile int g_gate[4];
static volatile int g_notified;

static char *gate_body(bgjob_t *job, void *ud, bool *failed) {
    volatile int *gate = ud;
    volatile sig_atomic_t *cancel = job_cancel_flag(job);
    while (!*gate && !*cancel) sleep_ms(5);
    *failed = false;
    return xstrdup("done");
}

static void count_notify(void *ud) {
    (void)ud;
    __atomic_add_fetch(&g_notified, 1, __ATOMIC_SEQ_CST);
}

static jobs_t *wave_jobs(int64_t hold_ms, size_t n, char **ids) {
    jobs_t *jm = jobs_new();
    jobs_set_notify(jm, count_notify, NULL);
    jobs_set_wave_hold_ms(jm, hold_ms);
    g_notified = 0;
    for (size_t i = 0; i < n; i++) {
        g_gate[i] = 0;
        char name[8];
        snprintf(name, sizeof name, "w%zu", i);
        ids[i] = jobs_start(jm, "task", name, name, NULL, false, gate_body, (void *)&g_gate[i], NULL);
        jobs_set_wave(jm, ids[i], "wave:test");
    }
    return jm;
}

static void open_gate(jobs_t *jm, int i) {
    size_t before = jobs_running(jm);
    g_gate[i] = 1;
    for (int k = 0; k < 400 && jobs_running(jm) == before; k++) sleep_ms(5);
}

static void test_waves(void) {
    char *ids[4];
    /* a member settling while a sibling runs is held; the last one settling releases the whole wave */
    jobs_t *jm = wave_jobs(60000, 2, ids);
    open_gate(jm, 0);
    strvec_t held = jobs_held_ids(jm);
    CHECK(jobs_undelivered(jm) == 0 && held.n == 1 && !strcmp(held.v[0], ids[0]) && g_notified == 0);
    strvec_free(&held);
    open_gate(jm, 1);
    CHECK(jobs_undelivered(jm) == 2);
    json_t *done = jobs_take_finished(jm);
    CHECK(json_len(done) == 2);
    json_free(done);
    for (int k = 0; k < 200 && g_notified == 0; k++) sleep_ms(5);
    CHECK(g_notified > 0);
    jobs_free(jm);
    for (int i = 0; i < 2; i++) free(ids[i]);
    /* the hold window ends: the held member goes out alone and wakes its owner; a later member settles unheld */
    jm = wave_jobs(300, 2, ids);
    open_gate(jm, 0);
    CHECK(jobs_undelivered(jm) == 0);
    sleep_ms(500);
    CHECK(jobs_undelivered(jm) == 1 && g_notified == 1);
    json_free(jobs_take_finished(jm));
    open_gate(jm, 1);
    CHECK(jobs_undelivered(jm) == 1);
    jobs_free(jm);
    for (int i = 0; i < 2; i++) free(ids[i]);
    /* each settle restarts the window for every member held */
    jm = wave_jobs(400, 3, ids);
    open_gate(jm, 0);
    sleep_ms(250);
    open_gate(jm, 1);
    sleep_ms(250);
    CHECK(jobs_undelivered(jm) == 0);
    sleep_ms(400);
    CHECK(jobs_undelivered(jm) == 2);
    jobs_free(jm);
    for (int i = 0; i < 3; i++) free(ids[i]);
    /* cancelling the last running member releases the wave before it finishes unwinding */
    jm = wave_jobs(60000, 2, ids);
    open_gate(jm, 0);
    CHECK(jobs_undelivered(jm) == 0);
    jobs_cancel(jm, ids[1]);
    CHECK(jobs_undelivered(jm) == 1);
    jobs_free(jm);
    for (int i = 0; i < 2; i++) free(ids[i]);
}

static const char *SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"mode\":{\"type\":\"string\",\"enum\":[\"fast\",\"safe\"],\"description\":\"Execution mode.\"},"
    "\"count\":{\"type\":\"integer\",\"description\":\"Number of passes.\"},"
    "\"settings\":{\"type\":\"object\",\"properties\":{\"label\":{\"type\":\"string\",\"description\":\"Nested label.\"},"
    "\"enabled\":{\"type\":\"boolean\"}},\"required\":[\"label\"]},"
    "\"tags\":{\"type\":\"array\",\"items\":{\"type\":\"string\",\"enum\":[\"one\",\"two\"]}}},"
    "\"required\":[\"mode\",\"settings\"]}";

/* parse argv (NULL-terminated) against schema; the args as compact JSON, or "ERR" on a usage error */
static char *parse(const char *schema_text, const char *const *argv, const char *stdin_text) {
    json_t *schema = json_parse_str(schema_text);
    strvec_t av = {0};
    for (size_t i = 0; argv[i]; i++) strvec_push(&av, argv[i]);
    toolcli_opts_t o = {.cwd = "/", .stdin_text = stdin_text, .stdin_len = stdin_text ? strlen(stdin_text) : 0};
    char *err = NULL;
    json_t *args = toolcli_parse_args(schema, &av, &o, &err);
    char *r = args ? json_dump(args, 0) : xstrdup("ERR");
    json_free(args);
    free(err);
    strvec_free(&av);
    json_free(schema);
    return r;
}

static bool parses_to(const char *schema, const char *const *argv, const char *stdin_text, const char *want) {
    char *got = parse(schema, argv, stdin_text);
    json_t *a = json_parse_str(got), *b = json_parse_str(want);
    bool ok = !strcmp(want, "ERR") ? !strcmp(got, "ERR") : a && b && json_equal(a, b);
    if (!ok) fprintf(stderr, "  got %s, want %s\n", got, want);
    json_free(a);
    json_free(b);
    free(got);
    return ok;
}

static json_t *g_called;

static void fixture_call(void *ud, json_t *args, toolcli_result_t *res) {
    json_free(g_called);
    g_called = json_clone(args);
    res->out = json_dump(args, 0);
    res->err = xstrdup("");
    res->exit_code = 0;
}

static void run(const char *const *argv, toolcli_result_t *res) {
    json_t *schema = json_parse_str("{\"type\":\"object\",\"properties\":{\"i\":{\"type\":\"string\",\"description\":"
                                    "\"Short present-participle intent for this call.\"},\"text\":{\"type\":\"string\"}},"
                                    "\"required\":[\"i\",\"text\"]}");
    strvec_t av = {0};
    for (size_t i = 0; argv[i]; i++) strvec_push(&av, argv[i]);
    toolcli_opts_t o = {.cwd = "/"};
    toolcli_host_t host = {.description = "Run fixture.", .schema = schema, .call = fixture_call};
    memset(res, 0, sizeof *res);
    toolcli_run("fixture", &av, &o, &host, res);
    strvec_free(&av);
    json_free(schema);
}

#if defined(__linux__)
/* a `sleep` tagged OMP_BASH_SESSION=<tag>; `detach`: it starts a session of its own under init, as a daemon does */
static pid_t tagged_sleep(const char *tag, bool detach) {
    int fd[2];
    if (pipe(fd) != 0) return -1;
    pid_t c = fork();
    if (c == 0) {
        close(fd[0]);
        char *e = xasprintf("OMP_BASH_SESSION=%s", tag);
        putenv(e);
        if (detach) {
            pid_t g = fork();
            if (g != 0) {
                if (write(fd[1], &g, sizeof g) != (ssize_t)sizeof g) _exit(1);
                _exit(0);
            }
            setsid();
        } else {
            pid_t me = getpid();
            if (write(fd[1], &me, sizeof me) != (ssize_t)sizeof me) _exit(1);
        }
        close(fd[1]);
        execlp("sleep", "sleep", "30", (char *)NULL);
        _exit(127);
    }
    close(fd[1]);
    pid_t got = -1;
    if (read(fd[0], &got, sizeof got) != (ssize_t)sizeof got) got = -1;
    close(fd[0]);
    if (detach) waitpid(c, NULL, 0);
    return got;
}

/* leftover ownership (omp 18007eb507, 1218825a95, 7a970afb5b): this process's tags and those of a gone owner are ours,
 * a live owner that started earlier keeps its own, a self-detached daemon is spared */
static void leftover_ownership(void) {
    char *own = xasprintf("lo-test@%lld", (long long)getpid());
    pid_t mine = tagged_sleep(own, false), foreign = tagged_sleep("lo-test@1", false), orphan = tagged_sleep("lo-test@4194303", false),
          daemon = tagged_sleep(own, true), malformed = tagged_sleep("lo-test", false);
    usleep(200000);
    leftovers_t l;
    CHECK(leftover_list("lo-test", NULL, 0, NULL, 0, NULL, 0, &l) == 0);
    bool has_mine = false, has_foreign = false, has_orphan = false, has_daemon = false, has_bad = false;
    for (size_t i = 0; i < l.n; i++) {
        has_mine |= l.v[i].pid == mine;
        has_foreign |= l.v[i].pid == foreign;
        has_orphan |= l.v[i].pid == orphan;
        has_daemon |= l.v[i].pid == daemon;
        has_bad |= l.v[i].pid == malformed;
    }
    CHECK(has_mine && has_orphan && !has_foreign && !has_daemon && !has_bad);
    leftovers_free(&l);
    pid_t all[] = {mine, foreign, orphan, daemon, malformed};
    for (size_t i = 0; i < ARRAY_LEN(all); i++)
        if (all[i] > 0) kill(all[i], SIGKILL);
    for (size_t i = 0; i < ARRAY_LEN(all); i++)
        if (all[i] > 0) waitpid(all[i], NULL, WNOHANG);
    free(own);
}
#endif

int main(void) {
#if defined(__linux__)
    leftover_ownership();
#endif
    /* a repeatable flag takes every bare word up to the next flag or `--` (omp beeb5bb0e7) */
    CHECK(parses_to(SCHEMA, (const char *const[]){"--mode", "fast", "--tags", "one", "two", "--settings.label=x", NULL}, NULL,
                    "{\"mode\":\"fast\",\"tags\":[\"one\",\"two\"],\"settings\":{\"label\":\"x\"}}"));
    CHECK(parses_to(SCHEMA, (const char *const[]){"--settings.label=x", "--tags", "one", "--", "safe", NULL}, NULL,
                    "{\"mode\":\"safe\",\"tags\":[\"one\"],\"settings\":{\"label\":\"x\"}}"));
    /* --help lists the fields of array items under their flag (omp ae42a2545c) */
    {
        json_t *sc = json_parse_str("{\"type\":\"object\",\"properties\":{\"items\":{\"type\":\"array\",\"items\":{\"type\":"
                                    "\"object\",\"properties\":{\"name\":{\"type\":\"string\",\"description\":\"The name.\"},"
                                    "\"tags\":{\"type\":\"array\",\"items\":{\"type\":\"integer\"}},\"opt\":{\"type\":\"object\","
                                    "\"properties\":{\"on\":{\"type\":\"boolean\"}}}},\"required\":[\"name\"]}}}}");
        char *h = toolcli_render_help("x", "d", sc);
        CHECK(strstr(h, "  --items <JSON_OBJECT>...  (repeatable)\n      .name <STRING>  The name.  (required)\n      .tags <INTEGER>[]\n"
                        "      .opt.on <BOOLEAN>\n") != NULL);
        if (!strstr(h, ".name <STRING>")) fprintf(stderr, "%s\n", h);
        free(h);
        json_free(sc);
    }
    /* binding: positionals, flags, booleans, arrays, dotted keys */
    CHECK(parses_to(SCHEMA,
                    (const char *const[]){"safe", "--count", "4", "--settings.label=fixture", "--settings.enabled", "--tags",
                                          "one", "--tags=two", NULL},
                    NULL, "{\"mode\":\"safe\",\"count\":4,\"settings\":{\"label\":\"fixture\",\"enabled\":true},\"tags\":[\"one\",\"two\"]}"));
    CHECK(parses_to(SCHEMA, (const char *const[]){"safe", "--settings.label", "fixture", "--no-settings.enabled", NULL}, NULL,
                    "{\"mode\":\"safe\",\"settings\":{\"label\":\"fixture\",\"enabled\":false}}"));
    /* malformed scalars and enum members */
    CHECK(parses_to(SCHEMA, (const char *const[]){"bogus", NULL}, NULL, "ERR"));
    CHECK(parses_to(SCHEMA, (const char *const[]){"--count", "1.5", NULL}, NULL, "ERR"));
    CHECK(parses_to(SCHEMA, (const char *const[]){"--count=abc", NULL}, NULL, "ERR"));
    CHECK(parses_to(SCHEMA, (const char *const[]){"safe", "--settings.enabled=maybe", "--settings.label", "ok", NULL}, NULL, "ERR"));
    const char *num = "{\"type\":\"object\",\"properties\":{\"ratio\":{\"type\":\"number\"}}}";
    CHECK(parses_to(num, (const char *const[]){"--ratio", "x", NULL}, NULL, "ERR"));
    CHECK(parses_to(num, (const char *const[]){"--ratio", "0.5", NULL}, NULL, "{\"ratio\":0.5}"));
    /* negation collisions are JSON-only */
    const char *coll = "{\"type\":\"object\",\"properties\":{\"cache\":{\"type\":\"boolean\"},\"no_cache\":{\"type\":\"boolean\"}}}";
    CHECK(parses_to(coll, (const char *const[]){"--no-cache", NULL}, NULL, "ERR"));
    CHECK(parses_to(coll, (const char *const[]){"--json", "{\"cache\":false,\"no_cache\":true}", NULL}, NULL,
                    "{\"cache\":false,\"no_cache\":true}"));
    CHECK(parses_to("{\"type\":\"object\",\"properties\":{\"no_cache\":{\"type\":\"boolean\"}}}",
                    (const char *const[]){"--no-cache", NULL}, NULL, "{\"no_cache\":true}"));
    /* flag-populated positionals, surplus literals, `--` */
    CHECK(parses_to(SCHEMA, (const char *const[]){"--mode", "fast", "--settings.label", "ok", NULL}, NULL,
                    "{\"mode\":\"fast\",\"settings\":{\"label\":\"ok\"}}"));
    CHECK(parses_to(SCHEMA, (const char *const[]){"fast", "extra", "--settings.label", "ok", NULL}, NULL, "ERR"));
    CHECK(parses_to("{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\"}},\"required\":[\"text\"]}",
                    (const char *const[]){"--", "--not-a-flag", NULL}, NULL, "{\"text\":\"--not-a-flag\"}"));
    /* stdin as a literal positional, or a JSON object bound to the sole required free-form object */
    CHECK(parses_to(SCHEMA, (const char *const[]){"-", "--settings.label", "stdin", NULL}, "fast\n",
                    "{\"mode\":\"fast\",\"settings\":{\"label\":\"stdin\"}}"));
    const char *obj = "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"object\"},\"limit\":{\"type\":\"integer\"}},"
                      "\"required\":[\"query\"]}";
    CHECK(parses_to(obj, (const char *const[]){"-", "--limit", "5", NULL}, "{\"where\":{\"id\":1}}",
                    "{\"query\":{\"where\":{\"id\":1}},\"limit\":5}"));
    CHECK(parses_to(obj, (const char *const[]){"-", NULL}, "{\"query\":{\"id\":1}}", "{\"query\":{\"id\":1}}"));
    /* only the exact harness intent description is harness-owned */
    CHECK(parses_to("{\"type\":\"object\",\"properties\":{\"i\":{\"type\":\"string\",\"description\":\"Short present-participating "
                    "intent for this call.\"},\"text\":{\"type\":\"string\"}},\"required\":[\"i\",\"text\"]}",
                    (const char *const[]){"one", "two", NULL}, NULL, "{\"i\":\"one\",\"text\":\"two\"}"));
    CHECK(parses_to("{\"type\":\"object\",\"properties\":{\"i\":{\"type\":\"string\",\"description\":\"Short present-participle "
                    "intent for this call.\"},\"text\":{\"type\":\"string\"}},\"required\":[\"i\",\"text\"]}",
                    (const char *const[]){"hello", NULL}, NULL, "{\"text\":\"hello\"}"));
    /* a space-separated true/false is a boolean flag's value (omp 80c75a4be8) */
    CHECK(parses_to(SCHEMA, (const char *const[]){"safe", "--settings.enabled", "false", "--settings.label", "x", NULL}, NULL,
                    "{\"mode\":\"safe\",\"settings\":{\"enabled\":false,\"label\":\"x\"}}"));
    /* a record (an object without named properties) is a JSON object flag (omp 27bc1b77e8) */
    {
        const char *rec = "{\"type\":\"object\",\"properties\":{\"tags\":{\"type\":\"object\",\"properties\":{},"
                          "\"additionalProperties\":{\"type\":\"string\"}}}}";
        CHECK(parses_to(rec, (const char *const[]){"--tags", "{\"team\":\"ops\"}", NULL}, NULL, "{\"tags\":{\"team\":\"ops\"}}"));
        json_t *sc = json_parse_str(rec);
        char *h = toolcli_render_help("x", "d", sc);
        CHECK(strstr(h, "--tags <JSON_OBJECT>") != NULL);
        free(h);
        json_free(sc);
    }

    /* help */
    json_t *hs = json_parse_str("{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\",\"description\":\"Text to "
                                "handle.\"},\"force\":{\"type\":\"boolean\"},\"tags\":{\"type\":\"array\",\"items\":{\"type\":"
                                "\"string\",\"enum\":[\"one\",\"two\"]}}},\"required\":[\"text\"]}");
    char *help = toolcli_render_help("fixture", NULL, hs);
    CHECK(strstr(help, "Usage:\n  fixture <text> [OPTIONS] [@FILE] [-]"));
    CHECK(strstr(help, "  <text> <STRING>  Text to handle."));
    CHECK(strstr(help, "--force / --no-force"));
    CHECK(strstr(help, "--tags {one|two}..."));
    free(help);
    json_free(hs);

    /* runner */
    toolcli_result_t r;
    run((const char *const[]){"--help", NULL}, &r);
    CHECK(r.exit_code == 0 && r.help && str_starts(r.out, "fixture") && !g_called);
    toolcli_result_free(&r);
    run((const char *const[]){"hello", NULL}, &r);
    json_t *want = json_parse_str("{\"text\":\"hello\",\"i\":\"Invoking fixture\"}");
    CHECK(r.exit_code == 0 && g_called && json_equal(g_called, want));
    json_free(want);
    toolcli_result_free(&r);
    json_free(g_called);
    g_called = NULL;
    run((const char *const[]){NULL}, &r);
    CHECK(r.exit_code == 2 && !strcmp(r.err, "fixture: missing required argument `text`\nfixture: run `fixture --help`\n") && !g_called);
    toolcli_result_free(&r);
    run((const char *const[]){"--bogus", NULL}, &r);
    CHECK(r.exit_code == 2 && !strcmp(r.err, "fixture: unknown flag `--bogus`\nfixture: run `fixture --help`\n"));
    toolcli_result_free(&r);
    /* help alongside arguments; after `--` it is a literal (omp 80c75a4be8) */
    run((const char *const[]){"hello", "--help", NULL}, &r);
    CHECK(r.exit_code == 0 && r.help && str_starts(r.out, "fixture"));
    toolcli_result_free(&r);
    run((const char *const[]){"--", "--help", NULL}, &r);
    CHECK(r.exit_code == 0 && !r.help && g_called && str_eq(json_get_str(g_called, "text"), "--help"));
    toolcli_result_free(&r);
    json_free(g_called);
    g_called = NULL;

    /* command names and lines */
    CHECK(toolcmd_name_ok("lsp") && toolcmd_name_ok("mcp__srv__tool") && toolcmd_name_ok("a.b-c"));
    CHECK(!toolcmd_name_ok("cd") && !toolcmd_name_ok("echo") && !toolcmd_name_ok("1x") && !toolcmd_name_ok("a/b"));
    strvec_t names = {0};
    strvec_push(&names, "lsp");
    strvec_push(&names, "resolve");
    CHECK(toolcmd_is_line("lsp status", &names));
    CHECK(toolcmd_is_line("lsp status && resolve 'looks right' | lsp hover", &names));
    CHECK(!toolcmd_is_line("lsp status; rm -rf x", &names));
    CHECK(!toolcmd_is_line("lsp status > out.txt", &names));
    CHECK(!toolcmd_is_line("lsp $(whoami)", &names));
    /* quoted or escaped shell characters are plain arguments (omp f4b0660b2d) */
    CHECK(toolcmd_is_line("resolve 'costs $5 `now` > before <b>'", &names));
    CHECK(toolcmd_is_line("resolve \"a > b <c>\" && lsp x\\$y", &names));
    CHECK(toolcmd_is_line("resolve \"\\$HOME\"", &names));
    CHECK(!toolcmd_is_line("resolve \"$HOME\"", &names));
    CHECK(!toolcmd_is_line("resolve \"`id`\"", &names));
    CHECK(!toolcmd_is_line("lsp status <(id)", &names));
    CHECK(!toolcmd_is_line("lsp status \\\n# it's\nrm -rf x", &names));
    CHECK(!toolcmd_is_line("", &names));
    char *inv = toolcmd_invoked("cd x && FOO=1 lsp status", &names);
    CHECK(inv && !strcmp(inv, "lsp"));
    free(inv);
    inv = toolcmd_invoked("echo lsp", &names);
    CHECK(!inv);
    free(inv);
    CHECK(toolcmd_starts_with("resolve ok; echo", &names) && !toolcmd_starts_with("echo; resolve ok", &names));
    json_t *args = json_parse_str("{\"command\":\"  report_issue 'read: x'\"}");
    char *cn = toolcmd_call_name("bash", args);
    CHECK(cn && !strcmp(cn, "report_issue"));
    free(cn);
    CHECK(!toolcmd_call_name("eval", args));
    json_free(args);
    strvec_free(&names);

    /* job ids: 1-2 token slugs of the command (omp async-job-id.test.ts) */
    static const char *const SLUGS[][2] = {
        {"cargo build --release", "cargo-build"},
        {"cargo nextest run", "cargo-nextest"},
        {"cargo +nightly clippy --workspace", "cargo-clippy"},
        {"bun test packages/coding-agent/test/foo.test.ts", "bun-test"},
        {"bun run check", "bun-check"},
        {"npm run build", "npm-build"},
        {"uv run pytest tests/test_auth.py", "uv-pytest"},
        {"git -C /work/pi status", "git-status"},
        {"gh pr checks 2817 --watch", "gh-pr"},
        {"python3 scripts/benchmark.py --runs 5", "python3-benchmark"},
        {"python3 -m pytest -q", "python3-pytest"},
        {"./scripts/install-tests/run-ci.sh", "run-ci"},
        {"cd packages/coding-agent && RUST_LOG=debug cargo test", "cargo-test"},
        {"set -euo pipefail\nexport FOO=1\npytest -q", "pytest"},
        {"nohup env FOO=1 timeout -s TERM 30s make test", "make-test"},
        {"setsid -f make test", "make-test"},
        {"bash -lc \"cd /tmp && npm run lint\"", "npm-lint"},
        {"sleep 2 && echo slow-finished", "sleep"},
        {"sleep 30s", "sleep"},
        {"curl -fsSL https://example.com/install.sh", "curl"},
        {"echo \"hello world\" | tee out.log", "echo"},
        {"for f in *.ts; do wc -l \"$f\"; done", "sh"},
        {"if true; then echo ok; fi", "sh"},
        {"> /tmp/out cargo check 2>&1", "cargo-check"},
        {"# comment only\ncd /tmp", "bash"},
        {"sed s/a/b/ x", "sed"},
        {"", "bash"},
    };
    for (size_t i = 0; i < sizeof SLUGS / sizeof SLUGS[0]; i++) {
        char *slug = job_slug_bash(SLUGS[i][0]);
        if (strcmp(slug, SLUGS[i][1])) fprintf(stderr, "slug %s: %s\n", SLUGS[i][0], slug);
        CHECK(!strcmp(slug, SLUGS[i][1]));
        free(slug);
    }
    char *ts = job_slug_text("Parse the JSON logs");
    CHECK(!strcmp(ts, "parse-json"));
    free(ts);
    ts = job_slug_sanitize("VeryLongFirstSegmentName_SecondLongSegmentName_Third");
    CHECK(ts && !strcmp(ts, "verylongfirsts-secondlongsegm"));
    free(ts);
    CHECK(!job_slug_sanitize("///:::"));
    ts = job_slug_for("eval", "analyze the traces", NULL);
    CHECK(!strcmp(ts, "analyze-traces"));
    free(ts);
    ts = job_slug_for("task", "...", NULL);
    CHECK(!strcmp(ts, "task"));
    free(ts);
    /* a restored id is never handed out again as an automatic slug */
    jobs_t *jm = jobs_new();
    char *j1 = jobs_publish_failed(jm, "bash", "cargo-build", "cargo build", "lost");
    char *j2 = jobs_publish_failed(jm, "bash", NULL, "cargo build --release", "lost");
    char *j3 = jobs_publish_failed(jm, "bash", NULL, "cargo build", "lost");
    CHECK(!strcmp(j1, "cargo-build") && !strcmp(j2, "cargo-build-2") && !strcmp(j3, "cargo-build-3"));
    free(j1);
    free(j2);
    free(j3);
    jobs_free(jm);
    test_waves();
    test_pipe_stages();

    if (fails) fprintf(stderr, "%d failure(s)\n", fails);
    else printf("test_toolcmd ok\n");
    return fails ? 1 : 0;
}
