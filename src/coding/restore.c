/* restore.c - exit diagnostics (omp session/exit-diagnostics.ts) and interrupted-turn recovery for `omc --restore`.
 * Writing: AgentSession #recordToolExecutionStart (a `tool_execution_start` custom entry before each tool runs) and
 * #recordSessionExit (a `session_exit` custom entry when the session ends: a normal teardown, a turn the shutdown cut
 * off, SIGTERM / SIGHUP / SIGINT; postmortem.c drives the signal side). Reading: findTailIndex / findUnfinishedTurn /
 * hasRestorableTurn / collectPendingToolCalls / createInterruptedToolResults / createInterruptedTurnAbortMessage /
 * restoreTerminatedBashJobs, read with assumeExit as AgentSession.restoreInterruptedTurn does. The branch's entries are
 * read like upstream reads them, so a session another omp or omc process wrote (eval runtime snapshots, its exit
 * records) restores alike. Subagent revival (task/restore.ts restoreSubagents) is not ported; a fatal signal (omp's
 * uncaught exception, kind `fatal`) records nothing: the crash handler cannot build and append an entry
 * async-signal-safely, so such a session reads like one a SIGKILL ended. */
#include "coding/restore.h"

#include "coding/agents.h"
#include "session/trace.h"
#include "tools/jobs.h"
#include "tools/jobtext.h"

#include <ctype.h>
#include <math.h>

static bool is_type(const json_t *e, const char *t) { return str_eq(json_get_str(e, "type"), t); }
static const json_t *msg_of(const json_t *e) { return is_type(e, "message") ? json_get_obj(e, "message") : NULL; }
static bool has_role(const json_t *m, const char *r) { return str_eq(json_get_str(m, "role"), r); }

#define EVAL_STATE_CONTEXT_TYPE "eval-state-context"

/* isEvalStateContext: an eval runtime snapshot, context for the next request rather than part of a turn */
static bool is_eval_state(const json_t *m) { return has_role(m, "custom") && str_eq(json_get_str(m, "customType"), EVAL_STATE_CONTEXT_TYPE); }

/* isEvalSnapshotEntry: a persisted snapshot in either entry form */
static bool is_eval_snapshot_entry(const json_t *e) {
    if (is_type(e, "message")) return is_eval_state(msg_of(e));
    return is_type(e, "custom_message") && str_eq(json_get_str(e, "customType"), EVAL_STATE_CONTEXT_TYPE);
}

/* isPendingToolCallDiagnostic */
static bool pending_diag_ok(const json_t *v) {
    if (!json_is_obj(v) || !json_is_str(json_get(v, "toolName"))) return false;
    const json_t *x;
    if ((x = json_get(v, "toolCallId")) && !json_is_str(x)) return false;
    if ((x = json_get(v, "intent")) && !json_is_str(x)) return false;
    if ((x = json_get(v, "assistantTimestamp")) && !json_is_num(x)) return false;
    if ((x = json_get(v, "startedAt")) && !json_is_str(x)) return false;
    return true;
}

typedef struct {
    const char *kind;      /* normal | signal | fatal | process_exit */
    const char *recorded;  /* recordedAt (ISO) */
    bool pending;          /* pendingToolCalls is a valid, non-empty list */
} session_exit_t;

/* readSessionExit: a `session_exit` custom entry's record */
static bool read_exit(const json_t *e, session_exit_t *out) {
    if (!is_type(e, "custom") || !str_eq(json_get_str(e, "customType"), "session_exit")) return false;
    const json_t *d = json_get_obj(e, "data");
    const char *kind = json_get_str(d, "kind");
    if (!json_get_str(d, "reason") || !json_get_str(d, "recordedAt") ||
        !(str_eq(kind, "normal") || str_eq(kind, "signal") || str_eq(kind, "fatal") || str_eq(kind, "process_exit")))
        return false;
    out->kind = kind;
    out->recorded = json_get_str(d, "recordedAt");
    const json_t *p = json_get(d, "pendingToolCalls"), *x;
    bool ok = json_is_arr(p);
    json_arr_foreach((json_t *)p, i, x) ok = ok && pending_diag_ok(x);
    out->pending = ok && json_len(p) > 0;
    return true;
}

/* isToolCallContent */
static bool is_tool_call(const json_t *b) {
    return str_eq(json_get_str(b, "type"), "toolCall") && (json_is_str(json_get(b, "name")) || json_is_str(json_get(b, "id")));
}

