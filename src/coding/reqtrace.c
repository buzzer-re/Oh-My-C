/* reqtrace.c - live diagnostics of a session's main-loop provider requests (see reqtrace.h). */
#include "coding/reqtrace.h"

#include "net/http.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>

/* RATE_WINDOW_S: seconds of frame-rate history a trace keeps */
#define RATE_WINDOW_S 60
/* SILENCE_WARN_MS: silence from which the line warns */
#define SILENCE_WARN_MS 30000
/* SLOW_FIRST_TOKEN_MS: first-token wait a settled reply's note reports */
#define SLOW_FIRST_TOKEN_MS 60000
/* RATE_SECONDS: seconds of event rate the details chart */
#define RATE_SECONDS 30

typedef struct {
    int64_t at, delay_ms;
    int attempt, max_attempts, status;
    char *reason;
} retry_t;

struct reqtrace {
    pthread_mutex_t mu;
    atomic_int refs;
    int id;
    char *provider, *model, *host;
    int64_t started_at;
    VEC(retry_t) retries;
    /* the current attempt's response */
    bool has_response;
    int64_t resp_at;
    int status;
    bool websocket;
    char *request_id;
    strvec_t hnames, hvalues; /* lowercased names, without set-cookie */
    int64_t first_frame_at, last_frame_at, last_ping_at; /* 0: none */
    char *last_event;
    int64_t frames, pings, chars, longest_gap;
    int64_t ended_at; /* 0: live */
    volatile sig_atomic_t stall;
    uint32_t rate[RATE_WINDOW_S];
    int64_t rate_second;
    ai_observer_t obs;
};

static atomic_int g_trace_seq;

/* ---------- rows ---------- */

void rt_row_free(rt_row_t *r) {
    for (size_t i = 0; i < r->n; i++) free(r->v[i].t);
    vec_free(r);
}

void rt_rows_free(rt_rows_t *r) {
    for (size_t i = 0; i < r->n; i++) rt_row_free(&r->v[i]);
    vec_free(r);
}

char *rt_row_text(const rt_row_t *r) {
    sb_t b = SB_INIT;
    for (size_t i = 0; i < r->n; i++) sb_append(&b, r->v[i].t);
    return sb_detach(&b);
}

static void span(rt_row_t *r, rt_tone_t s, char *owned) { vec_push(r, ((rt_span_t){owned, s})); }

static void one_span_row(rt_rows_t *rows, rt_tone_t s, char *owned) {
    rt_row_t r = {0};
    span(&r, s, owned);
    vec_push(rows, r);
}

/* pi-utils formatNumber */
static char *format_number(int64_t v) {
    char buf[32];
    double d = (double)v;
    if (v < 1000) snprintf(buf, sizeof buf, "%lld", (long long)v);
    else if (v < 10000) snprintf(buf, sizeof buf, "%.1fK", d / 1e3);
    else if (v < 1000000) snprintf(buf, sizeof buf, "%.0fK", d / 1e3);
    else if (v < 10000000) snprintf(buf, sizeof buf, "%.1fM", d / 1e6);
    else if (v < 1000000000) snprintf(buf, sizeof buf, "%.0fM", d / 1e6);
    else snprintf(buf, sizeof buf, "%.1fB", d / 1e9);
    char *dot = strstr(buf, ".0");
    if (dot && !isdigit((unsigned char)dot[2])) memmove(dot, dot + 2, strlen(dot + 2) + 1);
    return xstrdup(buf);
}

/* pi-utils formatBytes */
static char *format_bytes(int64_t b) {
    if (b < 1024) return xasprintf("%lldB", (long long)b);
    if (b < 1024 * 1024) return xasprintf("%.1fKB", (double)b / 1024.0);
    if (b < 1024LL * 1024 * 1024) return xasprintf("%.1fMB", (double)b / (1024.0 * 1024.0));
    return xasprintf("%.1fGB", (double)b / (1024.0 * 1024.0 * 1024.0));
}

/* ticking: whole seconds under a minute (a ticking counter must not flicker tenths), else the compact duration */
static char *ticking(int64_t ms) {
    if (ms < 60000) return xasprintf("%llds", (long long)MAX((int64_t)0, ms / 1000));
    return ai_format_duration(ms);
}

