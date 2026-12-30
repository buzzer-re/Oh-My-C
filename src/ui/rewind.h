/* rewind.h - the rewind selector's state, shared by its keys and cells (rewind.c) and the page in a Tern terminal
 * (overlays/rewind_selector.c); omp ui/overlays/pickers/rewind-selector.tsx. The cells step over whole turns, the page over the
 * parts of a reply, so each keeps its own outline. */
#ifndef OMC_UI_REWIND_H
#define OMC_UI_REWIND_H

#include "ui/convtree.h"
#include "ui/overlays.h"
#include "ui/ui.h"

typedef struct {
    char *root_id, *label;
    tui_container_t *c;
    ui_tx_targets_t targets;
} rw_column_t;

typedef struct {
    char *turn_id;
    VEC(rw_column_t *) cols;
} rw_strip_t;

typedef struct {
    tui_component_t base;
    ui_t *u;
    ui_rewind_cb_t cb;
    json_t *entries; /* the whole branch's transcript entries */
    json_t *tail;    /* those it opens on; NULL once drawn from the whole */
    bool truncated;
    tui_container_t *main; /* NULL: not drawn as cells yet */
    ui_tx_targets_t targets;
    size_t selected;
    bool *visible; /* per main target, from the last frame (NULL = all) */
    bool *sib_visible;
    size_t nsib_visible;
    bool expanded;
    VEC(rw_strip_t) strips;
    size_t active, sib_sel;
    double slide_from, slide_to;
    int64_t slide_start;
    bool sliding;
    int timer;
    bool filtering;
    ui_input_t filter;
    bool typing;       /* `typed_from` holds: the item outlined when typing began, until a step or click moves on */
    size_t typed_from; /* each edit rests from it, so a half-typed word that matches an old turn does not drag the outline there */
    char **texts;      /* per target: what the filter searches; NULL: not made */
    ui_tx_rows_t main_rows; /* main rows of the last frame */
    ui_tx_view_t view;
    hmap_t leaves_under; /* entry id -> branch ends under it (sessionLeafCounts), built on first use */
    bool leaves_counted;
    bool done;
    char *start_at;       /* the entry it opened on, NULL: the latest turn */
    int64_t escape_until; /* mono ms: an Escape before it still belongs to the gesture that opened the selector */
    struct rewind_page *page; /* overlays/rewind_selector.c */
} rewind_t;

/* a fork column's head label, with the branches that end under its turn when there are several (owned) */
char *rewind_counted(rewind_t *r, const char *label, const char *root_id);
char *rewind_turn_label(const json_t *entry); /* userTurnLabel: the prompt on one line (owned) */
bool rewind_is_user_turn(const json_t *entry);

/* the word filter `/rewind` and `/copy` open with `f` (omp ui/overlays/pickers/turn-filter.ts) */
strvec_t turn_filter_words(const char *query); /* lowercase (owned) */
/* every word in `hay` (lowercase), a Latin word only as a whole */
bool turn_filter_match(const char *hay, const strvec_t *words);
/* restOnMatch: `from` while it matches, else the newest match above it, else the newest, else `from` */
size_t turn_filter_rest(const bool *hit, size_t n, size_t from);
/* the selector is done: `part` >= 0 keeps a reply only up to that content part */
void rewind_finish(rewind_t *r, const char *entry_id, int part);
void rewind_cancel(rewind_t *r);
void rewind_turn(rewind_t *r, const char *act, const char *entry_id); /* `retry` or `fork` of the turn's menu */

/* ---------- overlays/rewind_selector.c ---------- */

tui_node_t *rewind_describe(tui_component_t *c);
tui_node_t *rewind_focus(tui_component_t *c);
uint64_t rewind_version(tui_component_t *c, int width);
bool rewind_page_key(rewind_t *r, const tui_key_t *k);
void rewind_page_free(rewind_t *r);

#endif
