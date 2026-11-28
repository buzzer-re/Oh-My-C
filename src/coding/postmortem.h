/* postmortem.h - process teardown on termination signals (port of omp pi-utils postmortem.ts as omc's sessions use it:
 * every live AgentSession's exit recorder and fatal recovery hint, installProcessHandlers' SIGTERM / SIGHUP / SIGINT
 * exits). The TUI catches its signals itself (tui/term.c) and calls the record/hint parts from its exit path; the
 * headless modes (print, json, RPC, ACP) install postmortem_install's handlers. */
#ifndef OMC_POSTMORTEM_H
#define OMC_POSTMORTEM_H

#include "coding/app.h"

/* the live sessions, in creation order (app_create registers, app_free unregisters) */
void postmortem_register_app(app_t *a);
void postmortem_unregister_app(app_t *a);
void postmortem_set_spawner(app_t *child, app_t *spawner);
/* a top-level session's teardown starts: the subagents it spawned whose turn still runs are cut off by it (their exit
 * records a process exit, omp AgentLifecycleManager.dispose / the executor's shutdown abort) */
void postmortem_cut_off_children(app_t *a);
/* every live session records its exit with `reason` (the postmortem callback each AgentSession registers) */
void postmortem_record_all(const char *reason);
/* the postmortem Reason of a termination signal ("sigterm", "sighup", "sigint"), NULL for any other */
const char *postmortem_signal_reason(int sig);

/* registerFatalRecoveryHint: "<label>: omc --resume <id>" for each live session (Main, or a subagent's id), taken
 * before teardown and written after it for the sessions on disk by then (formatFatalRecoveryHints) */
typedef struct {
    strvec_t labels, ids, files;
} postmortem_hints_t;
void postmortem_hints_snapshot(postmortem_hints_t *h);
/* writeRecoveryHints: `<heading>\n[Recovery]\n  <label>: <command>\n...` to stderr, nothing without a hint */
void postmortem_hints_write(const postmortem_hints_t *h, const char *heading);
void postmortem_hints_free(postmortem_hints_t *h);
/* "\n[Stopped by SIGTERM]" / "\n[Stopped by SIGHUP]", NULL for a signal that prints no hints (SIGINT) */
const char *postmortem_signal_heading(int sig);

/* Headless modes: SIGTERM / SIGHUP / SIGINT run the cleanup on a watcher thread: every live session records its exit,
 * `teardown` (may be NULL) stops what the mode runs, and the process exits with 128 + the signal after the hints. With
 * `wait_main` the exit waits (up to omp's 10 s cleanup deadline) for the main thread to finish its teardown and call
 * postmortem_done; otherwise it follows right away. */
/* Installing again replaces the callback (NULL drops it before what it stops goes away; a callback under way finishes
 * first). */
typedef void (*postmortem_teardown_fn)(void *ud, int sig);
void postmortem_install(postmortem_teardown_fn teardown, void *ud, bool wait_main);
/* the signal being handled, 0 for none */
int postmortem_signal(void);
/* the main thread's teardown is over: with a signal handled, its hints are written and 128 + the signal returned
 * (blocks for good when the deadline already ended the process); otherwise `rc` */
int postmortem_done(int rc);

#endif
