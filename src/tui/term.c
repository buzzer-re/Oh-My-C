/* term.c - terminal control */
#include "tui/term.h"
#include "tui/ansi.h"
#include "tui/native/apc.h"
#include "tui/notify.h"
#include "tui/termcaps.h"
#include "core/fs.h"
#include "core/proc.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

/* ---------- globals for signal handling / emergency restore ---------- */
static int g_sig_pipe[2] = {-1, -1};
static volatile sig_atomic_t g_loop_active;
static volatile sig_atomic_t g_restore_needed;
static volatile sig_atomic_t g_kitty_pushed;
static volatile sig_atomic_t g_mok;
static volatile sig_atomic_t g_alt_scroll; /* DEC 1007 owned (reported reset, set while the alternate screen is up) */
#ifdef _WIN32
static volatile sig_atomic_t g_w32im; /* win32-input-mode requested (CSI ? 9001 h) */
#endif
/* tui_term_set_closing */
static char g_closing[TUI_TERM_CLOSING_MAX + 2];
static volatile sig_atomic_t g_closing_n;
static volatile sig_atomic_t g_progress; /* tui_term_set_progress */
#define PROGRESS_CLEAR "\x1b]9;4;0;\x07"
static int g_restore_fd = -1;
static int g_tty_fd = -1;
static struct termios g_saved_tio;
static tui_term_t *g_term; /* the started terminal, for atexit */
static bool g_atexit_registered;
static bool g_signals_installed;

extern bool g_inband; /* termcaps.c: DEC 2048 is on */

static const int HANDLED_SIGNALS[] = {SIGWINCH, SIGTERM, SIGHUP, SIGINT, SIGQUIT, SIGTSTP, SIGCONT};
static struct sigaction g_old_actions[ARRAY_LEN(HANDLED_SIGNALS)];

static void write_all_raw(int fd, const char *s, size_t n) {
    while (n > 0) {
        ssize_t w = write(fd, s, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) continue;
            return;
        }
        s += w;
        n -= (size_t)w;
    }
}

/* async-signal-safe */
static void emergency_restore(void) {
    if (!g_restore_needed) return;
    g_restore_needed = 0;
    if (g_restore_fd >= 0) {
        static const char base[] = "\x1b[?2026l\x1b[?2004l\x1b[?1004l\x1b[0m\x1b[?25h\r\n";
        if (g_closing_n) {
            write_all_raw(g_restore_fd, g_closing, (size_t)g_closing_n);
            g_closing_n = 0;
            if (g_inband) write_all_raw(g_restore_fd, "\x1b[?2048l", 8);
        }
        if (g_progress) write_all_raw(g_restore_fd, PROGRESS_CLEAR, sizeof PROGRESS_CLEAR - 1);
        if (g_kitty_pushed) write_all_raw(g_restore_fd, "\x1b[<u", 4);
        if (g_mok) write_all_raw(g_restore_fd, "\x1b[>4;0m", 7);
        if (g_alt_scroll) write_all_raw(g_restore_fd, "\x1b[?1007l", 8);
#ifdef _WIN32
        if (g_w32im) write_all_raw(g_restore_fd, "\x1b[?9001l", 8);
#endif
        write_all_raw(g_restore_fd, base, sizeof base - 1);
    }
    if (g_tty_fd >= 0) tcsetattr(g_tty_fd, TCSAFLUSH, &g_saved_tio);
}

void tui_term_set_closing(const char *seq) {
    size_t n = seq ? strlen(seq) : 0;
    g_closing_n = 0;
    if (!n || n > TUI_TERM_CLOSING_MAX) return;
    /* a write may have been cut inside a message: its terminator first, which alone means nothing */
    memcpy(g_closing, "\x1b\\", 2);
    memcpy(g_closing + 2, seq, n);
    g_closing_n = (sig_atomic_t)(n + 2);
}

void tui_term_emergency_restore(void) { emergency_restore(); }

#define PROGRESS_ACTIVE "\x1b]9;4;3\x07"
void tui_term_set_progress(tui_term_t *t, bool on) {
    if (!t->started || !t->is_tty || on == (g_progress != 0)) return;
    g_progress = on;
    tui_term_puts(t, on ? PROGRESS_ACTIVE : PROGRESS_CLEAR);
    tui_term_flush(t);
}

