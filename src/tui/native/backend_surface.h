/* backend_surface.h - one native surface (omp's NativeBackend); native/backend.h is what programs use, which holds an inline
 * one and at most one screen one (native/screens.c).
 *
 * Frames: large reconciliations go out as ordered, byte-bounded batches, each with a credit and a sequence number of its own.
 * Changes made while blocked coalesce behind the unsent ops. When the oldest frame stays unanswered for TSP_STALLED_ACK_MS
 * the credits reset. A frame that echoes user input may overdraw them by TSP_INPUT_OVERDRAFT, and frames unanswered for
 * TSP_INPUT_STALLED_ACK_MS stop counting against it, so typing and clicks stay live while the terminal is slow to
 * acknowledge.
 *
 * Recovery: `gone` naming the surface, or the first unknown-surface error, opens it again fresh; another rejection before an
 * ack stops the frames until `gone`. An `error` naming no surface is a message the terminal could not take whole: the
 * surface is described again in place, at most once per TSP_RESYNC_INTERVAL_MS. */
#ifndef OMC_TUI_NATIVE_BACKEND_SURFACE_H
#define OMC_TUI_NATIVE_BACKEND_SURFACE_H

#include "tui/native/backend.h"
#include "tui/native/reconcile.h"

#define TSP_STALLED_ACK_MS 5000
#define TSP_INPUT_OVERDRAFT 2
#define TSP_INPUT_STALLED_ACK_MS 250
#define TSP_RESYNC_INTERVAL_MS 1000
#define TSP_MAX_FRAME_BYTES ((size_t)512 * 1024)

typedef struct tsp_backend tsp_backend_t;

typedef struct {
    const char *id;   /* NULL: `s:<n>`, unique in the process */
    const char *role; /* NULL: the program's */
    bool screen;      /* a page over the whole pane, else the inline session */
    bool in_place;    /* a screen drawn in place of the live inline one (`inline:true`) */
    void (*views)(void *ud, tsp_view_t out[TUI_REGIONS]); /* what its regions show */
    bool (*active)(void *ud);      /* false: covered; it sends no frame and takes no input */
    tui_node_t *(*keys)(void *ud); /* what takes the keys when nothing is focused, or NULL */
    void *ud;
} tsp_backend_cfg_t;

/* `opts` and `cfg` are copied, their strings too */
tsp_backend_t *tsp_backend_new(tsp_conn_t *conn, tui_surface_t *s, const tui_native_opts_t *opts, const tsp_backend_cfg_t *cfg);
void tsp_backend_free(tsp_backend_t *b); /* without closing the surface */

/* Open the surface, or adopt the one it closed with `keep` when the terminal can. `held`: no frame until
 * tsp_backend_release(), though the `o` goes out. */
void tsp_backend_start(tsp_backend_t *b, bool held);
/* close it; `keep` sends pending changes regardless of credits and leaves main in the scrollback */
void tsp_backend_stop(tsp_backend_t *b, bool keep);
void tsp_backend_release(tsp_backend_t *b);
/* see tui_native_flush() */
int tsp_backend_flush(tsp_backend_t *b);
bool tsp_backend_key(tsp_backend_t *b, const tui_key_t *k);
bool tsp_backend_paste(tsp_backend_t *b, const char *text, size_t len);
void tsp_backend_renew(tsp_backend_t *b);
void tsp_backend_restore_evicted(tsp_backend_t *b);
void tsp_backend_redescribe(tsp_backend_t *b, const tui_node_t *n);
const char *tsp_backend_id(const tsp_backend_t *b);
const char *tsp_backend_role(const tsp_backend_t *b);
/* the wire id `n` is described under, NULL when it is not (borrowed) */
const char *tsp_backend_id_of(const tsp_backend_t *b, const tui_node_t *n);

#endif
