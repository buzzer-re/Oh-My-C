/* external_editor.c - see external_editor.h */
#include "coding/external_editor.h"

#include "core/fs.h"
#include "core/proc.h"

#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define POLL_MS 50 /* how often the file is looked at, and LIVE_EDIT_SETTLE_MS: an in-place save truncates, then writes */

typedef struct {
    char *cmd, *dir, *file;
    char *last; /* as handed over */
    editor_save_fn on_save;
    void *ud;
    pthread_t runner;
    pthread_mutex_t mu;
    pthread_cond_t closed;
    bool done;
} live_t;

char *editor_tern_command(void) {
    const char *raw = env_get("TERN_EXE");
    char *tern = raw ? str_trim(raw) : NULL, *cmd = NULL;
    if (tern && *tern) {
#ifdef _WIN32
        cmd = xasprintf("\"%s\" open --wait --split right", tern);
#else
        /* sh expands `$`, backticks and `"` inside double quotes; single quotes keep the path literal */
        char *quoted = str_replace(tern, "'", "'\\''");
        cmd = xasprintf("'%s' open --wait --split right", quoted);
        free(quoted);
#endif
    }
    free(tern);
    return cmd;
}

/* resolveEditorSpawnCommand, with no share in the terminal: the UI stays up */
static void *run_editor(void *ud) {
    live_t *l = ud;
    int code = -1;
#ifdef _WIN32
    char *path = str_replace(l->file, "/", "\\"), *line = xasprintf("\"%s \"%s\"\"", l->cmd, path);
    char *argv[] = {"cmd.exe", "/d", "/s", "/c", line, NULL};
    pid_t pid = omc_win_spawn(argv, &(omc_win_spawn_opts_t){.fd_in = -1, .fd_out = -1, .fd_err = -1, .hidden = true, .verbatim = true});
    int status = -1;
    if (pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status)) code = WEXITSTATUS(status);
    free(line), free(path);
    if (code != 0) LOGW("Live editor exited with an error: %s: %d", l->cmd, code);
#else
    char *line = xasprintf("%s \"$1\"", l->cmd);
    const char *argv[] = {"/bin/sh", "-c", line, "sh", l->file, NULL};
    proc_result_t r = {0};
    if (proc_run(argv, &(proc_opts_t){.max_output = 4096}, &r) == 0) code = r.exit_code;
    if (code != 0) LOGW("Live editor exited with an error: %s: %d: %s", l->cmd, code, r.err ? r.err : "");
    proc_result_free(&r);
    free(line);
#endif
    pthread_mutex_lock(&l->mu);
    l->done = true;
    pthread_cond_signal(&l->closed);
    pthread_mutex_unlock(&l->mu);
    return NULL;
}

static void drop_newline(char *text) {
    size_t n = strlen(text);
    if (n && text[n - 1] == '\n') text[n - 1] = 0;
}

static void look(live_t *l) {
    size_t n;
    char *text = fs_read(l->file, &n);
    if (!text) return; /* being replaced: the next look reads the new file */
    drop_newline(text);
    if (!strcmp(text, l->last)) {
        free(text);
        return;
    }
    free(l->last);
    l->last = xstrdup(text);
    l->on_save(l->ud, text);
}

static bool same_file(const struct stat *a, const struct stat *b) {
    return a->st_ino == b->st_ino && a->st_size == b->st_size && a->st_mtim.tv_sec == b->st_mtim.tv_sec && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec;
}

static void *watch(void *ud) {
    live_t *l = ud;
    struct stat read, seen, now;
    if (stat(l->file, &read) != 0) memset(&read, 0, sizeof read);
    seen = read;
    pthread_mutex_lock(&l->mu);
    while (!l->done) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += POLL_MS * 1000000L;
        if (until.tv_nsec >= 1000000000L) until.tv_sec++, until.tv_nsec -= 1000000000L;
        pthread_cond_timedwait(&l->closed, &l->mu, &until);
        if (l->done || stat(l->file, &now) != 0) continue;
        bool settled = same_file(&now, &seen);
        seen = now;
        if (!settled || same_file(&now, &read)) continue;
        read = now;
        pthread_mutex_unlock(&l->mu);
        look(l);
        pthread_mutex_lock(&l->mu);
    }
    pthread_mutex_unlock(&l->mu);
    pthread_join(l->runner, NULL);
    look(l);
    l->on_save(l->ud, NULL);
    fs_rm_rf(l->dir);
    pthread_cond_destroy(&l->closed);
    pthread_mutex_destroy(&l->mu);
    free(l->cmd), free(l->dir), free(l->file), free(l->last), free(l);
    return NULL;
}

bool editor_open_live(const char *cmd, const char *content, const char *ext, editor_save_fn on_save, void *ud) {
    const char *tmp = env_get("TMPDIR");
    /* a directory of its own: editors that save by replacing the file still land in what is looked at */
    char *dir = path_join(tmp && *tmp ? tmp : "/tmp", "omc-editor-XXXXXX");
    if (!mkdtemp(dir)) {
        LOGW("Cannot create a directory to edit in: %s", strerror(errno));
        free(dir);
        return false;
    }
    char *name = xasprintf("edit%s", ext), *file = path_join(dir, name);
    free(name);
    live_t *l = xcalloc(1, sizeof *l);
    *l = (live_t){.cmd = xstrdup(cmd), .dir = dir, .file = file, .last = xstrdup(content), .on_save = on_save, .ud = ud};
    drop_newline(l->last); /* compared as the reads are: an untouched text ending in a newline is no edit */
    pthread_mutex_init(&l->mu, NULL);
    pthread_cond_init(&l->closed, NULL);
    pthread_t watcher;
    if (fs_write_atomic(file, content, strlen(content), 0600) == 0 && pthread_create(&l->runner, NULL, run_editor, l) == 0) {
        if (pthread_create(&watcher, NULL, watch, l) == 0) pthread_detach(watcher);
        else watch(l); /* no thread left: at least the last save is taken */
        return true;
    }
    LOGW("Cannot open an editor on %s", file);
    fs_rm_rf(dir);
    pthread_cond_destroy(&l->closed);
    pthread_mutex_destroy(&l->mu);
    free(l->cmd), free(l->dir), free(l->file), free(l->last), free(l);
    return false;
}
