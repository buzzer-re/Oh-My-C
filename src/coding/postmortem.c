/* postmortem.c - termination signals and the live sessions' exit records (omp pi-utils postmortem.ts; AgentSession's
 * postmortem.register / registerFatalRecoveryHint). */
#include "coding/postmortem.h"

#include "coding/agents.h"
#include "coding/restore.h"
#include "core/fs.h"
#include "tools/shell.h"

#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

/* postmortem.ts CLEANUP_DEADLINE_MS */
#define CLEANUP_DEADLINE_MS 10000

static pthread_mutex_t g_live_mu = PTHREAD_MUTEX_INITIALIZER;
static VEC(app_t *) g_live;

void postmortem_register_app(app_t *a) {
    if (!a) return;
    pthread_mutex_lock(&g_live_mu);
    vec_push(&g_live, a);
    pthread_mutex_unlock(&g_live_mu);
}

void postmortem_unregister_app(app_t *a) {
    if (!a) return;
    pthread_mutex_lock(&g_live_mu);
    for (size_t i = 0; i < g_live.n;) {
        if (g_live.v[i] == a) {
            memmove(g_live.v + i, g_live.v + i + 1, (g_live.n - i - 1) * sizeof *g_live.v);
            g_live.n--;
            continue;
        }
        if (g_live.v[i]->spawner == a) g_live.v[i]->spawner = NULL; /* its subagents outlive it (a view pins them) */
        i++;
    }
    pthread_mutex_unlock(&g_live_mu);
}

void postmortem_set_spawner(app_t *child, app_t *spawner) {
    pthread_mutex_lock(&g_live_mu);
    child->spawner = spawner;
    pthread_mutex_unlock(&g_live_mu);
}

void postmortem_cut_off_children(app_t *a) {
    if (!a) return;
    pthread_mutex_lock(&g_live_mu);
    for (size_t i = 0; i < g_live.n; i++) {
        app_t *x = g_live.v[i];
        bool below = false;
        for (app_t *p = x->spawner; p && !below; p = p->spawner) below = p == a;
        if (below && agent_is_running(x->agent)) x->exit_cutoff = true;
    }
    pthread_mutex_unlock(&g_live_mu);
}

void postmortem_record_all(const char *reason) {
    pthread_mutex_lock(&g_live_mu); /* app_free unregisters after its own record: an app stays whole meanwhile */
    for (size_t i = 0; i < g_live.n; i++) app_record_session_exit(g_live.v[i], reason);
    pthread_mutex_unlock(&g_live_mu);
}

const char *postmortem_signal_reason(int sig) {
    return sig == SIGTERM ? "sigterm" : sig == SIGHUP ? "sighup" : sig == SIGINT ? "sigint" : NULL;
}

const char *postmortem_signal_heading(int sig) {
    return sig == SIGTERM ? "\n[Stopped by SIGTERM]" : sig == SIGHUP ? "\n[Stopped by SIGHUP]" : NULL;
}

/* ---------- recovery hints ---------- */

void postmortem_hints_snapshot(postmortem_hints_t *h) {
    memset(h, 0, sizeof *h);
    pthread_mutex_lock(&g_live_mu);
    for (size_t i = 0; i < g_live.n; i++) {
        app_t *x = g_live.v[i];
        if (!x->session || !x->session->persist || !x->session->file) continue;
        const char *id = x->opts.subagent ? agents_id_of(x) : NULL;
        strvec_push(&h->labels, id ? id : x->opts.subagent ? "Agent" : "Main");
        strvec_push(&h->ids, session_id(x->session));
        strvec_push(&h->files, x->session->file);
    }
    pthread_mutex_unlock(&g_live_mu);
}

/* escapeFatalHintText: C0 and C1 controls as \uXXXX */
static void escape_hint(sb_t *b, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p < 0x20 || *p == 0x7f) sb_appendf(b, "\\u%04x", *p);
        else if (*p == 0xC2 && p[1] >= 0x80 && p[1] <= 0x9F) sb_appendf(b, "\\u%04x", *++p);
        else sb_putc(b, (char)*p);
    }
}

void postmortem_hints_write(const postmortem_hints_t *h, const char *heading) {
    sb_t lines = SB_INIT;
    strvec_t seen = {0};
    for (size_t i = 0; i < h->ids.n; i++) {
        /* isSessionConfirmedOnDisk: `--resume <id>` fails on a session that never reached disk */
        if (!fs_exists(h->files.v[i])) continue;
        char *cmd = xasprintf("%s --resume %s", OMC_NAME, h->ids.v[i]);
        if (strvec_contains(&seen, cmd)) {
            free(cmd);
            continue;
        }
        sb_append(&lines, lines.len ? "\n  " : "  ");
        escape_hint(&lines, h->labels.v[i]);
        sb_append(&lines, ": ");
        escape_hint(&lines, cmd);
        strvec_push_own(&seen, cmd);
    }
    strvec_free(&seen);
    if (lines.len) {
        char *out = xasprintf("%s\n[Recovery]\n%s\n", heading ? heading : "", sb_cstr(&lines));
        fflush(stderr);
        ssize_t w = write(2, out, strlen(out));
        (void)w;
        free(out);
    }
    sb_free(&lines);
}

