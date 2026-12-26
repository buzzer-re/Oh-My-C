/* ternfork.h - `/fork` inside a Tern pane: a command in a new block beside it, or in a new tab (port of #forkIntoTern in omp
 * modes/controllers/command-controller.ts and resolveTernPane in tools/browser/tern/kind.ts).
 *
 * omp sends the `fork` request of Tern's daemon socket (tools/browser/tern/wire.ts). omc does not, on purpose: Tern answers it by typing
 * `omp --fork FILE` into a shell, whatever program asked, so omc's session would open in omp. omc runs `tern split` and `tern new tab`
 * instead, which take the command to start. */
#ifndef OMC_CODING_TERNFORK_H
#define OMC_CODING_TERNFORK_H

#include "core/core.h"

const char *tern_pane(void); /* this pane's number, NULL outside a Tern pane; borrowed */

typedef enum {
    TERN_FORKED,
    TERN_REFUSED,    /* nothing was opened: *why (owned) says why */
    TERN_UNCONFIRMED /* no answer in time: it may still open, so nothing else must fork as well; *why as above */
} tern_fork_t;
/* runs `argv` in directory `cwd` in a new tab, else beside this pane; blocks until `tern` ended, 10 s at the longest: not for the UI thread */
tern_fork_t tern_fork(const strvec_t *argv, const char *cwd, bool tab, char **why);

#endif
