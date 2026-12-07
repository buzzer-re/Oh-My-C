/* sloppy_int.h - internals shared by the sloppy edit engine's parser (sloppy.c) and matcher/applier (sloppy_apply.c).
 * Port of omp crates/edit/src/modes/sloppy/{types,parse,apply}.rs (v19.4.8). Every offset is a byte index into the
 * UTF-8 text it was computed against. */
#ifndef OMC_SLOPPY_INT_H
#define OMC_SLOPPY_INT_H

#include "core/core.h"
#include "core/json.h"
#include "fuzzy.h"
#include "patch.h"

/* internal op-stream alphabet (types.rs markers) */
#define SL_OPEN "«"
#define SL_PUT "»"
#define SL_SEL_OPEN "⟪"
#define SL_SEL_CLOSE "⟫"
#define SL_GAP "…"
#define SL_SEL_DIV "│"
#define SL_ADD "＋"
#define SL_REMOVE "－"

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
typedef struct {
    size_t a, b;
} span_t;
typedef VEC(span_t) spans_t;

/* ---------- operations (types.rs) ---------- */
enum { RW_EXPLICIT, RW_INSERT, RW_INLINE, RW_CUT, RW_PASTE };
typedef enum { AT_BEFORE, AT_AFTER } place_t;

typedef struct {
    int kind;
    char *text;    /* RW_EXPLICIT, RW_INSERT */
    place_t at;    /* RW_INSERT, RW_PASTE */
    strvec_t repl; /* RW_INLINE replacements */
    size_t cut;    /* RW_PASTE: operation number of the source cut */
} srw_t;

typedef struct {
    bool block; /* structural operator: the complete syntax block at this literal opener */
    char *pattern_text, *source_pattern_text;
    srw_t rw;
    bool all, assumed_deletion, desired_state, whitespace_matched;
    char *recovery_note; /* NULL = none */
} sop_t;
typedef VEC(sop_t) sops_t;

const char *sl_place_header(place_t at);       /* *** Insert Before / After */
const char *sl_place_paste_header(place_t at); /* *** Paste Before / After */

void sl_op_free(sop_t *o);
sop_t sl_op_clone(const sop_t *o);
void sl_ops_free(sops_t *v);

/* ---------- normalized text ---------- */
typedef struct {
    char *text;
    size_t n;
    size_t *starts, *ends; /* per normalized byte: source start / end */
} ntext_t;
void sl_ntext(ntext_t *t, const char *s);
void sl_ntext_free(ntext_t *t);
char *sl_norm(const char *s); /* normalize_text(s).text, owned */

/* ---------- patterns ---------- */
typedef struct {
    bool gap;
    char *text, *norm; /* literal */
    size_t capture;    /* gap */
    bool line_bounded, has_block;
    size_t opener_indent, closer_indent;
} ptok_t;
typedef VEC(ptok_t) ptoks_t;

typedef struct {
    size_t start, end;
    sizes_t caps;
    bool line_insertion, gap_only;
} spair_t;
typedef VEC(spair_t) spairs_t;

typedef struct {
    ptoks_t tokens;
    bool edge_lead, edge_trail;
    size_t sel_start, sel_end;
    bool insertion, line_insertion;
    sizes_t selected_caps;
    spans_t sel_ranges;
    spairs_t pairs;
    bool has_fallback;
    char *fb_norm;
    size_t fb_start, fb_end;
    bool fb_insertion;
} ppat_t;
void sl_pattern_free(ppat_t *p);

typedef struct {
    size_t start, end, match_start, match_end;
    strvec_t caps;
    spans_t spans;
    sizes_t tuple;
    bool literal_gaps;
} cand_t;
typedef VEC(cand_t) cands_t;
void sl_cand_free(cand_t *c);
cand_t sl_cand_clone(const cand_t *c);
void sl_cands_free(cands_t *v);

/* one text operations are located in, normalized at most once */
typedef struct {
    const char *content;
    bool normalized_ready;
    ntext_t normalized;
    bool quick;
} hay_t;
void sl_hay_init(hay_t *h, const char *content, bool quick);
const ntext_t *sl_hay_norm(hay_t *h);
void sl_hay_free(hay_t *h);

bool sl_parse_pattern(const char *pattern, size_t number, ppat_t *out, serr_t *err);
bool sl_locate(hay_t *h, const ppat_t *p, const sop_t *op, size_t number, const char *path, const span_t *excl,
               size_t nexcl, cands_t *out, serr_t *err);
char *sl_closest_desired_block(const char *content, const char *stated);
bool sl_is_diff_shaped(const char *pattern);
strvec_t sl_diff_shaped_candidates(const char *pattern);

/* ---------- parse-side helpers the applier uses ---------- */
typedef struct {
    size_t number;
    serr_t err;
} srej_t;
typedef VEC(srej_t) srejs_t;
void sl_rejs_free(srejs_t *r);

typedef struct {
    sops_t ops;
    srejs_t rejected; /* in the order the parser met them */
    strvec_t notes;
} psection_t;
void sl_psection_free(psection_t *p);
bool sl_parse_section(const char *input, const char *content, const char *path, bool streaming, psection_t *out,
                      serr_t *err);
char *sl_operation_payload(const sop_t *op, const char *path, bool all, const char *pattern_text);
char *sl_find_opener(const char *path, bool all);
bool sl_has_marker_lines(const char *pattern);
strvec_t sl_missing_unmarked_lines(const char *content, const char *source_pattern);
char *sl_decode_literal_markers(const char *text);

/* ---------- string helpers (Rust str semantics) ---------- */
bool sl_ws(uint32_t cp); /* char::is_whitespace */
size_t sl_lead_ws(const char *s, size_t len);
size_t sl_trail_ws(const char *s, size_t len);
char *sl_trim(const char *s);
char *sl_trimn(const char *s, size_t len);
const char *sl_trim_start(const char *s);
size_t sl_trim_end_len(const char *s);
bool sl_blank(const char *s);
bool sl_blankn(const char *s, size_t len);
bool sl_only_hws(const char *s, size_t a, size_t b); /* bytes a..b are all ' ' / '\t' */
uint32_t sl_first_cp(const char *s);                 /* 0 for "" */
uint32_t sl_last_cp(const char *s, size_t len);      /* 0 for "" */
size_t sl_cp_len(const char *s);                     /* byte length of the first code point (1 for "") */
const char *sl_find_any(const char *s, const char *const *needles, size_t n); /* first hit of any needle */
char *sl_strip_markers(const char *s);               /* remove ⟪ and ⟫ */
strvec_t sl_split(const char *s);                    /* split('\n') */
strvec_t sl_lines(const char *s);                    /* str::lines() */
bool sl_alnum(uint32_t cp);                          /* char::is_alphanumeric (approximate tables) */
bool sl_alpha(uint32_t cp);                          /* char::is_alphabetic */
bool sl_ident_char(uint32_t cp);                     /* alphanumeric, _ or $ */

/* ---------- Block selectors: the standalone multiline syntax block opening at a 1-based line ---------- */
/* 1 = found (*start..*end: its first line's start to its last line's end), 0 = none, -1 = no language for path */
int sl_standalone_block_at(const char *content, const char *path, size_t line, size_t *start, size_t *end);
/* 0-based rows of `content` a (possibly multi-line) block selector opens on (apply.rs opener_rows) */
sizes_t sl_opener_rows(const char *content, const char *selector);

#endif
