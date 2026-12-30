/* jobs.h - background jobs (port of omp's AsyncJobManager subset) shared by the bash, task and wait tools, proc:// and
 * the session runtime: foreground bash commands promoted past the foreground window, the shell children a command
 * leaves running (`cmd &`, `nohup`, `disown`; shjobs.h), subagent task jobs and service watchers. Settled results are
 * delivered to the owning agent as a follow-up (or collected by the `wait` tool); delivered rows stay readable via
 * proc:// for ~30s, others for ~5min. */
#ifndef OMC_JOBS_H
#define OMC_JOBS_H

#include "core/core.h"
#include "core/json.h"
#include "core/proc.h"

#include <pthread.h>
#include <signal.h>

typedef struct jobs jobs_t;
typedef struct job bgjob_t;
struct shell;

/* FOREGROUND_WINDOW_MS: how long a foreground bash command or eval cell runs before it becomes a job */
#define FOREGROUND_WINDOW_MS 60000

/* job body, runs on the job's own thread; returns the owned result text and sets *failed */
typedef char *(*job_fn)(bgjob_t *job, void *ud, bool *failed);

jobs_t *jobs_new(void);
void jobs_free(jobs_t *j); /* cancels and joins running jobs, stops owned session-mode services */
/* fn runs on the job's thread right after a (visible) job settles */
void jobs_set_notify(jobs_t *j, void (*fn)(void *ud), void *ud);

char *job_command_identity(const char *command);    /* commandIdentity (owned) */
char *job_escape_harness_tags(const char *text);    /* escapeHarnessTags (owned) */
struct toolcmd_run;
struct ljournal;
/* `notify` batches (notify.h): queue one (service watchers), peek, take (each entry's `running` set now; owned, NULL
 * when none). Queuing wakes the session like a settled job and ends a blocked wait. */
void jobs_queue_notice(jobs_t *j, json_t *entry);
bool jobs_has_notices(jobs_t *j);
json_t *jobs_take_notices(jobs_t *j);
/* generic job of `type` ("task", "service", ...). id_hint NULL => a slug of the label; a taken id gets a -N suffix.
 * agent_id: subagent behind a task job (NULL otherwise). hidden: never listed (service watchers).
 * ud_free (may be NULL) releases ud after the job is reaped. Returns the owned job id. */
char *jobs_start(jobs_t *j, const char *type, const char *id_hint, const char *label, const char *agent_id, bool hidden,
                 job_fn fn, void *ud, void (*ud_free)(void *));

/* a job with its process facts (AsyncJobRegisterOptions); jobs_start is the plain form */
typedef struct {
    const char *type, *label, *intent;
    const char *command;         /* a bash command: names the job (slug and label) */
    bool shell_child;            /* origin "shellChild" (shjobs.c) */
    bool observe;                /* holdsRun false: never keeps a run open */
    bool quiet_eligible;         /* a success within 1 s of `started` is not delivered */
    int64_t deadline_at;         /* epoch ms, 0 none */
    int64_t started;             /* epoch ms the work began (0: now) */
    int64_t pid;                 /* the process the job watches */
    struct ljournal *journal;    /* stream 0, its output (a reference is taken; NULL none) */
    const char *out_file;        /* the regular file its output goes to (NULL none) */
    job_fn fn;
    void *ud;
    void (*ud_free)(void *);
} job_spec_t;
char *jobs_start_spec(jobs_t *j, const job_spec_t *spec);

/* publishFailed: an already-failed job of `type` (no thread, no running slot) delivered like any settled job; id_hint
 * keeps a known id (automatic slugs never reuse it). Returns the owned job id. */
char *jobs_publish_failed(jobs_t *j, const char *type, const char *id_hint, const char *label, const char *error_text);

/* the job's settlement is not delivered to the agent (still listed by proc://) */
void jobs_set_quiet(jobs_t *j, const char *id);

/* deliveryGroup: `id` joins the wave of one `task` call's `wake: "all"` jobs. A member that settles while another of
 * its wave still runs is held (left out of jobs_undelivered / jobs_take_finished, its owner not woken) for a window, a
 * quarter of its run between 5 s and 60 s; each later settle restarts it for every member held. The window's end, or no
 * member running any more (a cancelled one need not finish unwinding), releases them together. */
void jobs_set_wave(jobs_t *j, const char *id, const char *wave);
void jobs_set_wave_hold_ms(jobs_t *j, int64_t ms); /* a fixed hold window (tests); 0: the default */
/* the settled wave members their wave holds now (a wait's heldAtEntry) */
strvec_t jobs_held_ids(jobs_t *j);