static bool has_tool_calls(const json_t *msg) {
    json_t *b;
    json_arr_foreach(json_get(msg, "content"), i, b) if (is_tool_call(b)) return true;
    return false;
}

/* isInterruptedTurnAbort */
static bool is_interrupted_abort(const json_t *m) {
    return has_role(m, "assistant") && str_eq(json_get_str(m, "stopReason"), "aborted") &&
           str_eq(json_get_str(m, "errorMessage"), INTERRUPTED_TURN_ERROR);
}

/* findTailIndex: the branch's last `message` entry, or -1. An eval snapshot that follows a finished answer (an assistant
 * `stop`) with nothing after it that could start a turn is not the tail: an idle context rebuild persists one after a
 * finished turn without starting another (omp 97c79a0673). Any other snapshot stays the tail, and so does one with a
 * custom message prompt (sent to the model, not display-only) before or after it (omp 2da0223c61). */
static ssize_t find_tail(json_t *const *ents, size_t n) {
    ssize_t snapshot = -1;
    bool custom_prompt = false;
    for (size_t i = n; i-- > 0;) {
        const json_t *e = ents[i];
        if (is_type(e, "reset_boundary")) break; /* /clear starts a new transcript (omp 63a8a6c4d5) */
        if (is_type(e, "custom_message")) {
            if (!str_eq(json_get_str(e, "customType"), EVAL_STATE_CONTEXT_TYPE) && !json_get_bool(e, "excludeFromContext", false))
                custom_prompt = true;
            continue;
        }
        const json_t *m = msg_of(e);
        if (!m) continue;
        /* a command the user ran (`!`, `$`) neither starts nor ends a turn: a turn finished before it stays finished
         * (omp be816475a0) */
        if (has_role(m, "bashExecution") || has_role(m, "pythonExecution")) continue;
        if (is_eval_state(m)) {
            if (snapshot < 0) snapshot = (ssize_t)i;
            continue;
        }
        bool finished = has_role(m, "assistant") && str_eq(json_get_str(m, "stopReason"), "stop");
        return snapshot >= 0 && (custom_prompt || !finished) ? snapshot : (ssize_t)i;
    }
    return snapshot;
}

typedef struct {
    const json_t *tail, *prev_assistant;
    char *recorded; /* owned ISO time of the (assumed) exit */
} unfinished_t;

/* findUnfinishedTurn (assume_exit: the branch's writer is gone even without an exit recorded after the tail, as
 * `--restore` reads it): a non-terminal tail (a prompt or tool results the model never answered, tool calls
 * without results) whose writer is gone; a recorded normal exit with nothing pending, a terminal assistant tail and tool
 * results that close an aborted or failed turn leave nothing unfinished */
static bool find_unfinished(json_t *const *ents, size_t n, bool assume_exit, unfinished_t *out) {
    memset(out, 0, sizeof *out);
    ssize_t exit_at = -1;
    session_exit_t ex = {0};
    for (size_t i = n; i-- > 0;) {
        if (is_type(ents[i], "reset_boundary")) break;
        if (read_exit(ents[i], &ex)) {
            exit_at = (ssize_t)i;
            break;
        }
    }
    ssize_t tail_at = find_tail(ents, n);
    const json_t *tail = tail_at >= 0 ? msg_of(ents[tail_at]) : NULL;
    if (!tail) return false;
    bool assumed = exit_at < 0 || tail_at > exit_at;
    if (assumed && !assume_exit) return false;
    if (!assumed && str_eq(ex.kind, "normal") && !ex.pending) return false;
    if (has_role(tail, "assistant") && !has_tool_calls(tail)) return false;
    const json_t *prev = NULL;
    for (ssize_t i = tail_at; i >= 0 && !prev; i--) {
        if (is_type(ents[i], "reset_boundary")) break;
        const json_t *m = msg_of(ents[i]);
        if (has_role(m, "assistant")) prev = m;
    }
    const char *pstop = json_get_str(prev, "stopReason");
    if (has_role(tail, "toolResult") && (str_eq(pstop, "error") || str_eq(pstop, "aborted"))) return false;
    out->tail = tail;
    out->prev_assistant = prev;
    out->recorded = assumed ? NULL : xstrdup(ex.recorded);
    return true;
}

