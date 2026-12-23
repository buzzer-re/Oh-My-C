/* shjobs.c - shell background jobs (see shjobs.h) */
#include "shjobs.h"

#include "artifacts.h"
#include "jobout.h"
#include "jobs.h"
#include "jobtext.h"
#include "leftover.h"
#include "outsink.h"
#include "shell.h"

#include "config/settings.h"
#include "config/usage.h"
#include "prompt/template.h"
#include "tui/ansi.h"

#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>

#define DEFAULT_BASH_TIMEOUT_MS (300 * 1000) /* TOOL_TIMEOUTS.bash.default */
#define SCAN_SLACK_MS 20                     /* /proc start times are in clock ticks */
#define TERM_GRACE_MS 2000                   /* a cancelled job's tree gets SIGTERM, then SIGKILL */
#define TAIL_COLUMNS 240

enum { TIMEOUT_OMITTED, TIMEOUT_FINITE, TIMEOUT_UNLIMITED };

struct shjobs_launch {
    char *env;                 /* SHJOB_ENV=<pid>.<n> */
    char *cwd, *intent, *notify;
    artifact_store_t *artifacts; /* where a settled job's output is saved (NULL: none) */
    int kind;
    int64_t timeout_ms, admin_cap_ms;
    bool strict, interactive;
    int64_t since;      /* ptab clock at the run's start */
    int64_t started_at; /* epoch ms at the run's start */
};

static uint64_t g_seq;

shjobs_launch_t *shjobs_launch_new(const char *cwd, const char *intent, double seconds, int64_t timeout_ms, const char *notify,
                                   bool strict, artifact_store_t *artifacts) {
    shjobs_launch_t *l = xcalloc(1, sizeof *l);
    l->env = xasprintf(SHJOB_ENV "=%lld.%llu", (long long)getpid(), (unsigned long long)__atomic_add_fetch(&g_seq, 1, __ATOMIC_RELAXED));
    l->cwd = xstrdup(cwd ? cwd : "");
    l->intent = intent ? xstrdup(intent) : NULL;
    l->notify = notify ? xstrdup(notify) : NULL;
    l->artifacts = artifacts_ref(artifacts);
    l->kind = seconds < 0 ? TIMEOUT_OMITTED : seconds != 0 && timeout_ms > 0 ? TIMEOUT_FINITE : TIMEOUT_UNLIMITED;
    l->timeout_ms = timeout_ms;
    int64_t cap = settings_int("tools.maxTimeout", 0);
    l->admin_cap_ms = cap > 0 ? cap * 1000 : 0;
    l->strict = strict;
    l->interactive = tools_interactive_lifecycle();
    shjobs_launch_begin(l);
    return l;
}

void shjobs_launch_free(shjobs_launch_t *l) {
    if (!l) return;
    free(l->env);
    free(l->cwd);
    free(l->intent);
    free(l->notify);
    artifacts_unref(l->artifacts);
    free(l);
}

const char *shjobs_launch_env(const shjobs_launch_t *l) { return l->env; }

void shjobs_launch_begin(shjobs_launch_t *l) {
    l->since = ptab_now_ms();
    l->started_at = now_ms();
}

bool shjobs_strict_scope(int subagent_depth) {
    return subagent_depth > 0 && str_eq(settings_str("task.pendingJobs", "handoff"), "block");
}

char *shjobs_timeout_refusal(bool strict, double seconds, int64_t max_timeout_sec) {
    if (!strict || seconds != 0 || max_timeout_sec > 0) return NULL;
    return xstrdup("Unnamed work needs a deadline here: set a finite timeout, or start a named service in a durable workspace.");
}

/* deadlineFor: the call's own deadline when it was finite (or any deadline in a strict scope), else the admin cap (the
 * default deadline in a strict scope with the timeout omitted); 0 none */
static int64_t deadline_for(const shjobs_launch_t *l) {
    if (l->kind == TIMEOUT_FINITE || (l->strict && l->timeout_ms > 0)) return l->started_at + l->timeout_ms;
    int64_t budget = l->strict && l->kind == TIMEOUT_OMITTED
                         ? (l->admin_cap_ms ? MIN((int64_t)DEFAULT_BASH_TIMEOUT_MS, l->admin_cap_ms) : DEFAULT_BASH_TIMEOUT_MS)
                         : l->admin_cap_ms;
    return budget ? l->started_at + budget : 0;
}

