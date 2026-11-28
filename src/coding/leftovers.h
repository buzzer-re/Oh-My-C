/* leftovers.h - the leftover-process tracker of a session (port of omp session/leftover-processes.ts): processes the
 * session's bash calls left running (`cmd &`, `(cmd &)`, `nohup cmd &`, tools/leftover.h) get a reminder when the main
 * agent yields, and the `&` ones are killed at session end. Both gated on `bash.reapBackground` (forced off in RPC
 * mode). */
#ifndef OMC_LEFTOVERS_H
#define OMC_LEFTOVERS_H

#include "app.h"

/* Appends a developer reminder listing leftovers not reported before (main agent only); whether one was appended (the
 * caller continues the agent). */
bool leftovers_remind(app_t *a);
/* Session end: SIGKILLs the `&` leftovers' families; `nohup`'d ones survive. Runs before the session's jobs and shells
 * go, while a running job's processes still count as its own. */
void leftovers_reap(app_t *a);

#endif