/* `retry 3/10`: the retry's number, out of the retries the provider allows when it bounds them */
static char *retry_count(const retry_t *r) {
    return r->max_attempts > 0 ? xasprintf("retry %d/%d", r->attempt, r->max_attempts - 1) : xasprintf("retry %d", r->attempt);
}

/* what failed: the HTTP status, else the failure text */
static char *retry_cause(const retry_t *r) {
    if (r->status > 0) return xasprintf("%d", r->status);
    return xstrdup(r->reason ? r->reason : "failed");
}

/* ---------- trace ---------- */

static char *host_of(const char *base_url) {
    url_t u;
    if (!base_url || !*base_url || url_parse(base_url, &u) != 0) return NULL;
    bool def = (str_eq(u.scheme, "https") && u.port == 443) || (str_eq(u.scheme, "http") && u.port == 80) ||
               (str_eq(u.scheme, "wss") && u.port == 443) || (str_eq(u.scheme, "ws") && u.port == 80);
    char *h = !u.host || !*u.host ? NULL : def || u.port <= 0 ? xstrdup(u.host) : xasprintf("%s:%d", u.host, u.port);
    url_free(&u);
    return h;
}

/* the open silence starts at the latest data frame, or the headers when no frame followed them (locked) */
static int64_t silent_since(const reqtrace_t *t) { return t->last_frame_at ? t->last_frame_at : t->has_response ? t->resp_at : 0; }

static int64_t longest_silence(const reqtrace_t *t, int64_t now) {
    int64_t since = silent_since(t);
    int64_t open = since ? (t->ended_at ? t->ended_at : now) - since : 0;
    return MAX(t->longest_gap, open);
}

static int64_t attempt_started(const reqtrace_t *t) {
    if (!t->retries.n) return t->started_at;
    const retry_t *r = &t->retries.v[t->retries.n - 1];
    return r->at + r->delay_ms;
}

static void on_response(void *ud, int status, const http_headers_t *h, bool websocket) {
    reqtrace_t *t = ud;
    pthread_mutex_lock(&t->mu);
    if (!t->ended_at) {
        t->has_response = true;
        t->resp_at = now_ms();
        t->status = status;
        t->websocket = websocket;
        strvec_free(&t->hnames);
        strvec_free(&t->hvalues);
        free(t->request_id);
        t->request_id = NULL;
        for (size_t i = 0; h && i < h->n; i++) {
            char *k = xstrdup(h->v[i].name);
            for (char *p = k; *p; p++) *p = (char)tolower((unsigned char)*p);
            if (str_eq(k, "set-cookie")) {
                free(k);
                continue;
            }
            size_t at = t->hnames.n;
            for (size_t j = 0; j < t->hnames.n; j++)
                if (str_eq(t->hnames.v[j], k)) at = j;
            if (at < t->hnames.n) {
                free(k);
                free(t->hvalues.v[at]);
                t->hvalues.v[at] = xstrdup(h->v[i].value);
            } else {
                strvec_push_own(&t->hnames, k);
                strvec_push(&t->hvalues, h->v[i].value);
            }
        }
        /* the providers' requestId: Anthropic's `request-id`, the OpenAI family's `x-request-id` */
        const char *rid = h ? http_headers_get(h, "request-id") : NULL;
        if (!rid && h) rid = http_headers_get(h, "x-request-id");
        if (rid && *rid) t->request_id = xstrdup(rid);
        /* a fetch Response's headers iterate sorted by name */
        for (size_t i = 1; i < t->hnames.n; i++)
            for (size_t j = i; j > 0 && strcmp(t->hnames.v[j - 1], t->hnames.v[j]) > 0; j--) {
                char *n = t->hnames.v[j], *v = t->hvalues.v[j];
                t->hnames.v[j] = t->hnames.v[j - 1], t->hvalues.v[j] = t->hvalues.v[j - 1];
                t->hnames.v[j - 1] = n, t->hvalues.v[j - 1] = v;
            }
    }
    pthread_mutex_unlock(&t->mu);
}

