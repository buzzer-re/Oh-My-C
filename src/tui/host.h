/* host.h - which renderer draws the UI (port of omp packages/tui/src/host.ts): a Tern terminal draws the tree itself
 * (native/), any other one gets the cell renderer of render.c. The host owns the protocol connection and the native
 * backend; the loop, the input and the components stay with tui_t, which drives it. Programs only use tui_set_host()
 * (render.h) and the hibernation pair below. UI thread only.
 *
 * In a Tern pane (TERM_PROGRAM=tern) the surface opens as soon as the hello is answered, and after 250 ms without waiting
 * for it any longer: the reply must then come within a second, else the surface closes and the cells take over. A pane that
 * answers DA1 without the hello never opens one, since it only inherited the name. Any other terminal has 300 ms.
 */
#ifndef OMC_TUI_HOST_H
#define OMC_TUI_HOST_H

#include "tui/node.h"
#include "tui/term.h"

typedef struct {
    const char *title, *role; /* of the surface; static */
    bool dark;                /* the appearance until the terminal reports its own */
    /* a hibernated pane keeps its frozen transcript until tui_release_first_frame(), at most 10 s */
    bool hold_first_frame;
    /* after the renderer was chosen or fell back, before its first frame: tui_native_rendering() says which it is, and
     * what was read off the terminal's identity may be out of date */
    void (*on_change)(void *ud);
    void *ud;
} tui_host_opts_t;

/* captureHibernationWake / takeHibernationWake (omp coding-agent/src/utils/hibernation-wake.ts): TERN_HIBERNATE_RESUME=1 on
 * the command Tern wakes a pane with. Captured at startup and removed from the environment, so that no child takes itself
 * for the woken program; true for the first taker only. */
void tui_capture_hibernation_wake(void);
bool tui_take_hibernation_wake(void);

/* ---------- tui_t's side ---------- */

typedef struct tui_host tui_host_t;

typedef struct {
    bool (*key)(void *ud, const tui_key_t *k); /* a key no node took */
    void (*env)(void *ud);                     /* the terminal's width or cell size may have changed */
    void *ud;
} tui_host_ui_t;

tui_host_t *tui_host_new(tui_term_t *term, tui_surface_t *s, const tui_host_opts_t *opts, const tui_host_ui_t *ui);
void tui_host_free(tui_host_t *h);
/* before tui_term_start(), the first one connects */
void tui_host_starting(tui_host_t *h);
/* how long startup may still wait for the terminal's answer; 0: tui_host_open() can decide */
int tui_host_wait_ms(tui_host_t *h);
/* Opens the surface when the terminal takes one, sending no frame yet; false: cells. The tree is then described with
 * tui_host_opened(). */
bool tui_host_open(tui_host_t *h);
void tui_host_opened(tui_host_t *h);
void tui_host_changed(tui_host_t *h); /* on_change */
bool tui_host_native(const tui_host_t *h);
/* Once per loop round, after input and rendering: deadlines and frames. Returns ms until it is needed again (-1: when
 * something changes). `*lost`: the terminal turned out to speak no TSP; the surface is closed. */
int tui_host_tick(tui_host_t *h, bool *lost);
void tui_host_release(tui_host_t *h); /* the held first frame */
bool tui_host_key(tui_host_t *h, const tui_key_t *k);
bool tui_host_paste(tui_host_t *h, const char *text, size_t len);
void tui_host_resized(tui_host_t *h);
void tui_host_renew(tui_host_t *h);
void tui_host_restore_evicted(tui_host_t *h);
bool tui_host_visible(const tui_host_t *h); /* false while the pane is hidden */
/* around handing the terminal to another program, inside tui_term_stop() / tui_term_start() */
void tui_host_suspend(tui_host_t *h);
void tui_host_resume(tui_host_t *h);
void tui_host_stop(tui_host_t *h); /* for good */

/* Columns a canvas has in a place of the surface. Tern gives the transcript a reading column and sheets a fixed width, both
 * narrower than the pane, and cuts `rows` that do not fit. */
typedef enum { TUI_PLACE_MAIN, TUI_PLACE_DOCK, TUI_PLACE_PAGE, TUI_PLACE_SHEET } tui_place_t;
int tui_host_cols(const tui_host_t *h, tui_place_t place);

#endif