static bool has_restorable(json_t *const *ents, size_t n);

/* isFalseAbortAfterSnapshot: an interrupted-turn abort written by exit recovery (no completedAt, which every live
 * assistant message gets) of a release that read a trailing idle eval snapshot as an unfinished tail */
static bool false_abort_after_snapshot(json_t *const *ents, size_t abort_at) {
    const json_t *abort = msg_of(ents[abort_at]);
    if (!abort || !has_role(abort, "assistant") || json_get(abort, "completedAt")) return false;
    for (size_t i = abort_at; i-- > 0;) {
        const json_t *e = ents[i];
        if (is_type(e, "reset_boundary")) break;
        if (!is_type(e, "message") && !is_type(e, "custom_message")) continue;
        if (!is_eval_snapshot_entry(e)) return false;
        return !has_restorable(ents, i + 1);
    }
    return false;
}

/* hasRestorableTurn: a turn the last process left unfinished, or one exit recovery already closed that nothing followed
 * (not even a normal exit), unless that abort only closed an idle eval snapshot */
static bool has_restorable(json_t *const *ents, size_t n) {
    ssize_t tail_at = find_tail(ents, n);
    if (tail_at < 0) return false;
    session_exit_t ex;
    for (size_t i = n; i-- > 0 && (ssize_t)i > tail_at;)
        if (read_exit(ents[i], &ex) && str_eq(ex.kind, "normal")) return false;
    const json_t *tail = tail_at >= 0 ? msg_of(ents[tail_at]) : NULL;
    if (tail && is_interrupted_abort(tail)) return !false_abort_after_snapshot(ents, (size_t)tail_at);
    unfinished_t u;
    bool r = find_unfinished(ents, n, true, &u);
    free(u.recorded);
    return r;
}

/* ---------- pending tool calls (collectPendingToolCalls) ---------- */

/* String.length: UTF-16 code units */
static size_t utf16_units(const char *s) {
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if ((*p & 0xC0) != 0x80) n += (*p >= 0xF0) ? 2 : 1;
    return n;
}

/* truncateSummaryField: past 200 UTF-16 units, the first 200 and `…` (a pair the cut would split stays out whole) */
static char *truncate_summary_field(const char *v) {
    if (utf16_units(v) <= 200) return xstrdup(v);
    size_t units = 0;
    const char *p = v;
    while (*p) {
        uint32_t cp;
        int len = utf8_decode(p, strlen(p), &cp);
        size_t w = cp > 0xFFFF ? 2 : 1;
        if (units + w > 200) break;
        units += w;
        p += len;
    }
    return xasprintf("%.*s\xe2\x80\xa6", (int)(p - v), v);
}

json_t *restore_summarize_args(const json_t *args) {
    if (!json_is_obj(args)) return NULL;
    const char *cmd = json_get_str(args, "command"), *path = json_get_str(args, "path");
    if (!(cmd && *cmd) && !(path && *path)) return NULL;
    json_t *o = json_obj();
    if (cmd && *cmd) json_set(o, "command", json_str_own(truncate_summary_field(cmd)));
    if (path && *path) json_set(o, "path", json_str_own(truncate_summary_field(path)));
    return o;
}

/* readToolExecutionStart: {toolCallId, toolName, startedAt (else the entry's timestamp), args? (projected), intent?} */
static json_t *read_tool_start(const json_t *e) {
    if (!is_type(e, "custom") || !str_eq(json_get_str(e, "customType"), "tool_execution_start")) return NULL;
    const json_t *d = json_get(e, "data");
    if (!json_is_obj(d) || !json_get_str(d, "toolCallId") || !json_get_str(d, "toolName")) return NULL;
    json_t *m = json_obj();
    json_set_str(m, "toolCallId", json_get_str(d, "toolCallId"));
    json_set_str(m, "toolName", json_get_str(d, "toolName"));
    const json_t *st = json_is_str(json_get(d, "startedAt")) ? json_get(d, "startedAt") : json_get(e, "timestamp");
    if (st) json_set(m, "startedAt", json_clone(st));
    if (json_get(d, "args")) { /* legacy sessions persisted full argument objects */
        json_t *a = restore_summarize_args(json_get(d, "args"));
        if (a) json_set(m, "args", a);
    }
    if (json_get_str(d, "intent")) json_set_str(m, "intent", json_get_str(d, "intent"));
    return m;
}