static void count_frame(reqtrace_t *t, int64_t now) {
    int64_t second = now / 1000;
    int64_t elapsed = second - t->rate_second;
    if (elapsed > 0) {
        for (int64_t step = 1; step <= MIN(elapsed, (int64_t)RATE_WINDOW_S); step++)
            t->rate[(t->rate_second + step) % RATE_WINDOW_S] = 0;
        t->rate_second = second;
    }
    t->rate[second % RATE_WINDOW_S]++;
}

static void on_frame(void *ud, const char *event, size_t data_len, const char *comment) {
    reqtrace_t *t = ud;
    pthread_mutex_lock(&t->mu);
    if (!t->ended_at) {
        int64_t now = now_ms();
        t->chars += (int64_t)data_len;
        /* Anthropic's `ping` events and SSE keep-alive comments hold the socket open without data */
        if (comment || str_eq(event, "ping")) {
            t->pings++;
            t->last_ping_at = now;
        } else {
            t->frames++;
            free(t->last_event);
            t->last_event = event ? xstrdup(event) : NULL;
            count_frame(t, now);
            int64_t last = t->last_frame_at;
            t->last_frame_at = now;
            if (!last) t->first_frame_at = now;
            else t->longest_gap = MAX(t->longest_gap, now - last);
        }
    }
    pthread_mutex_unlock(&t->mu);
}

static void on_retry(void *ud, const ai_provider_retry_t *r) {
    reqtrace_t *t = ud;
    pthread_mutex_lock(&t->mu);
    if (!t->ended_at) {
        /* the failed attempt's last silence counts; the next attempt starts clean */
        int64_t since = silent_since(t);
        if (since) t->longest_gap = MAX(t->longest_gap, r->at - since);
        vec_push(&t->retries, ((retry_t){r->at, r->delay_ms, r->attempt, r->max_attempts, r->status,
                                        r->reason ? xstrdup(r->reason) : NULL}));
        t->has_response = false;
        t->first_frame_at = t->last_frame_at = t->last_ping_at = 0;
    }
    pthread_mutex_unlock(&t->mu);
}

static reqtrace_t *trace_new(const ai_model_t *m) {
    reqtrace_t *t = xcalloc(1, sizeof *t);
    pthread_mutex_init(&t->mu, NULL);
    atomic_init(&t->refs, 1);
    t->id = atomic_fetch_add(&g_trace_seq, 1) + 1;
    t->provider = xstrdup(m && m->provider ? m->provider : "");
    t->model = xstrdup(m && m->id ? m->id : "");
    t->host = host_of(m ? m->base_url : NULL);
    t->started_at = now_ms();
    t->rate_second = t->started_at / 1000;
    t->obs = (ai_observer_t){.on_response = on_response, .on_frame = on_frame, .on_retry = on_retry, .ud = t, .stall = &t->stall};
    return t;
}

reqtrace_t *reqtrace_ref(reqtrace_t *t) {
    if (t) atomic_fetch_add(&t->refs, 1);
    return t;
}

void reqtrace_unref(reqtrace_t *t) {
    if (!t || atomic_fetch_sub(&t->refs, 1) != 1) return;
    for (size_t i = 0; i < t->retries.n; i++) free(t->retries.v[i].reason);
    vec_free(&t->retries);
    strvec_free(&t->hnames);
    strvec_free(&t->hvalues);
    free(t->request_id);
    free(t->last_event);
    free(t->provider);
    free(t->model);
    free(t->host);
    pthread_mutex_destroy(&t->mu);
    free(t);
}

const ai_observer_t *reqtrace_observer(reqtrace_t *t) { return &t->obs; }

bool reqtrace_ended(reqtrace_t *t) {
    pthread_mutex_lock(&t->mu);
    bool e = t->ended_at != 0;
    pthread_mutex_unlock(&t->mu);
    return e;
}

static void trace_end(reqtrace_t *t) {
    pthread_mutex_lock(&t->mu);
    if (!t->ended_at) t->ended_at = now_ms();
    pthread_mutex_unlock(&t->mu);
}

