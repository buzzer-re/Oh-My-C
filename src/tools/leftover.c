/* leftover.c - processes a session's bash calls left running (see leftover.h) */
#define _GNU_SOURCE
#include "leftover.h"

#include "core/fs.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/types.h>
#endif

void ptab_free(ptab_t *t) {
    for (size_t i = 0; i < t->n; i++) {
        free(t->v[i].command);
        free(t->v[i].env_value);
    }
    vec_free(t);
}

void leftovers_free(leftovers_t *l) {
    for (size_t i = 0; i < l->n; i++) free(l->v[i].command);
    vec_free(l);
}

/* pids kept out of shell teardowns and leftover reaping: adopted services, jobs handed to another agent (a list: a pid
 * spared twice stays spared until both let go) */
static pthread_mutex_t g_spare_mu = PTHREAD_MUTEX_INITIALIZER;
static VEC(int64_t) g_spare;

void ptab_spare(int64_t pid) {
    pthread_mutex_lock(&g_spare_mu);
    vec_push(&g_spare, pid);
    pthread_mutex_unlock(&g_spare_mu);
}

void ptab_unspare(int64_t pid) {
    pthread_mutex_lock(&g_spare_mu);
    for (size_t i = 0; i < g_spare.n; i++)
        if (g_spare.v[i] == pid) {
            g_spare.v[i] = g_spare.v[--g_spare.n];
            break;
        }
    pthread_mutex_unlock(&g_spare_mu);
}

bool ptab_is_spared(int64_t pid) {
    pthread_mutex_lock(&g_spare_mu);
    bool r = false;
    for (size_t i = 0; i < g_spare.n && !r; i++) r = g_spare.v[i] == pid;
    pthread_mutex_unlock(&g_spare_mu);
    return r;
}

static bool in_list(const int64_t *v, size_t n, int64_t x);

/* a process a busy shell's running command started counts as that command's from this long before the command began:
 * /proc start times are in clock ticks */
#define BUSY_SLACK_MS 20

/* ---------- process table ---------- */

#if defined(__linux__) || defined(__APPLE__)
static int ptab_cmp(const void *a, const void *b) {
    int64_t x = ((const ptab_proc_t *)a)->pid, y = ((const ptab_proc_t *)b)->pid;
    return x < y ? -1 : x > y;
}

/* by pid, for ptab_find */
static void ptab_sort(ptab_t *t) {
    if (t->n > 1) qsort(t->v, t->n, sizeof *t->v, ptab_cmp);
}
#endif

#if defined(__linux__)

int64_t ptab_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts); /* /proc/<pid>/stat starttime counts from boot on this clock */
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static char *read_proc_file(int64_t pid, const char *name, size_t cap, size_t *len) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%lld/%s", (long long)pid, name);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    char *buf = xmalloc(cap + 1);
    size_t n = 0;
    while (n < cap) {
        ssize_t r = read(fd, buf + n, cap - n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        n += (size_t)r;
    }
    close(fd);
    buf[n] = 0;
    *len = n;
    return buf;
}

/* SigIgn has SIGHUP's bit */
static bool linux_ignores_hangup(int64_t pid) {
    size_t n;
    char *st = read_proc_file(pid, "status", 8192, &n);
    if (!st) return false;
    bool r = false;
    char *p = strstr(st, "\nSigIgn:");
    if (p) {
        unsigned long long mask = strtoull(p + 8, NULL, 16);
        r = (mask >> (SIGHUP - 1)) & 1;
    }
    free(st);
    return r;
}

/* whether the environment holds `entry` exactly, or (prefix) an entry starting with it, whose value goes to *value */
static bool linux_has_env(int64_t pid, const char *entry, bool prefix, char **value) {
    size_t n;
    char *env = read_proc_file(pid, "environ", 1u << 20, &n);
    if (!env) return false;
    size_t el = strlen(entry);
    bool hit = false;
    for (size_t i = 0; i < n && !hit;) {
        size_t l = strnlen(env + i, n - i);
        hit = prefix ? l >= el && !memcmp(env + i, entry, el) : l == el && !memcmp(env + i, entry, el);
        if (hit && prefix && value) {
            const char *eq = memchr(env + i, '=', l);
            *value = eq ? xstrndup(eq + 1, l - (size_t)(eq + 1 - (env + i))) : NULL;
        }
        i += l + 1;
    }
    free(env);
    return hit;
}

