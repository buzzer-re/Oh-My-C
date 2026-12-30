/* jobs.c - background jobs (port of omp's AsyncJobManager subset): a foreground bash command that outlives the
 * foreground window, the shell children a command leaves running (shjobs.c), subagent task jobs and service watchers.
 * Results are delivered to the agent as a follow-up (or collected by the `wait` tool). */
#define _GNU_SOURCE
#include "jobs.h"
#include "jobid.h"
#include "toolcmd.h"
#include "leftover.h"
#include "notify.h"
#include "jobtext.h"
#include "tools.h"
#include "artifacts.h"
#include "outsink.h"
#include "jobout.h"

#include "config/settings.h"
#include "config/usage.h"
#include "tui/ansi.h"
#include "shjobs.h"
#include "core/fs.h"
#include "shell.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#define CONSUMED_EVICT_MS 30000
#define RETENTION_MS (5 * 60 * 1000)
#define LIVE_OUTPUT_CAP (64 * 1024)
#define STREAM_CAP (1u << 20)
#define QUIET_SUCCESS_MS 1000 /* a quiet-eligible job that succeeds this fast is not delivered */

/* ---------- pipe stream taps ---------- */

typedef struct {
    char *producer, *consumer, *fifo;
    sb_t buf;      /* last STREAM_CAP bytes */
    size_t total;  /* bytes seen */
    size_t start;  /* offset of buf[0] in the stream */
    int64_t modified; /* epoch ms of the last write, before any when it was opened */
    int fd;        /* reader */
    int keep_fd;   /* our own writer: keeps the fifo from hitting EOF between writers */
} pstream_t;

typedef struct {
    char *dir;
    VEC(pstream_t) v;
    pthread_t th;
    bool started;
    volatile bool stop;
    pthread_mutex_t mu;
} streams_t;

