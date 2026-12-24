/* detclock.c - test-only LD_PRELOAD shim for bytediff.sh: the wall clock stands still and random bytes repeat, so two runs of
 * omc draw the same tips, ids, times and spinner frames. The monotonic clock, which timers run on, is untouched. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/random.h>
#include <sys/time.h>
#include <time.h>

#define FROZEN 1798000000 /* 2026-12-22 */

static int real_gettime(clockid_t id, struct timespec *ts) {
    static int (*fn)(clockid_t, struct timespec *);
    if (!fn) fn = (int (*)(clockid_t, struct timespec *))dlsym(RTLD_NEXT, "clock_gettime");
    return fn(id, ts);
}

int clock_gettime(clockid_t id, struct timespec *ts) {
    if (id != CLOCK_REALTIME) return real_gettime(id, ts);
    ts->tv_sec = FROZEN;
    ts->tv_nsec = 0;
    return 0;
}

int gettimeofday(struct timeval *restrict tv, void *restrict tz) {
    tv->tv_sec = FROZEN;
    tv->tv_usec = 0;
    return 0;
}

time_t time(time_t *t) {
    if (t) *t = FROZEN;
    return FROZEN;
}

/* deadlines are computed from the frozen clock: move them to the real one */
int pthread_cond_timedwait(pthread_cond_t *restrict c, pthread_mutex_t *restrict m, const struct timespec *restrict abstime) {
    static int (*fn)(pthread_cond_t *restrict, pthread_mutex_t *restrict, const struct timespec *restrict);
    if (!fn) fn = (int (*)(pthread_cond_t *restrict, pthread_mutex_t *restrict, const struct timespec *restrict))dlsym(RTLD_NEXT, "pthread_cond_timedwait");
    struct timespec now, at;
    real_gettime(CLOCK_REALTIME, &now);
    at.tv_sec = now.tv_sec + (abstime->tv_sec - FROZEN);
    at.tv_nsec = now.tv_nsec + abstime->tv_nsec;
    if (at.tv_nsec >= 1000000000) at.tv_sec++, at.tv_nsec -= 1000000000;
    return fn(c, m, &at);
}

ssize_t getrandom(void *buf, size_t n, unsigned flags) {
    static uint32_t state = 1; /* threads may interleave: each draw differs anyway */
    unsigned char *p = buf;
    for (size_t i = 0; i < n; i++) {
        uint32_t s = __atomic_add_fetch(&state, 0x9e3779b9u, __ATOMIC_RELAXED);
        s = (s ^ (s >> 16)) * 0x45d9f3bu;
        p[i] = (unsigned char)(s ^ (s >> 13));
    }
    return (ssize_t)n;
}