/* ---------- the late output of a command's pipe ---------- */

typedef struct {
    int fd;
    ljournal_t *journal;
} late_t;

static void *late_main(void *p) {
    late_t *t = p;
    char buf[16384];
    for (;;) {
        struct pollfd pf = {t->fd, POLLIN, 0};
        int pr = poll(&pf, 1, 500);
        if (pr < 0 && errno != EINTR) break;
        if (pr <= 0) continue;
        ssize_t r = read(t->fd, buf, sizeof buf);
        if (r > 0) lj_push(t->journal, buf, (size_t)r);
        else if (r == 0 || (errno != EAGAIN && errno != EINTR)) break;
    }
    lj_end(t->journal);
    lj_unref(t->journal);
    close(t->fd);
    free(t);
    return NULL;
}

static bool late_start(int fd, ljournal_t *journal) {
    late_t *t = xcalloc(1, sizeof *t);
    t->fd = fd;
    t->journal = lj_ref(journal);
    pthread_t th;
    if (pthread_create(&th, NULL, late_main, t) != 0) {
        lj_unref(t->journal);
        free(t);
        return false;
    }
    pthread_detach(th);
    return true;
}

/* ---------- one job ---------- */

typedef struct {
    int64_t pid, started; /* the root (ptab clock) */
    int64_t shell_pid;    /* the session shell when the root is its child (its status comes from `wait`), else 0 */
    int64_t deadline_at, launched_at;
    bool interactive;
    int stream;           /* the stream its last lines come from (-1 none) */
    bool from_file;
    ljournal_t *journal;
    char *out_file;
    artifact_store_t *artifacts;
} shchild_t;

static void child_free(void *p) {
    shchild_t *c = p;
    lj_unref(c->journal);
    artifacts_unref(c->artifacts);
    free(c->out_file);
    free(c);
}

static const char *sig_name(int sig) {
    static const struct {
        int n;
        const char *name;
    } T[] = {
#ifdef SIGHUP
        {SIGHUP, "SIGHUP"},
#endif
        {SIGINT, "SIGINT"},
#ifdef SIGQUIT
        {SIGQUIT, "SIGQUIT"},
#endif
        {SIGILL, "SIGILL"},
        {SIGABRT, "SIGABRT"},
#ifdef SIGBUS
        {SIGBUS, "SIGBUS"},
#endif
        {SIGFPE, "SIGFPE"},
#ifdef SIGKILL
        {SIGKILL, "SIGKILL"},
#endif
        {SIGSEGV, "SIGSEGV"},
#ifdef SIGPIPE
        {SIGPIPE, "SIGPIPE"},
#endif
#ifdef SIGALRM
        {SIGALRM, "SIGALRM"},
#endif
        {SIGTERM, "SIGTERM"},
#ifdef SIGUSR1
        {SIGUSR1, "SIGUSR1"},
#endif
#ifdef SIGUSR2
        {SIGUSR2, "SIGUSR2"},
#endif
    };
    for (size_t i = 0; i < ARRAY_LEN(T); i++)
        if (T[i].n == sig) return T[i].name;
    return NULL;
}

/* cancelJob: SIGTERM to the root's tree, SIGKILL to what still runs after the grace */
static void stop_tree(const shchild_t *c) {
    ptab_term_tree(c->pid);
    for (int64_t end = mono_ms() + TERM_GRACE_MS; mono_ms() < end && ptab_alive(c->pid, c->started);) sleep_ms(50);
    if (ptab_alive(c->pid, c->started)) ptab_kill_family(&c->pid, 1, false);
}

static int64_t child_read(const shchild_t *c, int64_t from, int64_t max, bool newest, strvec_t *out) {
    return c->from_file ? jobout_file_read(c->out_file, from, max, newest, out) : lj_read(c->journal, from, max, newest, out);
}

/* the settled job's whole kept text output as a session spill (`local://<id>.log`, owned), so the Output: handle
 * outlives the job row; NULL when not saved. `tail` holds its last lines from line `from` on. */
