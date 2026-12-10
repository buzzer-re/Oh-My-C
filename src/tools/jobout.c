/* jobout.c - line-addressable job output (see jobout.h) */
#include "jobout.h"

#include "outsink.h"

#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

struct ljournal {
    pthread_mutex_t mu;
    int refs;
    sb_t buf;            /* the retained bytes */
    int64_t bytes, lines; /* written; complete lines written */
    int64_t retained_lf;  /* line feeds in buf */
    bool cut_head;        /* buf starts inside a line */
    bool fragment, open, binary;
    int64_t modified;
};

ljournal_t *lj_new(void) {
    ljournal_t *lj = xcalloc(1, sizeof *lj);
    pthread_mutex_init(&lj->mu, NULL);
    lj->refs = 1;
    lj->open = true;
    return lj;
}

ljournal_t *lj_ref(ljournal_t *lj) {
    if (!lj) return NULL;
    pthread_mutex_lock(&lj->mu);
    lj->refs++;
    pthread_mutex_unlock(&lj->mu);
    return lj;
}

void lj_unref(ljournal_t *lj) {
    if (!lj) return;
    pthread_mutex_lock(&lj->mu);
    bool last = --lj->refs == 0;
    pthread_mutex_unlock(&lj->mu);
    if (!last) return;
    sb_free(&lj->buf);
    pthread_mutex_destroy(&lj->mu);
    free(lj);
}

static int64_t count_lf(const char *s, size_t n) {
    int64_t c = 0;
    for (const char *p = s, *e = s + n; (p = memchr(p, '\n', (size_t)(e - p))); p++) c++;
    return c;
}

void lj_push(ljournal_t *lj, const char *data, size_t len) {
    if (!lj || !len) return;
    pthread_mutex_lock(&lj->mu);
    if (!lj->open) {
        pthread_mutex_unlock(&lj->mu);
        return;
    }
    lj->modified = now_ms();
    if (memchr(data, 0, len)) lj->binary = true;
    lj->fragment = data[len - 1] != '\n';
    int64_t lf = count_lf(data, len);
    lj->bytes += (int64_t)len;
    lj->lines += lf;
    lj->retained_lf += lf;
    sb_appendn(&lj->buf, data, len);
    /* trimmed in steps, so a stream of small writes does not move the whole ring each time */
    if (lj->buf.len > JOBOUT_RETAINED_BYTES + JOBOUT_RETAINED_BYTES / 16) {
        size_t drop = lj->buf.len - JOBOUT_RETAINED_BYTES;
        lj->retained_lf -= count_lf(lj->buf.s, drop);
        lj->cut_head = lj->buf.s[drop - 1] != '\n';
        memmove(lj->buf.s, lj->buf.s + drop, lj->buf.len - drop);
        sb_truncate(&lj->buf, lj->buf.len - drop);
    }
    pthread_mutex_unlock(&lj->mu);
}

void lj_end(ljournal_t *lj) {
    if (!lj) return;
    pthread_mutex_lock(&lj->mu);
    lj->open = false;
    pthread_mutex_unlock(&lj->mu);
}

static void info_locked(const ljournal_t *lj, jobout_info_t *i) {
    i->bytes = lj->bytes;
    i->modified = lj->modified;
    i->lines = lj->lines + (!lj->open && lj->fragment && lj->bytes > 0);
    i->partial = lj->open && lj->fragment && lj->bytes > 0;
    i->first_kept = lj->lines - lj->retained_lf + 1 + lj->cut_head;
    i->open = lj->open;
    i->binary = lj->binary;
}

void lj_info(ljournal_t *lj, jobout_info_t *info) {
    memset(info, 0, sizeof *info);
    if (!lj) return;
    pthread_mutex_lock(&lj->mu);
    info_locked(lj, info);
    pthread_mutex_unlock(&lj->mu);
}

char *jobout_normalize_line(const char *s, size_t len) {
    if (len && s[len - 1] == '\r') len--;
    for (size_t i = len; i > 0; i--)
        if (s[i - 1] == '\r') {
            s += i;
            len -= i;
            break;
        }
    size_t n;
    char *clean = out_sanitize(s, len, &n);
    sb_t b = SB_INIT;
    for (size_t i = 0; i < n; i++) {
        if (clean[i] == '\t') sb_append(&b, "   ");
        else if (clean[i] == '\n') sb_putc(&b, ' ');
        else sb_putc(&b, clean[i]);
    }
    free(clean);
    return sb_detach(&b);
}