/* appendAssistantToolCalls: an assistant message replaces the pending set with its own calls */
static void pending_assistant(json_t **pending, const json_t *msg) {
    json_t *next = json_obj();
    const json_t *b;
    json_arr_foreach(json_get_arr(msg, "content"), k, b) {
        if (!is_tool_call(b)) continue;
        const char *name = json_get_str(b, "name") ? json_get_str(b, "name") : "unknown", *id = json_get_str(b, "id");
        char *ts = json_is_num(json_get(msg, "timestamp")) ? json_dump_js(json_get(msg, "timestamp")) : xstrdup("unknown");
        char *key = id ? xstrdup(id) : xasprintf("assistant:%s:%zu:%s", ts, k, name);
        free(ts);
        json_t *rec = json_obj();
        json_set_str(rec, "toolName", name);
        if (json_is_num(json_get(msg, "timestamp"))) json_set(rec, "assistantTimestamp", json_clone(json_get(msg, "timestamp")));
        if (id && *id) json_set_str(rec, "toolCallId", id);
        if (json_get(b, "arguments")) json_set(rec, "args", json_clone(json_get(b, "arguments")));
        json_set(next, key, rec); /* Map#set: a key set again keeps its place */
        free(key);
    }
    json_free(*pending);
    *pending = next;
}

/* applyToolExecutionStart */
static void pending_marker(json_t *pending, json_t *marker) {
    const char *id = json_get_str(marker, "toolCallId");
    json_t *existing = json_get(pending, id);
    if (existing) {
        if (json_get(marker, "startedAt")) json_set(existing, "startedAt", json_clone(json_get(marker, "startedAt")));
        if ((!json_get(existing, "args") || json_is_null(json_get(existing, "args"))) && json_get(marker, "args")) json_set(existing, "args", json_clone(json_get(marker, "args")));
        if (json_get_str(marker, "intent") && *json_get_str(marker, "intent")) json_set_str(existing, "intent", json_get_str(marker, "intent"));
        json_free(marker);
        return;
    }
    json_t *rec = json_obj();
    json_set_str(rec, "toolCallId", id);
    json_set_str(rec, "toolName", json_get_str(marker, "toolName"));
    if (json_get(marker, "args")) json_set(rec, "args", json_clone(json_get(marker, "args")));
    if (json_get(marker, "startedAt")) json_set(rec, "startedAt", json_clone(json_get(marker, "startedAt")));
    if (json_get_str(marker, "intent") && *json_get_str(marker, "intent")) json_set_str(rec, "intent", json_get_str(marker, "intent"));
    json_set(pending, id, rec);
    json_free(marker);
}

json_t *restore_pending_tool_calls(json_t *const *ents, size_t n) {
    json_t *pending = json_obj();
    size_t start = 0; /* after the last /clear boundary */
    for (size_t i = n; i-- > 0;)
        if (is_type(ents[i], "reset_boundary")) {
            start = i + 1;
            break;
        }
    for (size_t i = start; i < n; i++) {
        const json_t *m = msg_of(ents[i]);
        if (m) {
            if (has_role(m, "toolResult")) { /* applyMessageEntry */
                const char *id = json_get_str(m, "toolCallId");
                if (id) json_del(pending, id);
            } else if (has_role(m, "assistant")) {
                pending_assistant(&pending, m);
            }
            continue;
        }
        json_t *marker = read_tool_start(ents[i]);
        if (marker) pending_marker(pending, marker);
    }
    json_t *out = json_arr();
    const char *k;
    json_t *v;
    json_obj_foreach(pending, i, k, v) json_push(out, json_clone(v));
    json_free(pending);
    return out;
}

/* createInterruptedToolResults (process-exit): the latest assistant's calls still pending at the branch's end, when the
 * last message is that assistant or one of its tool results */