static char *spill_output(const shchild_t *c, const jobout_info_t *info, const strvec_t *tail, int64_t from) {
    if (info->binary || !c->artifacts) return NULL;
    strvec_t all = {0};
    const strvec_t *lines = tail;
    if (from != 1 || (int64_t)tail->n != info->lines) {
        child_read(c, 1, info->lines, false, &all);
        lines = &all;
    }
    char *url = NULL;
    if (lines->n) {
        sb_t b = SB_INIT;
        for (size_t i = 0; i < lines->n; i++) sb_appendf(&b, "%s\n", lines->v[i]);
        char *id = artifacts_save(c->artifacts, "bash", b.s, b.len);
        if (id) url = artifacts_spill_url(id);
        free(id);
        sb_free(&b);
    }
    strvec_free(&all);
    return url;
}

/* the settled job's last lines this reader has not seen, then where the rest is (unseenTerminalOutput over the
 * resultTail ShellJobController keeps: none for an empty stream) */
static void set_terminal(bgjob_t *job, const shchild_t *c) {
    if (c->stream < 0) return;
    jobout_info_t info;
    if (c->from_file) {
        if (!jobout_file_info(c->out_file, &info)) return;
    } else {
        lj_info(c->journal, &info);
    }
    if (info.lines <= 0) return;
    strvec_t lines = {0};
    int64_t seen = c->from_file ? 0 : job_tail_seen(job);
    int64_t from = child_read(c, 1, JOBOUT_RESULT_TAIL_LINES, true, &lines);
    char *spilled = spill_output(c, &info, &lines, from);
    sb_t b = SB_INIT;
    for (size_t i = 0; i < lines.n; i++) {
        if (from + (int64_t)i <= seen) continue;
        char *cut = tui_truncate_to_width(lines.v[i], TAIL_COLUMNS, "\xe2\x80\xa6");
        for (const char *s = cut; *s; s++) {
            if (*s == '&') sb_append(&b, "&amp;");
            else if (*s == '<') sb_append(&b, "&lt;");
            else if (*s == '>') sb_append(&b, "&gt;");
            else sb_putc(&b, *s);
        }
        sb_putc(&b, '\n');
        free(cut);
    }
    strvec_free(&lines);
    if (spilled) sb_appendf(&b, "Output: %s", spilled);
    else sb_appendf(&b, "Output: proc://%s/streams/%d", job_id(job), c->stream);
    job_set_terminal(job, sb_detach(&b), spilled != NULL);
    free(spilled);
}

static char *child_body(bgjob_t *job, void *ud, bool *failed) {
    shchild_t *c = ud;
    volatile sig_atomic_t *cancel = job_cancel_flag(job);
    bool timed_out = false, cancelled = false;
    while (ptab_alive(c->pid, c->started)) {
        if (*cancel) {
            /* the session going away: an external host's jobs outlive it, an interactive one's end with it */
            if (!job_killed(job) && !c->interactive) return xstrdup("observation ended");
            stop_tree(c);
            cancelled = true;
            break;
        }
        if (c->deadline_at && now_ms() >= c->deadline_at) {
            stop_tree(c);
            timed_out = true;
            break;
        }
        sleep_ms(100);
    }
    int status = -2;
    if (!cancelled && !timed_out && c->shell_pid) {
        /* the process ended now; bash hands its status over only once no command holds the shell, which can be long
         * after (the job's end and quiet-success window follow the process, as omp's own shell reports it at once).
         * A shell closed with its session (a job handed to the spawner outlives it) took the status along: omp's
         * exit kind `lost` */
        job_set_exited(job, now_ms());
        while ((status = shell_child_status(c->shell_pid, c->pid)) == -1 && !*cancel) sleep_ms(200);
    }
    char *text;
    if (timed_out) text = tool_timeout_notice(c->deadline_at - c->launched_at);
    else if (cancelled) text = xstrdup("cancelled");
    else if (status == -3) text = xstrdup("lost: the shell ended");
    else if (status > 128 && sig_name(status - 128)) text = xasprintf("killed by %s", sig_name(status - 128));
    else if (status >= 0) text = xasprintf("exit %d", status);
    else text = xstrdup("ended; exit status unknown (not a child of the session shell)");
    *failed = timed_out || cancelled || status > 0 || status == -3;
    set_terminal(job, c);
    return text;
}

/* ---------- publishing ---------- */

/* the text a job of the shell's `jobs -l` was written as, for `pid` (any stage of it); owned, NULL when not listed.
 * Rows: `[N]<flags> <pid> <status> <command>`, a pipeline's later stages on rows of their own (`<pid> | <stage>`). */
