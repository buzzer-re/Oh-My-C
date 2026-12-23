/* anthropic_keepalive.h - prompt-cache keepalive (beta `cache-keepalive-2026-09-03`) as Claude Code 2.1.336 runs it
 * (port of omp packages/ai/src/providers/anthropic-cache-keepalive.ts).
 *
 * An agent-loop OAuth request on the 1-hour cache advertises the beta (`providers.anthropic.cacheKeepalive`, on by
 * default).
 * When its response answers `anthropic-cache-keepalive: active`, `POST /v1/messages/cache_touch {request_id}` renews
 * the record and the prompt cache behind it every 30 s while the session saw activity (a request) within the hour; a
 * record lapses about five minutes after its last renewal, and the session's next request replaces it. A refused touch
 * (400/403) turns keepalive off for the process, three failures in a row for an hour. A session that switches or closes,
 * a main turn that stops qualifying (or the setting turned off) and a stream left unsettled for an hour without activity
 * stop the session's touches; an attempt settles its record however it ends. */
#ifndef OMC_AI_ANTHROPIC_KEEPALIVE_H
#define OMC_AI_ANTHROPIC_KEEPALIVE_H

#include "net/http.h"

#include <stdbool.h>
#include <stdint.h>

#define ANTHROPIC_CACHE_KEEPALIVE_HEADER "anthropic-cache-keepalive"

/* requests may advertise the keepalive beta (no recent refusal or failure streak) */
bool anthropic_keepalive_available(void);
/* user or agent activity for a session with a live sender; touches continue while it is recent */
void anthropic_keepalive_note_activity(const char *session_id);
/* start renewing `request_id`'s record for its session (replacing the previous one): POST `touch_url` with `headers`
 * (copied; the anthropic-beta set to Claude Code's cache_touch value) */
void anthropic_keepalive_arm(const char *session_id, const char *request_id, const char *touch_url, const http_headers_t *headers);
/* the response for `request_id` finished streaming: its record now lapses unless renewed */
void anthropic_keepalive_settle(const char *session_id, const char *request_id);
/* claudeCacheKeepaliveHeldUntil: when the session's live record for `request_id` lapses unless renewed again (five
 * minutes after its last renewal); 0 once a later request replaced it or its touches stopped */
int64_t anthropic_keepalive_held_until(const char *session_id, const char *request_id);
/* stop a session's touches (its record lapses on its own); with `request_id`, only while that record is the session's */
void anthropic_keepalive_stop(const char *session_id, const char *request_id);

#endif
