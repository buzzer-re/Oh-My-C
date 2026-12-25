/* vcs.c - the checkout's branch, worktree and change counts for the status line (the VCS half of omp
 * modes/interactive/status-line.ts). Reads happen on threads of their own: when a run starts, when a turn ends and after a user
 * `!` / `$` command, never polled (omp 8b4f42c26f, 3312978e51). They start at least VCS_READ_INTERVAL_MS apart; a skipped one is
 * owed and paid on a timer once the run yields. */
#include "ui/status/status.h"

#include "core/proc.h"

#define VCS_READ_INTERVAL_MS 5000
#define GIT_HEAD_FIRST_WAIT_MS 100

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    /* change counts */
    int64_t git_fetched;
    bool git_inflight, git_have;
    int staged, unstaged, untracked;
    /* branch + worktree label */
    pthread_cond_t head_cv;
    char *head_cwd, *head_branch, *head_label;
    bool head_inflight, head_waited;
    bool stale_head, stale_status, owed;
    int64_t read_at;
    int timer;
} g_vcs = {.head_cv = PTHREAD_COND_INITIALIZER, .stale_head = true, .stale_status = true};

static char *find_git_dir(const char *cwd, char **root) {
    char *d = xstrdup(cwd);
    for (int depth = 0; depth < 64; depth++) {
        char *g = path_join(d, ".git");
        if (fs_is_dir(g)) {
            *root = d;
            return g;
        }
        if (fs_is_file(g)) { /* worktree / submodule: "gitdir: <path>" */
            char *txt = fs_read_limit(g, 4096, NULL, NULL);
            free(g);
            if (txt && str_starts(txt, "gitdir:")) {
                char *t = str_trim(txt + 7);
                char *abs = path_abs(t, d);
                free(t);
                free(txt);
                *root = d;
                return abs;
            }
            free(txt);
            *root = d;
            return NULL;
        }
        free(g);
        if (path_is_root(d) || !*d) break;
        char *p = path_dirname(d);
        free(d);
        d = p;
    }
    free(d);
    *root = NULL;
    return NULL;
}

static char *git_branch(const char *cwd) {
    char *root = NULL;
    char *gd = find_git_dir(cwd, &root);
    free(root);
    if (!gd) return NULL;
    char *head = path_join(gd, "HEAD");
    free(gd);
    char *txt = fs_read_limit(head, 4096, NULL, NULL);
    free(head);
    if (!txt) return NULL;
    char *t = str_trim(txt);
    free(txt);
    char *r;
    if (str_starts(t, "ref:")) {
        char *ref = str_trim(t + 4);
        r = xstrdup(str_starts(ref, "refs/heads/") ? ref + 11 : ref);
        free(ref);
    } else {
        r = xstrdup("detached");
    }
    free(t);
    return r;
}

/* resolveWorktreeContext + the path segment's label: NULL unless `cwd` is in a linked worktree (its .git is a file
 * naming <common>/worktrees/<name> with a commondir); else "<project>" or "<project>/<worktree dir>" (owned) */
static char *worktree_label(const char *cwd) {
    char *root = NULL;
    char *gd = find_git_dir(cwd, &root);
    char *label = NULL;
    char *cdf = gd ? path_join(gd, "commondir") : NULL;
    char *common_rel = cdf ? fs_read_limit(cdf, 4096, NULL, NULL) : NULL;
    if (gd && root && common_rel) {
        char *t = str_trim(common_rel);
        char *common = path_abs(t, gd);
        free(t);
        char *primary = !strcmp(path_basename(common), ".git") ? path_dirname(common) : xstrdup(common);
        const char *base = path_basename(primary);
        size_t bl = strlen(base);
        char *project = bl > 4 && str_ends(base, ".git") ? xstrndup(base, bl - 4) : xstrdup(base);
        if (*project) {
            char *branch = git_branch(cwd);
            const char *wt = path_basename(root);
            label = str_eq(branch, wt) ? xstrdup(project) : xasprintf("%s/%s", project, wt);
            free(branch);
        }
        free(project);
        free(primary);
        free(common);
    }
    free(common_rel);
    free(cdf);
    free(gd);
    free(root);
    return label;
}

static void *git_head_thread(void *arg) {
    char *cwd = arg;
    char *branch = git_branch(cwd), *label = worktree_label(cwd);
    pthread_mutex_lock(&g_mu);
    bool changed = !str_eq(g_vcs.head_cwd, cwd) || !str_eq(g_vcs.head_branch, branch) || !str_eq(g_vcs.head_label, label);
    free(g_vcs.head_cwd), free(g_vcs.head_branch), free(g_vcs.head_label);
    g_vcs.head_cwd = cwd, g_vcs.head_branch = branch, g_vcs.head_label = label;
    g_vcs.head_inflight = g_vcs.head_waited = false;
    pthread_cond_broadcast(&g_vcs.head_cv);
    pthread_mutex_unlock(&g_mu);
    if (changed && g_ui && g_ui->tui) tui_request_render(g_ui->tui);
    return NULL;
}

/* omp's footer caches the branch (#cachedBranch) instead of reading it on every render. Stale values come back at
 * once while a refresh runs; only the first read for a directory waits, briefly, so the first frame has the branch.
 * Both results are owned; either can be NULL. */
