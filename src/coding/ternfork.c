/* ternfork.c - see ternfork.h */
#include "coding/ternfork.h"

#include "core/fs.h"
#include "core/proc.h"
#include "tui/ansi.h"

#include <errno.h>

#define TIMEOUT_MS 10000 /* TERN_FORK_TIMEOUT_MS */
#define TIMED_OUT 124    /* the exit code of a `tern` command whose daemon did not answer */

const char *tern_pane(void) {
    const char *socket = env_get("TERN_PANE_SOCKET"), *pane = env_get("TERN_PANE");
    if (!socket || !*socket || !pane || !*pane || strspn(pane, "0123456789") != strlen(pane) || strlen(pane) > 15) return NULL;
    return pane;
}

/* the first line of what `tern` printed; owned, NULL when it said nothing */
static char *first_line(const char *text) {
    char *plain = tui_strip_ansi(text ? text : ""), *t = str_trim(plain);
    free(plain);
    t[strcspn(t, "\r\n")] = 0;
    if (*t) return t;
    free(t);
    return NULL;
}

tern_fork_t tern_fork(const strvec_t *argv, const char *cwd, bool tab, char **why) {
    const char *exe = env_get("TERN_EXE");
    char *tern = exe && *exe ? xstrdup(exe) : which("tern");
    if (!tern) {
        *why = xstrdup("the `tern` command was not found");
        return TERN_REFUSED;
    }
    strvec_t cmd = {0};
    strvec_push_own(&cmd, tern);
    if (tab) strvec_push(&cmd, "new"), strvec_push(&cmd, "tab");
    else strvec_push(&cmd, "split"), strvec_push(&cmd, tern_pane()), strvec_push(&cmd, "right");
    strvec_push(&cmd, "--cwd");
    strvec_push(&cmd, cwd);
    strvec_push(&cmd, "--"); /* the words after it reach the new block as they are: Tern quotes them for its shell */
    for (size_t i = 0; i < argv->n; i++) strvec_push(&cmd, argv->v[i]);
    const char **av = xmalloc((cmd.n + 1) * sizeof *av);
    for (size_t i = 0; i < cmd.n; i++) av[i] = cmd.v[i];
    av[cmd.n] = NULL;
    proc_result_t r = {0};
    int rc = proc_run(av, &(proc_opts_t){.timeout_ms = TIMEOUT_MS, .max_output = 64 << 10, .new_session = true}, &r);
    tern_fork_t got = TERN_FORKED;
    if (r.timed_out) {
        got = TERN_UNCONFIRMED;
        *why = xstrdup("Tern fork timed out after 10000ms");
    } else if (rc != 0 || r.spawn_errno) {
        got = TERN_REFUSED;
        *why = xasprintf("cannot run %s: %s", cmd.v[0], strerror(r.spawn_errno ? r.spawn_errno : errno));
    } else if (r.exit_code != 0) {
        got = r.exit_code < 0 || r.exit_code == TIMED_OUT ? TERN_UNCONFIRMED : TERN_REFUSED;
        if (!(*why = first_line(r.err))) *why = xasprintf("`tern` ended with code %d", r.exit_code);
    }
    if (got != TERN_FORKED) LOGW("Tern did not open the fork: %s", *why);
    proc_result_free(&r);
    free(av);
    strvec_free(&cmd);
    return got;
}
