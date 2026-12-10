/* test_termlaunch.c - /fork pane|window|tab terminal launches (coding/termlaunch.c, omp subprocess/terminal-launch):
 * multiplexer detection, placement errors, validation, the exact CLI argv per multiplexer (tmux, Zellij, Herdr TUI
 * and desktop, Orca) through a recording CLI runner, and the fork argv (cli/args.c launch_fork_argv). */
#include "cli/args.h"
#include "coding/termlaunch.h"
#include "core/fs.h"
#include "tui/notify.h"

#include <stdio.h>
#include <stdlib.h>

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                               \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

static bool str_is(const char *got, const char *want) {
    if (got && want && !strcmp(got, want)) return true;
    if (got || want) fprintf(stderr, "  got:  %s\n  want: %s\n", got ? got : "(null)", want ? want : "(null)");
    return false;
}

/* ---------- a recording CLI runner with scripted replies ---------- */

typedef struct {
    int rc;
    const char *out;
} reply_t;

static strvec_t g_calls; /* each call's argv joined with " | " */
static strvec_t g_cwds;
static const reply_t *g_replies;
static size_t g_nreplies, g_next;
static char *g_typed_script; /* the script a `herdr pane run` / `hc send` typed, read when it was typed */

static int fake_cli(const strvec_t *argv, const char *cwd, char **out, void *ud) {
    (void)ud;
    sb_t b = SB_INIT;
    for (size_t i = 0; i < argv->n; i++) sb_appendf(&b, "%s%s", i ? " | " : "", argv->v[i]);
    strvec_push_own(&g_calls, sb_detach(&b));
    strvec_push(&g_cwds, cwd);
    const char *last = argv->v[argv->n - 1];
    if (str_starts(last, "/bin/sh ")) {
        free(g_typed_script);
        g_typed_script = fs_read(last + strlen("/bin/sh "), NULL);
    }
    reply_t r = g_next < g_nreplies ? g_replies[g_next] : (reply_t){0, ""};
    g_next++;
    *out = xstrdup(r.out ? r.out : "");
    return r.rc;
}

static void script(const reply_t *replies, size_t n) {
    strvec_free(&g_calls);
    strvec_free(&g_cwds);
    g_replies = replies;
    g_nreplies = n;
    g_next = 0;
    free(g_typed_script);
    g_typed_script = NULL;
    tl_set_cli(fake_cli, NULL);
}
#define SCRIPT(...)                                                                                                    \
    do {                                                                                                               \
        static const reply_t R_[] = {__VA_ARGS__};                                                                     \
        script(R_, sizeof R_ / sizeof *R_);                                                                            \
    } while (0)

static const char *call(size_t i) { return i < g_calls.n ? g_calls.v[i] : NULL; }

static void clear_env(void) {
    static const char *const VARS[] = {"TMUX", "TMUX_PANE", "STY", "ZELLIJ", "HERDR_ENV", "HERDR_PANE_ID", "HERDR_TAB_ID",
                                       "HERDR_WORKSPACE_ID", "HC_TERMINAL_ID", "CMUX_WORKSPACE_ID", "CMUX_SURFACE_ID",
                                       "CMUX_REMOTE_TRANSPORT", "WMUX", "WMUX_SURFACE_ID", "ORCA_PANE_KEY",
                                       "ORCA_WORKTREE_ID", "ORCA_CLI_COMMAND", "ORCA_DEV_REPO_ROOT", "TERM"};
    for (size_t i = 0; i < sizeof VARS / sizeof *VARS; i++) unsetenv(VARS[i]);
}

static strvec_t fork_command(void) {
    strvec_t c = {0};
    const char *const A[] = {"env", "-u", "XDG_DATA_HOME", "OMC_CODING_AGENT_DIR=/a d", "/usr/bin/omc", "--fork", "/s/x;"};
    for (size_t i = 0; i < sizeof A / sizeof *A; i++) strvec_push(&c, A[i]);
    return c;
}