/* a caption being written for a job: shared with the writer's thread, which may outlive the job */
typedef struct job_caption {
    pthread_mutex_t mu;
    int refs;
    char *text; /* set once written */
    volatile sig_atomic_t cancel; /* the job is gone: the request is pointless */
} job_caption_t;
void job_caption_unref(job_caption_t *c);
/* JobWidgets.requestCaption: ask once per job for the caption of each running command that has run `after_ms`. The
 * command needs no caption or `busy()` says the writers are full: the former is decided for good, the latter retried
 * by a later listing. `start` takes a reference on the caption it keeps. */
void jobs_request_captions(jobs_t *j, int64_t after_ms, bool (*busy)(void), void (*start)(job_caption_t *c, const char *command, const char *intent, int64_t timeout_sec));

/* job-side helpers (call from the job body) */
const char *job_id(const bgjob_t *job);
volatile sig_atomic_t *job_cancel_flag(bgjob_t *job);
bool job_killed(bgjob_t *job); /* the cancel came from jobs_cancel (a kill), not the session's teardown */
void job_set_output(bgjob_t *job, const char *text); /* live output/progress shown by proc://<id> */
/* takes `text`: a settled shell child's unseen last lines and where the rest is; `spilled`: that is a session spill,
 * not its proc:// streams (only then does a consumed row take the short grace) */
void job_set_terminal(bgjob_t *job, char *text, bool spilled);
/* the job's work ended at `at` (epoch ms), before its fn returns: its duration and the quiet-success check use it */
void job_set_exited(bgjob_t *job, int64_t at);
int64_t job_tail_seen(bgjob_t *job);                 /* the last stream-0 line an elapsed `wait` showed */

/* ---------- foreground bash, promoted to a job past the foreground window ---------- */
struct shjobs_launch;
typedef struct {
    const char *cmd, *cwd, *intent;
    int64_t timeout_ms;
    struct shell *shell;             /* the session's persistent shell (NULL => a fresh one); a busy one is forked */
    proc_output_cb cb;               /* output while attached */
    void *cb_ud;
    struct toolcmd_run *run;         /* the call's tool commands (owned by the job, ended with its shell run) */
    const strvec_t *session_env;     /* the run's session identity (tool_session_env) */
    const char *notify;              /* a validated `notify` regex: its matches queue once promoted */
    struct shjobs_launch *children;  /* how the shell children the run leaves become jobs (taken; NULL: they don't) */
} job_fg_spec_t;
/* Start a command as an attached (unlisted) foreground job. Owned handle id. */
char *jobs_start_bash_fg(jobs_t *j, const job_fg_spec_t *spec);
/* wait up to ms for an attached job; returns true once it finished. A set *cancel cancels the command. */
bool jobs_fg_wait(jobs_t *j, const char *id, int64_t ms, volatile sig_atomic_t *cancel);
/* take a finished attached job's raw result (removes the job); *notice (owned, may be NULL) explains a temporary shell;
 * *children (owned, may be NULL) are the jobs its shell children became (shjobs_publish rows) */
bool jobs_fg_take(jobs_t *j, const char *id, proc_result_t *out, char **notice, json_t **children);
/* detach a running attached job into a regular background job; returns its owned slug id (NULL if the job already
 * finished — then take it). Output forwarding stops before this returns. `window_spent`: it ran its whole foreground
 * window (foregroundWindowSpent: the first `wait` on it takes the long window) */
char *jobs_fg_detach(jobs_t *j, const char *id, bool window_spent);

/* transferJobs (task.pendingJobs: handoff): move `from`'s running background bash jobs that run in a process of their
 * own (shell children included: their processes are spared from `from`'s session teardown until they end) to `to`,
 * which then receives their results and notify matches; [{id, label, deadlineAt?, observeOnly?}] of the moved jobs
 * (owned, ids as `to` lists them) */
json_t *jobs_handoff_bash(jobs_t *from, jobs_t *to);

/* ---------- queries ---------- */
size_t jobs_running(jobs_t *j);     /* running visible jobs (service watchers excluded) */
size_t jobs_running_all(jobs_t *j); /* running jobs incl. service watchers */
/* running visible jobs that keep their owner's run open (holdsOwnerRun: observe-only shell children do not) */
size_t jobs_running_held(jobs_t *j);
/* running jobs a `wait` watches: visible and delivering a result (a peer's wake turn is not one) */
size_t jobs_running_watchable(jobs_t *j);
/* watchJobs: a `wait` watches the running jobs; their quick successes are delivered after all. Returns whether one of
 * them spent its foreground window (the credit is used up: a wait's first window is the long one) */