static json_t *interrupted_tool_results(json_t *const *ents, size_t n) {
    json_t *out = json_arr();
    const json_t *tail = NULL, *assistant = NULL;
    for (size_t i = n; i-- > 0 && !assistant;) {
        if (is_type(ents[i], "reset_boundary")) break;
        const json_t *m = msg_of(ents[i]);
        if (!m) continue;
        if (!tail) tail = m;
        if (has_role(m, "assistant")) assistant = m;
    }
    if (!assistant || (!has_role(tail, "assistant") && !has_role(tail, "toolResult"))) return out;
    strvec_t pending = {0};
    json_t *calls = restore_pending_tool_calls(ents, n), *c;
    json_arr_foreach(calls, i, c) if (json_get_str(c, "toolCallId")) strvec_push(&pending, json_get_str(c, "toolCallId"));
    json_free(calls);
    json_t *b;
    json_arr_foreach(json_get(assistant, "content"), i, b) {
        if (!str_eq(json_get_str(b, "type"), "toolCall") || !json_get_str(b, "id") || !strvec_contains(&pending, json_get_str(b, "id")))
            continue;
        json_t *r = json_obj();
        json_set_str(r, "role", "toolResult");
        json_set_str(r, "toolCallId", json_get_str(b, "id"));
        json_set_str(r, "toolName", json_get_str(b, "name") ? json_get_str(b, "name") : "");
        json_t *content = json_arr();
        json_push(content, text_block("Previous OMC process exited before this tool returned; its outcome is unknown."));
        json_set(r, "content", content);
        json_set_bool(r, "isError", true);
        json_set_num(r, "timestamp", (double)now_ms());
        json_push(out, r);
    }
    strvec_free(&pending);
    return out;
}

/* ---------- writing: #recordToolExecutionStart / #recordSessionExit ---------- */

void app_record_tool_start(app_t *a, const char *tool_call_id, const char *tool_name, const json_t *args, const char *intent) {
    if (!a || !a->session || !tool_call_id || !tool_name) return;
    json_t *d = json_obj();
    json_set_str(d, "toolCallId", tool_call_id);
    json_set_str(d, "toolName", tool_name);
    json_set(d, "startedAt", json_str_own(iso8601_now()));
    /* the assistant message already persists the full arguments: only the command/path projection */
    json_t *sum = restore_summarize_args(args);
    if (sum) json_set(d, "args", sum);
    if (intent && *intent) json_set_str(d, "intent", intent);
    session_append_custom(a->session, "tool_execution_start", d);
}

/* isOwnedElsewhere: another running process holds the session's lease and this one never wrote it */
static bool owned_elsewhere(const session_t *s) {
    return s->persist && s->lease_fd <= 0 && session_lease_held(session_id(s));
}

void app_record_session_exit(app_t *a, const char *reason) {
    if (!a) return;
    pthread_mutex_lock(&a->mu);
    bool done = a->exit_recorded;
    a->exit_recorded = true;
    pthread_mutex_unlock(&a->mu);
    session_t *s = a->session;
    if (done || !reason || !s) return;
    session_lock(s);
    json_t *path = session_current_path(s);
    size_t n = json_len(path);
    json_t **ents = n ? xcalloc(n, sizeof *ents) : NULL;
    for (size_t i = 0; i < n; i++) ents[i] = json_at(path, i);
    json_t *pending = restore_pending_tool_calls(ents, n);
    free(ents);
    json_free(path);
    bool has_assistant = false;
    const json_t *e;
    json_arr_foreach(s->entries, i, e) if (has_role(msg_of(e), "assistant")) has_assistant = true;
    if ((json_len(pending) || has_assistant) && !owned_elsewhere(s)) {
        const char *kind = str_eq(reason, "dispose") || str_eq(reason, "manual") ? "normal"
                           : str_eq(reason, "uncaught_exception") || str_eq(reason, "unhandled_rejection") ? "fatal"
                           : str_eq(reason, "exit") ? "process_exit"
                                                     : "signal";
        json_t *d = json_obj();
        json_set_str(d, "reason", reason);
        json_set_str(d, "kind", kind);
        json_set(d, "recordedAt", json_str_own(iso8601_now()));
        size_t npending = json_len(pending);
        if (npending) {
            json_set(d, "pendingToolCalls", pending);
            pending = NULL;
        }
        session_append_custom(s, "session_exit", d);
        /* only pending tool calls or an abnormal teardown are noteworthy */
        log_msg(npending || !str_eq(kind, "normal") ? LOG_WARN : LOG_DEBUG, "Session exit recorded: %s (%s), %zu pending tool call(s)",
                reason, kind, npending);
    }
    json_free(pending);
    session_unlock(s);
}

