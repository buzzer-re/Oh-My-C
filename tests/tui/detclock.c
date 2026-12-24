/* detclock.c - test-only LD_PRELOAD shim for bytediff.sh: time that moves only when the test says so.
 *
 * Every process of a run (omc, what it spawns, the mock model) reads one clock from shared memory. A thread that waits with a
 * deadline (poll, sleeps, timed condition waits) notes the deadline there and really waits in short slices, counting them. The
 * driver (bytediff.py) moves the clock to the next deadline only after it has proved that nothing can run any more, so what
 * happens at one instant does not depend on the machine's speed. omc's own threads also take turns: a thread that starts or wakes
 * up goes on only with the driver's grant, which one of them gets at a time, in the order they were created and the main thread,
 * which draws, last.
 *
 * Random bytes repeat: each thread has a sequence of its own, derived from the order threads were created in. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define NS 1000000000LL
#define WALL (1798000000LL * NS) /* 2026-12-22, the wall clock at clock value 0 */
#define SLICE 200000             /* ns a waiting thread really sleeps between two looks at the clock */
#define SLOTS 16384

/* the layout bytediff.py reads */
typedef struct {
    _Atomic int32_t pid, tid;
    _Atomic uint32_t state; /* below */
    _Atomic uint32_t gen;   /* moves with every change of state */
    _Atomic uint32_t looks; /* times it really looked and found nothing */
    _Atomic uint32_t grant; /* moved by the driver: the thread may go on */
    _Atomic int64_t until;  /* clock value it waits for, INT64_MAX: none */
} slot_t;
enum {
    RUN,     /* or in a system call nothing here knows about */
    WAIT,    /* looking for what it waits for, or for the clock to reach `until` */
    READY,   /* wants a grant */
    BLOCKED, /* in a condition wait */
    HELPER,
};

typedef struct {
    _Atomic int64_t now;            /* ns */
    _Atomic int64_t tty_out, tty_in; /* bytes written to and read from the test's terminal */
    _Atomic uint64_t tty;           /* its device */
    _Atomic int32_t omc;            /* the process whose threads need grants */
    _Atomic uint32_t used;
    slot_t slots[SLOTS];
} shared_t;

static shared_t *g;
static __thread slot_t *t_slot;
static __thread uint32_t t_seed;    /* 0: the main thread's, not set yet */
static __thread uint32_t t_children;

