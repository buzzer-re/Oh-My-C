/* leftover.h - processes a session's bash calls left running (port of omp exec/session-processes.ts and the natives'
 * process scans in crates/natives/src/ps.rs).
 *
 * Every bash tool run carries LEFTOVER_ENV=<session id>@<omc pid> (exported on the run's own line in the persistent
 * shell, in the environment of a shell spawned for the run); what the run starts inherits it across reparenting and
 * `setsid`, so the environment is the membership test (`cmd &`, `(cmd &)`, `nohup cmd &`). The pid decides ownership
 * (omp 18007eb507, 1218825a95): another live omc on the same session id never sees or reaps this one's processes,
 * while the orphans of an omc that is gone pass to the one resuming the session. A tagged session leader whose parent is
 * not this process detached itself (`setsid cmd`, a daemon; omp 7a970afb5b): it and the root above it are left alone. omc runs the system's bash, whose
 * forked subshells keep the environment the shell was started with: the session's persistent shells' descendants count
 * too (omp's `Shell.heldProcesses()`). Only roots are reported: a member whose parent is not one; its descendants
 * belong to it. A root is `nohup` when it ignores SIGHUP, else `&`.
 *
 * Linux reads /proc, macOS sysctl; elsewhere (Windows) there is no process environment to read, so nothing is found and
 * nothing is killed, as with omp. */
#ifndef OMC_LEFTOVER_H
#define OMC_LEFTOVER_H

#include "core/core.h"

/* environment variable naming the agent session whose bash tool call started a process */
#define LEFTOVER_ENV "OMP_BASH_SESSION"

/* one live process of the table */
typedef struct {
    int64_t pid, ppid, pgid;
    int64_t started; /* ptab clock (ptab_now_ms) */
    char *command;   /* argv joined by spaces; the command name when argv is unreadable (owned) */
    int64_t sid;      /* session id (0 where unknown) */
    bool ignores_hangup;
    bool tagged;      /* carries the scan's environment entry (an exact "K=V", or "K=<prefix>…" for a prefix scan) */
    char *env_value;  /* the tagged entry's value for a prefix scan (owned or NULL) */
} ptab_proc_t;

typedef VEC(ptab_proc_t) ptab_t;

/* the live (not zombie) processes, those whose environment holds `env_entry` ("K=V", NULL: none) marked tagged;
 * -1 when the table cannot be read on this platform */
int ptab_list(const char *env_entry, ptab_t *out);
/* the same with an entry starting "K=<prefix>" (listProcessesWithEnvPrefix): the value lands in env_value */
int ptab_list_prefix(const char *env_prefix, ptab_t *out);
/* ptab_list of the processes started at or after `since` (ptab clock) only: the others are skipped before their
 * environment, command line and signal mask are read (the scan after each bash command) */
int ptab_list_since(const char *env_entry, int64_t since, ptab_t *out);
/* `pid` runs (not a zombie) and, with `started` (ptab clock, 0 any), is the process that started then */
bool ptab_alive(int64_t pid, int64_t started);
/* whether ptab_spare named `pid` (an adopted service, a handed-off job) */
bool ptab_is_spared(int64_t pid);
void ptab_free(ptab_t *t);
/* now on the clock of ptab_proc_t.started (ms) */
int64_t ptab_now_ms(void);
/* the regular file `pid`'s stdout (else stderr) writes to (owned), NULL when neither is one */
char *ptab_output_file(int64_t pid);
/* SIGKILL (Windows: nothing) the families of `pids` (each pid and its descendants); with `spare_hangup_ignoring`,
 * members that ignore SIGHUP and everything under them survive. Returns the number signalled. */
size_t ptab_kill_family(const int64_t *pids, size_t n, bool spare_hangup_ignoring);
/* SIGKILL the members of process group `pgid` except those that ignore SIGHUP, the ones ptab_spare named, and what
 * descends from them (a shell torn down at session end: `nohup` jobs, adopted services and handed-off jobs are never
 * killed); false when the table cannot be read */
bool ptab_kill_group_sparing_nohup(int64_t pgid);
/* SIGKILL process `pgid` (a shell leading its group) and the members of its group that started at or after `since`
 * (its running command's; 0: none), never the ones ptab_spare named or what descends from them; false when the table
 * cannot be read */
bool ptab_kill_group_started_since(int64_t pgid, int64_t since);
/* keep `pid` (an adopted service, a job handed to another agent) out of shell teardowns and leftover lists
 * (process-wide) until as many ptab_unspare calls let it go */
void ptab_spare(int64_t pid);
void ptab_unspare(int64_t pid);
/* SIGTERM `pid` and its descendants (its process group is not signalled); the number signalled */
size_t ptab_term_tree(int64_t pid);

/* a leftover root */
typedef struct {
    int64_t pid;
    char *command;      /* owned */
    int64_t started_at; /* ptab clock */
    bool nohup;         /* ignores SIGHUP; else `&` */
} leftover_t;

typedef VEC(leftover_t) leftovers_t;

/* a shell process of omc's: its pid and, while it runs a command, when that began (ptab clock; 0 idle) */
typedef struct {
    int64_t pid;
    int64_t busy_since;
} leftover_shell_t;

/* Leftover roots of the processes tagged with `session_id` plus the descendants of `held` (the session's persistent
 * shells), minus omc's shells themselves (`shells`), what a busy shell's running command started, and the roots holding
 * one of `excluded` (service processes) or a ptab_spare'd pid in their tree. 0, or -1 when the process table is
 * unavailable. */
int leftover_list(const char *session_id, const int64_t *held, size_t nheld, const leftover_shell_t *shells, size_t nshells,
                  const int64_t *excluded, size_t nexcluded, leftovers_t *out);
void leftovers_free(leftovers_t *l);
/* SIGKILLs the leftovers' families, `nohup` ones included (killLeftoverProcesses at an interactive session's end).
 * Returns the number of processes signalled. */
size_t leftover_kill(const leftovers_t *l);

#endif