bool tui_term_progress_beat(tui_term_t *t) {
    if (!t->started || !g_progress) return false;
    tui_term_puts(t, PROGRESS_ACTIVE);
    tui_term_flush(t);
    return true;
}

static void on_signal(int sig) {
    int saved_errno = errno;
    bool terminating = sig == SIGTERM || sig == SIGHUP || sig == SIGINT || sig == SIGQUIT;
    if (terminating && !g_loop_active) {
        emergency_restore();
        signal(sig, SIG_DFL);
        raise(sig);
        errno = saved_errno;
        return;
    }
    if (g_sig_pipe[1] >= 0) {
        unsigned char b = (unsigned char)sig;
        ssize_t r = write(g_sig_pipe[1], &b, 1);
        (void)r;
    }
    errno = saved_errno;
}

static void atexit_restore(void) {
    if (g_term) tui_term_stop(g_term);
    emergency_restore();
}

static void set_cloexec_nonblock(int fd) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

int tui_term_install_signals(tui_term_t *t) {
    (void)t;
    if (g_signals_installed) return 0;
    if (g_sig_pipe[0] < 0) {
        if (pipe(g_sig_pipe) != 0) return -errno;
        set_cloexec_nonblock(g_sig_pipe[0]);
        set_cloexec_nonblock(g_sig_pipe[1]);
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    for (size_t i = 0; i < ARRAY_LEN(HANDLED_SIGNALS); i++) sigaction(HANDLED_SIGNALS[i], &sa, &g_old_actions[i]);
    g_signals_installed = true;
    return 0;
}

void tui_term_uninstall_signals(void) {
    if (!g_signals_installed) return;
    for (size_t i = 0; i < ARRAY_LEN(HANDLED_SIGNALS); i++) sigaction(HANDLED_SIGNALS[i], &g_old_actions[i], NULL);
    g_signals_installed = false;
}

int tui_term_signal_fd(void) { return g_sig_pipe[0]; }

int tui_term_read_signal(void) {
    if (g_sig_pipe[0] < 0) return 0;
    unsigned char b;
    ssize_t r = read(g_sig_pipe[0], &b, 1);
    return r == 1 ? (int)b : 0;
}

void tui_term_set_loop_active(bool active) { g_loop_active = active; }

/* ---------- lifecycle ---------- */

tui_term_t *tui_term_new(int in_fd, int out_fd) {
    tui_term_t *t = xcalloc(1, sizeof *t);
    t->in_fd = in_fd;
    t->out_fd = out_fd;
    t->is_tty = isatty(in_fd) && isatty(out_fd);
    t->sync_output = !env_truthy("OMC_TUI_NO_SYNC");
    t->cols = 80;
    t->rows = 24;
    tui_term_query_size(t);
    return t;
}

void tui_term_free(tui_term_t *t) {
    if (!t) return;
    tui_term_stop(t);
    if (g_term == t) g_term = NULL;
    sb_free(&t->out);
    free(t);
}

int tui_term_enter_raw(tui_term_t *t) {
    if (!t->is_tty || t->raw) return 0;
    struct termios tio;
    if (tcgetattr(t->in_fd, &t->saved) != 0) return -errno;
    tio = t->saved;
    tio.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    tio.c_oflag &= ~(tcflag_t)(OPOST);
    tio.c_cflag |= CS8;
    tio.c_lflag &= ~(tcflag_t)(ECHO | ICANON | IEXTEN | ISIG);
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    /* TCSADRAIN like libuv's setRawMode: keystrokes typed during startup stay queued */
    if (tcsetattr(t->in_fd, TCSADRAIN, &tio) != 0) return -errno;
    t->cooked_typeahead = (t->saved.c_lflag & ICANON) != 0;
    g_saved_tio = t->saved;
    g_tty_fd = t->in_fd;
    t->raw = true;
    return 0;
}

void tui_term_restore_cooked_enter(char *data, size_t n) {
    const char *esc = memchr(data, 0x1b, n);
    size_t end = esc ? (size_t)(esc - data) : n;
    if (end == 0 || data[end - 1] != '\n' || (end >= 2 && data[end - 2] == '\r')) return;
    data[end - 1] = '\r';
}

void tui_term_leave_raw(tui_term_t *t) {
    if (!t->raw) return;
    tcsetattr(t->in_fd, TCSAFLUSH, &t->saved);
    t->raw = false;
    if (g_tty_fd == t->in_fd) g_tty_fd = -1;
}

/* ---------- Tern Surface Protocol ---------- */

void tui_term_set_tsp(tui_term_t *t, const tui_term_tsp_t *tsp) { t->tsp = tsp ? *tsp : (tui_term_tsp_t){0}; }

/* `tmux <args>`: its trimmed output (owned), NULL when it failed */
static char *run_tmux(const char *const *args) {
    char *tmux = which("tmux");
    if (!tmux) return NULL;
    const char *argv[10] = {tmux};
    for (size_t i = 0; args[i] && i + 2 < ARRAY_LEN(argv); i++) argv[i + 1] = args[i];
    char *out = proc_capture(argv, NULL, 500);
    free(tmux);
    return out;
}

/* tmuxSessionSpeaksTsp: the terminal hosting the session sets its user option while it watches it */
static bool tmux_speaks_tsp(void) {
    char *v = run_tmux((const char *const[]){"show-options", "-qv", "@tern-tsp", NULL});
    bool yes = v && *v;
    free(v);
    return yes;
}

/* setTmuxPaneApcTitles: tmux makes the pane's APC strings its title, which swallows every TSP message */
static void tmux_apc_titles(bool on) {
    const char *pane = env_get("TMUX_PANE");
    if (!pane) return;
    free(on ? run_tmux((const char *const[]){"set-option", "-pu", "-t", pane, "allow-set-title", NULL})
            : run_tmux((const char *const[]){"set-option", "-p", "-t", pane, "allow-set-title", "off", NULL}));
}

const char *tui_term_tsp_blocker(void) {
    const char *override = env_get("PI_TUI_NATIVE");
    if (str_eq(override, "0")) return "PI_TUI_NATIVE=0";
    /* Tern's own per-run switch; PI_TUI_NATIVE=1 doesn't override it */
    if (str_eq(env_get("TERN_TSP"), "0")) return "TERN_TSP=0";
    if (tui_inside_tmux()) return tmux_speaks_tsp() ? NULL : "inside a tmux session without the @tern-tsp option";
    if (str_eq(override, "1")) return NULL;
    if (tui_tern_pane()) { /* only a session marker counts: Tern panes often inherit a multiplexer TERM */
        static const char *const OWNERS[] = {"herdr", "screen", "zellij", "cmux", "wmux"};
        for (size_t i = 0; i < ARRAY_LEN(OWNERS); i++)
            if (tui_multiplexer_session(OWNERS[i])) return "inside a multiplexer session, which swallows APC";
    } else if (tui_inside_multiplexer()) {
        return "inside a multiplexer session, which swallows APC";
    }
    if (env_get("DEVENV_RELOAD_FILE")) return "inside devenv's reloading shell, which redraws the pane and drops APC";
    return NULL;
}

bool tui_term_hello_sent(const tui_term_t *t) { return t->hello_sent; }

bool tui_term_tsp_expected(const tui_term_t *t) {
    return t->started && t->hello_sent && !t->hello_unanswered && tui_tern_pane();
}

/* the hello, last of the probes, right before their DA1 */
static bool send_hello(tui_term_t *t) {
    const char *blocker = tui_term_tsp_blocker();
    if (blocker) {
        LOGD("TSP: hello not sent: %s", blocker);
        return false;
    }
    if (str_eq(tui_classify_multiplexer(), "tmux")) {
        tmux_apc_titles(false);
        t->tmux_titles_off = true;
    }
    tui_term_puts(t, t->tsp.hello);
    t->hello_sent = true;
    return true;
}

static void on_tsp_message(tui_term_t *t, const char *s, size_t n) {
    tsp_raw_t m;
    if (t->hello_sent && !t->hello_answered && tsp_split(s, n, &m) && tsp_verb_is(&m, "r")) {
        json_t *r = tsp_decode_reply(m.body, m.body_n);
        if (str_eq(json_get_str(r, "r"), "hello")) t->hello_answered = true;
        json_free(r);
    }
    if (t->tsp.message) t->tsp.message(t->tsp.ud, s, n);
}

/* DA1 of the hello's batch: Tern answers the hello ahead of it; tmux answers DA1 itself, so its DA1 says nothing */
static void hello_settled(tui_term_t *t, const char *da1, size_t n) {
    if (!t->hello_sent || t->hello_settled || str_eq(tui_classify_multiplexer(), "tmux")) return;
    t->hello_settled = true;
    if (!t->hello_answered) {
        t->hello_unanswered = true;
        tui_terminal_program_inherited();
        bool changed;
        tui_termcaps_response(da1, n, &changed); /* its SIXEL attribute, read under the old identity */
    }
    if (t->tsp.settled) t->tsp.settled(t->tsp.ud);
}

/* omp drainInput: a native surface has replies in flight when it closes. Echo stays off and input is consumed until the
 * terminal answered a DA1 written behind everything else and then stayed quiet, so none of them reach the shell. */
#define DRAIN_MAX_MS 1000
#define DRAIN_IDLE_MS 50

static void drain_replies(tui_term_t *t) {
    int waiting = t->da1_waiting, matched = 0; /* characters of `ESC [ ?` ... `c` seen */
    int64_t deadline = mono_ms() + DRAIN_MAX_MS;
    for (;;) {
        int64_t left = deadline - mono_ms();
        if (left <= 0) return;
        struct pollfd p = {t->in_fd, POLLIN, 0};
        int r = poll(&p, 1, (int)(waiting > 0 ? left : MIN(left, DRAIN_IDLE_MS)));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return;
        char buf[4096];
        ssize_t n = read(t->in_fd, buf, sizeof buf);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) return;
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\x1b') matched = 1;
            else if (matched == 1) matched = c == '[' ? 2 : 0;
            else if (matched == 2) matched = c == '?' ? 3 : 0;
            else if (matched == 3 && c == 'c') {
                waiting--;
                matched = 0;
            } else if (matched == 3 && c != ';' && (c < '0' || c > '9')) matched = 0;
        }
    }
}