/* createInterruptedTurnAbortMessage */
static json_t *interrupted_abort(const unfinished_t *u, const ai_model_t *fallback) {
    const json_t *prev = u->prev_assistant;
    if (!prev && !fallback) return NULL;
    json_t *abort = json_obj();
    json_set_str(abort, "role", "assistant");
    json_set(abort, "content", json_arr());
    json_set_str(abort, "api", prev ? json_get_str(prev, "api") : fallback->api);
    json_set_str(abort, "provider", prev ? json_get_str(prev, "provider") : fallback->provider);
    json_set_str(abort, "model", prev ? json_get_str(prev, "model") : fallback->id);
    json_t *usage = json_obj(), *cost = json_obj();
    static const char *const U[] = {"input", "output", "cacheRead", "cacheWrite", "totalTokens"};
    for (size_t i = 0; i < ARRAY_LEN(U); i++) json_set_num(usage, U[i], 0);
    static const char *const C[] = {"input", "output", "cacheRead", "cacheWrite", "total"};
    for (size_t i = 0; i < ARRAY_LEN(C); i++) json_set_num(cost, C[i], 0);
    json_set(usage, "cost", cost);
    json_set(abort, "usage", usage);
    json_set_str(abort, "stopReason", "aborted");
    json_set_str(abort, "errorMessage", INTERRUPTED_TURN_ERROR);
    double at = 0; /* Date.parse(recordedAt), now when not finite */
    bool parsed = u->recorded && trace_parse_iso_ms(u->recorded, &at) && isfinite(at);
    json_set_num(abort, "timestamp", parsed ? at : (double)now_ms());
    return abort;
}

bool restore_branch_restorable(const json_t *entries) {
    size_t n = json_len(entries);
    json_t **ents = n ? xcalloc(n, sizeof *ents) : NULL;
    for (size_t i = 0; i < n; i++) ents[i] = json_at(entries, i);
    bool r = has_restorable(ents, n);
    free(ents);
    return r;
}

bool restore_last_batch_started(const json_t *branch) {
    /* lastToolBatch: the branch's last assistant with tool calls since its last user prompt */
    size_t n = json_len(branch), at = n;
    for (size_t i = n; i > 0 && at == n; i--) {
        if (is_type(json_at(branch, i - 1), "reset_boundary")) return false;
        const json_t *m = msg_of(json_at(branch, i - 1));
        if (!m) continue;
        if (has_role(m, "user")) return false;
        if (has_role(m, "assistant") && has_tool_calls(m)) at = i - 1;
    }
    if (at == n) return false;
    const json_t *calls = json_get_arr(msg_of(json_at(branch, at)), "content");
    for (size_t i = at + 1; i < n; i++) {
        json_t *mk = read_tool_start(json_at(branch, i));
        if (!mk) continue;
        bool hit = false;
        const json_t *b;
        json_arr_foreach(calls, k, b) if (is_tool_call(b) && str_eq(json_get_str(b, "id"), json_get_str(mk, "toolCallId"))) hit = true;
        json_free(mk);
        if (hit) return true;
    }
    return false;
}

bool app_restore_interrupted_turn(app_t *a, json_t **branch) {
    if (branch) *branch = NULL;
    if (agent_is_running(a->agent) || !a->session) return false;
    json_t *path = session_current_path(a->session);
    size_t n = json_len(path);
    json_t **ents = n ? xcalloc(n, sizeof *ents) : NULL;
    for (size_t i = 0; i < n; i++) ents[i] = json_at(path, i);
    bool ok = has_restorable(ents, n) && a->model;
    unfinished_t u;
    if (ok && find_unfinished(ents, n, true, &u)) {
        json_t *abort = interrupted_abort(&u, a->model);
        if (abort) {
            json_t *add = interrupted_tool_results(ents, n), *m;
            json_push(add, abort);
            json_arr_foreach(add, i, m) {
                session_append_message(a->session, m);
                agent_append_message(a->agent, json_clone(m));
            }
            json_free(add);
        }
        free(u.recorded);
    }
    free(ents);
    if (ok && branch) *branch = path;
    else json_free(path);
    return ok;
}

/* sdk.ts createAgentSession: a recorded process exit after a non-terminal tail is durable evidence the old process can
 * no longer finish that turn: the partial transcript stays, closed by "outcome unknown" results and the interrupted-turn
 * abort (the previous assistant's model, else the session's) before the context is rebuilt. Idempotent once the abort
 * exists. */
