/* schedule.h - prompts scheduled with /schedule (port of omp session/scheduled-prompts.ts): sent as a normal user
 * turn once due, persisted with the session as `scheduled_prompts` custom entries (each a full snapshot; the newest
 * one in the session file wins, whatever branch it sits on). The TUI owns the timer (modes/interactive.c); this
 * module keeps the list, parses the command and formats the replies. */
#ifndef OMC_SCHEDULE_H
#define OMC_SCHEDULE_H

#include "coding/app.h"

#define SCHEDULED_PROMPTS_CUSTOM_TYPE "scheduled_prompts"
#define SCHEDULE_RESET_GRACE_MS 30000 /* sent this long after a rate-limit reset */
#define SCHEDULE_BUSY_RETRY_MS 2000   /* a due prompt waits this long while the session cannot take it */

typedef struct {
    int64_t id;
    char *text;
    int64_t due_at, created_at; /* epoch ms */
} sched_prompt_t;

typedef struct {
    VEC(sched_prompt_t) prompts; /* soonest first */
    int64_t next_id;
} sched_t;

void sched_free(sched_t *s);
/* readScheduledPrompts over the session's entries (malformed prompts dropped) */
void sched_load(sched_t *s, const app_t *a);
/* add: persists the snapshot (the session is written to disk so a quit keeps it); returns the new prompt (borrowed) */
const sched_prompt_t *sched_add(sched_t *s, app_t *a, const char *text, int64_t due_at);
bool sched_cancel(sched_t *s, app_t *a, int64_t id);
size_t sched_cancel_all(sched_t *s, app_t *a);
/* drop the soonest prompt once delivered (persisted) */
void sched_pop(sched_t *s, app_t *a);

/* parseScheduleCommand: kind 0 list, 1 cancel (*rest = target), 2 add (*when, *rest = prompt); owned strings */
int sched_parse(const char *args, char **when, char **rest);
/* resolveScheduleWhen: 0 with *due_at, or -1 with *err (owned). `reset_at_ms` (<= 0 unknown) serves reset/limit */
int sched_resolve_when(const char *when, int64_t now, int64_t reset_at_ms, int64_t *due_at, char **err);
/* the /schedule replies (owned) */
char *sched_format_list(const sched_t *s, int64_t now);
char *sched_format_confirmation(const sched_prompt_t *p, int64_t now);
/* formatScheduledStatus: the countdown row (`scheduled 14:05 (in 2h)`, `3 scheduled · next …`), NULL when none (owned) */
char *sched_format_status(const sched_t *s, int64_t now);
/* scheduledStatusRefreshMs: the delay until the row reads differently, -1 when it never will */
int64_t sched_status_refresh_ms(const sched_t *s, int64_t now);
char *sched_cancel_reply(sched_t *s, app_t *a, const char *target);

#endif