static char *table_command(const char *table, int64_t pid) {
    if (!table) return NULL;
    sb_t cmd = SB_INIT;
    bool match = false;
    for (const char *p = table; *p;) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char *line = xstrndup(p, n);
        p = e ? e + 1 : p + n;
        char *q = line;
        bool lead = *q == '[';
        if (lead) {
            if (match) { /* the matching job ended at the row before */
                free(line);
                break;
            }
            sb_clear(&cmd);
            q = strchr(q, ']');
            q = q ? q + 1 : line + n;
            while (*q && *q != ' ') q++; /* the `+`/`-` flag */
        }
        while (*q == ' ') q++;
        int64_t rp = strtoll(q, &q, 10);
        if (rp == pid) match = true;
        while (*q == ' ') q++;
        if (lead) { /* the status: `Running`, `Done`, `Exit 3`, `Stopped (…)` */
            bool exit_status = !strncmp(q, "Exit", 4);
            while (*q && *q != ' ') q++;
            while (*q == ' ') q++;
            if (exit_status)
                while (isdigit((unsigned char)*q)) q++;
            while (*q == ' ') q++;
        }
        if (*q) sb_appendf(&cmd, "%s%s", cmd.len ? " " : "", q);
        free(line);
    }
    if (!match) {
        sb_free(&cmd);
        return NULL;
    }
    char *t = str_trim(sb_cstr(&cmd));
    sb_free(&cmd);
    size_t l = strlen(t);
    if (l >= 1 && t[l - 1] == '&' && (l == 1 || t[l - 2] == ' ')) { /* the `&` that started it */
        t[l - 1] = 0;
        char *u = str_trim(t);
        free(t);
        t = u;
    }
    if (!*t) {
        free(t);
        return NULL;
    }
    return t;
}

static ptab_proc_t *find(const ptab_t *t, int64_t pid) {
    for (size_t i = 0; i < t->n; i++)
        if (t->v[i].pid == pid) return &t->v[i];
    return NULL;
}