static int ptab_list_ex(const char *env_entry, bool prefix, int64_t since, ptab_t *out) {
    memset(out, 0, sizeof *out);
    DIR *d = opendir("/proc");
    if (!d) return -1;
    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0) hz = 100;
    int64_t me = (int64_t)getpid();
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        int64_t pid = strtoll(de->d_name, NULL, 10);
        if (pid <= 0) continue;
        size_t n;
        char *st = read_proc_file(pid, "stat", 4096, &n);
        if (!st) continue;
        char *rp = strrchr(st, ')'), *lp = strchr(st, '(');
        if (!rp || !lp || rp[1] != ' ') {
            free(st);
            continue;
        }
        char comm[64];
        snprintf(comm, sizeof comm, "%.*s", (int)MIN((size_t)(rp - lp - 1), sizeof comm - 1), lp + 1);
        /* fields after the comm: state(3) ppid(4) pgrp(5) session(6) ... starttime(22) */
        char state = 0;
        long long ppid = 0, pgrp = 0, sess = 0;
        unsigned long long start = 0;
        int field = 3;
        char *save = NULL;
        for (char *tok = strtok_r(rp + 2, " ", &save); tok; tok = strtok_r(NULL, " ", &save), field++) {
            if (field == 3) state = tok[0];
            else if (field == 4) ppid = strtoll(tok, NULL, 10);
            else if (field == 5) pgrp = strtoll(tok, NULL, 10);
            else if (field == 6) sess = strtoll(tok, NULL, 10);
            else if (field == 22) {
                start = strtoull(tok, NULL, 10);
                break;
            }
        }
        free(st);
        if (state == 'Z' || state == 'X' || field != 22) continue;
        ptab_proc_t p = {.pid = pid, .ppid = ppid, .pgid = pgrp, .sid = sess, .started = (int64_t)(start * 1000 / (unsigned long long)hz)};
        if (since && p.started < since) continue;
        size_t cl;
        char *cmd = read_proc_file(pid, "cmdline", 64u << 10, &cl);
        if (cmd && cl) {
            while (cl && !cmd[cl - 1]) cl--;
            for (size_t i = 0; i < cl; i++)
                if (!cmd[i]) cmd[i] = ' ';
            cmd[cl] = 0;
        }
        p.command = cmd && *cmd ? cmd : xstrdup(comm);
        if (!(cmd && *cmd)) free(cmd);
        p.ignores_hangup = linux_ignores_hangup(pid);
        p.tagged = env_entry && pid != me && linux_has_env(pid, env_entry, prefix, &p.env_value);
        vec_push(out, p);
    }
    closedir(d);
    ptab_sort(out);
    return 0;
}

char *ptab_output_file(int64_t pid) {
    for (int fd = 1; fd <= 2; fd++) {
        char link[64], buf[4096];
        snprintf(link, sizeof link, "/proc/%lld/fd/%d", (long long)pid, fd);
        ssize_t n = readlink(link, buf, sizeof buf - 1);
        if (n <= 0) continue;
        buf[n] = 0;
        struct stat st;
        if (buf[0] == '/' && stat(link, &st) == 0 && S_ISREG(st.st_mode)) return xstrdup(buf);
    }
    return NULL;
}

bool ptab_alive(int64_t pid, int64_t started) {
    size_t n;
    char *st = read_proc_file(pid, "stat", 4096, &n);
    if (!st) return false;
    char *rp = strrchr(st, ')');
    char state = 0;
    unsigned long long start = 0;
    int field = 3;
    char *save = NULL;
    for (char *tok = rp && rp[1] == ' ' ? strtok_r(rp + 2, " ", &save) : NULL; tok; tok = strtok_r(NULL, " ", &save), field++) {
        if (field == 3) state = tok[0];
        else if (field == 22) {
            start = strtoull(tok, NULL, 10);
            break;
        }
    }
    free(st);
    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0) hz = 100;
    int64_t ms = (int64_t)(start * 1000 / (unsigned long long)hz);
    /* a recycled pid starts later; the clock ticks are coarser than the scan's ms */
    return field == 22 && state != 'Z' && state != 'X' && (!started || llabs(ms - started) <= 1000 / hz + 1);
}

