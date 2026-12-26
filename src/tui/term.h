/*
 * term.h - terminal control: raw mode, size, signals, protocol toggles, buffered output.
 *
 * Output is accumulated in an in-memory buffer (`tui_term_write*`) and sent with one
 * write burst by `tui_term_flush()`, so a frame reaches the terminal at once.
 *
 * Signals: `tui_term_install_signals()` routes SIGWINCH, SIGTERM, SIGHUP, SIGINT, SIGQUIT,
 * SIGTSTP and SIGCONT into a self-pipe (`tui_term_signal_fd`, drained with
 * `tui_term_read_signal`). If a terminating signal arrives while no event loop is
 * dispatching (`tui_term_set_loop_active(false)`), the handler restores the terminal
 * itself (async-signal-safe) and re-raises with the default action. An atexit hook
 * also restores the terminal.
 *
 * Non-tty fds (tests) are supported: raw mode and probes are skipped, size defaults to
 * 80x24 or whatever `tui_term_set_size` sets.
 */
#ifndef OMC_TUI_TERM_H
#define OMC_TUI_TERM_H

#include "core/core.h"

#include <termios.h>

/* The host's end of the Tern Surface Protocol (tui_term_set_tsp) */
typedef struct {
    const char *hello; /* the query sent with the startup probes: tsp_hello_query()'s, borrowed while it is set */
    void (*message)(void *ud, const char *s, size_t n); /* one whole inbound message, as tsp_conn_feed() takes it */
    void (*settled)(void *ud); /* the batch that carried the hello got its DA1 answer: no reply can come any more. Never
                                * inside tmux, which answers DA1 itself */
    void *ud;
} tui_term_tsp_t;

typedef struct tui_term {
    int in_fd, out_fd;
    bool is_tty;      /* in_fd and out_fd are terminals */
    bool raw;         /* raw mode currently active */
    bool cooked_typeahead; /* raw attached over a cooked tty: the next read holds line-buffered typeahead */
    bool started;     /* protocols enabled by tui_term_start */
    struct termios saved;
    int cols, rows;
    bool size_fixed;  /* set by tui_term_set_size; disables ioctl queries */
    bool kitty_active;
    int kitty_flags;
    bool kitty_queried;
    bool modify_other_keys;
    bool bracketed_paste;
    bool focus_events;
    bool cursor_hidden;
    bool sync_output; /* use CSI ?2026 synchronized output (default true) */
    bool mouse_capture; /* tui.mouse: SGR any-motion reporting on the normal screen */
    bool mouse_drag;    /* the capture reports button drags only (DEC 1002: the fullscreen transcript) */
    bool alt_scroll;    /* DEC 1007 was reported reset: ours to set while the alternate screen is up */
    bool alt_up;        /* the renderer has the alternate screen up (a page or the fullscreen transcript) */
    tui_term_tsp_t tsp;    /* .hello NULL: no TSP host, nothing about it is ever written */
    bool hello_sent;       /* the hello went out with this start's probes */
    bool hello_answered;   /* its reply came */
    bool hello_unanswered; /* DA1 came without it: no Tern reads this pane */
    bool hello_settled;
    bool tmux_titles_off;  /* tmux was told to leave this pane's APC strings alone (restored on stop) */
    int da1_waiting;       /* DA1 queries sent and not answered yet */
    sb_t out;
} tui_term_t;

tui_term_t *tui_term_new(int in_fd, int out_fd);
void tui_term_free(tui_term_t *t); /* restores the terminal first */

/* Raw mode (termios); no-ops for non-ttys. */
int tui_term_enter_raw(tui_term_t *t);
void tui_term_leave_raw(tui_term_t *t);
/* Restore the submit Enter of keystrokes the kernel buffered in cooked mode before raw input attached: ICRNL
 * folded it into LF, which reads as Shift+Enter. The line break ending the typeahead (its ESC-free prefix)
 * becomes CR, in place; CRLF is left alone. (omp terminal.ts restoreCookedEnter) */
void tui_term_restore_cooked_enter(char *data, size_t n);
/* Enter raw mode, enable bracketed paste, query kitty keyboard protocol, hide cursor. */
void tui_term_start(tui_term_t *t);
/* Undo everything tui_term_start did (pop kitty, disable modes, show cursor, restore termios). */
void tui_term_stop(tui_term_t *t);