json_t *shjobs_publish(struct jobs *j, shjobs_launch_t *l, int64_t shell_pid, int late_fd, const char *job_table) {
    json_t *rows = json_arr();
    ptab_t t;
    if (!j || ptab_list_since(l->env, l->since - SCAN_SLACK_MS, &t) != 0) {
        shell_drain_fd(late_fd);
        return rows;
    }
    int64_t me = (int64_t)getpid();
    size_t nshells = 0, nknown = 0;
    leftover_shell_t *shells = shell_live_list(&nshells);
    /* processes a job already watches (the window's slack can reach back to an earlier run's): theirs, not this run's */
    int64_t *known = jobs_shell_child_pids(j, &nknown);
    bool *in = xcalloc(t.n + 1, sizeof *in), *owned = xcalloc(t.n + 1, sizeof *owned);
    for (size_t i = 0; i < t.n; i++)
        for (const ptab_proc_t *q = &t.v[i]; q; q = find(&t, q->ppid)) {
            bool hit = false;
            for (size_t k = 0; k < nknown && !hit; k++) hit = known[k] == q->pid;
            if (hit) {
                owned[i] = true;
                break;
            }
            if (q->pid == q->ppid) break;
        }
    free(known);
    for (size_t i = 0; i < t.n; i++) {
        const ptab_proc_t *p = &t.v[i];
        if (owned[i] || p->pid == me || p->pid == shell_pid || ptab_is_spared(p->pid)) continue;
        bool omc_shell = false;
        for (size_t k = 0; k < nshells && !omc_shell; k++) omc_shell = shells[k].pid == p->pid;
        if (omc_shell) continue;
        if (p->tagged || (shell_pid && p->ppid == shell_pid)) in[i] = true;
    }
    /* the run-started ancestors between a tagged process and the shell (forked subshells keep its environment) */
    for (size_t i = 0; i < t.n; i++) {
        if (!in[i]) continue;
        for (ptab_proc_t *q = find(&t, t.v[i].ppid); q && q->pid != shell_pid && q->pid != me && !ptab_is_spared(q->pid);
             q = find(&t, q->ppid)) {
            size_t qi = (size_t)(q - t.v);
            if (in[qi] || owned[qi]) break;
            in[qi] = true;
        }
    }
    free(owned);
    free(shells);
    int64_t deadline = deadline_for(l);
    /* only an interactive host, or an external one that asked to wait (`-p --wait-async`), holds a run for a
     * strict-scope or finite-deadline job; otherwise the job is observe-only (omp 03a15bf967, 1867f70e9f) */
    bool holds = (l->interactive || tools_wait_shell_jobs()) && (l->strict || l->kind == TIMEOUT_FINITE);
    ljournal_t *shared = NULL;
    bool pipe_used = false;
    if (late_fd >= 0) shared = lj_new();
    int64_t clock_shift = now_ms() - ptab_now_ms();
    for (size_t i = 0; i < t.n; i++) {
        if (!in[i]) continue;
        const ptab_proc_t *p = &t.v[i];
        ptab_proc_t *parent = find(&t, p->ppid);
        if (parent && in[(size_t)(parent - t.v)]) continue; /* a root's descendants belong to it */
        shchild_t *c = xcalloc(1, sizeof *c);
        c->pid = p->pid;
        c->started = p->started;
        c->shell_pid = shell_pid && p->ppid == shell_pid ? shell_pid : 0;
        c->deadline_at = deadline;
        c->launched_at = l->started_at;
        c->interactive = l->interactive;
        c->out_file = ptab_output_file(p->pid);
        c->artifacts = artifacts_ref(l->artifacts);
        if (shared && !c->out_file) {
            c->journal = lj_ref(shared);
            pipe_used = true;
            c->stream = 0;
        } else if (c->out_file) {
            c->from_file = true;
            c->stream = 0;
        } else {
            c->stream = -1;
        }
        bool streams = c->journal || c->out_file;
        /* named by the text it was written as (a forked subshell's own command line is the shell's) */
        char *written = c->shell_pid ? table_command(job_table, p->pid) : NULL;
        const char *command = written ? written : p->command;
        job_spec_t spec = {.type = "bash",
                           .command = command,
                           .intent = l->intent,
                           .shell_child = true,
                           .observe = !holds,
                           .quiet_eligible = !l->notify && l->kind != TIMEOUT_FINITE && !l->strict,
                           .deadline_at = deadline,
                           .started = p->started + clock_shift,
                           .pid = p->pid,
                           .journal = c->journal,
                           .out_file = c->out_file,
                           .fn = child_body,
                           .ud = c,
                           .ud_free = child_free};
        char *id = jobs_start_spec(j, &spec);
        json_t *row = json_obj();
        json_set_str(row, "id", id);
        char *label = job_format_label(command);
        json_set_str(row, "label", label);
        free(label);
        free(written);
        json_set_int(row, "pid", p->pid);
        if (deadline) json_set_int(row, "deadlineAt", deadline);
        json_set_bool(row, "observeOnly", !holds);
        json_set_bool(row, "streams", streams);
        json_push(rows, row);
        free(id);
    }
    free(in);
    ptab_free(&t);
    if (late_fd >= 0) {
        if (!pipe_used || !late_start(late_fd, shared)) {
            lj_end(shared);
            shell_drain_fd(late_fd);
        }
        lj_unref(shared);
    }
    return rows;
}

char *shjobs_notice(const json_t *published, bool interactive) {
    json_t *jobs = json_arr(), *x;
    int64_t now = now_ms();
    json_arr_foreach(published, i, x) {
        json_t *o = json_obj();
        json_set_str(o, "id", json_get_str(x, "id"));
        size_t n;
        const char *label = json_get_str(x, "label") ? json_get_str(x, "label") : "";
        char *clean = out_sanitize(label, strlen(label), &n);
        json_set_str(o, "label", clean);
        free(clean);
        if (json_get_int(x, "pid", 0) > 0) json_set_int(o, "pid", json_get_int(x, "pid", 0));
        json_set_bool(o, "streams", json_get_bool(x, "streams", false));
        int64_t at = json_get_int(x, "deadlineAt", 0);
        if (at) {
            char *d = usage_fmt_duration((double)MAX(0, at - now));
            json_set(o, "deadlineText", json_str_own(xasprintf("deadline in %s", d)));
            free(d);
        } else {
            json_set_str(o, "deadlineText", "no deadline");
        }
        json_push(jobs, o);
    }
    json_t *ctx = json_obj();
    json_set(ctx, "jobs", jobs);
    json_set_bool(ctx, "interactive", interactive);
    char *r = prompt_render("coding-agent/prompts/tools/bash-promoted.md", ctx);
    json_free(ctx);
    char *t = str_trim(r);
    free(r);
    return t;
}
