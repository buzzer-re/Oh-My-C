/* apc.h - Tern Surface Protocol message framing (port of omp packages/tui/src/native/apc.ts and driver/input/tsp.ts).
 *
 *     ESC _ tsp ; <verb> [; <key>=<value>]* ; <body> ESC \
 *
 * A body longer than the negotiated limit is split into chunks that share a `c=<id>` parameter; every chunk but the last
 * carries `m=1`, and the message's own parameters ride on the first chunk only. A chunk never splits a code point and never
 * starts with a segment a reader would take for a parameter (`x=1;...`).
 *
 * Decoding is tolerant (unknown fields survive, unknown verbs and events are dropped, a message missing a required field
 * is none) and bounded: what arrives comes from the terminal and is untrusted.
 */
#ifndef OMC_TUI_NATIVE_APC_H
#define OMC_TUI_NATIVE_APC_H

#include "core/core.h"
#include "core/json.h"

#define TSP_DEFAULT_APC_LIMIT 65536
#define TSP_DEFAULT_CREDITS 2
#define TSP_MAX_MESSAGE ((size_t)24 << 20) /* a joined inbound message (Tern's own bound for anything but a frame) */
#define TSP_MAX_SEQUENCES 8                /* chunked inbound messages joined at a time */
#define TSP_MAX_VALUES ((size_t)1 << 20)   /* JSON values in one inbound body */

/* ---------- encoding ---------- */

/* one whole `ESC _ ... ESC \` */
typedef void (*tsp_emit_fn)(void *ud, const char *s, size_t n);
/* Encode one message, in chunks of at most `limit` body bytes (0: never chunked), one `emit` call each. `params`: the
 * message's own parameters as `key=value;` segments, or NULL; keys are [A-Za-z0-9_-]+ and values hold no `;`. */
void tsp_encode(const char *verb, const char *params, const char *body, size_t n, size_t limit, tsp_emit_fn emit, void *ud);
/* The terminal drops a whole message over one byte that is not strict JSON. NULL when `s` can go out as it is; else an
 * owned copy with invalid UTF-8 and lone surrogate escapes replaced by U+FFFD and raw control characters escaped. */
char *tsp_json_repair(const char *s, size_t n, size_t *out_n);

/* ---------- decoding ---------- */

/* a message as it travels; everything borrowed from the sequence it was split from */
typedef struct {
    const char *verb;
    size_t verb_n;
    const char *params; /* the `key=value;` segments */
    size_t params_n;
    const char *body; /* still encoded */
    size_t body_n;
} tsp_raw_t;

/* `s` starts a TSP message (either framing), whole or not */
bool tsp_is_message(const char *s, size_t n);
/* Split one complete `ESC _ tsp;... ESC \` or `ESC ] 877;tsp;... BEL|ST`; false when `s` is none. */
bool tsp_split(const char *s, size_t n, tsp_raw_t *out);
bool tsp_verb_is(const tsp_raw_t *m, const char *verb);
/* a parameter's value (borrowed, not terminated) */
bool tsp_param(const tsp_raw_t *m, const char *key, const char **v, size_t *n);

/* joins chunked messages (`c=` / `m=1`) back into whole ones */
typedef struct {
    struct {
        char *id;
        char verb[16];
        sb_t body;
        bool dropped; /* past the size bound: the rest is skipped up to its last chunk */
    } seq[TSP_MAX_SEQUENCES];
    size_t n;     /* oldest first */
    size_t bytes; /* held by all of them */
    char verb[16];
    sb_t joined;  /* the last whole message handed out */
} tsp_reader_t;

/* Feed one message; true with the whole one in *out (borrowed until the next call) once its last chunk arrived. */
bool tsp_reader_feed(tsp_reader_t *r, const tsp_raw_t *m, tsp_raw_t *out);
void tsp_reader_clear(tsp_reader_t *r); /* drop partial messages, free the buffers */

/* Decode an `e` / `r` body; NULL when malformed or not known to this build. Owned. */
json_t *tsp_decode_event(const char *body, size_t n);
json_t *tsp_decode_reply(const char *body, size_t n);

#endif
