/* turn recovery: AIError classification (flags.ts classifyMessage / retriable, isUnexpectedSocketCloseMessage)
 * and the turn-recovery.ts predicates (isRetryableError, #isMidStreamTransportFailure,
 * classifyResolvedInterruptedToolTurn, handleCommittedTextStreamStall) */
#include "coding/turn_recovery.h"
#include "coding/restore.h"
#include "ai/ai.h"
#include "config/model_resolver.h"
#include "session/session.h"
#include "agent/agent.h"

#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            fails++;                                                     \
        }                                                                \
    } while (0)

#define SOCK "ECONNRESET: The socket connection was closed unexpectedly. For more information, pass `verbose: true` in the second argument to fetch()"
#define STALL "OpenAI completions stream stalled while waiting for the next event"

/* an errored assistant turn: blocks "t" (text), "c" (tool call), "h" (thinking), in order */
static json_t *turn(const char *err, const char *blocks) {
    json_t *m = json_obj();
    json_set_str(m, "role", "assistant");
    json_set_str(m, "api", "openai-completions");
    json_set_str(m, "provider", "mock");
    json_set_str(m, "stopReason", "error");
    if (err) json_set_str(m, "errorMessage", err);
    json_t *c = json_arr();
    for (const char *p = blocks; *p; p++) {
        json_t *b = json_obj();
        if (*p == 't') {
            json_set_str(b, "type", "text");
            json_set_str(b, "text", "partial answer");
        } else if (*p == 'c') {
            json_set_str(b, "type", "toolCall");
            json_set_str(b, "id", "call_1");
            json_set_str(b, "name", "bash");
            json_set(b, "arguments", json_obj());
        } else {
            json_set_str(b, "type", "thinking");
            json_set_str(b, "thinking", "hmm");
        }
        json_push(c, b);
    }
    json_set(m, "content", c);
    return m;
}

static bool retriable(const char *err) { return aie_retriable(aie_classify_text(err, 0, NULL, NULL)); }

/* manual retry fixtures: "u" user, "c" toolUse turn with call_1, "C" toolUse turn with call_1 + call_2, "e"/"r" errored
 * / ok result of call_1, "E" errored result of call_2, "a" aborted boundary (no calls), "f" error turn with call_1,
 * "s" synthetic result of call_1, "j" async-result delivery, "v" eval-state snapshot, "k" user-invoked /skill: prompt,
 * "d" settled stop turn */
static json_t *msgs_of(const char *spec) {
    json_t *arr = json_arr();
    for (const char *p = spec; *p; p++) {
        json_t *m = json_obj();
        switch (*p) {
        case 'u': json_set_str(m, "role", "user"); json_set_str(m, "content", "run"); break;
        case 'j':
        case 'v':
        case 'k':
            json_set_str(m, "role", "user");
            json_set_str(m, "customType", *p == 'j' ? "async-result" : *p == 'v' ? "eval-state-context" : "skill-prompt");
            if (*p == 'k') json_set_str(m, "attribution", "user");
            json_set_str(m, "content", "x");
            break;
        case 'c':
        case 'C':
        case 'f':
        case 'a':
        case 'd': {
            json_free(m);
            m = turn(NULL, *p == 'a' || *p == 'd' ? "" : "c");
            json_set_str(m, "stopReason", *p == 'f' ? "error" : *p == 'a' ? "aborted" : *p == 'd' ? "stop" : "toolUse");
            if (*p == 'C') {
                json_t *b = json_clone(json_at(json_get(m, "content"), 0));
                json_set_str(b, "id", "call_2");
                json_push(json_get(m, "content"), b);
            }
            break;
        }
        default: { /* e r E s */
            json_set_str(m, "role", "toolResult");
            json_set_str(m, "toolCallId", *p == 'E' ? "call_2" : "call_1");
            json_set_bool(m, "isError", *p != 'r');
            if (*p == 's') {
                json_t *d = json_obj();
                json_set_bool(d, "__synthetic", true);
                json_set(m, "details", d);
            }
        }
        }
        json_push(arr, m);
    }
    return arr;
}

static bool tail_of(const char *spec) {
    json_t *m = msgs_of(spec);
    bool r = tr_aborted_tool_call_tail(m);
    json_free(m);
    return r;
}

static ssize_t replay_of(const char *spec) {
    json_t *m = msgs_of(spec);
    ssize_t r = tr_tool_replay_start(m);
    json_free(m);
    return r;
}

static ssize_t turn_end_of(const char *spec) {
    json_t *m = msgs_of(spec);
    ssize_t r = tr_retryable_turn_end(m);
    json_free(m);
    return r;
}

/* ---------- --restore (exit-diagnostics.ts hasRestorableTurn, restoreTerminatedBashJobs) ---------- */

/* a branch from a compact spec, one entry per letter: u user prompt, a assistant stop, A interrupted-turn abort
 * (recovery: no completedAt), L the same abort written live (completedAt), I user-interrupt abort, s eval snapshot
 * message, S eval snapshot custom_message, x extension prompt custom_message, d display-only custom_message,
 * b a user `!` command (bashExecution), e signal session_exit, n normal session_exit */
static json_t *branch_of(const char *spec) {
    json_t *b = json_arr();
    for (const char *p = spec; *p; p++) {
        json_t *e = NULL;
        switch (*p) {
        case 'u': e = json_parse_str("{\"type\":\"message\",\"message\":{\"role\":\"user\",\"content\":\"go on\"}}"); break;
        case 'a':
            e = json_parse_str("{\"type\":\"message\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"hi\"}],"
                               "\"stopReason\":\"stop\",\"completedAt\":1}}");
            break;
        case 'A':
        case 'L':
            e = json_parse_str("{\"type\":\"message\",\"message\":{\"role\":\"assistant\",\"content\":[],\"stopReason\":\"aborted\","
                               "\"errorMessage\":\"" INTERRUPTED_TURN_ERROR "\"}}");
            if (*p == 'L') json_set_int(json_get_obj(e, "message"), "completedAt", 1);
            break;
        case 'I':
            e = json_parse_str("{\"type\":\"message\",\"message\":{\"role\":\"assistant\",\"content\":[],\"stopReason\":\"aborted\","
                               "\"errorMessage\":\"Interrupted by user\",\"completedAt\":1}}");
            break;
        case 's':
            e = json_parse_str("{\"type\":\"message\",\"message\":{\"role\":\"custom\",\"customType\":\"eval-state-context\","
                               "\"content\":\"<system-reminder>eval</system-reminder>\",\"display\":false}}");
            break;
        case 'S': e = json_parse_str("{\"type\":\"custom_message\",\"customType\":\"eval-state-context\",\"content\":\"eval\",\"display\":false}"); break;
        case 'c': e = json_parse_str("{\"type\":\"reset_boundary\"}"); break;
        case 'b':
            e = json_parse_str("{\"type\":\"message\",\"message\":{\"role\":\"bashExecution\",\"command\":\"omc update\",\"output\":\"ok\","
                               "\"exitCode\":0}}");
            break;
        case 'x': e = json_parse_str("{\"type\":\"custom_message\",\"customType\":\"extension-prompt\",\"content\":\"check the build\",\"display\":true}"); break;
        case 'd':
            e = json_parse_str("{\"type\":\"custom_message\",\"customType\":\"bash-row\",\"content\":\"ls\",\"display\":true,\"excludeFromContext\":true}");
            break;
        case 'e':
        case 'n':
            e = json_parse_str("{\"type\":\"custom\",\"customType\":\"session_exit\",\"data\":{\"reason\":\"sighup\",\"kind\":\"signal\","
                               "\"recordedAt\":\"2026-11-20T10:00:00.000Z\"}}");
            if (*p == 'n') json_set_str(json_get_obj(e, "data"), "kind", "normal");
            break;
        }
        json_push(b, e);
    }
    return b;
}