static void *streams_reader(void *p) {
    streams_t *s = p;
    char buf[16384];
    for (;;) {
        struct pollfd pf[64];
        size_t n = 0;
        pthread_mutex_lock(&s->mu);
        for (size_t i = 0; i < s->v.n && n < 64; i++)
            if (s->v.v[i].fd >= 0) pf[n++] = (struct pollfd){s->v.v[i].fd, POLLIN, 0};
        pthread_mutex_unlock(&s->mu);
        if (!n) break;
        int pr = poll(pf, n, 100);
        bool any = false;
        if (pr > 0) {
            for (size_t k = 0; k < n; k++) {
                if (!(pf[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                ssize_t r = read(pf[k].fd, buf, sizeof buf);
                pthread_mutex_lock(&s->mu);
                for (size_t i = 0; i < s->v.n; i++) {
                    pstream_t *ps = &s->v.v[i];
                    if (ps->fd != pf[k].fd) continue;
                    if (r > 0) {
                        any = true;
                        sb_appendn(&ps->buf, buf, (size_t)r);
                        ps->total += (size_t)r;
                        ps->modified = now_ms();
                        if (ps->buf.len > STREAM_CAP) {
                            size_t drop = ps->buf.len - STREAM_CAP;
                            memmove(ps->buf.s, ps->buf.s + drop, STREAM_CAP);
                            sb_truncate(&ps->buf, STREAM_CAP);
                            ps->start += drop;
                        }
                    } else if (r == 0 && s->stop) {
                        close(ps->fd);
                        ps->fd = -1;
                    }
                }
                pthread_mutex_unlock(&s->mu);
            }
        }
        if (s->stop && !any) {
            /* job ended: release our writers so pending data drains to EOF */
            pthread_mutex_lock(&s->mu);
            bool open_writers = false;
            for (size_t i = 0; i < s->v.n; i++) {
                if (s->v.v[i].keep_fd >= 0) {
                    close(s->v.v[i].keep_fd);
                    s->v.v[i].keep_fd = -1;
                    open_writers = true;
                }
            }
            if (!open_writers)
                for (size_t i = 0; i < s->v.n; i++)
                    if (s->v.v[i].fd >= 0) {
                        close(s->v.v[i].fd);
                        s->v.v[i].fd = -1;
                    }
            pthread_mutex_unlock(&s->mu);
        }
    }
    return NULL;
}

/* one list of commands: the whole script, or what a `{`, `if`, `while`, `until`, `for` or `select` holds */
typedef struct {
    const char *close;      /* the word that ends it; NULL: the end of the script */
    size_t pipeline, stage; /* where its current pipeline and that one's current stage start */
    size_t cut;             /* where a comment ended the stage, 0: none did */
    int pipe;               /* the pipe the stage reads, -1: none */
} level_t;

typedef struct {
    size_t at, pipeline; /* its `|`, and where its pipeline starts */
    bool err;            /* `|&` */
    char *producer, *consumer;
} tap_t;

typedef struct {
    const char *cmd;
    size_t len;
    VEC(level_t) levels;
    VEC(tap_t) taps;
} tapper_t;

/* the source of the stage that ends before `end`, as written */
static char *stage_text(const tapper_t *t, const level_t *l, size_t end) {
    size_t a = l->stage, b = l->cut ? l->cut : end;
    while (a < b && strchr(" \t\n", t->cmd[a])) a++;
    while (b > a && strchr(" \t\n", t->cmd[b - 1])) b--;
    return xstrndup(t->cmd + a, b - a);
}

/* The current stage ends before `end`. `next`: where the one after it starts, in the same pipeline when a pipe does. */
static void stage_end(tapper_t *t, size_t end, size_t next, bool pipe, bool err) {
    level_t *l = &vec_last(&t->levels);
    if (l->pipe >= 0) t->taps.v[l->pipe].consumer = stage_text(t, l, end);
    l->pipe = -1;
    if (pipe) {
        tap_t tap = {.at = end, .pipeline = l->pipeline, .err = err, .producer = stage_text(t, l, end)};
        vec_push(&t->taps, tap);
        l->pipe = (int)t->taps.n - 1;
    } else l->pipeline = next;
    l->stage = next;
    l->cut = 0;
}

static void level_open(tapper_t *t, const char *close, size_t start) {
    level_t l = {.close = close, .pipeline = start, .stage = start, .pipe = -1};
    vec_push(&t->levels, l);
}

/* what may come next: the words of a command, a command (whose first word may be a reserved one), or, right after a compound
 * command, the word that goes on with the one around it; after `function` its name */
typedef enum { IN_COMMAND, AT_COMMAND, AFTER_COMPOUND, FUNCTION_NAME } place_t;

/* Takes the word [at, end) as a reserved one. False: it is not; *bad: the script cannot be followed. */
static bool reserved(tapper_t *t, size_t at, size_t end, place_t *place, bool *bad) {
    static const struct {
        const char *word, *close; /* what it opens, up to which word */
        bool names;               /* its own words follow, not a command */
    } OPENS[] = {{"{", "}", false},         {"if", "fi", false},      {"while", "done", false},
                 {"until", "done", false}, {"for", "done", true},    {"select", "done", true}};
    static const char *const GOES_ON[] = {"then", "elif", "else", "do"};
    const char *w = t->cmd + at, *close = vec_last(&t->levels).close;
    size_t n = end - at;
    if (*place == FUNCTION_NAME) {
        *place = AT_COMMAND;
        return true;
    }
#define IS(s) (strlen(s) == n && !strncmp(w, s, n))
    if (close && IS(close)) {
        stage_end(t, at, end, false, false);
        t->levels.n--;
        *place = AFTER_COMPOUND;
        return true;
    }
    for (size_t i = 0; i < ARRAY_LEN(GOES_ON); i++)
        if (IS(GOES_ON[i])) {
            stage_end(t, at, end, false, false);
            *place = AT_COMMAND;
            return true;
        }
    if (IS("}") || IS("fi") || IS("done") || IS("esac")) *bad = true;
    if (*place != AT_COMMAND) return false;
    if (IS("case")) *bad = true; /* its patterns' parentheses do not pair */
    for (size_t i = 0; i < ARRAY_LEN(OPENS); i++)
        if (IS(OPENS[i].word)) {
            level_open(t, OPENS[i].close, end);
            *place = OPENS[i].names ? IN_COMMAND : AT_COMMAND;
            return true;
        }
    if (IS("!") || IS("time")) { /* of the pipeline, not of its first stage */
        vec_last(&t->levels).stage = end;
        return true;
    }
    if (IS("function")) *place = FUNCTION_NAME;
    if (IS("function") || IS("coproc")) return true;
#undef IS
    return false;
}

/* finds the pipes and their stages; false for a script that is not to be rewritten */
static bool find_taps(tapper_t *t) {
    const char *cmd = t->cmd;
    VEC(char) nest = {0}; /* what closes the open parentheses, expansions and conditions; their insides are left alone */
    place_t place = AT_COMMAND;
    char q = 0;
    bool bad = false;
    level_open(t, NULL, 0);
    for (size_t i = 0; i < t->len && !bad; i++) {
        char c = cmd[i], prev = i ? cmd[i - 1] : 0;
        if (q == '\'') {
            if (c == '\'') q = 0;
            continue;
        }
        if (q == '"' && c != '\\') {
            if (c == '"') q = 0;
            else if (c == '`' || (c == '$' && cmd[i + 1] == '(')) bad = true; /* nested substitution in quotes */
            continue;
        }
        if (!q && !nest.n && place != IN_COMMAND && !strchr(" \t\n;&|()<>#", c)) {
            size_t end = i;
            while (end < t->len && !strchr(" \t\n;&|()<>'\"\\$`", cmd[end])) end++;
            if ((end == t->len || !strchr("'\"\\$`", cmd[end])) && reserved(t, i, end, &place, &bad)) {
                i = end - 1;
                continue;
            }
            place = IN_COMMAND;
        }
        if (c == '\\') i++;
        else if (c == '\'' || c == '"') q = c;
        else if (c == '#' && (!prev || strchr(" \t\n;&|(", prev))) {
            if (!nest.n && !vec_last(&t->levels).cut) vec_last(&t->levels).cut = i;
            while (i + 1 < t->len && cmd[i + 1] != '\n') i++;
        } else if (c == '`' || (c == '<' && cmd[i + 1] == '<')) bad = true; /* backtick substitutions, heredocs */
        else if (c == '(' || (c == '{' && prev == '$')) vec_push(&nest, c == '(' ? ')' : '}');
        else if (c == '[' && cmd[i + 1] == '[' && (!prev || strchr(" \t\n;&|(", prev))) {
            vec_push(&nest, ']');
            i++;
        } else if (nest.n) {
            if (c != vec_last(&nest) || (c == ']' && cmd[i + 1] != ']')) continue;
            nest.n--;
            if (c == ']') i++;
            if (!nest.n && c == ')' && prev == '(') place = AT_COMMAND; /* `f()`: its body */
        } else if (c == ')') bad = true;
        else if (c == '|' && prev != '>') {
            bool either = cmd[i + 1] == '|', err = cmd[i + 1] == '&';
            stage_end(t, i, i + 1 + (either || err), !either, err);
            i += either || err;
            place = AT_COMMAND;
        } else if (c == ';' || c == '\n' || (c == '&' && prev != '>' && prev != '<' && cmd[i + 1] != '>')) {
            const level_t *l = &vec_last(&t->levels);
            if (c == '\n' && l->pipe >= 0 && l->stage + strspn(cmd + l->stage, " \t\n") >= i) continue; /* the pipeline goes on */
            bool both = c == '&' && cmd[i + 1] == '&';
            stage_end(t, i, i + 1 + both, false, false);
            i += both;
            place = AT_COMMAND;
        }
    }
    bad |= q || nest.n || t->levels.n != 1;
    if (!bad) stage_end(t, t->len, t->len, false, false);
    vec_free(&nest);
    return !bad && t->taps.n;
}

char *pipe_tap_rewrite(const char *cmd, const char *dir, strvec_t *producers, strvec_t *consumers) {
    tapper_t t = {.cmd = cmd, .len = strlen(cmd)};
    sb_t out = SB_INIT;
    bool ok = find_taps(&t);
    size_t *nth = xcalloc(t.taps.n + 1, sizeof *nth), last = 0;
    /* numbered as the run opens them: a pipeline's own before those inside its stages */
    for (size_t k = 0; ok && k < t.taps.n; k++)
        for (size_t i = 0; i < t.taps.n; i++)
            nth[k] += t.taps.v[i].pipeline < t.taps.v[k].pipeline || (t.taps.v[i].pipeline == t.taps.v[k].pipeline && i < k);
    for (size_t k = 0; ok && k < t.taps.n; k++) { /* in the order they stand */
        const tap_t *tap = &t.taps.v[k];
        sb_appendn(&out, cmd + last, tap->at - last);
        sb_appendf(&out, "%s tee '%s/%zu' 2>/dev/null |", tap->err ? "|&" : "|", dir, nth[k]);
        last = tap->at + 1 + tap->err;
        for (size_t i = 0; i < t.taps.n; i++) {
            if (nth[i] != k) continue;
            strvec_push(producers, t.taps.v[i].producer);
            strvec_push(consumers, t.taps.v[i].consumer);
        }
    }
    if (ok) sb_append(&out, cmd + last);
    free(nth);
    for (size_t i = 0; i < t.taps.n; i++) free(t.taps.v[i].producer), free(t.taps.v[i].consumer);
    vec_free(&t.taps);
    vec_free(&t.levels);
    return ok ? sb_detach(&out) : NULL;
}

static streams_t *streams_setup(const char *cmd, char **rewritten) {
    *rewritten = NULL;
    char *base = omc_agent_path("tmp");
    fs_mkdir_p(base, 0700);
    char *rid = short_id();
    char *dir = xasprintf("%s/pipes-%d-%s", base, (int)getpid(), rid);
    free(rid);
    free(base);
    strvec_t prod = {0}, cons = {0};
    char *rw = pipe_tap_rewrite(cmd, dir, &prod, &cons);
    if (!rw || mkdir(dir, 0700) != 0) {
        free(rw);
        free(dir);
        strvec_free(&prod);
        strvec_free(&cons);
        return NULL;
    }
    streams_t *s = xcalloc(1, sizeof *s);
    s->dir = dir;
    pthread_mutex_init(&s->mu, NULL);
    for (size_t i = 0; i < prod.n; i++) {
        pstream_t ps = {0};
        ps.fifo = xasprintf("%s/%zu", dir, i);
        ps.producer = xstrdup(prod.v[i]);
        ps.consumer = xstrdup(cons.v[i]);
        ps.fd = ps.keep_fd = -1;
        ps.modified = now_ms();
        if (mkfifo(ps.fifo, 0600) == 0) {
            ps.fd = open(ps.fifo, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (ps.fd >= 0) ps.keep_fd = open(ps.fifo, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        }
        vec_push(&s->v, ps);
    }
    strvec_free(&prod);
    strvec_free(&cons);
    s->started = pthread_create(&s->th, NULL, streams_reader, s) == 0;
    *rewritten = rw;
    return s;
}

static void streams_finish(streams_t *s) {
    if (!s) return;
    s->stop = true;
    if (s->started) {
        pthread_join(s->th, NULL);
        s->started = false;
    }
    for (size_t i = 0; i < s->v.n; i++) {
        pstream_t *ps = &s->v.v[i];
        if (ps->fd >= 0) close(ps->fd);
        if (ps->keep_fd >= 0) close(ps->keep_fd);
        ps->fd = ps->keep_fd = -1;
        if (ps->fifo) unlink(ps->fifo);
    }
    if (s->dir) rmdir(s->dir);
}

static void streams_free(streams_t *s) {
    if (!s) return;
    streams_finish(s);
    for (size_t i = 0; i < s->v.n; i++) {
        free(s->v.v[i].producer);
        free(s->v.v[i].consumer);
        free(s->v.v[i].fifo);
        sb_free(&s->v.v[i].buf);
    }
    vec_free(&s->v);
    pthread_mutex_destroy(&s->mu);
    free(s->dir);
    free(s);
}

/* ---------- jobs ---------- */

typedef struct {
    char *cmd, *cwd;
    int64_t timeout_ms;
    struct shell *shell;
    proc_result_t res;
    int rc;
    bool temp_shell;
    int64_t wall_ms;
    pthread_mutex_t fwd_mu;
    proc_output_cb fwd;
    void *fwd_ud;
    streams_t *streams;
    struct toolcmd_run *tc_run; /* the run's tool commands (owned: ended with the shell run; NULL: none) */
    notifier_t *notifier;       /* `notify` matches reported while it runs (NULL: none) */
    char *notify_pattern;
    strvec_t session_env; /* the run's session identity ("K=V"; tool_session_env) */
    struct shjobs_launch *children; /* how the run's shell children become jobs (owned; NULL: they don't) */
    json_t *published;              /* the jobs they became (shjobs_publish rows) */
} bashx_t;

struct job {
    char *id, *type, *label, *agent_id;
    char *intent;           /* what the job is for, in the model's words: one line of plain text (AsyncJob.intent) */
    int64_t timeout_sec;    /* bash: seconds until the command is killed (0: no timeout) */
    bool caption_asked;     /* the caption was decided: requested, or found unneeded */
    job_caption_t *caption;
    int64_t started, ended, delivered_at;
    int64_t exited_at;     /* when the work itself ended (a shell child's process), 0: when fn returns */
    char *result;
    sb_t output;
    bool done, delivered, failed, hidden, attached, cancelled, quiet;
    bool killed; /* jobs_cancel: settles as cancelled and is never delivered (AsyncJobManager.cancel) */
    volatile sig_atomic_t cancel;
    pthread_t th;
    bool joinable;
    jobs_t *owner;
    job_fn fn;
    void *ud;
    void (*ud_free)(void *);
    bashx_t *bash;
    ljournal_t *journal;   /* stream 0: the job's own stdout+stderr (AsyncJob.outputs; a reference) */
    char *out_file;        /* a regular file the job's output is redirected into (a shell child's `> log`) */
    bool shell_child;      /* origin "shellChild": a process a bash command left running (shjobs.c) */
    bool observe;          /* holdsRun false: running, it keeps no run open (print mode, a turn's end) */
    bool quiet_eligible;   /* a success within QUIET_SUCCESS_MS is not delivered (it stays in proc://) */
    bool fg_spent;         /* foregroundWindowSpent: the first `wait` on it takes the long window */
    bool spared;           /* handed off: its process is kept out of the giving session's teardown (ptab_spare) */
    int64_t deadline_at;   /* epoch ms the job is stopped at, 0 none */
    int64_t pid;           /* the process a shell child job watches (its tree leaves leftover scans) */
    int64_t tail_seen;     /* the last stream-0 line an elapsed `wait` showed (TailCursorStore, one reader) */
    int64_t tail_seen_file; /* the same for the redirected file */
    char *terminal;        /* a settled shell child's unseen last lines and where to read the rest */
    bool terminal_spilled; /* ... the rest being a session spill, not the row's proc:// streams */
    char *command;         /* a shell child's command (bash jobs keep theirs in `bash`) */
    char *wave;            /* deliveryGroup: the key one `task` call's `wake: "all"` jobs share (NULL none) */
    int64_t wave_held_until; /* waveHeldUntil: epoch ms a settled member's delivery is held to, 0 when not held */
};

struct jobs {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    VEC(bgjob_t *) v;
    strvec_t used; /* ids already exposed on background or settled jobs: auto slugs never recycle these */
    void (*notify)(void *ud);
    void *notify_ud;
    strvec_t services;
    json_t *notices; /* queued `notify` batches (async-notify entries) */
    bool closing;         /* jobs_free: held wave members stop waiting for their release */
    int64_t wave_hold_ms; /* a fixed wave hold window (tests); 0: defaultWaveHoldMs */
};

jobs_t *jobs_new(void) {
    jobs_t *j = xcalloc(1, sizeof(*j));
    pthread_mutex_init(&j->mu, NULL);
    pthread_cond_init(&j->cv, NULL);
    return j;
}

void jobs_set_notify(jobs_t *j, void (*fn)(void *ud), void *ud) {
    pthread_mutex_lock(&j->mu);
    j->notify = fn;
    j->notify_ud = ud;
    pthread_mutex_unlock(&j->mu);
}

static void bashx_free(bashx_t *b) {
    if (!b) return;
    if (b->tc_run) toolcmd_run_end(b->tc_run); /* a job that never ran */
    notifier_free(b->notifier);
    free(b->notify_pattern);
    strvec_free(&b->session_env);
    shjobs_launch_free(b->children);
    json_free(b->published);
    free(b->cmd);
    free(b->cwd);
    proc_result_free(&b->res);
    pthread_mutex_destroy(&b->fwd_mu);
    streams_free(b->streams);
    free(b);
}

void job_caption_unref(job_caption_t *c) {
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    bool last = --c->refs == 0;
    pthread_mutex_unlock(&c->mu);
    if (!last) return;
    pthread_mutex_destroy(&c->mu);
    free(c->text);
    free(c);
}

static void job_free(bgjob_t *x) {
    if (x->joinable) pthread_join(x->th, NULL);
    if (x->caption) {
        x->caption->cancel = 1;
        job_caption_unref(x->caption);
    }
    free(x->intent);
    if (x->ud_free) x->ud_free(x->ud);
    bashx_free(x->bash);
    free(x->id);
    free(x->label);
    free(x->type);
    free(x->agent_id);
    free(x->result);
    sb_free(&x->output);
    lj_unref(x->journal);
    free(x->out_file);
    free(x->terminal);
    free(x->command);
    free(x->wave);
    free(x);
}

/* remove evicted rows (caller holds mu); evicted jobs are returned for freeing outside the lock */
typedef VEC(bgjob_t *) jobvec_t;
static void prune_locked(jobs_t *j, jobvec_t *dead) {
    int64_t now = now_ms();
    for (size_t i = 0; i < j->v.n;) {
        bgjob_t *x = j->v.v[i];
        /* consumedResultMayShorten: a shell child's unspilled tail is readable only while its row lives */
        bool may_shorten = !x->shell_child || !x->terminal || x->terminal_spilled;
        bool evict = x->done && x->delivered && !x->attached &&
                     ((may_shorten && x->delivered_at && now - x->delivered_at > CONSUMED_EVICT_MS) ||
                      now - x->ended > RETENTION_MS);
        if (evict) {
            vec_push(dead, x);
            memmove(j->v.v + i, j->v.v + i + 1, (j->v.n - i - 1) * sizeof(bgjob_t *));
            j->v.n--;
        } else {
            i++;
        }
    }
}

static void prune(jobs_t *j) {
    jobvec_t dead = {0};
    pthread_mutex_lock(&j->mu);
    prune_locked(j, &dead);
    pthread_mutex_unlock(&j->mu);
    for (size_t i = 0; i < dead.n; i++) job_free(dead.v[i]);
    vec_free(&dead);
}

void services_stop_owned(jobs_t *j); /* services.c */

void jobs_free(jobs_t *j) {
    if (!j) return;
    services_stop_owned(j);
    pthread_mutex_lock(&j->mu);
    j->notify = NULL;
    j->closing = true;
    for (size_t i = 0; i < j->v.n; i++) j->v.v[i]->cancel = 1;
    pthread_cond_broadcast(&j->cv);
    pthread_mutex_unlock(&j->mu);
    /* every job thread ends before any row goes: a settling wave member sweeps its siblings' rows */
    for (size_t i = 0; i < j->v.n; i++)
        if (j->v.v[i]->joinable) {
            pthread_join(j->v.v[i]->th, NULL);
            j->v.v[i]->joinable = false;
        }
    for (size_t i = 0; i < j->v.n; i++) job_free(j->v.v[i]);
    vec_free(&j->v);
    strvec_free(&j->services);
    strvec_free(&j->used);
    pthread_mutex_destroy(&j->mu);
    pthread_cond_destroy(&j->cv);
    free(j);
}

const char *job_id(const bgjob_t *job) { return job->id; }
volatile sig_atomic_t *job_cancel_flag(bgjob_t *job) { return &job->cancel; }

/* lock the manager a job belongs to now: jobs_handoff_bash moves running jobs to another one */
static jobs_t *lock_owner(bgjob_t *x) {
    for (;;) {
        jobs_t *o = __atomic_load_n(&x->owner, __ATOMIC_ACQUIRE);
        pthread_mutex_lock(&o->mu);
        if (__atomic_load_n(&x->owner, __ATOMIC_ACQUIRE) == o) return o;
        pthread_mutex_unlock(&o->mu);
    }
}

bool jobs_kill_sent(jobs_t *j, const char *id) {
    bool k = false;
    pthread_mutex_lock(&j->mu);
    for (size_t i = 0; i < j->v.n; i++) k = k || (str_eq(j->v.v[i]->id, id) && j->v.v[i]->killed);
    pthread_mutex_unlock(&j->mu);
    return k;
}

bool job_killed(bgjob_t *job) {
    jobs_t *o = lock_owner(job);
    bool k = job->killed;
    pthread_mutex_unlock(&o->mu);
    return k;
}

void job_set_terminal(bgjob_t *job, char *text, bool spilled) {
    jobs_t *o = lock_owner(job);
    free(job->terminal);
    job->terminal = text;
    job->terminal_spilled = spilled;
    pthread_mutex_unlock(&o->mu);
}

void job_set_exited(bgjob_t *job, int64_t at) {
    jobs_t *o = lock_owner(job);
    job->exited_at = at;
    pthread_mutex_unlock(&o->mu);
}

int64_t job_tail_seen(bgjob_t *job) {
    jobs_t *o = lock_owner(job);
    int64_t n = job->tail_seen;
    pthread_mutex_unlock(&o->mu);
    return n;
}

void job_set_output(bgjob_t *job, const char *text) {
    jobs_t *o = lock_owner(job);
    sb_clear(&job->output);
    sb_append(&job->output, text ? text : "");
    pthread_mutex_unlock(&o->mu);
}

/* ---------- wake: "all" waves (job-manager.ts deliveryGroup) ---------- */

static void cond_wait_ms(jobs_t *j, int64_t ms);

/* defaultWaveHoldMs: how long a settled member's delivery waits for its siblings, a quarter of its own run between 5 s
 * and 60 s */
static int64_t wave_hold_ms(const jobs_t *j, int64_t run_ms) {
    if (j->wave_hold_ms > 0) return j->wave_hold_ms;
    int64_t q = (run_ms + 2) / 4;
    return q < 5000 ? 5000 : q > 60000 ? 60000 : q;
}

/* #waveOpen: a member of `wave` still runs (a cancelled one need not finish unwinding). Caller holds mu. */
static bool wave_open_locked(const jobs_t *j, const char *wave) {
    for (size_t i = 0; i < j->v.n; i++) {
        const bgjob_t *m = j->v.v[i];
        if (!m->done && !m->killed && str_eq(m->wave, wave)) return true;
    }
    return false;
}

/* #releaseWave: every delivery `wave` holds goes out together. Caller holds mu. */
static void wave_release_locked(jobs_t *j, const char *wave) {
    for (size_t i = 0; i < j->v.n; i++)
        if (str_eq(j->v.v[i]->wave, wave)) j->v.v[i]->wave_held_until = 0;
    pthread_cond_broadcast(&j->cv);
}

/* release the waves whose hold window ended or whose members all settled (or were cancelled). Caller holds mu. */
static void wave_sweep_locked(jobs_t *j) {
    int64_t now = now_ms();
    for (size_t i = 0; i < j->v.n; i++) {
        bgjob_t *x = j->v.v[i];
        if (x->wave_held_until && (now >= x->wave_held_until || !wave_open_locked(j, x->wave))) wave_release_locked(j, x->wave);
    }
}

/* #holdWaveMember: hold settled `x`'s delivery with the rest its wave holds, restarting the window for all of them, or
 * release them at once when no member still runs. Caller holds mu. */
static void wave_hold_locked(jobs_t *j, bgjob_t *x) {
    wave_sweep_locked(j);
    if (!wave_open_locked(j, x->wave)) {
        wave_release_locked(j, x->wave);
        return;
    }
    int64_t until = now_ms() + wave_hold_ms(j, x->ended - x->started);
    x->wave_held_until = until;
    for (size_t i = 0; i < j->v.n; i++) {
        bgjob_t *m = j->v.v[i];
        if (m->wave_held_until && str_eq(m->wave, x->wave)) m->wave_held_until = until;
    }
}

void jobs_set_wave(jobs_t *j, const char *id, const char *wave) {
    pthread_mutex_lock(&j->mu);
    bgjob_t *x = NULL;
    for (size_t i = 0; i < j->v.n && !x; i++)
        if (str_eq(j->v.v[i]->id, id)) x = j->v.v[i];
    if (x && !x->done) {
        free(x->wave);
        x->wave = xstrdup(wave);
    }
    pthread_mutex_unlock(&j->mu);
}

void jobs_set_wave_hold_ms(jobs_t *j, int64_t ms) {
    pthread_mutex_lock(&j->mu);
    j->wave_hold_ms = ms;
    pthread_mutex_unlock(&j->mu);
}

strvec_t jobs_held_ids(jobs_t *j) {
    strvec_t v = {0};
    if (!j) return v;
    pthread_mutex_lock(&j->mu);
    wave_sweep_locked(j);
    for (size_t i = 0; i < j->v.n; i++)
        if (j->v.v[i]->wave_held_until) strvec_push(&v, j->v.v[i]->id);
    pthread_mutex_unlock(&j->mu);
    return v;
}

static void *job_thread(void *p) {
    bgjob_t *x = p;
    bool failed = false;
    char *res = x->fn(x, x->ud, &failed);
    jobs_t *j = lock_owner(x);
    x->result = res ? res : xstrdup("");
    x->failed = failed;
    x->cancelled = x->cancel != 0;
    x->ended = x->exited_at ? x->exited_at : now_ms();
    x->done = true;
    if (x->spared) { /* its process is over (or no longer watched): teardowns may treat the pid as anyone's again */
        ptab_unspare(x->pid);
        x->spared = false;
    }
    /* a quick unattended success stays in proc:// without a delivery; a cancelled shell child still reports how it
     * ended (job-manager.ts) */
    if (x->quiet_eligible && !failed && !x->cancelled && x->ended - x->started <= QUIET_SUCCESS_MS) x->quiet = true;
    if (x->quiet || (x->killed && !x->shell_child)) {
        x->delivered = true;
        x->delivered_at = x->ended;
    }
    /* a cancelled member released its wave when it was cancelled */
    if (x->wave && !x->killed) wave_hold_locked(j, x);
    pthread_cond_broadcast(&j->cv);
    /* held: the owner wakes once its wave releases (the window ends or no sibling runs), not now */
    while (x->wave_held_until && !j->closing) {
        cond_wait_ms(j, MAX(1, MIN(x->wave_held_until - now_ms(), 1000)));
        wave_sweep_locked(j);
    }
    bool visible = !x->attached && !x->quiet;
    void (*fn)(void *) = visible ? j->notify : NULL;
    void *ud = j->notify_ud;
    pthread_mutex_unlock(&j->mu);
    if (fn) fn(ud);
    return NULL;
}

static bool id_taken(jobs_t *j, const char *id) {
    for (size_t i = 0; i < j->v.n; i++)
        if (str_eq(j->v.v[i]->id, id)) return true;
    return false;
}

static bgjob_t *job_new(jobs_t *j, const char *type, const char *label) {
    bgjob_t *x = xcalloc(1, sizeof(*x));
    x->owner = j;
    x->type = xstrdup(type);
    char *l = label ? xstrdup(label) : xstrdup(type);
    char *nl = strchr(l, '\n');
    if (nl) *nl = 0;
    if (strlen(l) > 60) strcpy(l + 57, "...");
    x->label = l;
    x->started = now_ms();
    return x;
}

/* the command a bash job runs as written, without the session's shellCommandPrefix line (borrowed) */
static const char *own_command(const char *cmd) {
    const char *prefix = settings_str("shellCommandPrefix", "");
    size_t pl = prefix ? strlen(prefix) : 0;
    return pl && !strncmp(cmd, prefix, pl) && cmd[pl] == '\n' ? cmd + pl + 1 : cmd;
}

/* #claimJobId / #resolveJobId: a caller's id (with -2, -3 on collision), else a slug from the job's command or label
 * that no job of the session has held. A one-word slug (`test`, `sleep`) reads as a prose word where a reply mentions
 * it, so it is always numbered from 1 (`test-1`); a two-word one (`bun-test`) is used as is. `reserve` records the id
 * as held: a foreground call's id is not, until it is promoted (jobs_fg_detach). Caller holds mu. */
static char *assign_id(jobs_t *j, const char *hint, const bgjob_t *x, bool reserve) {
    char *base = NULL;
    bool preferred = hint && *hint;
    if (preferred) base = xstrdup(hint);
    else base = job_slug_for(x->type, x->label, x->bash ? own_command(x->bash->cmd) : x->command);
    bool one_word = !preferred && !strchr(base, '-');
    char *id = NULL;
    if (!one_word && !id_taken(j, base) && (preferred || !strvec_contains(&j->used, base))) id = xstrdup(base);
    for (int n = one_word ? 1 : 2; !id; n++) {
        char *c = xasprintf("%s-%d", base, n);
        if (!id_taken(j, c) && (preferred || !strvec_contains(&j->used, c))) id = c;
        else free(c);
    }
    free(base);
    if (reserve) strvec_push(&j->used, id);
    return id;
}

static void spawn(jobs_t *j, bgjob_t *x) {
    vec_push(&j->v, x);
    if (pthread_create(&x->th, NULL, job_thread, x) == 0) {
        x->joinable = true;
    } else {
        x->done = true;
        x->failed = true;
        x->ended = now_ms();
        x->result = xstrdup("Failed to start background job\n");
    }
}

char *jobs_start_spec(jobs_t *j, const job_spec_t *s) {
    prune(j);
    bgjob_t *x = job_new(j, s->type, s->label);
    if (s->command) {
        x->command = xstrdup(s->command);
        free(x->label);
        x->label = job_format_label(s->command);
    }
    x->intent = job_clean_intent(s->intent);
    x->fn = s->fn;
    x->ud = s->ud;
    x->ud_free = s->ud_free;
    x->journal = lj_ref(s->journal);
    if (s->out_file) x->out_file = xstrdup(s->out_file);
    x->shell_child = s->shell_child;
    x->observe = s->observe;
    x->quiet_eligible = s->quiet_eligible;
    x->deadline_at = s->deadline_at;
    x->pid = s->pid;
    if (s->started > 0) x->started = s->started;
    pthread_mutex_lock(&j->mu);
    x->id = assign_id(j, NULL, x, true);
    char *id = xstrdup(x->id);
    spawn(j, x);
    pthread_mutex_unlock(&j->mu);
    return id;
}

char *jobs_start(jobs_t *j, const char *type, const char *id_hint, const char *label, const char *agent_id, bool hidden,
                 job_fn fn, void *ud, void (*ud_free)(void *)) {
    prune(j);
    bgjob_t *x = job_new(j, type, label);
    x->fn = fn;
    x->ud = ud;
    x->ud_free = ud_free;
    x->hidden = hidden;
    if (agent_id) x->agent_id = xstrdup(agent_id);
    pthread_mutex_lock(&j->mu);
    x->id = assign_id(j, id_hint, x, true);
    char *id = xstrdup(x->id);
    spawn(j, x);
    pthread_mutex_unlock(&j->mu);
    return id;
}

char *jobs_publish_failed(jobs_t *j, const char *type, const char *id_hint, const char *label, const char *error_text) {
    prune(j);
    bgjob_t *x = job_new(j, type, label);
    free(x->label);
    x->label = xstrdup(label ? label : type); /* already a display label: kept whole */
    x->result = xstrdup(error_text ? error_text : "");
    x->failed = true;
    x->ended = x->started;
    x->done = true;
    pthread_mutex_lock(&j->mu);
    x->id = assign_id(j, id_hint, x, true);
    char *id = xstrdup(x->id);
    vec_push(&j->v, x);
    void (*fn)(void *) = j->notify;
    void *ud = j->notify_ud;
    pthread_cond_broadcast(&j->cv);
    pthread_mutex_unlock(&j->mu);
    if (fn) fn(ud);
    return id;
}

/* ---------- bash jobs ---------- */

static void bash_out(void *ud, int stream, const char *data, size_t len) {
    bgjob_t *x = ud;
    jobs_t *o = lock_owner(x);
    sb_appendn(&x->output, data, len);
    if (x->output.len > 2 * LIVE_OUTPUT_CAP) {
        size_t keep = LIVE_OUTPUT_CAP;
        memmove(x->output.s, x->output.s + x->output.len - keep, keep);
        sb_truncate(&x->output, keep);
    }
    bool promoted = !x->attached;
    pthread_mutex_unlock(&o->mu);
    lj_push(x->journal, data, len);
    bashx_t *b = x->bash;
    pthread_mutex_lock(&b->fwd_mu);
    if (b->fwd) b->fwd(b->fwd_ud, stream, data, len);
    pthread_mutex_unlock(&b->fwd_mu);
    /* `notify` reports once the command is backgrounded; before that its output reaches the call itself */
    if (b->notifier && promoted && !x->cancel) notifier_feed(b->notifier, data, len);
}

/* settled job text: omp's completed-result text plus its meta notice (#extractTextResult), captured
 * through an OutputSink (sanitized, column-capped, head/tail elided; no artifact) */
static char *format_bash_result(const bgjob_t *x) {
    const bashx_t *b = x->bash;
    const proc_result_t *r = &b->res;
    if (b->rc != 0 || r->spawn_errno) return xasprintf("Failed to start: %s", strerror(r->spawn_errno ? r->spawn_errno : EIO));
    out_sink_opts_t so;
    out_sink_opts_from_settings(&so);
    out_sink_t *sink = out_sink_new(&so);
    out_sink_push(sink, r->out ? r->out : "", r->out_len);
    char *tn = r->timed_out ? tool_timeout_notice(b->timeout_ms) : NULL;
    out_summary_t sum;
    out_sink_dump(sink, tn ? tn : r->cancelled ? "cancelled" : NULL, &sum);
    free(tn);
    out_sink_free(sink);
    sb_t s = SB_INIT;
    int code = r->term_signal ? 128 + r->term_signal : r->exit_code;
    if (r->cancelled && !r->timed_out) {
        sb_append(&s, *sum.output ? sum.output : "[aborted]");
    } else {
        sb_append(&s, *sum.output ? sum.output : !r->timed_out && code == 0 ? "(no output, exit code 0)" : "(no output)");
        /* WALL_TIME_NOTICE_MIN_MS: #buildCompletedResult, the same as a foreground result */
        if (b->wall_ms >= 1000) {
            char *w = tool_wall_time_notice(b->wall_ms);
            sb_appendf(&s, "\n\n%s", w);
            free(w);
        }
        if (!r->timed_out && code != 0) {
            char *xn = tool_exit_code_notice(code);
            sb_appendf(&s, "\n\n%s", xn);
            free(xn);
        }
    }
    json_t *meta = NULL;
    out_meta_from_summary(&meta, &sum, "tail", 1, 0);
    char *n = out_format_notice(meta);
    sb_append(&s, n);
    free(n);
    json_free(meta);
    out_summary_free(&sum);
    return sb_detach(&s);
}

static char *bash_body(bgjob_t *x, void *ud, bool *failed) {
    UNUSED(ud);
    bashx_t *b = x->bash;
    char *rewritten = NULL;
    if (settings_bool("bash.pipeStreams", true)) b->streams = streams_setup(b->cmd, &rewritten);
    const char *cmd = rewritten ? rewritten : b->cmd;
    const char **envv = tool_bash_env_with(&b->session_env);
    proc_opts_t o = {.cwd = b->cwd,
                     .env_extra = envv,
                     .timeout_ms = b->timeout_ms,
                     .max_output = 64u << 20,
                     .merge_stderr = true,
                     .new_session = true,
                     .cancel = &x->cancel,
                     .paused = toolcmd_run_paused(b->tc_run),
                     .on_output = bash_out,
                     .ud = x};
    char *tcpre = b->tc_run ? toolcmd_run_preamble(b->tc_run) : NULL;
    char *exports = tool_env_exports(&b->session_env);
    char *pre = xasprintf("%s%s", exports, tcpre ? tcpre : "");
    free(exports);
    free(tcpre);
    o.shell_preamble = pre;
    int late_fd = -1;
    char *job_table = NULL;
    o.late_fd = &late_fd;
    o.job_table = &job_table;
    int rc = -2;
    int64_t t0 = mono_ms();
    if (b->children) shjobs_launch_begin(b->children);
    if (b->shell) rc = shell_run_try(b->shell, cmd, b->cwd, &o, &b->res);
    if (rc == -2) {
        b->temp_shell = b->shell != NULL;
        rc = b->shell ? shell_exec_fork(b->shell, cmd, &o, &b->res) : shell_exec_once(cmd, &o, &b->res);
    }
    b->wall_ms = mono_ms() - t0;
    b->rc = rc;
    /* what the command left running becomes jobs of their own (their late output is theirs) */
    if (b->children && rc == 0)
        b->published = shjobs_publish(__atomic_load_n(&x->owner, __ATOMIC_ACQUIRE), b->children, b->shell && !b->temp_shell ? shell_pid(b->shell) : 0, late_fd, job_table);
    else shell_drain_fd(late_fd);
    free(job_table);
    free(pre);
    free(envv);
    /* the result reports the last output: pending matches are dropped (OutputNotifier.stop) */
    notifier_free(b->notifier);
    b->notifier = NULL;
    if (b->tc_run) {
        toolcmd_run_end(b->tc_run);
        b->tc_run = NULL;
    }
    free(rewritten);
    if (b->streams) streams_finish(b->streams);
    lj_end(x->journal);
    *failed = rc != 0 || b->res.exit_code != 0 || b->res.timed_out || b->res.cancelled;
    char *text = format_bash_result(x);
    if (json_len(b->published)) { /* a promoted run's result names them as a foreground one does */
        char *n = shjobs_notice(b->published, tools_interactive_lifecycle());
        char *t = xasprintf("%s\n\n%s", text, n);
        free(n);
        free(text);
        text = t;
    }
    return text;
}

static bgjob_t *bash_job_new(jobs_t *j, const char *cmd, const char *cwd, int64_t timeout_ms, const char *label, const char *intent) {
    bgjob_t *x = job_new(j, "bash", label ? label : cmd);
    if (!label) { /* formatAsyncJobLabel(command) */
        free(x->label);
        x->label = job_format_label(own_command(cmd));
    }
    x->intent = job_clean_intent(intent);
    x->timeout_sec = timeout_ms / 1000;
    x->bash = xcalloc(1, sizeof(bashx_t));
    x->bash->cmd = xstrdup(cmd);
    x->bash->cwd = xstrdup(cwd);
    x->bash->timeout_ms = timeout_ms;
    /* the run's own deadline, so listings (wait, proc://) show when the command is killed (omp 9dfb9cb133) */
    if (timeout_ms > 0) x->deadline_at = now_ms() + timeout_ms;
    pthread_mutex_init(&x->bash->fwd_mu, NULL);
    x->fn = bash_body;
    return x;
}

/* openAsyncNotify's channel: one batch of a job's matches queued for the session that started it */
static void job_notify_emit(void *ud, json_t *lines, int64_t omitted, bool stopped) {
    bgjob_t *x = ud;
    json_t *e = json_obj();
    jobs_t *j = lock_owner(x);
    json_set_str(e, "id", x->id ? x->id : "");
    json_set_str(e, "type", "bash");
    json_set_str(e, "command", x->bash->cmd);
    json_set_str(e, "pattern", x->bash->notify_pattern ? x->bash->notify_pattern : "");
    json_set(e, "lines", lines);
    json_set_int(e, "omitted", omitted);
    json_set_bool(e, "stopped", stopped);
    if (!j->notices) j->notices = json_arr();
    json_push(j->notices, e);
    void (*fn)(void *) = j->notify;
    void *ud2 = j->notify_ud;
    pthread_cond_broadcast(&j->cv);
    pthread_mutex_unlock(&j->mu);
    if (fn) fn(ud2);
}

void jobs_queue_notice(jobs_t *j, json_t *entry) {
    pthread_mutex_lock(&j->mu);
    if (!j->notices) j->notices = json_arr();
    json_push(j->notices, entry);
    void (*fn)(void *) = j->notify;
    void *ud = j->notify_ud;
    pthread_cond_broadcast(&j->cv);
    pthread_mutex_unlock(&j->mu);
    if (fn) fn(ud);
}

bool jobs_has_notices(jobs_t *j) {
    if (!j) return false;
    pthread_mutex_lock(&j->mu);
    bool r = json_len(j->notices) > 0;
    pthread_mutex_unlock(&j->mu);
    return r;
}

json_t *jobs_take_notices(jobs_t *j) {
    if (!j) return NULL;
    pthread_mutex_lock(&j->mu);
    json_t *out = j->notices;
    j->notices = NULL;
    /* running is asked when the notice is built */
    json_t *e;
    json_arr_foreach(out, i, e) {
        bool running = false;
        if (str_eq(json_get_str(e, "type"), "bash")) {
            for (size_t k = 0; k < j->v.n; k++)
                if (str_eq(j->v.v[k]->id, json_get_str(e, "id"))) running = !j->v.v[k]->done;
        } else {
            running = json_get_bool(e, "running", false);
        }
        json_set_bool(e, "running", running);
    }
    pthread_mutex_unlock(&j->mu);
    return out;
}

char *jobs_start_bash_fg(jobs_t *j, const job_fg_spec_t *s) {
    prune(j);
    bgjob_t *x = bash_job_new(j, s->cmd, s->cwd, s->timeout_ms, NULL, s->intent);
    x->bash->tc_run = s->run;
    for (size_t i = 0; s->session_env && i < s->session_env->n; i++) strvec_push(&x->bash->session_env, s->session_env->v[i]);
    x->bash->shell = s->shell;
    x->bash->fwd = s->cb;
    x->bash->fwd_ud = s->cb_ud;
    x->bash->children = s->children;
    if (s->notify) { /* a job with a deadline gets its allowance back over time */
        x->bash->notify_pattern = xstrdup(s->notify);
        x->bash->notifier = notifier_new(s->notify, s->timeout_ms > 0, job_notify_emit, x);
    }
    x->journal = lj_new();
    x->attached = true;
    pthread_mutex_lock(&j->mu);
    x->id = assign_id(j, NULL, x, false); /* its readable id is held while it runs, reserved only once promoted */
    char *id = xstrdup(x->id);
    spawn(j, x);
    pthread_mutex_unlock(&j->mu);
    return id;
}

/* commandIdentity: a bash command on one line (line breaks written `\\n`), the middle elided past 400 UTF-16 units so commands that
 * differ only at the end stay distinct */
char *job_command_identity(const char *command) {
    enum { MAX_CHARS = 400 };
    size_t n = strlen(command);
    while (n && isspace((unsigned char)*command)) command++, n--;
    while (n && isspace((unsigned char)command[n - 1])) n--;
    sb_t b = SB_INIT;
    for (size_t i = 0; i < n; i++) {
        if (command[i] == '\r' && i + 1 < n && command[i + 1] == '\n') {
            sb_append(&b, "\\n");
            i++;
        } else if (command[i] == '\r' || command[i] == '\n') sb_append(&b, "\\n");
        else sb_putc(&b, command[i]);
    }
    /* UTF-16 length, and the byte offsets `keep` units from each end */
    const char *s = sb_cstr(&b);
    size_t len = b.len, units = 0, head = 0, tail = len;
    size_t keep = MAX_CHARS / 2;
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        int k = utf8_decode(s + i, len - i, &cp);
        if (units < keep) head = i + (size_t)k;
        units += cp > 0xffff ? 2 : 1;
        i += (size_t)k;
    }
    if (units <= MAX_CHARS) return sb_detach(&b);
    size_t back = 0;
    for (size_t i = len; i > 0 && back < keep;) {
        size_t st = i - 1;
        while (st > 0 && ((unsigned char)s[st] & 0xc0) == 0x80) st--;
        uint32_t cp;
        utf8_decode(s + st, len - st, &cp);
        back += cp > 0xffff ? 2 : 1;
        i = st;
        tail = st;
    }
    char *r = xasprintf("%.*s\xe2\x80\xa6%s", (int)head, s, s + tail);
    sb_free(&b);
    return r;
}

/* escapeHarnessTags: `<` of a harness tag (`irc` or a `system-*` name, opening or closing), so job-authored text can neither
 * close the harness block it renders into nor open a forged one */
char *job_escape_harness_tags(const char *text) {
    sb_t b = SB_INIT;
    for (const char *p = text; *p; p++) {
        if (*p != '<') {
            sb_putc(&b, *p);
            continue;
        }
        const char *q = p + 1;
        while (isspace((unsigned char)*q)) q++;
        if (*q == '/') q++;
        while (isspace((unsigned char)*q)) q++;
        const char *e = NULL;
        if (!strncasecmp(q, "irc", 3)) e = q + 3;
        else if (!strncasecmp(q, "system-", 7) && isalpha((unsigned char)q[7])) {
            e = q + 8;
            while (isalpha((unsigned char)*e) || *e == '-') e++;
        }
        if (e && !(isalnum((unsigned char)*e) || *e == '_' || *e == '-')) sb_append(&b, "&lt;");
        else sb_putc(&b, '<');
    }
    return sb_detach(&b);
}

static bgjob_t *find_locked(jobs_t *j, const char *id) {
    for (size_t i = 0; i < j->v.n; i++)
        if (str_eq(j->v.v[i]->id, id)) return j->v.v[i];
    return NULL;
}

static void cond_wait_ms(jobs_t *j, int64_t ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += ms * 1000000L;
    while (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(&j->cv, &j->mu, &ts);
}

bool jobs_fg_wait(jobs_t *j, const char *id, int64_t ms, volatile sig_atomic_t *cancel) {
    int64_t deadline = mono_ms() + ms;
    pthread_mutex_lock(&j->mu);
    for (;;) {
        bgjob_t *x = find_locked(j, id);
        if (!x || x->done) {
            pthread_mutex_unlock(&j->mu);
            return true;
        }
        if (cancel && *cancel) x->cancel = 1;
        int64_t left = deadline - mono_ms();
        if (left <= 0) {
            pthread_mutex_unlock(&j->mu);
            return false;
        }
        cond_wait_ms(j, MIN(left, 100));
    }
}

bool jobs_fg_take(jobs_t *j, const char *id, proc_result_t *out, char **notice, json_t **children) {
    memset(out, 0, sizeof *out);
    if (notice) *notice = NULL;
    if (children) *children = NULL;
    pthread_mutex_lock(&j->mu);
    bgjob_t *x = find_locked(j, id);
    if (!x || !x->done || !x->bash) {
        pthread_mutex_unlock(&j->mu);
        return false;
    }
    for (size_t i = 0; i < j->v.n; i++)
        if (j->v.v[i] == x) {
            memmove(j->v.v + i, j->v.v + i + 1, (j->v.n - i - 1) * sizeof(bgjob_t *));
            j->v.n--;
            break;
        }
    pthread_mutex_unlock(&j->mu);
    if (x->joinable) {
        pthread_join(x->th, NULL);
        x->joinable = false;
    }
    *out = x->bash->res;
    if (x->bash->rc != 0 && !out->spawn_errno) out->spawn_errno = EIO;
    memset(&x->bash->res, 0, sizeof x->bash->res);
    if (notice && x->bash->temp_shell)
        *notice = xstrdup("[shell busy; state not kept]");
    if (children) {
        *children = x->bash->published;
        x->bash->published = NULL;
    }
    job_free(x);
    return true;
}

char *jobs_fg_detach(jobs_t *j, const char *id, bool window_spent) {
    pthread_mutex_lock(&j->mu);
    bgjob_t *x = find_locked(j, id);
    if (!x || x->done) {
        pthread_mutex_unlock(&j->mu);
        return NULL;
    }
    /* promotion keeps the id the call held and reserves it (backgroundJob: #usedAutoIds.add) */
    if (!strvec_contains(&j->used, x->id)) strvec_push(&j->used, x->id);
    x->attached = false;
    x->fg_spent = window_spent;
    char *nid = xstrdup(x->id);
    bashx_t *b = x->bash;
    pthread_mutex_unlock(&j->mu);
    if (b) {
        pthread_mutex_lock(&b->fwd_mu);
        b->fwd = NULL;
        b->fwd_ud = NULL;
        pthread_mutex_unlock(&b->fwd_mu);
    }
    /* it may have finished between the checks: then the notify was skipped (it was attached) */
    pthread_mutex_lock(&j->mu);
    bool fin = x->done;
    void (*fn)(void *) = j->notify;
    void *ud = j->notify_ud;
    pthread_mutex_unlock(&j->mu);
    if (fin && fn) fn(ud);
    return nid;
}

/* ---------- queries ---------- */

static size_t count_running(jobs_t *j, bool include_services) {
    size_t n = 0;
    for (size_t i = 0; i < j->v.n; i++) {
        bgjob_t *x = j->v.v[i];
        if (x->done || x->attached) continue;
        if (!include_services && str_eq(x->type, "service")) continue;
        n++;
    }
    return n;
}

size_t jobs_running(jobs_t *j) {
    if (!j) return 0;
    pthread_mutex_lock(&j->mu);
    size_t n = count_running(j, false);
    pthread_mutex_unlock(&j->mu);
    return n;
}

size_t jobs_running_watchable(jobs_t *j) {
    if (!j) return 0;
    pthread_mutex_lock(&j->mu);
    size_t n = 0;
    for (size_t i = 0; i < j->v.n; i++) {
        const bgjob_t *x = j->v.v[i];
        n += !x->done && !x->attached && !x->quiet && !str_eq(x->type, "service");
    }
    pthread_mutex_unlock(&j->mu);
    return n;
}

size_t jobs_running_all(jobs_t *j) {
    if (!j) return 0;
    pthread_mutex_lock(&j->mu);
    size_t n = count_running(j, true);
    pthread_mutex_unlock(&j->mu);
    return n;
}

size_t jobs_running_held(jobs_t *j) {
    if (!j) return 0;
    pthread_mutex_lock(&j->mu);
    size_t n = 0;
    for (size_t i = 0; i < j->v.n; i++) {
        const bgjob_t *x = j->v.v[i];
        n += !x->done && !x->attached && !x->observe && !str_eq(x->type, "service");
    }
    pthread_mutex_unlock(&j->mu);
    return n;
}

bool jobs_watch_running(jobs_t *j) {
    if (!j) return false;
    bool credit = false;
    pthread_mutex_lock(&j->mu);
    for (size_t i = 0; i < j->v.n; i++) {
        bgjob_t *x = j->v.v[i];
        if (x->done || x->attached) continue;
        x->quiet_eligible = false;
        if (x->fg_spent) credit = true;
        x->fg_spent = false;
    }
    pthread_mutex_unlock(&j->mu);
    return credit;
}

void jobs_terminate_shell_children(jobs_t *j, int64_t max_ms) {
    if (!j) return;
    int64_t deadline = mono_ms() + max_ms;
    pthread_mutex_lock(&j->mu);
    for (size_t i = 0; i < j->v.n; i++) {
        bgjob_t *x = j->v.v[i];
        if (x->shell_child && !x->done) {
            x->cancel = 1;
            x->killed = true;
        }
    }
    for (;;) {
        bool running = false;
        for (size_t i = 0; i < j->v.n && !running; i++) running = j->v.v[i]->shell_child && !j->v.v[i]->done;
        if (!running || mono_ms() >= deadline) break;
        cond_wait_ms(j, MIN(100, MAX(1, deadline - mono_ms())));
    }
    pthread_mutex_unlock(&j->mu);
}

int64_t *jobs_shell_child_pids(jobs_t *j, size_t *n) {
    *n = 0;
    if (!j) return NULL;
    pthread_mutex_lock(&j->mu);
    int64_t *v = xcalloc(j->v.n + 1, sizeof *v);
    for (size_t i = 0; i < j->v.n; i++)
        if (j->v.v[i]->shell_child && !j->v.v[i]->done && j->v.v[i]->pid > 0) v[(*n)++] = j->v.v[i]->pid;
    pthread_mutex_unlock(&j->mu);
    return v;
}

/* settled jobs to deliver; a member its wave holds is not one yet. Caller holds mu. */
static bool ready_locked(const bgjob_t *x) { return x->done && !x->delivered && !x->attached && !x->wave_held_until; }

static size_t count_ready(jobs_t *j) {
    wave_sweep_locked(j);
    size_t n = 0;
    for (size_t i = 0; i < j->v.n; i++) n += ready_locked(j->v.v[i]);
    return n;
}

size_t jobs_undelivered(jobs_t *j) {
    if (!j) return 0;
    pthread_mutex_lock(&j->mu);
    size_t n = count_ready(j);
    pthread_mutex_unlock(&j->mu);
    return n;
}

static const char *job_status(const bgjob_t *x);

/* the settled job as its delivery and `wait` report it. Caller holds mu. */
static json_t *finished_row(const bgjob_t *x) {
    json_t *o = json_obj();
    json_set_str(o, "jobId", x->id);
    json_set_str(o, "label", x->label);
    /* a bash job is named by its whole command: its label truncates the tail, so parallel jobs could read alike */
    const char *job_cmd = x->bash ? x->bash->cmd : x->command;
    const char *cmd_prefix = job_cmd ? settings_str("shellCommandPrefix", "") : NULL;
    size_t cpl = cmd_prefix ? strlen(cmd_prefix) : 0;
    if (cpl && !strncmp(job_cmd, cmd_prefix, cpl) && job_cmd[cpl] == '\n') job_cmd += cpl + 1;
    char *ident = job_cmd ? job_command_identity(job_cmd) : NULL;
    char *hl = job_escape_harness_tags(ident ? ident : x->label);
    if (*hl) json_set_str(o, "headerLabel", hl);
    json_set_bool(o, "namedByCommand", job_cmd != NULL);
    free(hl);
    free(ident);
    json_set_str(o, "type", x->type);
    if (x->intent) json_set_str(o, "intent", x->intent);
    char *res = job_escape_harness_tags(x->result ? x->result : "");
    json_set_str(o, "result", res);
    free(res);
    if (x->terminal) {
        char *t = job_escape_harness_tags(x->terminal);
        json_set_str(o, "terminal", t);
        free(t);
    }
    json_set_bool(o, "failed", x->failed);
    json_set_str(o, "status", job_status(x));
    /* latestDetails.exitCode: a bash run that exited non-zero (the bash tool's details carry it only then) */
    const proc_result_t *pr = x->bash && x->bash->rc == 0 ? &x->bash->res : NULL;
    int code = pr && !pr->spawn_errno && !pr->timed_out && !pr->cancelled
                   ? (pr->term_signal ? 128 + pr->term_signal : pr->exit_code)
                   : 0;
    if (code) json_set_int(o, "exitCode", code);
    json_set_int(o, "durationMs", x->ended - x->started);
    json_set_int(o, "settledAtMs", x->ended);
    if (x->agent_id) json_set_str(o, "agentId", x->agent_id);
    return o;
}

json_t *jobs_take_finished(jobs_t *j) {
    json_t *arr = json_arr();
    if (!j) return arr;
    pthread_mutex_lock(&j->mu);
    wave_sweep_locked(j);
    int64_t now = now_ms();
    for (size_t i = 0; i < j->v.n; i++) {
        bgjob_t *x = j->v.v[i];
        if (!ready_locked(x)) continue;
        x->delivered = true;
        x->delivered_at = now;
        json_push(arr, finished_row(x));
    }
    pthread_mutex_unlock(&j->mu);
    return arr;
}

json_t *jobs_take_settled(jobs_t *j, const char *id, int64_t max_ms, bool *consumed) {
    json_t *o = NULL;
    int64_t deadline = mono_ms() + max_ms;
    *consumed = false;
    pthread_mutex_lock(&j->mu);
    for (;;) {
        bgjob_t *x = NULL;
        for (size_t i = 0; i < j->v.n && !x; i++) x = str_eq(j->v.v[i]->id, id) ? j->v.v[i] : NULL;
        if (!x) break;
        if (x->done) {
            *consumed = x->delivered;
            if (!x->delivered) {
                x->delivered = true;
                x->delivered_at = now_ms();
                x->wave_held_until = 0;
            }
            o = finished_row(x);
            break;
        }
        if (mono_ms() >= deadline) break;
        cond_wait_ms(j, MIN(100, MAX(1, deadline - mono_ms())));
    }
    pthread_mutex_unlock(&j->mu);
    return o;
}

strvec_t jobs_settled_ids(jobs_t *j) {
    strvec_t v = {0};
    if (!j) return v;
    pthread_mutex_lock(&j->mu);
    for (size_t i = 0; i < j->v.n; i++)
        if (j->v.v[i]->done) strvec_push(&v, j->v.v[i]->id);
    pthread_mutex_unlock(&j->mu);
    return v;
}

int jobs_wait_any_ex(jobs_t *j, volatile sig_atomic_t *cancel, int64_t max_ms, bool include_services) {
    if (!j) return 0;
    int64_t deadline = mono_ms() + max_ms;
    pthread_mutex_lock(&j->mu);
    for (;;) {
        size_t ready = count_ready(j), running = count_running(j, include_services);
        if (ready || !running || (cancel && *cancel) || mono_ms() >= deadline) {
            pthread_mutex_unlock(&j->mu);
            return (int)ready;
        }
        cond_wait_ms(j, MIN(200, MAX(1, deadline - mono_ms())));
    }
}

int jobs_wait_any(jobs_t *j, volatile sig_atomic_t *cancel, int64_t max_ms) { return jobs_wait_any_ex(j, cancel, max_ms, false); }

bool jobs_cancel(jobs_t *j, const char *id) {
    bool found = false;
    pthread_mutex_lock(&j->mu);
    for (size_t i = 0; i < j->v.n; i++) {
        bgjob_t *x = j->v.v[i];
        if (x->done || x->attached || (x->hidden && !id)) continue;
        if (!id || str_eq(x->id, id)) {
            x->cancel = 1;
            x->killed = true;
            found = true;
        }
    }
    /* a wave whose last running member is cancelled releases what it holds: its held members' threads sweep */
    if (found) pthread_cond_broadcast(&j->cv);
    pthread_mutex_unlock(&j->mu);
    return found;
}

static const char *job_status(const bgjob_t *x) {
    return !x->done ? "running" : x->cancelled ? "cancelled" : x->failed ? "failed" : "completed";
}

static json_t *job_json(const bgjob_t *x, bool full) {
    json_t *o = json_obj();
    json_set_str(o, "id", x->id);
    json_set_str(o, "type", x->type);
    json_set_str(o, "label", x->label);
    json_set_str(o, "status", job_status(x));
    json_set_int(o, "durationMs", (x->done ? x->ended : now_ms()) - x->started);
    json_set_int(o, "startedAt", x->started);
    if (x->done) json_set_int(o, "endedAt", x->ended);
    if (x->agent_id) json_set_str(o, "agentId", x->agent_id);
    if (x->bash && x->bash->cmd) json_set_str(o, "command", x->bash->cmd);
    else if (x->command) json_set_str(o, "command", x->command);
    if (x->deadline_at) json_set_int(o, "deadlineAt", x->deadline_at);
    if (x->shell_child) {
        json_set_str(o, "origin", "shellChild");
        if (x->pid > 0) json_set_int(o, "pid", x->pid);
    }
    if (x->journal || x->out_file) {
        jobout_info_t ji = {0}, fi = {0};
        lj_info(x->journal, &ji);
        if (x->out_file) jobout_file_info(x->out_file, &fi);
        int64_t mod = MAX(ji.bytes ? ji.modified : 0, fi.bytes ? fi.modified : 0);
        if (mod) json_set_int(o, "outputModified", mod);
        json_set_bool(o, "hasOutputs", true);
    }
    if (x->intent) json_set_str(o, "intent", x->intent);
    if (x->caption && settings_bool("async.widgets", true)) { /* written while widgets are off it stays hidden */
        pthread_mutex_lock(&x->caption->mu);
        if (x->caption->text) json_set_str(o, "caption", x->caption->text);
        pthread_mutex_unlock(&x->caption->mu);
    }
    if (full) {
        if (x->done) json_set_str(o, "result", x->result ? x->result : "");
        if (!x->done && x->output.len) json_set_str(o, "output", sb_cstr((sb_t *)&x->output));
        else if (!x->done && x->journal) { /* a shell child's own output so far */
            strvec_t lines = {0};
            lj_read(x->journal, 1, 200, true, &lines);
            char *t = strvec_join(&lines, "\n");
            if (*t) json_set_str(o, "output", t);
            free(t);
            strvec_free(&lines);
        }
        json_set_bool(o, "delivered", x->delivered);
        if ((x->bash && x->bash->streams) || x->journal || x->out_file) json_set_bool(o, "streams", true);
    }
    return o;
}

/* lastLine (dock/jobs.tsx): the last non-blank line of `text` as a terminal would leave it (after its last carriage
 * return), owned */
static char *last_line(const char *text, size_t n) {
    size_t end = n;
    while (end > 0) {
        size_t start = end;
        while (start > 0 && text[start - 1] != '\n') start--;
        size_t e = end;
        while (e > start && isspace((unsigned char)text[e - 1])) e--;
        if (e > start) {
            size_t s = start;
            for (size_t k = start; k < e; k++)
                if (text[k] == '\r') s = k + 1;
            return xstrndup(text + s, e - s);
        }
        end = start ? start - 1 : 0;
    }
    return xstrdup("");
}

const char *jobs_outcome(jobs_t *j, const char *id, bool *consumed, char **error) {
    *error = NULL;
    pthread_mutex_lock(&j->mu);
    const bgjob_t *x = find_locked(j, id);
    if (x && (x->hidden || x->attached)) x = NULL;
    const char *status = !x ? NULL : x->cancelled ? "cancelled" : job_status(x); /* at once, though its work may still unwind */
    *consumed = x && x->delivered;
    if (x && x->done && x->failed && !x->cancelled && x->result) {
        const char *p = x->result + strspn(x->result, "\n\r\t ");
        *error = xstrndup(p, strcspn(p, "\n"));
    }
    pthread_mutex_unlock(&j->mu);
    return status;
}

json_t *jobs_lines(jobs_t *j) {
    json_t *arr = json_arr();
    if (!j) return arr;
    prune(j);
    /* the tail is the job's reported progress (AsyncJob.progressText): a bash call's own job prints into it; a process a
     * command left running (a shell child) reports none */
    pthread_mutex_lock(&j->mu);
    for (size_t i = 0; i < j->v.n; i++) {
        bgjob_t *x = j->v.v[i];
        if (x->done || x->hidden || x->attached || x->agent_id) continue;
        json_t *row = json_obj();
        json_set_str(row, "id", x->id);
        char *name = x->intent && *x->intent ? tool_intent_label(x->intent) : xstrdup(x->label ? x->label : x->id);
        json_set_str(row, "name", name);
        json_set_str(row, "label", x->label ? x->label : x->id);
        free(name);
        char *tail = last_line(x->output.s ? x->output.s : "", x->output.len);
        json_set_str(row, "tail", tail);
        free(tail);
        json_set_int(row, "start", x->started);
        json_set_bool(row, "holds", !x->observe);
        json_push(arr, row);
    }
    pthread_mutex_unlock(&j->mu);
    return arr;
}

json_t *jobs_snapshot(jobs_t *j) {
    json_t *arr = json_arr();
    if (!j) return arr;
    prune(j);
    pthread_mutex_lock(&j->mu);
    for (size_t i = 0; i < j->v.n; i++) {
        bgjob_t *x = j->v.v[i];
        if (x->hidden || x->attached) continue;
        json_t *row = job_json(x, false);
        if (x->quiet) json_set_bool(row, "quiet", true);
        json_push(arr, row);
    }
    pthread_mutex_unlock(&j->mu);
    return arr;
}

void jobs_request_captions(jobs_t *j, int64_t after_ms, bool (*busy)(void), void (*start)(job_caption_t *c, const char *command, const char *intent, int64_t timeout_sec)) {
    if (!j) return;
    int64_t now = now_ms();
    pthread_mutex_lock(&j->mu);
    for (size_t i = 0; i < j->v.n; i++) {
        bgjob_t *x = j->v.v[i];
        if (x->done || x->hidden || x->attached || !x->bash || !x->bash->cmd || x->caption_asked) continue;
        if (now - x->started < after_ms || busy()) continue;
        x->caption_asked = true;
        if (!job_caption_needed(x->bash->cmd)) continue;
        x->caption = xcalloc(1, sizeof *x->caption);
        pthread_mutex_init(&x->caption->mu, NULL);
        x->caption->refs = 1;
        start(x->caption, x->bash->cmd, x->intent, x->timeout_sec);
    }
    pthread_mutex_unlock(&j->mu);
}

json_t *jobs_get(jobs_t *j, const char *id) {
    if (!j || !id) return NULL;
    prune(j);
    json_t *o = NULL;
    pthread_mutex_lock(&j->mu);
    bgjob_t *x = find_locked(j, id);
    if (x && !x->hidden && !x->attached) o = job_json(x, true);
    pthread_mutex_unlock(&j->mu);
    return o;
}

static char *one_line(const char *s, size_t max) {
    sb_t b = SB_INIT;
    bool sp = false;
    for (const char *p = s; *p; p++) {
        if (isspace((unsigned char)*p)) {
            if (b.len && !sp) sb_putc(&b, ' ');
            sp = true;
        } else {
            sb_putc(&b, *p);
            sp = false;
        }
    }
    while (b.len && b.s[b.len - 1] == ' ') sb_truncate(&b, b.len - 1);
    if (utf8_strlen(sb_cstr(&b)) > max) {
        /* cut on a code point boundary */
        size_t cps = 0, i = 0;
        while (i < b.len && cps < max - 1) {
            uint32_t cp;
            i += (size_t)utf8_decode(b.s + i, b.len - i, &cp);
            cps++;
        }
        sb_truncate(&b, i);
        sb_append(&b, "…");
    }
    return sb_detach(&b);
}

static char *decode_stream(const char *s, size_t len) {
    /* CR progress becomes lines; control sequences are stripped */
    sb_t b = SB_INIT;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == 0x1b) {
            if (i + 1 < len && s[i + 1] == '[') {
                i += 2;
                while (i < len && !((unsigned char)s[i] >= 0x40 && (unsigned char)s[i] <= 0x7e)) i++;
            } else if (i + 1 < len && s[i + 1] == ']') {
                i += 2;
                while (i < len && s[i] != 0x07 && !(s[i] == 0x1b && i + 1 < len && s[i + 1] == '\\')) i++;
                if (i < len && s[i] == 0x1b) i++;
            } else {
                i++;
            }
            continue;
        }
        if (c == '\r') {
            if (i + 1 < len && s[i + 1] == '\n') continue;
            sb_putc(&b, '\n');
            continue;
        }
        if (c < 0x20 && c != '\n' && c != '\t') continue;
        sb_putc(&b, (char)c);
    }
    char *r = utf8_sanitize(b.s ? b.s : "", b.len);
    sb_free(&b);
    return r;
}

/* jobOutputSources: stream 0 is the job's own stdout+stderr, then the file a shell child's output goes to, then the
 * pipes between a command's `|` stages */
#define STREAM_PAGE_LINES 2000
#define STREAM_PAGE_BYTES (50 * 1024)

static void outputs_row(sb_t *b, const char *id, int n, const char *kind, bool open, int64_t lines, int64_t bytes,
                        const char *label) {
    char *sz = fmt_bytes(bytes);
    sb_appendf(b, "%sproc://%s/streams/%d %s %s %lld lines, %s \xe2\x80\x94 %s", b->len ? "\n" : "", id, n, kind,
               open ? "open" : "closed", (long long)lines, sz, label);
    free(sz);
}

static char *outputs_listing(const bgjob_t *x) {
    sb_t b = SB_INIT;
    int n = 0;
    if (x->journal) {
        jobout_info_t i;
        lj_info(x->journal, &i);
        outputs_row(&b, x->id, n++, "output", i.open, i.lines, i.bytes, "output");
    }
    if (x->out_file) {
        jobout_info_t i;
        jobout_file_info(x->out_file, &i);
        outputs_row(&b, x->id, n++, "file", !x->done, i.lines, i.bytes, x->out_file);
    }
    streams_t *s = x->bash ? x->bash->streams : NULL;
    if (s) {
        pthread_mutex_lock(&s->mu);
        for (size_t k = 0; k < s->v.n; k++) {
            pstream_t *ps = &s->v.v[k];
            char *pr = one_line(ps->producer, 80), *co = one_line(ps->consumer, 80), *label = xasprintf("%s \xe2\x86\x92 %s", pr, co);
            outputs_row(&b, x->id, n++, "pipe", !x->done, out_count_nl(ps->buf.s ? ps->buf.s : "", ps->buf.len), (int64_t)ps->total, label);
            free(pr);
            free(co);
            free(label);
        }
        pthread_mutex_unlock(&s->mu);
    }
    if (!b.len) sb_appendf(&b, "%s has no output streams.", x->id);
    return sb_detach(&b);
}

/* streamPage: the retained complete lines of a stream, then what is no longer kept or where to continue */
static char *outputs_page(const bgjob_t *x, int n, char **err) {
    int file_id = x->journal ? 1 : 0, pipe_base = file_id + (x->out_file ? 1 : 0);
    const char *file = NULL;
    ljournal_t *lj = NULL;
    if (x->journal && n == 0) lj = x->journal;
    else if (x->out_file && n == file_id) file = x->out_file;
    if (!lj && !file) {
        streams_t *s = x->bash ? x->bash->streams : NULL;
        int idx = pipe_base;
        size_t k = (size_t)(n - idx);
        if (!s || n < idx || k >= s->v.n) {
            *err = xasprintf("Stream not found: proc://%s/streams/%d. List them with proc://%s/streams.", x->id, n, x->id);
            return NULL;
        }
        pthread_mutex_lock(&s->mu);
        pstream_t *ps = &s->v.v[k];
        char *txt = decode_stream(ps->buf.s ? ps->buf.s : "", ps->buf.len);
        if (ps->start > 0) {
            char *sz = fmt_bytes((int64_t)ps->start), *t = xasprintf("[first %s no longer kept]\n%s", sz, txt);
            free(sz);
            free(txt);
            txt = t;
        }
        pthread_mutex_unlock(&s->mu);
        return txt;
    }
    jobout_info_t i;
    strvec_t lines = {0};
    if (lj) {
        lj_info(lj, &i);
        lj_read(lj, 1, STREAM_PAGE_LINES + 1, false, &lines);
    } else {
        jobout_file_info(file, &i);
        jobout_file_read(file, 1, STREAM_PAGE_LINES + 1, false, &lines);
    }
    char *uri = xasprintf("proc://%s/streams/%d", x->id, n);
    sb_t b = SB_INIT, notes = SB_INIT;
    if (i.binary) sb_appendf(&notes, "Binary output omitted: %s", uri);
    size_t shown = 0, bytes = 0;
    for (; !i.binary && shown < lines.n && shown < STREAM_PAGE_LINES; shown++) {
        size_t l = strlen(lines.v[shown]) + (shown > 0);
        if (bytes + l > STREAM_PAGE_BYTES && shown) break;
        bytes += l;
        sb_appendf(&b, "%s%s", shown ? "\n" : "", lines.v[shown]);
    }
    if (shown == 1 && !*lines.v[0]) sb_putc(&b, '\n'); /* a lone empty complete line is data, not an empty stream */
    if (i.first_kept > 1) {
        char *t = xasprintf("lines 1\xe2\x80\x93%lld are no longer kept%s%s", (long long)(i.first_kept - 1), notes.len ? "\n" : "", sb_cstr(&notes));
        sb_clear(&notes);
        sb_append(&notes, t);
        free(t);
    }
    if (!i.binary && shown < lines.n)
        sb_appendf(&notes, "%sContinue at %s:%lld- (%lld complete lines).", notes.len ? "\n" : "", uri,
                   (long long)(i.first_kept + (int64_t)shown), (long long)i.lines);
    if (!b.len && !notes.len) sb_appendf(&notes, "No complete lines in the requested range (%lld complete lines).", (long long)i.lines);
    if (notes.len) sb_appendf(&b, "%s%s", b.len ? "\n" : "", sb_cstr(&notes));
    sb_free(&notes);
    strvec_free(&lines);
    free(uri);
    return sb_detach(&b);
}

char *jobs_streams(jobs_t *j, const char *id, int n, char **err) {
    *err = NULL;
    pthread_mutex_lock(&j->mu);
    bgjob_t *x = find_locked(j, id);
    if (!x || x->hidden || x->attached) {
        pthread_mutex_unlock(&j->mu);
        *err = xasprintf("Background job not found: %s", id);
        return NULL;
    }
    char *r = NULL;
    if (!x->journal && !x->out_file && !(x->bash && x->bash->streams))
        *err = xasprintf("proc://%s has no streams: only bash jobs record their `|` stages and redirected files. Read proc://%s "
                         "for its output.",
                         id, id);
    else r = n < 0 ? outputs_listing(x) : outputs_page(x, n, err);
    pthread_mutex_unlock(&j->mu);
    return r;
}

#define PANE_BYTES (64 * 1024) /* STREAM_TAIL_BYTES */
#define PANE_LINES 2000

/* the newest `PANE_BYTES` of `len` bytes from a whole line on; NULL when they are binary (owned) */
static char *newest_text(const char *s, size_t len) {
    size_t at = len > PANE_BYTES ? len - PANE_BYTES : 0;
    if (len && memchr(s + at, 0, len - at)) return NULL;
    if (at) {
        const char *nl = memchr(s + at, '\n', len - at);
        if (nl) at = (size_t)(nl - s) + 1;
    }
    return utf8_sanitize(len ? s + at : "", len - at);
}

static json_t *inspect_stream(const char *kind, int id, const char *producer, const char *consumer, int64_t bytes, bool open, int64_t modified,
                              char *text) {
    json_t *o = json_obj();
    json_set(o, "id", json_str_own(xasprintf("%s:%d", kind, id)));
    json_set_str(o, "kind", kind);
    json_set_str(o, "producer", producer);
    json_set_str(o, "consumer", consumer);
    json_set_int(o, "bytes", bytes);
    json_set_bool(o, "open", open);
    json_set_int(o, "modified", modified);
    if (text) json_set(o, "text", json_str_own(text));
    return o;
}

json_t *jobs_inspect(jobs_t *j, const char *id) {
    if (!j || !id) return NULL;
    prune(j);
    pthread_mutex_lock(&j->mu);
    bgjob_t *x = find_locked(j, id);
    if (!x || x->hidden || x->attached) {
        pthread_mutex_unlock(&j->mu);
        return NULL;
    }
    json_t *o = json_obj(), *pids = json_arr(), *streams = json_arr();
    const char *command = x->bash ? x->bash->cmd : x->command;
    if (command) json_set_str(o, "command", command);
    if (x->bash && x->bash->cwd) json_set_str(o, "cwd", x->bash->cwd);
    if (!x->done && x->pid > 0) json_push(pids, json_int(x->pid));
    /* a run that ended by itself has a code; any completed command exited 0 */
    if (x->done && x->bash && x->bash->rc == 0 && !x->bash->res.timed_out && !x->bash->res.cancelled) json_set_int(o, "exitCode", x->bash->res.exit_code);
    else if (x->done && str_eq(x->type, "bash") && str_eq(job_status(x), "completed")) json_set_int(o, "exitCode", 0);
    jobout_info_t own = {0};
    if (x->journal) lj_info(x->journal, &own);
    if (own.bytes) json_set_int(o, "outputModified", own.modified);
    if (x->done) {
        json_set_str(o, "output", x->result ? x->result : "");
    } else if (x->output.len) {
        char *text = newest_text(x->output.s, x->output.len);
        json_set_str(o, "output", text ? text : "");
        free(text);
    } else if (x->journal) { /* a shell child's own output so far */
        strvec_t lines = {0};
        lj_read(x->journal, 1, PANE_LINES, true, &lines);
        json_set(o, "output", json_str_own(strvec_join(&lines, "\n")));
        strvec_free(&lines);
    }
    streams_t *s = x->bash ? x->bash->streams : NULL;
    if (s) {
        pthread_mutex_lock(&s->mu);
        for (size_t i = 0; i < s->v.n; i++) {
            const pstream_t *ps = &s->v.v[i];
            json_push(streams, inspect_stream("pipe", (int)i + 1, ps->producer, ps->consumer, (int64_t)ps->total, !x->done, ps->modified,
                                              newest_text(ps->buf.s, ps->buf.len)));
        }
        pthread_mutex_unlock(&s->mu);
    }
    if (x->out_file) {
        jobout_info_t file = {0};
        jobout_file_info(x->out_file, &file);
        strvec_t lines = {0};
        if (!file.binary) jobout_file_read(x->out_file, 1, PANE_LINES, true, &lines);
        json_push(streams, inspect_stream("file", (int)json_len(streams) + 1, command ? command : x->label, x->out_file, file.bytes, !x->done,
                                          file.modified, file.binary ? NULL : strvec_join(&lines, "\n")));
        strvec_free(&lines);
    }
    json_set(o, "pids", pids);
    json_set(o, "streams", streams);
    pthread_mutex_unlock(&j->mu);
    return o;
}

void jobs_set_quiet(jobs_t *j, const char *id) {
    pthread_mutex_lock(&j->mu);
    bgjob_t *x = find_locked(j, id);
    if (x) {
        x->quiet = true;
        if (x->done && !x->delivered) {
            x->delivered = true;
            x->delivered_at = now_ms();
        }
    }
    pthread_mutex_unlock(&j->mu);
}

/* ---------- elapsed `wait` tails (async/wait-output.ts) ---------- */

#define TAIL_LINES_PER_JOB 11
#define TAIL_COLUMNS 240

static void xml_text(sb_t *b, const char *s, bool attr) {
    for (; *s; s++) {
        if (*s == '&') sb_append(b, "&amp;");
        else if (*s == '<') sb_append(b, "&lt;");
        else if (*s == '>') sb_append(b, "&gt;");
        else if (attr && *s == '"') sb_append(b, "&quot;");
        else sb_putc(b, *s);
    }
}

void jobs_elapsed_tail(jobs_t *j, const char *id, size_t *lines_left, size_t *bytes_left, char **block, char **quiet,
                       char **also, int64_t *last_output) {
    *block = *quiet = *also = NULL;
    *last_output = 0;
    pthread_mutex_lock(&j->mu);
    bgjob_t *x = find_locked(j, id);
    if (!x || x->done || (!x->journal && !x->out_file)) {
        pthread_mutex_unlock(&j->mu);
        return;
    }
    /* the sources with what this reader consumed of each: the job's own output, then a redirected file */
    jobout_info_t info[2] = {{0}, {0}};
    bool has[2] = {x->journal != NULL, x->out_file != NULL};
    int64_t after[2] = {x->tail_seen, x->tail_seen_file};
    if (has[0]) lj_info(x->journal, &info[0]);
    if (has[1] && !jobout_file_info(x->out_file, &info[1])) has[1] = false;
    int primary = -1;
    bool had = false, partial = false;
    sb_t others = SB_INIT;
    for (int k = 0; k < 2; k++) {
        if (!has[k]) continue;
        const jobout_info_t *i = &info[k];
        if (i->bytes > 0 || i->partial) {
            had = true;
            if (i->modified) *last_output = MAX(*last_output, i->modified);
        }
        partial = partial || (i->partial && !i->binary);
        bool eligible = !i->binary && i->lines > after[k] && i->first_kept <= i->lines;
        if (primary < 0 && eligible) primary = k;
        else if (i->binary) sb_appendf(&others, "%sproc://%s/streams/%d (binary output omitted)", others.len ? ", " : "", x->id, k && has[0] ? 1 : 0);
        else if (i->lines > after[k])
            sb_appendf(&others, "%sproc://%s/streams/%d (+%lld lines)", others.len ? ", " : "", x->id, k && has[0] ? 1 : 0,
                       (long long)(i->lines - after[k]));
    }
    if (others.len) *also = xasprintf("also new: %s", sb_cstr(&others));
    sb_free(&others);
    char *age = *last_output ? usage_fmt_duration((double)MAX(0, now_ms() - *last_output)) : NULL;
    if (primary < 0) {
        bool binary = (has[0] && info[0].binary) || (has[1] && info[1].binary);
        if (partial) *quiet = xasprintf("partial line pending%s%s%s", age ? "; last output " : "", age ? age : "", age ? " ago" : "");
        else if (binary) {
            *quiet = xasprintf("binary output omitted; read proc://%s/streams/%d", x->id, has[0] && info[0].binary ? 0 : has[0] ? 1 : 0);
            free(*also);
            *also = NULL;
        } else if (had)
            *quiet = xasprintf("no new complete lines%s%s%s", age ? "; last output " : "", age ? age : "", age ? " ago" : "");
        else *quiet = xstrdup("no output since launch");
        free(age);
        pthread_mutex_unlock(&j->mu);
        return;
    }
    free(age);
    int sid = primary == 1 && has[0] ? 1 : 0;
    char *uri = xasprintf("proc://%s/streams/%d", x->id, sid);
    const jobout_info_t *i = &info[primary];
    int64_t max = MIN((int64_t)TAIL_LINES_PER_JOB, MIN((int64_t)*lines_left, i->lines - after[primary]));
    if (max <= 0 || *bytes_left == 0) {
        *quiet = xasprintf("tail budget exhausted; read %s", uri);
        free(uri);
        pthread_mutex_unlock(&j->mu);
        return;
    }
    strvec_t page = {0};
    int64_t from = primary == 0 ? lj_read(x->journal, after[0] + 1, max, true, &page)
                                : jobout_file_read(x->out_file, after[1] + 1, max, true, &page);
    if (!page.n) {
        *quiet = xasprintf("new lines no longer available; read %s", uri);
        free(uri);
        strvec_free(&page);
        pthread_mutex_unlock(&j->mu);
        return;
    }
    /* the newest lines that fit the byte budget */
    size_t first = page.n;
    strvec_t shown = {0};
    while (first > 0) {
        char *cut = tui_truncate_to_width(page.v[first - 1], TAIL_COLUMNS, "\xe2\x80\xa6");
        sb_t e = SB_INIT;
        xml_text(&e, cut, false);
        free(cut);
        size_t bytes = e.len + (shown.n > 0);
        if (bytes > *bytes_left) {
            sb_free(&e);
            break;
        }
        *bytes_left -= bytes;
        strvec_push_own(&shown, sb_detach(&e));
        first--;
    }
    if (!shown.n) {
        *quiet = xasprintf("tail budget exhausted; read %s", uri);
    } else {
        *lines_left -= shown.n;
        sb_t b = SB_INIT;
        sb_append(&b, "<tail src=\"");
        xml_text(&b, uri, true);
        sb_appendf(&b, "\" offset=%lld>\n", (long long)(from + (int64_t)first));
        for (size_t k = shown.n; k > 0; k--) sb_appendf(&b, "%s\n", shown.v[k - 1]);
        sb_append(&b, "</tail>");
        *block = sb_detach(&b);
        int64_t end = from + (int64_t)page.n - 1;
        if (primary == 0) x->tail_seen = MAX(x->tail_seen, end);
        else x->tail_seen_file = MAX(x->tail_seen_file, end);
    }
    strvec_free(&shown);
    strvec_free(&page);
    free(uri);
    pthread_mutex_unlock(&j->mu);
}

/* ---------- services ownership ---------- */

void jobs_own_service(jobs_t *j, const char *name) {
    pthread_mutex_lock(&j->mu);
    if (!strvec_contains(&j->services, name)) strvec_push(&j->services, name);
    pthread_mutex_unlock(&j->mu);
}

bool jobs_owns_service(jobs_t *j, const char *name) {
    pthread_mutex_lock(&j->mu);
    bool r = strvec_contains(&j->services, name);
    pthread_mutex_unlock(&j->mu);
    return r;
}

char *jobs_owned_service_list(jobs_t *j) {
    sb_t b = SB_INIT;
    if (j) {
        pthread_mutex_lock(&j->mu);
        for (size_t i = 0; i < j->services.n; i++) sb_appendf(&b, "%s`proc://%s`", b.len ? ", " : "", j->services.v[i]);
        pthread_mutex_unlock(&j->mu);
    }
    return b.len ? sb_detach(&b) : (sb_free(&b), xstrdup(""));
}

void jobs_service_stopping(jobs_t *j, const char *name) {
    pthread_mutex_lock(&j->mu);
    for (size_t i = 0; i < j->v.n; i++) {
        bgjob_t *x = j->v.v[i];
        if (str_eq(x->type, "service") && !x->done && str_eq(x->agent_id, name)) x->quiet = true;
    }
    pthread_mutex_unlock(&j->mu);
}

/* services.c reads the owned names */
strvec_t *jobs_services_locked(jobs_t *j, pthread_mutex_t **mu) {
    *mu = &j->mu;
    return &j->services;
}

/* ---------- subagent job handoff (task.pendingJobs) ---------- */

json_t *jobs_handoff_bash(jobs_t *from, jobs_t *to) {
    json_t *moved = json_arr();
    if (!from || !to || from == to) return moved;
    jobs_t *first = from < to ? from : to, *second = from < to ? to : from;
    pthread_mutex_lock(&first->mu);
    pthread_mutex_lock(&second->mu);
    bool any = false;
    for (size_t i = 0; i < from->v.n;) {
        bgjob_t *x = from->v.v[i];
        /* a background bash command in a process of its own, or a process a bash command left running (a shell child):
         * one running inside the session's persistent shell ends with that shell, so it stays and holds the run */
        bool own_process = x->shell_child || (x->bash && (!x->bash->shell || x->bash->temp_shell));
        if (!own_process || x->done || x->attached || x->killed || x->hidden || !x->id) {
            i++;
            continue;
        }
        memmove(from->v.v + i, from->v.v + i + 1, (from->v.n - i - 1) * sizeof(*from->v.v));
        from->v.n--;
        if (id_taken(to, x->id)) { /* ids are per manager: a clash takes the next free suffix */
            char *id = assign_id(to, x->id, x, true);
            free(x->id);
            x->id = id;
        } else if (!strvec_contains(&to->used, x->id)) {
            strvec_push(&to->used, x->id);
        }
        x->quiet = false;
        x->quiet_eligible = false; /* the spawner asked for it: a quick success is still delivered */
        /* the giving session's end (its shell's teardown, its leftover reaping) leaves the process to the new owner */
        if (x->shell_child && x->pid > 0 && !x->spared) {
            ptab_spare(x->pid);
            x->spared = true;
        }
        __atomic_store_n(&x->owner, to, __ATOMIC_RELEASE);
        vec_push(&to->v, x);
        any = true;
        json_t *h = json_obj();
        json_set_str(h, "id", x->id);
        json_set_str(h, "label", x->label ? x->label : "");
        if (x->deadline_at) json_set_int(h, "deadlineAt", x->deadline_at);
        else if (x->timeout_sec > 0) json_set_int(h, "deadlineAt", x->started + x->timeout_sec * 1000);
        if (x->observe) json_set_bool(h, "observeOnly", true);
        json_push(moved, h);
    }
    if (any) pthread_cond_broadcast(&from->cv);
    pthread_mutex_unlock(&second->mu);
    pthread_mutex_unlock(&first->mu);
    return moved;
}
