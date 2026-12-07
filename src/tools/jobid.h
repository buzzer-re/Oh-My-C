/* jobid.h - readable background job ids (omp async/job-id.ts): 1-to-2 token lowercase kebab slugs */
#ifndef OMC_JOBID_H
#define OMC_JOBID_H

#include "core/core.h"

/* deriveBashJobSlug: `cargo-build`, `bun-test`, `sleep`; `sh` for shell control constructs, `bash` when no command
 * survives (owned) */
char *job_slug_bash(const char *command);
/* deriveTextSlug: from a short title or label, stop words dropped (owned; "" when nothing remains) */
char *job_slug_text(const char *text);
/* sanitizeJobSlug: a caller's slug hint normalized to 1-2 tokens (owned) or NULL */
char *job_slug_sanitize(const char *slug);
/* deriveJobSlug: the default base slug for an auto-named job of `type` (owned) */
char *job_slug_for(const char *type, const char *label, const char *command);

#endif