static bool restorable(const char *spec) {
    json_t *b = branch_of(spec);
    bool r = restore_branch_restorable(b);
    json_free(b);
    return r;
}

static void restore_tails(void) {
    /* an idle compaction's snapshot after a finished answer, or an older release's abort over it: nothing to go on with */
    CHECK(!restorable("uase"));
    CHECK(!restorable("uaseAe"));
    CHECK(!restorable("uaSeA"));  /* the snapshot as a custom_message entry */
    CHECK(!restorable("uasde"));  /* a display-only custom message cannot start a turn */
    CHECK(!restorable("ua"));
    /* a command the user ran neither starts nor ends a turn (omp be816475a0) */
    CHECK(!restorable("uabe"));
    CHECK(restorable("ube"));
    /* a genuine cut-off turn still goes on */
    CHECK(restorable("useA"));    /* mid-turn snapshot, then a shutdown */
    CHECK(restorable("uAeA"));    /* a restored request cut off again */
    CHECK(restorable("uASeA"));   /* the same with the reopen's snapshot between the aborts */
    CHECK(restorable("uInSeL"));  /* a live abort (completedAt) after a reopen */
    CHECK(restorable("uaxeA"));   /* an extension prompt after a finished answer */
    CHECK(restorable("uaxs"));    /* the same prompt overflowed, compacted, hard-killed */
    CHECK(restorable("uaxsA"));   /* ... and killed again after --restore closed it */
    CHECK(restorable("uIs"));     /* Esc, /retry, overflow, compaction, kill */
    CHECK(restorable("uanxs"));   /* a clean quit and reopen before the extension prompt */
    CHECK(restorable("uasxe"));   /* an extension prompt after an idle snapshot (omp 2da0223c61) */
    CHECK(restorable("u"));
    CHECK(!restorable("uan"));    /* a normal exit after a finished turn */
    CHECK(!restorable("uAn"));    /* an abort a normal exit followed */
    /* /clear starts a new transcript: what it cut off is not restored (omp 63a8a6c4d5) */
    CHECK(!restorable("uc"));
    CHECK(!restorable("useAc"));
    CHECK(restorable("ucu"));
}

static void restore_jobs(void) {
    json_t *b = json_parse_str(
        "["
        "{\"type\":\"message\",\"message\":{\"role\":\"assistant\",\"stopReason\":\"toolUse\",\"content\":["
        "{\"type\":\"toolCall\",\"id\":\"c1\",\"name\":\"bash\",\"arguments\":{\"command\":\"sleep 30;\\n  echo   done\"}},"
        "{\"type\":\"toolCall\",\"id\":\"c2\",\"name\":\"bash\",\"arguments\":{\"command\":\"make test\"}},"
        "{\"type\":\"toolCall\",\"id\":\"c3\",\"name\":\"bash\",\"arguments\":{\"command\":\"npm run dev\"}},"
        "{\"type\":\"toolCall\",\"id\":\"c4\",\"name\":\"bash\",\"arguments\":{\"command\":\"   \"}}]}},"
        "{\"type\":\"message\",\"message\":{\"role\":\"toolResult\",\"toolCallId\":\"c1\",\"toolName\":\"bash\",\"content\":[],"
        "\"details\":{\"async\":{\"state\":\"running\",\"jobId\":\"bg_1\",\"type\":\"bash\"}}}},"
        "{\"type\":\"message\",\"message\":{\"role\":\"toolResult\",\"toolCallId\":\"c2\",\"toolName\":\"bash\",\"content\":[],"
        "\"details\":{\"async\":{\"state\":\"running\",\"jobId\":\"bg_2\",\"type\":\"bash\"}}}},"
        "{\"type\":\"message\",\"message\":{\"role\":\"toolResult\",\"toolCallId\":\"c3\",\"toolName\":\"bash\",\"content\":[],"
        "\"details\":{\"async\":{\"state\":\"running\",\"jobId\":\"bg_3\",\"type\":\"bash\"}}}},"
        "{\"type\":\"message\",\"message\":{\"role\":\"toolResult\",\"toolCallId\":\"c4\",\"toolName\":\"bash\",\"content\":[],"
        "\"details\":{\"async\":{\"state\":\"running\",\"jobId\":\"bg_4\",\"type\":\"bash\"}}}},"
        /* bg_2 delivered by an async-result; bg_3 settled by a wait snapshot */
        "{\"type\":\"custom_message\",\"customType\":\"async-result\",\"content\":\"x\",\"details\":{\"jobs\":[{\"jobId\":\"bg_2\","
        "\"status\":\"running\"}]}},"
        "{\"type\":\"message\",\"message\":{\"role\":\"toolResult\",\"toolCallId\":\"w1\",\"toolName\":\"wait\",\"content\":[],"
        "\"details\":{\"jobs\":[{\"id\":\"bg_3\",\"status\":\"completed\"},{\"id\":\"bg_1\",\"status\":\"running\"}]}}},"
        /* shell children of a bash call, one killed since; a job an eval cell started */
        "{\"type\":\"message\",\"message\":{\"role\":\"toolResult\",\"toolCallId\":\"b1\",\"toolName\":\"bash\",\"content\":[],"
        "\"details\":{\"backgroundJobs\":[{\"id\":\"sleep-1\",\"label\":\"sleep 9\"},{\"id\":\"sleep-2\",\"label\":\"sleep 8\"}]}}},"
        "{\"type\":\"message\",\"message\":{\"role\":\"toolResult\",\"toolCallId\":\"k1\",\"toolName\":\"write\",\"content\":[],"
        "\"details\":{\"proc\":{\"op\":\"cancel\",\"jobs\":[{\"id\":\"sleep-1\",\"status\":\"cancelled\"}]}}}},"
        "{\"type\":\"message\",\"message\":{\"role\":\"toolResult\",\"toolCallId\":\"e1\",\"toolName\":\"eval\",\"content\":[],"
        "\"details\":{\"backgroundJobs\":[{\"id\":\"make-1\",\"label\":\"\"}]}}}"
        "]");
    json_t *jobs = restore_unsettled_bash_jobs(b);
    char *s = json_dump(jobs, 0);
    CHECK(!strcmp(s, "[{\"id\":\"bg_1\",\"label\":\"sleep 30; echo done\"},{\"id\":\"bg_4\",\"label\":\"bg_4\"},"
                     "{\"id\":\"sleep-2\",\"label\":\"sleep 8\"},{\"id\":\"make-1\",\"label\":\"make-1\"}]"));
    if (strcmp(s, "[{\"id\":\"bg_1\",\"label\":\"sleep 30; echo done\"},{\"id\":\"bg_4\",\"label\":\"bg_4\"},"
                     "{\"id\":\"sleep-2\",\"label\":\"sleep 8\"},{\"id\":\"make-1\",\"label\":\"make-1\"}]")) fprintf(stderr, "jobs: %s\n", s);
    free(s);
    json_free(jobs);
    json_free(b);
    /* a 200-character command: 117 characters and "..." */
    char cmd[256], spec[1024];
    memset(cmd, 'x', 200);
    cmd[200] = 0;
    snprintf(spec, sizeof spec,
             "[{\"type\":\"message\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"toolCall\",\"id\":\"c\",\"name\":\"bash\","
             "\"arguments\":{\"command\":\"%s\"}}]}},{\"type\":\"message\",\"message\":{\"role\":\"toolResult\",\"toolCallId\":\"c\","
             "\"toolName\":\"bash\",\"details\":{\"async\":{\"state\":\"running\",\"jobId\":\"bg_9\",\"type\":\"bash\"}}}}]",
             cmd);
    b = json_parse_str(spec);
    jobs = restore_unsettled_bash_jobs(b);
    const char *label = json_get_str(json_at(jobs, 0), "label");
    CHECK(label && strlen(label) == 120 && !strcmp(label + 117, "..."));
    json_free(jobs);
    json_free(b);
}

