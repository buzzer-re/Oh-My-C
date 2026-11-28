/* leftover.h - processes a session's bash calls left running (port of omp exec/session-processes.ts and the natives'
 * process scans in crates/natives/src/ps.rs).
 *
 * Every bash tool run carries LEFTOVER_ENV=<session id> (exported on the run's own line in the persistent shell,
 * in the environment of a shell spawned for the run); what the run starts inherits it across reparenting and `setsid`,
 * so the environment is the membership test (`cmd &`, `(cmd &)`, `nohup cmd &`). omc runs the system's bash, whose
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
    bool ignores_hangup;
    bool tagged; /* carries the scan's environment entry */
} ptab_proc_t;

typedef VEC(ptab_proc_t) ptab_t;

/* the live (not zombie) processes, those whose environment holds `env_entry` ("K=V", NULL: none) marked tagged;
 * -1 when the table cannot be read on this platform */
int ptab_list(const char *env_entry, ptab_t *out);
void ptab_free(ptab_t *t);
/* now on the clock of ptab_proc_t.started (ms) */
int64_t ptab_now_ms(void);
/* the regular file `pid`'s stdout (else stderr) writes to (owned), NULL when neither is one */
char *ptab_output_file(int64_t pid);
/* SIGKILL (Windows: nothing) the families of `pids` (each pid and its descendants); with `spare_hangup_ignoring`,
 * members that ignore SIGHUP and everything under them survive. Returns the number signalled. */
size_t ptab_kill_family(const int64_t *pids, size_t n, bool spare_hangup_ignoring);
/* SIGKILL the members of process group `pgid` except those that ignore SIGHUP, the ones ptab_spare named, and what
 * descends from them (a shell torn down at session end: `nohup` jobs and adopted services are never killed); false when
 * the table cannot be read */
bool ptab_kill_group_sparing_nohup(int64_t pgid);
/* keep `pid` (an adopted service) out of shell teardowns (process-wide) */
void ptab_spare(int64_t pid);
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
 * one of `excluded` (service processes) in their tree. 0, or -1 when the process table is unavailable. */
int leftover_list(const char *session_id, const int64_t *held, size_t nheld, const leftover_shell_t *shells, size_t nshells,
                  const int64_t *excluded, size_t nexcluded, leftovers_t *out);
void leftovers_free(leftovers_t *l);
/* SIGKILLs the families of the `&` leftovers; `nohup` ones and everything under them survive. Returns the number of
 * processes signalled. */
size_t leftover_kill(const leftovers_t *l);

#endif