#elif defined(__APPLE__)

int64_t ptab_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts); /* kinfo_proc's p_starttime is wall time */
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* KERN_PROCARGS2: argc, the exec path, padding, argv, then the environment */
static void mac_args(int64_t pid, const char *env_entry, bool prefix, char **command, bool *tagged, char **value) {
    *command = NULL;
    *tagged = false;
    int argmax = 0;
    size_t sz = sizeof argmax;
    int mib0[2] = {CTL_KERN, KERN_ARGMAX};
    if (sysctl(mib0, 2, &argmax, &sz, NULL, 0) != 0 || argmax <= 0) return;
    char *buf = xmalloc((size_t)argmax);
    int mib[3] = {CTL_KERN, KERN_PROCARGS2, (int)pid};
    size_t len = (size_t)argmax;
    if (sysctl(mib, 3, buf, &len, NULL, 0) != 0 || len < sizeof(int)) {
        free(buf);
        return;
    }
    int argc;
    memcpy(&argc, buf, sizeof argc);
    size_t i = sizeof argc;
    while (i < len && buf[i]) i++; /* exec path */
    while (i < len && !buf[i]) i++;
    sb_t cmd = SB_INIT;
    for (int a = 0; a < argc && i < len; a++) {
        size_t l = strnlen(buf + i, len - i);
        if (a) sb_putc(&cmd, ' ');
        sb_appendn(&cmd, buf + i, l);
        i += l + 1;
    }
    size_t el = env_entry ? strlen(env_entry) : 0;
    while (env_entry && i < len && !*tagged) {
        size_t l = strnlen(buf + i, len - i);
        if (!l) break;
        *tagged = prefix ? l >= el && !memcmp(buf + i, env_entry, el) : l == el && !memcmp(buf + i, env_entry, el);
        if (*tagged && prefix) {
            const char *eq = memchr(buf + i, '=', l);
            *value = eq ? xstrndup(eq + 1, l - (size_t)(eq + 1 - (buf + i))) : NULL;
        }
        i += l + 1;
    }
    *command = cmd.len ? sb_detach(&cmd) : (sb_free(&cmd), NULL);
    free(buf);
}

static int ptab_list_ex(const char *env_entry, bool prefix, int64_t since, ptab_t *out) {
    memset(out, 0, sizeof *out);
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0};
    size_t len = 0;
    if (sysctl(mib, 3, NULL, &len, NULL, 0) != 0) return -1;
    len += len / 4 + sizeof(struct kinfo_proc) * 16;
    struct kinfo_proc *kp = xmalloc(len);
    if (sysctl(mib, 3, kp, &len, NULL, 0) != 0) {
        free(kp);
        return -1;
    }
    size_t count = len / sizeof(struct kinfo_proc);
    int64_t me = (int64_t)getpid();
    for (size_t k = 0; k < count; k++) {
        const struct kinfo_proc *e = &kp[k];
        if (e->kp_proc.p_stat == SZOMB || e->kp_proc.p_pid <= 0) continue;
        ptab_proc_t p = {.pid = e->kp_proc.p_pid,
                         .ppid = e->kp_eproc.e_ppid,
                         .pgid = e->kp_eproc.e_pgid,
                         .sid = getsid(e->kp_proc.p_pid) > 0 ? getsid(e->kp_proc.p_pid) : 0,
                         .started = (int64_t)e->kp_proc.p_starttime.tv_sec * 1000 + e->kp_proc.p_starttime.tv_usec / 1000};
        if (since && p.started < since) continue;
        p.ignores_hangup = (e->kp_proc.p_sigignore & sigmask(SIGHUP)) != 0;
        char *cmd = NULL;
        bool tagged = false;
        mac_args(p.pid, p.pid == me ? NULL : env_entry, prefix, &cmd, &tagged, &p.env_value);
        p.command = cmd ? cmd : xstrdup(e->kp_proc.p_comm);
        p.tagged = tagged;
        vec_push(out, p);
    }
    free(kp);
    ptab_sort(out);
    return 0;
}

