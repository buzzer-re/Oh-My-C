/* reqtrace.h - live diagnostics of a session's main-loop provider requests (port of omp session/request-trace.ts and
 * the phase/row logic of ui/transcript/messages/request-line.tsx).
 *
 * The agent loop's request hook begins a trace as each main-loop request goes out and points the request's observer
 * (ai_observer_t: response headers, every raw frame, the provider's own retries, the stall flag) at it. The trace ends
 * at the reply's message_end, where reqmon_finish records its retries and any long silence on the message. While
 * live, a trace can fail its attempt as a stream stall (reqtrace_restart) so the session's automatic retry resends it.
 *
 * Traces are written on the streaming thread and read on the UI thread: every accessor locks. Counters update per
 * frame; begin listeners hear each new request (called on the thread that sends it). */
#ifndef OMC_REQTRACE_H
#define OMC_REQTRACE_H

#include "ai/ai.h"
#include "core/core.h"
#include "core/json.h"

/* SILENCE_RECORD_MS: silence a settled reply keeps as `longestSilenceMs` */
#define REQTRACE_SILENCE_RECORD_MS 60000
/* DEFAULT_DELAY_MS: wait before showing the connection line when display.requestStatusDelaySeconds is unset */
#define REQTRACE_DEFAULT_DELAY_MS 60000
/* SILENT_MS: silence from which a request reads as silent rather than receiving (/debug request uses it too) */
#define REQTRACE_SILENT_MS 20000

/* a span's theme color (RequestRow span styles) */
typedef enum { RT_DIM, RT_MUTED, RT_WARNING, RT_ACCENT } rt_tone_t;
typedef struct {
    char *t;
    rt_tone_t s;
} rt_span_t;
typedef VEC(rt_span_t) rt_row_t;
typedef VEC(rt_row_t) rt_rows_t;
void rt_row_free(rt_row_t *r);
void rt_rows_free(rt_rows_t *r);
char *rt_row_text(const rt_row_t *r); /* the spans' text joined (owned) */

typedef struct reqtrace reqtrace_t;
reqtrace_t *reqtrace_ref(reqtrace_t *t);
void reqtrace_unref(reqtrace_t *t);
const ai_observer_t *reqtrace_observer(reqtrace_t *t); /* the hooks a request reports to (lives with the trace) */
bool reqtrace_ended(reqtrace_t *t);
/* Fail the current attempt as a stream stall; false once the reply ended or a restart is already pending */
bool reqtrace_restart(reqtrace_t *t);
/* RequestLine's view at `now` (epoch ms): false while the line is hidden (younger than `delay_ms`, ended, or the reply
 * shows `content` while its request has not stalled: retrying, restarting, or silent for `delay_ms`). `head` gets the
 * collapsed line after its spinner, `details` (may be NULL) the expanded rows. */
bool reqtrace_line(reqtrace_t *t, bool content, int64_t now, int64_t delay_ms, rt_row_t *head, rt_rows_t *details);
/* requestReportRows: every fact (phase, when it was sent, the details, the response headers) for /debug request */
void reqtrace_report_rows(reqtrace_t *t, int64_t now, rt_rows_t *out);

/* requestNote: the settled reply's note (provider retries, a slow first token, a long silence), NULL when nothing
 * abnormal (owned) */
char *reqtrace_note(const json_t *assistant);

/* RequestMonitor: a session's main-loop request in flight */
typedef struct reqmon reqmon_t;
typedef void (*reqmon_listener_fn)(void *ud, reqtrace_t *t);
reqmon_t *reqmon_new(void);
void reqmon_free(reqmon_t *m); /* dispose: releases the live request, drops the listeners */
/* begin: start tracing a request the main loop sends to `model` (ends a trace still open) and tell the listeners;
 * returns the trace (borrowed: the monitor holds it until the next begin) */
reqtrace_t *reqmon_begin(reqmon_t *m, const ai_model_t *model);
/* finish: end the live request at its reply's message_end and stamp `providerRetries` and a `longestSilenceMs` of at
 * least SILENCE_RECORD_MS on the message */
void reqmon_finish(reqmon_t *m, json_t *assistant);
void reqmon_release(reqmon_t *m);     /* the run ended: nothing is in flight */
reqtrace_t *reqmon_live(reqmon_t *m); /* the request in flight (new reference) or NULL */
reqtrace_t *reqmon_last(reqmon_t *m); /* the latest request, live or ended (new reference) or NULL */
void reqmon_subscribe(reqmon_t *m, reqmon_listener_fn fn, void *ud);
void reqmon_unsubscribe(reqmon_t *m, reqmon_listener_fn fn, void *ud);

#endif
