/* sessions.h - the state of the session picker (/resume, `omc --resume`, /switch-folder): omp modes/view-model/overlays/
 * session-selector.ts and the signals of ui/overlays/pickers/session-selector.tsx. sessions.c has the listing, the search, the keys
 * and the page of a text terminal, session_families.c the fork families, overlays/session_selector.c the picker in a Tern
 * terminal. */
#ifndef OMC_UI_SESSIONS_H
#define OMC_UI_SESSIONS_H

#include "session/session.h"
#include "tui/native/backend.h"
#include "tui/fuzzy.h"
#include "ui/convtree.h"
#include "ui/overlays.h"
#include "ui/ui.h"

#define SESS_NONE ((size_t)-1)

enum { ST_UNKNOWN, ST_COMPLETE, ST_INTERRUPTED, ST_ABORTED, ST_ERROR, ST_PENDING };

/* per listed session, from its file's tail: lifecycle status, the newest reply's `provider/model`, and the last prompt
 * with the text it got back (each owned, NULL unknown); then what the search keeps of it, made when first needed */
typedef struct {
    int status;
    char *model;
    char *last_prompt, *last_reply;
    char *text;              /* what was said at the start of the file, for the search in a Tern terminal; NULL: not read */
    int64_t size;            /* of the file when it was first shown; 0: not known */
    char *haystack;          /* what a query's words are looked up in, lowercase */
    tui_fuzzy_text_t *fuzzy; /* what they are guessed in */
} smeta_t;

/* ---------- fork families (session_families.c) ---------- */

/* a split row of an unfolded family's conversation tree, drawn above the leaf row it leads into */
typedef struct {
    ct_shape_t shape;
    char *label, *detail;
} fsplit_t;

/* a leaf row of an unfolded family's conversation tree: its name, detail and the splits drawn above it */
typedef struct {
    char *name, *detail;
    VEC(fsplit_t) splits;
} fleaf_t;

/* the conversation tree of an unfolded family, read from its members' files (`key`: their paths) */
typedef struct {
    char *root, *key;
    ct_node_t *tree;
} ftree_t;

typedef VEC(size_t) sess_rows_t; /* indices into `all` */

/* a list with its automatic-fork families folded or unfolded; arrays per `all` entry */
typedef struct {
    size_t n;          /* entries the arrays hold (0: the list is not folded) */
    size_t *root;      /* the family's root (SESS_NONE: in no family of two or more) */
    size_t *folded;    /* members a folded family's row stands for besides itself */
    ct_shape_t *shape; /* its place in an unfolded family's graph (cells NULL: none) */
    fleaf_t **leaf;    /* its row of an unfolded family's conversation tree (NULL: none) */
    bool *first;       /* the first row of an unfolded family, which carries the family's heading */
    size_t *count;     /* by root: the family's members */
    size_t *newest;    /* by root: its most recently modified member */
    sess_rows_t rows;  /* the list's rows */
} families_t;

/* ---------- the picker ---------- */

typedef struct {
    session_list_t all;
    smeta_t *meta;
    uint64_t gen;
    bool loaded;
} sess_listing_t;