void app_recover_exited_turn(app_t *a) {
    if (!a || !a->session) return;
    json_t *path = session_current_path(a->session);
    size_t n = json_len(path);
    json_t **ents = n ? xcalloc(n, sizeof *ents) : NULL;
    for (size_t i = 0; i < n; i++) ents[i] = json_at(path, i);
    unfinished_t u;
    if (find_unfinished(ents, n, false, &u)) {
        json_t *abort = interrupted_abort(&u, a->model);
        if (abort) {
            json_t *add = interrupted_tool_results(ents, n), *m;
            json_push(add, abort);
            json_arr_foreach(add, i, m) session_append_message(a->session, m);
            json_free(add);
        }
        free(u.recorded);
    }
    free(ents);
    json_free(path);
}

/* appendArgumentSummary: the command, else the path */
static void append_argument_summary(sb_t *b, const json_t *args) {
    if (!json_is_obj(args)) return;
    const char *cmd = json_get_str(args, "command"), *path = json_get_str(args, "path");
    if (cmd && *cmd) sb_appendf(b, " command `%s`", cmd);
    else if (path && *path) sb_appendf(b, " path `%s`", path);
}

char *restore_describe_pending(json_t *const *ents, size_t n) {
    json_t *pending = restore_pending_tool_calls(ents, n), *c;
    size_t count = json_len(pending);
    char *out = NULL;
    if (count) {
        sb_t b = SB_INIT;
        sb_appendf(&b, "Previous session ended while %zu %s remained pending: ", count, count == 1 ? "tool call" : "tool calls");
        json_arr_foreach(pending, i, c) {
            if (i) sb_append(&b, ", ");
            sb_append(&b, json_get_str(c, "toolName"));
            if (json_get_str(c, "toolCallId")) sb_appendf(&b, " %s", json_get_str(c, "toolCallId"));
            append_argument_summary(&b, json_get(c, "args"));
        }
        sb_append(&b, ". The prior OMC process exited before recording tool result(s).");
        out = sb_detach(&b);
    }
    json_free(pending);
    return out;
}

/* ---------- background bash jobs (restoreTerminatedBashJobs) ---------- */

typedef struct {
    strvec_t ids, labels; /* running jobs in first-seen order (a Map: re-adding keeps the place) */
} running_t;

static ssize_t running_find(const running_t *r, const char *id) {
    for (size_t i = 0; i < r->ids.n; i++)
        if (str_eq(r->ids.v[i], id)) return (ssize_t)i;
    return -1;
}

static void running_set(running_t *r, const char *id, const char *label) {
    ssize_t at = running_find(r, id);
    if (at >= 0) {
        free(r->labels.v[at]);
        r->labels.v[at] = xstrdup(label);
        return;
    }
    strvec_push(&r->ids, id);
    strvec_push(&r->labels, label);
}

static void running_delete(running_t *r, const char *id) {
    ssize_t at = running_find(r, id);
    if (at < 0) return;
    free(r->ids.v[at]);
    free(r->labels.v[at]);
    memmove(r->ids.v + at, r->ids.v + at + 1, (r->ids.n - (size_t)at - 1) * sizeof(char *));
    memmove(r->labels.v + at, r->labels.v + at + 1, (r->labels.n - (size_t)at - 1) * sizeof(char *));
    r->ids.n--;
    r->labels.n--;
}

static bool settled_status(const char *s) { return str_eq(s, "completed") || str_eq(s, "failed") || str_eq(s, "cancelled"); }

/* forgetSettledJob */
static void forget_job(const json_t *v, running_t *r, bool delivered) {
    if (!json_is_obj(v)) return;
    const char *id = json_get_str(v, "id") ? json_get_str(v, "id") : json_get_str(v, "jobId");
    if (id && (delivered || settled_status(json_get_str(v, "status")))) running_delete(r, id);
}

/* forgetSettledJobDetails: rows a delivery or a wait/cancel/proc snapshot already settled */
static void forget_details(const json_t *d, running_t *r, bool delivered) {
    if (!json_is_obj(d)) return;
    const json_t *x;
    json_arr_foreach(json_get_arr(d, "jobs"), i, x) forget_job(x, r, delivered);
    if (delivered) forget_job(d, r, true);
    const json_t *proc = json_get_obj(d, "proc");
    if (!proc) return;
    json_arr_foreach(json_get_arr(proc, "jobs"), i, x) forget_job(x, r, false);
    forget_job(json_get(proc, "job"), r, false);
}

