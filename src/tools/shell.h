/* shell.h - persistent bash session: state (env, functions, aliases) survives across tool calls, while everything else
 * stays scoped to one command. Each command is a sourced file with its own output pipe: `exec >file` ends with it, an `EXIT`
 * trap fires once at its end, and a background job's late output reaches nothing (the job keeps running; a thread reads and
 * drops what it writes). A syntax error fails that command alone. */
#ifndef OMC_SHELL_H
#define OMC_SHELL_H

#include "core/proc.h"
#include "leftover.h"

typedef struct shell shell_t;

shell_t *shell_new(void);
void shell_free(shell_t *s);
/* Run `cmd` in the persistent shell with cwd; same result contract as proc_run (merged output). */
int shell_run(shell_t *s, const char *cmd, const char *cwd, const proc_opts_t *o, proc_result_t *res);
/* Drop bash job-status notices (`<sh>: line N: PID Killed  cmd`) from complete lines of a `bash -c` output. */
void shell_strip_job_notices(char *buf, size_t *len);
/* a command in a temporary session (`pty`: proc_shell under a pty, with those notices dropped from the streamed and the
 * collected output) */
int shell_exec_once(const char *cmd, const proc_opts_t *o, proc_result_t *res);
/* a command in a copy of `parent`, which another command holds: a temporary session seeded with the state that command
 * started from (variables, functions, aliases, options); what it sets stays in the copy. Without a published state (or
 * under a pty) it is shell_exec_once. */
int shell_exec_fork(shell_t *parent, const char *cmd, const proc_opts_t *o, proc_result_t *res);
/* like shell_run, but returns -2 at once when another command holds the shell */
int shell_run_try(shell_t *s, const char *cmd, const char *cwd, const proc_opts_t *o, proc_result_t *res);

/* the pid of the session shell's bash process (0 when none runs) */
int64_t shell_pid(shell_t *s);
/* omc's live shell processes, each with when its running command began (ptab clock, 0 idle); owned array, count in *n */
leftover_shell_t *shell_live_list(size_t *n);
/* a process exit that skips the teardown (postmortem's RPC / ACP signal exit): every live session shell goes like
 * shell_free sends it (its process group, `nohup` jobs spared) */
void shell_kill_all(void);
/* ToolSession.backgroundLifecycle, process-wide: interactive (the TUI) stops the session's unregistered shell children at
 * session end, `nohup` and `disown` ones included, and its shell teardown kills the `&` jobs left in the shell's process
 * group; an external host (print, JSON, RPC, ACP; the default) leaves them running past its exit, and a teardown kills
 * the shell and what its running command started only (omp c1bd7059c0). */
void tools_set_interactive_lifecycle(bool interactive);
bool tools_interactive_lifecycle(void);
/* ToolSession.timedPromotion: a foreground bash command still running after the foreground window becomes a job (on by
 * default; off in print mode without print wake, where its result would never arrive) */
void tools_set_timed_promotion(bool on);
bool tools_timed_promotion(void);
/* waitShellJobs: an external print host that asked to wait (`-p --wait-async`): a shell job a command leaves running
 * with a finite deadline (or strict scope) holds its run, as in an interactive session (omp 03a15bf967, 1867f70e9f) */
void tools_set_wait_shell_jobs(bool on);
bool tools_wait_shell_jobs(void);
/* exit status of `pid`, an ended background child of the live session shell whose bash process is `shell_pid` (bash's
 * `wait <pid>`): 0-255; -1 while another command holds that shell (ask again later); -2 when it does not know the pid
 * (not its child, or reaped by a command's own `wait`); -3 when that shell is gone (closed with its session) */
int shell_child_status(int64_t shell_pid, int64_t pid);
/* hand `fd` (a command's output pipe a background job still holds) to the shared reader that drops what it writes */
void shell_drain_fd(int fd);

#endif