/* launch `placement` in the detected multiplexer with the fork command in /w#1 */
static tl_status_t launch(tl_placement_t placement, tl_result_t *res, char **err) {
    tl_placement_info_t info;
    char *perr = tl_placement(tl_detect_multiplexer(), placement, &info);
    if (perr) {
        *err = perr;
        *res = (tl_result_t){0};
        return TL_ERR_LAUNCH;
    }
    strvec_t cmd = fork_command();
    tl_request_t r = {.multiplexer = info.multiplexer, .placement = placement, .command = &cmd, .cwd = "/w#1",
                      .posix_grammar = info.posix_grammar};
    tl_status_t st = tl_launch(&r, res, err);
    strvec_free(&cmd);
    return st;
}

static void test_detect_and_placement(void) {
    clear_env();
    CHECK(!tl_detect_multiplexer());
    tl_placement_info_t info;
    char *e = tl_placement(NULL, TL_PANE, &info);
    CHECK(str_is(e, "No terminal multiplexer was detected. Supported pane launch providers: Herdr, tmux, Zellij, CMUX, Orca."));
    free(e);
    setenv("TERM", "screen-256color", 1);
    CHECK(str_is(tl_detect_multiplexer(), "screen"));
    e = tl_placement(tl_detect_multiplexer(), TL_WINDOW, &info);
    CHECK(str_is(e, "screen does not support terminal launches: screen has no supported native launch command. "
                    "Supported window launch providers: Herdr, tmux, Zellij, CMUX, Orca."));
    free(e);
    setenv("TMUX", "/tmp/tmux-1/default,1,0", 1);
    CHECK(str_is(tl_detect_multiplexer(), "tmux"));
    setenv("HERDR_PANE_ID", "p1", 1); /* the innermost layer first */
    CHECK(str_is(tl_detect_multiplexer(), "herdr"));
    clear_env();
    setenv("ORCA_PANE_KEY", "  ", 1);
    setenv("ORCA_WORKTREE_ID", "w", 1);
    CHECK(!tl_detect_multiplexer() && !tui_inside_multiplexer());
    setenv("ORCA_PANE_KEY", "t:l", 1);
    CHECK(str_is(tl_detect_multiplexer(), "orca") && !tui_inside_multiplexer());
    clear_env();
    setenv("HC_TERMINAL_ID", "t9", 1);
    CHECK(str_is(tl_detect_multiplexer(), "herdr") && !tui_classify_multiplexer());
    clear_env();
    setenv("CMUX_SURFACE_ID", "s", 1);
    CHECK(!tl_placement(tl_detect_multiplexer(), TL_WINDOW, &info) && str_is(info.display_name, "CMUX") &&
          str_is(info.placement_label, "workspace") && info.posix_grammar);
    setenv("WMUX", "1", 1);
    unsetenv("CMUX_SURFACE_ID");
    e = tl_placement(tl_detect_multiplexer(), TL_PANE, &info);
    CHECK(e && str_starts(e, "wmux does not support terminal launches: ") && strstr(e, "CMUX"));
    free(e);
    CHECK(!tl_placement("zellij", TL_WINDOW, &info) && str_is(info.display_name, "Zellij") &&
          str_is(info.placement_label, "tab") && !info.posix_grammar);
    CHECK(!tl_placement("orca", TL_PANE, &info) && str_is(info.placement_label, "pane") && info.posix_grammar);
    CHECK(!tl_placement("tmux", TL_WINDOW, &info) && str_is(info.placement_label, "window"));
    clear_env();
}

