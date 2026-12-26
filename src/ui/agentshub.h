/* agentshub.h - the /agents hub's state, shared by the hub (agentshub.c: state, keys, the page of a text terminal) and what a Tern
 * terminal shows of it (overlays/agents_hub.c): the two halves of omp pickers/agents-hub.tsx. */
#ifndef OMC_UI_AGENTSHUB_H
#define OMC_UI_AGENTSHUB_H

#include "ui/modelbrowser.h"
#include "ui/overlays.h"
#include "ui/ui.h"

#include <pthread.h>

/* the settings an agent has of its own */
enum { P_MODEL, P_PREWALK, P_ADVISOR };
extern const char *const AHUB_PROP[3];
enum { SRC_PROJECT, SRC_USER, SRC_BUNDLED };
extern const char *const AHUB_SRC_LABEL[3], *const AHUB_SRC_TAG[3];

typedef struct {
    char *name, *description, *prompt, *file_path, *model; /* model: the definition's comma pattern list or NULL */
    json_t *prewalk, *advisor;                             /* frontmatter: bool / string / NULL (owned clones) */
    int source;
    bool disabled;
    char *ovr[3]; /* task.agentModelOverrides / agentPrewalk / agentAdvisor entries */
} hagent_t;

enum { E_ALL, E_SOURCE, E_NEW, E_SEP };
typedef struct {
    int kind, source;
    char *label, *annotation;
} hentry_t;

enum { ST_NONE, ST_CHIPS, ST_PATTERN };
enum { A_TOGGLE, A_PROPERTY, A_SET, A_PICK, A_PATTERN };
typedef struct {
    char *styled;
    int action, property;
    char *value; /* A_SET (NULL clears) */
} chip_t;

typedef struct {
    int start, end, index;
} crange_t;

typedef struct agents_hub {
    tui_component_t base;
    ui_t *u;
    VEC(hagent_t) agents;
    VEC(hentry_t) entries;
    size_t active;   /* entry index */
    bool focus_list; /* "list" vs "scope" */
    VEC(int) rows;   /* agent indices; -1 = "+ New agent…" */
    int row_index, row_hover, list_scroll, list_row_start, sidebar_scroll;
    ui_input_t search; /* of the fields a text terminal edits the end only */
    char *notice, *load_error;
    /* strips */
    int strip, strip_agent, strip_property; /* strip_property -1: the agent strip */
    VEC(chip_t) chips;
    size_t chip_index;
    VEC(crange_t) ranges;
    ui_input_t pattern;
    /* model browser assignment */
    ui_model_browser_t *b;
    int assign_agent, assign_property; /* assign_agent -1: not assigning */
    /* create flow */
    bool create_input, generating;
    ui_input_t create_text;
    int create_scope; /* SRC_PROJECT / SRC_USER */
    char *spec_id, *spec_when, *spec_prompt, *create_error;
    bool prompt_open; /* in a Tern terminal: the drafted prompt is unfolded */
    sb_t streaming;
    pthread_t gen_th;
    bool gen_live;
    volatile sig_atomic_t gen_cancel;
    int content_rows, sidebar_w, body_w;
} hub_t;

/* ---------- reading it (strings and vectors are owned) ---------- */

hagent_t *ahub_selected(const hub_t *h); /* NULL: "New agent" */
strvec_t ahub_model_patterns(const hub_t *h, const hagent_t *a);
char *ahub_resolve(const strvec_t *patterns);               /* the model they come to, NULL: none */
char *ahub_effective(const hagent_t *a, int prop);          /* the model of its prewalk or advisor, NULL: off */
char *ahub_property_summary(const hagent_t *a, int prop);
bool ahub_create_active(const hub_t *h);

/* ---------- acting on it ---------- */

void ahub_close(hub_t *h);
void ahub_reload(hub_t *h);
void ahub_set_scope(hub_t *h, size_t entry);
void ahub_activate_row(hub_t *h, int row);
void ahub_toggle(hub_t *h, hagent_t *a);
void ahub_open_property(hub_t *h, int agent, int prop);
void ahub_activate_chip(hub_t *h);
void ahub_strip_back(hub_t *h);
void ahub_begin_create(hub_t *h);
void ahub_assign(hub_t *h); /* the browser's selected model becomes the setting */

tui_node_t *ahub_describe(tui_component_t *c); /* overlays/agents_hub.c */

#endif
