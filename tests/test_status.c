/* test_status.c - the status line: every segment's terminal look against tests/fixtures/chrome/status.txt (its bytes, escapes
 * written as `\e`; `test_status record` writes it), the segments' views and the composer's facts for a Tern terminal. */
#include "coding/app.h"
#include "coding/goal.h"
#include "config/settings.h"
#include "core/fs.h"
#include "core/proc.h"
#include "session/session.h"
#include "tui/symbols.h"
#include "ui/ui.h"

#include <unistd.h>

static int failures;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);               \
            fprintf(stderr, __VA_ARGS__);                                      \
            fputc('\n', stderr);                                               \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static ai_model_t g_model;
static ui_t *g_u;
static sb_t g_rows;

static void set(const char *path, const char *json) { settings_set_runtime(path, json ? json_parse_str(json) : NULL); }

static ui_t *make_ui(const char *cwd) {
    app_t *a = xcalloc(1, sizeof *a);
    a->agent = agent_new();
    a->session = session_in_memory(cwd);
    a->cwd = xstrdup(cwd);
    a->auto_resolved = -1;
    a->env = xcalloc(1, sizeof *a->env);
    pthread_mutex_init(&a->tier_mu, NULL);
    g_model = (ai_model_t){.provider = "mock", .id = "mock-1", .name = "Mock One", .context_window = 100000, .reasoning = true};
    a->model = &g_model;
    a->thinking = EFFORT_HIGH;
    agent_set_system_prompt(a->agent, "You are a helper.");
    ui_t *u = xcalloc(1, sizeof *u);
    g_ui = u;
    u->app = a;
    int pfd[2];
    if (pipe(pfd) != 0) exit(1);
    u->tui = tui_new(tui_term_new(-1, pfd[1]));
    u->editor = tui_editor_new();
    ui_chrome_setup(u);
    tui_set_focus(u->tui, &u->editor->base);
    return u;
}

/* ---------- the terminal's rows ---------- */

static void row(const char *state, const char *layout, int width) {
    char *s = ui_status_render(g_u, width, layout);
    sb_appendf(&g_rows, "%s/%s/%d ", state, layout, width);
    for (const char *p = s; *p; p++) {
        if (*p == '\x1b') sb_append(&g_rows, "\\e");
        else sb_putc(&g_rows, *p);
    }
    sb_putc(&g_rows, '\n');
    free(s);
}

static void rows(const char *state) {
    row(state, "box", 200);
    row(state, "band", 90);
    row(state, "plain-full", 60);
    row(state, "plain-left", 200);
    row(state, "plain-right", 120);
}

static void all_segments(void) {
    set("statusLine.preset", "\"custom\"");
    set("statusLine.leftSegments", "[\"pi\",\"vim\",\"model\",\"mode\",\"collab\",\"stream\",\"path\",\"git\",\"pr\",\"tree\"]");
    set("statusLine.rightSegments", "[\"session_name\",\"subagents\",\"cache_hit\",\"token_in\",\"token_out\",\"token_total\",\"token_rate\","
                                    "\"cache_read\",\"cache_write\",\"cache\",\"usage\",\"cost\",\"context_pct\",\"context_total\",\"status\"]");
}

static void only(const char *left) {
    set("statusLine.preset", "\"custom\"");
    set("statusLine.leftSegments", left);
    set("statusLine.rightSegments", "[]");
}

static void title(const char *t) {
    session_t *s = g_u->app->session;
    free(s->title);
    s->title = t ? xstrdup(t) : NULL;
}

static void message(const char *json) {
    pthread_mutex_lock(&g_u->app->agent->mu);
    json_push(g_u->app->agent->messages, json_parse_str(json));
    pthread_mutex_unlock(&g_u->app->agent->mu);
}

static void used(int64_t tokens) {
    char *m = xasprintf("{\"role\":\"assistant\",\"stopReason\":\"stop\",\"timestamp\":2,\"content\":[],"
                        "\"usage\":{\"input\":%lld,\"output\":1234,\"cacheRead\":2000,\"cacheWrite\":300}}", (long long)(tokens - 2300));
    message(m);
    free(m);
}

