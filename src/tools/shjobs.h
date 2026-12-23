/* shjobs.h - shell background jobs (port of omp exec/shell-job-controller.ts on omc's real bash): what a bash command
 * leaves running when it returns (`cmd &`, `nohup cmd &`, `disown`, `(cmd &)`, `setsid cmd &`) becomes a job of its
 * own, with an id that `wait`, proc:// and the job list see, its exit status, its output and a targeted cancel.
 *
 * omp's embedded shell tracks these units itself; omc keeps the system's bash and finds them from the process side.
 * Every bash run exports SHJOB_ENV=<run tag> (the launch's), which what it starts inherits. Once the command returns,
 * the processes started during the run that carry the tag or are children of the session shell (a forked subshell keeps
 * the shell's start-up environment), and the run-started ancestors between those and the shell, form the run's
 * leftovers; each one whose parent is not among them is a job's root. A root that is the session shell's own child
 * reports its exit status through bash's `wait <pid>`; another one (an orphan: `(cmd &)`, a daemon) ends without one.
 * The jobs share the command's output pipe when they still hold it (its late output is theirs, stream 0); a root whose
 * output goes to a regular file has that file as its stream.
 *
 * Deadlines follow omp's: a finite call `timeout` keeps limiting the jobs it started (the call's deadline); an omitted
 * one limits only the foreground command, `0` none, both unless `tools.maxTimeout` caps them; in a strict scope (a
 * subagent with `task.pendingJobs: block`) an omitted timeout gives the default 300 s. Jobs without a finite deadline
 * are observe-only (they keep no run open), and those of an external host always are.
 *
 * Linux and macOS read the process table (leftover.h); Windows has none to read, so nothing is published there and
 * background processes behave as before. */
#ifndef OMC_SHJOBS_H
#define OMC_SHJOBS_H

#include "core/core.h"
#include "core/json.h"

#define SHJOB_ENV "OMC_BASH_RUN"

struct jobs;
struct artifact_store;
typedef struct shjobs_launch shjobs_launch_t;

/* a launch for one bash run. seconds: the call's `timeout` (< 0 omitted); timeout_ms the run's effective deadline (0
 * none); notify a validated `notify` regex (NULL none); strict: strictJobScope; artifacts: the session spills a settled
 * job's whole text output is saved to (its result then names `local://<id>.log`, and the row takes the consumed
 * grace; NULL: none, the row keeps its `proc://` streams for the full retention) */
shjobs_launch_t *shjobs_launch_new(const char *cwd, const char *intent, double seconds, int64_t timeout_ms, const char *notify,
                                   bool strict, struct artifact_store *artifacts);
void shjobs_launch_free(shjobs_launch_t *l);
/* the "K=V" entry the run's environment carries (borrowed) */
const char *shjobs_launch_env(const shjobs_launch_t *l);
/* the run starts now */
void shjobs_launch_begin(shjobs_launch_t *l);
/* the run returned: its leftovers become jobs of `j`. shell_pid: the session shell the run used (0: a temporary one);
 * late_fd: the command's output pipe a job still holds (-1 none; taken). Rows [{id, label, pid, deadlineAt?,
 * observeOnly, streams}] (owned, empty when none). */
json_t *shjobs_publish(struct jobs *j, shjobs_launch_t *l, int64_t shell_pid, int late_fd, const char *job_table);
/* bash-promoted.md over published rows (owned) */
char *shjobs_notice(const json_t *published, bool interactive);
/* validateShellJobTimeout: the refusal (owned) when a strict scope gets `timeout: 0` with no `tools.maxTimeout` cap */
char *shjobs_timeout_refusal(bool strict, double seconds, int64_t max_timeout_sec);
/* strictJobScope: a subagent that may not hand running jobs to its parent (`task.pendingJobs: block`) */
bool shjobs_strict_scope(int subagent_depth);

#endif