/* ---------- Tern Surface Protocol (omp driver/process/terminal-input.ts, mux/tmux.ts) ---------- */
/* Before tui_term_start; NULL: no host any more. Without a host the hello is never sent. */
void tui_term_set_tsp(tui_term_t *t, const tui_term_tsp_t *tsp);
/* why a hello cannot reach the terminal from here, NULL when it can (asks tmux; static string) */
const char *tui_term_tsp_blocker(void);
bool tui_term_hello_sent(const tui_term_t *t);
/* A Tern pane (tui_tern_pane()) whose hello went out and was not declined: the surface may open at once, on an assumed
 * hello (tspExpected). */
bool tui_term_tsp_expected(const tui_term_t *t);

/* What closes the native surfaces open right now ("" or NULL: none): written first by whatever gives the terminal back
 * without the host having closed them (a fatal signal, exit()). At most TUI_TERM_CLOSING_MAX bytes. */
#define TUI_TERM_CLOSING_MAX 512
void tui_term_set_closing(const char *seq);

/* The terminal's busy indicator (setProgress): indeterminate OSC 9;4 progress, taken back by whatever gives the terminal back, a
 * fatal signal included. */
void tui_term_set_progress(tui_term_t *t, bool on);
bool tui_term_progress_beat(tui_term_t *t); /* sends it again, for terminals that drop it; false: it is not shown (any more) */

/* async-signal-safe: undo the started terminal's modes and termios (a fatal-signal handler, before it reports) */
void tui_term_emergency_restore(void);

/* Size */
void tui_term_query_size(tui_term_t *t); /* ioctl TIOCGWINSZ, fallback COLUMNS/LINES, 80x24 */
void tui_term_set_size(tui_term_t *t, int cols, int rows);

/* Signals */
int tui_term_install_signals(tui_term_t *t);
void tui_term_uninstall_signals(void);
int tui_term_signal_fd(void);
int tui_term_read_signal(void); /* next pending signal number, 0 if none */
void tui_term_set_loop_active(bool active);

/* Feed a terminal reply (TUI_KEY_RESPONSE text). Handles the kitty flags reply (pushes
 * the progressive enhancement flags) and DA1 (modifyOtherKeys fallback). Returns true
 * if consumed. TSP messages go to the host (tui_term_set_tsp). */
bool tui_term_handle_response(tui_term_t *t, const char *seq, size_t n);

/* Buffered output */
void tui_term_write(tui_term_t *t, const char *s, size_t n);
void tui_term_puts(tui_term_t *t, const char *s);
void tui_term_printf(tui_term_t *t, const char *fmt, ...) PRINTF_LIKE(2, 3);
int tui_term_flush(tui_term_t *t); /* 0 or -errno */

/* Mode toggles (buffered) */
void tui_term_cursor_show(tui_term_t *t, bool show);
void tui_term_bracketed_paste(tui_term_t *t, bool on);
void tui_term_focus_events(tui_term_t *t, bool on);
void tui_term_kitty_push(tui_term_t *t, int flags); /* CSI > flags u */
void tui_term_kitty_pop(tui_term_t *t);             /* CSI < u */
void tui_term_sync_begin(tui_term_t *t);
void tui_term_sync_end(tui_term_t *t);
void tui_term_set_title(tui_term_t *t, const char *title);
/* tui.mouse inline click capture: MOUSE_TRACKING_ON / OFF now (when started) and across stop/start */
void tui_term_set_mouse_capture(tui_term_t *t, bool on);
/* omp setMouse: 0 off, 1 drag (1002 + 1006), 2 any motion (1000 + 1003 + 1006) */
void tui_term_set_mouse_mode(tui_term_t *t, int mode);
/* the DEC 1007 bytes around an alternate-screen switch: set on entry, reset before leaving ("" when not owned);
 * also records whether the alternate screen is up */
const char *tui_term_alt_scroll_switch(tui_term_t *t, bool alternate);
#define TUI_MOUSE_ON "\x1b[?1000h\x1b[?1003h\x1b[?1006h"
#define TUI_MOUSE_OFF "\x1b[?1006l\x1b[?1003l\x1b[?1000l"
/* OSC 52 clipboard copy (base64 payload). */
void tui_term_copy_osc52(tui_term_t *t, const char *text, size_t n);
void tui_term_clear_screen(tui_term_t *t, bool scrollback);

/* OSC 8 hyperlink: appends ESC]8;;uri BEL text ESC]8;; BEL to `b`. Control characters in
 * `uri` are dropped. */
void tui_hyperlink(sb_t *b, const char *uri, const char *text);

#endif