static void test_validate(void) {
    strvec_t cmd = fork_command();
    tl_request_t r = {.multiplexer = "tmux", .placement = TL_PANE, .command = &cmd, .cwd = "rel"};
    char *e = tl_validate(&r);
    CHECK(str_is(e, "A terminal launch working directory must be an absolute path."));
    free(e);
    r.cwd = "";
    e = tl_validate(&r);
    CHECK(str_is(e, "A terminal launch requires a valid working directory."));
    free(e);
    r.cwd = "/w";
    CHECK(!tl_validate(&r));
    r.posix_grammar = true;
    e = tl_validate(&r);
    CHECK(str_is(e, "tmux launch does not use a shell-grammar assertion."));
    free(e);
    r.multiplexer = "orca";
    r.posix_grammar = false;
    e = tl_validate(&r);
    CHECK(str_is(e, "orca shell-input launch requires shellGrammar: \"posix\" to confirm the destination shell grammar."));
    free(e);
    r.posix_grammar = true;
    r.cwd = "/w\x1b[31m";
    e = tl_validate(&r);
    CHECK(str_is(e, "Shell-input launch working directories cannot contain terminal control bytes."));
    free(e);
    r.cwd = "/w";
    strvec_push(&cmd, "a\xc2\x85"); /* U+0085, a C1 control */
    e = tl_validate(&r);
    CHECK(str_is(e, "Shell-input command arguments cannot contain terminal control bytes."));
    free(e);
    strvec_free(&cmd);
}

static void test_quote(void) {
    strvec_t a = {0};
    strvec_push(&a, "it's");
    strvec_push(&a, "");
    strvec_push(&a, "caf\xc3\xa9!");
    char *q = tl_quote_posix_argv(&a);
    CHECK(str_is(q, "'it'\\''s' '' 'caf\xc3\xa9!'"));
    free(q);
    q = tl_quote_posix_argv_ascii_safe(&a, "/d\xc3\xa9");
    CHECK(str_is(q, "cd '/d'\"$(printf '\\303\\251')\" && 'it'\\''s' '' 'caf'\"$(printf '\\303\\251')\"'!'"));
    free(q);
    strvec_free(&a);
}

static void test_tmux(void) {
    clear_env();
    setenv("TMUX", "/tmp/tmux-1/default,1,0", 1);
    setenv("TMUX_PANE", "%3", 1);
    tl_result_t res;
    char *err = NULL;
    SCRIPT({0, "%12\n"});
    CHECK(launch(TL_PANE, &res, &err) == TL_OK && str_is(res.id, "%12"));
    CHECK(str_is(call(0), "tmux | split-window | -h | -c | /w##1 | -t | %3 | -P | -F | #{pane_id} | -- | env | -u | "
                          "XDG_DATA_HOME | OMC_CODING_AGENT_DIR=/a d | /usr/bin/omc | --fork | /s/x\\;"));
    CHECK(g_cwds.n == 1 && str_is(g_cwds.v[0], "/w#1"));
    tl_result_free(&res);

    SCRIPT({0, "@4"});
    CHECK(launch(TL_WINDOW, &res, &err) == TL_OK && str_is(res.id, "@4"));
    CHECK(str_is(call(0), "tmux | new-window | -c | /w##1 | -P | -F | #{window_id} | -- | env | -u | XDG_DATA_HOME | "
                          "OMC_CODING_AGENT_DIR=/a d | /usr/bin/omc | --fork | /s/x\\;"));
    tl_result_free(&res);

    SCRIPT({0, "%x"});
    CHECK(launch(TL_PANE, &res, &err) == TL_ERR_LAUNCH && str_is(err, "tmux split-window returned an invalid ID."));
    free(err);
    SCRIPT({0, "%1\n%2\n"});
    CHECK(launch(TL_PANE, &res, &err) == TL_ERR_LAUNCH && str_is(err, "tmux split-window did not return a valid ID."));
    free(err);
    SCRIPT({1, ""});
    CHECK(launch(TL_WINDOW, &res, &err) == TL_ERR_LAUNCH && str_is(err, "tmux new-window failed (exit 1)."));
    free(err);
    SCRIPT({-1, ""});
    CHECK(launch(TL_WINDOW, &res, &err) == TL_ERR_LAUNCH && str_is(err, "tmux new-window did not exit successfully."));
    free(err);
    SCRIPT({-2, ""});
    CHECK(launch(TL_PANE, &res, &err) == TL_ERR_LAUNCH && str_is(err, "tmux split-window could not start its CLI."));
    free(err);
    unsetenv("TMUX_PANE");
    SCRIPT({0, ""});
    CHECK(launch(TL_PANE, &res, &err) == TL_ERR_LAUNCH &&
          str_is(err, "tmux split-window requires a target pane ID or TMUX_PANE.") && g_calls.n == 0);
    free(err);
    /* classified by TERM alone: no session to launch into */
    unsetenv("TMUX");
    setenv("TERM", "tmux-256color", 1);
    CHECK(launch(TL_WINDOW, &res, &err) == TL_ERR_LAUNCH &&
          str_is(err, "tmux launch requires an active TMUX session or an explicit target."));
    free(err);
    clear_env();
}

