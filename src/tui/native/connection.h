/* connection.h - one program's Tern Surface Protocol connection (port of omp packages/tui/src/native/connection.ts):
 * the handshake, what the terminal supports, sending messages, blobs. The surfaces on it are native/backend.h's.
 *
 * It writes through `write` and is fed the inbound messages the input decoder split off. UI thread only.
 */
#ifndef OMC_TUI_NATIVE_CONNECTION_H
#define OMC_TUI_NATIVE_CONNECTION_H

#include "core/core.h"
#include "core/json.h"

#define TSP_VERSION 1

typedef struct tsp_conn tsp_conn_t;

typedef struct {
    /* one whole APC chunk; must not be split or interleaved with other output */
    void (*write)(void *ud, const char *s, size_t n);
    int64_t (*now_ms)(void *ud); /* NULL: the monotonic clock */
    void *ud;
} tsp_io_t;

/* The hello query, alone (`ESC _ tsp;q;{...} ESC \`): the terminal driver puts it at the end of its startup probe batch,
 * right before the DA1 request. Owned. */
char *tsp_hello_query(void);

/* A connection on an assumed hello (a pane with TERM_PROGRAM=tern starts at once), or on none yet. */
tsp_conn_t *tsp_conn_new(const tsp_io_t *io, bool assume, int cols, bool dark);
void tsp_conn_free(tsp_conn_t *c); /* not from inside one of its callbacks */

typedef enum { TSP_WAITING, TSP_ASSUMED, TSP_CONFIRMED, TSP_UNSUPPORTED } tsp_state_t;
tsp_state_t tsp_conn_state(const tsp_conn_t *c);
/* the DA1 answer to the probe batch arrived: without a hello before it the terminal does not speak TSP */
void tsp_conn_probe_settled(tsp_conn_t *c);
/* deadlines (the hello, blob replies); returns ms until the next one, -1 without any */
int tsp_conn_tick(tsp_conn_t *c);

/* An inbound `ESC _ tsp;... ESC \` (or `ESC ] 877 ; tsp;... BEL/ST` on Windows), whole. Chunks are joined, shapes checked;
 * what is malformed is dropped and logged. False when `s` is no TSP message. */
bool tsp_conn_feed(tsp_conn_t *c, const char *s, size_t n);
/* Messages the connection does not keep to itself, with the parsed body (borrowed): `verb` "e" (events: ack, select,
 * action, edit, gone, error, ...) or "r" (replies). Listeners run in the order they were added. */
typedef void (*tsp_message_fn)(void *ud, const char *verb, const json_t *body);
void tsp_conn_listen(tsp_conn_t *c, tsp_message_fn fn, void *ud);
void tsp_conn_unlisten(tsp_conn_t *c, tsp_message_fn fn, void *ud);

/* what the terminal said; an assumed connection answers from the full v1 vocabulary and the driver's size and theme */
bool tsp_conn_kind(const tsp_conn_t *c, const char *kind);
bool tsp_conn_feature(const tsp_conn_t *c, const char *feature);
int tsp_conn_credits(const tsp_conn_t *c);
int tsp_conn_cols(const tsp_conn_t *c);
void tsp_conn_cell(const tsp_conn_t *c, int *w, int *h); /* pixels; 0 when unknown */
bool tsp_conn_dark(const tsp_conn_t *c);
bool tsp_conn_reduce_motion(const tsp_conn_t *c);
bool tsp_conn_visible(const tsp_conn_t *c);
bool tsp_conn_checkout_shown(const tsp_conn_t *c);
int tsp_conn_hour12(const tsp_conn_t *c); /* -1: not said */
void tsp_conn_set_size(tsp_conn_t *c, int cols); /* the driver's, until the terminal reports its own */
void tsp_conn_set_dark(tsp_conn_t *c, bool dark); /* the driver's, until the hello reply */
/* called after any of these, the state or an open blob query changed; every function added is called */
void tsp_conn_on_env(tsp_conn_t *c, void (*fn)(void *ud), void *ud);

/* `verb`: "o", "f", "s", "x", "q" with a JSON body. Chunked to the negotiated limit. */
void tsp_conn_send(tsp_conn_t *c, const char *verb, const char *body, size_t n);

/* Blobs are named by the hex SHA-256 of their bytes. Registering copies them once per process; a connection sends a blob
 * before the first frame that names it, asks the terminal once which it already holds, and sends it again when the
 * terminal dropped it. */
void tsp_blob_register(const void *data, size_t n, const char *mime, char id[65]);
/* True when frames naming `ids` may go out now; false while the terminal is being asked: call again once `on_env` ran. */
bool tsp_conn_ensure_blobs(tsp_conn_t *c, const strvec_t *ids);

#endif