void status_git_head(const char *cwd, char **branch, char **label) {
    pthread_mutex_lock(&g_mu);
    bool same = str_eq(g_vcs.head_cwd, cwd);
    if (!g_vcs.head_inflight && (!same || g_vcs.stale_head)) {
        g_vcs.head_inflight = true;
        g_vcs.stale_head = false;
        g_vcs.read_at = mono_ms();
        g_vcs.owed = false;
        pthread_t th;
        if (pthread_create(&th, NULL, git_head_thread, xstrdup(cwd)) == 0) pthread_detach(th);
        else g_vcs.head_inflight = false;
    }
    if (!same && g_vcs.head_inflight && !g_vcs.head_waited) {
        g_vcs.head_waited = true; /* once: a read that never returns must not slow every later frame */
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += GIT_HEAD_FIRST_WAIT_MS * 1000000L;
        if (until.tv_nsec >= 1000000000L) until.tv_sec++, until.tv_nsec -= 1000000000L;
        while (g_vcs.head_inflight && !str_eq(g_vcs.head_cwd, cwd))
            if (pthread_cond_timedwait(&g_vcs.head_cv, &g_mu, &until) != 0) break;
        same = str_eq(g_vcs.head_cwd, cwd);
    }
    *branch = same && g_vcs.head_branch ? xstrdup(g_vcs.head_branch) : NULL;
    *label = same && g_vcs.head_label ? xstrdup(g_vcs.head_label) : NULL;
    pthread_mutex_unlock(&g_mu);
}

static void *git_status_thread(void *arg) {
    char *cwd = arg;
    const char *argv[] = {"git", "--no-optional-locks", "status", "--porcelain=v1", "-z", "--untracked-files=normal", NULL};
    char *out = proc_capture(argv, cwd, 5000);
    int st = 0, un = 0, ut = 0;
    bool ok = out != NULL;
    if (out) {
        /* -z records: "XY path\0" (renames carry an extra "\0orig") */
        const char *p = out;
        while (*p) {
            size_t n = strlen(p);
            if (n >= 3) {
                char x = p[0], y = p[1];
                if (x == '?' && y == '?') ut++;
                else {
                    if (x != ' ' && x != '!') st++;
                    if (y != ' ' && y != '!') un++;
                }
                if (x == 'R' || x == 'C') {
                    p += n + 1;
                    if (*p) p += strlen(p);
                }
            }
            p += n + 1;
        }
        free(out);
    }
    pthread_mutex_lock(&g_mu);
    bool changed = !g_vcs.git_have || g_vcs.staged != st || g_vcs.unstaged != un || g_vcs.untracked != ut;
    if (ok) g_vcs.staged = st, g_vcs.unstaged = un, g_vcs.untracked = ut, g_vcs.git_have = true;
    g_vcs.git_fetched = mono_ms();
    g_vcs.git_inflight = false;
    pthread_mutex_unlock(&g_mu);
    if (changed && g_ui && g_ui->tui) tui_request_render(g_ui->tui);
    free(cwd);
    return NULL;
}

bool status_git_counts(const char *cwd, int *st, int *un, int *ut) {
    pthread_mutex_lock(&g_mu);
    bool stale = !g_vcs.git_inflight && (!g_vcs.git_fetched || g_vcs.stale_status);
    if (stale) {
        g_vcs.git_inflight = true;
        g_vcs.stale_status = false;
        g_vcs.read_at = mono_ms();
        g_vcs.owed = false;
        pthread_t th;
        if (pthread_create(&th, NULL, git_status_thread, xstrdup(cwd)) == 0) pthread_detach(th);
        else g_vcs.git_inflight = false;
    }
    bool have = g_vcs.git_have;
    *st = g_vcs.staged, *un = g_vcs.unstaged, *ut = g_vcs.untracked;
    pthread_mutex_unlock(&g_mu);
    return have;
}

/* #markVcsStale: the repository may have changed; read on the next paint, or owe the read when the last one started
 * too recently */
void ui_statusline_vcs_mark(void) {
    pthread_mutex_lock(&g_mu);
    if (mono_ms() - g_vcs.read_at >= VCS_READ_INTERVAL_MS) g_vcs.stale_head = g_vcs.stale_status = true;
    else g_vcs.owed = true;
    pthread_mutex_unlock(&g_mu);
}

static void vcs_owed_cb(void *ud) {
    ui_t *u = ud;
    pthread_mutex_lock(&g_mu);
    g_vcs.timer = 0;
    g_vcs.stale_head = g_vcs.stale_status = true;
    pthread_mutex_unlock(&g_mu);
    if (u && u->tui) tui_request_render(u->tui);
}

/* the checkout is this program's to show again: what was read before may be old */
void status_vcs_invalidate(void) {
    pthread_mutex_lock(&g_mu);
    g_vcs.stale_head = g_vcs.stale_status = true;
    pthread_mutex_unlock(&g_mu);
}

/* #settleVcs: nothing marks the facts stale for a while (the run yielded): pay an owed read once the interval passed */
void ui_statusline_vcs_settle(ui_t *u) {
    pthread_mutex_lock(&g_mu);
    bool arm = g_vcs.owed && !g_vcs.timer && u && u->tui;
    int64_t wait = MAX(0, g_vcs.read_at + VCS_READ_INTERVAL_MS - mono_ms());
    pthread_mutex_unlock(&g_mu);
    if (!arm) return;
    int id = tui_add_timer(u->tui, (int)MAX(1, wait), false, vcs_owed_cb, u);
    pthread_mutex_lock(&g_mu);
    g_vcs.timer = id;
    pthread_mutex_unlock(&g_mu);
}

/* refreshVcs: after a user `!` / `$` command (no run follows to yield, so settle now) */
void ui_statusline_refresh_vcs(ui_t *u) {
    ui_statusline_vcs_mark();
    ui_statusline_vcs_settle(u);
    if (u && u->tui) tui_request_render(u->tui);
}