static void test_zellij(void) {
    clear_env();
    setenv("ZELLIJ", "0", 1);
    tl_result_t res;
    char *err = NULL;
    SCRIPT({0, "7\n"});
    CHECK(launch(TL_PANE, &res, &err) == TL_OK && str_is(res.id, "terminal_7"));
    CHECK(str_is(call(0), "zellij | action | new-pane | --direction | right | --cwd | /w#1 | -- | env | -u | "
                          "XDG_DATA_HOME | OMC_CODING_AGENT_DIR=/a d | /usr/bin/omc | --fork | /s/x;"));
    tl_result_free(&res);
    SCRIPT({0, ""}); /* before 0.44.0: no pane ID */
    CHECK(launch(TL_PANE, &res, &err) == TL_OK && !res.id);
    SCRIPT({0, "pane-7"});
    CHECK(launch(TL_PANE, &res, &err) == TL_ERR_LAUNCH && str_is(err, "zellij new-pane returned an invalid ID."));
    free(err);

    SCRIPT({0, "zellij 0.43.1\n"});
    CHECK(launch(TL_WINDOW, &res, &err) == TL_ERR_LAUNCH &&
          str_is(err, "zellij new-tab -- <command> requires Zellij 0.44.0 or newer (found 0.43.1).") && g_calls.n == 1 &&
          str_is(call(0), "zellij | --version"));
    free(err);
    SCRIPT({0, "zellij\n"});
    CHECK(launch(TL_WINDOW, &res, &err) == TL_ERR_LAUNCH &&
          str_is(err, "zellij new-tab -- <command> requires Zellij 0.44.0 or newer, and the installed version could not "
                      "be determined."));
    free(err);
    SCRIPT({0, "zellij 0.44.2"}, {0, "3\n"});
    CHECK(launch(TL_WINDOW, &res, &err) == TL_OK && str_is(res.id, "3"));
    CHECK(str_is(call(1), "zellij | action | new-tab | --cwd | /w#1 | -- | env | -u | XDG_DATA_HOME | "
                          "OMC_CODING_AGENT_DIR=/a d | /usr/bin/omc | --fork | /s/x;"));
    tl_result_free(&res);
    clear_env();
}

#ifndef _WIN32
#define SCRIPT_BODY "rm -rf -- '%s'\n'env' '-u' 'XDG_DATA_HOME' 'OMC_CODING_AGENT_DIR=/a d' '/usr/bin/omc' '--fork' '/s/x;'\n"

/* the typed launch line `/bin/sh <dir>/launch` of call `i`: checks the script it ran, returns its dir (owned) */
static char *typed_dir(size_t i) {
    const char *c = call(i);
    const char *sh = c ? strstr(c, "/bin/sh ") : NULL;
    if (!sh || !str_ends(sh, "/launch")) return NULL;
    char *dir = xstrndup(sh + strlen("/bin/sh "), strlen(sh) - strlen("/bin/sh ") - strlen("/launch"));
    char *want = xasprintf(SCRIPT_BODY, dir);
    CHECK(str_is(g_typed_script, want));
    CHECK(strstr(dir, "/omc-herdr-") != NULL);
    free(want);
    return dir;
}