static const char *mouse_on_seq(const tui_term_t *t) { return t->mouse_drag ? "\x1b[?1002h\x1b[?1006h" : TUI_MOUSE_ON; }
static const char *mouse_off_seq(const tui_term_t *t) { return t->mouse_drag ? "\x1b[?1006l\x1b[?1002l" : TUI_MOUSE_OFF; }

void tui_term_start(tui_term_t *t) {
    if (t->started) return;
    tui_term_enter_raw(t);
    t->started = true;
    g_term = t;
    g_restore_fd = t->out_fd;
    g_restore_needed = 1;
    if (!g_atexit_registered) {
        atexit(atexit_restore);
        g_atexit_registered = true;
    }
    tui_term_bracketed_paste(t, true);
    /* DEC 1007 (alternate scroll: wheel → arrow keys on the alternate screen): reported reset means ours to set while
     * a full-screen page without mouse reporting is up (omp 4c0007d573, 00212a772e) */
    if (t->is_tty) tui_term_puts(t, "\x1b[?1007$p");
    if (t->is_tty) {
        /* query kitty keyboard support (and the Tern Surface Protocol), then DA1 as a sentinel */
        t->kitty_queried = !env_truthy("OMC_TUI_NO_KITTY");
        if (t->kitty_queried) tui_term_puts(t, "\x1b[?u");
        bool hello = t->tsp.hello && send_hello(t);
        if (t->kitty_queried || hello) {
            tui_term_puts(t, "\x1b[c");
            t->da1_waiting++;
        }
    }
    tui_term_cursor_show(t, false);
    if (t->mouse_capture && t->is_tty) tui_term_puts(t, mouse_on_seq(t));
    tui_term_flush(t);
}