static void model_rows(const char *name) {
    static const char *const SYMBOLS[] = {"unicode", "nerd", "ascii"};
    for (int compact = 1; compact >= 0; compact--) {
        set("statusLine.compactThinkingLevel", compact ? "true" : "false");
        for (size_t i = 0; i < ARRAY_LEN(SYMBOLS); i++) {
            tui_sym_set_preset(SYMBOLS[i]);
            char *state = xasprintf("%s-%s-%s", name, compact ? "compact" : "suffix", SYMBOLS[i]);
            row(state, "plain-left", 200);
            free(state);
        }
    }
    tui_sym_set_preset("unicode");
    set("statusLine.compactThinkingLevel", NULL);
}

static void wait_git(const char *what) {
    for (int i = 0; i < 300; i++) { /* the reads run on threads of their own */
        char *s = ui_status_render(g_u, 300, "plain-left");
        bool there = strstr(s, what) != NULL;
        free(s);
        if (there) return;
        usleep(20000);
    }
    CHECK(false, "git facts did not arrive: %s", what);
}

static bool git(const char *dir, const char *script) {
    const char *argv[] = {"sh", "-c", script, NULL};
    char *out = proc_capture(argv, dir, 20000);
    bool ok = out && strstr(out, "done");
    free(out);
    return ok;
}

