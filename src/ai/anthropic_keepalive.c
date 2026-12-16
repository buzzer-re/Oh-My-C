/* anthropic_keepalive.c - prompt-cache keepalive senders (see anthropic_keepalive.h). One detached thread per armed
 * session ticks every 30 s; a stopped or replaced sender's thread notices at its next wake and exits. */
#include "ai/anthropic_keepalive.h"

#include "core/core.h"

#include <pthread.h>
#include <time.h>

#define TOUCH_INTERVAL_MS 30000
#define TOUCH_TIMEOUT_MS 10000
#define ACTIVITY_WINDOW_MS (60LL * 60000)
#define RECORD_LIFETIME_MS (5LL * 60000)
#define NOT_FOUND_LIMIT 3
#define FAILURE_LIMIT 3
#define FAILURE_COOLDOWN_MS (60LL * 60000)
#define CACHE_TOUCH_BETAS "oauth-2025-04-20,cache-keepalive-2026-09-03"

typedef struct sender {
    char *session, *request_id, *url;
    http_headers_t headers;
    bool stream_open, stopped;
    int64_t renewed_at, skip_until;
    int not_found;
    int refs; /* the map entry and the thread */
    struct sender *next;
} sender_t;

typedef struct activity {
    char *session;
    int64_t at;
    struct activity *next;
} activity_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static sender_t *g_senders;
static activity_t *g_activity;
static int g_failures;
static int64_t g_refused_until; /* INT64_MAX: refused for the process */

bool anthropic_keepalive_available(void) {
    pthread_mutex_lock(&g_mu);
    bool ok = now_ms() >= g_refused_until;
    pthread_mutex_unlock(&g_mu);
    return ok;
}

static void note_locked(const char *session) {
    for (activity_t *a = g_activity; a; a = a->next)
        if (!strcmp(a->session, session)) {
            a->at = now_ms();
            return;
        }
    activity_t *a = xcalloc(1, sizeof *a);
    a->session = xstrdup(session);
    a->at = now_ms();
    a->next = g_activity;
    g_activity = a;
}

static int64_t last_activity_locked(const char *session) {
    for (activity_t *a = g_activity; a; a = a->next)
        if (!strcmp(a->session, session)) return a->at;
    return 0;
}

void anthropic_keepalive_note_activity(const char *session_id) {
    if (!session_id || !*session_id) return;
    pthread_mutex_lock(&g_mu);
    note_locked(session_id);
    pthread_mutex_unlock(&g_mu);
}

static void sender_release_locked(sender_t *s) {
    if (--s->refs > 0) return;
    free(s->session);
    free(s->request_id);
    free(s->url);
    http_headers_free(&s->headers);
    free(s);
}

/* unlink and mark stopped (g_mu held) */
static void stop_locked(const char *session) {
    for (sender_t **p = &g_senders; *p; p = &(*p)->next)
        if (!strcmp((*p)->session, session)) {
            sender_t *s = *p;
            *p = s->next;
            s->stopped = true;
            pthread_cond_broadcast(&g_cv);
            sender_release_locked(s);
            return;
        }
}

int64_t anthropic_keepalive_held_until(const char *session_id, const char *request_id) {
    if (!session_id || !request_id) return 0;
    int64_t until = 0;
    pthread_mutex_lock(&g_mu);
    for (sender_t *s = g_senders; s; s = s->next)
        if (!strcmp(s->session, session_id)) {
            if (!strcmp(s->request_id, request_id)) until = s->renewed_at + RECORD_LIFETIME_MS;
            break;
        }
    pthread_mutex_unlock(&g_mu);
    return until;
}

void anthropic_keepalive_stop(const char *session_id) {
    if (!session_id) return;
    pthread_mutex_lock(&g_mu);
    stop_locked(session_id);
    pthread_mutex_unlock(&g_mu);
}