void postmortem_hints_free(postmortem_hints_t *h) {
    strvec_free(&h->labels);
    strvec_free(&h->ids);
    strvec_free(&h->files);
}

/* ---------- headless signal handling ---------- */

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_pipe[2] = {-1, -1};
static bool g_installed;
static volatile sig_atomic_t g_sig;
static int g_phase; /* 1: cleanup ran (exits recorded, teardown issued), 2: main thread done, 3: the deadline ended it */
static postmortem_teardown_fn g_teardown;
static void *g_teardown_ud;
static bool g_wait_main;
static postmortem_hints_t g_hints;

static void on_signal(int sig) {
    int saved = errno;
    unsigned char b = (unsigned char)sig;
    if (g_pipe[1] >= 0) {
        ssize_t r = write(g_pipe[1], &b, 1);
        (void)r;
    }
    errno = saved;
}

static void exit_now(int sig) {
    fflush(stdout);
    fflush(stderr);
    _exit(128 + sig);
}

static void *watcher(void *ud) {
    UNUSED(ud);
    for (;;) {
        unsigned char b;
        ssize_t r = read(g_pipe[0], &b, 1);
        if (r < 0 && errno == EINTR) continue;
        if (r != 1) return NULL;
        int sig = b;
        if (g_sig) continue; /* a repeated signal joins the cleanup under way */
        g_sig = sig;
        postmortem_hints_snapshot(&g_hints); /* providers are read before cleanup, written after it */
        postmortem_record_all(postmortem_signal_reason(sig));
        pthread_mutex_lock(&g_mu); /* held across the callback: postmortem_install(NULL...) waits for it */
        if (g_teardown) g_teardown(g_teardown_ud, sig);
        g_phase = 1;
        pthread_cond_broadcast(&g_cv);
        if (g_wait_main) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += CLEANUP_DEADLINE_MS / 1000;
            while (g_phase < 2)
                if (pthread_cond_timedwait(&g_cv, &g_mu, &ts) == ETIMEDOUT) break;
            if (g_phase >= 2) {
                pthread_mutex_unlock(&g_mu);
                return NULL; /* postmortem_done writes the hints and the main thread exits */
            }
            g_phase = 3; /* "Cleanup deadline exceeded; proceeding with exit" */
            LOGE("Cleanup deadline exceeded; proceeding with exit");
        }
        pthread_mutex_unlock(&g_mu);
        shell_kill_all(); /* the session shells would outlive a process that skips its teardown */
        if (postmortem_signal_heading(sig)) postmortem_hints_write(&g_hints, postmortem_signal_heading(sig));
        exit_now(sig);
    }
}

void postmortem_install(postmortem_teardown_fn teardown, void *ud, bool wait_main) {
    pthread_mutex_lock(&g_mu);
    g_teardown = teardown;
    g_teardown_ud = ud;
    g_wait_main = wait_main;
    if (g_installed) {
        pthread_mutex_unlock(&g_mu);
        return;
    }
    pthread_t t;
    if (pipe(g_pipe) != 0) {
        pthread_mutex_unlock(&g_mu);
        return;
    }
    if (pthread_create(&t, NULL, watcher, NULL) != 0) {
        close(g_pipe[0]);
        close(g_pipe[1]);
        g_pipe[0] = g_pipe[1] = -1;
        pthread_mutex_unlock(&g_mu);
        return;
    }
    pthread_detach(t);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    const int sigs[] = {SIGTERM, SIGHUP, SIGINT};
    for (size_t i = 0; i < ARRAY_LEN(sigs); i++) sigaction(sigs[i], &sa, NULL);
    g_installed = true;
    pthread_mutex_unlock(&g_mu);
}

int postmortem_signal(void) { return g_sig; }

int postmortem_done(int rc) {
    int sig = g_sig;
    if (!sig) return rc;
    pthread_mutex_lock(&g_mu);
    while (g_phase < 1) pthread_cond_wait(&g_cv, &g_mu);
    if (g_phase == 3 || !g_wait_main) { /* the watcher is ending the process */
        pthread_mutex_unlock(&g_mu);
        for (;;) sleep_ms(1000);
    }
    g_phase = 2;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    if (postmortem_signal_heading(sig)) postmortem_hints_write(&g_hints, postmortem_signal_heading(sig));
    postmortem_hints_free(&g_hints);
    return 128 + sig;
}