static void terminal_rows(const char *repo) {
    app_t *a = g_u->app;
    static const char *const PRESETS[] = {"default", "minimal", "compact", "ascii", "custom"};
    static const char *const SYMBOLS[] = {"unicode", "nerd", "ascii"};
    static const char *const SEPARATORS[] = {"powerline", "powerline-thin", "slash", "pipe", "block", "none", "ascii"};
    static const char *const LAYOUTS[] = {"box", "band", "plain-full", "plain-left", "plain-right"};
    wait_git("?1");
    rows("fresh");
    title("Fix the parser");
    a->total_cost = 0.42;
    used(12345);
    for (size_t p = 0; p < ARRAY_LEN(PRESETS); p++) {
        char *json = xasprintf("\"%s\"", PRESETS[p]);
        set("statusLine.preset", json);
        free(json);
        for (size_t y = 0; y < ARRAY_LEN(SYMBOLS); y++) {
            tui_sym_set_preset(SYMBOLS[y]);
            char *state = xasprintf("%s-%s", PRESETS[p], SYMBOLS[y]);
            for (size_t l = 0; l < ARRAY_LEN(LAYOUTS); l++) row(state, LAYOUTS[l], 200), row(state, LAYOUTS[l], 90), row(state, LAYOUTS[l], 44);
            free(state);
        }
        tui_sym_set_preset("unicode");
    }
    all_segments();
    rows("all");
    for (size_t i = 0; i < ARRAY_LEN(SEPARATORS); i++) {
        char *json = xasprintf("\"%s\"", SEPARATORS[i]), *state = xasprintf("sep-%s", SEPARATORS[i]);
        set("statusLine.separator", json);
        rows(state);
        free(json), free(state);
    }
    set("statusLine.separator", NULL);
    set("statusLine.transparent", "true"), rows("transparent"), set("statusLine.transparent", NULL);
    set("statusLine.sessionAccent", "false"), rows("no-accent"), set("statusLine.sessionAccent", NULL);
    static const char *const LINES[] = {"off", "percentage", "annotated"};
    for (size_t i = 0; i < ARRAY_LEN(LINES); i++) {
        char *json = xasprintf("\"%s\"", LINES[i]);
        set("statusLine.contextLine", json);
        rows(LINES[i]);
        free(json);
    }
    set("statusLine.contextLine", NULL);
    for (int w = 200; w > 0; w -= 9) row("narrow", "box", w), row("narrow", "plain-full", w);
    /* how full the context is */
    static const int64_t USED[] = {3000, 49999, 50000, 70000, 90000, 123456};
    for (size_t i = 0; i < ARRAY_LEN(USED); i++) {
        used(USED[i]);
        char *state = xasprintf("used-%lld", (long long)USED[i]);
        rows(state);
        free(state);
    }
    used(12345);
    set("compaction.enabled", "false"), rows("no-compaction"), set("compaction.enabled", NULL);
    g_model.context_window = 0, rows("no-window"), g_model.context_window = 1000000, rows("million"), g_model.context_window = 100000;
    /* the brand's place */
    static const char *const DRAFTS[] = {"!ls", "!!ls", "$ 1+1", "$$ 1+1", "?why", ""};
    only("[\"pi\",\"model\"]");
    for (size_t i = 0; i < ARRAY_LEN(DRAFTS); i++) {
        tui_editor_set_text(g_u->editor, DRAFTS[i]);
        row(DRAFTS[i], "plain-left", 200);
    }
    only("[\"model\"]");
    tui_editor_set_text(g_u->editor, "!!ls"), row("draft-leads", "band", 90), tui_editor_set_text(g_u->editor, "");
    only("[\"pi\",\"stream\",\"model\"]");
    g_u->focus_id = "Scout", rows("focus"), g_u->focus_id = NULL;
    ui_status_set_recording(true), row("recording", "plain-left", 200), ui_status_set_recording(false);
    /* model */
    only("[\"model\"]");
    model_rows("high");
    a->thinking = EFFORT_OFF, model_rows("off");
    a->auto_thinking = true, model_rows("auto");
    a->auto_resolved = EFFORT_MEDIUM, model_rows("auto-medium");
    a->auto_resolved = EFFORT_OFF, model_rows("auto-off");
    a->auto_thinking = false, a->auto_resolved = -1, a->thinking = EFFORT_HIGH;
    a->advisor_enabled = true, model_rows("advisor-idle");
    a->advisor = (struct advisor *)a, model_rows("advisor"), a->advisor = NULL;
    a->advisor_enabled = false;
    g_model.provider = "openai", g_model.api = "openai-responses", g_model.id = "gpt-5.4";
    a->tiers.openai = "priority", model_rows("fast"), a->tiers.openai = NULL;
    title(NULL), model_rows("untitled"), title("Fix the parser");
    set("statusLine.segmentOptions", "{\"model\":{\"display\":\"full\",\"showProvider\":true,\"maxLength\":14,\"showThinkingLevel\":false}}");
    model_rows("options");
    set("statusLine.segmentOptions", NULL);
    g_model.provider = "mock", g_model.api = NULL, g_model.id = "mock-1";
    g_model.reasoning = false, model_rows("plain"), g_model.reasoning = true;
    a->model = NULL, model_rows("none"), a->model = &g_model;
    /* mode */
    only("[\"mode\"]");
    a->plan_mode = true, row("plan", "plain-left", 200), a->plan_mode = false;
    loop_state_t loop = {.enabled = true};
    g_u->loop = &loop, row("loop", "plain-left", 200);
    loop_limit_init(&loop.limit, LOOP_LIMIT_ITERATIONS, 10, 0);
    loop.has_cond = true, loop.cond = (loop_cond_t){.command = "make -j3 build/tests/test_status && build/tests/test_status", .until = true};
    row("loop-limit", "plain-left", 200);
    loop.paused = true, row("loop-paused", "plain-left", 200), g_u->loop = NULL;
    char *err = NULL;
    CHECK(app_goal_create(a, "ship it", 50000, &err) == 0, "goal: %s", err ? err : "");
    row("goal", "plain-left", 200);
    set("goal.statusInFooter", "false"), row("goal-no-budget", "plain-left", 200), set("goal.statusInFooter", NULL);
    app_goal_pause(a), row("goal-paused", "plain-left", 200);
    app_goal_drop(a);
    /* cost */
    only("[\"cost\"]");
    a->total_cost = 3.52;
    json_set(a->session->header, "forkBaseline", json_parse_str("{\"own\":3.0,\"subagents\":0.1}"));
    row("fork", "plain-left", 200);
    a->total_cost = 1, row("fork-below", "plain-left", 200);
    json_del(a->session->header, "forkBaseline"), a->total_cost = 0;
    row("no-cost", "plain-left", 200);
    /* path and git */
    only("[\"path\",\"git\"]");
    static const char *const OPTIONS[] = {
        "{\"path\":{\"maxLength\":12}}", "{\"path\":{\"maxLength\":12,\"truncate\":\"end\"}}", "{\"path\":{\"stripWorkPrefix\":false}}",
        "{\"git\":{\"showBranch\":false}}", "{\"git\":{\"showUnstaged\":false,\"showUntracked\":false}}",
        "{\"git\":{\"showBranch\":false,\"showUnstaged\":false,\"showStaged\":false,\"showUntracked\":false}}",
    };
    for (size_t i = 0; i < ARRAY_LEN(OPTIONS); i++) {
        set("statusLine.segmentOptions", OPTIONS[i]);
        char *state = xasprintf("options-%zu", i);
        row(state, "plain-left", 200);
        free(state);
    }
    set("statusLine.segmentOptions", NULL);
    set("git.enabled", "false"), row("no-git", "plain-left", 200), set("git.enabled", NULL);
    free(a->cwd);
    a->cwd = path_join(home_dir(), "Projects/deep/er");
    row("projects", "plain-left", 200);
    free(a->cwd);
    a->cwd = path_join(home_dir(), "elsewhere/x");
    row("home", "plain-left", 200);
    free(a->cwd);
    char *wt = path_join(repo, "../side");
    a->cwd = path_normalize(wt);
    free(wt);
    wait_git("side");
    row("worktree", "plain-left", 200);
    free(a->cwd);
    a->cwd = xstrdup(repo);
    /* a running turn, its spinner still */
    only("[\"pi\",\"time_spent\"]");
    tui_set_spinner_interval(0);
    tui_set_motion_effects(false);
    ui_chrome_turn(g_u, true), row("turn", "plain-left", 200);
    ui_status_set_awaiting_answer(g_u, true), row("awaiting", "plain-left", 200), ui_status_set_awaiting_answer(g_u, false);
    ui_chrome_turn(g_u, false);
    row("turn-over", "plain-left", 200);
}