/* collectPendingToolCalls / summarizeToolArguments (the session_exit record's pendingToolCalls, the start marker's args) */
static void exit_pending(void) {
    json_t *b = json_parse_str(
        "["
        "{\"type\":\"message\",\"message\":{\"role\":\"assistant\",\"timestamp\":5,\"content\":["
        "{\"type\":\"toolCall\",\"id\":\"old\",\"name\":\"read\",\"arguments\":{\"path\":\"a\"}}]}},"
        "{\"type\":\"message\",\"message\":{\"role\":\"assistant\",\"timestamp\":7,\"content\":["
        "{\"type\":\"toolCall\",\"id\":\"c1\",\"name\":\"bash\",\"arguments\":{\"command\":\"sleep 9\",\"timeout\":3}},"
        "{\"type\":\"toolCall\",\"id\":\"c2\",\"name\":\"read\",\"arguments\":{\"path\":\"b\"}},"
        "{\"type\":\"toolCall\",\"name\":\"grep\"}]}},"
        "{\"type\":\"custom\",\"customType\":\"tool_execution_start\",\"timestamp\":\"2026-11-20T10:00:01.000Z\","
        "\"data\":{\"toolCallId\":\"c1\",\"toolName\":\"bash\",\"startedAt\":\"2026-11-20T10:00:00.000Z\","
        "\"args\":{\"command\":\"sleep 9\"},\"intent\":\"Waiting\"}},"
        "{\"type\":\"custom\",\"customType\":\"tool_execution_start\",\"timestamp\":\"2026-11-20T10:00:02.000Z\","
        "\"data\":{\"toolCallId\":\"c2\",\"toolName\":\"read\"}},"
        "{\"type\":\"custom\",\"customType\":\"tool_execution_start\",\"timestamp\":\"2026-11-20T10:00:03.000Z\","
        "\"data\":{\"toolCallId\":\"x9\",\"toolName\":\"edit\",\"args\":{\"path\":\"p\",\"edits\":[]}}},"
        "{\"type\":\"message\",\"message\":{\"role\":\"toolResult\",\"toolCallId\":\"c2\",\"toolName\":\"read\",\"content\":[]}}"
        "]");
    size_t n = json_len(b);
    json_t *ents[16];
    for (size_t i = 0; i < n; i++) ents[i] = json_at(b, i);
    json_t *p = restore_pending_tool_calls(ents, n);
    char *s = json_dump(p, 0);
    const char *want;
    want = "[{\"toolName\":\"bash\",\"assistantTimestamp\":7,\"toolCallId\":\"c1\",\"args\":{\"command\":\"sleep 9\","
                       "\"timeout\":3},\"startedAt\":\"2026-11-20T10:00:00.000Z\",\"intent\":\"Waiting\"},"
                       "{\"toolName\":\"grep\",\"assistantTimestamp\":7},"
                       "{\"toolCallId\":\"x9\",\"toolName\":\"edit\",\"args\":{\"path\":\"p\"},\"startedAt\":\"2026-11-20T10:00:03.000Z\"}]";
    CHECK(!strcmp(s, want));
    if (strcmp(s, want)) fprintf(stderr, "pending: %s\n", s);
    free(s);
    json_free(p);
    /* describePendingToolCalls: the resume warning */
    s = restore_describe_pending(ents, n);
    want = "Previous session ended while 3 tool calls remained pending: bash c1 command `sleep 9`, grep, edit x9 path `p`. The prior "
           "OMC process exited before recording tool result(s).";
    CHECK(s && !strcmp(s, want));
    if (s && strcmp(s, want)) fprintf(stderr, "warning: %s\n", s);
    free(s);
    s = restore_describe_pending(ents, 2); /* the newest assistant's calls, before any marker or result */
    CHECK(s && strstr(s, "while 3 tool calls remained pending: bash c1 command `sleep 9`, read c2 path `b`, grep."));
    free(s);
    CHECK(restore_describe_pending(ents, 0) == NULL);
    json_free(b);
    /* summarizeToolArguments: command/path only, 200 UTF-16 units and an ellipsis; nothing without either */
    char big[512] = "";
    for (int i = 0; i < 99; i++) strcat(big, "ab");
    strcat(big, "c\xf0\x9f\x98\x80tail"); /* 199 units, then a pair the cut would split */
    json_t *args = json_obj();
    json_set_str(args, "command", big);
    json_set_str(args, "path", "");
    json_set_int(args, "timeout", 5);
    json_t *sum = restore_summarize_args(args);
    const char *c = json_get_str(sum, "command");
    CHECK(c && strlen(c) == 199 + 3 && !strcmp(c + 199, "\xe2\x80\xa6") && !json_get(sum, "path"));
    json_free(sum);
    json_set_str(args, "command", "");
    CHECK(restore_summarize_args(args) == NULL);
    json_free(args);
}

/* AIError.isSignedContentRejection (omp d143dae5a0) */
static void signed_content(void) {
    json_t *mm = json_parse_str("{\"stopReason\":\"error\",\"errorStatus\":400,\"errorMessage\":\"400 {\\\"type\\\":"
                                "\\\"invalid_request_error\\\",\\\"message\\\":\\\"compaction_content_mismatch: the block was modified\\\"}\"}");
    CHECK(tr_signed_content_rejection("anthropic-messages", mm));
    CHECK(!tr_signed_content_rejection("openai-responses", mm));
    json_free(mm);
    json_t *th = json_parse_str("{\"stopReason\":\"error\",\"errorMessage\":\"400 messages.3.content.1: `thinking` or "
                                "`redacted_thinking` blocks in the latest assistant message cannot be modified.\"}");
    CHECK(tr_signed_content_rejection("anthropic-messages", th));
    json_free(th);
    json_t *other = json_parse_str("{\"stopReason\":\"error\",\"errorStatus\":429,\"errorMessage\":\"429 compaction_content_mismatch\"}");
    CHECK(!tr_signed_content_rejection("anthropic-messages", other));
    json_free(other);
}