json_t *restore_unsettled_bash_jobs(const json_t *branch) {
    strvec_t call_ids = {0}, call_labels = {0};
    running_t run = {{0}, {0}};
    const json_t *e;
    size_t start = 0; /* after the last /clear boundary */
    json_arr_foreach((json_t *)branch, i, e) if (is_type(e, "reset_boundary")) start = i + 1;
    json_arr_foreach((json_t *)branch, i, e) {
        if (i < start) continue;
        if (is_type(e, "custom_message")) {
            if (str_eq(json_get_str(e, "customType"), "async-result")) forget_details(json_get(e, "details"), &run, true);
            continue;
        }
        const json_t *m = msg_of(e);
        if (!m) continue;
        if (has_role(m, "assistant")) {
            const json_t *b;
            json_arr_foreach(json_get(m, "content"), k, b) {
                const json_t *args = json_get(b, "arguments");
                if (!str_eq(json_get_str(b, "type"), "toolCall") || !str_eq(json_get_str(b, "name"), "bash") || !json_is_obj(args))
                    continue;
                const char *cmd = json_get_str(args, "command");
                if (!cmd) continue;
                char *label = job_format_label(cmd);
                if (*label && json_get_str(b, "id")) {
                    strvec_push(&call_ids, json_get_str(b, "id"));
                    strvec_push_own(&call_labels, label);
                } else {
                    free(label);
                }
            }
            continue;
        }
        if (has_role(m, "toolResult")) {
            const json_t *d = json_get(m, "details"), *as = json_get_obj(d, "async"), *bj;
            /* shell children a call published, and bash jobs an eval cell started (omp 5248027098) */
            if (str_eq(json_get_str(m, "toolName"), "bash") || str_eq(json_get_str(m, "toolName"), "eval"))
                json_arr_foreach(json_get_arr(d, "backgroundJobs"), k, bj) {
                    const char *bid = json_get_str(bj, "id"), *label = json_get_str(bj, "label");
                    if (bid) running_set(&run, bid, label && *label ? label : bid);
                }
            if (str_eq(json_get_str(m, "toolName"), "bash") && as && str_eq(json_get_str(as, "type"), "bash") && json_get_str(as, "jobId")) {
                const char *jid = json_get_str(as, "jobId"), *state = json_get_str(as, "state");
                if (str_eq(state, "running")) {
                    const char *label = jid, *tcid = json_get_str(m, "toolCallId");
                    for (size_t k = call_ids.n; tcid && k-- > 0;) /* Map#get: the latest call with that id */
                        if (str_eq(call_ids.v[k], tcid)) {
                            label = call_labels.v[k];
                            break;
                        }
                    running_set(&run, jid, label);
                } else if (settled_status(state)) {
                    running_delete(&run, jid);
                }
            }
            forget_details(d, &run, false);
            continue;
        }
        if (has_role(m, "custom") && str_eq(json_get_str(m, "customType"), "async-result")) forget_details(json_get(m, "details"), &run, true);
    }
    json_t *out = json_arr();
    for (size_t i = 0; i < run.ids.n; i++) {
        json_t *o = json_obj();
        json_set_str(o, "id", run.ids.v[i]);
        json_set_str(o, "label", run.labels.v[i]);
        json_push(out, o);
    }
    strvec_free(&run.ids);
    strvec_free(&run.labels);
    strvec_free(&call_ids);
    strvec_free(&call_labels);
    return out;
}

void app_restore_terminated_jobs(app_t *a, const json_t *branch) {
    if (!a->env || !a->env->jobs) return;
    json_t *jobs = restore_unsettled_bash_jobs(branch), *x;
    json_arr_foreach(jobs, i, x) {
        const char *id = json_get_str(x, "id");
        json_t *known = jobs_get(a->env->jobs, id);
        if (known) {
            json_free(known);
            continue;
        }
        char *text = xasprintf("Previous OMC process exited before background job %s delivered its final result; its outcome is unknown. "
                               "Its subprocess may still be running or may have partially completed \xe2\x80\x94 verify before rerunning.",
                               id);
        free(jobs_publish_failed(a->env->jobs, "bash", id, json_get_str(x, "label"), text));
        free(text);
    }
    json_free(jobs);
}
