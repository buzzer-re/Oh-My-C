/* convtree.h - a conversation's branches as a tree and a commit-style lane graph (port of omp
 * session/conversation-tree.ts, modes/view-model/overlays/conversation-rows.ts, the layout of
 * overlays/session-families.ts and styles/pickers/fork-graph.ts). Shared by /tree's Branches tab, /rewind's fork
 * column heads and /resume's fork families. */
#ifndef OMC_UI_CONVTREE_H
#define OMC_UI_CONVTREE_H

#include "core/core.h"
#include "core/json.h"

/* isUserRequestEntry: a user message, or a user-invoked /skill: / collab prompt */
bool ct_is_user_request(const json_t *entry);

/* one entry of a conversation path (conversationStep): its excerpts and whether it lies inside a turn */
typedef struct {
    char *id, *parent; /* parent NULL for a root */
    char *prompt;      /* one-line excerpt of a user request, NULL none */
    char *reply;       /* one-line excerpt of an assistant reply's text, NULL none */
    bool mid;          /* a tool call or its result, before the turn's final reply */
} ct_step_t;
/* conversationStep of a persisted entry (owned; free with ct_step_free) */
ct_step_t *ct_step_new(const json_t *entry);
void ct_step_free(ct_step_t *s);

/* a record's text (a string, or its text blocks) as one line: escapes and controls dropped, trimmed, at most 240
 * characters; NULL when empty (owned) */
char *ct_excerpt(const json_t *content);
char *ct_text(const json_t *content); /* recordText: all of it as it is (owned) */
/* conversation paths, root first, each under the key its leaf reports (an entry id, a session path) */
typedef struct {
    char *key;
    VEC(ct_step_t *) steps; /* borrowed from the pool */
} ct_path_t;
typedef struct {
    VEC(ct_step_t *) pool; /* owned steps */
    VEC(ct_path_t) v;
} ct_paths_t;
void ct_paths_free(ct_paths_t *p);

/* sessionConversationPaths: one path per branch end of a session's entries (the header and id-less records skipped),
 * keyed by leaf entry id, the current branch first; bookkeeping-only subtrees (model_usage, custom, sampling_change)
 * end no branch. Appends to `out`, its steps into out->pool. */
void ct_session_paths(const json_t *entries, const char *leaf_id, ct_paths_t *out);
/* one path under `key` from a root-to-leaf array of entries (readSessionPaths: a session's current path, keyed by
 * its file) */
void ct_path_push(ct_paths_t *out, const char *key, const json_t *path);
/* sessionLeafCounts: entry id -> branch ends at or under it (values (void *)(uintptr_t)count); `out` initialized */
void ct_leaf_counts(const json_t *entries, const char *leaf_id, hmap_t *out);

/* ConversationNode: a split (where branches part, snapped to its user turn) or a leaf (where paths end) */
typedef struct ct_node {
    bool split;
    char *at;          /* the entry the split parts after / the leaf ends on; NULL before any entry */
    char *prompt;      /* split: the closest prompt at or before it */
    char *from;        /* split: a nested branch's own first prompt when not `prompt` */
    strvec_t keys;     /* leaf: the keys of the paths ending here */
    char *first;       /* leaf: the first prompt its branch sent of its own */
    char *own_reply;   /* leaf: the newest reply its branch wrote of its own */
    char *last_prompt; /* leaf: the last prompt on its path */
    char *reply;       /* leaf: the reply to it, if one came yet */
    bool mid;          /* leaf: its branch left mid-turn */
    VEC(struct ct_node *) kids;
} ct_node_t;
/* buildConversationTree: NULL when there are no paths */
ct_node_t *ct_build(const ct_paths_t *paths);
void ct_node_free(ct_node_t *n);

/* one lane of a graph row */
typedef enum { CT_NODE, CT_RAIL, CT_BLANK, CT_ACROSS, CT_CROSS, CT_TEE, CT_CORNER } ct_cell_t;
typedef struct {
    int depth;   /* forks between the node and the root */
    bool top;    /* a lane runs into the node from above: every node but the root */
    bool parent; /* has children of its own */
    ct_cell_t *cells;
    int ncells;
    bool *below; /* the lanes still running under the row */
    int nbelow;
} ct_shape_t;
void ct_shape_free(ct_shape_t *s);
void ct_shape_copy(ct_shape_t *dst, const ct_shape_t *src);
/* layoutForkTree over nodes 0..n-1: `order` gets the pre-order (indices), shapes[i] each node's row; `kids` lists a
 * node's children (the first continues its lane, later ones open lanes to its right) */
typedef VEC(size_t) ct_order_t;
typedef size_t (*ct_kids_fn)(void *ud, size_t node, const size_t **kids);
void ct_layout(size_t n, size_t root, ct_kids_fn kids, void *ud, ct_order_t *order, ct_shape_t *shapes);

/* conversationRows: a tree's rows top to bottom, splits above their branches */
typedef struct {
    bool split;
    char *at; /* owned copy, NULL before any entry */
    strvec_t keys;
    ct_shape_t shape;
    char *label, *detail; /* detail NULL when empty */
    int parting;          /* a split shown with only one of its branches: how many part there; 0: all are shown */
    const struct ct_node *node, *parent; /* borrowed from the tree: the row's node and its split (NULL: the root) */
} ct_row_t;
typedef VEC(ct_row_t) ct_rows_t;
/* fold_ends: a branch ending on its split's own entry is the split's row (its keys), no row of its own */
void ct_rows(const ct_node_t *tree, bool fold_ends, ct_rows_t *out);
void ct_rows_free(ct_rows_t *r);

/* the leaf and split texts of conversation-rows.ts (owned; *detail NULL when empty) */
void ct_leaf_text(const ct_node_t *leaf, const ct_node_t *const *siblings, size_t nsib, size_t copies, char **name,
                  char **detail);
void ct_split_text(const ct_node_t *split, char **label, char **detail);

/* laneWindow: the lanes of a graph shown at once, start to end (exclusive), of `lanes` in all */
typedef struct {
    int start, end, lanes;
} ct_window_t;
/* at most `shown` of `lanes` lanes, centered on the `focus` lane (the selected row's) where it can be */
ct_window_t ct_lane_window(int lanes, int focus, int shown);
/* termLaneWindow: the lanes that fit `room` cells, all when they fit, else as many as fit beside the `…` columns */
ct_window_t ct_term_lane_window(int lanes, int focus, int room);
/* fork-graph.ts graphRow: two cells a lane, the node in its lane (hollow for a split, strong when current); a window
 * (NULL: all) draws only its lanes, those off either side as one `…` column each (owned) */
char *ct_graph_row(const ct_cell_t *cells, int n, bool current, bool split, const ct_window_t *w);
/* laneGuide: the lanes running on under a row, in `w` (NULL: all) (owned) */
char *ct_lane_guide(const ct_shape_t *s, const ct_window_t *w);

#endif
