/* leftovers.h - the leftover-process tracker of a session (port of omp session/leftover-processes.ts): processes the
 * session's bash calls left running that no shell job tracks (tools/leftover.h, tools/shjobs.h) get a reminder when the
 * main agent yields, and everything left is killed at session end, `nohup` included. Only an interactive host scans
 * (print, RPC and ACP runs leave them running). */
#ifndef OMC_LEFTOVERS_H
#define OMC_LEFTOVERS_H

#include "app.h"

/* Appends a developer reminder listing leftovers not reported before (main agent only); whether one was appended (the
 * caller continues the agent). */
bool leftovers_remind(app_t *a);
/* Session end (interactive hosts): stops the session's shell jobs, then SIGKILLs the leftovers' families, `nohup` ones
 * included. Runs before the session's jobs and shells go. */
void leftovers_reap(app_t *a);

#endif