#define REAL(ret, name, ...)                                              \
    static ret (*real)(__VA_ARGS__);                                      \
    if (!real) real = (ret(*)(__VA_ARGS__))dlsym(RTLD_NEXT, #name)

static shared_t *shared(void) {
    if (g) return g;
    const char *path = getenv("DETCLOCK");
    int fd = path ? open(path, O_RDWR | O_CLOEXEC) : -1;
    void *p = fd >= 0 ? mmap(NULL, sizeof *g, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (p == MAP_FAILED) {
        static const char msg[] = "detclock: no shared clock (DETCLOCK)\n";
        syscall(SYS_write, 2, msg, sizeof msg - 1);
        _exit(99);
    }
    close(fd);
    return g = p;
}

static int64_t now(void) { return atomic_load(&shared()->now); }

static slot_t *new_slot(void) {
    uint32_t at = atomic_fetch_add(&shared()->used, 1);
    if (at >= SLOTS) abort();
    return &g->slots[at];
}

/* the calling thread's */
static slot_t *slot(void) {
    int32_t pid = getpid();
    if (t_slot && atomic_load(&t_slot->pid) == pid) return t_slot;
    if (!t_slot || atomic_load(&t_slot->pid)) t_slot = new_slot(); /* the first one's; not one inherited over a fork */
    atomic_store(&t_slot->until, INT64_MAX);
    atomic_store(&t_slot->tid, (int32_t)syscall(SYS_gettid));
    atomic_store(&t_slot->pid, pid);
    return t_slot;
}

static void set_state(slot_t *s, uint32_t state) {
    atomic_store(&s->state, state);
    atomic_fetch_add(&s->gen, 1);
}

static void rest(void) {
    struct timespec ts = {0, SLICE};
    syscall(SYS_nanosleep, &ts, NULL);
}

static slot_t *wait_until(int64_t deadline) {
    slot_t *s = slot();
    atomic_store(&s->until, deadline);
    set_state(s, WAIT);
    return s;
}

/* the wait is over: go on when it is this thread's turn */
static void wake(slot_t *s) {
    if (atomic_load(&g->omc) == atomic_load(&s->pid)) {
        uint32_t grant = atomic_load(&s->grant);
        set_state(s, READY);
        while (atomic_load(&s->grant) == grant) rest();
    }
    set_state(s, RUN);
}

static int64_t ns_of(const struct timespec *ts) { return ts->tv_sec * NS + ts->tv_nsec; }
static int64_t after(int64_t ns) { return ns > INT64_MAX / 2 ? INT64_MAX : now() + ns; }

/* ---------- clocks ---------- */

int clock_gettime(clockid_t id, struct timespec *ts) {
    int64_t t = now();
    if (id == CLOCK_REALTIME || id == CLOCK_REALTIME_COARSE) t += WALL;
    else if (id != CLOCK_MONOTONIC && id != CLOCK_MONOTONIC_RAW && id != CLOCK_MONOTONIC_COARSE && id != CLOCK_BOOTTIME)
        return (int)syscall(SYS_clock_gettime, id, ts);
    ts->tv_sec = t / NS;
    ts->tv_nsec = t % NS;
    return 0;
}

int gettimeofday(struct timeval *restrict tv, void *restrict tz) {
    int64_t t = now() + WALL;
    tv->tv_sec = t / NS;
    tv->tv_usec = t % NS / 1000;
    return 0;
}

time_t time(time_t *out) {
    time_t t = (now() + WALL) / NS;
    if (out) *out = t;
    return t;
}

/* ---------- waits ---------- */

static int wait_fds(struct pollfd *fds, nfds_t n, int64_t deadline, const sigset_t *mask) {
    slot_t *s = wait_until(deadline);
    struct timespec slice = {0, SLICE}, none = {0, 0};
    int r, err;
    for (;;) {
        struct timespec ts = slice; /* the kernel writes the rest back */
        r = (int)syscall(SYS_ppoll, fds, n, &ts, mask, 8);
        err = errno;
        if (r != 0) break;
        if (now() >= deadline) break;
        atomic_fetch_add(&s->looks, 1);
    }
    wake(s);
    if (r > 0) r = (int)syscall(SYS_ppoll, fds, n, &none, NULL, 0); /* what became ready meanwhile, too */
    errno = err;
    return r;
}

int poll(struct pollfd *fds, nfds_t n, int timeout) {
    struct timespec none = {0, 0};
    if (timeout == 0) return (int)syscall(SYS_ppoll, fds, n, &none, NULL, 0);
    return wait_fds(fds, n, timeout < 0 ? INT64_MAX : after(timeout * 1000000LL), NULL);
}
int __poll_chk(struct pollfd *fds, nfds_t n, int timeout, size_t len) { return poll(fds, n, timeout); }

int ppoll(struct pollfd *fds, nfds_t n, const struct timespec *ts, const sigset_t *mask) {
    return wait_fds(fds, n, ts ? after(ns_of(ts)) : INT64_MAX, mask);
}

int select(int n, fd_set *restrict r, fd_set *restrict w, fd_set *restrict e, struct timeval *restrict tv) {
    struct pollfd fds[256];
    nfds_t count = 0;
    for (int fd = 0; fd < n; fd++) {
        short ev = (short)((r && FD_ISSET(fd, r) ? POLLIN : 0) | (w && FD_ISSET(fd, w) ? POLLOUT : 0) | (e && FD_ISSET(fd, e) ? POLLPRI : 0));
        if (ev && count < 256) fds[count++] = (struct pollfd){fd, ev, 0};
    }
    int64_t ns = tv ? tv->tv_sec * NS + tv->tv_usec * 1000LL : INT64_MAX;
    int got = ns ? wait_fds(fds, count, after(ns), NULL) : poll(fds, count, 0), bits = 0;
    if (got < 0) return got;
    if (r) FD_ZERO(r);
    if (w) FD_ZERO(w);
    if (e) FD_ZERO(e);
    for (nfds_t i = 0; i < count; i++) {
        if ((fds[i].events & POLLIN) && (fds[i].revents & (POLLIN | POLLHUP | POLLERR))) FD_SET(fds[i].fd, r), bits++;
        if ((fds[i].events & POLLOUT) && (fds[i].revents & (POLLOUT | POLLERR))) FD_SET(fds[i].fd, w), bits++;
        if ((fds[i].events & POLLPRI) && (fds[i].revents & POLLPRI)) FD_SET(fds[i].fd, e), bits++;
    }
    return bits;
}

static int sleep_until(int64_t deadline) {
    slot_t *s = wait_until(deadline);
    while (now() < deadline) {
        rest();
        atomic_fetch_add(&s->looks, 1);
    }
    wake(s);
    return 0;
}

int nanosleep(const struct timespec *ts, struct timespec *left) { return sleep_until(after(ns_of(ts))); }
int usleep(useconds_t us) { return sleep_until(after(us * 1000LL)); }
unsigned sleep(unsigned s) { return (unsigned)sleep_until(after(s * NS)); }
int clock_nanosleep(clockid_t id, int flags, const struct timespec *ts, struct timespec *left) {
    if (!(flags & TIMER_ABSTIME)) return sleep_until(after(ns_of(ts)));
    return sleep_until(ns_of(ts) - (id == CLOCK_REALTIME ? WALL : 0));
}

/* an absolute deadline on either clock: the wall clock's values are far beyond the monotonic one's */
static int64_t clock_value(const struct timespec *at) { return ns_of(at) - (ns_of(at) >= WALL ? WALL : 0); }

/* Condition variables. A waiter really waits without a deadline: one that gave up in slices could miss a signal in between.
 * A helper thread per process wakes it when the clock has reached its deadline; the driver ignores that thread. */
typedef struct timer {
    struct timer *next;
    pthread_cond_t *c;
    pthread_mutex_t *m;
    int64_t deadline;
    atomic_int firing, leaving;
} cond_timer_t;
static pthread_mutex_t timers_mu = PTHREAD_MUTEX_INITIALIZER;
static cond_timer_t *timers;

static void *run_timers(void *unused) {
    set_state(slot(), HELPER);
    for (;;) {
        cond_timer_t *t;
        rest();
        pthread_mutex_lock(&timers_mu);
        for (t = timers; t && t->deadline > now(); t = t->next) {}
        if (t) atomic_store(&t->firing, 1);
        pthread_mutex_unlock(&timers_mu);
        if (!t) continue;
        /* its waiter takes the timer away with the mutex held */
        while (!atomic_load(&t->leaving)) {
            if (pthread_mutex_trylock(t->m) == 0) {
                pthread_cond_broadcast(t->c);
                pthread_mutex_unlock(t->m);
                break;
            }
            sched_yield();
        }
        while (!atomic_load(&t->leaving)) rest();
        atomic_store(&t->firing, 0);
    }
    return NULL;
}

static void start_helper(void) {
    REAL(int, pthread_create, pthread_t *restrict, const pthread_attr_t *restrict, void *(*)(void *), void *restrict);
    static atomic_int owner; /* the process that has one: a fork has no threads */
    int pid = getpid();
    if (atomic_exchange(&owner, pid) == pid) return;
    pthread_t t;
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    timers = NULL;
    if (real(&t, NULL, run_timers, NULL) == 0) pthread_detach(t);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
}

static int wait_cond(pthread_cond_t *c, pthread_mutex_t *m, int64_t deadline) {
    REAL(int, pthread_cond_wait, pthread_cond_t *restrict, pthread_mutex_t *restrict);
    slot_t *s = slot();
    cond_timer_t t = {.c = c, .m = m, .deadline = deadline};
    if (deadline != INT64_MAX) {
        start_helper();
        pthread_mutex_lock(&timers_mu);
        t.next = timers;
        timers = &t;
        pthread_mutex_unlock(&timers_mu);
    }
    atomic_store(&s->until, deadline);
    set_state(s, BLOCKED);
    int r = real(c, m);
    if (deadline != INT64_MAX) {
        atomic_store(&t.leaving, 1);
        pthread_mutex_lock(&timers_mu);
        cond_timer_t **p = &timers;
        while (*p != &t) p = &(*p)->next;
        *p = t.next;
        pthread_mutex_unlock(&timers_mu);
        while (atomic_load(&t.firing)) sched_yield();
        if (r == 0 && now() >= deadline) r = ETIMEDOUT;
    }
    pthread_mutex_unlock(m); /* the others need it while this thread waits for its turn */
    wake(s);
    pthread_mutex_lock(m);
    return r;
}

int pthread_cond_wait(pthread_cond_t *restrict c, pthread_mutex_t *restrict m) { return wait_cond(c, m, INT64_MAX); }
int pthread_cond_timedwait(pthread_cond_t *restrict c, pthread_mutex_t *restrict m, const struct timespec *restrict at) {
    return wait_cond(c, m, clock_value(at));
}
int pthread_cond_clockwait(pthread_cond_t *restrict c, pthread_mutex_t *restrict m, clockid_t id, const struct timespec *restrict at) {
    return wait_cond(c, m, clock_value(at));
}

int sem_clockwait(sem_t *restrict sem, clockid_t id, const struct timespec *restrict at) {
    int64_t deadline = clock_value(at);
    slot_t *s = wait_until(deadline);
    int r;
    while ((r = sem_trywait(sem)) != 0 && errno == EAGAIN && now() < deadline) {
        rest();
        atomic_fetch_add(&s->looks, 1);
    }
    int err = r == 0 ? 0 : errno == EAGAIN ? ETIMEDOUT : errno;
    wake(s);
    errno = err;
    return r;
}
int sem_timedwait(sem_t *restrict sem, const struct timespec *restrict at) { return sem_clockwait(sem, CLOCK_REALTIME, at); }

/* ---------- the terminal ---------- */

static int is_terminal(int fd) {
    struct stat st;
    return atomic_load(&shared()->tty) && fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == atomic_load(&g->tty);
}

ssize_t write(int fd, const void *buf, size_t n) {
    ssize_t r = syscall(SYS_write, fd, buf, n);
    int err = errno;
    if (r > 0 && is_terminal(fd)) atomic_fetch_add(&g->tty_out, r);
    errno = err;
    return r;
}

ssize_t read(int fd, void *buf, size_t n) {
    ssize_t r = syscall(SYS_read, fd, buf, n);
    int err = errno;
    if (r > 0 && is_terminal(fd)) atomic_fetch_add(&g->tty_in, r);
    errno = err;
    return r;
}
ssize_t __read_chk(int fd, void *buf, size_t n, size_t len) { return read(fd, buf, n); }

/* ---------- random bytes ---------- */

static uint32_t mix(uint32_t s) {
    s = (s ^ (s >> 16)) * 0x45d9f3bu;
    s = (s ^ (s >> 13)) * 0x45d9f3bu;
    return s ^ (s >> 16);
}

ssize_t getrandom(void *buf, size_t n, unsigned flags) {
    unsigned char *p = buf;
    if (!t_seed) t_seed = 1;
    for (size_t i = 0; i < n; i++) p[i] = (unsigned char)mix(t_seed += 0x9e3779b9u);
    return (ssize_t)n;
}

typedef struct {
    void *(*fn)(void *);
    void *arg;
    uint32_t seed;
    slot_t *slot; /* given out by the creator: the slots' order is that of creation */
} start_t;

static void *start(void *p) {
    start_t s = *(start_t *)p;
    free(p);
    t_seed = s.seed;
    t_slot = s.slot;
    wake(slot());
    return s.fn(s.arg);
}

int pthread_create(pthread_t *restrict t, const pthread_attr_t *restrict attr, void *(*fn)(void *), void *restrict arg) {
    REAL(int, pthread_create, pthread_t *restrict, const pthread_attr_t *restrict, void *(*)(void *), void *restrict);
    static __thread uint32_t base;
    if (!base) base = t_seed ? t_seed : 1;
    start_t *s = malloc(sizeof *s);
    *s = (start_t){fn, arg, mix(base + ++t_children * 0x85ebca6bu) | 1, new_slot()};
    int r = real(t, attr, start, s);
    if (r) free(s);
    return r;
}