bool jobs_watch_running(jobs_t *j);
size_t jobs_undelivered(jobs_t *j);
/* settled, not yet delivered jobs as [{jobId,label,type,result,failed,durationMs,agentId?,terminal?}]; marks them
 * delivered */
json_t *jobs_take_finished(jobs_t *j);
/* settledJobIds: ids of the jobs that have already settled (a call's entry state) */
strvec_t jobs_settled_ids(jobs_t *j);
/* job `id`'s row once it settled, waiting up to max_ms for that; its delivery is taken over (*consumed: it had already been
 * delivered, or never will be). NULL while it still runs, or when there is none */
json_t *jobs_take_settled(jobs_t *j, const char *id, int64_t max_ms, bool *consumed);
/* block until a job settles (returns undelivered count), nothing runs, cancel, or max_ms; service watchers count
 * only with include_services */
int jobs_wait_any(jobs_t *j, volatile sig_atomic_t *cancel, int64_t max_ms);
int jobs_wait_any_ex(jobs_t *j, volatile sig_atomic_t *cancel, int64_t max_ms, bool include_services);
bool jobs_cancel(jobs_t *j, const char *id); /* NULL = all visible jobs */
bool jobs_kill_sent(jobs_t *j, const char *id); /* jobs_cancel already reached it */
/* ShellJobController.terminate: kill every running shell child job and wait (up to max_ms) for them to settle */
void jobs_terminate_shell_children(jobs_t *j, int64_t max_ms);
/* the processes running shell child jobs watch (leftover scans leave their trees alone): owned array, count in *n */
int64_t *jobs_shell_child_pids(jobs_t *j, size_t *n);
/* [{id,type,label,status,durationMs,startedAt,endedAt?,agentId?,quiet?,deadlineAt?,outputModified?,hasOutputs?}] of
 * listed jobs (owned) */
json_t *jobs_snapshot(jobs_t *j);
/* how a listed job is (running | completed | failed | cancelled), whether its result reached its owner, and the first line of what a
 * failed one says (owned, else NULL); NULL if unknown */
const char *jobs_outcome(jobs_t *j, const char *id, bool *consumed, char **error);
/* the job lines' source (omp ui/dock/jobs.tsx jobLines): the live listed background jobs that run no agent and are not
 * in the foreground, registration order: [{id, name (the call's intent label, else the job label), tail (its newest
 * output line, raw; "" before it prints), start (epoch ms), holds (the run stays open for it)}] (owned) */
json_t *jobs_lines(jobs_t *j);
/* one listed job: snapshot fields + result/output; NULL if unknown (owned) */
json_t *jobs_get(jobs_t *j, const char *id);
/* what the jobs sheet shows of one listed job (inspectAsyncJob): {command?, cwd?, pids: [], exitCode?, output, outputModified?, streams:
 * [{id, kind: "pipe" | "file", producer, consumer, bytes, open, modified, text (its newest; absent: binary)}]}; NULL if unknown (owned) */
json_t *jobs_inspect(jobs_t *j, const char *id);
/* proc://<id>/streams: n < 0 lists the job's streams, else reads stream n; owned text or NULL + *err */
char *jobs_streams(jobs_t *j, const char *id, int n, char **err);
/* collectElapsedTails for one running job: its new complete lines as a `<tail …>` block, else a quiet line, and the
 * "also new" note (each owned or NULL); *last_output the epoch ms its output last changed (0 unknown). The lines shown
 * are consumed; lines_left and bytes_left are the wait's remaining budget. */
void jobs_elapsed_tail(jobs_t *j, const char *id, size_t *lines_left, size_t *bytes_left, char **block, char **quiet,
                       char **also, int64_t *last_output);

/* services this job manager started (stopped on jobs_free unless persistent/detached) */
void jobs_own_service(jobs_t *j, const char *name);
bool jobs_owns_service(jobs_t *j, const char *name);
/* liveOwnedServiceNames as "`proc://a`, `proc://b`" (owned; "" when none) */
char *jobs_owned_service_list(jobs_t *j);
/* mark a service watcher's next settlement as expected (explicit stop): it is not delivered */
void jobs_service_stopping(jobs_t *j, const char *name);

/* rewrite the pipes of a shell command, also inside `{ }`, `if` and loops, to tap each into fifo `<dir>/<n>`; owned or NULL (no taps, or a
 * script whose stages cannot be told); producers/consumers receive the source of their stages, a compound command whole. Exposed for tests. */
char *pipe_tap_rewrite(const char *cmd, const char *dir, strvec_t *producers, strvec_t *consumers);

#endif
