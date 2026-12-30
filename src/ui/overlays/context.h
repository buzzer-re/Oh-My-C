/* context.h - the `/context` viewer's snapshot and state, between ui/context.c (what fills the context, navigation, and the rows a text
 * terminal gets) and ui/overlays/context_viewer.c (the sheet of a Tern terminal). */
#ifndef OMC_UI_OVERLAYS_CONTEXT_H
#define OMC_UI_OVERLAYS_CONTEXT_H

#include "ui/overlays/common.h"

enum { C_SYSTEM, C_FILES, C_SKILLS, C_BUILTIN, C_CUSTOM, C_USER, C_ASSIST, C_THINK, C_CALLS, C_OUTPUT, C_N, P_BUFFER = C_N, P_FREE };

typedef struct {
    const char *id, *label, *overview;
    bool openable; /* in a text terminal; Tern opens every category that has entries */
    tui_tc_t color;
    const char *symbol;
} context_look_t;
extern const context_look_t CONTEXT_LOOKS[];

typedef struct {
    char *id, *label;
    int64_t tokens;
    bool interrupted;
} cgroup_t;

/* stands in a system block for a part that is listed in a category of its own; byte offsets into the text */
typedef struct {
    size_t start, end;
    int cat;
} cmarker_t;

typedef struct {
    char *id, *label, *text, *info, *path, *call_id;
    int64_t tokens, ts; /* ts 0: none */
    bool interrupted;
    cgroup_t *group; /* borrowed */
    VEC(cmarker_t) markers; /* natively */
} centry_t;

typedef struct ccat {
    int id;
    char *key, *label;
    int64_t tokens;
    VEC(centry_t *) entries; /* borrowed */
    VEC(struct ccat *) children;
} ccat_t;

typedef struct {
    bool native; /* as omp 19.8.11: instruction files and skills are categories cut out of the system prompt */
    int64_t window, used, buffer, free_, threshold; /* threshold < 0: none */
    ccat_t cats[C_N];
    VEC(centry_t *) all;
    VEC(cgroup_t *) groups;
    char *model_label;
} cdata_t;

/* computeSessionContextCategories: the numbers of the Overview, `{contextWindow, usedTokens, autoCompactBufferTokens, freeTokens,
 * thresholdTokens?, categories: [{id, label, tokens}]}` (owned); NULL without a model or when its window is unknown */
json_t *context_breakdown(app_t *a);

typedef struct {
    int offset, height;
    char *anchor; /* last revealed range signature */
} sv_t;

typedef struct {
    char *key, *label, *tokcol, *sharecol;
    int pid;
    int64_t tokens; /* < 0: unattributed */
    ccat_t *cat;    /* opened on confirm; NULL: listed only */
    bool child;
} orow_t;

typedef struct {
    tui_component_t base;
    ui_t *u;
    cdata_t d;
    int64_t alloc[C_N]; /* attributed usage per category */
    VEC(int64_t) child_alloc; /* tool-output children, in order */
    bool has_alloc, drawable;
    strvec_t notes;
    VEC(orow_t) rows;
    int osel;
    int state; /* 0 overview, 1 category, 2 entry */
    ccat_t *cat;
    int esel;
    centry_t *entry;
    int entry_parent;
    int body_width, body_rows;
    sv_t ov, pv, ev;
    /* category preview cache */
    strvec_t pv_lines;
    VEC(int) pv_start;
    VEC(int) pv_end;
    VEC(bool) pv_complete;
    ccat_t *pv_cat;
    int pv_w, pv_h;
    strvec_t ev_lines;
    int ev_w;
    /* natively: the scroll of an entry, the legend's end to show past its last selectable row, how the selected preview shows */
    tui_scroll_req_t scrolled;
    tui_reveal_t edge;
    bool from_entry;
    uint32_t rev;
} cview_t;

char *context_text(const char *v); /* controls dropped, tabs expanded, home shortened (owned) */
char *context_line(const char *v); /* the same on one line */
char *context_tokens(const centry_t *e, const cgroup_t *g); /* of an entry, or of a group of thinking */
void context_metadata(const centry_t *e, bool with_group, strvec_t *out);
char *context_body(const centry_t *e); /* the whole text, markers in their category's color (owned) */
int context_preview_rows(const centry_t *e, int height);
/* metadata, dim, and the text as styled rows; false when anything was left out */
bool context_preview(const centry_t *e, int width, int rows, int source_width, strvec_t *out);
char *context_share(int64_t tokens, int64_t window);
char *context_percent(int64_t part, int64_t whole, int digits);
void context_summary(const cdata_t *d, char **used, char **detail, char **room); /* owned */

void context_activate(cview_t *v);
void context_back(cview_t *v); /* from the overview it closes and frees `v` */
void context_native(cview_t *v); /* gives the component its description */
void context_native_key(cview_t *v, const tui_key_t *k); /* a key but the cancel key */

#endif
