/* sloppy_int.h - internals shared by the sloppy edit engine's parser (sloppy.c) and matcher/applier (sloppy_apply.c).
 * Port of omp crates/edit/src/modes/sloppy/{types,parse,apply}.rs (v19.7.0): `@@:open path` sections of raw
 * `@@:find` anchors paired with `@@:rep` / `@@:repn` replacements or `@@:before` / `@@:after` insertions. Every offset
 * is a byte index into the UTF-8 text it was computed against. */
#ifndef OMC_SLOPPY_INT_H
#define OMC_SLOPPY_INT_H

#include "core/core.h"
#include "core/json.h"
#include "fuzzy.h"
#include "patch.h"

/* placeholder for elided text captured between literal fragments (types.rs markers::GAP) */
#define SL_GAP "…"
#define SL_GAP_LEN 3

#define SL_MAX_CANDIDATES 200
#define SL_MAX_COMBINATIONS 20000

#define SL_PARSE_FAILURE_NOTICE                                                                                        \
    "No operations were applied — the payload did not parse; re-send the full corrected payload."

#define SL_K_PARSE "parse"
#define SL_K_MATCH "no_match"
#define SL_K_NOCHANGE "no_change"

/* EditError: a kind (parse / no_match / no_change) and an owned message */
typedef struct {
    const char *kind;
    char *msg;
} serr_t;

serr_t sl_err(const char *kind, char *msg_owned);
serr_t sl_errf(const char *kind, const char *fmt, ...) PRINTF_LIKE(2, 3);
void sl_err_free(serr_t *e);
/* remessage: keep a no-change rejection's class, every other failure becomes a match failure */
serr_t sl_remessage(serr_t e, char *msg_owned);

typedef VEC(size_t) sizes_t;

/* ---------- operations (types.rs) ---------- */
typedef enum { SL_REPLACE, SL_BEFORE, SL_AFTER } sl_rw_t;

typedef struct {
    char *pattern; /* the @@:find text */
    char *text;    /* SL_REPLACE: replacement; SL_BEFORE / SL_AFTER: literal LF-terminated lines to insert */
    sl_rw_t rw;
    bool all;      /* @@:repn */
    bool del;      /* a replacement with no body rows: removes whole matched lines and their newline */
} sop_t;
typedef VEC(sop_t) sops_t;

void sl_op_free(sop_t *o);
void sl_ops_free(sops_t *v);

/* parse_operations: one file's complete operations from a section body (or its pathful payload) */
bool sl_parse_ops(const char *input, const char *path, sops_t *out, serr_t *err);
/* operation_payload: a copy-ready retry of `op` in public syntax (owned); `pattern` overrides the Find text */
char *sl_operation_payload(const sop_t *op, const char *path, bool all, const char *pattern);
/* defuse_row_start_headers: `text` shown to the model with a header at the start of a row (after any backslashes)
 * defused, as pi-ai defuses one anywhere else in an edit result (it leaves those rows live, for the copy-ready
 * operations an error suggests; quoted text must not hand the model a live header to copy). Owned. */
char *sl_defuse_row_start_headers(const char *text);

/* ---------- string helpers (Rust str semantics) ---------- */
bool sl_ws(uint32_t cp); /* char::is_whitespace */
size_t sl_lead_ws(const char *s, size_t len);
size_t sl_trail_ws(const char *s, size_t len);
char *sl_trimn(const char *s, size_t len);
bool sl_blankn(const char *s, size_t len);
bool sl_blank(const char *s);
size_t sl_cp_len(const char *s);       /* byte length of the first code point (1 for "") */
strvec_t sl_lines(const char *s);      /* str::lines() */
strvec_t sl_split(const char *s);      /* split('\n') */
bool sl_alnum(uint32_t cp);            /* char::is_alphanumeric */
bool sl_alpha(uint32_t cp);            /* char::is_alphabetic */
bool sl_ident_char(uint32_t cp);       /* alphanumeric, _ or $ */

#endif