typedef struct {
    tui_component_t base;
    ui_t *u;
    session_list_t all;
    smeta_t *meta;   /* per `all` entry */
    sess_rows_t vis;
    size_t sel;
    ui_input_t search; /* a text terminal edits its end only */
    bool all_projects;
    bool switch_mode; /* /switch-folder: all projects, minus this folder's own sessions; Enter links and opens */
    char *here_dir;   /* switch mode: this folder's session dir */
    strvec_t pins; /* pinned session ids */
    int mode;      /* 0 list, 1 delete confirmation, 2 rename */
    char *asked, *asked_link; /* path and link of the session the question or the form is about: the selection may move under it */
    int choice;    /* delete dialog: 0 Yes, 1 No */
    ui_input_t rename;
    char *error;
    bool fake_cursor;
    uint64_t gen;      /* the listing a running full scan belongs to */
    strvec_t deleted;  /* paths deleted here: a listing scanned before the delete must not bring them back */
    json_t *renamed;   /* path -> title renamed here: a listing scanned before the rename must not revert them */
    long scroll_start; /* window start kept across renders (edge-triggered scrolling); -1 = seed centered */
    char *scroll_key;  /* the list the kept window start belongs to (title, query) */
    strvec_t tokens;   /* the query's search tokens (lowercased, whitespace-split) */
    strvec_t open;     /* root paths of the families unfolded into their trees in the list */
    VEC(ftree_t) trees; /* the unfolded families' conversation trees */
    families_t fam;    /* of the unsearched list */
    /* in a Tern terminal (overlays/session_selector.c) */
    bool standalone;    /* the picker is the whole program so far: it fills the screen */
    bool error_open;    /* `error` shows until the next key or click */
    bool best;          /* a search's best match is selected, whatever that becomes */
    bool picked;        /* the user picked a row or did something to one: the selection stays there when the listing completes */
    bool fuzzy;         /* the list has the guesses */
    int settle_timer;
    sess_listing_t other; /* of the scope that does not show: switching back does not read it again */
    struct sess_native *native;
} sess_view_t;

bool sess_pinned(const sess_view_t *v, size_t i);
const session_info_t *sess_selected(const sess_view_t *v); /* NULL: the list is empty */
size_t sess_family(const sess_view_t *v, size_t i);        /* its family's root, SESS_NONE: none, or the list is not folded */
char *sess_label(const session_info_t *s);                 /* sessionLabel: owned, plain, one line */
/* The passage that matches the query, NULL: none, or it is the label. `hits` gets its [start, end) byte pairs. */
typedef VEC(int) sess_hits_t;
char *sess_passage(const sess_view_t *v, size_t i, const char *label, sess_hits_t *hits);
char *sess_family_passage(const sess_view_t *v, size_t s, size_t hidden);
/* what a fork was asked last (NULL: nothing to say) and what it answered; both borrowed. Asked what its parent was, only the answer. */
bool sess_exchange(const sess_view_t *v, size_t s, const char **prompt, const char **reply);
size_t sess_index_of(const sess_view_t *v, const char *path); /* SESS_NONE: not listed */
size_t sess_asked(const sess_view_t *v); /* while `mode` is not 0: the session the question or the form is about */

/* acts of both renderers; the picker is gone after sess_close(), sess_pick() and sess_cancel() */
void sess_pick(sess_view_t *v, const char *path);
void sess_cancel(sess_view_t *v);
void sess_ask_delete(sess_view_t *v);
void sess_delete(sess_view_t *v);
void sess_ask_rename(sess_view_t *v);
void sess_rename(sess_view_t *v);
void sess_set_pinned(sess_view_t *v, bool pin);
void sess_toggle_family(sess_view_t *v); /* in the list */
void sess_toggle_scope(sess_view_t *v); /* selects the first row */
void sess_refilter(sess_view_t *v); /* selects the first row */

/* foldSessionFamilies over the rows `in` (recency order, pinned first) with the families rooted at the paths `open` unfolded;
 * `pins`: a pinned session never folds away. `out` is cleared first. */
void families_fold(sess_view_t *v, const sess_rows_t *in, const strvec_t *open, bool pins, families_t *out);
void families_free(families_t *f);
void family_trees_free(sess_view_t *v);

/* ---------- overlays/session_selector.c ---------- */

tui_node_t *sess_describe(tui_component_t *c);
tui_node_t *sess_focus(tui_component_t *c);
bool sess_native_key(sess_view_t *v, const tui_key_t *k);
void sess_native_open(sess_view_t *v);    /* the list is there: selects this session */
void sess_native_listed(sess_view_t *v);  /* the rows changed */
void sess_native_free(sess_view_t *v);

#endif