const char *tui_term_alt_scroll_switch(tui_term_t *t, bool alternate) {
    t->alt_up = alternate;
    if (!t->alt_scroll) return "";
    return alternate ? "\x1b[?1007h" : "\x1b[?1007l";
}

void tui_term_set_mouse_capture(tui_term_t *t, bool on) { tui_term_set_mouse_mode(t, on ? 2 : 0); }

void tui_term_set_mouse_mode(tui_term_t *t, int mode) {
    bool on = mode != 0, drag = mode == 1;
    if (t->mouse_capture == on && (!on || t->mouse_drag == drag)) return;
    bool live = t->started && t->is_tty;
    if (live && t->mouse_capture) tui_term_puts(t, mouse_off_seq(t));
    /* iTerm2 resets alternate scroll on each OSC 133;A mark: re-assert it when mouse reporting turns off there */
    if (live && !on && t->alt_scroll && t->alt_up) tui_term_puts(t, "\x1b[?1007h");
    t->mouse_capture = on;
    t->mouse_drag = drag;
    if (!live) return;
    if (on) tui_term_puts(t, mouse_on_seq(t));
    tui_term_flush(t);
}

void tui_term_stop(tui_term_t *t) {
    if (!t->started) return;
    if (g_closing_n) {
        tui_term_write(t, g_closing, (size_t)g_closing_n);
        g_closing_n = 0;
    }
    if (g_progress) tui_term_puts(t, PROGRESS_CLEAR);
    g_progress = 0;
    tui_term_sync_end(t);
    if (t->kitty_active) tui_term_kitty_pop(t);
    if (t->modify_other_keys) {
        tui_term_puts(t, "\x1b[>4;0m");
        t->modify_other_keys = false;
        g_mok = 0;
    }
#ifdef _WIN32
    if (g_w32im) {
        tui_term_puts(t, "\x1b[?9001l");
        g_w32im = 0;
    }
#endif
    tui_term_bracketed_paste(t, false);
    if (t->focus_events) tui_term_focus_events(t, false);
    if (t->mouse_capture && t->is_tty) tui_term_puts(t, mouse_off_seq(t));
    if (t->alt_scroll) {
        tui_term_puts(t, "\x1b[?1007l");
        t->alt_scroll = t->alt_up = false;
        g_alt_scroll = 0;
    }
    if (g_inband) {
        tui_term_puts(t, "\x1b[?2048l");
        g_inband = false;
    }
    tui_term_puts(t, "\x1b[0m");
    tui_term_cursor_show(t, true);
    bool drain = t->hello_answered || tui_term_tsp_expected(t);
    if (drain) {
        tui_term_puts(t, "\x1b[c");
        t->da1_waiting++;
    }
    tui_term_flush(t);
    if (drain) drain_replies(t);
    if (t->tmux_titles_off) tmux_apc_titles(true);
    t->tmux_titles_off = t->hello_sent = t->hello_answered = t->hello_settled = false;
    t->da1_waiting = 0;
    tui_term_leave_raw(t);
    t->started = false;
    t->kitty_queried = false;
    if (g_term == t) {
        g_restore_needed = 0;
        g_term = NULL;
    }
}