static void test_herdr(void) {
    clear_env();
    setenv("HERDR_ENV", "1", 1);
    setenv("HERDR_PANE_ID", "w1-p2", 1);
    setenv("HERDR_WORKSPACE_ID", "w1", 1);
    tl_result_t res;
    char *err = NULL;
    SCRIPT({0, "{\"result\":{\"pane\":{\"pane_id\":\"w1-p5\"}}}"}, {0, ""});
    CHECK(launch(TL_PANE, &res, &err) == TL_OK && str_is(res.id, "w1-p5"));
    CHECK(str_is(call(0), "herdr | pane | split | w1-p2 | --direction | right | --cwd | /w#1"));
    CHECK(str_starts(call(1), "herdr | pane | run | w1-p5 | /bin/sh /"));
    char *dir = typed_dir(1);
    CHECK(dir && fs_is_dir(dir)); /* the script removes itself once it runs */
    if (dir) fs_rm_rf(dir);
    free(dir);
    tl_result_free(&res);

    /* typing fails: the pane is closed and the script removed */
    SCRIPT({0, "{\"result\":{\"pane\":{\"pane_id\":\"w1-p6\"}}}"}, {2, ""}, {0, ""});
    CHECK(launch(TL_PANE, &res, &err) == TL_ERR_LAUNCH && str_is(err, "herdr pane run failed (exit 2)."));
    free(err);
    dir = typed_dir(1);
    CHECK(dir && !fs_exists(dir));
    free(dir);
    CHECK(str_is(call(2), "herdr | pane | close | w1-p6"));

    SCRIPT({0, "{\"result\":{\"tab\":{\"tab_id\":\"w1-t3\"},\"root_pane\":{\"pane_id\":\"w1-p9\"}}}"}, {0, ""});
    CHECK(launch(TL_WINDOW, &res, &err) == TL_OK && str_is(res.id, "w1-t3"));
    CHECK(str_is(call(0), "herdr | tab | create | --workspace | w1 | --cwd | /w#1"));
    CHECK(str_starts(call(1), "herdr | pane | run | w1-p9 | /bin/sh /"));
    dir = typed_dir(1);
    if (dir) fs_rm_rf(dir);
    free(dir);
    tl_result_free(&res);

    SCRIPT({0, "{\"result\":{\"tab\":{\"tab_id\":\"w1-t3\"}}}"});
    CHECK(launch(TL_WINDOW, &res, &err) == TL_ERR_LAUNCH && str_is(err, "Herdr tab create returned incomplete IDs."));
    free(err);
    SCRIPT({0, "not json"});
    CHECK(launch(TL_PANE, &res, &err) == TL_ERR_LAUNCH && str_is(err, "herdr pane split returned invalid JSON."));
    free(err);

    /* the Herdr desktop app (herdr-core): labels place the terminal */
    clear_env();
    setenv("HC_TERMINAL_ID", "t1", 1);
    SCRIPT({0, "{\"labels\":{\"herdr.space\":\"sp\",\"herdr.tab\":\"tb\"}}"}, {0, "{\"address\":\"t7\"}"}, {0, ""});
    CHECK(launch(TL_PANE, &res, &err) == TL_OK && str_is(res.id, "t7"));
    CHECK(str_is(call(0), "hc | get | --json | -- | t1"));
    CHECK(str_is(call(1), "hc | run | --bg | --json | --no-parent | --cwd | /w#1 | --label | herdr.space=sp | --label | "
                          "herdr.tab=tb"));
    CHECK(str_starts(call(2), "hc | send | --json | -- | t7 | /bin/sh /"));
    dir = typed_dir(2);
    if (dir) fs_rm_rf(dir);
    free(dir);
    tl_result_free(&res);
    SCRIPT({0, "{\"labels\":{\"herdr.space\":\"sp\"}}"}, {0, "{\"address\":\"t8\"}"}, {0, ""});
    CHECK(launch(TL_WINDOW, &res, &err) == TL_OK && str_is(res.id, "t8"));
    CHECK(str_is(call(1), "hc | run | --bg | --json | --no-parent | --cwd | /w#1 | --label | herdr.space=sp"));
    dir = typed_dir(2);
    if (dir) fs_rm_rf(dir);
    free(dir);
    tl_result_free(&res);
    SCRIPT({0, "{\"labels\":{\"herdr.space\":\"sp\"}}"});
    CHECK(launch(TL_PANE, &res, &err) == TL_ERR_LAUNCH &&
          str_is(err, "Herdr desktop pane launch requires a terminal shown in a Herdr tab.") && g_calls.n == 1);
    free(err);
    clear_env();
}
#endif