bool reqtrace_restart(reqtrace_t *t) {
    pthread_mutex_lock(&t->mu);
    bool ok = !t->ended_at && !t->stall;
    if (ok) t->stall = 1;
    pthread_mutex_unlock(&t->mu);
    return ok;
}

/* ---------- the line (request-line.tsx) ---------- */

typedef enum { PH_ENDED, PH_RESTARTING, PH_RETRYING, PH_SENT, PH_WAITING, PH_RECEIVING, PH_SILENT } phase_kind_t;
typedef struct {
    phase_kind_t kind;
    int64_t ms;      /* ended: ago; retrying: remaining; sent / waiting: since; silent: silence */
    int64_t ping_ago; /* silent: -1 when no ping since the last frame */
    int attempt;
    const retry_t *retry;
} phase_t;

static phase_t request_phase(const reqtrace_t *t, int64_t now) {
    phase_t p = {.ping_ago = -1};
    if (t->ended_at) return (phase_t){.kind = PH_ENDED, .ms = now - t->ended_at, .ping_ago = -1};
    if (t->stall) return (phase_t){.kind = PH_RESTARTING, .ping_ago = -1};
    const retry_t *r = t->retries.n ? &t->retries.v[t->retries.n - 1] : NULL;
    if (r && now < r->at + r->delay_ms) return (phase_t){.kind = PH_RETRYING, .ms = r->at + r->delay_ms - now, .ping_ago = -1, .retry = r};
    if (!t->last_frame_at) {
        if (t->has_response) return (phase_t){.kind = PH_WAITING, .ms = now - t->resp_at, .ping_ago = -1};
        return (phase_t){.kind = PH_SENT, .ms = now - attempt_started(t), .ping_ago = -1, .attempt = (int)t->retries.n + 1};
    }
    int64_t silence = now - t->last_frame_at;
    if (silence < REQTRACE_LINE_DELAY_MS) {
        p.kind = PH_RECEIVING;
        return p;
    }
    p.kind = PH_SILENT;
    p.ms = silence;
    if (t->last_ping_at && t->last_ping_at > t->last_frame_at) p.ping_ago = now - t->last_ping_at;
    return p;
}

/* headRow: the phase (provider and model moved to the first detail row, omp b7b95a5d88), in its tone (phaseTone) */
static void head_row(const reqtrace_t *t, const phase_t *p, rt_row_t *row) {
    char *text = NULL, *a = NULL, *b = NULL;
    rt_tone_t tone = RT_MUTED;
    switch (p->kind) {
    case PH_ENDED:
        a = ticking(p->ms);
        text = xasprintf("ended %s ago", a);
        break;
    case PH_RESTARTING:
        text = xstrdup("aborting to retry\xe2\x80\xa6");
        tone = RT_WARNING;
        break;
    case PH_RETRYING: {
        char *cause = retry_cause(p->retry), *count = retry_count(p->retry);
        a = ticking(p->ms);
        text = xasprintf("%s \xc2\xb7 %s in %s", cause, count, a);
        free(cause);
        free(count);
        tone = RT_WARNING;
        break;
    }
    case PH_SENT:
        a = ticking(p->ms);
        b = p->attempt > 1 ? xasprintf("attempt %d \xc2\xb7 ", p->attempt) : xstrdup("");
        text = xasprintf("%swaiting for a response %s", b, a);
        break;
    case PH_WAITING:
        a = ticking(p->ms);
        text = xasprintf("%d \xc2\xb7 waiting for the first event %s", t->status, a);
        break;
    case PH_RECEIVING:
        a = format_number(t->frames);
        text = xasprintf("receiving \xc2\xb7 %s %s", a, t->frames == 1 ? "event" : "events");
        break;
    case PH_SILENT:
        a = ticking(p->ms);
        if (p->ping_ago >= 0) {
            char *ping = ticking(p->ping_ago);
            b = xasprintf(" \xc2\xb7 ping %s ago", ping);
            free(ping);
        }
        text = xasprintf("no data %s%s", a, b ? b : "");
        if (p->ms >= SILENCE_WARN_MS) tone = RT_WARNING;
        break;
    }
    free(a);
    free(b);
    span(row, tone, text);
}