void tui_term_query_size(tui_term_t *t) {
    if (t->size_fixed) return;
    struct winsize ws;
    if (ioctl(t->out_fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        t->cols = ws.ws_col;
        t->rows = ws.ws_row;
        return;
    }
    const char *c = env_get("COLUMNS"), *l = env_get("LINES");
    if (c && atoi(c) > 0) t->cols = atoi(c);
    if (l && atoi(l) > 0) t->rows = atoi(l);
}

void tui_term_set_size(tui_term_t *t, int cols, int rows) {
    t->cols = cols > 0 ? cols : 1;
    t->rows = rows > 0 ? rows : 1;
    t->size_fixed = true;
}

/* the keyboard probe's sentinel */
static void keyboard_settled(tui_term_t *t) {
    bool fallback = t->started && t->kitty_queried && !t->kitty_active;
    t->kitty_queried = false;
    if (!fallback) return;
#ifdef _WIN32
    /* terminal.ts #enableModifyOtherKeysFallback on a local ConPTY: the console host ignores modifyOtherKeys and folds
     * Shift+Enter into a bare CR, so it is asked for win32-input-mode instead, which it answers itself (the records are
     * decoded in plat/win/fd.c). Under sshd the console host is fed the remote terminal's VT and the mode splits keys
     * apart, so a remote session keeps modifyOtherKeys. */
    if (!g_w32im && !env_get("SSH_CONNECTION") && !env_get("SSH_CLIENT") && !env_get("SSH_TTY")) {
        tui_term_puts(t, "\x1b[?9001h");
        g_w32im = 1;
        tui_term_flush(t);
        return;
    }
#endif
    /* no kitty reply arrived first -> modifyOtherKeys fallback */
    if (t->modify_other_keys) return;
    tui_term_puts(t, "\x1b[>4;2m");
    t->modify_other_keys = true;
    g_mok = 1;
    tui_term_flush(t);
}

bool tui_term_handle_response(tui_term_t *t, const char *seq, size_t n) {
    if (tsp_is_message(seq, n)) {
        on_tsp_message(t, seq, n);
        return true;
    }
    if (n < 4 || seq[0] != '\x1b' || seq[1] != '[' || seq[2] != '?') return false;
    char fin = seq[n - 1];
    if (fin == 'y' && n == 11 && !memcmp(seq, "\x1b[?1007;", 8) && seq[9] == '$') { /* DECRPM for DEC 1007 */
        int st = seq[8] - '0'; /* 2: reset but settable (iTerm2's default) */
        if (st == 2 && t->started && !t->alt_scroll) {
            t->alt_scroll = true;
            g_alt_scroll = 1;
            if (t->alt_up) {
                tui_term_puts(t, "\x1b[?1007h");
                tui_term_flush(t);
            }
        }
        return true;
    }
    if (fin == 'u') {
        int reported = atoi(seq + 3);
        if (!t->started || t->kitty_active) return true;
        if (t->modify_other_keys) {
            tui_term_puts(t, "\x1b[>4;0m");
            t->modify_other_keys = false;
            g_mok = 0;
        }
        /* disambiguate (1) + report alternate keys (4); keep event types (2) if a parent enabled them */
        tui_term_kitty_push(t, (reported & 2) ? 7 : 5);
        tui_term_flush(t);
        return true;
    }
    if (fin == 'c') {
        if (t->da1_waiting > 0) t->da1_waiting--;
        keyboard_settled(t);
        hello_settled(t, seq, n);
        return true;
    }
    return false;
}

/* ---------- output ---------- */

void tui_term_write(tui_term_t *t, const char *s, size_t n) { sb_appendn(&t->out, s, n); }
void tui_term_puts(tui_term_t *t, const char *s) { sb_append(&t->out, s); }

void tui_term_printf(tui_term_t *t, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    sb_vappendf(&t->out, fmt, ap);
    va_end(ap);
}

#ifdef _WIN32
/* terminal.ts chunkForConPTY: ConPTY ties viewport tracking to each WriteFile, and a write past ~32 KiB leaves the host's
 * viewport parked where it started. Writes stay within 16 KiB, cut at the last point a write may end (mayEndBefore, omp
 * 2386e63b58: past a line terminator, past a string terminator `ESC \`, or before a CSI, a tmux passthrough's doubled
 * ESCs not counting), so another program writing to the console never lands inside a row or a sequence; a window
 * without such a point is cut at a UTF-8 boundary. */
#define CONPTY_WRITE_CHUNK (16 * 1024)

/* the ESC at `at` is a real one, not the second of a pair a tmux passthrough doubles */
static bool real_esc(const char *s, size_t at) {
    size_t run = 0;
    while (run < at && s[at - 1 - run] == '\x1b') run++;
    return run % 2 == 0;
}

static bool may_end_before(const char *s, size_t n, size_t at) {
    char prev = s[at - 1];
    if (prev == '\n') return true;
    if (prev == '\r') return at >= n || s[at] != '\n';
    if (prev == '\\') return at >= 2 && s[at - 2] == '\x1b' && real_esc(s, at - 2);
    return at + 1 < n && s[at] == '\x1b' && s[at + 1] == '[' && real_esc(s, at);
}

static size_t conpty_chunk(const char *s, size_t n) {
    if (n <= CONPTY_WRITE_CHUNK) return n;
    size_t cut = 0;
    for (size_t i = 1; i <= CONPTY_WRITE_CHUNK; i++)
        if (may_end_before(s, n, i)) cut = i;
    if (cut) return cut;
    cut = CONPTY_WRITE_CHUNK;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--;
    return cut ? cut : CONPTY_WRITE_CHUNK;
}
#endif

int tui_term_flush(tui_term_t *t) {
    const char *s = t->out.s;
    size_t n = t->out.len;
    int rc = 0;
    while (n > 0) {
#ifdef _WIN32
        ssize_t w = write(t->out_fd, s, conpty_chunk(s, n));
#else
        ssize_t w = write(t->out_fd, s, n);
#endif
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) {
                struct timespec ts = {0, 1000000};
                nanosleep(&ts, NULL);
                continue;
            }
            rc = -errno;
            break;
        }
        s += w;
        n -= (size_t)w;
    }
    sb_clear(&t->out);
    return rc;
}

