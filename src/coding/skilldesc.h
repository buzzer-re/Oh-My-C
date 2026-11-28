/* skilldesc.h - compressed skill descriptions for the system prompt (port of omp
 * extensibility/skill-descriptions.ts). A session renders each skill's cached routing hint, or a
 * bounded preview while a background request (smol role, then default, then tiny; never forced onto
 * the foreground model) compresses it for later sessions. The session snapshot never changes, so the
 * system prompt stays byte-stable. Cache: <agent_dir>/skill-descriptions.json. */
#ifndef OMC_SKILLDESC_H
#define OMC_SKILLDESC_H

#include "core/core.h"

typedef struct skilldesc skilldesc_t;

/* compression stays held until skilldesc_start_compression: a request sent before the session tree's cost gate exists
 * would go out ungated, and the TUI keeps it off the path to its first frame */
skilldesc_t *skilldesc_new(void);
/* the session's active provider for offline mode (models.offline keeps compressions on it); process-wide, set by the
 * main session */
void skilldesc_set_session_provider(const char *(*fn)(void *ud), void *ud);
void skilldesc_clear_session_provider(void *ud); /* only when `ud` is the registered one */
void skilldesc_start_compression(skilldesc_t *c);
void skilldesc_free(skilldesc_t *c); /* waits briefly for in-flight compressions */
/* sysprompt_opts_t.skill_desc callback: owned hint (snapshot) */
char *skilldesc_render(void *catalog, const char *name, const char *description);
/* deterministic bounded preview (exported for tests) */
char *skilldesc_preview(const char *description);
char *skilldesc_valid(const char *text); /* NULL when the compression is unusable */

#endif