/* sparkline: one row of eighth blocks, one per value (max: the largest value) */
static char *sparkline(const uint32_t *values, int n) {
    static const char *const LEVELS[] = {"\xe2\x96\x81", "\xe2\x96\x82", "\xe2\x96\x83", "\xe2\x96\x84",
                                         "\xe2\x96\x85", "\xe2\x96\x86", "\xe2\x96\x87", "\xe2\x96\x88"};
    uint32_t max = 0;
    for (int i = 0; i < n; i++) max = MAX(max, values[i]);
    sb_t b = SB_INIT;
    for (int i = 0; i < n; i++) {
        double f = max > 0 ? MIN(1.0, (double)values[i] / (double)max) : 0;
        int level = (int)MIN(7.0, MAX(0.0, floor(f * 8)));
        sb_append(&b, LEVELS[level]);
    }
    return sb_detach(&b);
}

/* rate(seconds, now): frames per second over the last `seconds` whole seconds, oldest first */
static void trace_rate(const reqtrace_t *t, int seconds, int64_t now, uint32_t *out) {
    int64_t newest = (t->ended_at ? t->ended_at : now) / 1000;
    int k = 0;
    for (int64_t second = newest - MIN(seconds, RATE_WINDOW_S) + 1; second <= newest; second++) {
        bool held = second <= t->rate_second && second > t->rate_second - RATE_WINDOW_S;
        out[k++] = held ? t->rate[second % RATE_WINDOW_S] : 0;
    }
}

static void join_push(strvec_t *parts, char *owned) { strvec_push_own(parts, owned); }

static char *join_dot(strvec_t *parts) {
    char *s = strvec_join(parts, " \xc2\xb7 ");
    strvec_free(parts);
    return s;
}

/* detailRows: provider, model and endpoint, request id, timeline, event rate, counters, retries */
static void detail_rows(const reqtrace_t *t, int64_t now, rt_rows_t *rows) {
    strvec_t ep = {0};
    strvec_push(&ep, t->provider);
    strvec_push(&ep, t->model);
    if (t->host) strvec_push(&ep, t->host);
    if (t->has_response) strvec_push(&ep, t->websocket ? "WebSocket" : "HTTP");
    join_push(&ep, xasprintf("attempt %zu", t->retries.n + 1));
    one_span_row(rows, RT_MUTED, join_dot(&ep));
    if (t->has_response && t->request_id) one_span_row(rows, RT_MUTED, xasprintf("request %s", t->request_id));
    strvec_t tl = {0};
    char *d;
    if (!t->ended_at) {
        d = ticking(now - t->started_at);
        join_push(&tl, xasprintf("sent %s ago", d));
    } else {
        d = ai_format_duration(t->ended_at - t->started_at);
        join_push(&tl, xasprintf("took %s", d));
    }
    free(d);
    if (t->has_response) {
        d = ai_format_duration(t->resp_at - attempt_started(t));
        join_push(&tl, xasprintf("headers +%s (%d)", d, t->status));
        free(d);
    }
    if (t->first_frame_at) {
        d = ai_format_duration(t->first_frame_at - (t->has_response ? t->resp_at : attempt_started(t)));
        join_push(&tl, xasprintf("first event +%s", d));
        free(d);
    }
    if (t->last_frame_at && !t->ended_at) {
        d = ticking(now - t->last_frame_at);
        join_push(&tl, xasprintf("last event %s ago", d));
        free(d);
    }
    one_span_row(rows, RT_MUTED, join_dot(&tl));
    if (t->frames > 0) {
        uint32_t rate[RATE_SECONDS];
        trace_rate(t, RATE_SECONDS, now, rate);
        rt_row_t r = {0};
        span(&r, RT_DIM, xstrdup("events/s "));
        span(&r, RT_ACCENT, sparkline(rate, RATE_SECONDS));
        vec_push(rows, r);
    }
    strvec_t counts = {0};
    char *n = format_number(t->frames);
    join_push(&counts, xasprintf("%s %s", n, t->frames == 1 ? "event" : "events"));
    free(n);
    join_push(&counts, format_bytes(t->chars));
    n = format_number(t->pings);
    join_push(&counts, xasprintf("%s %s", n, t->pings == 1 ? "ping" : "pings"));
    free(n);
    if (t->last_event && *t->last_event) join_push(&counts, xasprintf("last %s", t->last_event));
    one_span_row(rows, RT_MUTED, join_dot(&counts));
    for (size_t i = 0; i < t->retries.n; i++) {
        const retry_t *r = &t->retries.v[i];
        char *count = retry_count(r), *cause = retry_cause(r), *waited = ai_format_duration(r->delay_ms);
        bool reason = r->reason && r->status > 0;
        one_span_row(rows, RT_WARNING,
                     xasprintf("%s \xc2\xb7 %s%s%s \xc2\xb7 waited %s", count, cause, reason ? " " : "", reason ? r->reason : "", waited));
        free(count);
        free(cause);
        free(waited);
    }
}

