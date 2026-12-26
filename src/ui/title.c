/* title.c - see title.h */
#include "ui/title.h"

#include "coding/program_resume.h"
#include "config/settings.h"
#include "core/fs.h"
#include "tui/notify.h"
#include "ui/messages/messages.h"

#include <unistd.h>

#define SESSION_FILE_VAR "omp_session_file" /* TERN_SESSION_FILE_VAR: the name Tern reads */
#define KEEPALIVE_MS 1000                   /* PROGRESS_KEEPALIVE_MS */

static struct {
    ui_t *u; /* NULL: the terminal is not ours */
    char *file, *cwd; /* as last reported */
    int busy;
    bool progress;    /* shown, as far as the runs know (#terminalProgressActive) */
    int keepalive;
} T;

static tui_term_t *term(void) {
    tui_term_t *t = T.u && T.u->tui ? tui_term(T.u->tui) : NULL;
    return t && t->is_tty ? t : NULL;
}

static bool write_seq(void *ud, const char *seq) {
    (void)ud;
    tui_term_t *t = term();
    if (!t) return false;
    tui_term_puts(t, seq);
    tui_term_flush(t);
    return true;
}

/* ---------- the session ---------- */

static char *resume_file(void *ud) {
    const session_t *s = ((ui_t *)ud)->app->session;
    return s && s->persist && s->file && s->on_disk ? xstrdup(s->file) : NULL;
}

static char *resume_cwd(void *ud) {
    const app_t *a = ((ui_t *)ud)->app;
    return xstrdup(a->session ? session_cwd(a->session) : a->cwd);
}

char *ui_osc7_url(const char *cwd, const char *host) {
    char *url = msg_file_url(cwd);
    const char *path = url + strlen("file://");
    if (str_starts(path, "///")) path++; /* a UNC share keeps its server in the path */
    char *r = xasprintf("file://%s%s", host, path);
    free(url);
    return r;
}

/* The variable goes out only beside a resume record: without one Tern would bring the pane back with `omp --resume <file>`. */
static void report_file(const char *file) {
    if (str_eq(file, T.file)) return;
    char *value = file ? base64_encode(file, strlen(file)) : NULL;
    char *seq = xasprintf("\x1b]1337;SetUserVar=" SESSION_FILE_VAR "%s%s\x07", value ? "=" : "", value ? value : "");
    write_seq(NULL, seq);
    free(seq), free(value);
    free(T.file);
    T.file = file ? xstrdup(file) : NULL;
}

static void report_cwd(const char *cwd) {
    if (str_eq(cwd, T.cwd)) return;
    char host[256] = "";
    gethostname(host, sizeof host - 1);
    char *url = ui_osc7_url(cwd, host), *seq = xasprintf("\x1b]7;%s\x07", url);
    write_seq(NULL, seq);
    free(seq), free(url);
    free(T.cwd);
    T.cwd = xstrdup(cwd);
}

void ui_title_session_changed(void) {
    if (!T.u) return;
    program_resume_report();
    if (!tui_tern_pane() || !term()) return;
    const session_t *s = T.u->app->session;
    char *file = program_resume_active() && s && s->persist && s->file ? path_abs(s->file, NULL) : NULL;
    char *dir = resume_cwd(T.u), *cwd = path_abs(dir, NULL);
    report_file(file);
    report_cwd(cwd);
    free(file), free(dir), free(cwd);
}

void ui_title_session_init(ui_t *u) {
    T.u = u;
    program_resume_init(&(program_resume_source_t){resume_file, resume_cwd, write_seq, u});
    ui_title_session_changed();
}

void ui_title_session_end(ui_end_t how) {
    if (!T.u) return;
    if (how == UI_END_QUIT) program_resume_clear();
    else {
        if (how == UI_END_RESTART) program_resume_report(); /* closing may just have written the session */
        program_resume_dispose();
    }
    if (how != UI_END_KILLED && tui_tern_pane() && term()) report_file(NULL); /* the shell reports its own directory at the next prompt */
    if (T.keepalive) tui_remove_timer(T.u->tui, T.keepalive);
    free(T.file), free(T.cwd);
    memset(&T, 0, sizeof T);
}

/* ---------- progress ---------- */

static void beat(void *ud) {
    (void)ud;
    if (term() && tui_term_progress_beat(term())) return;
    tui_remove_timer(T.u->tui, T.keepalive); /* handing the terminal over took it back */
    T.keepalive = 0;
}

void ui_title_busy(ui_t *u, ui_busy_t what, bool on) {
    T.busy = on ? T.busy | (int)what : T.busy & ~(int)what;
    bool active = T.busy != 0;
    if (!T.u || active == T.progress) return;
    if (active && !tui_tern_pane() && !settings_bool("terminal.showProgress", false)) return;
    T.progress = active;
    if (T.keepalive) tui_remove_timer(u->tui, T.keepalive);
    T.keepalive = 0;
    if (!term()) return;
    tui_term_set_progress(term(), active);
    const char *id = tui_terminal_id(); /* libghostty drops it without a heartbeat */
    if (active && (str_eq(id, "ghostty") || str_eq(id, "monstar"))) T.keepalive = tui_add_timer(u->tui, KEEPALIVE_MS, true, beat, NULL);
}

void ui_title_idle(ui_t *u) {
    T.busy = 0;
    ui_title_busy(u, UI_BUSY_RUN, false);
}
