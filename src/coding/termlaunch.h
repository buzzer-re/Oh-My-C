/*
 * termlaunch.h - run a command in a new multiplexer pane or window (port of omp subprocess/terminal-launch.ts and
 * terminal-launch/{providers,request,shared,validate,tmux,zellij,herdr,cmux,orca}.ts), for `/fork pane|window|tab`.
 *
 * Providers, in omp's order: Herdr (its TUI through `herdr`, the desktop app through `hc`), tmux, screen (no launch
 * command), Zellij, CMUX, wmux (none), Orca. Only provider-default requests are built (no target, direction, focus,
 * name or label: omp's extension API sets those, omc has none). A provider CLI gets 15 s (omc runs it on the UI thread).
 */
#ifndef OMC_CODING_TERMLAUNCH_H
#define OMC_CODING_TERMLAUNCH_H

#include "core/core.h"

typedef enum { TL_PANE, TL_WINDOW } tl_placement_t;

/* TerminalLaunchPlacementInfo (static strings) */
typedef struct {
    const char *multiplexer;     /* "herdr", "tmux", "zellij", "orca" */
    const char *display_name;    /* "Herdr", "tmux", "Zellij", "Orca" */
    const char *placement_label; /* "pane", "window", "tab" */
    bool posix_grammar;          /* shellGrammar "posix": the command is typed into a shell of unknown grammar */
} tl_placement_info_t;

/* detectTerminalLaunchMultiplexer: the classified multiplexer, else Herdr in a Herdr desktop terminal
 * (HC_TERMINAL_ID), else NULL. Static string. */
const char *tl_detect_multiplexer(void);
/* getTerminalLaunchPlacement for `multiplexer` (NULL: none detected): fills *out and returns NULL, or returns the
 * user-facing error (owned) */
char *tl_placement(const char *multiplexer, tl_placement_t placement, tl_placement_info_t *out);

typedef struct {
    const char *multiplexer;
    tl_placement_t placement;
    const strvec_t *command; /* argv, non-empty */
    const char *cwd;         /* absolute */
    bool posix_grammar;      /* the destination's POSIX shell grammar was confirmed */
} tl_request_t;

/* validateRequest: NULL, or the launch error (owned) */
char *tl_validate(const tl_request_t *r);

typedef struct {
    char *id;      /* the provider's pane / tab / window / terminal ID when the CLI reported one (owned or NULL) */
    char *warning; /* the command started but not where requested (owned or NULL) */
} tl_result_t;

typedef enum {
    TL_OK,
    TL_ERR_LAUNCH, /* TerminalLaunchError: *err is the sanitized message (no argv, stdout or stderr) */
    TL_ERR_OTHER,  /* a local failure (temp script); logged, *err holds its detail for the log */
} tl_status_t;

/* launchTerminal: validate, then create the pane or window and run the command in it */
tl_status_t tl_launch(const tl_request_t *r, tl_result_t *res, char **err);
void tl_result_free(tl_result_t *res);

/* Test seam: the CLI runner (default: run `argv` in `cwd` without a shell, stdin /dev/null). Returns the exit code,
 * -1 when it did not exit normally, -2 when it could not start; *out gets its stdout (owned). NULL restores the
 * default. Resets the cached Zellij version. */
typedef int (*tl_cli_fn)(const strvec_t *argv, const char *cwd, char **out, void *ud);
void tl_set_cli(tl_cli_fn fn, void *ud);

/* quotePosixArgv / quotePosixArgvAsciiSafe (utils/shell-quote.ts): `cwd` (NULL: none) prefixes `cd <cwd> && `;
 * the ascii-safe form spells non-ASCII runs as `"$(printf '\ooo…')"`. Owned. */
char *tl_quote_posix_argv(const strvec_t *argv);
char *tl_quote_posix_argv_ascii_safe(const strvec_t *argv, const char *cwd);

#endif