bool reqtrace_line(reqtrace_t *t, bool content, int64_t now, rt_row_t *head, rt_rows_t *details) {
    pthread_mutex_lock(&t->mu);
    bool shown = false;
    if (!t->ended_at) {
        phase_t p = request_phase(t, now);
        bool due = now - t->started_at >= REQTRACE_LINE_DELAY_MS;
        bool quiet = !content || p.kind != PH_RECEIVING;
        shown = due && quiet;
        if (shown) {
            if (head) head_row(t, &p, head);
            if (details) detail_rows(t, now, details);
        }
    }
    pthread_mutex_unlock(&t->mu);
    return shown;
}

void reqtrace_report_rows(reqtrace_t *t, int64_t now, rt_rows_t *out) {
    pthread_mutex_lock(&t->mu);
    phase_t p = request_phase(t, now);
    rt_row_t head = {0};
    head_row(t, &p, &head);
    vec_push(out, head);
    char *iso = iso8601_from_ms(t->started_at);
    one_span_row(out, RT_MUTED, xasprintf("sent at %s", iso));
    free(iso);
    detail_rows(t, t->ended_at ? t->ended_at : now, out);
    if (t->has_response) {
        one_span_row(out, RT_DIM, xstrdup("response headers"));
        for (size_t i = 0; i < t->hnames.n; i++)
            one_span_row(out, RT_MUTED, xasprintf("  %s: %s", t->hnames.v[i], t->hvalues.v[i]));
    }
    pthread_mutex_unlock(&t->mu);
}

char *reqtrace_note(const json_t *msg) {
    strvec_t parts = {0};
    const json_t *retries = json_get_arr(msg, "providerRetries");
    size_t n = json_len(retries);
    if (n) {
        const json_t *last = json_at(retries, n - 1);
        retry_t r = {.status = (int)json_get_int(last, "status", 0), .reason = (char *)json_get_str(last, "reason")};
        char *cause = retry_cause(&r);
        join_push(&parts, xasprintf("%zu provider %s (%s)", n, n == 1 ? "retry" : "retries", cause));
        free(cause);
    }
    const json_t *ttft = json_get(msg, "ttft");
    if (json_is_num(ttft) && json_get_num(msg, "ttft", 0) >= SLOW_FIRST_TOKEN_MS) {
        char *d = ai_format_duration((int64_t)json_get_num(msg, "ttft", 0));
        join_push(&parts, xasprintf("first token after %s", d));
        free(d);
    }
    const json_t *sil = json_get(msg, "longestSilenceMs");
    if (json_is_num(sil) && json_get_num(msg, "longestSilenceMs", 0) >= REQTRACE_SILENCE_RECORD_MS) {
        char *d = ai_format_duration((int64_t)json_get_num(msg, "longestSilenceMs", 0));
        join_push(&parts, xasprintf("stream silent %s", d));
        free(d);
    }
    if (!parts.n) return NULL;
    return join_dot(&parts);
}

/* ---------- monitor ---------- */

typedef struct {
    reqmon_listener_fn fn;
    void *ud;
} listener_t;

struct reqmon {
    pthread_mutex_t mu;
    reqtrace_t *live, *last; /* each holds a reference */
    VEC(listener_t) listeners;
};

