#define _GNU_SOURCE
#include <pthread.h>
#include "session.h"
#include "session/blobs.h"
#include "session/shakedelta.h"
#include "session/trace.h"
#include "tools/outsink.h"

#include "core/fs.h"
#include "prompt/template.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---------- lock ---------- */

/* The tree (entries, by_id, leaf_id), header and title are written by one thread at a time (the session's prompt
 * worker, or the UI thread while it is idle), but the UI thread also reads them while the worker runs (a transcript
 * rebuild after a compaction, the status line's title, /btw). Writers and the shared read paths hold `mu`
 * (recursive, so a locked API may call another); see session.h. */
static pthread_mutex_t *mu_new(void) {
    pthread_mutex_t *m = xmalloc(sizeof *m);
    pthread_mutexattr_t at;
    pthread_mutexattr_init(&at);
    pthread_mutexattr_settype(&at, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &at);
    pthread_mutexattr_destroy(&at);
    return m;
}

void session_lock(const session_t *s) {
    if (s && s->mu) pthread_mutex_lock(s->mu);
}

void session_unlock(const session_t *s) {
    if (s && s->mu) pthread_mutex_unlock(s->mu);
}

/* ---------- paths ---------- */

static char *encode_rel(const char *prefix, const char *rel) {
    char *enc = xstrdup(rel);
    for (char *p = enc; *p; p++)
        if (*p == '/' || *p == '\\' || *p == ':') *p = '-';
    char *r;
    if (!*enc) r = xstrdup(prefix);
    else if (str_ends(prefix, "-")) r = xasprintf("%s%s", prefix, enc);
    else r = xasprintf("%s-%s", prefix, enc);
    free(enc);
    return r;
}

static bool rel_within(const char *root, const char *path, const char **rel) {
    size_t n = strlen(root);
    while (n > 1 && root[n - 1] == '/') n--;
#ifdef _WIN32
    if (strncasecmp(path, root, n) != 0) return false; /* path.win32.relative: names compare without case */
#else
    if (strncmp(path, root, n) != 0) return false;
#endif
    if (path[n] == 0) {
        *rel = "";
        return true;
    }
    if (path[n] != '/') return false;
    *rel = path + n + 1;
    return true;
}

/* stripWindowsExtendedLengthPrefix (omp f8c3d4a151): `\\?\C:\x` is `C:\x` and `\\?\UNC\srv\share` is `\\srv\share`,
 * so both spellings of a cwd share one bucket (Windows forbids `?` in the directory name). Owned. */
static char *strip_extended_length_prefix(const char *p) {
    bool ext = (p[0] == '\\' || p[0] == '/') && (p[1] == '\\' || p[1] == '/') && p[2] == '?' && (p[3] == '\\' || p[3] == '/');
    if (!ext) return xstrdup(p);
    if (!strncmp(p + 4, "UNC", 3) && (p[7] == '\\' || p[7] == '/')) return xasprintf("%c%c%s", p[0], p[1], p + 8);
    return xstrdup(p + 4);
}

char *session_dir_for_cwd(const char *cwd) {
    char *plain = strip_extended_length_prefix(cwd);
    char *real = path_real(plain);
    if (!real) real = path_abs(plain, NULL);
    free(plain);
    char *canon = strip_extended_length_prefix(real);
    free(real);
    const char *tmp = env_get("TMPDIR");
    char *tmp_canon = path_real(tmp ? tmp : "/tmp");
    char *home_canon = path_real(home_dir());
    const char *rel;
    char *name;
    if (tmp_canon && rel_within(tmp_canon, canon, &rel)) {
        name = encode_rel("-tmp", rel);
    } else if (home_canon && rel_within(home_canon, canon, &rel)) {
        name = encode_rel("-", rel);
    } else {
        const char *a = canon[0] == '/' ? canon + 1 : canon;
        char *e = xstrdup(a);
        for (char *p = e; *p; p++)
            if (*p == '/' || *p == '\\' || *p == ':') *p = '-';
        name = xasprintf("--%s--", e);
        free(e);
    }
    char *base = omc_agent_path("sessions");
    char *r = path_join(base, name);
    free(base);
    free(name);
    free(canon);
    free(tmp_canon);
    free(home_canon);
    return r;
}

static char *file_safe_ts(const char *iso) {
    char *t = xstrdup(iso);
    for (char *p = t; *p; p++)
        if (*p == ':' || *p == '.') *p = '-';
    return t;
}

/* ---------- core ---------- */

static session_t *session_new_base(const char *cwd) {
    session_t *s = xcalloc(1, sizeof(*s));
    s->mu = mu_new();
    s->entries = json_arr();
    hmap_init(&s->by_id);
    s->header = json_obj();
    json_set_str(s->header, "type", "session");
    json_set_int(s->header, "version", SESSION_VERSION);
    char *id = uuid_v7();
    json_set_str(s->header, "id", id);
    free(id);
    char *ts = iso8601_now();
    json_set_str(s->header, "timestamp", ts);
    free(ts);
    char *c = cwd ? path_abs(cwd, NULL) : get_cwd();
    json_set_str(s->header, "cwd", c);
    free(c);
    return s;
}

session_t *session_in_memory(const char *cwd) { return session_new_base(cwd); }

session_t *session_create(const char *cwd, const char *session_dir) {
    session_t *s = session_new_base(cwd);
    s->persist = true;
    s->dir = session_dir ? xstrdup(session_dir) : session_dir_for_cwd(session_cwd(s));
    char *fts = file_safe_ts(json_get_str(s->header, "timestamp"));
    s->file = xasprintf("%s/%s_%s.jsonl", s->dir, fts, session_id(s));
    free(fts);
    return s;
}

session_t *session_create_file(const char *cwd, const char *file) {
    session_t *s = session_new_base(cwd);
    s->persist = true;
    s->dir = path_dirname(file);
    s->file = xstrdup(file);
    return s;
}

bool session_metadata_only(const session_t *s) {
    static const char *const META[] = {"model_change", "thinking_level_change", "service_tier_change", "session_info"};
    bool only = true;
    session_lock(s);
    const json_t *e;
    json_arr_foreach(s->entries, i, e) {
        const char *t = json_get_str(e, "type");
        bool meta = false;
        for (size_t k = 0; k < ARRAY_LEN(META) && !meta; k++) meta = str_eq(t, META[k]);
        if (!meta) only = false;
    }
    session_unlock(s);
    return only;
}