/* terminal-launch/cmux.ts: the ambient workspace and surface; the JSON envelope's `data` holds the ids */
static void test_cmux(void) {
    clear_env();
    setenv("CMUX_WORKSPACE_ID", "ws1", 1);
    setenv("CMUX_SURFACE_ID", "sf2", 1);
    tl_result_t res;
    char *err = NULL;
    const char *cmd = "'env' '-u' 'XDG_DATA_HOME' 'OMC_CODING_AGENT_DIR=/a d' '/usr/bin/omc' '--fork' '/s/x;'";
    SCRIPT({0, "{\"ok\":true,\"data\":{\"pane_ref\":\"p:7\"}}"});
    CHECK(launch(TL_PANE, &res, &err) == TL_OK && str_is(res.id, "p:7"));
    char *want = xasprintf("cmux | --json | new-split | right | --workspace | ws1 | --surface | sf2 | --command | cd '/w#1' && %s", cmd);
    CHECK(str_is(call(0), want));
    free(want);
    tl_result_free(&res);

    SCRIPT({0, "{\"workspace_id\":42}"});
    CHECK(launch(TL_WINDOW, &res, &err) == TL_OK && str_is(res.id, "42"));
    want = xasprintf("cmux | --json | workspace | create | --cwd | /w#1 | --command | %s", cmd);
    CHECK(str_is(call(0), want));
    free(want);
    tl_result_free(&res);

    SCRIPT({0, "{\"ok\":false,\"error\":\"no surface\"}"});
    CHECK(launch(TL_PANE, &res, &err) == TL_ERR_LAUNCH && str_is(err, "CMUX new-split returned an unsuccessful response."));
    free(err);
    err = NULL;

    setenv("CMUX_WORKSPACE_ID", "", 1);
    unsetenv("CMUX_SURFACE_ID");
    setenv("CMUX_REMOTE_TRANSPORT", "ssh", 1); /* detected, but no context to launch into */
    SCRIPT({0, "{}"});
    CHECK(launch(TL_WINDOW, &res, &err) == TL_ERR_LAUNCH &&
          str_is(err, "CMUX launch requires a CMUX context or explicit target ID.") && !call(0));
    free(err);
}