void tui_term_cursor_show(tui_term_t *t, bool show) {
    tui_term_puts(t, show ? "\x1b[?25h" : "\x1b[?25l");
    t->cursor_hidden = !show;
}

void tui_term_bracketed_paste(tui_term_t *t, bool on) {
    tui_term_puts(t, on ? "\x1b[?2004h" : "\x1b[?2004l");
    t->bracketed_paste = on;
}

void tui_term_focus_events(tui_term_t *t, bool on) {
    tui_term_puts(t, on ? "\x1b[?1004h" : "\x1b[?1004l");
    t->focus_events = on;
}

void tui_term_kitty_push(tui_term_t *t, int flags) {
    tui_term_printf(t, "\x1b[>%du", flags);
    t->kitty_active = true;
    t->kitty_flags = flags;
    g_kitty_pushed = 1;
}

void tui_term_kitty_pop(tui_term_t *t) {
    tui_term_puts(t, "\x1b[<u");
    t->kitty_active = false;
    t->kitty_flags = 0;
    g_kitty_pushed = 0;
}

void tui_term_sync_begin(tui_term_t *t) {
    if (t->sync_output) tui_term_puts(t, "\x1b[?2026h");
}

void tui_term_sync_end(tui_term_t *t) {
    if (t->sync_output) tui_term_puts(t, "\x1b[?2026l");
}