char *ptab_output_file(int64_t pid) {
    UNUSED(pid);
    return NULL;
}

bool ptab_alive(int64_t pid, int64_t started) {
    struct kinfo_proc kp;
    size_t len = sizeof kp;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
    if (sysctl(mib, 4, &kp, &len, NULL, 0) != 0 || len == 0) return false;
    int64_t ms = (int64_t)kp.kp_proc.p_starttime.tv_sec * 1000 + kp.kp_proc.p_starttime.tv_usec / 1000;
    return kp.kp_proc.p_stat != SZOMB && (!started || llabs(ms - started) <= 1);
}

#else /* no readable process environment (Windows): scans find nothing */

int64_t ptab_now_ms(void) { return now_ms(); }

static int ptab_list_ex(const char *env_entry, bool prefix, int64_t since, ptab_t *out) {
    UNUSED(env_entry);
    UNUSED(prefix);
    UNUSED(since);
    memset(out, 0, sizeof *out);
    return -1;
}

bool ptab_alive(int64_t pid, int64_t started) {
    UNUSED(pid);
    UNUSED(started);
    return false;
}

char *ptab_output_file(int64_t pid) {
    UNUSED(pid);
    return NULL;
}

#endif

int ptab_list(const char *env_entry, ptab_t *out) { return ptab_list_ex(env_entry, false, 0, out); }

int ptab_list_prefix(const char *env_prefix, ptab_t *out) { return ptab_list_ex(env_prefix, true, 0, out); }

int ptab_list_since(const char *env_entry, int64_t since, ptab_t *out) { return ptab_list_ex(env_entry, false, since, out); }