static void test_terminal(const char *repo, bool record) {
    terminal_rows(repo);
    static const char *const PATH = "tests/fixtures/chrome/status.txt";
    if (record) {
        CHECK(fs_write_atomic(PATH, g_rows.s, g_rows.len, 0644) == 0, "cannot write %s", PATH);
        return;
    }
    char *want = fs_read(PATH, NULL);
    CHECK(want != NULL, "missing %s", PATH);
    const char *w = want ? want : "", *g = g_rows.s;
    for (int shown = 0; (*w || *g) && shown < 20;) {
        size_t wl = strcspn(w, "\n"), gl = strcspn(g, "\n");
        if (wl != gl || memcmp(w, g, wl)) {
            size_t at = 0;
            while (at < MIN(wl, gl) && w[at] == g[at]) at++;
            size_t from = at > 40 ? at - 40 : 0;
            CHECK(false, "%.*s, byte %zu\n  want %.*s\n  got  %.*s", (int)strcspn(w, " \n"), w, at, (int)MIN(wl - from, 160), w + from,
                  (int)MIN(gl - from, 160), g + from);
            shown++;
        }
        w += wl + (w[wl] == '\n'), g += gl + (g[gl] == '\n');
    }
    free(want);
}

int main(int argc, char **argv) {
    char *dir = fs_mktempdir("omc-status");
    char *home = path_join(dir, "home"), *tmp = path_join(dir, "tmp"), *repo = path_join(tmp, "some/quite/long/way/down/to/the/repo");
    fs_mkdir_p(home, 0755), fs_mkdir_p(repo, 0755);
    setenv("HOME", home, 1);
    setenv("OMC_CODING_AGENT_DIR", home, 1);
    setenv("TMPDIR", tmp, 1);
    setenv("COLORTERM", "truecolor", 1);
    settings_init(home, NULL);
    tui_theme_set(tui_theme_builtin("titanium", TUI_COLOR_TRUECOLOR));
    tui_sym_set_preset("unicode");
    tui_sym_set_context_icon("windows"); /* the same glyph on every system */
    g_u = make_ui(repo);
    bool terminal = true;
#ifdef _WIN32
    terminal = false; /* other scratch roots and separators: the recorded rows are a POSIX system's */
#endif
    if (terminal && git(repo, "g='git -c user.name=t -c user.email=t@t -c init.defaultBranch=main -c commit.gpgsign=false'; $g init -q && echo a >a && "
                  "echo b >b && $g add a b && $g commit -qm one && $g worktree add -q -b topic ../side && echo c >>a && echo d >>b && "
                  "$g add b && echo e >new && echo done"))
        test_terminal(repo, argc > 1 && !strcmp(argv[1], "record"));
    else printf("the terminal's rows are not compared (no git)\n");
    fs_rm_rf(dir);
    free(dir), free(home), free(tmp), free(repo);
    sb_free(&g_rows);
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