static void append_sanitized(sb_t *b, const char *s) {
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c == 0x7f) continue;
        sb_putc(b, (char)c);
    }
}

void tui_term_set_title(tui_term_t *t, const char *title) {
    tui_term_puts(t, "\x1b]0;");
    append_sanitized(&t->out, title);
    tui_term_puts(t, "\a");
}

void tui_term_copy_osc52(tui_term_t *t, const char *text, size_t n) {
    char *b64 = base64_encode(text, n);
    tui_term_puts(t, "\x1b]52;c;");
    tui_term_puts(t, b64);
    tui_term_puts(t, "\a");
    free(b64);
#ifdef _WIN32
    /* copyToClipboard: OSC 52, then the native clipboard (best effort); the classic console ignores OSC 52 */
    (void)omc_win_clipboard_set_text(text, n);
#endif
}

void tui_term_clear_screen(tui_term_t *t, bool scrollback) {
    /* ED2 before ED3: tmux implements ED2 by scrolling the screen into pane history, which ED3 then wipes
     * (the other order leaves a copy of the old screen in history) */
    tui_term_puts(t, scrollback ? "\x1b[H\x1b[2J\x1b[3J" : "\x1b[2J\x1b[H");
}

void tui_hyperlink(sb_t *b, const char *uri, const char *text) {
    sb_append(b, "\x1b]8;;");
    append_sanitized(b, uri);
    sb_append(b, "\a");
    sb_append(b, text ? text : "");
    sb_append(b, TUI_LINK_CLOSE);
}