reqmon_t *reqmon_new(void) {
    reqmon_t *m = xcalloc(1, sizeof *m);
    pthread_mutex_init(&m->mu, NULL);
    return m;
}

void reqmon_free(reqmon_t *m) {
    if (!m) return;
    reqmon_release(m);
    reqtrace_unref(m->last);
    vec_free(&m->listeners);
    pthread_mutex_destroy(&m->mu);
    free(m);
}

reqtrace_t *reqmon_begin(reqmon_t *m, const ai_model_t *model) {
    reqtrace_t *t = trace_new(model);
    pthread_mutex_lock(&m->mu);
    reqtrace_t *old = m->live;
    m->live = reqtrace_ref(t);
    reqtrace_unref(m->last);
    m->last = t;
    size_t n = m->listeners.n;
    listener_t *ls = n ? xmalloc(n * sizeof *ls) : NULL;
    if (n) memcpy(ls, m->listeners.v, n * sizeof *ls);
    pthread_mutex_unlock(&m->mu);
    if (old) {
        trace_end(old);
        reqtrace_unref(old);
    }
    for (size_t i = 0; i < n; i++) ls[i].fn(ls[i].ud, t);
    free(ls);
    return t;
}

void reqmon_finish(reqmon_t *m, json_t *msg) {
    pthread_mutex_lock(&m->mu);
    reqtrace_t *t = m->live;
    m->live = NULL;
    pthread_mutex_unlock(&m->mu);
    if (!t) return; /* a reply no request produced */
    trace_end(t);
    pthread_mutex_lock(&t->mu);
    if (t->retries.n && msg) {
        json_t *arr = json_arr();
        for (size_t i = 0; i < t->retries.n; i++) {
            const retry_t *r = &t->retries.v[i];
            json_t *o = json_obj();
            json_set_int(o, "attempt", r->attempt);
            if (r->max_attempts > 0) json_set_int(o, "maxAttempts", r->max_attempts);
            if (r->status > 0) json_set_int(o, "status", r->status);
            if (r->reason) json_set_str(o, "reason", r->reason);
            json_set_int(o, "delayMs", r->delay_ms);
            json_set_int(o, "at", r->at);
            json_push(arr, o);
        }
        json_set(msg, "providerRetries", arr);
    }
    int64_t silence = longest_silence(t, t->ended_at);
    if (msg && silence >= REQTRACE_SILENCE_RECORD_MS) json_set_int(msg, "longestSilenceMs", silence);
    pthread_mutex_unlock(&t->mu);
    reqtrace_unref(t);
}

void reqmon_release(reqmon_t *m) {
    pthread_mutex_lock(&m->mu);
    reqtrace_t *t = m->live;
    m->live = NULL;
    pthread_mutex_unlock(&m->mu);
    if (!t) return;
    trace_end(t);
    reqtrace_unref(t);
}

reqtrace_t *reqmon_live(reqmon_t *m) {
    pthread_mutex_lock(&m->mu);
    reqtrace_t *t = reqtrace_ref(m->live);
    pthread_mutex_unlock(&m->mu);
    return t;
}

reqtrace_t *reqmon_last(reqmon_t *m) {
    pthread_mutex_lock(&m->mu);
    reqtrace_t *t = reqtrace_ref(m->last);
    pthread_mutex_unlock(&m->mu);
    return t;
}

void reqmon_subscribe(reqmon_t *m, reqmon_listener_fn fn, void *ud) {
    pthread_mutex_lock(&m->mu);
    vec_push(&m->listeners, ((listener_t){fn, ud}));
    pthread_mutex_unlock(&m->mu);
}

void reqmon_unsubscribe(reqmon_t *m, reqmon_listener_fn fn, void *ud) {
    pthread_mutex_lock(&m->mu);
    for (size_t i = 0; i < m->listeners.n; i++) {
        if (m->listeners.v[i].fn != fn || m->listeners.v[i].ud != ud) continue;
        memmove(&m->listeners.v[i], &m->listeners.v[i + 1], (m->listeners.n - i - 1) * sizeof *m->listeners.v);
        m->listeners.n--;
        break;
    }
    pthread_mutex_unlock(&m->mu);
}