/* onTouchFailure (g_mu held); true when the sender stops */
static bool touch_failed_locked(sender_t *s, int status) {
    LOGD("anthropic cache keepalive: touch failed: request=%s status=%d", s->request_id, status);
    if (status == 400 || status == 403) { /* the route refuses this login: no more beta for this process */
        g_refused_until = INT64_MAX;
        return true;
    }
    if (status == 404) /* the record may not exist until the response settles */
        return !s->stream_open && ++s->not_found >= NOT_FOUND_LIMIT;
    s->skip_until = now_ms() + TOUCH_INTERVAL_MS * 3 / 2;
    if (++g_failures >= FAILURE_LIMIT) {
        g_refused_until = now_ms() + FAILURE_COOLDOWN_MS;
        g_failures = 0;
        return true;
    }
    return false;
}

static void *sender_main(void *arg) {
    sender_t *s = arg;
    pthread_mutex_lock(&g_mu);
    for (;;) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += TOUCH_INTERVAL_MS / 1000;
        while (!s->stopped && pthread_cond_timedwait(&g_cv, &g_mu, &ts) == 0) {
        }
        if (s->stopped) break;
        int64_t now = now_ms();
        if (now < g_refused_until || (!s->stream_open && now - s->renewed_at >= RECORD_LIFETIME_MS - TOUCH_TIMEOUT_MS)) {
            LOGD("anthropic cache keepalive: record lapsed: request=%s", s->request_id);
            stop_locked(s->session);
            break;
        }
        if (now < s->skip_until || now - last_activity_locked(s->session) > ACTIVITY_WINDOW_MS) continue;
        char *body = xasprintf("{\"request_id\":\"%s\"}", s->request_id);
        pthread_mutex_unlock(&g_mu);
        http_resp_t r = {0};
        http_req_t q = {.method = "POST", .url = s->url, .headers = &s->headers, .body = body, .body_len = strlen(body),
                        .timeout_ms = TOUCH_TIMEOUT_MS, .connect_timeout_ms = TOUCH_TIMEOUT_MS, .max_body = 1 << 20};
        int rc = http_request(&q, &r);
        free(body);
        pthread_mutex_lock(&g_mu);
        bool ok = rc == 0 && !r.error && r.status >= 200 && r.status < 300;
        int status = rc == 0 && !r.error ? r.status : 0;
        http_resp_free(&r);
        if (s->stopped) break;
        if (ok) {
            s->renewed_at = now_ms();
            s->not_found = 0;
            g_failures = 0;
        } else if (touch_failed_locked(s, status)) {
            stop_locked(s->session);
            break;
        }
    }
    sender_release_locked(s);
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

void anthropic_keepalive_arm(const char *session_id, const char *request_id, const char *touch_url, const http_headers_t *headers) {
    if (!session_id || !request_id || !touch_url) return;
    sender_t *s = xcalloc(1, sizeof *s);
    s->session = xstrdup(session_id);
    s->request_id = xstrdup(request_id);
    s->url = xstrdup(touch_url);
    for (size_t i = 0; headers && i < headers->n; i++) http_headers_set(&s->headers, headers->v[i].name, headers->v[i].value);
    http_headers_set(&s->headers, "anthropic-beta", CACHE_TOUCH_BETAS);
    http_headers_set(&s->headers, "Content-Type", "application/json");
    http_headers_set(&s->headers, "Accept", "application/json");
    s->stream_open = true;
    s->renewed_at = now_ms();
    s->refs = 2;
    pthread_mutex_lock(&g_mu);
    stop_locked(session_id);
    note_locked(session_id);
    s->next = g_senders;
    g_senders = s;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, sender_main, s) != 0) {
        s->refs--;
        stop_locked(session_id);
    }
    pthread_attr_destroy(&attr);
    pthread_mutex_unlock(&g_mu);
    LOGD("anthropic cache keepalive: armed: request=%s", request_id);
}

void anthropic_keepalive_settle(const char *session_id, const char *request_id) {
    if (!session_id || !request_id) return;
    pthread_mutex_lock(&g_mu);
    for (sender_t *s = g_senders; s; s = s->next)
        if (!strcmp(s->session, session_id) && !strcmp(s->request_id, request_id)) {
            s->stream_open = false;
            s->renewed_at = now_ms();
            note_locked(session_id);
            break;
        }
    pthread_mutex_unlock(&g_mu);
}
