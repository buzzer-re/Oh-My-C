/* modelhub.h - the Models hub's state, shared by the hub (modelhub.c: state, keys, the page of a text terminal; omp
 * pickers/model-hub-state.ts) and its picker in a Tern terminal (overlays/model_hub.c; omp pickers/model-hub.tsx). */
#ifndef OMC_UI_MODELHUB_H
#define OMC_UI_MODELHUB_H

#include "ui/modelbrowser.h"
#include "ui/ui.h"

/* ---------- roles ---------- */

/* getRoleInfo */
typedef struct {
    const char *tag; /* NULL for custom roles */
    char *name;      /* owned */
    tui_tc_t color;
    bool hidden, kind_section;
    const char *label; /* tag ?? name ?? role */
} rinfo_t;
rinfo_t mhub_role_info(const char *role);
void mhub_role_info_free(rinfo_t *r);

/* ---------- state ---------- */

enum { E_ROLES, E_ALL, E_SEP, E_PROVIDER };

typedef struct {
    int kind;
    char *provider;
    char *label;
    char *annotation;
    bool locked;
    bool oauth;
    int catalog_count;
} entry_t;

enum { R_ROLE, R_CHAINKEY, R_FALLBACK, R_SEP, R_NEWROLE, R_NEWFALLBACK };
typedef struct {
    int kind;
    char *role; /* role or chain key */
    int chain_index;
    char *selector;
} rrow_t;

enum { A_NONE, A_ROLE, A_FALLBACK, A_FALLBACKKEY };
enum { SC_NONE, SC_GLOBAL, SC_PROJECT };
enum { CH_ASSIGN, CH_UNASSIGN, CH_FALLBACK, CH_FALLBACK_MODEL, CH_FALLBACK_PROVIDER, CH_SCOPE, CH_THINKING };
enum { S_NONE, S_ROLE, S_SCOPE, S_THINKING, S_NAME };
enum { N_ROLE, N_PRESET, N_COMPACTION };

typedef struct {
    char *label, *styled;
    int action;
    char *role;
    int scope;
    const char *level;
} chip_t;

typedef struct {
    int start, end, index;
} chip_range_t;

typedef struct {
    char *role;
    const ai_model_t *model;
    const char *level;
    bool auto_selected;
} assign_t;

typedef struct {
    tui_component_t base;
    ui_t *u;
    VEC(entry_t) entries;
    size_t active;
    int sidebar_scroll;
    bool follow;
    bool focus_list;
    int sidebar_hover;
    ui_model_browser_t *b;
    VEC(const ai_model_t *) available; /* sorted like sortModelItems */
    strvec_t mru;
    int kind_tab;
    int role_tab; /* 0 all, 1 chat, 2 kinds */
    VEC(rrow_t) rrows;
    int role_index, role_scroll, role_hover, roles_visible, roles_row_start;
    VEC(assign_t) roles; /* every known role with a model */
    strvec_t known;      /* knownRoleIds */
    /* assign mode */
    int assigning;
    char *assign_role;
    int assign_index; /* fallback slot, -1 = append */
    /* strip */
    int strip;
    VEC(chip_t) chips;
    size_t chip_index;
    VEC(chip_range_t) chip_ranges;
    const ai_model_t *strip_model;
    char *strip_role;
    int strip_scope;
    int strip_fallback_index; /* thinking strip on a fallback entry, else -1 */
    bool strip_return;
    const char *strip_initial;
    /* name strip */
    int name_purpose;
    sb_t name_input;
    char *name_error, *name_confirm, *name_preview_value, *name_preview_text;
    /* presets */
    char *preset_cursor;
    int64_t preset_cursor_rev;
    int64_t revision;
    /* layout (mouse hit-testing) */
    int sidebar_w, body_w, content_rows, locked_login_line;
    char *config_error;
    /* #committed: the role the last hub assign wrote and the row it was made on. That row's chip now reads as assigned,
     * so Enter there would toggle the role off; a repeat Enter must not. Cleared when the cursor moves to another row,
     * the view changes, the strip selection moves or a chip is clicked (omp bb6d78c023, 29c9405e86) */
    const ai_model_t *committed_model;
    char *committed_role;
    int committed_scope;
    /* what a Tern terminal is sent of the catalog (overlays/model_hub.c) */
    struct mhub_view *view;
    unsigned serial; /* this hub's number: g_open_hub says whether it is still open (hub_key) */
} hub_t;

/* ---------- reading it ---------- */

/* the hub reads its settings anew each time: vectors and strings are owned */
bool mhub_project_storage(void);
strvec_t mhub_cycle_order(void);
json_t *mhub_chains(void); /* retry.fallbackChains, borrowed; NULL without any */
strvec_t mhub_chain(const char *key);
const ai_model_t *mhub_assigned(const hub_t *h, const char *role, assign_t **out);
strvec_t mhub_visible_roles(const hub_t *h);
const char *mhub_query(const hub_t *h); /* NULL: none is typed */
int mhub_match_count(const hub_t *h, const char *provider); /* of the query; NULL: in all providers */
bool mhub_lists_models(const hub_t *h);
bool mhub_accepts(const hub_t *h, const ai_model_t *m); /* the model may be picked for what is being assigned */
char *mhub_empty_state(const hub_t *h);                 /* why the list is empty, indented; NULL: nothing special */
/* the model a fallback entry names, its explicit level and `@upstream` route; NULL: a wildcard or unknown */
const ai_model_t *mhub_fallback_model(const char *raw, const char **level, char **upstream);
const ai_model_t *mhub_row_model(const hub_t *h); /* of the selected Roles row */
const ai_model_t *mhub_thinking_target(const hub_t *h, const char *role, int *scope);
bool mhub_can_refresh(const entry_t *e); /* F5 asks the provider for its models again */
const char *mhub_manage_url(const hub_t *h);
char *mhub_name_notice(hub_t *h, const char **style); /* beside the open name field: `error`, `warning` or `dim` */
extern const char *const MHUB_KINDS[11];

/* ---------- acting on it ---------- */

void mhub_committed_clear(hub_t *h);
/* the cancel ladder: strip, assignment, query, the hub itself. True: it closed, and `h` is gone */
bool mhub_cancel(hub_t *h);
void mhub_close_strip(hub_t *h);
void mhub_activate_chip(hub_t *h);
void mhub_submit_name(hub_t *h);
void mhub_activate_model(hub_t *h, const ai_model_t *m);
void mhub_activate_row(hub_t *h, int index);
void mhub_roles_action(hub_t *h, char action); /* by its key; 'e': Enter */
void mhub_select_entry(hub_t *h, size_t i);    /* a click in the sidebar; a second one on a signed-out provider signs in (`h` is gone) */
void mhub_set_kind(hub_t *h, int tab);
void mhub_set_role_tab(hub_t *h, int tab);
void mhub_query_changed(hub_t *h);
void mhub_login(hub_t *h, const entry_t *e); /* `h` is gone when the provider has a login */
void mhub_refresh(hub_t *h);

/* ---------- overlays/model_hub.c ---------- */

tui_node_t *mhub_describe(tui_component_t *c);
void mhub_view_drop(hub_t *h);        /* models, roles or settings changed */
void mhub_view_drop_listed(hub_t *h); /* the scope or the kind did */
int mhub_view_matches(const hub_t *h, const char *provider);
void mhub_view_free(hub_t *h);

#endif