static ptab_proc_t *ptab_find(const ptab_t *t, int64_t pid) {
    size_t lo = 0, hi = t->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (t->v[mid].pid == pid) return &t->v[mid];
        if (t->v[mid].pid < pid) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

/* whether `anc` is `p` or one of its ancestors (bounded: a ppid cycle from pid reuse cannot spin) */
static bool descends_from(const ptab_t *t, const ptab_proc_t *p, int64_t anc) {
    for (size_t k = 0; p && k <= t->n; k++) {
        if (p->pid == anc) return true;
        if (p->ppid == p->pid) return false;
        p = ptab_find(t, p->ppid);
    }
    return false;
}

static bool in_list(const int64_t *v, size_t n, int64_t x) {
    for (size_t i = 0; i < n; i++)
        if (v[i] == x) return true;
    return false;
}

#if defined(__linux__) || defined(__APPLE__)
typedef VEC(size_t) idxvec_t;

/* the members of the families of `roots` (indexes into t) */
static void family_of(const ptab_t *t, const int64_t *roots, size_t n, idxvec_t *out) {
    for (size_t i = 0; i < t->n; i++)
        for (size_t r = 0; r < n; r++)
            if (descends_from(t, &t->v[i], roots[r])) {
                vec_push(out, i);
                break;
            }
}

size_t ptab_kill_family(const int64_t *pids, size_t n, bool spare_hangup_ignoring) {
    if (!n) return 0;
    ptab_t t;
    if (ptab_list(NULL, &t) != 0) return 0;
    idxvec_t members = {0};
    family_of(&t, pids, n, &members);
    size_t killed = 0;
    for (size_t m = 0; m < members.n; m++) {
        const ptab_proc_t *p = &t.v[members.v[m]];
        bool spared = false;
        if (spare_hangup_ignoring) {
            /* ignores SIGHUP, or descends (through the family) from a member that does */
            const ptab_proc_t *q = p;
            for (size_t k = 0; q && k <= members.n && !spared; k++) {
                bool member = false;
                for (size_t j = 0; j < members.n && !member; j++) member = t.v[members.v[j]].pid == q->pid;
                if (!member) break;
                if (q->ignores_hangup) spared = true;
                q = q->ppid == q->pid ? NULL : ptab_find(&t, q->ppid);
            }
        }
        if (!spared && kill((pid_t)p->pid, SIGKILL) == 0) killed++;
    }
    vec_free(&members);
    ptab_free(&t);
    return killed;
}

/* `p` or an ancestor of it in group `pgid` was spared (with `hangup`, also: ignores SIGHUP); caller holds g_spare_mu */
static bool spared_locked(const ptab_t *t, const ptab_proc_t *p, int64_t pgid, bool hangup) {
    for (size_t k = 0; p && p->pgid == pgid && k <= t->n; k++) {
        if ((hangup && p->ignores_hangup) || in_list(g_spare.v, g_spare.n, p->pid)) return true;
        p = p->ppid == p->pid ? NULL : ptab_find(t, p->ppid);
    }
    return false;
}

bool ptab_kill_group_sparing_nohup(int64_t pgid) {
    ptab_t t;
    if (pgid <= 0 || ptab_list(NULL, &t) != 0) return false;
    pthread_mutex_lock(&g_spare_mu);
    for (size_t i = 0; i < t.n; i++) {
        const ptab_proc_t *p = &t.v[i];
        if (p->pgid == pgid && !spared_locked(&t, p, pgid, true)) kill((pid_t)p->pid, SIGKILL);
    }
    pthread_mutex_unlock(&g_spare_mu);
    ptab_free(&t);
    return true;
}

bool ptab_kill_group_started_since(int64_t pgid, int64_t since) {
    ptab_t t;
    if (pgid <= 0 || ptab_list(NULL, &t) != 0) return false;
    pthread_mutex_lock(&g_spare_mu);
    for (size_t i = 0; i < t.n; i++) {
        const ptab_proc_t *p = &t.v[i];
        if (p->pgid != pgid || spared_locked(&t, p, pgid, false)) continue;
        if (p->pid == pgid || (since > 0 && p->started >= since - BUSY_SLACK_MS)) kill((pid_t)p->pid, SIGKILL);
    }
    pthread_mutex_unlock(&g_spare_mu);
    ptab_free(&t);
    return true;
}

size_t ptab_term_tree(int64_t pid) {
    ptab_t t;
    if (ptab_list(NULL, &t) != 0) return kill((pid_t)pid, SIGTERM) == 0;
    idxvec_t members = {0};
    family_of(&t, &pid, 1, &members);
    size_t n = 0;
    for (size_t m = 0; m < members.n; m++)
        if (kill((pid_t)t.v[members.v[m]].pid, SIGTERM) == 0) n++;
    vec_free(&members);
    ptab_free(&t);
    return n;
}
#else
size_t ptab_kill_family(const int64_t *pids, size_t n, bool spare_hangup_ignoring) {
    UNUSED(pids);
    UNUSED(n);
    UNUSED(spare_hangup_ignoring);
    return 0;
}

size_t ptab_term_tree(int64_t pid) { return kill((pid_t)pid, SIGTERM) == 0; }

bool ptab_kill_group_sparing_nohup(int64_t pgid) {
    UNUSED(pgid);
    return false;
}

bool ptab_kill_group_started_since(int64_t pgid, int64_t since) {
    UNUSED(pgid);
    UNUSED(since);
    return false;
}
#endif

/* ---------- leftovers ---------- */


int leftover_list(const char *session_id, const int64_t *held, size_t nheld, const leftover_shell_t *shells, size_t nshells,
                  const int64_t *excluded, size_t nexcluded, leftovers_t *out) {
    memset(out, 0, sizeof *out);
    if (!session_id || !*session_id) return 0;
    char *entry = xasprintf("%s=%s@", LEFTOVER_ENV, session_id);
    ptab_t t;
    int rc = ptab_list_prefix(entry, &t);
    free(entry);
    if (rc != 0) return -1;
    /* ownedTagged: this process's tags, and those whose tagging omc is gone (no process holds the pid, or the one that
     * does started after the tagged process: a reused pid); another live omc's processes are not ours */
    int64_t me = (int64_t)getpid();
    char *own_tag = xasprintf("%s@%lld", session_id, (long long)me);
    size_t sl = strlen(session_id);
    for (size_t i = 0; i < t.n; i++) {
        ptab_proc_t *p = &t.v[i];
        if (!p->tagged) continue;
        const char *v = p->env_value ? p->env_value : "";
        const char *o = strlen(v) > sl + 1 ? v + sl + 1 : "";
        char *endp = NULL;
        long long owner = *o >= '1' && *o <= '9' ? strtoll(o, &endp, 10) : 0;
        if (owner <= 0 || (endp && *endp)) {
            p->tagged = false;
            continue;
        }
        if (owner == me) continue;
        const ptab_proc_t *holder = ptab_find(&t, owner);
        if (holder && holder->started <= p->started) p->tagged = false;
    }
    bool *member = xcalloc(t.n + 1, sizeof(bool));
    bool *running = xcalloc(t.n + 1, sizeof(bool));
    for (size_t i = 0; i < t.n; i++) {
        const ptab_proc_t *p = &t.v[i];
        bool shell = false;
        for (size_t s = 0; s < nshells && !shell; s++) shell = shells[s].pid == p->pid;
        if (shell) continue; /* omc's own shells are never leftovers */
        bool is_member = p->tagged;
        for (size_t h = 0; h < nheld && !is_member; h++) is_member = held[h] > 0 && descends_from(&t, p, held[h]);
        if (!is_member) continue;
        member[i] = true;
        /* what a busy shell's running command started belongs to that command (omp: a running bash call's pids) */
        for (size_t s = 0; s < nshells && !running[i]; s++)
            running[i] = shells[s].busy_since && p->started >= shells[s].busy_since - BUSY_SLACK_MS && descends_from(&t, p, shells[s].pid);
    }
    /* detachedItself: a session leader omc's own tag marks whose parent is not omc started its session itself (setsid,
     * a daemon); undecidable for a gone omc's orphans, which stay leftovers */
    bool *detached = xcalloc(t.n + 1, sizeof(bool));
    for (size_t i = 0; i < t.n; i++) {
        const ptab_proc_t *p = &t.v[i];
        detached[i] = member[i] && p->tagged && p->env_value && str_eq(p->env_value, own_tag) && p->sid == p->pid && p->ppid != me;
    }
    /* the root above an excluded or spared pid owns it: killing that root's family would take it down */
    bool *excluded_root = xcalloc(t.n + 1, sizeof(bool));
    for (size_t i = 0; i < t.n; i++) {
        if (!member[i] || !(running[i] || detached[i] || in_list(excluded, nexcluded, t.v[i].pid) || ptab_is_spared(t.v[i].pid)))
            continue;
        size_t top = i;
        for (size_t k = 0; k <= t.n; k++) {
            const ptab_proc_t *parent = t.v[top].ppid == t.v[top].pid ? NULL : ptab_find(&t, t.v[top].ppid);
            if (!parent || !member[parent - t.v]) break;
            top = (size_t)(parent - t.v);
        }
        excluded_root[top] = true;
    }
    /* services and their descendants are never members either */
    for (size_t i = 0; i < t.n; i++) {
        if (!member[i] || excluded_root[i]) continue;
        const ptab_proc_t *p = &t.v[i];
        const ptab_proc_t *parent = p->ppid == p->pid ? NULL : ptab_find(&t, p->ppid);
        if (parent && member[parent - t.v]) continue;
        bool skip = false;
        for (size_t e = 0; e < nexcluded && !skip; e++) skip = descends_from(&t, p, excluded[e]);
        for (size_t d = 0; d < t.n && !skip; d++) skip = detached[d] && descends_from(&t, p, t.v[d].pid);
        if (skip) continue;
        leftover_t l = {.pid = p->pid, .command = xstrdup(p->command), .started_at = p->started, .nohup = p->ignores_hangup};
        vec_push(out, l);
    }
    free(member);
    free(running);
    free(detached);
    free(excluded_root);
    free(own_tag);
    ptab_free(&t);
    return 0;
}

size_t leftover_kill(const leftovers_t *l) {
    VEC(int64_t) pids = {0};
    for (size_t i = 0; i < l->n; i++) vec_push(&pids, l->v[i].pid);
    size_t n = pids.n ? ptab_kill_family(pids.v, pids.n, false) : 0;
    vec_free(&pids);
    return n;
}