/* lines of buf whose first (possibly cut) line is number `first`, the complete ones up to `total`, from `from` on */
static int64_t read_buf(const char *buf, size_t len, int64_t first, int64_t total, int64_t from, int64_t max, strvec_t *out) {
    int64_t number = first, got_from = 0;
    size_t start = 0;
    for (size_t end = 0; end <= len && number <= total && max > 0; end++) {
        if (end != len && buf[end] != '\n') continue;
        if (end == len && end == start) break;
        if (number >= from) {
            if (!got_from) got_from = number;
            strvec_push_own(out, jobout_normalize_line(buf + start, end - start));
            max--;
        }
        number++;
        start = end + 1;
    }
    return got_from ? got_from : from;
}

static int64_t clamp_from(int64_t from, int64_t first_kept, int64_t total, int64_t max, bool newest) {
    if (from < first_kept) from = first_kept;
    if (newest && total - max + 1 > from) from = total - max + 1;
    return from < 1 ? 1 : from;
}

int64_t lj_read(ljournal_t *lj, int64_t from, int64_t max, bool newest, strvec_t *out) {
    if (!lj) return from;
    pthread_mutex_lock(&lj->mu);
    jobout_info_t i;
    info_locked(lj, &i);
    from = clamp_from(from, i.first_kept, i.lines, max, newest);
    int64_t r = from;
    if (!i.binary && from <= i.lines && max > 0)
        r = read_buf(lj->buf.s ? lj->buf.s : "", lj->buf.len, i.first_kept - lj->cut_head, i.lines, from, max, out);
    pthread_mutex_unlock(&lj->mu);
    return r;
}

/* the retained tail of a file: its bytes, the line number they start at and whether that line is cut */
static char *file_tail(const char *path, size_t *len, jobout_info_t *info, int64_t *first) {
    memset(info, 0, sizeof *info);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return NULL;
    }
    int64_t size = st.st_size, skip = size > JOBOUT_RETAINED_BYTES ? size - JOBOUT_RETAINED_BYTES : 0, before = 0;
    char buf[65536];
    char last = '\n';
    for (int64_t done = 0; done < skip;) {
        ssize_t r = read(fd, buf, (size_t)MIN((int64_t)sizeof buf, skip - done));
        if (r <= 0) break;
        before += count_lf(buf, (size_t)r);
        last = buf[r - 1];
        done += r;
    }
    sb_t tail = SB_INIT;
    ssize_t r;
    while ((r = read(fd, buf, sizeof buf)) > 0) sb_appendn(&tail, buf, (size_t)r);
    close(fd);
    int64_t lf = count_lf(tail.s ? tail.s : "", tail.len);
    bool cut = skip > 0 && last != '\n';
    info->bytes = size;
    info->modified = (int64_t)st.st_mtime * 1000;
    info->lines = before + lf;
    info->partial = tail.len && tail.s[tail.len - 1] != '\n';
    info->first_kept = before + 1 + cut;
    info->open = true;
    info->binary = tail.len && memchr(tail.s, 0, tail.len) != NULL;
    *first = before + 1;
    *len = tail.len;
    return tail.s ? sb_detach(&tail) : xstrdup("");
}

bool jobout_file_info(const char *path, jobout_info_t *info) {
    size_t len;
    int64_t first;
    char *t = file_tail(path, &len, info, &first);
    free(t);
    return t != NULL;
}

int64_t jobout_file_read(const char *path, int64_t from, int64_t max, bool newest, strvec_t *out) {
    size_t len;
    int64_t first;
    jobout_info_t i;
    char *t = file_tail(path, &len, &i, &first);
    if (!t) return from;
    from = clamp_from(from, i.first_kept, i.lines, max, newest);
    int64_t r = from;
    if (!i.binary && from <= i.lines && max > 0) r = read_buf(t, len, first, i.lines, from, max, out);
    free(t);
    return r;
}