/* SESSION_ID_RE: /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/ */
bool session_id_valid(const char *id) {
    if (!id || strlen(id) != 36) return false;
    for (int i = 0; i < 36; i++) {
        bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? id[i] != '-' : !((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f'))) return false;
    }
    return true;
}

void session_set_id(session_t *s, const char *id) {
    json_set_str(s->header, "id", id);
    if (s->persist && s->file && !s->on_disk && s->dir) {
        char *fts = file_safe_ts(json_get_str(s->header, "timestamp"));
        free(s->file);
        s->file = xasprintf("%s/%s_%s.jsonl", s->dir, fts, id);
        free(fts);
    }
}

/* a `*_<id>.jsonl` file in `dir` (owned path) or NULL */
static char *session_file_in_dir(const char *dir, const char *id) {
    dirlist_t dl;
    if (!dir || fs_list_dir(dir, &dl) != 0) return NULL;
    char *suffix = xasprintf("_%s.jsonl", id), *found = NULL;
    for (size_t i = 0; i < dl.n && !found; i++)
        if (!dl.v[i].is_dir && str_ends(dl.v[i].name, suffix)) found = path_join(dir, dl.v[i].name);
    free(suffix);
    dirlist_free(&dl);
    return found;
}

char *session_file_by_id(const char *id, const char *dir, bool global) {
    char *f = session_file_in_dir(dir, id);
    if (f || !global) return f;
    session_list_t l;
    session_list_all(&l);
    for (size_t i = 0; i < l.n && !f; i++)
        if (str_eq(l.v[i].id, id)) f = xstrdup(l.v[i].path);
    session_list_free(&l);
    return f;
}

int session_explicit_id(const char *id, const char *dir, int resume, char **err) {
    if (!session_id_valid(id)) {
        char *q = json_quote(id);
        *err = xasprintf("Session id %s is not a lowercase UUID.", q);
        free(q);
        return -1;
    }
    char *local = session_file_in_dir(dir, id), *any = local ? NULL : session_file_by_id(id, NULL, true);
    int r;
    if (local) r = resume != 0 ? 1 : -1;
    else if (any) r = resume == 2 ? 1 : -1;
    else r = session_lease_held(id) ? -1 : 0;
    free(local);
    free(any);
    if (r < 0) *err = xasprintf("Session id %s is already in use.", id);
    return r;
}

void session_free(session_t *s) {
    if (!s) return;
    if (s->lease_fd > 0) close(s->lease_fd - 1); /* releases the lease */
    json_free(s->header);
    json_free(s->entries);
    hmap_free(&s->by_id, NULL);
    free(s->leaf_id);
    free(s->file);
    free(s->dir);
    free(s->title);
    free(s->title_source);
    free(s->persist_error);
    free(s->last_persist_error);
    if (s->mu) {
        pthread_mutex_destroy(s->mu);
        free(s->mu);
    }
    free(s);
}

const char *session_id(const session_t *s) { return json_get_str(s->header, "id"); }
const char *session_cwd(const session_t *s) { return json_get_str(s->header, "cwd"); }

const char *session_short_id(const char *id) {
    size_t n = id ? strlen(id) : 0;
    return n > 8 ? id + n - 8 : (id ? id : "");
}

json_t *session_get(const session_t *s, const char *id) {
    if (!id) return NULL;
    session_lock(s);
    json_t *e = hmap_get(&s->by_id, id);
    session_unlock(s);
    return e;
}

json_t *session_current_path(const session_t *s) {
    session_lock(s);
    json_t *path = s->leaf_id ? session_path_to(s, s->leaf_id) : json_arr();
    session_unlock(s);
    return path;
}

char *session_leaf_dup(const session_t *s) {
    session_lock(s);
    char *id = s->leaf_id ? xstrdup(s->leaf_id) : NULL;
    session_unlock(s);
    return id;
}

char *session_title_dup(const session_t *s) {
    if (!s) return NULL;
    session_lock(s);
    char *t = s->title ? xstrdup(s->title) : NULL;
    session_unlock(s);
    return t;
}

static char *title_slot_line(const char *title, const char *source) {
    char *ts = iso8601_now();
    char *t = xstrdup(title ? title : "");
    char *line = NULL;
    for (;;) {
        json_t *o = json_obj();
        json_set_str(o, "type", "title");
        json_set_int(o, "v", 1);
        json_set_str(o, "title", t);
        if (source) json_set_str(o, "source", source);
        json_set_str(o, "updatedAt", ts);
        json_set_str(o, "pad", "");
        char *base = json_dump(o, 0);
        json_free(o);
        size_t len = strlen(base) + 1; /* newline */
        if (len <= SESSION_TITLE_SLOT_BYTES) {
            /* re-serialize with padding so total == 256 */
            size_t pad = SESSION_TITLE_SLOT_BYTES - len;
            json_t *o2 = json_obj();
            json_set_str(o2, "type", "title");
            json_set_int(o2, "v", 1);
            json_set_str(o2, "title", t);
            if (source) json_set_str(o2, "source", source);
            json_set_str(o2, "updatedAt", ts);
            char *sp = xmalloc(pad + 1);
            memset(sp, ' ', pad);
            sp[pad] = 0;
            json_set_str(o2, "pad", sp);
            free(sp);
            char *full = json_dump(o2, 0);
            json_free(o2);
            line = xasprintf("%s\n", full);
            free(full);
            free(base);
            break;
        }
        free(base);
        /* truncate title by one code point */
        size_t n = strlen(t);
        if (!n) break;
        do n--;
        while (n && ((unsigned char)t[n] & 0xC0) == 0x80);
        t[n] = 0;
    }
    free(t);
    free(ts);
    return line;
}

/* the by-name identity of the journal's directory; birth time (0 where unknown) tells a recreated directory that reuses
 * the inode number from the one appends started in */
static bool dir_identity(const char *file, uint64_t *dev, uint64_t *ino, int64_t *btime_ns) {
    char *dir = path_dirname(file);
    bool ok;
    *btime_ns = 0;
#if defined(__linux__) && defined(STATX_BTIME)
    struct statx sx;
    ok = statx(AT_FDCWD, dir, 0, STATX_INO | STATX_BTIME, &sx) == 0;
    if (ok) {
        *dev = ((uint64_t)sx.stx_dev_major << 32) | sx.stx_dev_minor;
        *ino = sx.stx_ino;
        if (sx.stx_mask & STATX_BTIME) *btime_ns = (int64_t)sx.stx_btime.tv_sec * 1000000000 + sx.stx_btime.tv_nsec;
    }
#else
    struct stat st;
    ok = stat(dir, &st) == 0;
    if (ok) {
        *dev = (uint64_t)st.st_dev;
        *ino = (uint64_t)st.st_ino;
#if defined(__APPLE__)
        *btime_ns = (int64_t)st.st_birthtimespec.tv_sec * 1000000000 + st.st_birthtimespec.tv_nsec;
#elif defined(_WIN32)
        *btime_ns = (int64_t)st.st_ctime * 1000000000; /* creation time on Windows */
#endif
    }
#endif
    free(dir);
    return ok;
}

static void note_dir_identity(session_t *s) {
    s->dir_known = s->file && dir_identity(s->file, &s->dir_dev, &s->dir_ino, &s->dir_btime_ns);
}

static int write_full_locked(session_t *s);

/* #noteDiskFailure: log every failure, report the first one of an episode; the next persist rewrites everything */
static void note_disk_failure(session_t *s, int err, const char *syscall) {
    bool path_err = err == EACCES || err == EPERM || err == EROFS || err == ENOENT || err == ENOTDIR || err == EISDIR;
    char *msg = fs_node_error(err, syscall, path_err ? s->file : NULL);
    LOGE("session persistence error: %s: %s", s->file, msg);
    s->rewrite_required = true;
    free(s->last_persist_error);
    s->last_persist_error = xstrdup(msg);
    if (s->disk_failed) {
        free(msg);
        return;
    }
    s->disk_failed = true;
    free(s->persist_error);
    s->persist_error = msg;
}

char *session_persist_retry(session_t *s) {
    if (!s || !s->persist || !s->disk_failed) return NULL;
    session_lock(s);
    char *e = NULL;
    if (s->rewrite_required && write_full_locked(s) != 0) e = xstrdup(s->last_persist_error ? s->last_persist_error : "write failed");
    session_unlock(s);
    return e;
}

char *session_take_persist_error(session_t *s) {
    if (!s) return NULL;
    session_lock(s);
    char *e = s->persist_error;
    s->persist_error = NULL;
    session_unlock(s);
    return e;
}

static int write_full(session_t *s) {
    session_lock(s);
    int rc = write_full_locked(s);
    session_unlock(s);
    return rc;
}

/* ---------- ownership lease (session-storage.ts sessionLeasePath / claimSession) ----------
 * A process writing a session holds an exclusive flock on <agent>/run/session-owners/<id> until it exits (or frees the
 * session), so `--continue` can pass over a session another running omc writes. The sidecars are empty and never
 * removed: unlinking a lock file can split one lease between a holder of the old inode and a creator of a new one. */

static char *lease_path(const char *id, bool create_dir) {
    bool plain = id && *id && strlen(id) <= 128;
    for (const char *p = id; plain && *p; p++) plain = isalnum((unsigned char)*p) || *p == '_' || *p == '-';
    char *name;
    if (plain) name = xstrdup(id);
    else { /* ids read from a file are untrusted: anything but a plain token is hashed */
        uint64_t h = 14695981039346656037ULL;
        for (const char *p = id ? id : ""; *p; p++) h = (h ^ (unsigned char)*p) * 1099511628211ULL;
        name = xasprintf("h-%016llx", (unsigned long long)h);
    }
    char *dir = omc_agent_path("run/session-owners");
    if (create_dir) fs_mkdir_p(dir, 0700);
    char *p = path_join(dir, name);
    free(dir);
    free(name);
    return p;
}

static void claim_lease(session_t *s) {
    if (s->lease_fd || !s->persist) return;
    char *p = lease_path(session_id(s), true);
    int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    free(p);
    if (fd < 0) return; /* unprobeable: try again on the next write */
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) s->lease_fd = fd + 1;
    else {
        close(fd);
        s->lease_fd = -1;
    }
}

/* isDraftOnlyMetadataEntry: startup-recorded selector state, not conversation */
static bool metadata_only_entry(const json_t *e) {
    const char *t = json_get_str(e, "type");
    if (str_eq(t, "model_change") || str_eq(t, "thinking_level_change") || str_eq(t, "service_tier_change") ||
        str_eq(t, "mode_change") || str_eq(t, "credential_pin"))
        return true;
    return str_eq(t, "custom") && str_eq(json_get_str(e, "customType"), "session_activation");
}

bool session_drop_if_metadata_only(const char *file) {
    if (!file) return false;
    char *text = fs_read(file, NULL);
    if (!text) return false;
    bool header = false, only_meta = true;
    char *id = NULL;
    for (char *line = text, *next; line && *line && only_meta; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        if (!*line) continue;
        json_t *e = json_parse_str(line);
        if (!e) only_meta = false; /* a malformed record keeps the file */
        else if (str_eq(json_get_str(e, "type"), "title") && !header) {
            const char *t = json_get_str(e, "title"); /* the title slot: a title the user gave keeps the file */
            only_meta = !t || !*t;
        } else if (!header) {
            header = str_eq(json_get_str(e, "type"), "session");
            only_meta = header;
            if (header && json_get_str(e, "id")) id = xstrdup(json_get_str(e, "id"));
        } else only_meta = metadata_only_entry(e);
        json_free(e);
    }
    free(text);
    bool drop = header && only_meta && !session_lease_held(id);
    free(id);
    return drop && unlink(file) == 0;
}

bool session_lease_held(const char *id) {
    if (!id) return false;
    char *p = lease_path(id, false);
    int fd = open(p, O_RDWR | O_CLOEXEC);
    free(p);
    if (fd < 0) return false;
    bool held = flock(fd, LOCK_EX | LOCK_NB) != 0;
    if (!held) flock(fd, LOCK_UN);
    close(fd);
    return held;
}

void session_hand_over_lease(session_t *from, session_t *to) {
    if (!from || !to || from->lease_fd <= 0 || to->lease_fd > 0 || !str_eq(session_id(from), session_id(to))) return;
    to->lease_fd = from->lease_fd;
    from->lease_fd = 0;
}

static int write_full_locked(session_t *s) {
    if (!s->persist || !s->file) return 0;
    claim_lease(s);
    sb_t b = SB_INIT;
    char *slot = title_slot_line(s->title, s->title_source);
    if (slot) sb_append(&b, slot);
    free(slot);
    json_dump_sb(&b, s->header, 0);
    sb_putc(&b, '\n');
    json_t *e;
    json_arr_foreach(s->entries, i, e) {
        json_t *pe = session_blobs_externalize(e); /* images live in the blob store, as in omp */
        json_dump_sb(&b, pe, 0);
        json_free(pe);
        sb_putc(&b, '\n');
    }
    fs_mkdir_p(s->dir, 0700);
    int rc = fs_write_atomic(s->file, b.s, b.len, 0600);
    sb_free(&b);
    if (rc == 0) {
        s->on_disk = true;
        if (!s->dir_known) note_dir_identity(s);
        s->rewrite_required = false;
        s->disk_failed = false; /* #clearDiskError: a later failure is reported again */
    } else {
        note_disk_failure(s, -rc, "open");
    }
    return rc;
}

int session_rewrite(session_t *s) {
    if (!s->persist || !s->on_disk) return 0;
    return write_full(s);
}

int session_ensure_on_disk(session_t *s) {
    if (!s->persist || s->on_disk) return 0;
    return write_full(s);
}

/* FileSessionStorageWriter#reopenIfReplaced for omc's open-per-append writer: true when the append may go ahead. A
 * journal deleted from the directory appends started in is republished whole at once, so the entry that found it
 * missing is durable even if the session ends next; a directory that is gone or was recreated was removed with the
 * session (a delete takes its artifacts directory, subagent journals included), and stays removed. */
static bool journal_present(session_t *s) {
    if (!s->dir_known) note_dir_identity(s);
    struct stat st;
    if (stat(s->file, &st) == 0 || errno != ENOENT) return true;
    uint64_t dev, ino;
    int64_t btime;
    if (dir_identity(s->file, &dev, &ino, &btime) && dev == s->dir_dev && ino == s->dir_ino && btime == s->dir_btime_ns) {
        LOGW("Session file was deleted while open; rewriting it: %s", s->file);
        write_full(s);
    }
    return false;
}

static void persist_entry(session_t *s, const json_t *e) {
    if (!s->persist) return;
    if (!s->on_disk) {
        /* lazy gate: materialize once an assistant message exists */
        bool has_assistant = false;
        json_t *x;
        json_arr_foreach(s->entries, i, x) {
            if (str_eq(json_get_str(x, "type"), "message") &&
                str_eq(json_get_str(json_get(x, "message"), "role"), "assistant"))
                has_assistant = true;
        }
        if (has_assistant) write_full(s);
        return;
    }
    if (s->rewrite_required) { /* a write failed earlier: the full rewrite restores every entry still in memory */
        write_full(s);
        return;
    }
    if (!journal_present(s)) return;
    claim_lease(s);
    json_t *pe = session_blobs_externalize(e);
    char *line = json_dump(pe, 0);
    json_free(pe);
    sb_t b = SB_INIT;
    sb_append(&b, line);
    sb_putc(&b, '\n');
    free(line);
    int rc = fs_append(s->file, b.s, b.len);
    if (rc != 0) note_disk_failure(s, -rc, rc == -ENOSPC || rc == -EDQUOT || rc == -EIO || rc == -EFBIG ? "write" : "open");
    sb_free(&b);
}

static char *new_entry_id(session_t *s) {
    for (int i = 0; i < 1000; i++) {
        char *id = rand_hex(4);
        if (!hmap_has(&s->by_id, id)) return id;
        free(id);
    }
    return uuid_v7();
}

/* currentRuntimeIdentity (runtime-identity.ts): the build that wrote an entry. omc is an installed build, which omp
 * stamps with its version alone (a source checkout's commit/branch never applies), plus OMC_BUILD_LABEL (or
 * OMP_BUILD_LABEL): whitespace runs collapsed, trimmed, at most 80 characters. */
static json_t *runtime_identity(void) {
    static char *label;
    static bool resolved;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    if (!resolved) {
        resolved = true;
        const char *raw = env_get("OMC_BUILD_LABEL");
        if (!raw) raw = env_get("OMP_BUILD_LABEL");
        sb_t b = SB_INIT;
        for (const char *p = raw ? raw : ""; *p; p++) {
            if (isspace((unsigned char)*p)) {
                while (p[1] && isspace((unsigned char)p[1])) p++;
                if (b.len) sb_putc(&b, ' ');
            } else sb_putc(&b, *p);
        }
        while (b.len && b.s[b.len - 1] == ' ') b.s[--b.len] = 0;
        /* .slice(0, 80): UTF-16 units; a pair the cut would split stays out */
        size_t units = 0, keep = 0;
        for (size_t i = 0; i < b.len;) {
            uint32_t cp;
            int n = utf8_decode(b.s + i, b.len - i, &cp);
            size_t w = cp > 0xFFFF ? 2 : 1;
            if (units + w > 80) break;
            units += w;
            i += (size_t)n;
            keep = i;
        }
        if (b.len) label = xstrndup(b.s, keep);
        sb_free(&b);
    }
    pthread_mutex_unlock(&mu);
    json_t *r = json_obj();
    json_set_str(r, "version", OMC_VERSION);
    if (label) json_set_str(r, "label", label);
    return r;
}

/* the entry fields in omp's order: `type`, the `#freshEntryFields()` (id, parentId, timestamp, runtime), then the rest;
 * a custom entry spreads the fresh fields after customType and data, a custom message after its payload
 * (appendCustomEntry / appendCustomMessageEntry) */
static json_t *build_entry(json_t *entry, const char *id, json_t *parent) {
    static const char *const CUSTOM[] = {"customType", "data", NULL};
    static const char *const CUSTOM_MSG[] = {"customType", "content", "display", "details", "attribution", "excludeFromContext",
                                             "promptPrelude", NULL};
    const char *type = json_get_str(entry, "type");
    const char *const *lead = str_eq(type, "custom") ? CUSTOM : str_eq(type, "custom_message") ? CUSTOM_MSG : NULL;
    json_t *e = json_obj();
    json_set_str(e, "type", type);
    for (size_t i = 0; lead && lead[i]; i++)
        if (json_get(entry, lead[i])) json_set(e, lead[i], json_clone(json_get(entry, lead[i])));
    json_set_str(e, "id", id);
    json_set(e, "parentId", parent ? parent : json_null());
    /* a custom message keeps its initiating message's own time (appendCustomMessageEntry) */
    const json_t *ts = str_eq(type, "custom_message") ? json_get(entry, "timestamp") : NULL;
    json_set(e, "timestamp", json_str_own(json_is_num(ts) ? iso8601_from_ms(json_get_int(entry, "timestamp", 0)) : iso8601_now()));
    json_set(e, "runtime", runtime_identity());
    const char *k;
    json_t *v;
    json_obj_foreach(entry, i, k, v) {
        if (strcmp(k, "type") && strcmp(k, "id") && strcmp(k, "parentId") && strcmp(k, "timestamp") && strcmp(k, "runtime") &&
            !json_get(e, k))
            json_set(e, k, json_clone(v));
    }
    json_free(entry);
    return e;
}

const char *session_append_entry(session_t *s, json_t *entry) {
    session_lock(s);
    char *id = new_entry_id(s);
    json_t *e = build_entry(entry, id, s->leaf_id ? json_str(s->leaf_id) : NULL);
    json_push(s->entries, e);
    hmap_put(&s->by_id, id, e);
    free(s->leaf_id);
    s->leaf_id = id;
    persist_entry(s, e);
    session_unlock(s);
    return json_get_str(e, "id");
}

const char *session_append_usage(session_t *s, json_t *entry, const char *owner_session, bool has_owner,
                                 const char *owner_parent) {
    session_lock(s);
    /* a stale owner (another session, or a parent this session never had) journals nothing */
    if (has_owner && ((owner_session && !str_eq(owner_session, session_id(s))) || (owner_parent && !hmap_has(&s->by_id, owner_parent)))) {
        session_unlock(s);
        json_free(entry);
        return NULL;
    }
    const char *parent = has_owner ? owner_parent : s->leaf_id;
    char *id = new_entry_id(s);
    json_t *e = build_entry(entry, id, parent ? json_str(parent) : NULL);
    /* written off the active branch (late usage): the active leaf it left, which the loader replays */
    bool off = !str_eq(parent, s->leaf_id) && !(parent == NULL && s->leaf_id == NULL);
    if (off) json_set(e, "activeLeafId", s->leaf_id ? json_str(s->leaf_id) : json_null());
    json_push(s->entries, e);
    hmap_put(&s->by_id, id, e);
    if (off) free(id);
    else {
        free(s->leaf_id);
        s->leaf_id = id;
    }
    persist_entry(s, e);
    session_unlock(s);
    return json_get_str(e, "id");
}

const char *session_append_before_leaf(session_t *s, json_t *entry) {
    session_lock(s);
    size_t n = json_len(s->entries);
    json_t *leaf = n ? json_at(s->entries, n - 1) : NULL;
    if (s->on_disk || !leaf || !str_eq(json_get_str(leaf, "id"), s->leaf_id)) {
        session_unlock(s);
        return session_append_entry(s, entry);
    }
    char *id = new_entry_id(s);
    json_t *lp = json_get(leaf, "parentId");
    json_t *e = build_entry(entry, id, lp ? json_clone(lp) : NULL);
    json_set_str(leaf, "parentId", id);
    json_t *last = json_arr_remove(s->entries, n - 1); /* the leaf, re-pushed after the new entry */
    json_push(s->entries, e);
    json_push(s->entries, last);
    hmap_put(&s->by_id, id, e);
    free(id);
    session_unlock(s);
    return json_get_str(e, "id");
}

/* appendSamplingChange: a child of the leaf that records the leaf as its activeLeafId, so the leaf stays put */
const char *session_append_sampling_change(session_t *s, json_t *sampling) {
    json_t *entry = json_obj();
    json_set_str(entry, "type", "sampling_change");
    json_set(entry, "sampling", sampling);
    session_lock(s);
    char *id = new_entry_id(s);
    json_t *e = build_entry(entry, id, s->leaf_id ? json_str(s->leaf_id) : NULL);
    json_set(e, "activeLeafId", s->leaf_id ? json_str(s->leaf_id) : json_null());
    json_push(s->entries, e);
    hmap_put(&s->by_id, id, e);
    free(id);
    persist_entry(s, e);
    session_unlock(s);
    return json_get_str(e, "id");
}

json_t *session_sampling_overrides(const session_t *s) {
    json_t *r = NULL;
    session_lock(s);
    for (size_t i = json_len(s->entries); i-- > 0 && !r;) {
        const json_t *e = json_at(s->entries, i);
        if (str_eq(json_get_str(e, "type"), "sampling_change")) r = json_is_obj(json_get(e, "sampling")) ? json_clone(json_get(e, "sampling")) : json_obj();
    }
    session_unlock(s);
    return r;
}

static bool usage_window_boundary(const json_t *e) {
    const char *t = json_get_str(e, "type");
    return str_eq(t, "message") || str_eq(t, "custom_message") || str_eq(t, "branch_summary") || str_eq(t, "compaction") ||
           str_eq(t, "reset_boundary");
}

json_t *session_active_usages(session_t *s) {
    json_t *out = json_arr();
    session_lock(s);
    json_t *branch = session_path_to(s, s->leaf_id);
    size_t n = json_len(branch);
    ssize_t compaction = -1, reset = -1;
    for (size_t i = n; i-- > 0;)
        if (str_eq(json_get_str(json_at(branch, i), "type"), "compaction")) {
            compaction = (ssize_t)i;
            break;
        }
    for (ssize_t i = (ssize_t)n - 1; i > compaction; i--)
        if (str_eq(json_get_str(json_at(branch, (size_t)i), "type"), "reset_boundary")) {
            reset = i;
            break;
        }
    size_t start = 0;
    if (reset > compaction) start = (size_t)reset + 1;
    else if (compaction >= 0) {
        const char *kept = json_get_str(json_at(branch, (size_t)compaction), "firstKeptEntryId");
        ssize_t fk = -1;
        for (size_t i = 0; kept && i < n && fk < 0; i++)
            if (str_eq(json_get_str(json_at(branch, i), "id"), kept)) fk = (ssize_t)i;
        start = fk >= 0 ? (size_t)fk : (size_t)compaction + 1;
        while (start > 0 && !usage_window_boundary(json_at(branch, start - 1))) start--;
    }
    for (size_t i = start; i < n; i++) {
        const json_t *e = json_at(branch, i);
        if (str_eq(json_get_str(e, "type"), "model_usage") && json_get_obj(e, "usage")) json_push(out, json_clone(json_get(e, "usage")));
    }
    json_free(branch);
    session_unlock(s);
    return out;
}

static json_t *typed(const char *type) {
    json_t *o = json_obj();
    json_set_str(o, "type", type);
    return o;
}

const char *session_append_message(session_t *s, const json_t *message) {
    json_t *e = typed("message");
    json_set(e, "message", json_clone(message));
    return session_append_entry(s, e);
}

const char *session_append_model_change_ex(session_t *s, const char *pm, const char *role, bool is_fallback) {
    json_t *e = typed("model_change");
    json_set_str(e, "model", pm);
    if (role) json_set_str(e, "role", role);
    json_set_bool(e, "resolvedModelIsFallback", is_fallback);
    return session_append_entry(s, e);
}

const char *session_append_fallback_change(session_t *s, const char *pm, const char *role, const char *from,
                                           const char *trigger, const char *reason) {
    json_t *e = typed("model_change");
    json_set_str(e, "model", pm);
    if (role) json_set_str(e, "role", role);
    json_set_bool(e, "resolvedModelIsFallback", true);
    json_t *f = json_obj();
    json_set_str(f, "from", from);
    json_set_str(f, "trigger", trigger);
    if (reason) json_set_str(f, "reason", reason);
    json_set(e, "fallback", f);
    return session_append_entry(s, e);
}

const char *session_append_model_change(session_t *s, const char *pm, const char *role) {
    return session_append_model_change_ex(s, pm, role, false);
}

/* appendThinkingLevelChange writes both fields, `configured: null` when none is given */
const char *session_append_thinking_change(session_t *s, const char *level) { return session_append_thinking_change_ex(s, level, NULL); }

const char *session_append_thinking_change_ex(session_t *s, const char *level, const char *configured) {
    json_t *e = typed("thinking_level_change");
    if (level) json_set_str(e, "thinkingLevel", level);
    else json_set(e, "thinkingLevel", json_null());
    if (configured) json_set_str(e, "configured", configured);
    else json_set(e, "configured", json_null());
    return session_append_entry(s, e);
}

const char *session_append_compaction(session_t *s, const char *summary, const char *first_kept_id, int64_t before,
                                      json_t *details) {
    json_t *e = typed("compaction");
    json_set_str(e, "summary", summary);
    if (first_kept_id) json_set_str(e, "firstKeptEntryId", first_kept_id);
    json_set_int(e, "tokensBefore", before);
    if (details) json_set(e, "details", details);
    return session_append_entry(s, e);
}

const char *session_append_compaction_ex(session_t *s, const session_compaction_t *c) {
    json_t *e = typed("compaction");
    json_set_str(e, "summary", c->summary ? c->summary : "");
    if (c->short_summary) json_set_str(e, "shortSummary", c->short_summary);
    json_set_str(e, "firstKeptEntryId", c->first_kept_id ? c->first_kept_id : "");
    json_set_int(e, "tokensBefore", c->tokens_before);
    if (c->tokens_after >= 0) json_set_int(e, "tokensAfter", c->tokens_after);
    if (c->method) json_set_str(e, "method", c->method);
    if (c->replay_through_id) json_set_str(e, "providerReplayThroughEntryId", c->replay_through_id);
    if (c->details) json_set(e, "details", json_clone(c->details));
    json_set_bool(e, "fromExtension", c->from_extension);
    if (c->preserve_data) json_set(e, "preserveData", json_clone(c->preserve_data));
    return session_append_entry(s, e);
}

const char *session_append_branch_summary(session_t *s, const char *from_id, const char *summary) {
    json_t *e = typed("branch_summary");
    json_set_str(e, "fromId", from_id ? from_id : "root");
    json_set_str(e, "summary", summary);
    return session_append_entry(s, e);
}

const char *session_append_custom(session_t *s, const char *custom_type, json_t *data) {
    json_t *e = typed("custom");
    json_set_str(e, "customType", custom_type);
    if (data) json_set(e, "data", data); /* appendCustomEntry(type) without data writes no `data` */
    return session_append_entry(s, e);
}

const char *session_append_custom_message(session_t *s, const char *custom_type, const char *content, bool display) {
    json_t *e = typed("custom_message");
    json_set_str(e, "customType", custom_type);
    json_set_str(e, "content", content);
    json_set_bool(e, "display", display);
    return session_append_entry(s, e);
}

const char *session_append_label(session_t *s, const char *target, const char *label) {
    json_t *e = typed("label");
    json_set_str(e, "targetId", target);
    if (label) json_set_str(e, "label", label);
    return session_append_entry(s, e);
}

const char *session_append_reset_boundary(session_t *s) { return session_append_entry(s, typed("reset_boundary")); }

static void set_title_locked(session_t *s, const char *title, const char *source);

void session_set_title(session_t *s, const char *title, const char *source) {
    session_lock(s);
    set_title_locked(s, title, source);
    session_unlock(s);
}

static void set_title_locked(session_t *s, const char *title, const char *source) {
    if (str_eq(s->title_source, "user") && str_eq(source, "auto")) return;
    free(s->title);
    free(s->title_source);
    s->title = xstrdup(title);
    s->title_source = xstrdup(source ? source : "auto");
    json_set_str(s->header, "title", title);
    json_set_str(s->header, "titleSource", s->title_source);
    if (s->on_disk) {
        /* rewrite the fixed-width slot in place if the file starts with one, else full rewrite */
        int fd = open(s->file, O_RDWR | O_CLOEXEC);
        bool done = false;
        if (fd >= 0) {
            char head[SESSION_TITLE_SLOT_BYTES];
            if (read(fd, head, sizeof head) == (ssize_t)sizeof head && head[SESSION_TITLE_SLOT_BYTES - 1] == '\n' &&
                strncmp(head, "{\"type\":\"title\"", 15) == 0) {
                char *slot = title_slot_line(title, s->title_source);
                if (slot && strlen(slot) == SESSION_TITLE_SLOT_BYTES && pwrite(fd, slot, SESSION_TITLE_SLOT_BYTES, 0) == SESSION_TITLE_SLOT_BYTES)
                    done = true;
                free(slot);
            }
            close(fd);
        }
        json_t *e = typed("title_change");
        json_set_str(e, "title", title);
        json_set_str(e, "source", s->title_source);
        session_append_entry(s, e);
        if (!done) write_full(s);
    }
}

/* ---------- load ---------- */

static void index_entries(session_t *s) {
    json_t *e;
    json_arr_foreach(s->entries, i, e) {
        const char *id = json_get_str(e, "id");
        if (id) hmap_put(&s->by_id, id, e);
    }
}

session_t *session_open(const char *path, char **err) {
    size_t len;
    char *data = fs_read(path, &len);
    if (!data) {
        if (err) *err = xasprintf("cannot read %s: %s", path, strerror(errno));
        return NULL;
    }
    session_t *s = xcalloc(1, sizeof(*s));
    s->mu = mu_new();
    s->entries = json_arr();
    hmap_init(&s->by_id);
    s->persist = true;
    s->on_disk = true;
    s->file = path_abs(path, NULL);
    s->dir = path_dirname(s->file);
    strvec_t lines = str_split_lines(data, len);
    free(data);
    for (size_t i = 0; i < lines.n; i++) {
        if (!*lines.v[i]) continue;
        json_t *j = json_parse_str(lines.v[i]);
        if (!json_is_obj(j)) {
            json_free(j);
            continue;
        }
        const char *type = json_get_str(j, "type");
        if (str_eq(type, "title") && !s->header) {
            free(s->title);
            s->title = xstrdup(json_get_str(j, "title"));
            if (json_get_str(j, "source")) {
                free(s->title_source);
                s->title_source = xstrdup(json_get_str(j, "source"));
            }
            json_free(j);
        } else if (str_eq(type, "session") && !s->header) {
            s->header = j;
        } else if (s->header) {
            session_blobs_resolve(j);
            if (str_eq(type, "title_change")) {
                free(s->title);
                s->title = xstrdup(json_get_str(j, "title"));
            }
            /* normalizeAssistantMessage: the id the foreign-session importers record for a turn whose model is not known */
            json_t *m = str_eq(type, "message") ? json_get_obj(j, "message") : NULL;
            if (str_eq(json_get_str(m, "role"), "assistant") && !json_get(m, "model")) json_set_str(m, "model", "unknown");
            json_push(s->entries, j);
        } else {
            json_free(j);
        }
    }
    strvec_free(&lines);
    if (!s->header) {
        if (err) *err = xasprintf("%s is not a session file", path);
        session_free(s);
        return NULL;
    }
    if (!s->title && json_get_str(s->header, "title")) s->title = xstrdup(json_get_str(s->header, "title"));
    index_entries(s);
    size_t n = json_len(s->entries);
    if (n) { /* sessionEntryLeafId: an off-branch entry (late usage) restores the active leaf it recorded */
        const json_t *last = json_at(s->entries, n - 1), *al = json_get(last, "activeLeafId");
        if (json_is_str(al) && hmap_has(&s->by_id, json_sv(al))) s->leaf_id = xstrdup(json_sv(al));
        else if (al && json_is_null(al)) s->leaf_id = NULL;
        else s->leaf_id = xstrdup(json_get_str(last, "id"));
    }
    return s;
}

/* ---------- tree ---------- */

void session_branch(session_t *s, const char *entry_id) {
    session_lock(s);
    if (session_get(s, entry_id)) {
        char *id = xstrdup(entry_id); /* entry_id may be the current leaf_id */
        free(s->leaf_id);
        s->leaf_id = id;
    }
    session_unlock(s);
}

void session_reset_leaf(session_t *s) {
    session_lock(s);
    free(s->leaf_id);
    s->leaf_id = NULL;
    session_unlock(s);
}

json_t *session_path_to(const session_t *s, const char *leaf) {
    session_lock(s);
    json_t *rev = json_arr();
    hmap_t seen;
    hmap_init(&seen);
    const char *cur = leaf;
    while (cur) {
        if (hmap_has(&seen, cur)) break;
        hmap_put(&seen, cur, (void *)1);
        json_t *e = session_get(s, cur);
        if (!e) break;
        json_push(rev, json_clone(e));
        cur = json_get_str(e, "parentId");
    }
    hmap_free(&seen, NULL);
    session_unlock(s);
    json_t *out = json_arr();
    for (size_t i = json_len(rev); i > 0; i--) json_push(out, json_clone(json_at(rev, i - 1)));
    json_free(rev);
    return out;
}

json_t *session_image_evictions(const session_t *s) {
    json_t *out = json_obj();
    session_lock(s);
    const char *cur = s->leaf_id;
    for (size_t left = json_len(s->entries); cur && left; left--) {
        const json_t *e = session_get(s, cur);
        const char *t = json_get_str(e, "type");
        if (!e || str_eq(t, "compaction") || str_eq(t, "reset_boundary")) break;
        const json_t *data = json_get_obj(e, "data");
        const char *model = json_get_str(data, "model");
        if (str_eq(t, "custom") && str_eq(json_get_str(e, "customType"), IMAGE_EVICTIONS_CUSTOM_TYPE) && model) {
            json_t *keys = json_get_obj(out, model), *k;
            if (!keys) json_set(out, model, keys = json_obj());
            json_arr_foreach(json_get_arr(data, "evicted"), i, k) if (json_is_str(k)) json_set_bool(keys, json_sv(k), true);
        }
        cur = json_get_str(e, "parentId");
    }
    session_unlock(s);
    return out;
}

void session_record_image_evictions(session_t *s, const json_t *evictions) {
    json_t *had = json_len(evictions) ? session_image_evictions(s) : NULL, *keys, *v;
    const char *model, *key;
    json_obj_foreach(evictions, i, model, keys) {
        const json_t *known = json_get_obj(had, model);
        json_t *added = json_arr();
        json_obj_foreach(keys, k, key, v) if (v && !(known && json_get(known, key))) json_push_str(added, key);
        if (!json_len(added)) {
            json_free(added);
            continue;
        }
        json_t *data = json_obj();
        json_set_str(data, "model", model);
        json_set(data, "evicted", added);
        session_append_custom(s, IMAGE_EVICTIONS_CUSTOM_TYPE, data);
    }
    json_free(had);
}

json_t *session_children(const session_t *s, const char *id) {
    json_t *out = json_arr();
    json_t *e;
    session_lock(s);
    json_arr_foreach(s->entries, i, e) {
        const char *p = json_get_str(e, "parentId");
        if ((id && str_eq(p, id)) || (!id && !p)) json_push(out, json_clone(e));
    }
    session_unlock(s);
    return out;
}

/* isUserRequestEntry: a user message, or a user-invoked /skill: prompt / collab peer prompt (isUserTurnInitiator) */
static bool tree_user_initiator(const json_t *m) {
    const char *ct = json_get_str(m, "customType");
    return (str_eq(ct, "skill-prompt") || str_eq(ct, "collab-prompt")) && str_eq(json_get_str(m, "attribution"), "user");
}

static bool tree_user_request(const json_t *e) {
    const char *t = json_get_str(e, "type");
    if (str_eq(t, "message")) {
        const json_t *m = json_get(e, "message");
        const char *role = json_get_str(m, "role");
        return str_eq(role, "user") || (str_eq(role, "custom") && tree_user_initiator(m));
    }
    return str_eq(t, "custom_message") && tree_user_initiator(e);
}

/* entriesByTimestamp over `idx` (stable; an unparsable timestamp compares equal, like a NaN comparison) */
static void tree_sort_by_time(size_t *idx, size_t n, const double *ts) {
    for (size_t i = 1; i < n; i++) {
        size_t x = idx[i], j = i;
        while (j > 0 && !isnan(ts[idx[j - 1]]) && !isnan(ts[x]) && ts[idx[j - 1]] > ts[x]) {
            idx[j] = idx[j - 1];
            j--;
        }
        idx[j] = x;
    }
}

#define TREE_ROOT_KEY "\x01root" /* the bucket of entries without a parent (no entry id holds a control byte) */

bool session_tree_position(const session_t *s, session_tree_pos_t *out) {
    memset(out, 0, sizeof *out);
    if (!s) return false;
    session_lock(s);
    size_t n = json_len(s->entries);
    if (!n) {
        session_unlock(s);
        return false;
    }
    long *par = xcalloc(n, sizeof *par);   /* parent index, -1 none or missing */
    size_t *bucket = xcalloc(n, sizeof *bucket); /* the children bucket an entry sits in */
    bool *user = xcalloc(n, sizeof *user), *marked = xcalloc(n, sizeof *marked), *seen = xcalloc(n, sizeof *seen);
    double *ts = xcalloc(n, sizeof *ts);
    hmap_t index, buckets; /* id -> index + 1; parent key -> bucket + 1 */
    hmap_init(&index);
    hmap_init(&buckets);
    for (size_t i = 0; i < n; i++) {
        const char *id = json_get_str(json_at(s->entries, i), "id");
        if (id && !hmap_has(&index, id)) hmap_put(&index, id, (void *)(uintptr_t)(i + 1));
    }
    size_t nb = 0;
    for (size_t i = 0; i < n; i++) {
        const json_t *e = json_at(s->entries, i);
        const char *p = json_get_str(e, "parentId");
        uintptr_t pi = p ? (uintptr_t)hmap_get(&index, p) : 0;
        par[i] = pi ? (long)pi - 1 : -1;
        const char *key = p ? p : TREE_ROOT_KEY;
        uintptr_t b = (uintptr_t)hmap_get(&buckets, key);
        if (!b) {
            b = ++nb;
            hmap_put(&buckets, key, (void *)b);
        }
        bucket[i] = b - 1;
        user[i] = tree_user_request(e);
        double t;
        ts[i] = trace_parse_iso_ms(json_get_str(e, "timestamp"), &t) ? t : NAN;
    }
    /* #markUserTurn: an entry and its ancestors hold a user turn (stops at the first already marked) */
    for (size_t i = 0; i < n; i++)
        for (long j = user[i] ? (long)i : -1; j >= 0 && !marked[j]; j = par[j]) marked[j] = true;
    /* children per bucket, insertion order (CSR) */
    size_t *start = xcalloc(nb + 1, sizeof *start), *fill = xcalloc(nb + 1, sizeof *fill), *kids = xcalloc(n, sizeof *kids);
    for (size_t i = 0; i < n; i++) start[bucket[i] + 1]++;
    for (size_t b = 0; b < nb; b++) start[b + 1] += start[b];
    for (size_t i = 0; i < n; i++) kids[start[bucket[i]] + fill[bucket[i]]++] = i;
    size_t *tmp = xcalloc(n, sizeof *tmp);
    /* branchView: root..leaf */
    long leaf = -1;
    bool lost_leaf = false; /* a leaf id no entry has: no path, nothing below it */
    if (s->leaf_id) {
        uintptr_t li = (uintptr_t)hmap_get(&index, s->leaf_id);
        leaf = li ? (long)li - 1 : -1;
        lost_leaf = !li;
    }
    size_t plen = 0;
    size_t *path = xcalloc(n, sizeof *path);
    for (long j = leaf; j >= 0 && plen < n && !seen[j]; j = par[j]) {
        seen[j] = true;
        path[plen++] = (size_t)j;
    }
    memset(seen, 0, n * sizeof *seen);
    for (size_t i = plen; i-- > 0 && !out->branch_count;) {
        size_t e = path[i], b = bucket[e], cnt = start[b + 1] - start[b];
        if (cnt < 2) continue;
        size_t m = 0;
        for (size_t k = start[b]; k < start[b + 1]; k++)
            if (kids[k] == e || marked[kids[k]]) tmp[m++] = kids[k];
        if (m < 2) continue;
        tree_sort_by_time(tmp, m, ts);
        for (size_t k = 0; k < m; k++)
            if (tmp[k] == e) out->branch_index = (int)k + 1;
        out->branch_count = (int)m;
    }
    /* the turns on the newest continuation below the leaf */
    const char *cursor = leaf >= 0 ? json_get_str(json_at(s->entries, (size_t)leaf), "id") : lost_leaf ? NULL : TREE_ROOT_KEY;
    while (cursor) {
        uintptr_t b = (uintptr_t)hmap_get(&buckets, cursor);
        if (!b) break;
        size_t m = 0;
        for (size_t k = start[b - 1]; k < start[b]; k++)
            if (marked[kids[k]]) tmp[m++] = kids[k];
        if (!m) break;
        tree_sort_by_time(tmp, m, ts);
        size_t next = tmp[m - 1];
        if (seen[next]) break;
        seen[next] = true;
        if (user[next]) out->ahead++;
        cursor = json_get_str(json_at(s->entries, next), "id");
    }
    session_unlock(s);
    hmap_free(&index, NULL);
    hmap_free(&buckets, NULL);
    free(par), free(bucket), free(user), free(marked), free(seen), free(ts);
    free(start), free(fill), free(kids), free(tmp), free(path);
    return out->branch_count > 0 || out->ahead > 0;
}

/* ---------- context ---------- */

static json_t *user_text_msg(const char *text, int64_t ts) {
    json_t *m = json_obj();
    json_set_str(m, "role", "user");
    json_t *c = json_arr();
    json_t *t = json_obj();
    json_set_str(t, "type", "text");
    json_set_str(t, "text", text);
    json_push(c, t);
    json_set(m, "content", c);
    json_set_int(m, "timestamp", ts);
    return m;
}

static json_t *summary_msg(const char *tpl_path, const char *summary) {
    json_t *ctx = json_obj();
    json_set_str(ctx, "summary", summary ? summary : "");
    char *txt = prompt_render(tpl_path, ctx);
    json_free(ctx);
    json_t *m = user_text_msg(txt, now_ms());
    free(txt);
    json_set_bool(m, "historyRewrite", true); /* context usage anchors only on turns after this summary */
    json_set_bool(m, "sessionSummary", true); /* omp's compactionSummary / branchSummary roles: not a prompt to re-run */
    return m;
}

/* convert a persisted message to an LLM message (custom roles) or NULL to skip */
static json_t *to_llm_plain(const json_t *msg);
static json_t *to_llm(const json_t *msg) {
    json_t *m = to_llm_plain(msg);
    if (m && json_get(msg, "shakeRewriteAt") && !json_get(m, "shakeRewriteAt")) json_set(m, "shakeRewriteAt", json_clone(json_get(msg, "shakeRewriteAt")));
    return m;
}
json_t *session_message_to_llm(const json_t *msg) { return to_llm(msg); }

bool session_message_is_user(const json_t *m) {
    return str_eq(json_get_str(m, "role"), "user") && !json_get_str(m, "sourceRole") &&
           !json_get_bool(m, "sessionSummary", false);
}

static json_t *to_llm_plain(const json_t *msg) {
    const char *role = json_get_str(msg, "role");
    if (!role) return NULL;
    if (!strcmp(role, "user") || !strcmp(role, "assistant") || !strcmp(role, "toolResult") || !strcmp(role, "developer"))
        return json_clone(msg);
    if (!strcmp(role, "bashExecution") || !strcmp(role, "pythonExecution")) {
        if (json_get_bool(msg, "excludeFromContext", false)) return NULL;
        /* omp bashExecutionToText / pythonExecutionToText (incl. the meta notice) */
        char *t = !strcmp(role, "bashExecution") ? out_bash_execution_text(msg) : out_python_execution_text(msg);
        json_t *m = user_text_msg(t, json_get_int(msg, "timestamp", now_ms()));
        free(t);
        json_set_str(m, "sourceRole", role);
        return m;
    }
    if (!strcmp(role, "custom") || !strcmp(role, "hookMessage") || !strcmp(role, "fileMention")) {
        json_t *m = json_obj();
        json_set_str(m, "role", "user");
        json_t *c = json_get(msg, "content");
        json_set(m, "content", c ? json_clone(c) : json_str(""));
        json_set_int(m, "timestamp", json_get_int(msg, "timestamp", now_ms()));
        json_set_str(m, "sourceRole", role);
        return m;
    }
    return NULL;
}

static int64_t entry_time_ms(const json_t *e);

static void emit_entry(json_t *out, const json_t *e) {
    const char *t = json_get_str(e, "type");
    if (str_eq(t, "message")) {
        json_t *m = to_llm(json_get(e, "message"));
        if (m) json_push(out, m);
    } else if (str_eq(t, "custom_message")) {
        /* one-run directives never return from persisted history (buildSessionContext): the prewalk nudge, and the plan
         * and Vibe mode rules a legacy session persisted, which would read as live after the mode ended (omp #20375) */
        const char *ct = json_get_str(e, "customType");
        if (json_get_bool(e, "excludeFromContext", false)) { /* display only (a fleet receipt) */
            /* a note a shake took out of the context: the turn it belonged to carries the rewrite */
            json_t *prev = json_len(out) ? json_at(out, json_len(out) - 1) : NULL;
            const int64_t at = json_get_int(e, "shakeRewriteAt", 0);
            if (at && str_eq(json_get_str(prev, "role"), "assistant"))
                json_set_int(prev, "shakeRewriteAt", MAX(json_get_int(prev, "shakeRewriteAt", at), at));
            return;
        }
        if (str_eq(ct, "prewalk-plan") || str_eq(ct, "vibe-mode-context") || str_eq(ct, "plan-mode-context")) return;
        json_t *m = json_obj();
        /* attributed custom messages (image-attachment notices) replay as omp's developer turns */
        const char *attr = json_get_str(e, "attribution");
        /* isUserInvokedSkillPrompt: a /skill: invocation replays as the user's own turn */
        bool skill = str_eq(json_get_str(e, "customType"), "skill-prompt") && str_eq(attr, "user");
        json_set_str(m, "role", attr && !skill ? "developer" : "user");
        json_set_str(m, "sourceRole", "custom");
        if (attr) json_set_str(m, "attribution", attr);
        if (skill) json_set_bool(m, "display", true);
        /* details ride along (a skill card, announced-mount / announced-skill replay in xdnotice.c, autolearn.c, a job
         * delivery's per-job summary for ACP clients) */
        if (json_get(e, "details")) json_set(m, "details", json_clone(json_get(e, "details")));
        json_t *c = json_get(e, "content");
        if (attr && json_is_str(c)) {
            json_t *arr = json_arr(), *tb = json_obj();
            json_set_str(tb, "type", "text");
            json_set_str(tb, "text", json_sv(c));
            json_push(arr, tb);
            json_set(m, "content", arr);
        } else json_set(m, "content", c ? json_clone(c) : json_str(""));
        json_set_int(m, "timestamp", now_ms());
        if (!json_get_bool(e, "display", true)) json_set_bool(m, "synthetic", true);
        if (json_get_str(e, "customType")) json_set_str(m, "customType", json_get_str(e, "customType"));
        if (json_get(e, "shakeRewriteAt")) json_set(m, "shakeRewriteAt", json_clone(json_get(e, "shakeRewriteAt")));
        json_push(out, m);
    } else if (str_eq(t, "branch_summary")) {
        json_t *bm = summary_msg("agent/compaction/prompts/branch-summary-context.md", json_get_str(e, "summary"));
        json_del(bm, "historyRewrite"); /* only a compaction floors the context gauge (getContextBreakdown) */
        if (entry_time_ms(e)) {
            json_set_int(bm, "timestamp", entry_time_ms(e));
            json_set_int(bm, "historyRewriteAt", entry_time_ms(e));
        }
        json_push(out, bm);
    }
}

/* the replay payload a compaction entry carries for its provider (session-context.ts
 * getOpenAiRemoteCompactionPayload / compaction/anthropic.ts getAnthropicCompactionPayload); owned or NULL */
json_t *session_compaction_payload(const json_t *compaction, bool *openai_history) {
    *openai_history = false;
    const json_t *pd = json_get_obj(compaction, "preserveData");
    const json_t *oa = json_get_obj(pd, "openaiRemoteCompaction");
    if (oa && json_get_str(oa, "provider") && *json_get_str(oa, "provider") && json_is_arr(json_get(oa, "replacementHistory"))) {
        json_t *p = json_obj();
        json_set_str(p, "type", "openaiResponsesHistory");
        json_set_str(p, "provider", json_get_str(oa, "provider"));
        json_set(p, "items", json_clone(json_get(oa, "replacementHistory")));
        *openai_history = true;
        return p;
    }
    const json_t *an = json_get_obj(pd, "anthropicCompaction");
    if (an && json_get_str(an, "provider") && *json_get_str(an, "provider") && json_get_str(an, "content") &&
        *json_get_str(an, "content")) {
        json_t *p = json_clone(an);
        json_del(p, "model");
        json_del(p, "usedTokens");
        json_t *o = json_obj();
        json_set_str(o, "type", "anthropicCompaction");
        const char *k;
        json_t *v;
        json_obj_foreach(p, i, k, v) json_set(o, k, json_clone(v));
        json_free(p);
        return o;
    }
    return NULL;
}

typedef struct {
    const char *provider, *api; /* NULL provider: any reader */
} reader_t;

static void build_context_path(const json_t *path, session_context_t *out, const reader_t *rd);

/* isOpenAiRemoteCompactionApi */
static bool responses_api(const char *api) {
    return str_eq(api, "openai-responses") || str_eq(api, "azure-openai-responses") || str_eq(api, "openai-codex-responses");
}

bool session_compaction_readable(const json_t *c, const char *provider, const char *api) {
    if (!provider) return true;
    const json_t *oa = json_get_obj(json_get_obj(c, "preserveData"), "openaiRemoteCompaction");
    if (!oa || !json_is_arr(json_get(oa, "replacementHistory"))) return true;
    return str_eq(json_get_str(oa, "provider"), provider) && responses_api(api);
}

void session_assistant_cache_usage(const session_t *s, double *input, double *cache_read, double *cache_write) {
    *input = *cache_read = *cache_write = 0;
    /* leaf back to the latest compaction or /clear, through borrowed entries (the status line asks on every paint) */
    session_lock(s);
    size_t guard = 0;
    for (const char *id = s->leaf_id; id && guard++ < 10000000;) {
        const json_t *e = session_get(s, id);
        if (!e) break;
        const char *t = json_get_str(e, "type");
        if (str_eq(t, "compaction") || str_eq(t, "reset_boundary")) break;
        const json_t *m = str_eq(t, "message") ? json_get_obj(e, "message") : NULL;
        const json_t *u = str_eq(json_get_str(m, "role"), "assistant") ? json_get_obj(m, "usage") : NULL;
        if (u) {
            *input += json_get_num(u, "input", 0);
            *cache_read += json_get_num(u, "cacheRead", 0);
            *cache_write += json_get_num(u, "cacheWrite", 0);
        }
        id = json_get_str(e, "parentId");
    }
    session_unlock(s);
}

void session_build_context(const session_t *s, session_context_t *out) {
    session_build_context_as(s, NULL, NULL, out);
}

void session_build_context_as(const session_t *s, const char *provider, const char *api, session_context_t *out) {
    memset(out, 0, sizeof(*out));
    out->messages = json_arr();
    json_t *path = session_current_path(s);
    shake_project_branch(path); /* the model's view: shake deltas edit their ancestors */
    reader_t rd = {provider, api};
    build_context_path(path, out, &rd);
    json_free(path);
}

const char *session_readable_compaction(const session_t *s, const char *provider, const char *api) {
    json_t *path = session_current_path(s);
    const char *id = NULL;
    for (size_t i = json_len(path); i-- > 0 && !id;) {
        const json_t *e = json_at(path, i);
        if (str_eq(json_get_str(e, "type"), "compaction") && session_compaction_readable(e, provider, api)) {
            const json_t *orig = session_get(s, json_get_str(e, "id"));
            id = orig ? json_get_str(orig, "id") : NULL;
        }
    }
    json_free(path);
    return id;
}

void session_build_context_for(const json_t *path, session_context_t *out) {
    memset(out, 0, sizeof(*out));
    out->messages = json_arr();
    reader_t rd = {NULL, NULL};
    json_t *own = NULL, *e;
    json_arr_foreach((json_t *)path, i, e) if (!own && shake_is_delta(e)) own = json_clone(path);
    if (own) shake_project_branch(own);
    build_context_path(own ? own : path, out, &rd);
    json_free(own);
}

/* a natively replayed (Anthropic) summary leaves the retained tail's bound thinking valid: its rewrite marker predates the first
 * retained entry instead of carrying the commit time. By that message's own time, since an entry is saved after its turn's
 * stream started; summaries without `exactTail` were signed against requests that had stripped it */
static void predate_native_summary(json_t *summary, const json_t *payload, const json_t *first) {
    if (!payload || !first || str_eq(json_get_str(payload, "type"), "openaiResponsesHistory")) return;
    const json_t *m = str_eq(json_get_str(first, "type"), "message") ? json_get_obj(first, "message") : NULL;
    bool exact = m && json_truthy(json_get(payload, "exactTail"));
    int64_t at = exact ? json_get_int(m, "timestamp", 0) : entry_time_ms(first);
    if (at) json_set_int(summary, "historyRewriteAt", at - 1);
}

static void build_context_path(const json_t *path, session_context_t *out, const reader_t *rd) {
    size_t n = json_len(path);
    json_t *role_models = json_obj(); /* buildSessionContext models: role -> "provider/id" */
    const char *last_role = NULL;     /* lastModelChangeRole */
    bool explicit_default = false;
    ssize_t boundary = -1, compaction = -1;
    /* omp ca42dc150a: a retry-fallback hop is ephemeral, so the thinking level it applied (a chain entry's `:level`)
     * does not outlive it: the level in effect before the first hop wins unless a later change superseded the
     * hop's own entry. Hop entries are not saved choices (omp 4fd1985229): with none other recorded, the path
     * reports no thinking and the configured default applies */
    bool have_pre = false, from_hop = false, has_thinking = false;
    char *pre_thinking = NULL, *pre_configured = NULL;
    const json_t *prev = NULL;
    for (size_t i = 0; i < n; i++) {
        json_t *e = json_at(path, i);
        const char *t = json_get_str(e, "type");
        if (str_eq(t, "thinking_level_change")) {
            from_hop = prev && str_eq(json_get_str(prev, "type"), "model_change") && json_get_bool(prev, "resolvedModelIsFallback", false);
            if (!from_hop) has_thinking = true;
        } else if (str_eq(t, "model_change")) {
            if (!json_get_bool(e, "resolvedModelIsFallback", false)) {
                have_pre = false;
                free(pre_thinking);
                free(pre_configured);
                pre_thinking = pre_configured = NULL;
            } else if (!have_pre && has_thinking) {
                have_pre = true;
                pre_thinking = out->thinking ? xstrdup(out->thinking) : NULL;
                pre_configured = out->thinking_configured ? xstrdup(out->thinking_configured) : NULL;
            }
        }
        prev = e;
        if (str_eq(t, "model_change")) {
            const char *role = json_get_str(e, "role");
            if (!role || !strcmp(role, "default")) {
                free(out->model);
                out->model = xstrdup(json_get_str(e, "model"));
            }
            if (json_get_str(e, "model") && *json_get_str(e, "model")) {
                json_set_str(role_models, role ? role : "default", json_get_str(e, "model"));
                if (!role || !strcmp(role, "default")) explicit_default = true;
            }
            last_role = role ? role : "default";
        } else if (str_eq(t, "message") && !explicit_default &&
                   str_eq(json_get_str(json_get(e, "message"), "role"), "assistant")) {
            /* legacy sessions: the default model is inferred from assistant messages until a default model_change
             * names one (Claude Code's synthetic errors keep a placeholder model, not a selection) */
            const json_t *m = json_get(e, "message");
            const char *mp = json_get_str(m, "provider"), *mid = json_get_str(m, "model");
            if (mp && mid && strcmp(mid, "<synthetic>")) {
                char *k = xasprintf("%s/%s", mp, mid);
                json_set_str(role_models, "default", k);
                free(k);
            }
        } else if (str_eq(t, "thinking_level_change")) {
            free(out->thinking);
            const char *lv = json_get_str(e, "thinkingLevel");
            out->thinking = xstrdup(lv ? lv : "off");
            free(out->thinking_configured);
            const char *cf = json_get_str(e, "configured");
            out->thinking_configured = cf ? xstrdup(cf) : NULL;
        } else if (str_eq(t, "service_tier_change")) {
            out->has_service_tier = true;
            json_free(out->service_tier);
            const json_t *st = json_get(e, "serviceTier");
            out->service_tier = st ? json_clone(st) : NULL;
        } else if (str_eq(t, "reset_boundary")) {
            boundary = (ssize_t)i;
            compaction = -1;
        } else if (str_eq(t, "compaction")) {
            if (session_compaction_readable(e, rd->provider, rd->api)) compaction = (ssize_t)i;
        }
    }
    if (have_pre && from_hop) {
        free(out->thinking);
        free(out->thinking_configured);
        out->thinking = pre_thinking;
        out->thinking_configured = pre_configured;
    } else {
        free(pre_thinking);
        free(pre_configured);
        if (!has_thinking) {
            free(out->thinking);
            free(out->thinking_configured);
            out->thinking = out->thinking_configured = NULL;
        }
    }
    size_t start = (size_t)(boundary + 1);
    if (compaction >= 0) {
        json_t *c = json_at(path, (size_t)compaction);
        out->compaction_tokens_before = json_get_int(c, "tokensBefore", 0);
        /* convertToLlm compactionSummary: a handoff document renders through handoff-summary-context */
        json_t *sm = summary_msg(str_eq(json_get_str(c, "method"), "handoff") ? "agent/compaction/prompts/handoff-summary-context.md"
                                                                               : "agent/compaction/prompts/compaction-summary-context.md",
                                 json_get_str(c, "summary"));
        int64_t committed = entry_time_ms(c);
        if (committed) { /* the summary carries the compaction's commit time, when it rewrote the history before it */
            json_set_int(sm, "timestamp", committed);
            json_set_int(sm, "historyRewriteAt", committed);
        }
        bool openai_history = false;
        json_t *payload = session_compaction_payload(c, &openai_history);
        if (payload) json_set(sm, "providerPayload", payload);
        json_push(out->messages, sm);
        const char *first_kept = json_get_str(c, "firstKeptEntryId");
        const char *replay_through = json_get_str(c, "providerReplayThroughEntryId");
        ssize_t kept = -1;
        for (size_t i = start; first_kept && i < (size_t)compaction; i++)
            if (str_eq(json_get_str(json_at(path, i), "id"), first_kept)) kept = (ssize_t)i;
        if (openai_history) {
            /* the replacement history carries the kept turns; only entries after a partial (snapshot) replay
             * point replay normally */
            ssize_t through = -1;
            for (size_t i = start; replay_through && i < (size_t)compaction; i++)
                if (str_eq(json_get_str(json_at(path, i), "id"), replay_through)) through = (ssize_t)i;
            if (through >= 0)
                for (size_t i = (size_t)through + 1; i < (size_t)compaction; i++) emit_entry(out->messages, json_at(path, i));
        } else if (kept >= 0) {
            predate_native_summary(sm, payload, json_at(path, (size_t)kept));
            for (size_t i = (size_t)kept; i < (size_t)compaction; i++) emit_entry(out->messages, json_at(path, i));
        } else if (first_kept && !*first_kept && replay_through) {
            /* an empty kept tail: turns appended after the summarized snapshot replay */
            ssize_t snap = -1;
            for (size_t i = start; i < (size_t)compaction; i++)
                if (str_eq(json_get_str(json_at(path, i), "id"), replay_through)) snap = (ssize_t)i;
            predate_native_summary(sm, payload, json_at(path, (size_t)(snap >= 0 && snap + 1 < compaction ? snap : compaction) + 1));
            if (snap >= 0)
                for (size_t i = (size_t)snap + 1; i < (size_t)compaction; i++) emit_entry(out->messages, json_at(path, i));
        }
        start = (size_t)compaction + 1;
    }
    for (size_t i = start; i < n; i++) emit_entry(out->messages, json_at(path, i));
    /* getRestorableSessionModels */
    const char *def = json_get_str(role_models, "default");
    if (!last_role || !strcmp(last_role, "default") || !strcmp(last_role, "fallback")) {
        if (def) strvec_push(&out->restore_models, def);
    } else {
        const char *rm = json_get_str(role_models, last_role);
        if (!rm) {
            if (def) strvec_push(&out->restore_models, def);
        } else {
            strvec_push(&out->restore_models, rm);
            if (def && strcmp(rm, def)) strvec_push(&out->restore_models, def);
        }
    }
    json_free(role_models);
}

/* the entry's ISO commit time in epoch ms (0 when unreadable) */
static int64_t entry_time_ms(const json_t *e) {
    double ts;
    const char *iso = json_get_str(e, "timestamp");
    return iso && trace_parse_iso_ms(iso, &ts) ? (int64_t)ts : 0;
}

json_t *session_transcript_for(const json_t *path) {
    json_t *out = json_arr();
    size_t n = json_len(path);
    ssize_t latest = -1; /* the active compaction: the newest on the path */
    for (size_t i = 0; i < n; i++)
        if (str_eq(json_get_str(json_at(path, i), "type"), "compaction")) latest = (ssize_t)i;
    for (size_t i = 0; i < n; i++) {
        const json_t *e = json_at(path, i);
        const char *t = json_get_str(e, "type");
        if (str_eq(t, "message") && json_get_obj(e, "message")) {
            json_push(out, json_clone(json_get(e, "message")));
        } else if (str_eq(t, "custom_message")) {
            const json_t *c = json_get(e, "content");
            if (!json_is_str(c) && !json_is_arr(c)) continue;
            json_t *m = json_obj();
            json_set_str(m, "role", "custom");
            if (json_get_str(e, "customType")) json_set_str(m, "customType", json_get_str(e, "customType"));
            json_set(m, "content", json_clone(c));
            json_set_bool(m, "display", json_get_bool(e, "display", true));
            if (json_get(e, "details")) json_set(m, "details", json_clone(json_get(e, "details")));
            if (json_get_str(e, "attribution")) json_set_str(m, "attribution", json_get_str(e, "attribution"));
            if (json_get_bool(e, "excludeFromContext", false)) json_set_bool(m, "excludeFromContext", true);
            json_set_int(m, "timestamp", entry_time_ms(e));
            json_push(out, m);
        } else if (str_eq(t, "branch_summary") && json_get_str(e, "summary") && *json_get_str(e, "summary")) {
            json_t *m = json_obj();
            json_set_str(m, "role", "branchSummary");
            json_set_str(m, "summary", json_get_str(e, "summary"));
            if (json_get_str(e, "fromId")) json_set_str(m, "fromId", json_get_str(e, "fromId"));
            json_set_int(m, "timestamp", entry_time_ms(e));
            json_push(out, m);
        } else if (str_eq(t, "compaction")) {
            /* an immediate snapcompact frame-rescue replacement is the same compaction point and supersedes it */
            const json_t *r = i + 1 < n ? json_at(path, i + 1) : NULL;
            if (r && str_eq(json_get_str(r, "type"), "compaction") && str_eq(json_get_str(e, "method"), "snapcompact") &&
                str_eq(json_get_str(r, "method"), "snapcompact") && str_eq(json_get_str(r, "parentId"), json_get_str(e, "id")) &&
                str_eq(json_get_str(r, "firstKeptEntryId"), json_get_str(e, "firstKeptEntryId")) &&
                json_get_int(r, "tokensBefore", -1) == json_get_int(e, "tokensBefore", -2))
                continue;
            json_t *m = json_obj();
            json_set_str(m, "role", "compactionSummary");
            const char *sum = json_get_str(e, "summary");
            json_set_str(m, "summary", (ssize_t)i == latest ? (sum ? sum : "")
                                                            : "[Superseded compaction summary elided after a newer compaction]");
            json_set_int(m, "tokensBefore", json_get_int(e, "tokensBefore", 0));
            json_set_int(m, "timestamp", entry_time_ms(e));
            json_push(out, m);
        }
    }
    return out;
}

json_t *session_transcript(const session_t *s) {
    json_t *path = session_current_path(s);
    json_t *out = session_transcript_for(path);
    json_free(path);
    return out;
}

void session_context_free(session_context_t *c) {
    json_free(c->messages);
    free(c->model);
    strvec_free(&c->restore_models);
    free(c->thinking);
    free(c->thinking_configured);
    json_free(c->service_tier);
    memset(c, 0, sizeof(*c));
}

bool session_fork_trigger_automatic(const char *trigger) {
    return str_eq(trigger, "rewind") || str_eq(trigger, "edit") || str_eq(trigger, "retry");
}

/* position of `leaf_id` in the session's entries (-1: none) */
static long entry_position(const session_t *s, const char *leaf_id) {
    const json_t *e;
    json_arr_foreach(leaf_id ? s->entries : NULL, i, e) if (str_eq(json_get_str(e, "id"), leaf_id)) return (long)i;
    return -1;
}

/* #branchesPast: the session `header` branches off when `leaf_id` (at `target` in this file; NULL: none) lies in the
 * prefix `header`'s session copied, else NULL. A copied prefix is written first, so an entry at or before a session's
 * `forkedAt` in file order is its parent's turn; a `forkedAt` this file lacks lies past its prefix. */
static const char *branches_past(const session_t *s, const json_t *header, const char *leaf_id, long target) {
    const json_t *at = json_get(header, "forkedAt");
    const char *branch_of = json_get_str(header, "branchOf");
    if (!session_fork_trigger_automatic(json_get_str(header, "forkTrigger")) || !branch_of || !at) return NULL;
    const char *forked_at = json_is_str(at) ? json_sv(at) : NULL;
    long end = entry_position(s, forked_at);
    bool copied = !leaf_id || (forked_at && (end < 0 || target <= end));
    return copied ? branch_of : NULL;
}

/* #readSessionHeader: the header of session `id` in `dir` from its file's first 64 KiB: `<time>_<id>.jsonl`, then
 * the files whose names carry no id (a resume by path kept writing them); NULL if absent (owned) */
static json_t *header_in_dir(const char *dir, const char *id) {
    dirlist_t dl;
    if (!dir || fs_list_dir(dir, &dl) != 0) return NULL;
    char *suffix = xasprintf("_%s.jsonl", id);
    json_t *found = NULL;
    for (int pass = 0; pass < 2 && !found; pass++)
        for (size_t i = 0; i < dl.n && !found; i++) {
            const char *nm = dl.v[i].name;
            if (dl.v[i].is_dir || !str_ends(nm, ".jsonl") || (pass ? strchr(nm, '_') != NULL : !str_ends(nm, suffix)))
                continue;
            char *p = path_join(dir, nm);
            size_t len = 0;
            bool trunc = false;
            char *data = fs_read_limit(p, 64 * 1024, &len, &trunc);
            free(p);
            strvec_t lines = data ? str_split_lines(data, len) : (strvec_t){0};
            free(data);
            for (size_t k = 0; k < lines.n && k < 8 && !found; k++) { /* the title slot, then the header */
                json_t *j = *lines.v[k] ? json_parse_str(lines.v[k]) : NULL;
                if (str_eq(json_get_str(j, "type"), "session") && str_eq(json_get_str(j, "id"), id)) found = j;
                else json_free(j);
            }
            strvec_free(&lines);
        }
    free(suffix);
    dirlist_free(&dl);
    return found;
}

/* resolveBranchOrigin: where a rewind, edit or retry keeping the conversation through `leaf_id` (NULL: nothing)
 * branches off: the nearest session up this one's `branchOf` chain whose own turns, not the prefix it copied, hold
 * it. Each step up reads that session's header from the session directory; one that cannot be read ends the walk at
 * its id. Owned. */
static char *branch_origin(const session_t *s, const char *leaf_id) {
    long target = entry_position(s, leaf_id);
    char *id = xstrdup(session_id(s));
    json_t *owned = NULL;
    const json_t *header = s->header;
    strvec_t seen = {0};
    strvec_push(&seen, id);
    for (;;) {
        const char *up = header ? branches_past(s, header, leaf_id, target) : NULL;
        if (!up || strvec_contains(&seen, up)) break;
        free(id);
        id = xstrdup(up);
        strvec_push(&seen, id);
        json_free(owned);
        owned = s->persist ? header_in_dir(s->dir, id) : NULL;
        header = owned;
    }
    json_free(owned);
    strvec_free(&seen);
    return id;
}

session_t *session_fork(const session_t *s, const char *leaf_id, const char *session_dir, const char *trigger) {
    return session_fork_id(s, leaf_id, session_dir, NULL, trigger);
}

session_t *session_fork_id(const session_t *s, const char *leaf_id, const char *session_dir, const char *new_id,
                           const char *trigger) {
    session_lock(s);
    session_t *n = session_create(session_cwd(s), session_dir ? session_dir : s->dir);
    if (new_id) session_set_id(n, new_id);
    if (s->title) { /* the fork keeps the session name (createBranchedSession / fork) */
        n->title = xstrdup(s->title);
        n->title_source = xstrdup(s->title_source ? s->title_source : "auto");
        json_set_str(n->header, "title", n->title);
        json_set_str(n->header, "titleSource", n->title_source);
    }
    json_set_str(n->header, "parentSession", session_id(s));
    /* what made the fork; a rewind, edit or retry also records the last entry it kept (null: none) and the session
     * whose own turn that is, the one it branches off in the conversation (omp dbafb047bc) */
    if (trigger) json_set_str(n->header, "forkTrigger", trigger);
    if (session_fork_trigger_automatic(trigger)) {
        const char *kept = leaf_id ? (*leaf_id ? leaf_id : NULL) : s->leaf_id;
        json_set(n->header, "forkedAt", kept ? json_str(kept) : json_null());
        char *origin = branch_origin(s, kept);
        json_set_str(n->header, "branchOf", origin);
        free(origin);
    }
    const char *inherited = json_get_str(s->header, "providerPromptCacheKey");
    if (!json_get(s->header, "taskPromptCacheKey")) json_set_str(n->header, "providerPromptCacheKey", inherited ? inherited : session_id(s));
    /* the fork keeps the source's extra workspace roots (minus its own cwd) */
    strvec_t roots = session_additional_dirs(s);
    session_set_additional_dirs(n, &roots);
    strvec_free(&roots);
    json_t *path = session_path_to(s, leaf_id ? leaf_id : s->leaf_id); /* "" names no entry: an empty fork */
    session_unlock(s);
    json_t *e;
    json_arr_foreach(path, i, e) {
        json_t *c = json_clone(e);
        const char *id = json_get_str(c, "id");
        json_push(n->entries, c);
        hmap_put(&n->by_id, id, c);
        free(n->leaf_id);
        n->leaf_id = xstrdup(id);
    }
    json_free(path);
    if (json_len(n->entries)) write_full(n);
    return n;
}

char *session_prompt_cache_key(const session_t *s) {
    session_lock(s);
    const char *k = json_get_str(s->header, "providerPromptCacheKey");
    char *r = k ? xstrdup(k) : NULL;
    session_unlock(s);
    return r;
}

void session_drop_prompt_cache_key(session_t *s) {
    session_lock(s);
    if (json_get(s->header, "providerPromptCacheKey")) {
        json_del(s->header, "providerPromptCacheKey");
        if (s->on_disk) write_full(s);
    }
    session_unlock(s);
}

/* SessionManager #forkBaseline (omp 7ec130f963): what the fork's copied entries and `tree_cost` (the subagent tree's
 * spend it carries) already spent, as sessionSpend splits it: completed `task` results carry their children's spend
 * inside the entries' cost, and the tree counts the same children, so the subagents take the larger. Nothing is
 * written when they spent nothing (a free session's fork keeps the cost segment hidden). AI credits are not tracked. */
void session_set_fork_baseline(session_t *s, double tree_cost) {
    session_lock(s);
    double cost = 0, task_cost = 0;
    const json_t *e;
    json_arr_foreach(s->entries, i, e) {
        const char *t = json_get_str(e, "type");
        const json_t *usage = NULL;
        bool task = false;
        if (str_eq(t, "model_usage")) usage = json_get_obj(e, "usage");
        else if (str_eq(t, "message")) {
            const json_t *m = json_get_obj(e, "message");
            const char *role = json_get_str(m, "role");
            if (str_eq(role, "assistant")) usage = json_get_obj(m, "usage");
            else if (str_eq(role, "toolResult") && str_eq(json_get_str(m, "toolName"), "task")) {
                usage = json_get_obj(json_get_obj(m, "details"), "usage");
                task = true;
            }
        }
        double c = json_get_num(json_get_obj(usage, "cost"), "total", 0);
        if (!isfinite(c)) continue;
        cost += c;
        if (task) task_cost += c;
    }
    double own = MAX(0, cost - task_cost), subagents = MAX(tree_cost > 0 ? tree_cost : 0, task_cost);
    if (own || subagents) {
        json_t *b = json_obj();
        json_set_num(b, "own", own);
        json_set_num(b, "subagents", subagents);
        json_set(s->header, "forkBaseline", b);
    } else {
        json_del(s->header, "forkBaseline");
    }
    session_rewrite(s);
    session_unlock(s);
}

/* ---------- multi-root workspace (session-workspace.ts + SessionManager workspace directories) ---------- */

char *session_normalize_workspace_dir(const char *dir, const char *base) { return path_abs(dir, base); }

strvec_t session_additional_dirs(const session_t *s) {
    strvec_t out = {0};
    json_t *x;
    session_lock(s);
    json_arr_foreach(json_get_arr(s->header, "additionalDirectories"), i, x) if (json_is_str(x)) strvec_push(&out, json_sv(x));
    session_unlock(s);
    return out;
}

/* header.additionalDirectories = dirs (key dropped when empty); rewrite a session already on disk */
static void store_dirs(session_t *s, const strvec_t *dirs) {
    session_lock(s);
    if (!dirs->n) json_del(s->header, "additionalDirectories");
    else {
        json_t *a = json_arr();
        for (size_t i = 0; i < dirs->n; i++) json_push_str(a, dirs->v[i]);
        json_set(s->header, "additionalDirectories", a);
    }
    session_rewrite(s);
    session_unlock(s);
}

int session_add_workspace_dir(session_t *s, const char *dir, char **resolved, char **err) {
    *resolved = NULL;
    *err = NULL;
    char *r = session_normalize_workspace_dir(dir, session_cwd(s));
    char *cwd = path_abs(session_cwd(s), NULL);
    bool is_cwd = !strcmp(r, cwd);
    free(cwd);
    if (is_cwd) {
        free(r);
        *err = xstrdup("The current working directory is already the primary workspace root.");
        return -1;
    }
    strvec_t cur = session_additional_dirs(s);
    if (strvec_contains(&cur, r)) {
        strvec_free(&cur);
        *resolved = r;
        return 0;
    }
    strvec_push(&cur, r);
    store_dirs(s, &cur);
    strvec_free(&cur);
    *resolved = r;
    return 1;
}

int session_remove_workspace_dir(session_t *s, const char *dir, char **resolved) {
    char *r = session_normalize_workspace_dir(dir, session_cwd(s));
    *resolved = r;
    strvec_t cur = session_additional_dirs(s), next = {0};
    bool hit = false;
    for (size_t i = 0; i < cur.n; i++) {
        char *n = path_abs(cur.v[i], NULL);
        if (!hit && !strcmp(n, r)) hit = true;
        else strvec_push(&next, cur.v[i]);
        free(n);
    }
    if (hit) store_dirs(s, &next);
    strvec_free(&cur);
    strvec_free(&next);
    return hit ? 1 : 0;
}

void session_set_additional_dirs(session_t *s, const strvec_t *dirs) {
    const char *cwd = session_cwd(s);
    strvec_t next = {0};
    for (size_t i = 0; i < dirs->n; i++) {
        char *r = session_normalize_workspace_dir(dirs->v[i], cwd);
        if (strcmp(r, cwd) != 0 && !strvec_contains(&next, r)) strvec_push(&next, r);
        free(r);
    }
    strvec_t cur = session_additional_dirs(s);
    bool same = cur.n == next.n;
    for (size_t i = 0; same && i < cur.n; i++) same = !strcmp(cur.v[i], next.v[i]);
    if (!same) store_dirs(s, &next);
    strvec_free(&cur);
    strvec_free(&next);
}

/* ---------- move (SessionManager.moveTo) ---------- */

static int move_path(const char *from, const char *to) {
    if (rename(from, to) == 0) return 0;
    if (errno != EXDEV) return -errno;
    size_t n = 0;
    char *data = fs_read(from, &n);
    if (!data) return -errno;
    int rc = fs_write_atomic(to, data, n, 0600);
    free(data);
    if (rc == 0) unlink(from);
    return rc;
}

static bool has_assistant(const session_t *s) {
    json_t *x;
    json_arr_foreach(s->entries, i, x) {
        if (str_eq(json_get_str(x, "type"), "message") && str_eq(json_get_str(json_get(x, "message"), "role"), "assistant"))
            return true;
    }
    return false;
}

static int move_locked(session_t *s, const char *new_cwd, char **err);

int session_move(session_t *s, const char *new_cwd, char **err) {
    session_lock(s);
    int rc = move_locked(s, new_cwd, err);
    session_unlock(s);
    return rc;
}

static int move_locked(session_t *s, const char *new_cwd, char **err) {
    *err = NULL;
    char *cwd = path_abs(new_cwd, NULL);
    char *old_cwd = path_abs(session_cwd(s), NULL);
    char *next_dir = s->persist ? session_dir_for_cwd(cwd) : NULL;
    char *new_file = s->file && next_dir ? path_join(next_dir, path_basename(s->file)) : NULL;
    int rc = 0;
    bool existed = s->file && fs_exists(s->file);
    if (!strcmp(cwd, old_cwd) && (!new_file || !strcmp(new_file, s->file))) goto out;
    if (new_file && strcmp(new_file, s->file) != 0) {
        fs_mkdir_p(next_dir, 0700);
        if (existed) {
            if (fs_exists(new_file)) {
                *err = xasprintf("Cannot move session to \"%s\": the destination already exists. Nothing was moved.", new_file);
                rc = -1;
                goto out;
            }
            int mr = move_path(s->file, new_file);
            if (mr != 0) {
                *err = xstrdup(strerror(-mr));
                rc = -1;
                goto out;
            }
        }
        /* artifacts (<file minus .jsonl>/) and the local:// root (<dir>/<id>/) follow the file */
        const char *sid = session_id(s);
        char *oa = str_ends(s->file, ".jsonl") ? xstrndup(s->file, strlen(s->file) - 6) : NULL;
        char *na = str_ends(new_file, ".jsonl") ? xstrndup(new_file, strlen(new_file) - 6) : NULL;
        char *ol = path_join(s->dir, sid), *nl = path_join(next_dir, sid);
        if (oa && na && fs_is_dir(oa) && !fs_exists(na) && rename(oa, na) != 0) LOGW("artifacts not moved: %s", strerror(errno));
        if (fs_is_dir(ol) && !fs_exists(nl) && rename(ol, nl) != 0) LOGW("local:// root not moved: %s", strerror(errno));
        free(oa);
        free(na);
        free(ol);
        free(nl);
        if (existed) { /* header.previousSessionFiles */
            if (!json_get_arr(s->header, "previousSessionFiles")) json_set(s->header, "previousSessionFiles", json_arr());
            json_t *prev = json_get_arr(s->header, "previousSessionFiles");
            bool dup = false;
            json_t *x;
            json_arr_foreach(prev, i, x) dup |= str_eq(json_sv(x), s->file);
            if (!dup) json_push_str(prev, s->file);
        }
        free(s->file);
        s->file = new_file;
        new_file = NULL;
        free(s->dir);
        s->dir = next_dir;
        next_dir = NULL;
        s->dir_known = false; /* the journal lives in another directory now */
    }
    json_set_str(s->header, "cwd", cwd);
    /* re-filter the extra roots: the new cwd may have been one of them */
    strvec_t roots = session_additional_dirs(s), keep = {0};
    for (size_t i = 0; i < roots.n; i++)
        if (strcmp(roots.v[i], cwd) != 0) strvec_push(&keep, roots.v[i]);
    if (!keep.n) json_del(s->header, "additionalDirectories");
    else if (keep.n != roots.n) {
        json_t *a = json_arr();
        for (size_t i = 0; i < keep.n; i++) json_push_str(a, keep.v[i]);
        json_set(s->header, "additionalDirectories", a);
    }
    strvec_free(&roots);
    strvec_free(&keep);
    if (s->persist && s->file && (existed || has_assistant(s))) write_full(s);
out:
    free(cwd);
    free(old_cwd);
    free(next_dir);
    free(new_file);
    return rc;
}

/* ---------- pins (session-pins.ts: <agent>/session-pins.json, a tab-indented JSON array of ids) ---------- */

static strvec_t pins_read(const char *path) {
    strvec_t out = {0};
    size_t n = 0;
    char *data = fs_read(path, &n);
    json_t *j = data ? json_parse(data, n, NULL) : NULL;
    free(data);
    json_t *x;
    json_arr_foreach(json_is_arr(j) ? j : NULL, i, x) if (json_is_str(x)) strvec_push(&out, json_sv(x));
    json_free(j);
    return out;
}

bool session_is_pinned(const char *id) {
    char *p = omc_agent_path("session-pins.json");
    strvec_t pins = pins_read(p);
    bool r = id && strvec_contains(&pins, id);
    strvec_free(&pins);
    free(p);
    return r;
}

void session_pins_sync(void);

/* updateSessionPin: read-modify-write under the file lock, atomic replace; `want` 1 pin, 0 unpin, -1 toggle. Returns whether it was
 * pinned before the update, -1 (+ *err) on failure. */
static int pin_update(const char *id, int want, char **err) {
    *err = NULL;
    char *p = omc_agent_path("session-pins.json");
    fs_mkdir_p(omc_agent_dir(), 0700);
    char *lockp = xasprintf("%s.lock", p);
    int lfd = open(lockp, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lfd >= 0) flock(lfd, LOCK_EX);
    strvec_t pins = pins_read(p), next = {0};
    bool was = strvec_contains(&pins, id);
    for (size_t i = 0; i < pins.n; i++)
        if (strcmp(pins.v[i], id) != 0) strvec_push(&next, pins.v[i]);
    if (want < 0 ? !was : want) strvec_push(&next, id);
    sb_t b = SB_INIT;
    if (!next.n) sb_append(&b, "[]");
    else {
        sb_append(&b, "[\n");
        for (size_t i = 0; i < next.n; i++) {
            char *q = json_quote(next.v[i]);
            sb_appendf(&b, "\t%s%s\n", q, i + 1 < next.n ? "," : "");
            free(q);
        }
        sb_putc(&b, ']');
    }
    int rc = fs_write_atomic(p, b.s, b.len, 0600);
    sb_free(&b);
    if (lfd >= 0) {
        flock(lfd, LOCK_UN);
        close(lfd);
    }
    free(lockp);
    free(p);
    strvec_free(&pins);
    strvec_free(&next);
    if (rc != 0) {
        *err = xasprintf("Failed to save session pins: %s", strerror(-rc));
        return -1;
    }
    session_pins_sync();
    return was ? 1 : 0;
}

int session_pin_toggle(const char *id, char **err) {
    int was = pin_update(id, -1, err);
    return was < 0 ? -1 : !was;
}

int session_pin_clear(const char *id, char **err) { return pin_update(id, 0, err); }

/* the set the status line reads every frame, refreshed at startup, on a session switch and after every update of ours */
static strvec_t g_pin_cache;
static pthread_mutex_t g_pin_mu = PTHREAD_MUTEX_INITIALIZER;

void session_pins_sync(void) {
    char *p = omc_agent_path("session-pins.json");
    strvec_t pins = pins_read(p);
    free(p);
    pthread_mutex_lock(&g_pin_mu);
    strvec_free(&g_pin_cache);
    g_pin_cache = pins;
    pthread_mutex_unlock(&g_pin_mu);
}

bool session_pin_cached(const char *id) {
    if (!id) return false;
    pthread_mutex_lock(&g_pin_mu);
    bool r = strvec_contains(&g_pin_cache, id);
    pthread_mutex_unlock(&g_pin_mu);
    return r;
}

/* ---------- listing ---------- */

static void session_info_free(session_info_t *i) {
    free(i->path);
    free(i->id);
    free(i->cwd);
    free(i->title);
    free(i->first_message);
    free(i->parent);
    free(i->fork_trigger);
    free(i->branch_of);
    free(i->link);
}

/* an ISO-8601 UTC timestamp (`2026-01-02T03:04:05.678Z`) in ms, 0 when unreadable */
static int64_t iso_ms(const char *s) {
    struct tm tm = {0};
    int ms = 0;
    if (!s || sscanf(s, "%d-%d-%dT%d:%d:%d.%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min,
                     &tm.tm_sec, &ms) < 6)
        return 0;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    time_t t = timegm(&tm);
    return t == (time_t)-1 ? 0 : (int64_t)t * 1000 + ms;
}

/* the listing's facts from a session header: id, cwd, creation time and what it was forked from */
static void info_from_header(session_info_t *info, const json_t *h) {
    static const char *const TRIGGERS[] = {"rewind", "edit",     "retry",  "fork", "btw",
                                           "tan",    "transfer", "collab", "task", "linked"};
    info->id = xstrdup(json_get_str(h, "id"));
    info->cwd = xstrdup(json_get_str(h, "cwd"));
    info->created_ms = iso_ms(json_get_str(h, "timestamp"));
    const char *p = json_get_str(h, "parentSession"), *t = json_get_str(h, "forkTrigger"), *b = json_get_str(h, "branchOf");
    if (p && *p) info->parent = xstrdup(p);
    for (size_t k = 0; t && k < ARRAY_LEN(TRIGGERS); k++)
        if (!strcmp(t, TRIGGERS[k])) info->fork_trigger = xstrdup(t);
    if (b) info->branch_of = xstrdup(b);
}

void session_list_free(session_list_t *l) {
    for (size_t i = 0; i < l->n; i++) session_info_free(&l->v[i]);
    vec_free(l);
}

char *session_recorded_cwd(const char *path) {
    bool trunc = false;
    size_t len;
    char *data = fs_read_limit(path, 1u << 20, &len, &trunc);
    if (!data) return NULL;
    strvec_t lines = str_split_lines(data, len);
    free(data);
    char *cwd = NULL;
    for (size_t i = 0; i < lines.n && i < 8 && !cwd; i++) { /* the title slot, then the header */
        json_t *j = *lines.v[i] ? json_parse_str(lines.v[i]) : NULL;
        if (str_eq(json_get_str(j, "type"), "session") && json_get_str(j, "cwd")) cwd = xstrdup(json_get_str(j, "cwd"));
        json_free(j);
    }
    strvec_free(&lines);
    return cwd;
}


char *session_skill_prompt_title(const json_t *e) {
    if (!str_eq(json_get_str(e, "customType"), "skill-prompt") || !str_eq(json_get_str(e, "attribution"), "user")) return NULL;
    const json_t *d = json_get(e, "details");
    const char *chip = json_get_str(d, "__queueChipText"), *prompt = json_get_str(d, "prompt");
    char *t = str_trim(chip ? chip : "");
    if (*t) return t;
    free(t);
    t = str_trim(prompt ? prompt : "");
    if (*t) return t;
    free(t);
    char *name = str_trim(json_get_str(d, "name") ? json_get_str(d, "name") : "");
    char *args = str_trim(json_get_str(d, "args") ? json_get_str(d, "args") : "");
    char *r = *name && *args ? xasprintf("/skill:%s %s", name, args) : *name ? xasprintf("/skill:%s", name) : xstrdup(args);
    free(name);
    free(args);
    if (!*r) {
        free(r);
        return NULL;
    }
    return r;
}

static bool read_info(const char *path, session_info_t *info) {
    memset(info, 0, sizeof(*info));
    bool trunc = false;
    size_t len;
    char *data = fs_read_limit(path, 4u << 20, &len, &trunc);
    if (!data) return false;
    strvec_t lines = str_split_lines(data, len);
    free(data);
    bool ok = false;
    for (size_t i = 0; i < lines.n; i++) {
        if (!*lines.v[i]) continue;
        json_t *j = json_parse_str(lines.v[i]);
        const char *t = json_get_str(j, "type");
        if (str_eq(t, "title") && !info->title) {
            const char *tt = json_get_str(j, "title");
            if (tt && *tt) info->title = xstrdup(tt);
        } else if (str_eq(t, "session") && !ok) { /* the first header wins, as in session_open */
            ok = true;
            info_from_header(info, j);
            if (!info->title && json_get_str(j, "title")) info->title = xstrdup(json_get_str(j, "title"));
        } else if (str_eq(t, "custom_message") && !info->first_message) {
            /* a skill-started session previews by its `/skill:<name> [args]`, never the expanded SKILL.md (omp
             * a5875b69f4, 4b0544947a titleTextFromSkillPrompt) */
            info->first_message = session_skill_prompt_title(j);
        } else if (str_eq(t, "message")) {
            json_t *m = json_get(j, "message");
            const char *role = json_get_str(m, "role");
            if (role && (!strcmp(role, "user") || !strcmp(role, "assistant"))) info->message_count++;
            if (str_eq(role, "user") && !info->first_message) {
                json_t *c = json_get(m, "content");
                if (json_is_str(c)) info->first_message = xstrdup(json_sv(c));
                else {
                    json_t *b;
                    json_arr_foreach(c, k, b) {
                        if (!info->first_message && str_eq(json_get_str(b, "type"), "text"))
                            info->first_message = xstrdup(json_get_str(b, "text"));
                    }
                }
            }
        }
        json_free(j);
    }
    strvec_free(&lines);
    if (!ok) {
        session_info_free(info);
        return false;
    }
    info->path = xstrdup(path);
    info->mtime_ms = fs_mtime_ms(path);
    return true;
}

/* a preliminary row: what the first bytes of the file say. The header holds the title slot, so nothing past it is read
 * (no prompts, status or counts). *is_session tells a session file from any other. */
static bool read_head_info(const char *path, session_info_t *info, bool *is_session) {
    memset(info, 0, sizeof(*info));
    *is_session = false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char head[8192];
    size_t n = fread(head, 1, sizeof head - 1, f);
    fclose(f);
    head[n] = 0;
    /* the session header and the title slot beside it; a header past the window waits for the full scan */
    char *line = head;
    for (int k = 0; k < 2; k++) {
        char *nl = strchr(line, '\n');
        if (!nl) break;
        *nl = 0;
        json_t *j = json_parse_str(line);
        const char *type = json_get_str(j, "type");
        const char *title = json_get_str(j, "title");
        if (str_eq(type, "session")) {
            *is_session = true;
            info_from_header(info, j);
        }
        if ((str_eq(type, "session") || str_eq(type, "title")) && title && *title && !info->title) info->title = xstrdup(title);
        json_free(j);
        line = nl + 1;
    }
    if (!*is_session || !info->title) {
        session_info_free(info);
        memset(info, 0, sizeof(*info));
        return false;
    }
    info->path = xstrdup(path);
    info->mtime_ms = fs_mtime_ms(path);
    return info->title != NULL;
}

static int cmp_info(const void *a, const void *b) {
    int64_t x = ((const session_info_t *)a)->mtime_ms, y = ((const session_info_t *)b)->mtime_ms;
    return x < y ? 1 : x > y ? -1 : 0;
}

/* ---------- folder links (/switch-folder, omc-only) ----------
 * `<id>.link.json` in a project's session dir lists a session that lives in another project's dir: that folder's
 * listing (/resume, --continue, resume by id) shows it, opening the original file, so both folders hold one session.
 * The all-projects listing skips links, so each session shows once there. */
#define LINK_SUFFIX ".link.json"

/* the session file a link names (owned), re-found by its id when the file moved (/move) and the link rewritten; a
 * link whose session is gone is removed. NULL then. */
static char *link_resolve(const char *link_file) {
    char *text = fs_read(link_file, NULL);
    json_t *j = text ? json_parse_str(text) : NULL;
    free(text);
    const char *target = json_get_str(j, "target"), *id = json_get_str(j, "id");
    char *found = NULL;
    if (str_eq(json_get_str(j, "type"), "omc-session-link") && target && fs_is_file(target)) found = xstrdup(target);
    else if (str_eq(json_get_str(j, "type"), "omc-session-link") && id && session_id_valid(id)) {
        found = session_file_by_id(id, NULL, true);
        if (found) {
            json_set_str(j, "target", found);
            char *fixed = json_dump(j, 2);
            fs_write_atomic(link_file, fixed, strlen(fixed), 0600);
            free(fixed);
        } else {
            unlink(link_file);
        }
    }
    json_free(j);
    return found;
}

static void list_dir(const char *dir, session_list_t *out, bool titled, bool links) {
    dirlist_t dl;
    if (fs_list_dir(dir, &dl) != 0) return;
    for (size_t i = 0; i < dl.n; i++) {
        if (dl.v[i].is_dir || !str_ends(dl.v[i].name, ".jsonl")) continue;
        char *p = path_join(dir, dl.v[i].name);
        session_info_t info;
        bool is_session;
        if (titled ? read_head_info(p, &info, &is_session) : read_info(p, &info)) vec_push(out, info);
        free(p);
    }
    for (size_t i = 0; links && i < dl.n; i++) {
        if (dl.v[i].is_dir || !str_ends(dl.v[i].name, LINK_SUFFIX)) continue;
        char *lf = path_join(dir, dl.v[i].name), *target = link_resolve(lf);
        bool dup = false;
        for (size_t k = 0; target && k < out->n && !dup; k++) dup = str_eq(out->v[k].path, target);
        session_info_t info;
        bool is_session;
        if (target && !dup && (titled ? read_head_info(target, &info, &is_session) : read_info(target, &info))) {
            info.link = lf;
            lf = NULL;
            vec_push(out, info);
        }
        free(target);
        free(lf);
    }
    dirlist_free(&dl);
    if (out->n > 1) xqsort(out->v, out->n, sizeof(session_info_t), cmp_info);
}

int session_list(const char *dir, session_list_t *out) {
    memset(out, 0, sizeof(*out));
    if (!fs_is_dir(dir)) return -1;
    list_dir(dir, out, false, true);
    return 0;
}

int session_list_titled(const char *dir, session_list_t *out) {
    memset(out, 0, sizeof(*out));
    if (!fs_is_dir(dir)) return -1;
    list_dir(dir, out, true, true);
    return 0;
}

bool session_linked_in(const char *dir, const char *id) {
    if (!dir || !id || !session_id_valid(id)) return false;
    char *name = xasprintf("%s" LINK_SUFFIX, id), *lf = path_join(dir, name);
    bool linked = fs_is_file(lf);
    free(lf);
    free(name);
    return linked;
}

int session_link_here(const char *target, const char *dir, char **link_out, char **err) {
    *err = NULL;
    if (link_out) *link_out = NULL;
    session_info_t info;
    char *abs = path_abs(target, NULL), *tdir = path_dirname(abs), *ndir = path_abs(dir, NULL);
    int rc = -1;
    if (!read_info(abs, &info)) {
        *err = xasprintf("%s is not a session file", abs);
        goto out;
    }
    if (str_eq(tdir, ndir)) *err = xstrdup("This session already belongs to this folder.");
    else if (!info.id || !session_id_valid(info.id)) *err = xasprintf("%s has no valid session id", abs);
    else {
        char *name = xasprintf("%s" LINK_SUFFIX, info.id), *lf = path_join(ndir, name);
        json_t *j = json_obj();
        json_set_str(j, "type", "omc-session-link");
        json_set_int(j, "version", 1);
        json_set_str(j, "id", info.id);
        json_set_str(j, "target", abs);
        if (info.cwd) json_set_str(j, "fromCwd", info.cwd);
        json_set(j, "linkedAt", json_str_own(iso8601_now()));
        char *text = json_dump(j, 2);
        fs_mkdir_p(ndir, 0700);
        int w = fs_write_atomic(lf, text, strlen(text), 0600);
        if (w != 0) *err = xasprintf("cannot write %s: %s", lf, strerror(-w));
        else {
            rc = 0;
            if (link_out) {
                *link_out = lf;
                lf = NULL;
            }
        }
        free(text);
        json_free(j);
        free(lf);
        free(name);
    }
    session_info_free(&info);
out:
    free(abs);
    free(tdir);
    free(ndir);
    return rc;
}

/* a store's project directories: not the artifact directory beside a transcript `<name>.jsonl`, whose files are the
 * session's subagents (omp 753493ba93); the default store has no such pairs. `v` names them (freed by the caller) */
static char *store_projects(const char *store, strvec_t *v) {
    char *root = store ? xstrdup(store) : omc_agent_path("sessions");
    dirlist_t dl;
    if (fs_list_dir(root, &dl) != 0) return root;
    for (size_t i = 0; i < dl.n; i++) {
        if (!dl.v[i].is_dir) continue;
        char *own = xasprintf("%s.jsonl", dl.v[i].name);
        bool artifacts = false;
        for (size_t k = 0; store && k < dl.n && !artifacts; k++) artifacts = !strcmp(dl.v[k].name, own);
        if (!artifacts) strvec_push_own(v, path_join(root, dl.v[i].name));
        free(own);
    }
    dirlist_free(&dl);
    return root;
}

char *session_store_of(const char *session_dir) {
    if (!session_dir || !*session_dir) return NULL;
    char *all = omc_agent_path("sessions"), *root = path_abs(all, NULL), *dir = path_abs(session_dir, NULL), *up = path_dirname(dir);
    if (!strcmp(dir, root) || !strcmp(up, root)) {
        free(dir);
        dir = NULL;
    }
    free(all), free(root), free(up);
    return dir;
}

int session_list_store(const char *store, bool titled, session_list_t *out) {
    memset(out, 0, sizeof(*out));
    strvec_t projects = {0};
    char *root = store_projects(store, &projects);
    if (store) list_dir(root, out, titled, false); /* the transcripts of the launch directory itself */
    for (size_t i = 0; i < projects.n; i++) {
        session_list_t sub = {0};
        list_dir(projects.v[i], &sub, titled, false);
        for (size_t k = 0; k < sub.n; k++) vec_push(out, sub.v[k]);
        vec_free(&sub);
    }
    strvec_free(&projects);
    free(root);
    if (out->n > 1) xqsort(out->v, out->n, sizeof(session_info_t), cmp_info);
    return 0;
}

int session_list_all(session_list_t *out) { return session_list_store(NULL, false, out); }

bool session_dir_has_sessions(const char *dir) {
    dirlist_t dl;
    if (fs_list_dir(dir, &dl) != 0) return false;
    bool found = false;
    for (size_t i = 0; i < dl.n && !found; i++) {
        if (dl.v[i].is_dir || !str_ends(dl.v[i].name, ".jsonl")) continue;
        char *p = path_join(dir, dl.v[i].name);
        session_info_t info;
        bool is_session;
        bool titled = read_head_info(p, &info, &is_session);
        if (titled) session_info_free(&info);
        found = is_session;
        if (!found && read_info(p, &info)) { /* a header past the head window */
            session_info_free(&info);
            found = true;
        }
        free(p);
    }
    dirlist_free(&dl);
    return found;
}

bool session_any_sessions(const char *store) {
    strvec_t projects = {0};
    char *root = store_projects(store, &projects);
    bool found = store && session_dir_has_sessions(root);
    for (size_t i = 0; i < projects.n && !found; i++) found = session_dir_has_sessions(projects.v[i]);
    strvec_free(&projects);
    free(root);
    return found;
}

void session_list_remove(session_list_t *l, size_t i) {
    if (i >= l->n) return;
    session_info_free(&l->v[i]);
    memmove(&l->v[i], &l->v[i + 1], (l->n - i - 1) * sizeof l->v[0]);
    l->n--;
}

session_t *session_continue_recent(const char *cwd, const char *session_dir) {
    char *dir = session_dir ? xstrdup(session_dir) : session_dir_for_cwd(cwd);
    session_list_t l;
    session_t *s = NULL;
    /* the newest session no other running process writes (omp 6dbf727b49): resuming one that is open elsewhere would
     * fork the running conversation; with none left the caller starts a new session */
    if (session_list(dir, &l) == 0)
        for (size_t i = 0; i < l.n && !s; i++)
            if (!session_lease_held(l.v[i].id)) s = session_open(l.v[i].path, NULL);
    session_list_free(&l);
    free(dir);
    return s;
}

char *session_resolve(const char *query, const char *cwd) {
    if (fs_is_file(query)) return path_abs(query, NULL);
    char *dir = session_dir_for_cwd(cwd);
    session_list_t l;
    char *found = NULL;
    for (int pass = 0; pass < 2 && !found; pass++) {
        if (pass == 0) session_list(dir, &l);
        else session_list_all(&l);
        for (size_t i = 0; i < l.n && !found; i++) {
            if ((l.v[i].id && strstr(l.v[i].id, query)) || strstr(l.v[i].path, query))
                found = xstrdup(l.v[i].path);
        }
        session_list_free(&l);
    }
    free(dir);
    return found;
}

/* ---------- export ---------- */

static void md_content(sb_t *b, const json_t *content) {
    if (json_is_str(content)) {
        sb_append(b, json_sv(content));
        return;
    }
    json_t *blk;
    json_arr_foreach(content, i, blk) {
        const char *t = json_get_str(blk, "type");
        if (str_eq(t, "text")) sb_appendf(b, "%s\n", json_get_str(blk, "text"));
        else if (str_eq(t, "thinking")) {
            char *q = str_indent(json_get_str(blk, "thinking") ? json_get_str(blk, "thinking") : "", "> ");
            sb_appendf(b, "%s\n\n", q);
            free(q);
        } else if (str_eq(t, "toolCall")) {
            char *args = json_dump(json_get(blk, "arguments"), 2);
            sb_appendf(b, "**Tool call `%s`**\n```json\n%s\n```\n", json_get_str(blk, "name"), args);
            free(args);
        } else if (str_eq(t, "image")) {
            sb_append(b, "[image]\n");
        }
    }
}

char *session_export_markdown(const session_t *s) {
    sb_t b = SB_INIT;
    session_lock(s);
    sb_appendf(&b, "# %s\n\n", s->title ? s->title : "Session");
    sb_appendf(&b, "- Session: `%s`\n- Directory: `%s`\n- Created: %s\n\n", session_id(s), session_cwd(s),
               json_get_str(s->header, "timestamp"));
    json_t *path = session_current_path(s);
    session_unlock(s);
    json_t *e;
    json_arr_foreach(path, i, e) {
        if (!str_eq(json_get_str(e, "type"), "message")) continue;
        json_t *m = json_get(e, "message");
        const char *role = json_get_str(m, "role");
        if (str_eq(role, "user")) sb_append(&b, "## User\n\n");
        else if (str_eq(role, "assistant")) sb_appendf(&b, "## Assistant (%s)\n\n", json_get_str(m, "model"));
        else if (str_eq(role, "toolResult")) sb_appendf(&b, "### Tool result: %s%s\n\n", json_get_str(m, "toolName"),
                                                      json_get_bool(m, "isError", false) ? " (error)" : "");
        else continue;
        if (str_eq(role, "toolResult")) sb_append(&b, "```\n");
        md_content(&b, json_get(m, "content"));
        if (str_eq(role, "toolResult")) sb_append(&b, "```\n");
        sb_putc(&b, '\n');
    }
    json_free(path);
    return sb_detach(&b);
}