int main(void) {
    signed_content();
    restore_tails();
    restore_jobs();
    exit_pending();
    /* isUnexpectedSocketCloseMessage */
    CHECK(aie_socket_close_text(SOCK));
    CHECK(aie_socket_close_text("The socket connection closed unexpectedly"));
    CHECK(aie_socket_close_text("  Error: socket is closed. "));
    CHECK(!aie_socket_close_text("socket is closed by peer"));

    /* AIError.retriable over classifyText */
    CHECK(retriable(SOCK));
    CHECK(retriable(STALL));
    CHECK(retriable("Anthropic stream timed out while waiting for the first event"));
    CHECK(!retriable("OpenAI completions stream closed before a finish_reason was received")); /* text alone */
    CHECK(retriable("503 Service Unavailable"));
    CHECK(retriable("429 Rate limit exceeded for mock-flaky"));
    CHECK(retriable("Couldn't connect to 127.0.0.1:1 (connection refused). Check that the server is running and reachable."));
    CHECK(retriable("DNS lookup failed for api.example.com: Temporary failure in name resolution"));
    CHECK(retriable("connect to 10.0.0.1:443 failed: Network is unreachable"));
    CHECK(retriable("Anthropic stream envelope error: stream ended before message_stop"));
    /* networkFailureMessage over net/http.c's wording; the sentences stay retryable */
    static const struct { const char *in, *url, *out; } nf[] = {
        {"connect to 127.0.0.1:1 failed: Connection refused", "http://127.0.0.1:1/v1/chat",
         "Couldn't connect to 127.0.0.1:1 (connection refused). Check that the server is running and reachable."},
        {"DNS lookup failed for my-llm.lan: Name or service not known", "http://my-llm.lan:11434/v1",
         "Couldn't reach my-llm.lan:11434 (getaddrinfo ENOTFOUND). Check the URL, your network, or proxy."},
        {"DNS lookup failed for api.anthropic.com: Temporary failure in name resolution", "https://api.anthropic.com/v1/messages",
         "No internet connection: couldn't reach api.anthropic.com (getaddrinfo EAI_AGAIN). Check your network or proxy and try again."},
        {"connect to 10.0.0.1:443 failed: Network is unreachable", "https://10.0.0.1/x",
         "No internet connection: couldn't reach 10.0.0.1 (ENETUNREACH). Check your network or proxy and try again."},
        {"TLS certificate verification failed for x.test: self-signed certificate", "https://x.test/v1",
         "TLS certificate verification failed for x.test (self-signed certificate). If you're behind a TLS-inspecting proxy, its CA may need to be trusted."},
        {"connection reset", "https://x.test/v1", "connection reset"},
    };
    for (size_t i = 0; i < sizeof nf / sizeof nf[0]; i++) {
        char *m = ai_network_failure_message(nf[i].in, nf[i].url);
        if (strcmp(m, nf[i].out)) fprintf(stderr, "got: %s\n", m);
        CHECK(!strcmp(m, nf[i].out));
        if (i + 1 < sizeof nf / sizeof nf[0]) CHECK(retriable(m));
        free(m);
    }
    CHECK(!retriable("400 invalid_request_error: messages: field required"));
    CHECK(!retriable("401 Unauthorized"));
    /* transport wording on a terminal 4xx stays terminal */
    CHECK(!aie_retriable(aie_classify_text("unexpected EOF", 400, NULL, NULL)));
    CHECK(aie_retriable(aie_classify_text("unexpected EOF", 0, NULL, NULL)));
    CHECK(!retriable("incomplete: content_filter"));
    /* Gemini's MALFORMED_RESPONSE finish is transient on every transport; other malformed responses stay terminal */
    CHECK(retriable("Generation failed with finish reason: MALFORMED_RESPONSE"));
    CHECK(aie_is(aie_classify_text("Generation failed with finish reason: MALFORMED_RESPONSE", 0, "google-gemini-cli", "google-gemini-cli"),
                 AIE_TRANSIENT));
    CHECK(!aie_is(aie_classify_text("Image API returned a malformed response", 400, NULL, NULL), AIE_TRANSIENT));
    /* a failed Gemini interaction carries its errors, and malformed_tool_call earns the corrective retry (omp 09e6074514) */
    CHECK(aie_is(aie_classify_text("Gemini interaction ended with status failed: Model emitted a bad call (malformed_tool_call)",
                                   0, "google-ai-ultra", "google-interactions"),
                 AIE_MALFORMED_FUNCTION_CALL));
    CHECK(!retriable("413 request_too_large: request exceeds the maximum size"));
    CHECK(aie_status_from_text("Request failed with status 502") == 502);
    CHECK(aie_status_from_text("HTTP 404 page") == 404);
    CHECK(aie_status_from_text("no status here") == 0);
    /* omp eeab1c4017: Cloudflare 520-524 and connection resets are transient; `API error (NNN)` carries the status */
    CHECK(retriable("Google API error (524): A timeout occurred"));
    CHECK(aie_status_from_text("Google API error (524): A timeout occurred") == 524);
    CHECK(retriable("upstream connection reset by peer"));
    CHECK(ai_provider_retryable_error("Google API error (522): Connection timed out", 0));
    CHECK(ai_provider_retryable_error("Google API error (520): origin", 0));
    CHECK(ai_provider_retryable_error("Generation failed with finish reason:  MALFORMED_RESPONSE", 0));
    /* omp 002ea62d73: a gateway's 400 "read body failed" is overflow, under 400 only; one predicate for both arms */
    CHECK(aie_is(aie_classify_text("400 read body failed: http: request body too large", 400, NULL, NULL), AIE_CONTEXT_OVERFLOW));
    CHECK(!aie_is(aie_classify_text("500 read body failed", 500, NULL, NULL), AIE_CONTEXT_OVERFLOW));
    CHECK(aie_overflow_text("400 read body failed", 400));
    CHECK(!aie_overflow_text("429 Too many tokens, please wait", 429));
    CHECK(aie_overflow_text("prompt is too long: 210000 tokens > 200000", 0));
    /* omp 28d999a1b0 QUOTA_CAP_PATTERN: daily and monthly caps are quota exhaustion, not a per-minute throttle */
    CHECK(ai_quota_cap_text("Rate limit exceeded for model gemini-4-neon (tokens per month)"));
    CHECK(ai_quota_cap_text("You've reached your monthly Google AI Ultra allowance in third-party apps"));
    CHECK(ai_quota_cap_text("You've reached today's request limit for gemini"));
    CHECK(!ai_quota_cap_text("Rate limit exceeded: 60 requests per minute"));
    CHECK(str_eq(mr_rate_limit_reason("429 Rate limit exceeded for model x (requests per day)"), "QUOTA_EXHAUSTED"));
    CHECK(ai_usage_limit_text("429 Rate limit exceeded for model x (requests per day)", 429));
    {
        char *s = ai_summarize_html_error("<!DOCTYPE html><html><head><title>example.com | 524: A timeout &amp; more</title>"
                                          "</head><body>x</body></html>", 524, NULL);
        CHECK(s && !strcmp(s, "example.com | 524: A timeout & more"));
        free(s);
        s = ai_summarize_html_error("<html><body><script>var a = 1;</script><h1>Bad\n  gateway</h1><style>p{}", 502, NULL);
        CHECK(s && !strcmp(s, "Bad gateway"));
        free(s);
        s = ai_summarize_html_error("<div><script>cut off by the body cap", 502, "text/html; charset=utf-8");
        CHECK(s && !strcmp(s, "HTTP 502 HTML error page"));
        free(s);
        CHECK(ai_summarize_html_error("{\"error\":\"x\"}", 500, "application/json") == NULL);
        CHECK(ai_summarize_html_error("plain text <html>", 500, NULL) == NULL);
    }
    CHECK(aie_is(aie_classify_text("prompt is too long: 210000 tokens > 200000", 400, NULL, NULL), AIE_CONTEXT_OVERFLOW));
    /* a 429/402 worded like an overflow is a throughput cap (Bedrock), not window excess */
    static const char BEDROCK_429[] = "429 Too many tokens, please wait before trying again. (type=rate_limit_error param=rate_limit_exceeded)";
    CHECK(!aie_is(aie_classify_text(BEDROCK_429, 0, NULL, NULL), AIE_CONTEXT_OVERFLOW));
    CHECK(retriable(BEDROCK_429));
    CHECK(!aie_is(aie_classify_text("Too many tokens, please wait before trying again.", 429, NULL, NULL), AIE_CONTEXT_OVERFLOW));
    CHECK(!aie_is(aie_classify_text("Too many tokens in this request", 402, NULL, NULL), AIE_CONTEXT_OVERFLOW));
    CHECK(aie_is(aie_classify_text("Too many tokens in this request", 400, NULL, NULL), AIE_CONTEXT_OVERFLOW));
    CHECK(aie_is(aie_classify_text("Too many tokens in this request", 0, NULL, NULL), AIE_CONTEXT_OVERFLOW));
    /* relayed errno / undici transport codes are transient (omp b49a75d27d) */
    CHECK(retriable("relay failed: ECONNRESET"));
    CHECK(retriable("upstream UND_ERR_SOCKET other side gone"));
    CHECK(retriable("getaddrinfo EAI_AGAIN api.example.com"));
    /* Vercel's 402 "A positive credit balance is required" is a billing cap (omp d17a2e9f13); Devin's statusless
     * daily/weekly allowance refusals are usage limits (omp 8aff205eb1, d00bc66f23) */
    CHECK(aie_is(aie_classify_text("402 A positive credit balance is required to use this model.", 402, NULL, NULL), AIE_USAGE_LIMIT));
    CHECK(aie_is(aie_classify_text("Devin stream error resource_exhausted: Your weekly usage quota has been exhausted. Visit "
                                   "https://app.devin.ai to purchase on-demand usage", 0, NULL, NULL), AIE_USAGE_LIMIT));
    CHECK(aie_is(aie_classify_text("Your daily usage quota has been exhausted.", 0, NULL, NULL), AIE_USAGE_LIMIT));
    CHECK(aie_is(aie_classify_text("403 This model requires an active Google AI Pro or Ultra subscription.", 403, NULL, NULL),
                 AIE_ACCOUNT_POLICY));
    /* omp 5765a58e5c: Gemini's account-verification gate parks the sign-in; omp 89ed25a16a: a usage-policy verdict is a
     * content block; omp 7f5e4b9229: a relayed upstream HTTP/2 stream failure is transient */
    CHECK(aie_is(aie_classify_text("Google requires account verification before Gemini can be used: Your account must be "
                                   "verified before it can continue using the Gemini API.", 403, NULL, NULL),
                 AIE_ACCOUNT_POLICY));
    CHECK(aie_is(aie_classify_text("400 Invalid prompt: your prompt was flagged as potentially violating our usage policy",
                                   400, NULL, NULL),
                 AIE_CONTENT_BLOCKED));
    CHECK(retriable("relay: upstream_http2_stream_error"));
    /* transient WebSocket close codes and a cut tunnel response retry; a pong timeout is left to the timeout classifier
     * (omp 68c2355940, 00b5b1107a) */
    CHECK(retriable("websocket closed (1006)") && retriable("tunnel response was cut short"));
    CHECK(!retriable("websocket closed (1000)"));
    /* the provider error code names the overflow when the wording does not (omp 37730522cc, a88a76b9b7, a37f01da62) */
    static const char CODE_OVERFLOW[] = "400 Input rejected by the model (type=invalid_request_error code=context_window_exceeded)";
    CHECK(aie_is(aie_classify_text(CODE_OVERFLOW, 400, NULL, NULL), AIE_CONTEXT_OVERFLOW));
    CHECK(!aie_is(aie_classify_text("429 Slow down (type=tokens code=context_window_exceeded)", 429, NULL, NULL), AIE_CONTEXT_OVERFLOW));
    CHECK(!aie_is(aie_classify_text("402 Top up (code=model_context_window_exceeded)", 402, NULL, NULL), AIE_CONTEXT_OVERFLOW));
    uint32_t c413 = aie_classify_text("413 Request entity too large (code=context_length_exceeded)", 413, NULL, NULL);
    CHECK(aie_is(c413, AIE_CONTEXT_OVERFLOW) && !aie_is(c413, AIE_PAYLOAD_REJECTED));
    CHECK(!aie_is(aie_classify_text("400 bad (code=context_window_exceededx)", 400, NULL, NULL), AIE_CONTEXT_OVERFLOW));

    /* #isMidStreamTransportFailure: stall / premature close / envelope truncation; not a socket close */
    json_t *m = turn(STALL, "t");
    CHECK(tr_mid_stream_transport_failure(m, aie_classify_message(m), false));
    json_free(m);
    m = turn("OpenAI completions stream closed before a finish_reason was received", "t");
    CHECK(tr_mid_stream_transport_failure(m, aie_classify_message(m), false));
    CHECK(!tr_mid_stream_transport_failure(m, aie_classify_message(m), true)); /* a user abort owns the stream */
    json_free(m);
    m = turn(SOCK, "t");
    CHECK(!tr_mid_stream_transport_failure(m, aie_classify_message(m), false));
    json_free(m);

    /* isRetryableError: committed text is never replayed; buffered text (print mode, subagents) and thinking are */
    m = turn(STALL, "t");
    CHECK(!tr_is_retryable_error(m, TEXT_SINK_COMMITTED));
    CHECK(tr_is_retryable_error(m, TEXT_SINK_BUFFERED));
    CHECK(tr_is_retryable_error(m, TEXT_SINK_DISCARDABLE)); /* --mode json: the consumer drops the failed attempt */
    json_free(m);
    m = turn(STALL, "h");
    CHECK(tr_is_retryable_error(m, TEXT_SINK_COMMITTED));
    json_free(m);
    m = turn(STALL, "");
    CHECK(tr_is_retryable_error(m, TEXT_SINK_COMMITTED));
    json_free(m);
    m = turn("prompt is too long", "");
    CHECK(!tr_is_retryable_error(m, TEXT_SINK_COMMITTED)); /* overflow: compaction, not retry */
    json_free(m);
    /* tool calls paired with synthetic `executed: false` results are replay-safe for a retriable error */
    m = turn(SOCK, "c");
    CHECK(tr_is_retryable_error(m, TEXT_SINK_COMMITTED));
    CHECK(tr_unexecuted_tool_calls_replay_safe(m, TEXT_SINK_COMMITTED, 0));
    CHECK(!tr_unexecuted_tool_calls_replay_safe(m, TEXT_SINK_COMMITTED, 1));
    json_free(m);
    m = turn(SOCK, "tc");
    CHECK(!tr_is_retryable_error(m, TEXT_SINK_COMMITTED)); /* committed text beside the call */
    json_free(m);

    /* classifyResolvedInterruptedToolTurn == "stream-stall" */
    m = turn(STALL, "tc");
    CHECK(tr_resolved_interrupted_tool_turn(m, false));
    json_free(m);
    m = turn(SOCK, "c");
    CHECK(!tr_resolved_interrupted_tool_turn(m, false)); /* a socket close is retried through isRetryableError */
    json_free(m);
    m = turn(STALL, "t");
    CHECK(!tr_resolved_interrupted_tool_turn(m, false));
    json_free(m);

    /* handleCommittedTextStreamStall eligibility */
    bool reset;
    m = turn(SOCK, "t");
    CHECK(tr_committed_text_stall(m, TEXT_SINK_COMMITTED, false, &reset) && !reset);
    CHECK(!tr_committed_text_stall(m, TEXT_SINK_BUFFERED, false, &reset)); /* buffered text replays instead */
    CHECK(tr_committed_text_stall(m, TEXT_SINK_DISCARDABLE, false, &reset)); /* json text continues from what streamed */
    json_free(m);
    m = turn(STALL, "ht");
    CHECK(tr_committed_text_stall(m, TEXT_SINK_COMMITTED, false, &reset));
    json_free(m);
    m = turn(STALL, "tc");
    CHECK(!tr_committed_text_stall(m, TEXT_SINK_COMMITTED, false, &reset) && !reset); /* tool turns resume instead */
    json_free(m);
    m = turn(STALL, "h");
    CHECK(!tr_committed_text_stall(m, TEXT_SINK_COMMITTED, false, &reset)); /* no text shown */
    json_free(m);
    m = turn("400 invalid_request_error: bad", "t");
    CHECK(!tr_committed_text_stall(m, TEXT_SINK_COMMITTED, false, &reset) && reset);
    json_free(m);

    json_t *r = tr_stream_stall_reminder(2);
    CHECK(str_eq(json_get_str(r, "role"), "developer"));
    CHECK(str_eq(json_get_str(r, "attribution"), "agent"));
    const char *txt = json_get_str(json_at(json_get(r, "content"), 0), "text");
    CHECK(txt && strstr(txt, "The provider connection dropped mid-response") && strstr(txt, "Attempt #2/3"));
    json_free(r);

    /* Claude 5.6 schema enforcement failures (omp 2d96579ee9): a replayable error flagged ProviderFinishError, also when
     * the agent loop moved the reason to the category; the committed-text path continues with its own reminder */
    m = json_parse_str("{\"role\":\"assistant\",\"stopReason\":\"error\",\"api\":\"anthropic-messages\",\"errorId\":4198400,"
                       "\"errorMessage\":\"The model's output did not match a strict tool schema (schema_enforcement_failed)\","
                       "\"stopDetails\":{\"type\":\"schema_enforcement_failed\"},\"content\":[]}");
    CHECK(tr_schema_enforcement_failure(m) && tr_is_retryable_error(m, TEXT_SINK_COMMITTED));
    CHECK(!(aie_classify_message(m) & AIE_MALFORMED_FUNCTION_CALL));
    json_free(m);
    m = json_parse_str("{\"stopDetails\":{\"type\":\"stream_interrupted_after_content\",\"category\":\"schema_enforcement_failed\"}}");
    CHECK(tr_schema_enforcement_failure(m));
    json_free(m);
    r = tr_malformed_call_reminder(true, 1);
    txt = json_get_str(json_at(json_get(r, "content"), 0), "text");
    CHECK(txt && strstr(txt, "a tool call did not match that tool's input schema") && strstr(txt, "Attempt #1/3"));
    json_free(r);
    r = tr_malformed_call_reminder(false, 2);
    txt = json_get_str(json_at(json_get(r, "content"), 0), "text");
    CHECK(txt && strstr(txt, "Attempt #2/3") && !strstr(txt, "input schema"));
    json_free(r);

    /* isBillingCapUsageLimit (rate-limit-utils.test.ts) */
    const char *lithos = "402 the organization is out of credit, add more to continue (type=insufficient_quota param=insufficient_quota)";
    CHECK(tr_billing_cap_usage_limit(402, lithos));
    CHECK(tr_billing_cap_usage_limit(0, lithos));
    CHECK(tr_billing_cap_usage_limit(429, "Insufficient balance in account"));
    /* omp 22ebdf11f4: Anthropic's spent-balance 400 is an account billing cap */
    CHECK(tr_billing_cap_usage_limit(400, "Your credit balance is too low to access the Anthropic API. Please go to Plans & Billing to upgrade or purchase credits."));
    /* omp 65f6e4dbc8: OpenRouter's in-flight credit reservation waits its window instead of failing fast */
    CHECK(!tr_billing_cap_usage_limit(402, "402 This request would exceed your available credits given your current "
                                           "in-flight requests. Retry after in-flight requests settle, or add credits."));
    /* omp 3efa3bab9e: a structured INSUFFICIENT_G1_CREDITS_BALANCE is a billing cap */
    CHECK(tr_billing_cap_usage_limit(429, "{\"error\":{\"status\":\"RESOURCE_EXHAUSTED\",\"message\":\"Resource exhausted\","
                                          "\"details\":[{\"@type\":\"type.googleapis.com/google.rpc.ErrorInfo\","
                                          "\"reason\":\"INSUFFICIENT_G1_CREDITS_BALANCE\"}]}}"));
    /* a zero x-ratelimit-limit-* allowance is a billing wall: no wait or replay can succeed (omp 03a02d0926) */
    const char *zero = "429 Rate limit exceeded (x-ratelimit-limit-req-minute: 0 \xe2\x80\x94 this plan grants no allowance "
                       "for the model; switch models or upgrade the plan)";
    CHECK(tr_billing_cap_usage_limit(429, zero));
    CHECK(ai_usage_limit_text(zero, 429));
    CHECK(str_eq(mr_rate_limit_reason(zero), "QUOTA_EXHAUSTED"));
    /* a statusless gateway "stream interrupted" retries like "stream was interrupted" (omp 49543a3a3a) */
    CHECK((aie_classify_text("Gateway error: stream interrupted", 0, NULL, NULL) & AIE_TRANSIENT) != 0);
    /* LiteLLM's spent virtual key (omp bba7495658) is an account usage limit */
    const char *budget = "422 litellm.BudgetExceededError: Budget has been exceeded! Current cost: 1.2, Max budget: 1.0";
    CHECK(ai_usage_limit_text(budget, 422) && str_eq(mr_rate_limit_reason(budget), "QUOTA_EXHAUSTED"));
    CHECK(ai_budget_exceeded_text("Budget Exceeded") && ai_budget_exceeded_text("budget_exceeded"));
    CHECK(!ai_budget_exceeded_text("overbudget exceeded") && !ai_budget_exceeded_text("budget exceededly"));
    CHECK((aie_classify_text(budget, 422, NULL, NULL) & AIE_USAGE_LIMIT) != 0);
    CHECK(!ai_zero_allowance_text("x-ratelimit-limit-req-minute: 0.5"));
    CHECK(!ai_zero_allowance_text("x-ratelimit-limit-req-minute: 10"));
    CHECK(!ai_zero_allowance_text("myx-ratelimit-limit-requests: 0"));
    CHECK(ai_zero_allowance_text("X-RateLimit-Limit-Requests:0"));
    CHECK(tr_billing_cap_usage_limit(429, "OpenRouter: Insufficient credits"));
    CHECK(tr_billing_cap_usage_limit(403, "Your monthly spend limit has been reached"));
    CHECK(!tr_billing_cap_usage_limit(429, "429 You exceeded your current quota, please check your plan and billing details. For details, see: "
                                           "https://help.aliyun.com/zh/model-studio/error-code#token-limit"));
    CHECK(!tr_billing_cap_usage_limit(429, "Rate limit exceeded, too many requests"));
    CHECK(!tr_billing_cap_usage_limit(402, "A subscription is required for this endpoint"));
    CHECK(!tr_billing_cap_usage_limit(0, "503 service unavailable"));
    CHECK(!tr_billing_cap_usage_limit(0, NULL));
    /* omp 34c8e4ecb1 (rate-limit-utils.test.ts): a 402 billing failure is a usage limit, the same body on a 400 is not */
    {
        const char *muse = "Billing verification failed. Billing Issue. To use this API key, your team needs to resolve a billing "
                           "issue first. (type=billing_error param=billing_not_configured)";
        CHECK(tr_402_billing_cap_body(muse));
        CHECK(aie_is(aie_classify_text(muse, 402, NULL, NULL), AIE_USAGE_LIMIT));
        CHECK(!aie_is(aie_classify_text(muse, 400, NULL, NULL), AIE_USAGE_LIMIT));
        static const char *const structured[] = {"402 Request rejected (type=billing_error param=billing_not_configured)",
                                                 "402 Request rejected (code=billing_not_configured)",
                                                 "{\"error\":{\"message\":\"Request rejected\",\"type\":\"billing_error\"}}",
                                                 "{\"error\":{\"message\":\"Request rejected\",\"code\":\"billing_not_configured\"}}",
                                                 "billing_error", "BILLING_NOT_CONFIGURED"};
        for (size_t i = 0; i < ARRAY_LEN(structured); i++) {
            CHECK(tr_402_billing_cap_body(structured[i]));
            CHECK(aie_is(aie_classify_text(structured[i], 402, NULL, NULL), AIE_USAGE_LIMIT));
        }
        const char *credits = "402 This request requires more credits, or fewer max_tokens. You can only afford 5519.";
        CHECK(tr_402_billing_cap_body(credits) && aie_is(aie_classify_text(credits, 0, NULL, NULL), AIE_USAGE_LIMIT));
        CHECK(tr_billing_cap_usage_limit(402, credits));
        /* informative 402s stay plain failures, even with billing or credits prose */
        static const char *const informative[] = {"A subscription is required for this endpoint; your credits are unchanged",
                                                  "A subscription is required; see the billing page",
                                                  "Request rejected (type=billing_error_other)",
                                                  "A subscription is required for this endpoint"};
        for (size_t i = 0; i < ARRAY_LEN(informative); i++) {
            CHECK(!tr_402_billing_cap_body(informative[i]));
            CHECK(!aie_is(aie_classify_text(informative[i], 402, NULL, NULL), AIE_USAGE_LIMIT));
        }
        CHECK(!aie_is(aie_classify_text("402 A subscription is required for this endpoint; see the billing page", 0, NULL, NULL),
                      AIE_USAGE_LIMIT));
        CHECK(tr_402_billing_cap_body(NULL) && tr_402_billing_cap_body("402 (no body)"));
    }
    /* omp f241b9824f (error-id.test.ts): inflected stream-stall wording is a timeout, on its word boundary */
    {
        static const char *const stalls[] = {"pi-native stream stall while waiting for the next event",
                                             "Anthropic stream stalled while waiting for the next event",
                                             "Provider stream stalls while waiting for the next event",
                                             "Provider stream stalling while waiting for the next event"};
        for (size_t i = 0; i < ARRAY_LEN(stalls); i++) {
            uint32_t id = aie_classify_text(stalls[i], 0, "anthropic-messages", NULL);
            CHECK(aie_is(id, AIE_TIMEOUT) && aie_is(id, AIE_TRANSIENT) && aie_retriable(id));
        }
        CHECK(!aie_is(aie_classify_text("upstream stalled", 0, "anthropic-messages", NULL), AIE_TIMEOUT));
        /* omp 083190ae65: Vertex's 30 MB cap is a payload rejection */
        CHECK(aie_is(aie_classify_text("400 The message size (30037042 bytes) exceeds 30.000MB limit.", 400, "openai-completions", NULL),
                     AIE_PAYLOAD_REJECTED));
        /* omp 210b5c67e7: a blank 402 described as "<provider> request failed: HTTP 402 (no body)" stays opaque */
        CHECK(tr_402_billing_cap_body("openrouter request failed: HTTP 402 (no body)"));
        CHECK(aie_is(aie_classify_text("openrouter request failed: HTTP 402 (no body)", 402, "openai-completions", NULL), AIE_USAGE_LIMIT));
        /* omp 8eeb445d0f / b446583a5c: EPROTO and TLS handshake failures are transient; Cursor's ALPN refusal is not */
        CHECK(aie_is(aie_classify_text("write EPROTO 0080:error:0A000126", 0, "openai-responses", NULL), AIE_TRANSIENT));
        CHECK(aie_is(aie_classify_text("TLS handshake failed", 0, "openai-responses", NULL), AIE_TRANSIENT));
        CHECK(!aie_is(aie_classify_text("The TLS handshake did not negotiate h2 via ALPN", 0, "cursor-agent", NULL), AIE_TRANSIENT));
        CHECK(!aie_is(aie_classify_text("stream stallone", 0, "anthropic-messages", NULL), AIE_TIMEOUT));
        uint32_t denied = aie_classify_text("Anthropic stream stalled while waiting for the next event", 400, "anthropic-messages", NULL);
        CHECK(!aie_is(denied, AIE_TIMEOUT) && !aie_retriable(denied));
    }

    /* manual retry tail rules (agent-session-manual-retry.test.ts) */
    CHECK(tail_of("ucea"));   /* Esc during tool execution: errored result right before the boundary */
    CHECK(!tail_of("ucra"));  /* the tool completed; the abort only killed the next model call */
    CHECK(!tail_of("ua"));    /* abort with no tool activity */
    CHECK(tail_of("ufs"));    /* a stream that died mid-tool-call: synthetic results trail the failed turn */
    CHECK(tail_of("uceaj"));  /* a background-job result folded in after the interrupt */
    CHECK(!tail_of("ucerd")); /* a settled turn */
    CHECK(turn_end_of("ufs") == 2 && turn_end_of("ucea") == 4 && turn_end_of("uceaj") == 4);
    CHECK(turn_end_of("uf") == 2 && turn_end_of("ud") == -1 && turn_end_of("ucer") == -1);
    CHECK(turn_end_of("ufk") == -1); /* a user-invoked /skill: prompt is conversation, not a trailing delivery */
    CHECK(replay_of("ucea") == 2);   /* the failed batch, behind the aborted boundary */
    CHECK(replay_of("uce") == 2);    /* a restored context without the boundary */
    CHECK(replay_of("uceav") == 2);  /* eval snapshots go with the strip */
    CHECK(replay_of("uceaj") == -1); /* a delivery stays in context: a fresh model call instead */
    CHECK(replay_of("ufs") == -1);   /* placeholders anchor on the failed turn itself */
    CHECK(replay_of("ucra") == -1);  /* a completed call never re-runs */
    CHECK(replay_of("uCeEa") == 2 && replay_of("uCera") == -1 && replay_of("uCea") == -1);
    CHECK(replay_of("ua") == -1 && replay_of("uf") == -1);
    { /* a failed turn of its own calls is no boundary */
        json_t *own = msgs_of("uce");
        json_t *b = turn(NULL, "c");
        json_set_str(b, "stopReason", "aborted");
        json_push(own, b);
        CHECK(tr_tool_replay_start(own) == -1);
        json_free(own);
    }

    { /* a retry-fallback hop's own thinking level does not outlive it on resume (omp ca42dc150a, 4fd1985229) */
        json_t *path = json_parse_str("[{\"type\":\"model_change\",\"model\":\"p/a\"},"
                                      "{\"type\":\"thinking_level_change\",\"thinkingLevel\":\"high\"},"
                                      "{\"type\":\"model_change\",\"model\":\"p/b\",\"resolvedModelIsFallback\":true},"
                                      "{\"type\":\"thinking_level_change\",\"thinkingLevel\":\"xhigh\"}]");
        session_context_t c;
        session_build_context_for(path, &c);
        CHECK(c.thinking && !strcmp(c.thinking, "high"));
        session_context_free(&c);
        /* a level changed after the hop is kept */
        json_push(path, json_parse_str("{\"type\":\"custom\",\"customType\":\"x\"}"));
        json_push(path, json_parse_str("{\"type\":\"thinking_level_change\",\"thinkingLevel\":\"low\"}"));
        session_build_context_for(path, &c);
        CHECK(c.thinking && !strcmp(c.thinking, "low"));
        session_context_free(&c);
        json_free(path);
        /* a non-fallback model change drops the snapshot */
        path = json_parse_str("[{\"type\":\"thinking_level_change\",\"thinkingLevel\":\"high\"},"
                              "{\"type\":\"model_change\",\"model\":\"p/b\",\"resolvedModelIsFallback\":true},"
                              "{\"type\":\"model_change\",\"model\":\"p/c\"},"
                              "{\"type\":\"thinking_level_change\",\"thinkingLevel\":\"medium\"}]");
        session_build_context_for(path, &c);
        CHECK(c.thinking && !strcmp(c.thinking, "medium"));
        session_context_free(&c);
        json_free(path);
        /* a hop's entry is no saved choice: with nothing else recorded the default applies (omp 4fd1985229) */
        path = json_parse_str("[{\"type\":\"model_change\",\"model\":\"p/a\"},"
                              "{\"type\":\"model_change\",\"model\":\"p/b\",\"resolvedModelIsFallback\":true},"
                              "{\"type\":\"thinking_level_change\",\"thinkingLevel\":\"xhigh\",\"configured\":\"xhigh\"}]");
        session_build_context_for(path, &c);
        CHECK(!c.thinking && !c.thinking_configured);
        session_context_free(&c);
        /* a pick after the hop is saved */
        json_push(path, json_parse_str("{\"type\":\"thinking_level_change\",\"thinkingLevel\":\"low\"}"));
        session_build_context_for(path, &c);
        CHECK(c.thinking && !strcmp(c.thinking, "low"));
        session_context_free(&c);
        json_free(path);
    }

    /* replay-policy.ts toProviderReplayMessage: refusals dropped, provider-error placeholders lose the error text */
    {
        json_t *msgs = json_parse_str(
            "[{\"role\":\"user\",\"content\":\"hi\"},"
            "{\"role\":\"assistant\",\"stopReason\":\"error\",\"stopDetails\":{\"type\":\"refusal\"},"
            "\"errorMessage\":\"refused\",\"content\":[{\"type\":\"toolCall\",\"id\":\"c1\",\"name\":\"read\"}]},"
            "{\"role\":\"toolResult\",\"toolCallId\":\"c1\",\"toolName\":\"read\",\"isError\":true,"
            "\"content\":[{\"type\":\"text\",\"text\":\"Tool call was not executed because the provider stream ended with "
            "an error before the tool could run: refused\"}],"
            "\"details\":{\"__synthetic\":true,\"source\":\"assistant_stop_error\",\"upstreamError\":\"refused\"}},"
            "{\"role\":\"assistant\",\"stopReason\":\"error\",\"errorMessage\":\"boom\",\"content\":[]}]");
        json_t *rp = agent_provider_replay(msgs);
        CHECK(rp && json_len(rp) == 3);
        if (rp && json_len(rp) == 3) {
            CHECK(!strcmp(json_get_str(json_at(rp, 1), "role"), "toolResult"));
            CHECK(!strcmp(json_get_str(json_at(json_get(json_at(rp, 1), "content"), 0), "text"),
                          "Tool call was not executed because the provider stream ended with an error before the tool could run."));
            CHECK(!strcmp(json_get_str(json_get(json_at(rp, 1), "details"), "upstreamError"), "refused"));
            CHECK(!strcmp(json_get_str(json_at(rp, 2), "errorMessage"), "boom")); /* a plain error turn stays */
        }
        json_free(rp);
        json_t *plain = json_parse_str("[{\"role\":\"user\",\"content\":\"hi\"}]");
        CHECK(agent_provider_replay(plain) == NULL);
        json_free(plain);
        json_free(msgs);
    }

    if (fails) fprintf(stderr, "%d failure(s)\n", fails);
    return fails != 0;
}
