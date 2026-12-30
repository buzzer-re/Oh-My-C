/* backend.h - draws a tui_surface_t in a Tern terminal (port of omp packages/tui/src/native/{backend,screens,reconcile}.ts).
 *
 * The reconciler turns what changed in the tree into frame ops with omp's wire ids; the backend sends them within the
 * terminal's credits, recovers from losses and brings the terminal's events back to the nodes. An inline surface holds the
 * session; at most one screen surface shows a page or covers a parked transcript. UI thread only.
 */
#ifndef OMC_TUI_NATIVE_BACKEND_H
#define OMC_TUI_NATIVE_BACKEND_H

#include "tui/native/connection.h"
#include "tui/node.h"

typedef struct tui_native tui_native_t;

typedef struct {
    const char *title, *role; /* "omp", "omp.session": Tern keys its chat chrome on them */
    /* keys and pastes: offered here before the focused node, and after it when nothing took them; optional */
    bool (*intercept)(void *ud, const tui_key_t *k);
    bool (*on_key)(void *ud, const tui_key_t *k);
    /* output is backed up: no frames until it returns false; optional */
    bool (*backlog)(void *ud);
    int (*rows)(void *ud); /* the pane's height in cells */
    int64_t (*now_ms)(void *ud); /* NULL: the monotonic clock */
    void *ud;
} tui_native_opts_t;

tui_native_t *tui_native_new(tsp_conn_t *conn, tui_surface_t *s, const tui_native_opts_t *opts);
void tui_native_free(tui_native_t *n);

/* Opens the surface and describes the tree. `held`: no frame until tui_native_release() (a hibernated pane keeps showing
 * its frozen transcript until the resumed one is drawn). */
void tui_native_start(tui_native_t *n, bool held);
void tui_native_release(tui_native_t *n);
/* closes the surfaces (exit, an external editor, falling back to cells) */
void tui_native_stop(tui_native_t *n);
/* A number that moves whenever a surface opens or closes, and what closes the open ones: the `x` messages, for a signal
 * handler to write when nothing else can (host.c). */
unsigned tui_native_surfaces_rev(const tui_native_t *n);
void tui_native_closing(const tui_native_t *n, sb_t *out);
/* Sends what changed if a frame may go out; returns ms until it must be called again, -1: only when something changes.
 * Call it once per round of the main loop, after input was handled: what changed since a key, a paste or an event of the
 * terminal then counts as its echo, which may go out ahead of a slow terminal's acknowledgements. */
int tui_native_flush(tui_native_t *n);

/* raw keys and pastes the terminal forwards: they go to the focused node's widget, as in a text terminal */
bool tui_native_key(tui_native_t *n, const tui_key_t *k);
bool tui_native_paste(tui_native_t *n, const char *text, size_t len);

/* a new document in main (another session): fresh ids, and the view starts at its end */
void tui_native_renew(tui_native_t *n);
/* main was cut short enough to fit: the blocks of it the terminal evicted over its budget are sent again */
void tui_native_restore_evicted(tui_native_t *n);
/* sends a node again though it looks the same */
void tui_native_redescribe(tui_native_t *n, tui_node_t *node);

/* A named stylesheet sent once to every surface (terminal feature `styles`); `css` static */
void tui_native_stylesheet(const char *name, const char *css);

/* Whether the UI is drawn natively right now, and what that terminal takes: components gate newer kinds and features on
 * these (nativeRendering, nativeSupports, nativeFeature in host.ts). */
bool tui_native_rendering(void);
bool tui_native_supports(const char *kind);
bool tui_native_feature(const char *feature);
bool tui_native_checkout_shown(void); /* the terminal shows the pane's checkout (branch, changes) in the composer's bar itself */
/* `n` draws nothing where it is declared: it is hoisted into layer, or all it holds is (a sheet in the column that takes its
 * keys) */
bool tui_native_floats(const tui_node_t *n);
int tui_native_hour12(void); /* the terminal's clock: 1, 0, or -1 when it has not said */

#endif