static void test_orca(void) {
    clear_env();
    setenv("ORCA_PANE_KEY", "tab1:leaf2", 1);
    setenv("ORCA_WORKTREE_ID", "wt", 1);
    setenv("ORCA_CLI_COMMAND", " orca-x ", 1);
    tl_result_t res;
    char *err = NULL;
    const char *shell = "cd '/w#1' && 'env' '-u' 'XDG_DATA_HOME' 'OMC_CODING_AGENT_DIR=/a d' '/usr/bin/omc' '--fork' "
                        "'/s/x;'";
    SCRIPT({0, "{\"ok\":true,\"result\":{\"terminal\":{\"handle\":\"h9\",\"surface\":\"background\"}}}"});
    CHECK(launch(TL_WINDOW, &res, &err) == TL_OK && str_is(res.id, "h9") &&
          str_is(res.warning, "Orca could not show the tab; the command is running in a background terminal."));
    char *want = xasprintf("orca-x | terminal | create | --worktree=id:wt | --command=%s | --json", shell);
    CHECK(str_is(call(0), want));
    free(want);
    tl_result_free(&res);

    SCRIPT({0, "{\"ok\":true,\"result\":{\"terminals\":[{\"handle\":\"h1\",\"worktreeId\":\"wt\",\"tabId\":\"tab1\","
               "\"leafId\":\"leaf1\"}],\"truncated\":true,\"totalCount\":2}}"},
           {0, "{\"ok\":true,\"result\":{\"terminals\":[{\"handle\":\"h1\",\"worktreeId\":\"wt\",\"tabId\":\"tab1\","
               "\"leafId\":\"leaf1\"},{\"handle\":\"h2\",\"worktreeId\":\"wt\",\"tabId\":\"tab1\",\"leafId\":\"leaf2\"}],"
               "\"truncated\":false,\"totalCount\":2}}"},
           {0, "{\"ok\":true,\"result\":{\"split\":{\"handle\":\"h3\"}}}"});
    CHECK(launch(TL_PANE, &res, &err) == TL_OK && str_is(res.id, "h3") && !res.warning);
    CHECK(str_is(call(0), "orca-x | terminal | list | --worktree=id:wt | --json"));
    CHECK(str_is(call(1), "orca-x | terminal | list | --worktree=id:wt | --limit=2 | --json"));
    want = xasprintf("orca-x | terminal | split | --terminal=h2 | --direction=horizontal | --command=%s | --json", shell);
    CHECK(str_is(call(2), want));
    free(want);
    tl_result_free(&res);

    SCRIPT({0, "{\"ok\":true,\"result\":{\"terminals\":[],\"truncated\":false,\"totalCount\":0}}"});
    CHECK(launch(TL_PANE, &res, &err) == TL_ERR_LAUNCH &&
          str_is(err, "Orca could not resolve ORCA_PANE_KEY to a terminal handle."));
    free(err);
    SCRIPT({0, "{\"ok\":false}"});
    CHECK(launch(TL_WINDOW, &res, &err) == TL_ERR_LAUNCH &&
          str_is(err, "Orca terminal create returned an unsuccessful response."));
    free(err);
    unsetenv("ORCA_CLI_COMMAND");
    SCRIPT({0, "{\"ok\":true,\"result\":{\"terminal\":{\"handle\":\"h9\"}}}"});
    CHECK(launch(TL_WINDOW, &res, &err) == TL_OK && !res.warning);
    CHECK(str_starts(call(0), "orca | terminal | create | ")); /* inside an Orca terminal */
    tl_result_free(&res);
    clear_env();
}

static void test_fork_argv(void) {
    char *argv[] = {"omc",      "--model",   "a/b",       "--config", "c.yml", "--api-key=k", "--fork", "f.jsonl",
                    "-c",       "--thinking", "high",     "--tools",  "read",  "--cwd",       "/x",     "hello",
                    "--prompt-cache-key", "k2", "--", "--verbose", NULL};
    launch_remember_argv(20, argv);
    strvec_t kept = launch_fork_argv();
    sb_t b = SB_INIT;
    for (size_t i = 0; i < kept.n; i++) sb_appendf(&b, "%s%s", i ? " " : "", kept.v[i]);
    CHECK(str_is(sb_cstr(&b), "--api-key=k --tools read"));
    CHECK(launch_argv_has_api_key(&kept));
    sb_free(&b);
    strvec_free(&kept);
    char *argv2[] = {"omc", "--system-prompt", "--api-key", "--tools", "read", NULL};
    launch_remember_argv(5, argv2);
    kept = launch_fork_argv();
    CHECK(kept.n == 4 && !launch_argv_has_api_key(&kept)); /* the flag is --system-prompt's value */
    strvec_free(&kept);
}

int main(void) {
    char *home = fs_mktempdir("omc-test-termlaunch-");
    setenv("HOME", home, 1);
    setenv("OMC_CODING_AGENT_DIR", home, 1);
    setenv("TMPDIR", home, 1);
    test_detect_and_placement();
    test_validate();
    test_quote();
    test_tmux();
    test_zellij();
#ifndef _WIN32
    test_herdr();
#endif
    test_orca();
    test_cmux();
    test_fork_argv();
    tl_set_cli(NULL, NULL);
    fs_rm_rf(home);
    free(home);
    strvec_free(&g_calls);
    strvec_free(&g_cwds);
    free(g_typed_script);
    if (fails) fprintf(stderr, "%d failure(s)\n", fails);
    return fails != 0;
}
